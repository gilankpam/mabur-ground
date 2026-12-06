#pragma once
// GsCore: the ground station's link logic -- the receive path, the link
// state machine, the ladder, the channel and hop wiring, the NACK, the
// calibration session, the MAVLink tunnel and the drone parameter client --
// as one object a host drives once per loop pass. It reaches the process
// only through GsHost and GsLogs (gs_host.h): it opens no socket, file or
// device, reads no clock or environment, and never prints.
//
// Members carry no trailing underscore, unlike the rest of the repo: the
// methods' statements name them plainly, the way the daemon's loop names its
// own locals.
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "aggregator.h"
#include "cal_picker.h"
#include "cal_session.h"
#include "cal_wiring.h"
#include "channel_core.h"
#include "config.h"
#include "drone_ident.h"
#include "drone_restart.h"
#include "frame_stream.h"
#include "gs_host.h"
#include "lat_window.h"
#include "link_card.h"
#include "link_health.h"
#include "mabur/cal_proto.h"
#include "mabur/frag.h"
#include "mabur/nack_tracker.h"
#include "mabur/node.h"
#include "mabur/rc_proto.h"
#include "mabur/sw_encoder.h"
#include "mabur/sw_wire.h"
#include "mabur/uep_encoder.h"
#include "mav_tunnel.h"
#include "msp_sink.h"
#include "param_host.h"
#include "pts_anchor.h"
#include "rcf_slot.h"
#include "refresh_requester.h"
#include "rtt_estimator.h"
#include "rx_path.h"
#include "scan_log.h"
#include "stats_exporter.h"
#include "tx_selector.h"
#include "uplink_delivery.h"
#include "vrx_cfg.h"
#include "vrx_controller.h"
#include "width_param.h"

namespace maburgs {

class GsCore {
 public:
  // `cards` is the whole roster, USB first (n_usb of them), at least one. `host` and
  // `logs` are the host's own structs and must outlive the core: the core calls
  // through `host` and reads `logs` on every use, so the host may fill the poll
  // callbacks after construction and change log pointers as GsLogs says. Copied at
  // construction and therefore set before it: host.log, now_ms, now_us, sleep_ms,
  // store_channel, random_u32, and logs.cal; msp_out is copied each time msp_start runs,
  // so set it before that call.
  GsCore(const Config& config, uint8_t start_ch, int n_usb, std::vector<LinkCard*> cards,
         GsHost& gs_host, GsLogs& gs_logs, GsOpts gs_opts);
  GsCore(const GsCore&) = delete;
  GsCore& operator=(const GsCore&) = delete;

  // One loop pass, in this order.
  void begin_pass(uint64_t pass_ms);  // after the host's card lifecycle and LinkCard::tick
  void on_rx(const mabur::node::RxBody& m, uint64_t batch_drain_us);
  void tick(uint64_t drained_ms, bool dump_now);  // drained_ms: the clock re-read after the drain
  // Only when the exporter will emit: it takes the NACK and latency windows.
  void fill_stats(StatsInput& sin, uint64_t drained_ms);
  void shutdown();  // before the cards are stopped

  // Card lifecycle; the host opens and reopens cards.
  void on_card_died(int card);
  bool scout_working() const;
  bool scout_owns_card(int card) const;
  std::unique_lock<std::mutex> hold_card(int card);
  void on_card_reopened(int card);

  // Control ports.
  CalSession& calibration();
  const std::vector<mabur::cal::SweepSpec>& calibration_defaults() const;
  uint8_t calibration_width() const;
  MavTunnel& mavlink_tunnel();
  void set_rec_wish(uint8_t wire);
  void set_snr_off(int16_t off);
  void player_refresh(const std::string& r, uint64_t now_ms);
  std::optional<std::string> extra_verb(const std::string& v, const std::string& r);
  void param_refresh(uint64_t now_ms);  // a new parameter list round, held rows kept

  // What a host reads back; core thread only.
  const maburgs::VrxController& vrx_controller() const { return vrx; }
  const maburgs::ParamHost& parameters() const { return params; }
  const maburgs::RttEstimator& rtt() const { return rtt_est; }
  const maburgs::LinkHealth& link_health() const { return last_health; }  // the ladder input of the last tick
  const std::optional<mabur::rc::Telem>& telem() const { return latest_telem.t; }  // the last one parsed
  uint64_t telem_rx_ms() const { return latest_telem.rx_ms; }
  struct TxCounts { uint64_t sends = 0, rcf = 0, nack = 0; };
  TxCounts tx_counts() const { return tx_; }  // control frames past the scout gate

  // Live config: the link half of each GsApplyHooks entry.
  std::optional<std::string> set_pin(uint8_t ch);
  void set_auto();
  std::optional<std::string> pin_refusal(uint8_t ch) const;
  std::optional<std::string> width_refusal(uint8_t w) const;
  void set_width(uint8_t w);
  void set_static(const Config& c);
  void replace_ladder(const Config& c);
  void set_nack(bool on);
  void msp_start(const MspCfg& m);
  void msp_stop();

  // What the host's log headers need.
  bool pinned() const;
  std::string ctl_header() const;
#ifdef MABUR_LOSS_SIM
  LossSim& loss_sim();
#endif

 private:
  // The channel/hop unit's sink: scan.log rows through `logs`, lines through `host`.
  struct ScanLogSink final : maburgs::ChannelSink {
    const maburgs::GsLogs* logs;
    const maburgs::GsHost* host;
    ScanLogSink(const maburgs::GsLogs* l, const maburgs::GsHost* h) : logs(l), host(h) {}
    void dwell(double t, int card, const maburgs::ScoutDwell& d) override { if (logs->scan) logs->scan->dwell(t, card, d); }
    void pick(double t, std::optional<uint8_t> p, uint64_t rounds, const std::vector<maburgs::RankEntry>& all, int mr) override {
      if (logs->scan) logs->scan->pick(t, p, rounds, all, mr);
    }
    void move(const maburgs::MoveEvent& e) override { if (logs->scan) logs->scan->move(e); }
    void verdict(double t, const maburgs::VerdictOut& o, const std::vector<maburgs::VerdictCardIn>& c, const maburgs::VerdictLinkIn& l) override {
      if (logs->scan) logs->scan->verdict(t, o, c, l);
    }
    void hop(const maburgs::HopEvent& e) override { if (logs->scan) logs->scan->hop(e); }
    void log(const std::string& line) override { host->log(line); }
  };

  void send_control_frame(const maburgs::SlotFrame& f);
  maburgs::LinkHealth last_health;
  TxCounts tx_;
  void rx_begin_frame(const mabur::framewire::FrameHdr& h, uint8_t sid, uint8_t nslices);
  void rx_frame_data(const uint8_t* d, size_t n);
  void rx_end_frame(bool c, const maburgs::AuLatMeta& lat);
  void rx_frame_tail(const uint8_t* d, size_t n);
  void emit_rung_lines(double t_ms);
  void mav_live_send(std::vector<uint8_t> frame);
  void mav_deliver(const uint8_t* b, size_t n);
  void mav_cal_send(std::vector<uint8_t> frame);
  void rc_sink(uint8_t card, const std::vector<uint8_t>& f, uint64_t us);
  void probe_sink(uint8_t card, const mabur::node::RxBody& m);

  // `cfg` is the config the daemon booted with; everything built from it
  // below is built once. The keys an operator may change while this runs
  // reach the core through its live-config methods, which change live
  // objects -- vrx (static pin, ladder), chan (channel pin), nack_on, the MSP
  // sink. The core reads those objects for a live key, never `cfg`.
  const Config cfg;
  GsHost& host;
  GsLogs& logs;
  const GsOpts opts;
  const std::vector<LinkCard*> fronts;
  const int n_cards;

  // Computed once: cfg.link.key never changes over the life of this
  // process, and the sideport exports it every tick (sin.key_fp below).
  const std::string key_fp = mabur::key_fingerprint(cfg.link.key);
  // The receiver width the link config implies (derived_width): 40 if the
  // ladder has a 40 MHz rung (adaptive) or static_bw is 40 (fixed), else
  // 20. There is no radio.width key any more to disagree with this.
  const uint8_t rx_width = maburgs::derived_width(cfg.link);

  // A pin that outruns the cards actually found is a missing antenna, not a
  // config error: fall back to auto-select rather than lose the uplink.
  const int tx_card_pin = maburgs::effective_tx_card(cfg.radio.tx_card, n_cards);

  // Demand refresh: decides when the RCF's idr_epoch byte changes (an IDR
  // request). Fed by the FrameStream end_frame callback, the stream's
  // dropped-AU count and the player's `refresh <reason>` lines; every
  // timestamp it sees is a GsHost::now_ms read, so its heal arithmetic never
  // runs on a clock older than the arming stamp.
  maburgs::RefreshRequester refresh;

  // Drone telemetry (T_TELEM): display-only, not rendezvous traffic — held
  // here for the DRONE display region rather than forwarded to the vrx
  // controller. Core-thread-owned, like everything else in this loop.
  // rx_ms is the GS-side mono stamp the aggregator carries on every rc frame.
  struct { std::optional<mabur::rc::Telem> t; uint64_t rx_ms = 0; } latest_telem;

  bool last_key_mismatch = false;
  bool last_version_mismatch = false;

  // Control-path RTT + pts-offset estimator (link-rtt). Fed
  // from the same core thread as latest_telem: RCF send stamps below,
  // telem echoes in the rc sink.
  maburgs::RttEstimator rtt_est;
  // Uplink delivery % + state for the OSD: fed every RCF that leaves (past
  // the scout gate) and every Telem, on this same core thread.
  maburgs::UplinkDelivery uplink;
  // RCF slotting (docs/findings/2026-09-02-gs-uplink-self-blanking.md):
  // control frames wait for the end-of-AU callback (FrameStream sink below) so the
  // send lands in the drone's inter-AU idle. See rcf_slot.h.
  maburgs::RcfSlotter rcf_slot{
      maburgs::RcfSlotCfg{cfg.link.rcf_slot_hold_ms, 100, 2, 3, 1}};
  // Software NACK (docs/fec-nack.md), base layer only. Core-thread
  // owned, like the decoder it reads. nack_interval_t0 = previous sideport
  // export, for link.nack.fill_pps.
  mabur::NackTracker nack{cfg.link.nack};
  bool nack_on = cfg.link.nack.enable;  // live: the link.nack.enable hook flips it
  // The vtx nonce the NACK counter belongs to. The drone accepts counter >
  // last under one vtx nonce and starts over only on a new one, so the GS
  // restarts its counter exactly there -- not on a frame_wire edge.
  uint32_t nack_vtx_seen = 0;
  uint64_t nack_interval_t0 = 0;
  // Tail-trigger geometry: the tail trigger maps fragment k of
  // the newest frame to wire seq seq_at_max + (k - max_idx), which holds
  // only while one sid-0 fragment == one FEC source symbol. Mirror the
  // drone's UepEncoder layer: fragments are cut to usable = max_packet_size
  // - Fragmenter::kHdrLen, so a full fragment (usable + kHdrLen bytes)
  // fills the symbol's packet space exactly and no second packet can join
  // it; a frame's short last fragment is sealed alone by the frame-end
  // flush. If that ever stops holding, keep the gap trigger only.
  const mabur::SwConfig nack_sw0{cfg.fec.symbol_size[0]};
  const int nack_usable0 =
      nack_sw0.max_packet_size() - static_cast<int>(mabur::Fragmenter::kHdrLen);
  const bool nack_tail_ok =
      nack_usable0 > 0 &&
      nack_usable0 + static_cast<int>(mabur::Fragmenter::kHdrLen) ==
          nack_sw0.max_packet_size();
  // Declared ahead of the FrameStream below: ChannelCore needs it, and
  // the end-of-AU callback calls chan.note_au_end().
  maburgs::VrxController vrx;

  // The channel/hop unit (gs/src/channel_core.h): auto channel set, boot
  // scout, in-flight hop and relocate, stepped once per tick.
  ScanLogSink chan_sink{&logs, &host};
  maburgs::ChannelCore chan;

  // The calibration session brain, picking its channel through the core
  // above. logs.cal always exists by now (the host sets it before the core
  // is built); CalLog::ok() being false just makes every record method a
  // silent no-op (cal_log.h's own contract). The sweep list a
  // bare `maburcal start` runs follows the effective width (the narrower of
  // the GS's and the linked drone's, cal_effective_width), so it is
  // recomposed whenever that width changes, not once from the GS config.
  maburgs::ChannelCorePicker cal_picker{chan};
  maburgs::CalSession cal_session{maburgs::CalSessionCfg{}, logs.cal, &cal_picker};
  // Recomposed also after a live ladder swap (its hook zeroes the width).
  uint8_t cal_defaults_width = chan.width_mhz();
  std::vector<mabur::cal::SweepSpec> cal_defaults =
      maburgs::default_sweeps(cal_defaults_width, vrx.ladder());
  maburgs::CalNarrator cal_narrator{opts.cal_log_path};
  // The automatic wall run: while the linked drone flies offset power, ask
  // it, through cal_session, for every (channel, width) the ladder needs at
  // radio.channels as booted (a channel set changed live is followed from
  // the next maburgs start).
  maburgs::AutoWallsDriver auto_walls{host.random_u32};

  // Head-segment latency aggregates (sideport link.video.lat): pts->mono
  // anchor + rolling
  // percentile window, both core-loop-owned like everything else here.
  // cur_au_pts/cur_au_sid are set in begin_frame and read back in end_frame
  // -- legal because FrameStream's contract pairs begin/end for the SAME AU
  // with no other AU's begin in between (single-threaded core loop).
  maburgs::PtsAnchor lat_anchor;
  maburgs::LatWindow lat_win;
  uint32_t cur_au_pts = 0;
  uint8_t cur_au_sid = 0;

  // Probe stream: scored by ProbeTrack against
  // the enh AU count; the ENH layer's geometry gives bpb/block_payload, so
  // the same array the Aggregator was built from decides how a probe body
  // is parsed. Core-thread-owned like every other window in this loop.
  const mabur::UepLayerCfg probe_layer = cfg.uep_layers()[1];  // ENH layer geometry
  const int probe_bpb = probe_layer.blocks_per_body;
  const int probe_block_payload =
      static_cast<int>(mabur::sw::kSwHeaderLen) + probe_layer.fec.symbol_size;
  // Per-card SNR validity (CardCaps::snr_ok): false on the CPE510 relay,
  // whose "SNR" is RSSI above a calibrated noise floor, never a real
  // measurement. A member, not a constructor local: more than the
  // assembler below reads it.
  std::vector<bool> snr_ok;
  // Ladder input: every window/tracker feeding
  // LinkHealth lives in LinkHealthAssembler (gs/src/link_health.h), shared
  // with the web spotter. The hop verdict's own s1 loss window is ChannelCore's.
  maburgs::LinkHealthAssembler lha{
      maburgs::LinkHealthCfg{n_cards, probe_bpb, probe_block_payload, snr_ok}};

  // Video tail: FrameStream reassembles whole frames from the raw FRAG
  // fragments the decoder emits; whole access units leave through
  // host.video.
  maburgs::RxPath rx;
  maburgs::Aggregator& agg = rx.agg();
  maburgs::FrameStream& fstream = rx.frames();

  // Change-detect on ctl().last_event(): initialize to the pre-any-event
  // default (t_ms 0) so boot doesn't print a phantom transition line.
  double last_ctl_event_ms = vrx.ctl().last_event().t_ms;
  // Same change-detect pattern for the ctl log's probe/penalty records
  // (initialized to the pre-any-event default so boot doesn't print one).
  double last_probe_t_ms = vrx.ctl().last_probe_edge().t_ms;
  double last_penalty_t_ms = vrx.ctl().last_penalty().t_ms;
  double last_rung_log_ms = 0;
  // Drone restart = new flight: the host rotates its debug-log session in
  // place (host.drone_restarted). Detected from tlm_seq restarting
  // (drone_restart.h); nothing else here resets.
  maburgs::DroneRestartDetector drone_restart;
  // MAVLink tunnel (mav_tunnel.h): always built, the rc sink feeds it the
  // drone's T_MAV_UP frames (and T_MAV heard back) whether or not the endpoint is open. Its live
  // frames leave like an RCF: offered to the slotter, never during a
  // calibration sweep. Its cal-lane frames (the calibration session's
  // SweepCmd/ApplyCmd/Abort) go straight out, skipping the slotter: they
  // only ever leave outside a sweep's silent window -- in AwaitAck (the
  // first SweepCmd while video may still be flying) and in Apply -- and
  // once the drone has paused video for the run the slotter passes
  // everything through anyway, while a SweepCmd or ApplyCmd lost to an
  // uplink collision is repeated every 200 ms until answered. flush() runs
  // once per tick after mav_tick_ms /
  // mav_tick_card are set to that tick's clock and TX card.
  uint64_t mav_tick_ms = 0;
  int mav_tick_card = 0;
  uint64_t mav_rx_ms = 0;      // the clock of the MAV frame being delivered
  uint32_t mav_vtx_seen = 0;   // the session the CAP_MAVLINK check last ran for
  maburgs::DroneIdent drone_ident;
  maburgs::MavTunnel mav_tunnel;
  // maburgs hosts the drone's parameter client rather than just relaying
  // it: the MAVLink endpoint's session state -- the one peer, its
  // vtx_nonce -- already lives here, so the client's list/set state can
  // live here too, reached by the player only over the loopback live-
  // config port.
  maburgs::ParamHost params{[&](const uint8_t* p, size_t n) { mav_tunnel.push_outbound(p, n); }};
  maburgs::WidthReconciler width_rec;

  // MSP OSD sink: built at boot when msp.enable, and built/dropped by the
  // live `msp.enable` hook. The aggregator's sink is cleared before the
  // objects it calls are freed.
  std::unique_ptr<maburgs::MspSink> msp_sink;

  maburgs::TxSelector sel{
      maburgs::TxSelectorCfg{tx_card_pin, 3.0, 2000, 1500}, n_cards};

  // scan.log C record: once per card, the first time it reports ready.
  std::vector<bool> caps_logged = std::vector<bool>(static_cast<size_t>(n_cards), false);
  uint64_t last_stats_ms = 0;
  // Separate from last_stats_ms: the ctl log runs on
  // debug_log.ctl_period_ms, the stderr line stays at 1 Hz.
  uint64_t last_ctl_sample_ms = 0;
  // Foreign-RC_VERSION warning throttle. Separate `logged` flag rather than a
  // 0 sentinel: now_ms() is small but not guaranteed non-zero at startup.
  uint64_t last_foreign_rc_ms = 0;
  bool foreign_rc_logged = false;
  uint16_t other_seq = 0;
  uint64_t other_mono = 0;

  uint8_t cal_width = 0;

  // This pass's clock (begin_pass) and session state (tick), read by the
  // later steps of the same pass.
  uint64_t now_ms_u = 0;
  double now_ms = 0;
  bool in_session = false;
};

}  // namespace maburgs

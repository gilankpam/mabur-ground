#pragma once
// WebGs: the browser ground station in GS mode (the passive mode is Spotter,
// spotter.h). It is a host of maburgs::GsCore (gs/src/gs_core.h,
// docs/gs-core.md), the link logic maburgs flies: the receive path, the
// rendezvous, ladder, channel and hop wiring, NACK, demand refresh, the
// MAVLink tunnel and the drone parameter client all live in the core. WebGs
// fills GsHost for the page -- whole AUs to Io::on_au, MSP to the OSD
// screen, MAVLink packets to a ring the page drains, the core's lines to
// Io::on_log -- and turns the page's requests into core calls between
// passes. It has no link code of its own.
//
// Single-threaded API: every call from one thread, the core thread, on one
// clock (core mono us) for the RX stamps and the pass calls. With
// Opts::core_threads the core's channel threads also run; they read only
// the clock and sleep through the host.
#include <atomic>
#include <cstdint>
#include <functional>
#include <limits>
#include <optional>
#include <random>
#include <string>
#include <vector>

#include "config.h"
#include "engine.h"
#include "gs_core.h"
#include "gs_host.h"
#include "link_card.h"
#include "link_health.h"
#include "mabur/nack_tracker.h"
#include "mabur/node.h"
#include "mabur/rc_proto.h"
#include "mav_ring.h"
#include "osd_screen.h"
#include "param_client.h"
#include "relay_stats.h"
#include "stats_exporter.h"

namespace webgs {

enum class Mode { Gs, Spotter };

class WebGs;

struct Au {
  std::vector<uint8_t> data;       // Annex-B, FrameHdr stripped
  uint32_t pts_us = 0;             // drone capture stamp (u32, wraps)
  uint8_t sid = 0;                 // 0 base, 1 enh
  uint8_t flags = 0;               // framewire: 0x01 IDR, 0x02 DISCONT
  bool complete = false;
  // Slice salvage: rebuilt from its
  // complete slices plus skip-slice fills -- decodable, never a sync point.
  // Mutually exclusive with complete.
  bool salvaged = false;
  uint64_t t_first_us = 0;         // core clock
  uint64_t t_complete_us = 0;      // core clock
  std::optional<int64_t> cap_to_complete_us;  // GS mode once RTT has an offset
};

struct ChanStats {              // GS mode; mirrors ChannelSnapshot / the sideport
  std::string scan_state;       // off | scouting | moving | frozen
  uint64_t scan_rounds = 0;
  std::optional<int> scan_pick;
  maburgs::StatsHopIn hop;
};

// Software NACK readout (fec-nack): the tracker's cumulatives, the fill
// latencies of the window since the previous stats() call (nullopt while it
// had no fill), and the drone's Telem counters summed once per tlm_seq the
// core holds at a tick (the sideport repeats a Telem on every record;
// flightreport.py dedups the same way). Present in Gs mode with
// [link.nack] enable only.
struct NackStatsOut {
  mabur::NackStats cum;
  uint64_t sent = 0;                 // T_NACK frames that left the card
  int settle_ms = 0;
  std::optional<double> fill_pps;    // this window; nullopt on the first stats() call
  std::optional<uint32_t> fill_p50_ms, fill_p90_ms, fill_max_ms;
  uint32_t late_ms_max = 0;          // this window's natural lateness
  uint64_t drone_rx = 0, drone_retx_syms = 0, drone_retx_refused = 0;
};

struct Stats {
  Mode mode = Mode::Gs;
  bool session = false;            // rendezvous SESSION (Gs only)
  bool peer_acked = false;
  int rung = -1;                   // commanded (Gs); -1 in Spotter
  int mcs = -1, bw = 0;            // commanded (Gs) / base-stream RX mcs + configured width (Spotter)
  std::string probe_state;         // to_string(ProbeGateState), "" in Spotter
  std::optional<double> pre_fec_loss, residual;
  double snr_db = std::numeric_limits<double>::quiet_NaN();
  double rssi_dbm = std::numeric_limits<double>::quiet_NaN();
  std::optional<double> rtt_ms, rtt_min_ms;
  std::optional<int64_t> pts_off_us;
  uint64_t bodies = 0, aus_complete = 0, aus_truncated = 0, sends = 0;
  uint64_t aus_truncated_base = 0;   // of aus_truncated: sid 0 (the layer the NACK protects)
  // Slice salvage: of aus_truncated, the
  // ones FrameStream rebuilt into a decodable picture (kept slices + fills).
  uint64_t aus_salvaged = 0;
  // RCFs only (sends minus DISC beacons/keep-alives): the denominator for
  // "RCF heard %" against the drone's Telem.rcf_rx, which counts RCFs only.
  uint64_t rcf_sent = 0;
  std::optional<uint32_t> drone_rcf_rx;   // Telem, cumulative
  // UplinkDelivery's view (gs/src/uplink_delivery.h): delivery % over a
  // ~10 s window and its state, spelled as on the maburgs sideport.
  // Spotter: always "none" (it sends no RCFs and is never fed).
  std::optional<int> uplink_pct;
  std::string uplink = "none";
  std::optional<uint8_t> drone_state;
  std::optional<uint8_t> rec_status;      // Telem.rec_status raw (VTX recorder)
  // Telem flags bit7 (low_power), while that Telem is <= 3 s old on the
  // pass clock; null once stale. Always null in Spotter (no RCF to steer).
  std::optional<bool> drone_lp;
  // mabur::rc::kTelemArmKnown (bit 2) + mabur::rc::kTelemArmed (bit 5),
  // while that Telem is <= 3 s old on the pass clock; null when unknown or
  // stale. Populated in both Gs and Spotter modes.
  std::optional<bool> drone_armed;
  uint32_t idr_req = 0;                   // page IDR requests so far (set_idr_requests)
  std::optional<int> drone_temp_c;        // Telem.soc_temp_c; unset when -128 (unavailable)
  uint64_t osd_snaps = 0;     // MSP snapshots out of the FEC sink
  uint64_t osd_screens = 0;   // OSD screens published (Io::on_osd)
  // Pairing key: the drone's rendezvous
  // answer told us our key doesn't match its, and the fingerprint of the
  // key this core is configured with (for the page to show beside it).
  bool key_mismatch = false;
  // The drone answered at another RC version (verified ack); its version.
  bool version_mismatch = false;
  std::optional<uint8_t> drone_rc_version;
  std::string key_fp;
  int channel = 0;              // the TX card's live channel
  std::optional<ChanStats> chan;   // Gs only
  // Spotter with a roster (SpotterFollow): "locked"|"following"|"sweeping" and
  // the number of hop orders followed. Unset in Gs mode and without a roster.
  std::optional<std::string> follow_state;
  std::optional<uint64_t> follows;
  std::optional<NackStatsOut> nack;   // Gs with [link.nack] enable only
};
// One line, no trailing newline. "nack": {req, rep, syms, tail, fill, late,
// waste, drop, sup, lead, sent, settle_ms, fill_pps|null, fill_p50|null,
// fill_p90|null, fill_max|null, late_max, drone_rx, drone_syms,
// drone_refused} | null (spotter, or NACK off). Channel fields: "channel": int;
// "scan_state": str|null; "scan_rounds": int|null; "scan_pick": int|null;
// "hop": {enable, verdict, evidence, ref_rung|null, epoch, state,
// target|null, hops, holds, last_ms|null} | null (spotter);
// "follow_state": str|null; "follows": int|null (spotter with a roster).
std::string stats_json(const Stats& s);

// The parameter table readout: the ParamClient's state, every row keyed by
// its MAVLink id. "alive" is null until the drone's first HEARTBEAT on the
// current link, then whether one arrived within the last 3 s. Spotter mode
// has no ParamClient (no session to list over): pc is null, giving the
// static columns, every value null, every row "idle".
std::string params_json(const maburgs::ParamClient* pc, uint64_t now_ms);

// The LinkHealthAssembler's config for one card (the enh layer's blocks per
// body and symbol size), shared by WebGs and Spotter.
maburgs::LinkHealthCfg link_health_cfg(const maburgs::Config& cfg);

// Validates the page's channel set/start/width with the shared rules: width
// 20|40; the set 1-8 unique members in [1,177], at width 40 every member an
// HT40 pair primary on one offset (mabur::channel_set_issue); start_ch a
// member; in pinned mode start_ch == the pin. Spotter only listens, so
// a 20 MHz spotter under a 40-capable ladder is fine (it sees the 20 MHz
// rungs). std::nullopt = OK, else the reason.
std::optional<std::string> channel_width_error(const maburgs::Config& cfg, Mode mode,
                                               int start_ch, int width);

// The page's relay stats fields, appended to each STATS line (keys as the
// web relay client emits them; web/ui/src/lib/view.js reads them).
std::string relay_stats_fields(const maburgs::RelayStatsIn& r);

// Capture -> AU complete, core clock, from the drone's u32 pts and the
// RTT estimator's pts offset (pts - GS-mono). Modular in 32 bits: valid
// while the true latency is < 2^31 us.
int64_t cap_to_complete_us(uint32_t pts32, uint64_t t_complete_us, int64_t pts_off_us);

struct Io {
  std::function<void(Au&&)> on_au;
  // Optional, both modes: one MSP OSD screen,
  // at most every 30 ms. rows x cols cells, row-major, char | page << 8.
  std::function<void(int rows, int cols, const uint16_t* cells)> on_osd;
  // Gs: the core's lines ("maburgs channel: ...", "maburgs hop: ...",
  // "maburgs: ..."), exact text as maburgs prints them, minus its 1 Hz
  // "stats:" line (the page has its own). The glue prints them.
  std::function<void(const std::string& line)> on_log;
  // Gs: the remembered channel changed (the core's store); the glue prints
  // `CHANNEL <n>`, the page stores it and passes it back as --ch.
  std::function<void(uint8_t ch)> on_channel_store;
};

struct Opts {
  // false = the core runs without threads (tests, replay): its channel steps
  // run inline, its clock is WebGs's pass clock, and a channel dwell's sleep
  // ADVANCES that clock. true (default) = the core's threads, the real
  // steady clock, real sleeps.
  bool core_threads = true;
  // Replay: pins the rendezvous vrx_nonce (GsOpts::rz_nonce) and the wall
  // run's nonces, so the control trace is reproducible native vs WASM.
  // 0 = random (live).
  uint32_t rz_nonce = 0;
  // Tests: called from the core's sleep after the clock advance (or the
  // real sleep), with the slept ms -- keeps a test's own clock (a fake
  // card's energy clock) in step with the core's.
  std::function<void(int ms)> sleep_hook;
};

class WebGs final : public Engine {
 public:
  // cards: the roster, USB first (n_usb of them), at least one
  // (std::invalid_argument otherwise). They outlive this object: the
  // destructor shuts the core down while they are still alive.
  WebGs(const maburgs::Config& cfg, uint8_t start_ch, std::vector<maburgs::LinkCard*> cards,
        int n_usb, Io io, Opts opts = {});
  ~WebGs() override;
  WebGs(const WebGs&) = delete;
  WebGs& operator=(const WebGs&) = delete;
  void begin_pass(uint64_t now_us) override;   // the cards' ticks, then the core's
  // m.mono_us = core clock.
  void on_rx(const mabur::node::RxBody& m, uint64_t batch_drain_us) override;
  void tick(uint64_t now_us) override;         // same clock as on_rx stamps
  // One GsCore::fill_stats: it takes the NACK and latency windows, so call
  // it at the stats cadence only.
  Stats stats() override;
  // VTX onboard recorder wish, RecControl
  // semantics: the RCF byte stays 0 until the first call, then
  // kRecKnown | (on ? kRecOn : 0).
  void set_vtx_rec(bool on);
  // The page's cumulative IDR request count (idr_req). A change is a
  // refresh request to the core ("decoder"); the core decides the RCF's
  // idr_epoch byte.
  void set_idr_requests(uint32_t n);
  // The phase lock's RCF snr_off (web_phase.h).
  void set_snr_off(int16_t off);
  // MAVLink tunnel (mav_tunnel.h).
  // Outbound: bytes from the local MAVLink peer, cut at any boundary
  // (forwarded to the tunnel's parser; unlinked outbound is dropped and
  // counted, never queued forever).
  void mav_push_outbound(const uint8_t* p, size_t n);
  // Inbound: pops one whole packet (drone -> local peer) into `out` if it
  // fits in `cap` bytes -- never a split one, and never more than one per
  // call (loop until this returns 0 to drain everything queued). A packet
  // that doesn't fit is left queued for the next call with a bigger
  // buffer; MAVLINK_MAX_PACKET_LEN (~280 B) always fits. Returns the bytes
  // copied, 0 if nothing was.
  size_t mav_take_inbound(uint8_t* out, size_t cap);
  // The core's ParamClient (gs/src/param_client.h); never null.
  const maburgs::ParamClient* params() const;
  // `vtx set <id> <text>` on the core: false with *why on a refusal (an
  // unknown id, RADIO_WIDTH, which the core keeps on the receiver width
  // itself, or ParamClient::set's reasons).
  bool param_set(const std::string& id, const std::string& text, std::string* why);
  // Starts a new list round without clearing rows already held.
  void param_refresh();
  const maburgs::GsCore& core() const { return core_; }   // tests, the replay's trace

 private:
  maburgs::GsHost make_host_();
  uint64_t now_us_for_core_() const;   // the host clock (see Opts::core_threads)
  void sleep_(int ms);                 // the host's sleep_ms (see Opts::core_threads)
  uint64_t now_ms_() const { return now_us_.load(std::memory_order_relaxed) / 1000; }

  Io io_;
  const Opts opts_;
  // Newest clock seen (a pass call or an on_rx stamp). With core_threads =
  // false it is the host clock and a dwell's sleep advances it.
  std::atomic<uint64_t> now_us_{0};
  std::random_device rd_;
  OsdScreen osd_;
  // Inbound MAVLink packets (GsHost::mav_to_peer, mav_ring.h), drained one
  // at a time by the page (mav_take_inbound).
  MavRing mav_in_;
  Au cur_;
  uint64_t bodies_ = 0, aus_complete_ = 0, aus_truncated_ = 0, aus_truncated_base_ = 0;
  uint64_t aus_salvaged_ = 0, osd_snaps_ = 0;
  uint32_t idr_req_ = 0;
  std::optional<uint16_t> tlm_seen_;   // last tlm_seq whose NACK counters were summed
  uint64_t drone_nack_rx_ = 0, drone_retx_syms_ = 0, drone_retx_refused_ = 0;
  const std::vector<maburgs::LinkCard*> cards_;
  maburgs::GsHost host_;
  maburgs::GsLogs logs_;               // all null: the page keeps no debug logs
  maburgs::GsCore core_;               // last: built from the members above
};

}  // namespace webgs

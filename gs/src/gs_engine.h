#pragma once
// GsEngine: an in-process ground station in GS mode, for a host that is not
// maburgs (the web page is one; the passive mode is Spotter, spotter.h). It is a host of maburgs::GsCore (gs/src/gs_core.h,
// docs/gs-core.md), the link logic maburgs flies: the receive path, the
// rendezvous, ladder, channel and hop wiring, NACK, demand refresh, the
// MAVLink tunnel and the drone parameter client all live in the core. GsEngine
// fills GsHost for its host -- whole AUs to EngineIo::on_au, MSP DisplayPort
// snapshots to EngineIo::on_msp, MAVLink packets to a ring the host drains,
// the core's lines to EngineIo::on_log -- and turns the host's requests into
// core calls between passes. It has no link code of its own.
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

#include "card_roster.h"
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
#include "param_client.h"
#include "relay_stats.h"
#include "stats_exporter.h"

namespace maburgs {

enum class EngineMode { Gs, Spotter };

class GsEngine;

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

// What an engine reports at the stats cadence: the core's snapshot (a
// spotter fills the part its receive path has), and the few values the
// snapshot does not carry.
struct EngineStats {
  maburgs::StatsInput in;
  EngineMode mode = EngineMode::Gs;
  bool peer_acked = false;
  // The link label card (LinkHealth).
  double snr_db = std::numeric_limits<double>::quiet_NaN();
  double rssi_dbm = std::numeric_limits<double>::quiet_NaN();
  uint64_t sends = 0;
  // RCFs only (sends minus DISC beacons/keep-alives): the denominator for
  // "RCF heard %" against the drone's Telem.rcf_rx, which counts RCFs only.
  uint64_t rcf_sent = 0;
  uint64_t nack_sent = 0;            // T_NACK frames that left the card
  uint64_t aus_truncated_base = 0;   // truncated AUs of sid 0 (the layer the NACK protects)
  uint32_t idr_req = 0;              // page IDR requests so far (set_idr_requests)
  // The drone's Telem NACK counters, summed once per tlm_seq the core holds
  // at a tick (the sideport repeats a Telem on every record;
  // flightreport.py dedups the same way).
  uint64_t drone_nack_rx = 0, drone_retx_syms = 0, drone_retx_refused = 0;
  std::optional<uint32_t> drone_rcf_rx;   // Telem.rcf_rx, cumulative (the sideport carries only its rate)
  // Spotter with a roster (SpotterFollow): "locked"|"following"|"sweeping"
  // and the number of hop orders followed.
  std::optional<std::string> follow_state;
  std::optional<uint64_t> follows;
};
// ,"mode":"gs","peer_acked":true,... : the fields above except `in`, as a
// fragment to put before the sideport line's closing brace. NaN is null;
// rc_version (ours, for the page to say which side is older) is included.
std::string engine_extras_json(const EngineStats& s);

// The parameter table readout: the ParamClient's state, every row keyed by
// its MAVLink id. "alive" is null until the drone's first HEARTBEAT on the
// current link, then whether one arrived within the last 3 s. Spotter mode
// has no ParamClient (no session to list over): pc is null, giving the
// static columns, every value null, every row "idle".
std::string params_json(const maburgs::ParamClient* pc, uint64_t now_ms);

// The LinkHealthAssembler's config for one card (the enh layer's blocks per
// body and symbol size), shared by GsEngine and Spotter.
maburgs::LinkHealthCfg link_health_cfg(const maburgs::Config& cfg);

// Validates the page's channel set/start/width with the shared rules: width
// 20|40; the set 1-8 unique members in [1,177], at width 40 every member an
// HT40 pair primary on one offset (mabur::channel_set_issue); start_ch a
// member; in pinned mode start_ch == the pin. Spotter only listens, so
// a 20 MHz spotter under a 40-capable ladder is fine (it sees the 20 MHz
// rungs). std::nullopt = OK, else the reason.
std::optional<std::string> channel_width_error(const maburgs::Config& cfg, EngineMode mode,
                                               int start_ch, int width);

// A relay card's stats as JSON fields (",relay_state":...), for a host to
// append to its stats line (the web page's view.js reads these keys).
std::string relay_stats_fields(const maburgs::RelayStatsIn& r);

// Capture -> AU complete, core clock, from the drone's u32 pts and the
// RTT estimator's pts offset (pts - GS-mono). Modular in 32 bits: valid
// while the true latency is < 2^31 us.
int64_t cap_to_complete_us(uint32_t pts32, uint64_t t_complete_us, int64_t pts_off_us);

struct EngineIo {
  std::function<void(Au&&)> on_au;
  // Optional, both modes: one whole MSP DisplayPort snapshot (the byte
  // sequence MspSink recovers), as it arrives; the host renders it.
  std::function<void(const uint8_t* p, size_t n)> on_msp;
  // Gs: the core's lines ("maburgs channel: ...", "maburgs hop: ...",
  // "maburgs: ..."), exact text as maburgs prints them, minus its 1 Hz
  // "stats:" line (the page has its own). The glue prints them.
  std::function<void(const std::string& line)> on_log;
  // Gs: the remembered channel changed (the core's store); the glue prints
  // `CHANNEL <n>`, the page stores it and passes it back as --ch.
  std::function<void(uint8_t ch)> on_channel_store;
};

class GsEngine final : public Engine {
 public:
  struct Opts {
    // false = the core runs without threads (tests, replay): its channel steps
    // run inline, its clock is GsEngine's pass clock, and a channel dwell's sleep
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
    // A roster with no card alive is reopened (maburgs). The page leaves it
    // false: its last card stays dropped and the session ends.
    bool reopen_when_none_alive = false;
    // CardRoster::Opts::reopen: per roster card, false = never reopened
    // (still reported dead). Empty = every card reopens.
    std::vector<bool> reopen;
    // The calibration log (GsLogs::cal; the core reads the pointer once, at
    // construction) and the path the calibration start line names. The
    // caller owns the log and keeps it alive as long as the engine.
    maburgs::CalLog* cal_log = nullptr;
    std::string cal_log_path = "none";
  };

  // cards: the roster, USB first (n_usb of them), at least one
  // (std::invalid_argument otherwise). They outlive this object: the
  // destructor shuts the core down while they are still alive.
  GsEngine(const maburgs::Config& cfg, uint8_t start_ch, std::vector<maburgs::LinkCard*> cards,
        int n_usb, EngineIo io, Opts opts);
  // Default Opts (a nested type's member initializers cannot default the
  // argument inside the class).
  GsEngine(const maburgs::Config& cfg, uint8_t start_ch, std::vector<maburgs::LinkCard*> cards,
           int n_usb, EngineIo io);
  ~GsEngine() override;
  GsEngine(const GsEngine&) = delete;
  GsEngine& operator=(const GsEngine&) = delete;
  void begin_pass(uint64_t now_us) override;   // the roster pass (reopen, ticks), then the core's
  // Cards alive after the last begin_pass.
  int cards_alive() const { return roster_.alive(); }
  // m.mono_us = core clock.
  void on_rx(const mabur::node::RxBody& m, uint64_t batch_drain_us) override;
  void tick(uint64_t now_us) override;         // same clock as on_rx stamps
  // One GsCore::fill_stats: it takes the NACK and latency windows, so call
  // it at the stats cadence only.
  EngineStats stats() override;
  // VTX onboard recorder wish, RecControl
  // semantics: the RCF byte stays 0 until the first call, then
  // kRecKnown | (on ? kRecOn : 0).
  void set_vtx_rec(bool on);
  // The page's cumulative IDR request count (idr_req). A change is a
  // refresh request to the core ("decoder"); the core decides the RCF's
  // idr_epoch byte.
  void set_idr_requests(uint32_t n);
  // The phase lock's RCF snr_off (phase_driver.h).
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
  // The core's calibration session, its default sweep and the receiver width
  // for CalControl::apply. Engine thread only, between passes.
  maburgs::CalSession& calibration() { return core_.calibration(); }
  const std::vector<mabur::cal::SweepSpec>& calibration_defaults() const {
    return core_.calibration_defaults();
  }
  uint8_t calibration_width() const { return core_.calibration_width(); }
  const maburgs::GsCore& core() const { return core_; }   // tests, the replay's trace

 private:
  maburgs::GsHost make_host_();
  uint64_t now_us_for_core_() const;   // the host clock (see Opts::core_threads)
  void sleep_(int ms);                 // the host's sleep_ms (see Opts::core_threads)
  uint64_t now_ms_() const { return now_us_.load(std::memory_order_relaxed) / 1000; }

  EngineIo io_;
  const Opts opts_;
  // Newest clock seen (a pass call or an on_rx stamp). With core_threads =
  // false it is the host clock and a dwell's sleep advances it.
  std::atomic<uint64_t> now_us_{0};
  std::random_device rd_;
  // Inbound MAVLink packets (GsHost::mav_to_peer, mav_ring.h), drained one
  // at a time by the page (mav_take_inbound).
  MavRing mav_in_;
  Au cur_;
  uint64_t aus_truncated_base_ = 0;
  uint32_t idr_req_ = 0;
  std::optional<uint16_t> tlm_seen_;   // last tlm_seq whose NACK counters were summed
  uint64_t drone_nack_rx_ = 0, drone_retx_syms_ = 0, drone_retx_refused_ = 0;
  const std::vector<maburgs::LinkCard*> cards_;
  maburgs::CardRoster roster_;
  maburgs::GsHost host_;
  maburgs::GsLogs logs_;               // only cal, and only when the host gave Opts::cal_log
  maburgs::GsCore core_;               // last: built from the members above
};

}  // namespace maburgs

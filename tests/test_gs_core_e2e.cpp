// The ground station's link logic as it flies -- the real GsCore, unthreaded
// on a fake clock, over two fake cards -- against the drone's real RcAgent.
// The test is the host: it owns the clock, the cards and the air between
// the two ends, and drives the core's pass the way the daemon's loop does
// (begin_pass, the drain through on_rx, tick). Link state is read only
// through what a host sees: fill_stats, the GsHost captures and the cards.
//
// The drone side transcribes maburd where the core depends on it: the RX
// gate (our version, or a frozen DISC / T_MAV of any version; T_NACK
// dropped), agent.tick every 100 ms, a Telem built with make_telem the way
// agent_thread.cpp's send_telem fills it, and -- for the calibration tests
// -- the wall path of the MAV thread and TX writer (tests/test_cal_e2e.cpp
// transcribes the whole of it).
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <deque>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "body_gen.h"
#include "cal_control.h"
#include "cal_sweep.h"
#include "config.h"
#include "ctl_log.h"
#include "fake_link_card.h"
#include "fec_log.h"
#include "gs_core.h"
#include "gs_host.h"
#include "log_writer.h"
#include "mabur/cal_mav.h"
#include "mabur/link_key.h"
#include "mabur/mav.h"
#include "mabur/rc_proto.h"
#include "mabur/sbi.h"
#include "mabur/sw_wire.h"
#include "mav_component.h"
#include "mtest.h"
#include "probe_log.h"
#include "rc_agent.h"
#include "rc_at_version.h"
#include "refresh_requester.h"
#include "scan_log.h"
#include "telemetry.h"

namespace {

namespace rc = mabur::rc;
namespace cal = mabur::cal;
using mabur::RcAgent;
using State = maburgs::CalSession::State;

struct LoopActuator : mabur::Actuator {
  std::vector<std::vector<uint8_t>> controls;
  std::vector<bool> record_calls;
  void apply_op(const mabur::AppliedOp&) override {}
  void send_control(const std::vector<uint8_t>& b) override { controls.push_back(b); }
  bool set_bitrate_kbps(int) override { return true; }
  bool set_roi_qp(int) override { return true; }
  bool set_fps(int) override { return true; }
  void request_idr() override {}
  uint8_t ch = 0;  // the last channel the agent moved to
  void retune(uint8_t c, const char*) override { ch = c; }
  bool set_record(bool on) override {
    record_calls.push_back(on);
    return true;
  }
};

// tests/test_link_auth_e2e.cpp's drone, on the default key.
mabur::Config drone_cfg() {
  mabur::Config cfg;
  cfg.link.key = mabur::kDefaultLinkKey;
  cfg.link.failsafe_ms = 1000;
  cfg.link.rendezvous_ms = 30000;
  cfg.link.tick_ms = 100;
  cfg.link.move_confirm_ms = 2000;
  cfg.encoder.airtime_budget = 0.65;
  cfg.encoder.bitrate_min_kbps = 1000;
  cfg.encoder.bitrate_max_kbps = 20000;
  cfg.encoder.roi_threshold_kbps = 3000;
  cfg.encoder.roi_qp_low = 8;
  cfg.encoder.roi_qp_normal = 0;
  cfg.radio.channels = {136, 149, 161};
  cfg.venc.core.fps = 60;
  cfg.msp.enable = true;
  cfg.low_power.enable = true;
  cfg.low_power.bitrate_kbps = 1000;
  cfg.low_power.fps = 15;
  cfg.low_power.stale_ms = 2000;
  return cfg;
}

maburgs::Config gs_config() {
  maburgs::Config c = maburgs::load_config(MABUR_SOURCE_DIR "/gs/bundle/maburgs.default.toml");
  c.link.key = mabur::kDefaultLinkKey;  // the bundle's key file may exist on the host
  c.radio.channels = {136, 149, 161};
  c.radio.pin = 136;
  return c;
}

// As tests/test_drone_ota_e2e.cpp builds it: a ground app's HEARTBEAT.
std::vector<uint8_t> heartbeat() {
  mavlink_message_t msg;
  mavlink_msg_heartbeat_pack(255, 190, &msg, MAV_TYPE_GCS, MAV_AUTOPILOT_INVALID, 0, 0,
                             MAV_STATE_ACTIVE);
  uint8_t buf[MAVLINK_MAX_PACKET_LEN];
  const uint16_t n = mavlink_msg_to_send_buffer(buf, &msg);
  return std::vector<uint8_t>(buf, buf + n);
}

// What the host's video sink saw (tests/test_rx_path.cpp's Rec).
struct Rec {
  int begins = 0;
  std::vector<std::vector<uint8_t>> aus;
  std::vector<bool> complete;
  int n_complete() const {
    int n = 0;
    for (bool c : complete) n += c ? 1 : 0;
    return n;
  }
};

// --- the calibration drone's seams (tests/test_cal_e2e.cpp) ---------------

constexpr std::array<int8_t, 8> kTrueWalls = {63, 63, 63, 63, 44, 26, 24, 20};
constexpr int kAnchor = 53;

struct SimPower : mabur::CalSweep::PowerCtl {
  int override_idx = -1;
  bool diffs_zeroed = false;
  bool set_index_override(int idx) override {
    override_idx = idx;
    return true;
  }
  bool zero_rate_diffs() override {
    diffs_zeroed = true;
    return true;
  }
  int read_anchor_idx() override { return override_idx >= 0 ? override_idx : kAnchor; }
};

struct FakeWallCtl : mabur::CalSweep::WallCtl {
  cal::AckResult check_result = cal::AckResult::Accepted;
  cal::WallResult result = cal::WallResult::Ok;
  uint32_t measure_ms = 0;
  uint64_t t0 = 0;
  bool quiet = false;
  int steps = 0, starts = 0, finishes = 0, cancels = 0;
  uint8_t ch = 0, width = 0;
  std::vector<std::pair<uint8_t, uint8_t>> measured;
  cal::AckResult check(uint8_t, uint8_t, bool) override { return check_result; }
  void start(uint8_t channel, uint8_t bw, uint64_t now_ms) override {
    ++starts;
    t0 = now_ms;
    ch = channel;
    width = bw;
    steps = 0;
    quiet = true;
    measured.emplace_back(channel, bw);
  }
  bool step(uint64_t now_ms) override { return ++steps < 3 || now_ms < t0 + measure_ms; }
  cal::SweepDone finish() override {
    ++finishes;
    quiet = false;
    cal::SweepDone d;
    d.wall_result = result;
    d.channel = ch;
    d.bw = width;
    if (result == cal::WallResult::Ok) {
      d.walls = kTrueWalls;
      d.floor_evm_x10 = -306;
      d.anchor = kAnchor;
    }
    return d;
  }
  void cancel() override {
    if (quiet) ++cancels;
    quiet = false;
  }
};

// A wall run never reaches the capacity actuator.
struct NoCapacityCtl : mabur::CalSweep::CapacityCtl {
  bool set_point(uint8_t, uint8_t) override {
    CHECK(!"a wall run set a capacity point");
    return false;
  }
  mabur::BlastResult blast(const uint8_t*, size_t, uint32_t) override {
    CHECK(!"a wall run blasted");
    return {};
  }
};

struct CalDrone {
  mabur::CalSweep sweep{mabur::CalSweepCfg{}};
  SimPower pwr;
  NoCapacityCtl cap;
};

// The debug logs a host opens on one writer, in the build tree's scratch
// directory.
struct ScratchLogs {
  std::string dir;
  maburgs::LogWriter writer;
  maburgs::CtlLog ctl;
  maburgs::ProbeLog probe;
  maburgs::FecLog fec;
  maburgs::ScanLog scan;
  static std::string fresh_dir(const char* root) {
    ::mkdir(root, 0777);
    const std::string d = std::string(root) + "/gs_core_e2e";
    ::mkdir(d.c_str(), 0777);
    for (const char* f : {"ctl.log", "probe.log", "fec.log", "scan.log"})
      ::unlink((d + "/" + f).c_str());
    return d;
  }
  ScratchLogs(const char* root, const std::string& ctl_header)
      : dir(fresh_dir(root)),
        ctl(writer, dir, ctl_header),
        probe(writer, dir, 4),
        fec(writer, dir),
        scan(writer, dir, "channels=136,149,161 mode=pinned") {}
  maburgs::GsLogs pointers() {
    maburgs::GsLogs l;
    l.ctl = &ctl;
    l.probe = &probe;
    l.fec = &fec;
    l.scan = &scan;
    return l;
  }
};

// A debug log's rows: lines whose first field is one record letter (the
// marker line names the format instead), the second field their t_ms.
struct LogRows {
  std::vector<char> kinds;
  int n = 0, late = 0;  // late: rows stamped at or after the cut-off
  int n_of(char k) const { return static_cast<int>(std::count(kinds.begin(), kinds.end(), k)); }
};
LogRows log_rows(const std::string& path, uint64_t cutoff_ms) {
  LogRows r;
  std::ifstream f(path);
  std::string kind;
  double t_ms = 0;
  for (std::string line; std::getline(f, line);) {
    std::istringstream in(line);
    if (!(in >> kind >> t_ms) || kind.size() != 1) continue;
    ++r.n;
    r.kinds.push_back(kind[0]);
    if (t_ms >= static_cast<double>(cutoff_ms)) ++r.late;
  }
  return r;
}

// --- the rig ---------------------------------------------------------------

struct Rig {
  // The roster: n_cards_arg fake cards (1 or 2); pinned_arg false leaves
  // radio.channel auto.
  const int n_cards_arg;
  const bool pinned_arg;
  bool fast_demote_arg = false;
  bool exact_arg = false;
  FakeClock clk;
  maburgs::Config cfg = [this] {
    maburgs::Config c = gs_config();
    if (!pinned_arg) c.radio.pin.reset();
    c.link.enh_lost_demote = c.link.decide_on_loss = fast_demote_arg;
    c.link.exact_loss = exact_arg;
    return c;
  }();
  const uint8_t width = maburgs::derived_width(cfg.link);
  std::array<FakeCard, 2> cards;
  int cards_set = [this] {
    for (auto& c : cards) {
      c.ch = 136;
      c.width_mhz = width;
      c.clk = &clk;
    }
    return 0;
  }();

  // Host captures.
  std::vector<std::string> lines;
  std::vector<std::string> events;  // events.log rows
  Rec rec;
  std::vector<std::vector<uint8_t>> to_peer;
  int msp_out = 0, link_sessions = 0;
  std::vector<uint8_t> stored_channels;

  maburgs::GsHost host = make_host();
  maburgs::GsLogs logs;
  uint32_t rz_nonce_arg;
  explicit Rig(uint32_t rz_nonce = 0, int n_cards = 2, bool pinned = true,
               bool fast_demote = false, bool exact = false)
      : n_cards_arg(n_cards), pinned_arg(pinned), fast_demote_arg(fast_demote),
        exact_arg(exact),
        rz_nonce_arg(rz_nonce) {}
  maburgs::GsOpts opts = [this] {
    maburgs::GsOpts o;
    o.threaded = false;
    o.rz_nonce = rz_nonce_arg;
    return o;
  }();
  maburgs::GsCore core{cfg, 136, n_cards_arg,
                       n_cards_arg == 1 ? std::vector<maburgs::LinkCard*>{&cards[0]}
                                        : std::vector<maburgs::LinkCard*>{&cards[0], &cards[1]},
                       host, logs, opts};

  // The drone.
  mabur::Config dcfg = drone_cfg();
  LoopActuator act;
  std::unique_ptr<RcAgent> agent = std::make_unique<RcAgent>(dcfg, act);
  // The first drone has flown a while: its Telem sequence is past the
  // restart detector's tolerance, so a restart (from 0) is a step back.
  uint16_t tlm_seq = 500;
  uint32_t mav_up_counter = 0;
  uint64_t next_agent_tick = 0, next_telem = 0;
  std::vector<RcAgent::MavCheck> drone_mav_checks;
  std::unique_ptr<CalDrone> cal_drone;
  FakeWallCtl wall;

  // Knobs.
  uint8_t version = rc::RC_VERSION;  // both directions rewritten to it when not ours
  bool no_drone = false;
  // A fade: nothing crosses the air either way, but the drone keeps running
  // (its failsafe timer included).
  bool fade = false;
  int host_reports_dead = -1;  // step() reports this card dead before begin_pass
  int mute_card = -1;          // the air reaches the GS on the other card only
  bool gs_deaf = false;        // nothing reaches the GS; the drone still hears it
  bool dump_next = false;      // the next tick runs with dump_now
  // The air has channels: a card and the drone (at act.ch) hear each other
  // only on the same one.
  bool on_channels = false;

  // The air.
  std::deque<std::vector<uint8_t>> to_gs;      // drone frames, delivered next pass
  std::deque<mabur::node::RxBody> video;       // stamped bodies, delivered when due
  std::array<size_t, 2> forwarded{};           // bodies of cards[i].sent already aired
  uint16_t mac_seq = 0;
  int sends_while_radio_silent = 0;
  int fed_aus = 0;  // AUs in the last feed_video
  int blocks = 4;   // the drone's FEC blocks per radio packet
  // The next feed is a restarted drone's first video: maburd flags every
  // frame of its first second kFlagDiscont (FramePipeline::mark_discontinuity).
  bool video_discont = false;

  maburgs::GsHost make_host() {
    maburgs::GsHost h;
    h.log = [this](const std::string& l) { lines.push_back(l); };
    h.event = [this](const std::string& l) { events.push_back(l); };
    h.video.begin_frame = [this](const mabur::framewire::FrameHdr&, uint8_t, uint8_t) {
      ++rec.begins;
      rec.aus.emplace_back();
    };
    h.video.frame_data = [this](const uint8_t* d, size_t n) {
      if (!rec.aus.empty()) rec.aus.back().insert(rec.aus.back().end(), d, d + n);
    };
    h.video.end_frame = [this](bool c, const maburgs::AuLatMeta&) { rec.complete.push_back(c); };
    h.video.frame_tail = [](const uint8_t*, size_t) {};
    h.link_session_started = [this] { ++link_sessions; };
    h.mav_to_peer = [this](const uint8_t* b, size_t n) { to_peer.emplace_back(b, b + n); };
    h.msp_out = [this](const uint8_t*, size_t) { ++msp_out; };
    h.poll_cal = [] {};
    h.poll_mav = [] {};
    h.poll_ctl = [](uint64_t) {};
    h.counters = [] { return maburgs::HostCounters{}; };
    h.now_ms = [this] { return clk.now_ms(); };
    h.now_us = [this] { return clk.now_us(); };
    h.sleep_ms = [this](int ms) { clk.sleep(ms); };
    h.random_u32 = [] { return 4242u; };
    h.store_channel = [this](uint8_t ch) {
      stored_channels.push_back(ch);
      return true;
    };
    return h;
  }

  FakeCard& card(int i) { return cards[static_cast<size_t>(i)]; }

  void with_cal_drone() { cal_drone = std::make_unique<CalDrone>(); }

  // A new maburd process: a new RcAgent draws a new vtx_nonce, the Telem
  // sequence and the T_MAV_UP counter start over.
  void replace_drone() {
    act.controls.clear();
    agent = std::make_unique<RcAgent>(dcfg, act);
    tlm_seq = 0;
    mav_up_counter = 0;
    video_discont = true;
    next_agent_tick = next_telem = clk.now_ms();
  }

  // --- drone -> GS ---

  // Whatever the drone puts on the air; nothing airs while a wall
  // measurement holds the radio.
  void drone_air(const std::vector<uint8_t>& f) {
    if (wall.quiet || fade) return;
    to_gs.push_back(f);
  }
  // Drone frames at the version knob, as an older drone sends them.
  void drone_air_at_version(const std::vector<uint8_t>& f, const rc::TagCtx* mav_ctx = nullptr) {
    if (version == rc::RC_VERSION) return drone_air(f);
    if (rc::frozen_type(f.data(), f.size()) == rc::T_DISC_ACK)
      return drone_air(rc_test::ack_at_version(f, version, cfg.link.key));
    if (mav_ctx) return drone_air(rc_test::mav_at_version(f, version, cfg.link.key, *mav_ctx));
    drone_air(rc_test::untagged_at_version(f, version));
  }
  void drain_act() {
    for (auto& c : act.controls) drone_air_at_version(c);
    act.controls.clear();
  }
  void send_mav_up(const std::vector<uint8_t>& payload, rc::TagCtx ctx) {
    rc::Mav m;
    m.type = rc::T_MAV_UP;
    m.counter = mav_up_counter++;
    m.payload = payload;
    ctx.seq32 = m.counter;
    drone_air_at_version(rc::pack_mav(m, cfg.link.key, ctx), &ctx);
  }
  void send_cal(const cal::CalMsg& msg) {
    const auto ctx = agent->uplink_ctx(true);
    if (!ctx) return;
    send_mav_up(cal::encode(msg, mabur::MavComponent::sys_id(), mabur::MavComponent::comp_id(),
                            mabur::mav::kChanDroneRx),
                *ctx);
  }
  // A reply to the update-only pair's GS, as maburd's MAV thread sends one.
  void drone_reply_on_update_lane(const std::vector<uint8_t>& packet) {
    const auto ctx = agent->update_ctx();
    REQUIRE(ctx.has_value());
    send_mav_up(packet, *ctx);
  }

  // --- GS -> drone: maburd's RX gate, then the agent or the MAV thread ---

  void to_drone(std::vector<uint8_t> b, uint64_t now) {
    if (no_drone || fade) return;
    if (version != rc::RC_VERSION) {
      const int t = rc::frame_type(b.data(), b.size());
      if (t == rc::T_DISC) b = rc_test::disc_at_version(b, version, cfg.link.key);
      else if (t == rc::T_MAV)
        b = rc_test::mav_at_version(b, version, cfg.link.key, agent->update_ctx().value_or(rc::TagCtx{}));
      else b = rc_test::untagged_at_version(b, version);
    }
    const int rc_type = rc::frame_type(b.data(), b.size());
    const int frozen = rc_type >= 0 ? rc_type : rc::frozen_type(b.data(), b.size());
    if (!(rc_type >= 0 || frozen == rc::T_DISC || frozen == rc::T_MAV)) return;
    if (rc_type == rc::T_NACK) return;
    if (frozen == rc::T_MAV) return drone_mav(b, now);
    agent->on_rc_frame(b.data(), b.size(), now);
    drain_act();
  }

  void drone_mav(const std::vector<uint8_t>& b, uint64_t now) {
    rc::Mav m;
    const bool run_open = cal_drone && cal_drone->sweep.active();
    const auto v = agent->check_mav(b.data(), b.size(), &m, run_open);
    drone_mav_checks.push_back(v);
    if (!cal_drone || (v != RcAgent::MavCheck::kOk && v != RcAgent::MavCheck::kOkLatched)) return;
    if (!cal::all_packets_are_cal(m.payload.data(), m.payload.size())) return;
    for (auto& msg : cal::decode_all(m.payload.data(), m.payload.size())) {
      if (const auto* c = std::get_if<cal::SweepCmd>(&msg)) {
        cal_drone->sweep.on_cmd(*c, now, cal_drone->pwr, wall);
        if (auto a = cal_drone->sweep.take_ack()) send_cal(*a);
        (void)cal_drone->sweep.take_refused();
      } else if (const auto* ab = std::get_if<cal::Abort>(&msg)) {
        cal_drone->sweep.on_abort(*ab, now, cal_drone->pwr, wall);
      }
    }
  }

  void drone_step(uint64_t now) {
    if (no_drone) return;
    if (now >= next_agent_tick) {
      agent->tick(now, mabur::RadioHealth{});
      drain_act();
      next_agent_tick = now + 100;
    }
    if (agent->state() == RcAgent::State::LINKED && now >= next_telem) {
      next_telem = now + 100;
      mabur::TelemInputs ti;
      ti.state = static_cast<int>(agent->state());
      ti.rcf_age_ms = agent->have_feedback() ? now - agent->last_feedback_ms()
                                             : static_cast<uint64_t>(UINT16_MAX) + 1;
      if (const auto fseq = agent->last_feedback_seq()) {
        ti.rcf_seq_echo = *fseq;
        ti.rcf_seq_echo_valid = true;
      }
      ti.rcf_rx = agent->rcf_accepted();
      ti.chip_caps = rc::CAP_FRAME_WIRE | rc::CAP_TELEMETRY | rc::CAP_CALIBRATE | rc::CAP_MAVLINK;
      ti.width = width;
      drone_air_at_version(rc::pack_telem(mabur::make_telem(tlm_seq++, ti)));
    }
    if (cal_drone && cal_drone->sweep.active()) {
      cal_drone->sweep.pump(now, cal_drone->pwr, cal_drone->cap, wall);
      if (auto d = cal_drone->sweep.take_done()) send_cal(*d);
    }
  }

  // --- the host pass ---

  mabur::node::RxBody rx_body(std::vector<uint8_t> body, int card_id, uint16_t seq) {
    mabur::node::RxBody m;
    m.card_id = static_cast<uint8_t>(card_id);
    m.mono_us = clk.now_us();
    m.rssi[0] = m.rssi[1] = 60;
    m.snr[0] = m.snr[1] = 40;
    m.phy_valid = true;
    m.crc_ok = true;
    m.mac_seq = seq;
    m.rx_channel = card(card_id).channel();
    m.body = std::move(body);
    return m;
  }
  bool in_range(int c) { return !on_channels || card(c).channel() == act.ch; }
  void deliver(const mabur::node::RxBody& m) {
    if (gs_deaf) return;
    for (int c = 0; c < n_cards_arg; ++c) {
      if (c == mute_card || !in_range(c)) continue;
      mabur::node::RxBody copy = m;
      copy.card_id = static_cast<uint8_t>(c);
      copy.rx_channel = card(c).channel();
      core.on_rx(copy, clk.now_us());
    }
  }

  const std::vector<uint8_t>& first_sent() const {
    return !cards[0].sent.empty() ? cards[0].sent.front() : cards[1].sent.front();
  }
  size_t sent_total() const { return cards[0].sent.size() + cards[1].sent.size(); }
  int sent_of_type_on(int card_i, int type) const {
    int n = 0;
    for (const auto& b : cards[static_cast<size_t>(card_i)].sent)
      n += rc::frame_type(b.data(), b.size()) == type ? 1 : 0;
    return n;
  }
  int sent_of_type(int type) const { return sent_of_type_on(0, type) + sent_of_type_on(1, type); }

  // One 10 ms host pass.
  void step() {
    const uint64_t now = clk.now_ms();
    if (host_reports_dead >= 0) core.on_card_died(host_reports_dead);
    core.begin_pass(now);
    while (!to_gs.empty()) {
      deliver(rx_body(std::move(to_gs.front()), 0, mac_seq++));
      to_gs.pop_front();
    }
    while (!video.empty() && video.front().mono_us <= clk.now_us()) {
      deliver(video.front());
      video.pop_front();
    }
    // Read after the drain: a SweepDone heard in it ends the silence, and
    // the session's closing message rightly leaves in this same tick.
    const bool silent = core.calibration().radio_silent(clk.now_ms());
    const size_t sent_before = sent_total();
    core.tick(clk.now_ms(), dump_next);
    dump_next = false;
    for (int c = 0; c < n_cards_arg; ++c) {
      auto& sent = card(c).sent;
      for (; forwarded[static_cast<size_t>(c)] < sent.size(); ++forwarded[static_cast<size_t>(c)])
        if (c != mute_card && in_range(c)) to_drone(sent[forwarded[static_cast<size_t>(c)]], clk.now_ms());
    }
    drone_step(clk.now_ms());
    if (silent) sends_while_radio_silent += static_cast<int>(sent_total() - sent_before);
    clk.ms += 10;
  }

  void run_ms(uint64_t ms) {
    const uint64_t end = clk.now_ms() + ms;
    while (clk.now_ms() < end) step();
  }
  void run_until(const std::function<bool()>& done, uint64_t limit_ms) {
    const uint64_t end = clk.now_ms() + limit_ms;
    while (clk.now_ms() < end && !done()) step();
  }

  maburgs::StatsInput stats() {
    maburgs::StatsInput s;
    core.fill_stats(s, clk.now_ms());
    return s;
  }
  void link_up() {
    run_until([&] { return stats().in_session; }, 5000);
    REQUIRE(stats().in_session);
  }
  size_t lines_but_stats() const {
    size_t n = 0;
    for (const auto& l : lines) n += l.rfind("stats: ", 0) == 0 ? 0 : 1;
    return n;
  }
  // The index of the first line at or after `from` that contains `s`;
  // lines.size() when there is none.
  size_t line_at(const std::string& s, size_t from) const {
    for (size_t i = from; i < lines.size(); ++i)
      if (lines[i].find(s) != std::string::npos) return i;
    return lines.size();
  }
  bool has_line(const std::string& s) const { return line_at(s, 0) < lines.size(); }
  int count_lines(const std::string& s) const {
    int n = 0;
    for (const auto& l : lines) n += l.find(s) != std::string::npos ? 1 : 0;
    return n;
  }

  // gen_bodies(n, 10, drop_every) from now on, both cards; the last AU's
  // timeout has run when it returns. A lossy feed's AUs are twice the size, 6
  // bodies: at 3, every 2nd body lost leaves each base AU all it needs.
  void feed_video(int n, int drop_every = 0) {
    fed_aus = n;
    const uint64_t t0 = clk.now_us();
    const uint8_t flags = video_discont ? mabur::framewire::kFlagDiscont : 0;
    video_discont = false;
    for (auto m : gen_bodies(n, 10, drop_every, drop_every ? 4800 : 2400, flags, blocks)) {
      m.mono_us += t0;
      m.rx_channel = card(0).channel();
      video.push_back(std::move(m));
    }
    while (!video.empty()) step();
    run_ms(200);
  }
  // The first half of the bodies of one more AU of the last feed's stream
  // (frame_id = its AU count), delivered now.
  void feed_half_an_au() {
    std::vector<mabur::node::RxBody> half;
    for (auto& m : gen_bodies(fed_aus + 1, 10, 0, 2400, 0, blocks))
      if (m.mono_us == static_cast<uint64_t>(fed_aus) * 10000) half.push_back(std::move(m));
    half.resize(half.size() / 2);
    for (auto& m : half) {
      m.mono_us = clk.now_us();
      video.push_back(std::move(m));
    }
    step();
  }
};

}  // namespace

TEST(links_up_against_the_drone_agent) {
  Rig r;
  r.link_up();
  // The pass that opens the session sends the SESSION keep-alive DISC (its
  // timer starts at 0); the first RCF, and with it LINKED, is the next pass.
  r.step();
  CHECK(r.agent->state() == RcAgent::State::LINKED);
  CHECK(!r.stats().key_mismatch && !r.stats().version_mismatch);
  CHECK(r.has_line("maburgs: video tail -> frame wire"));
  CHECK(r.sent_of_type(rc::T_RCF) >= 1);
}

TEST(no_video_before_the_session_then_every_au_leaves_complete) {
  Rig r;
  r.feed_video(5);
  CHECK(r.rec.begins == 0);
  r.link_up();
  r.feed_video(40);  // a new encoder: AU 0 is an IDR
  CHECK(r.rec.n_complete() == 40);
  CHECK(r.rec.aus.back().size() == 2406);  // 6 header bytes + the 2400-byte payload
  CHECK(r.stats().frames_clean == 40);
}

TEST(video_flows_at_every_block_count) {
  for (int n : {1, 2, 4}) {
    Rig r;
    r.blocks = n;
    r.link_up();
    r.feed_video(40);
    CHECK(r.rec.aus.size() == 40);
    CHECK(r.rec.n_complete() == 40);
    CHECK(r.core.blocks_per_packet() == n);
    CHECK(r.core.link_health().blocks_per_packet == n);
    CHECK(r.count_lines("fec: the drone sends") == (n == 1 ? 0 : 1));  // 1 is the start
  }
}

// The spare card's visits bring in another drone's packets: stamped with the
// visited channel, or 0 for those still queued when the card retunes back.
TEST(another_drone_on_a_visited_channel_never_switches) {
  for (const auto& [own, other] : {std::pair{1, 4}, std::pair{4, 1}}) {
    Rig r;
    r.blocks = own;
    r.link_up();
    const uint64_t t0 = r.clk.now_us();
    for (auto m : gen_bodies(40, 10, 0, 2400, 0, own)) {
      m.mono_us += t0;
      r.video.push_back(std::move(m));
    }
    auto foreign = gen_bodies(40, 10, 0, 2400, 0, other);
    size_t f = 0;
    r.step();  // our first AU: visits start once linked with video
    while (!r.video.empty()) {
      for (; f < foreign.size() && foreign[f].mono_us + t0 < r.clk.now_us(); ++f) {
        auto m = r.rx_body(foreign[f].body, 1, foreign[f].mac_seq);
        m.rx_channel = f % 2 ? 149 : 0;
        r.core.on_rx(m, r.clk.now_us());
      }
      r.step();
    }
    r.run_ms(200);
    CHECK(f > foreign.size() / 2);
    CHECK(r.core.blocks_per_packet() == own);
    CHECK(r.count_lines("fec: the drone sends") == (own == 1 ? 0 : 1));
    CHECK(r.rec.aus.size() == 40);
    CHECK(r.rec.n_complete() == 40);
  }
}

// The link forms where the drone is found and hops to the pin: its count is
// followed at both ends of the way.
TEST(the_block_count_is_followed_where_the_link_goes) {
  Rig r;
  r.agent = std::make_unique<RcAgent>(r.dcfg, r.act, nullptr, /*start_ch=*/149);
  r.act.ch = 149;
  r.blocks = 4;
  r.link_up();  // the DISC finds it whatever the channel: an unthreaded scout sends none
  r.on_channels = true;
  REQUIRE(r.has_line("drone found on 149 (op 136)"));
  // The relocation is an ordinary hop: video on the pin confirms it.
  r.feed_video(300);
  CHECK(r.has_line("relocate 149 -> 136 placed"));
  REQUIRE(r.act.ch == 136 && r.card(0).channel() == 136 && r.card(1).channel() == 136);
  CHECK(r.core.blocks_per_packet() == 4);
  REQUIRE(!r.rec.complete.empty() && r.rec.aus.front().size() == 2406);
  CHECK(r.rec.complete.front() && r.rec.aus.front()[4] == 19 << 1);  // the IDR, sent on 149
  CHECK(r.rec.n_complete() > 200);
  const int complete = r.rec.n_complete();
  r.blocks = 2;
  r.video_discont = true;
  r.feed_video(10);
  CHECK(r.core.blocks_per_packet() == 2);
  CHECK(r.rec.n_complete() == complete + 10);
}

// A source that never stamps a channel (a replay) is followed.
TEST(video_without_a_channel_stamp_is_followed) {
  Rig r;
  r.link_up();
  for (auto m : gen_bodies(10, 10, 0, 2400, 0, 2)) {
    m.mono_us += r.clk.now_us();
    m.rx_channel = 0;
    r.core.on_rx(m, r.clk.now_us());
  }
  CHECK(r.core.blocks_per_packet() == 2);
  CHECK(r.rec.n_complete() == 10);
}

TEST(record_wish_and_refresh_request_reach_the_drone) {
  Rig r;
  r.link_up();
  r.core.set_rec_wish(rc::kRecKnown | rc::kRecOn);
  r.run_ms(500);
  REQUIRE(!r.act.record_calls.empty());
  CHECK(r.act.record_calls.back());
  const char* reason =
      maburgs::RefreshRequester::reason_name(maburgs::RefreshRequester::Reason(0));
  r.core.player_refresh(reason, r.clk.now_ms());
  CHECK(r.has_line(std::string("maburgs: refresh request from the player: ") + reason));
  r.core.player_refresh("nonsense", r.clk.now_ms());
  CHECK(r.has_line("maburgs: unknown refresh reason from the player: nonsense"));
  CHECK(r.stats().refresh.c.requests >= 1);
}

TEST(wall_calibration_runs_to_done_with_the_air_silent) {
  Rig r;
  r.with_cal_drone();
  r.link_up();
  r.run_ms(500);  // caps arrive in Telem
  std::string reply;
  REQUIRE(maburgs::CalControl::apply("start power20", r.core.calibration(), &reply,
                                     r.core.calibration_defaults(), r.core.calibration_width()));
  r.run_until([&] {
    const auto s = r.core.calibration().state();
    return s == State::Done || s == State::Failed;
  }, 60000);
  CHECK(r.core.calibration().state() == State::Done);
  CHECK(r.wall.starts == 1);
  REQUIRE(!r.wall.measured.empty());
  CHECK(r.wall.measured.front() == std::make_pair(uint8_t{136}, uint8_t{20}));
  CHECK(r.sends_while_radio_silent == 0);
  CHECK(r.has_line("maburgs: calibration started -> "));
}

TEST(version_mismatch_opens_only_the_update_lane) {
  Rig r;
  r.version = rc::RC_VERSION - 1;
  r.run_until([&] { return r.stats().version_mismatch; }, 5000);
  REQUIRE(r.stats().version_mismatch);
  CHECK(!r.stats().in_session);
  CHECK(r.has_line("VERSION MISMATCH -- drone RC"));
  CHECK(r.sent_of_type(rc::T_RCF) == 0);
  const auto hb = heartbeat();
  r.core.mavlink_tunnel().push_outbound(hb.data(), hb.size());
  r.run_ms(200);
  // The heartbeat is not update-lane, so the tunnel drops it; what the
  // drone verifies under the update pair is the GS's ident request.
  CHECK(r.core.mavlink_tunnel().stats().drop_not_update == 1);
  REQUIRE(!r.drone_mav_checks.empty());
  CHECK(r.drone_mav_checks.back() == RcAgent::MavCheck::kOkUpdate);
  r.drone_reply_on_update_lane(hb);
  r.run_ms(50);
  REQUIRE(r.to_peer.size() == 1);
  CHECK(r.to_peer[0] == hb);
}

TEST(a_dead_card_moves_tx_to_the_other) {
  Rig r;
  r.link_up();
  r.run_ms(1000);
  const int tx = r.stats().tx_card, other = 1 - tx;
  r.card(tx).is_alive = false;
  r.host_reports_dead = tx;
  r.mute_card = tx;
  const int rcfs_before = r.sent_of_type_on(other, rc::T_RCF);
  r.run_ms(5000);
  CHECK(r.stats().tx_card == other);
  // RCFs, not just sends: the SESSION keep-alive DISC goes to both cards.
  CHECK(r.sent_of_type_on(other, rc::T_RCF) > rcfs_before);
  CHECK(r.stats().in_session);
}

TEST(live_sets_reach_the_link) {
  Rig r;
  r.link_up();
  maburgs::Config c = r.cfg;
  c.link.static_mcs = 2;
  c.link.static_bw = 20;
  r.core.set_static(c);
  r.run_ms(1000);
  CHECK(r.stats().op.mcs == 2);
  r.core.set_nack(!r.cfg.link.nack.enable);
  CHECK(r.stats().nack.enabled == !r.cfg.link.nack.enable);
  CHECK(r.core.pin_refusal(99).has_value());  // not in radio.channels
}

TEST(logs_can_be_swapped_between_ticks) {
  Rig r;
  uint64_t t_clear = 0;
  r.link_up();
  {
    ScratchLogs l(MABUR_TEST_SCRATCH_DIR, r.core.ctl_header());
    r.logs = l.pointers();
    r.run_ms(2500);
    t_clear = r.clk.now_ms();
    r.logs = {};
    r.run_ms(100);
  }  // logs and writer destroyed, files closed
  r.run_ms(1000);
  const std::string dir = std::string(MABUR_TEST_SCRATCH_DIR) + "/gs_core_e2e/";
  const LogRows ctl = log_rows(dir + "ctl.log", t_clear);
  CHECK(ctl.n > 0);          // rows, not just the header line
  CHECK(ctl.late == 0);      // none written after the pointers were cleared
  const LogRows scan = log_rows(dir + "scan.log", t_clear);
  CHECK(scan.n_of('V') > 0);
  CHECK(scan.late == 0);
}

// maburgs opens and closes its debug-log session from poll_ctl (a live
// debug_log.enable), inside tick: it nulls the pointers, then frees the logs.
// Here the logs are freed in the next poll_ctl, so a row written through a
// pointer the core held past the null lands in the file (a late row) rather
// than in freed memory.
TEST(logs_can_be_opened_and_closed_from_a_host_callback) {
  Rig r;
  r.link_up();
  std::unique_ptr<ScratchLogs> l;
  bool open = true, close = false;
  uint64_t t_close = 0;
  r.host.poll_ctl = [&](uint64_t now_ms) {
    if (open) {
      l = std::make_unique<ScratchLogs>(MABUR_TEST_SCRATCH_DIR, r.core.ctl_header());
      r.logs = l->pointers();
      open = false;
    } else if (close) {
      t_close = now_ms;
      r.logs = {};
      close = false;
    } else if (l && !r.logs.ctl) {
      l.reset();  // the writer flushes and closes the files
    }
  };
  r.run_ms(2500);
  REQUIRE(l != nullptr);
  close = true;
  r.dump_next = true;  // the closing tick also writes a ctl.log S row after poll_ctl
  r.step();
  r.step();
  REQUIRE(l == nullptr);
  r.run_ms(1000);
  const std::string dir = std::string(MABUR_TEST_SCRATCH_DIR) + "/gs_core_e2e/";
  const LogRows ctl = log_rows(dir + "ctl.log", t_close);
  CHECK(ctl.n > 0);
  CHECK(ctl.late == 0);
  const LogRows scan = log_rows(dir + "scan.log", t_close);
  CHECK(scan.n_of('V') > 0);
  CHECK(scan.late == 0);
}

// A restart quick enough to answer the SESSION keep-alive inside
// link_lost_ms: the GS adopts the new drone without leaving SESSION.
TEST(drone_restart_drops_the_half_frame_and_relinks) {
  Rig r;
  r.link_up();
  r.feed_video(10);
  r.feed_half_an_au();
  REQUIRE(r.rec.begins == 11);  // the half frame is being assembled
  const int complete = r.rec.n_complete();
  r.replace_drone();  // a new RcAgent: a new vtx_nonce, tlm_seq from 0
  r.run_ms(3000);     // the old session's failsafe and the half frame's timeout
  CHECK(r.rec.n_complete() == complete);  // the half frame never left as complete
  REQUIRE(r.rec.complete.size() == 11);
  CHECK(!r.rec.complete.back());  // it ended, as an incomplete AU
  r.run_until([&] {
    return r.agent->state() == RcAgent::State::LINKED && r.stats().in_session;
  }, 30000);
  REQUIRE(r.stats().in_session);
  r.feed_video(10);
  CHECK(r.rec.n_complete() > complete);  // video flows under the new session
  CHECK(r.link_sessions == 2);  // link_up and the new drone
}

TEST(drone_restart_with_another_block_count_relinks_with_video) {
  Rig r;
  std::string probe_log;
  {
    ScratchLogs l(MABUR_TEST_SCRATCH_DIR, r.core.ctl_header());
    r.logs = l.pointers();
    probe_log = l.dir + "/probe.log";
    r.link_up();
    r.feed_video(10);
    REQUIRE(r.rec.n_complete() == 10);
    r.blocks = 1;
    r.replace_drone();
    r.run_ms(3000);  // the old session's failsafe
    r.run_until([&] {
      return r.agent->state() == RcAgent::State::LINKED && r.stats().in_session;
    }, 30000);
    REQUIRE(r.stats().in_session);
    r.feed_video(10);
    // This drone sends no probes, and the header waits for the next row.
    r.logs.probe->row(1, 1, 0, 20, 0, 1, 1, 30, 30, -24, -24, 1);
    r.logs = {};
  }
  CHECK(r.link_sessions == 2);
  CHECK(r.rec.aus.size() == 20);
  CHECK(r.rec.n_complete() == 20);
  CHECK(r.core.blocks_per_packet() == 1);
  CHECK(r.count_lines("fec: the drone sends 4 block(s) per packet") == 1);
  CHECK(r.count_lines("fec: the drone sends 1 block(s) per packet") == 1);
  std::ifstream f(probe_log);
  std::string header;
  for (std::string line; std::getline(f, line);)
    if (line.rfind("probelog ", 0) == 0) header = line;
  CHECK(header == "probelog 3 bpb=1");
}

// The hop verdict's recovered count (scan.log V rows) is in 332 B blocks: one
// repaired packet of a 1-block drone counts as 4.
TEST(hop_verdict_counts_recovered_in_small_blocks) {
  Rig r;
  r.blocks = 1;
  std::string scan_log;
  {
    ScratchLogs l(MABUR_TEST_SCRATCH_DIR, r.core.ctl_header());
    r.logs = l.pointers();
    scan_log = l.dir + "/scan.log";
    r.link_up();
    r.feed_video(120, /*drop_every=*/7);
    r.logs = {};
  }
  std::ifstream f(scan_log);
  int with_repairs = 0;
  for (std::string line; std::getline(f, line);) {
    std::istringstream in(line);
    std::string kind, t, verdict, evidence, ref, loss;
    unsigned recovered = 0;
    if (!(in >> kind >> t >> verdict >> evidence >> ref >> loss >> recovered) || kind != "V") continue;
    CHECK(recovered % 4 == 0);
    with_repairs += recovered > 0 ? 1 : 0;
  }
  CHECK(with_repairs > 0);
}

// Two drones in range with different counts switch the decoder on nearly
// every packet; the log line comes once a second.
TEST(rapid_block_switches_log_once_a_second) {
  Rig r;
  r.link_up();
  auto a = gen_bodies(150, 10, 0, 2400, 0, 4), b = gen_bodies(150, 10, 0, 2400, 0, 2);
  const uint64_t t0 = r.clk.now_us();
  for (size_t i = 0; i < std::min(a.size(), b.size()); ++i) {
    const uint64_t t = t0 + a[i].mono_us;
    for (auto* m : {&a[i], &b[i]}) {
      m->mono_us = t;
      r.video.push_back(std::move(*m));
    }
  }
  while (!r.video.empty()) r.step();
  CHECK(r.count_lines("fec: the drone sends") == 2);  // 1.5 s of switches
}

// A drone silent for longer than link_lost_ms (a maburd restart): the link
// drops to BEACONING, the video tail goes off and on again.
TEST(a_silent_drone_restart_drops_the_session_and_relinks) {
  Rig r;
  r.link_up();
  r.feed_video(10);
  r.feed_half_an_au();
  REQUIRE(r.rec.begins == 11);  // the half frame is being assembled
  const int complete = r.rec.n_complete();
  const size_t at_silence = r.lines.size();
  r.no_drone = true;  // the old maburd is gone: it neither hears nor sends
  r.run_ms(1500);     // past link_lost_ms
  const size_t off = r.line_at("maburgs: video tail -> off (no session)", at_silence);
  REQUIRE(off < r.lines.size());
  CHECK(!r.stats().in_session);
  r.replace_drone();
  r.no_drone = false;
  r.run_until([&] {
    return r.agent->state() == RcAgent::State::LINKED && r.stats().in_session;
  }, 30000);
  REQUIRE(r.stats().in_session);
  CHECK(r.line_at("maburgs: video tail -> frame wire", off) < r.lines.size());
  CHECK(r.rec.n_complete() == complete);  // the half frame never left as complete
  REQUIRE(r.rec.complete.size() == 11);
  CHECK(!r.rec.complete.back());
  r.feed_video(10);
  CHECK(r.rec.n_complete() > complete);  // video flows under the new session
  CHECK(r.link_sessions == 2);  // link_up and the new drone
}

// A fade shorter than the drone's failsafe: the GS falls to BEACONING after
// link_lost_ms, the drone stays LINKED and answers with the same vtx_nonce.
TEST(a_short_fade_keeps_the_link_session) {
  Rig r;
  r.dcfg.link.failsafe_ms = 3000;  // the shipped default
  r.replace_drone();
  r.link_up();
  r.run_until([&] { return r.agent->state() == RcAgent::State::LINKED; }, 5000);
  REQUIRE(r.agent->state() == RcAgent::State::LINKED);
  REQUIRE(r.link_sessions == 1);
  r.fade = true;
  r.run_ms(1500);  // past link_lost_ms, inside the drone's failsafe_ms
  CHECK(!r.stats().in_session);
  CHECK(r.agent->state() == RcAgent::State::LINKED);
  r.fade = false;
  r.run_until([&] { return r.stats().in_session; }, 10000);
  REQUIRE(r.stats().in_session);
  CHECK(r.link_sessions == 1);
}

// A fade past the drone's failsafe_ms: the drone drops its session, so the
// same GS re-links under a fresh vtx_nonce, a new link session.
TEST(a_fade_past_the_drone_failsafe_starts_a_new_link_session) {
  Rig r;
  r.dcfg.link.failsafe_ms = 3000;
  r.replace_drone();
  r.link_up();
  r.run_until([&] { return r.agent->state() == RcAgent::State::LINKED; }, 5000);
  REQUIRE(r.agent->state() == RcAgent::State::LINKED);
  REQUIRE(r.link_sessions == 1);
  r.fade = true;
  r.run_ms(4000);
  CHECK(!r.stats().in_session);
  CHECK(r.agent->state() == RcAgent::State::FAILSAFE);
  r.fade = false;
  r.run_until([&] { return r.stats().in_session; }, 10000);
  REQUIRE(r.stats().in_session);
  CHECK(r.link_sessions == 2);
}

TEST(unlinked_core_only_beacons) {
  Rig r;
  r.no_drone = true;
  r.run_ms(1000);  // the cards' caps lines and the first beacons
  const size_t lines = r.lines_but_stats();
  r.run_ms(9000);
  CHECK(r.sent_total() > 0);
  CHECK(r.sent_total() == static_cast<size_t>(r.sent_of_type(rc::T_DISC)));
  CHECK(r.lines_but_stats() == lines);  // the 1 Hz stats line runs whatever the link
  CHECK(r.rec.begins == 0);
}

TEST(reads_follow_the_link) {
  Rig r; r.link_up(); r.run_ms(1500);
  CHECK(r.core.vrx_controller().peer_acked());
  REQUIRE(r.core.telem().has_value());
  CHECK(r.core.telem_rx_ms() > 0);
  CHECK(r.core.parameters().client().state().linked);
  const auto tx = r.core.tx_counts();
  CHECK(tx.sends == r.card(0).sent.size() + r.card(1).sent.size());
  CHECK(tx.rcf == r.sent_of_type(rc::T_RCF));
  CHECK(tx.rcf >= 1);
  CHECK(tx.nack == r.sent_of_type(rc::T_NACK));
  // The ladder input is per tick window: NaN once a window holds no frames,
  // so look at it while the bodies (snr 40) are still arriving.
  const uint64_t t0 = r.clk.now_us();
  for (auto m : gen_bodies(20, 10, 0, 2400, 0)) {
    m.mono_us += t0;
    m.rx_channel = r.card(0).channel();
    r.video.push_back(std::move(m));
  }
  bool snr_seen = false;
  while (!r.video.empty()) {
    r.step();
    snr_seen = snr_seen || !std::isnan(r.core.link_health().rf_snr_db);
  }
  CHECK(snr_seen);
}

TEST(rz_nonce_pins_the_first_disc) {
  Rig r(/*rz_nonce=*/7); r.no_drone = true; r.run_ms(1500);
  REQUIRE(r.sent_total() > 0);
  const auto disc = rc::parse_disc(r.first_sent().data(), r.first_sent().size());
  REQUIRE(disc.has_value());
  CHECK(disc->vrx_nonce == 7);
}

TEST(param_refresh_starts_a_list_round) {
  Rig r; r.link_up(); r.run_ms(500);
  // The rig's drone answers no parameter requests, so the list is still
  // Pending and ParamClient::refresh leaves seq() as it is: count the list
  // request it sends instead.
  REQUIRE(r.core.parameters().client().state().list == maburgs::ParamListState::Pending);
  const uint64_t tx = r.core.parameters().client().stats().tx;
  r.core.param_refresh(r.clk.now_ms());
  CHECK(r.core.parameters().client().stats().tx == tx + 1);
}

// Every video AU's begin reaches the ladder's probe tracker: with a probe
// commanded (the ladder starts at rung 0, below its top), each AU books the
// probe's expected blocks.
TEST(probe_expectation_wired_from_frame_stream) {
  Rig r;
  r.link_up();
  r.feed_video(60);
  const auto s = r.stats();
  REQUIRE(s.probe.on);
  CHECK(s.probe.exp > 0);
}

// A version-mismatched drone counts as found: the channel search stops on
// it, so the spare card stops retuning onto the other members. Without a
// drone the same rig keeps searching.
TEST(version_mismatch_stops_the_search) {
  auto retunes_after = [](bool drone) {
    Rig r;
    r.version = rc::RC_VERSION - 1;
    r.no_drone = !drone;
    r.run_ms(3000);
    if (drone) REQUIRE(r.stats().version_mismatch);
    for (auto& c : r.cards) c.calls.clear();
    r.run_ms(10000);
    int n = 0;
    for (auto& c : r.cards)
      for (auto& call : c.calls) n += call.rfind("retune", 0) == 0 ? 1 : 0;
    return n;
  };
  CHECK(retunes_after(false) > 0);
  CHECK(retunes_after(true) == 0);
}

// ---- the software NACK: base-layer seqs the FEC cannot repair are asked
// back over a direct, tagged T_NACK (the drone's gate drops them here) ----

namespace {
std::vector<rc::Nack> nacks_on(const Rig& r) {
  std::vector<rc::Nack> out;
  for (const auto& c : r.cards)
    for (const auto& b : c.sent)
      if (rc::frame_type(b.data(), b.size()) == rc::T_NACK)
        if (auto n = rc::parse_nack(b.data(), b.size())) out.push_back(*n);
  return out;
}
const std::vector<uint8_t>* first_nack_frame(const Rig& r) {
  for (const auto& c : r.cards)
    for (const auto& b : c.sent)
      if (rc::frame_type(b.data(), b.size()) == rc::T_NACK) return &b;
  return nullptr;
}
void clear_sent(Rig& r) {
  for (auto& c : r.cards) c.sent.clear();
  r.forwarded = {};
}
// The wire seqs the NACKs sent so far name.
std::vector<uint32_t> nacked_seqs(const Rig& r) {
  std::vector<uint32_t> out;
  for (const auto& n : nacks_on(r))
    for (int i = 0; i < n.n; ++i)
      for (uint32_t k = 0; k < 32; ++k)
        if (n.e[i].bitmap & (1u << k)) out.push_back(n.e[i].first_seq + k);
  return out;
}
// The base-layer source seqs one body carries.
std::vector<uint32_t> base_seqs(const mabur::node::RxBody& m) {
  std::vector<uint32_t> out;
  if (mabur::sbi_peek_stream_id(m.body.data(), m.body.size()) != 0) return out;
  const auto u = mabur::sbi_unpack(m.body.data(), m.body.size(),
                                   mabur::sbi_peek_block_payload(m.body.data(), m.body.size()));
  for (const auto& env : u.survivors) {
    mabur::sw::SwHeader h;
    if (mabur::sw::parse_header(env.data(), env.size(), &h) && !h.repair) out.push_back(h.seq);
  }
  return out;
}
// A pinned rung: the ladder's util stays 0, so the NACK's stop rule never
// decides what these tests look at.
void pin_rung(Rig& r) {
  maburgs::Config c = r.cfg;
  c.link.static_mcs = 2;
  c.link.static_bw = 20;
  r.core.set_static(c);
}
}  // namespace

static void check_nack_requests_unrepairable_base_loss(int blocks) {
  Rig r;
  r.blocks = blocks;
  REQUIRE(r.cfg.link.nack.enable);
  r.link_up();
  // Every 2nd body gone: 50 % loss against 0.5 overhead leaves holes no
  // repair fills, so they age past settle and get requested.
  r.feed_video(120, /*drop_every=*/2);
  const auto nacks = nacks_on(r);
  REQUIRE(!nacks.empty());
  CHECK(nacks[0].counter == 1);
  CHECK(nacks[0].sid == 0);
  CHECK(nacks[0].n >= 1);
  // Tagged as the drone verifies it: the session nonces, the counter as seq32.
  const auto* f = first_nack_frame(r);
  REQUIRE(f != nullptr);
  rc::TagCtx ctx = r.core.vrx_controller().session_ctx();
  ctx.seq32 = nacks[0].counter;
  CHECK(rc::verify_control(f->data(), f->size(), r.cfg.link.key, ctx));
  if (nacks.size() > 1) CHECK(nacks[1].counter == 2);
  CHECK(r.core.tx_counts().nack == nacks.size());
}
TEST(nack_requests_unrepairable_base_loss_with_a_tagged_counter_from_1) {
  check_nack_requests_unrepairable_base_loss(4);
}
TEST(nack_requests_unrepairable_base_loss_at_one_block) {
  check_nack_requests_unrepairable_base_loss(1);
}

// After a long base outage the NACK asks back 64 packets, whatever they hold.
TEST(nack_looks_back_64_packets_at_every_block_count) {
  for (int n : {1, 2, 4}) {
    Rig r;
    pin_rung(r);
    r.link_up();
    const uint64_t t0 = r.clk.now_us();
    constexpr uint64_t kLostFrom = 400'000, kLostTo = 1'000'000;  // 30 base AUs, 4 packets each
    uint32_t newest_after = 0;  // the newest seq once the first AU after the outage is in
    for (auto m : gen_bodies(140, 10, 0, 4800, 0, n)) {
      const auto seqs = base_seqs(m);
      const bool base = mabur::sbi_peek_stream_id(m.body.data(), m.body.size()) == 0;
      if (base && m.mono_us >= kLostFrom && m.mono_us < kLostTo) continue;
      if (m.mono_us == kLostTo && !seqs.empty()) newest_after = seqs.back();
      m.mono_us += t0;
      r.video.push_back(std::move(m));
    }
    r.run_until([&] { return !nacks_on(r).empty(); }, 2000);
    const auto asked = nacked_seqs(r);
    REQUIRE(!asked.empty());
    CHECK(newest_after - asked.front() == 64u * static_cast<uint32_t>(n));
  }
}

// The tracker holds seqs of the decoder a switch replaces; the restarted
// drone never sent those, so none is asked for.
TEST(nack_forgets_the_old_seqs_on_a_block_switch) {
  Rig r;
  pin_rung(r);
  r.link_up();
  // Every 2nd body lost up to the last AU, a base one: its holes are waiting
  // to be asked for when the other drone's first packet lands 10 ms later.
  auto old_feed = gen_bodies(41, 10, 2, 4800, 0, 4);
  std::vector<uint32_t> old_seqs;
  for (const auto& m : old_feed)
    for (uint32_t s : base_seqs(m)) old_seqs.push_back(s);
  REQUIRE(!old_seqs.empty());
  // An encoder starts at a random seq. One behind the old seqs is the case
  // that asks: the new decoder takes them for packets yet to come.
  std::vector<mabur::node::RxBody> new_feed;
  do {
    new_feed = gen_bodies(41, 10, 2, 4800, 0, 1);
  } while (static_cast<int32_t>(old_seqs.front() - base_seqs(new_feed.front()).at(0)) < 10'000);
  const uint64_t t0 = r.clk.now_us();
  for (auto& m : old_feed) m.mono_us += t0;
  for (auto& m : new_feed) m.mono_us += t0 + 410'000;
  for (auto* feed : {&old_feed, &new_feed})
    for (auto& m : *feed) r.video.push_back(std::move(m));

  r.run_until([&] { return r.core.blocks_per_packet() == 4; }, 1000);
  while (r.core.blocks_per_packet() == 4) {
    REQUIRE(!r.video.empty());
    clear_sent(r);
    r.step();
  }
  REQUIRE(r.core.blocks_per_packet() == 1);
  while (!r.video.empty()) r.step();
  const auto asked = nacked_seqs(r);
  CHECK(!asked.empty());
  for (uint32_t s : asked)
    CHECK(static_cast<int32_t>(s - old_seqs.front()) < -1000);
}

// events.log is what a flight is analysed from: the air's MCS, what each tick
// did to base and enhance frames, and every NACK with its outcome.
TEST(event_rows_cover_a_lossy_stretch) {
  Rig r(0, 2, true, /*fast_demote=*/true);
  r.link_up();
  r.feed_video(120, /*drop_every=*/2);
  // That only ever holes the base: now every other enhance body is lost.
  int enh = 0;
  for (auto m : gen_bodies(60, 10, 0)) {
    if (mabur::sbi_peek_stream_id(m.body.data(), m.body.size()) == 1 && ++enh % 2) continue;
    m.mono_us += r.clk.now_us();
    m.rx_channel = r.card(0).channel();
    r.video.push_back(std::move(m));
  }
  while (!r.video.empty()) r.step();
  std::map<char, int> n;
  int nack_sends = 0;
  for (const auto& e : r.events) {
    ++n[e[0]];
    nack_sends += e[0] == 'C' && e.find(" nack ") != std::string::npos;
  }
  CHECK(n['D'] > 0);
  CHECK(n['M'] > 0);
  CHECK(n['F'] > 0);
  CHECK(n['Y'] > 0);
  CHECK(n['N'] == static_cast<int>(nacks_on(r).size()));
  CHECK(nack_sends == n['N']);
}

// SPIKE exact loss: a hole the frame's own repairs cover is never asked for,
// and a frame that cannot heal is asked for and logged as dead.
TEST(exact_loss_asks_only_for_frames_that_cannot_heal) {
  Rig r(0, 2, true, /*fast_demote=*/true, /*exact=*/true);
  r.blocks = 1;   // the record reads one block per packet
  r.link_up();
  r.feed_video(120, /*drop_every=*/10);
  CHECK(nacks_on(r).empty());
  int dead = 0;
  for (const auto& e : r.events) dead += e[0] == 'X';
  CHECK(dead == 0);
  r.feed_video(120, /*drop_every=*/2);
  CHECK(!nacks_on(r).empty());
  for (const auto& e : r.events) dead += e[0] == 'X';
  CHECK(dead > 0);
  CHECK(r.core.ledger().late_packets() == 0);
  CHECK(r.core.ledger().lost_packets() > 0);
}

TEST(nack_off_never_sends_one) {
  Rig r;
  r.core.set_nack(false);
  r.link_up();
  r.feed_video(120, /*drop_every=*/2);
  CHECK(r.sent_of_type(rc::T_NACK) == 0);
}

// The drone takes counter > last under one vtx nonce and starts over only on
// a new one: the GS's counter continues over a same-drone re-link and
// restarts at 1 for a new drone.
TEST(nack_counter_continues_over_a_same_nonce_relink_and_restarts_on_a_new_nonce) {
  Rig r;
  r.link_up();
  r.feed_video(120, 2);
  REQUIRE(!nacks_on(r).empty());
  const uint32_t nonce = r.core.vrx_controller().session_ctx().vtx_nonce;
  // The GS hears nothing past link_lost_ms: its session drops, while the
  // drone, still LINKED on our last RCFs, answers the next DISC with the
  // same nonce.
  r.gs_deaf = true;
  r.run_ms(1100);
  REQUIRE(!r.stats().in_session);
  r.gs_deaf = false;
  r.link_up();
  REQUIRE(r.core.vrx_controller().session_ctx().vtx_nonce == nonce);
  // Clean video first: the first run's loss left the ladder's util above
  // down_util, where the NACK's stop rule asks for nothing.
  r.feed_video(100);
  const uint32_t c1 = nacks_on(r).back().counter;   // the last one sent, whenever
  clear_sent(r);
  r.feed_video(120, 2);
  const auto second_run = nacks_on(r);
  REQUIRE(!second_run.empty());
  CHECK(second_run[0].counter == c1 + 1);
  // A new drone (new vtx nonce): the count starts over.
  r.no_drone = true;
  r.run_ms(1500);
  r.replace_drone();
  r.no_drone = false;
  r.run_until([&] {
    return r.agent->state() == RcAgent::State::LINKED && r.stats().in_session;
  }, 30000);
  REQUIRE(r.stats().in_session);
  r.feed_video(100);
  clear_sent(r);
  r.feed_video(120, 2);
  const auto third_run = nacks_on(r);
  REQUIRE(!third_run.empty());
  CHECK(third_run[0].counter == 1);
  const auto* f = first_nack_frame(r);
  REQUIRE(f != nullptr);
  rc::TagCtx ctx = r.core.vrx_controller().session_ctx();
  ctx.seq32 = 1;
  CHECK(rc::verify_control(f->data(), f->size(), r.cfg.link.key, ctx));
}

// The scout's send gate (ChannelCore::may_send) drops a control frame in
// GsCore's one send path before anything counts it: one card, auto, so the
// boot scout owns the card while the pick is open, and a session opened
// from an ack makes RCFs due to that card. They are built and dropped: no
// RCF on the card, nothing in tx_counts(), and no RTT stamp, so a Telem
// echoing one yields no RTT sample.
TEST(a_frame_the_scout_gate_drops_is_neither_counted_nor_rtt_stamped) {
  Rig r(/*rz_nonce=*/7, /*n_cards=*/1, /*pinned=*/false);
  r.no_drone = true;
  r.run_ms(100);
  // The core's DISCs are stamped but never reach the scouting card, so the
  // ack answers whichever stamped DISC seq is current, as a drone's would.
  for (uint16_t seq = 1; seq <= 200; ++seq) {
    rc::DiscAck ack;
    ack.vrx_nonce = 7;
    ack.vtx_nonce = 1;
    ack.channel = 136;
    ack.seq = seq;
    r.to_gs.push_back(rc::pack_disc_ack(ack, r.cfg.link.key));
  }
  r.step();
  REQUIRE(r.stats().in_session);
  const uint16_t seq0 = r.core.vrx_controller().rcf_seq();
  r.run_ms(300);
  r.dump_next = true;  // a stats line now, with the scout gate's count
  r.step();
  REQUIRE(r.stats().in_session);
  CHECK(r.core.vrx_controller().rcf_seq() != seq0);   // RCFs were built...
  CHECK(r.sent_of_type(rc::T_RCF) == 0);              // ...and none reached the card
  CHECK(r.core.tx_counts().rcf == 0);
  CHECK(r.core.tx_counts().sends == r.sent_total());
  CHECK(r.has_line("scoutgate="));
  rc::Telem tm;
  tm.tlm_seq = 1;
  tm.flags = 0x08;  // rcf_seq_echo valid
  tm.rcf_seq_echo = r.core.vrx_controller().rcf_seq();
  tm.rcf_age_ms = 0;
  r.to_gs.push_back(rc::pack_telem(tm));
  r.step();
  REQUIRE(r.core.telem().has_value());
  CHECK(!r.core.rtt().has_rtt());
}

MTEST_MAIN

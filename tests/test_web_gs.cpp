// WebGs (web/src/web_gs.h): the browser GS's host of GsCore. Pins what the
// page sees -- Stats and stats_json, params_json, AUs, the OSD, the
// MAVLink ring, the CHANNEL store -- and that every page request reaches
// the core. The link rules themselves are the core's (test_gs_core_e2e.cpp,
// test_channel_core.cpp, test_param_host.cpp); the spotter's tests are in
// test_spotter.cpp.
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <memory>
#include <optional>
#include <stdexcept>

#include "body_gen.h"
#include "fake_link_card.h"
#include "mav_ring.h"
#include "mtest.h"
#include "param_client.h"
#include "web_gs.h"
#include "mabur/config_params.h"
#include "mabur/mav.h"
#include "mabur/msp_dp.h"
#include "mabur/msp_source.h"
#include "mabur/param_value.h"
#include "osd_screen.h"
#include "rc_at_version.h"
using namespace webgs;

namespace {
// One body as its own batch: the drain stamp is the body's own.
void rx(Engine& g, const mabur::node::RxBody& m) { g.on_rx(m, m.mono_us); }
maburgs::Config cfg() {
  return maburgs::load_config(MABUR_SOURCE_DIR "/gs/bundle/maburgs.default.toml");
}
mabur::node::RxBody rc_body(std::vector<uint8_t> wire, uint64_t mono_us, uint8_t rx_ch = 0) {
  mabur::node::RxBody m;
  m.card_id = 0;
  m.mono_us = mono_us;
  m.crc_ok = true;
  m.phy_valid = true;
  m.rx_channel = rx_ch;
  m.body = std::move(wire);
  return m;
}
// A wire-exact MAVLink 2 heartbeat (as the drone's component would send),
// for feeding the web core's T_MAV_UP rc-sink branch.
std::vector<uint8_t> mav_heartbeat_bytes(uint8_t sysid, uint8_t compid) {
  mavlink_message_t msg;
  mavlink_msg_heartbeat_pack(sysid, compid, &msg, MAV_TYPE_GCS, MAV_AUTOPILOT_INVALID, 0, 0,
                             MAV_STATE_ACTIVE);
  uint8_t buf[MAVLINK_MAX_PACKET_LEN];
  const uint16_t n = mavlink_msg_to_send_buffer(buf, &msg);
  return std::vector<uint8_t>(buf, buf + n);
}
// A PARAM_EXT_VALUE packet from the drone (1/191), as test_mav_tunnel.cpp's
// param_ext_value_bytes but with a real id/count/index.
std::vector<uint8_t> param_ext_value_pkt(const char* id, uint8_t type, const char wire[128],
                                          uint16_t count, uint16_t index) {
  char id16[16] = {};
  std::strncpy(id16, id, 16);
  mavlink_message_t msg;
  mavlink_msg_param_ext_value_pack(1, 191, &msg, id16, wire, type, count, index);
  uint8_t buf[MAVLINK_MAX_PACKET_LEN];
  const uint16_t n = mavlink_msg_to_send_buffer(buf, &msg);
  return std::vector<uint8_t>(buf, buf + n);
}
std::vector<uint8_t> venc_mode_value_pkt() {
  char wire[128] = {};
  std::strncpy(wire, "60@1920x1080/binned", sizeof wire);
  return param_ext_value_pkt(
      "VENC_MODE", mabur::cfgparam::mav_type(mabur::cfgparam::Type::Str), wire,
      mabur::cfgparam::kCount, static_cast<uint16_t>(mabur::cfgparam::kVencModeRow));
}
// One full DisplayPort screen: CLEAR, optional SET_OPTIONS (hd_option),
// `text` at row 0 col 0, then DRAW_SCREEN unless `finish` is false.
std::vector<uint8_t> osd_blob(const std::string& text, int hd_option = -1, bool finish = true) {
  std::vector<uint8_t> s;
  const uint8_t clr = mabur::MSP_DP_CLEAR;
  mabur::msp_append_message(s, mabur::MSP_CMD_DISPLAYPORT, &clr, 1);
  if (hd_option >= 0) {
    const uint8_t opt[3] = {mabur::MSP_DP_SET_OPTIONS, 0, static_cast<uint8_t>(hd_option)};
    mabur::msp_append_message(s, mabur::MSP_CMD_DISPLAYPORT, opt, 3);
  }
  std::vector<uint8_t> ds = {mabur::MSP_DP_DRAW_STRING, 0, 0, 0};
  for (char ch : text) ds.push_back(static_cast<uint8_t>(ch));
  mabur::msp_append_message(s, mabur::MSP_CMD_DISPLAYPORT, ds.data(), ds.size());
  if (finish) {
    const uint8_t scr = mabur::MSP_DP_DRAW_SCREEN;
    mabur::msp_append_message(s, mabur::MSP_CMD_DISPLAYPORT, &scr, 1);
  }
  return s;
}
struct Pub {
  int rows = 0, cols = 0;
  std::vector<uint16_t> cells;
};
OsdScreen::PublishFn collect(std::vector<Pub>& out) {
  return [&out](int r, int c, const uint16_t* p) {
    out.push_back({r, c, std::vector<uint16_t>(p, p + static_cast<size_t>(r) * c)});
  };
}
// The drone's MSP path for one screen: MspSource (defaults 1312/16 == the
// bundle's [msp]) -> SBI/FEC bodies stamped at mono_us.
std::vector<mabur::node::RxBody> msp_bodies(const std::string& text, uint64_t mono_us) {
  std::vector<mabur::node::RxBody> out;
  mabur::MspSource src(mabur::MspSourceCfg{}, [&](const uint8_t* b, size_t n) {
    out.push_back(rc_body(std::vector<uint8_t>(b, b + n), mono_us));
  });
  const auto blob = osd_blob(text);
  src.on_serial_bytes(blob.data(), blob.size(), mono_us / 1000);
  return out;
}
int count_type(const std::vector<std::vector<uint8_t>>& sent, int type) {
  int n = 0;
  for (const auto& b : sent) n += mabur::rc::frame_type(b.data(), b.size()) == type ? 1 : 0;
  return n;
}
std::vector<uint8_t> last_of_type(const std::vector<std::vector<uint8_t>>& sent, int type) {
  for (auto it = sent.rbegin(); it != sent.rend(); ++it)
    if (mabur::rc::frame_type(it->data(), it->size()) == type) return *it;
  return {};
}

// GS mode on one fake USB card, the bundle config with a channel set, the
// core unthreaded: its channel steps run inside tick() and their sleeps
// advance WebGs's clock (and, through Opts::sleep_hook, the rig's clock and
// the card's energy clock with it). A pass is begin_pass, the bodies, tick,
// on the rig's clock t. Pinned, the card cannot scout, so no search ever
// owns it and every frame the core sends reaches it; auto, the card is the
// boot scout's and its frames leave only inside the scout's own beacon
// windows, which an unthreaded core opens and closes within one tick.
struct GsRig {
  maburgs::Config c = cfg();
  FakeClock clk;
  FakeCard card, card2;   // card2 is on the roster only when two_cards
  std::vector<std::string> logs;
  std::vector<uint8_t> stored;
  std::vector<Au> aus;
  std::vector<Pub> osd;
  std::unique_ptr<WebGs> g;
  uint64_t t = 1'000'000;
  const uint8_t start;
  const bool two_;
  // link_up() turns it on: a Telem every telem_us, every RCF sent so far heard.
  bool telem = false;
  uint64_t telem_us = 100'000;
  uint64_t next_telem = 0;
  uint16_t tlm_seq = 0;
  explicit GsRig(uint8_t start_ch = 40, bool pinned = false, bool two_cards = false)
      : start(start_ch), two_(two_cards) {
    c.radio.channels = {40, 64, 112, 144};
    if (pinned) c.radio.pin = start;
    card.scout_ok = !pinned;
    card.ch = start;
    card.width_mhz = 20;
    card.clk = &clk;
    card2.scout_ok = !pinned;
    card2.ch = start;
    card2.width_mhz = 20;
    card2.clk = &clk;
    clk.ms = t / 1000;
    rebuild();
  }
  GsRig(const GsRig&) = delete;
  GsRig& operator=(const GsRig&) = delete;
  // A fresh WebGs on `c` (after a test changed it).
  void rebuild() {
    g.reset();
    Io io;
    io.on_au = [this](Au&& a) { aus.push_back(std::move(a)); };
    io.on_osd = collect(osd);
    io.on_log = [this](const std::string& l) { logs.push_back(l); };
    io.on_channel_store = [this](uint8_t ch) { stored.push_back(ch); };
    Opts o;
    o.core_threads = false;
    o.sleep_hook = [this](int ms) {
      clk.ms += static_cast<uint64_t>(ms);
      t += static_cast<uint64_t>(ms) * 1000;
    };
    g = std::make_unique<WebGs>(c, start, two_ ? std::vector<maburgs::LinkCard*>{&card, &card2}
                                 : std::vector<maburgs::LinkCard*>{&card},
                                two_ ? 2 : 1, io, o);
  }
  bool has_log(const std::string& needle) const {
    for (auto& l : logs) if (l.find(needle) != std::string::npos) return true;
    return false;
  }
  void telem_due() {
    if (!telem || t < next_telem) return;
    mabur::rc::Telem tm;
    tm.tlm_seq = ++tlm_seq;
    tm.state = 2;
    tm.rcf_rx = static_cast<uint32_t>(g->core().tx_counts().rcf);
    rx(*g, rc_body(mabur::rc::pack_telem(tm), t));
    next_telem = t + telem_us;
  }
  // One pass carrying `b` (none when null), on max(t, its stamp).
  void pass(const mabur::node::RxBody* b = nullptr) {
    if (b) t = std::max(t, b->mono_us);
    clk.ms = t / 1000;
    g->begin_pass(t);
    if (b) rx(*g, *b);
    telem_due();
    g->tick(t);
  }
  void pass(const mabur::node::RxBody& b) { pass(&b); }
  void ticks(int n, int step_ms = 10) {
    for (int i = 0; i < n; ++i) {
      t += static_cast<uint64_t>(step_ms) * 1000;
      pass();
    }
  }
  // A gen_bodies run (a new drone encoder) shifted to start now, one pass
  // per body.
  void feed(std::vector<mabur::node::RxBody> bodies) {
    const uint64_t t0 = t;
    for (auto& b : bodies) {
      b.mono_us += t0;
      pass(b);
    }
  }
  // The newest DISC on the card, answered as the drone would: its nonce and
  // seq, the card's channel.
  std::optional<mabur::rc::DiscAck> ack_for_last_disc(uint32_t vtx_nonce) const {
    for (auto it = card.sent.rbegin(); it != card.sent.rend(); ++it) {
      if (mabur::rc::frozen_type(it->data(), it->size()) != mabur::rc::T_DISC) continue;
      const auto d = mabur::rc::parse_disc(it->data(), it->size());
      if (!d) continue;
      mabur::rc::DiscAck ack;
      ack.vrx_nonce = d->vrx_nonce;
      ack.vtx_nonce = vtx_nonce;
      ack.channel = card.ch;
      ack.seq = d->seq;
      return ack;
    }
    return std::nullopt;
  }
  // Answers the next DISC on the card, then feeds a Telem every telem_us.
  void link_up(uint32_t vtx_nonce = 1) {
    const size_t from = card.sent.size();
    for (int i = 0; i < 500 && count_type({card.sent.begin() + static_cast<long>(from),
                                           card.sent.end()},
                                          mabur::rc::T_DISC) == 0;
         ++i)
      ticks(1);
    const auto ack = ack_for_last_disc(vtx_nonce);
    REQUIRE(ack.has_value());
    pass(rc_body(mabur::rc::pack_disc_ack(*ack, c.link.key), t, card.ch));
    for (int i = 0; i < 100 && !g->stats().session; ++i) ticks(1);
    REQUIRE(g->stats().session);
    telem = true;
    next_telem = t;
  }
  // A T_MAV_UP frame (drone -> GS) carrying one packet, tagged under the
  // GS's live session.
  mabur::node::RxBody mav_body(const std::vector<uint8_t>& payload, uint32_t counter,
                               int type = mabur::rc::T_MAV_UP,
                               const mabur::LinkKey* key = nullptr) const {
    mabur::rc::Mav m;
    m.type = static_cast<uint8_t>(type);
    m.counter = counter;
    m.payload = payload;
    mabur::rc::TagCtx ctx = g->core().vrx_controller().session_ctx();
    ctx.seq32 = counter;
    return rc_body(mabur::rc::pack_mav(m, key ? *key : c.link.key, ctx), t);
  }
};
}  // namespace

// ---- the host contract ----

// Auto roster, two cards: card 1 is the boot scout's. Kill it while the scout
// works (the setup of tests/test_channel_core.cpp's dead-scout-card tests).
// Revert: drop the on_card_died loop in WebGs::begin_pass -> no such log
// line, the CHECK fires.
TEST(a_dead_scout_card_is_reported_to_the_core) {
  GsRig r(40, /*pinned=*/false, /*two_cards=*/true);
  r.pass();                       // the scout is working on card2
  r.card2.is_alive = false;
  r.pass();
  CHECK(r.has_log("scout card 1 died"));
}

// Pattern: tests/test_gs_core_e2e.cpp a_dead_card_moves_tx_to_the_other.
// Pins the two-card roster (card 2's tick, TX failover, video from either
// card), not the on_card_died loop: without the loop this test still passes
// (a_dead_scout_card_is_reported_to_the_core pins that). Revert: build
// WebGs with {&card} only, n_usb 2 -> the binary segfaults on the roster/n_usb
// mismatch before any CHECK fires.
TEST(two_cards_one_dies_video_and_control_carry_on) {
  GsRig r(40, /*pinned=*/true, /*two_cards=*/true);
  r.link_up();
  const bool first = r.card.sent.size() >= r.card2.sent.size();
  FakeCard& tx = first ? r.card : r.card2;
  FakeCard& other = first ? r.card2 : r.card;
  tx.is_alive = false; tx.is_ready = false;
  const size_t aus0 = r.aus.size(), sent0 = other.sent.size();
  auto bodies = gen_bodies(30, 16.0, 0);
  for (auto& b : bodies) b.card_id = first ? 1 : 0;   // heard by the live card
  r.feed(std::move(bodies));
  CHECK(r.aus.size() >= aus0 + 25);
  CHECK(other.sent.size() > sent0);         // RCFs now leave on the other card
}

// GsCore calls every GsHost callback without a null check: an unlinked
// core (beacons, polls) and video before a session must find each one set.
TEST(every_host_callback_is_set) {
  GsRig r(40, /*pinned=*/true);
  r.ticks(300);                               // unlinked: beacons, polls, no crash
  r.feed(gen_bodies(3, 10, 0));               // video before a session: gated, no crash
  CHECK(r.aus.empty());
  CHECK(r.g->stats().sends > 0);
}

// A drone restart (its Telem sequence steps back past the detector's
// tolerance) reaches the host's drone_restarted inside on_rx: the page has
// no log session to rotate, but the core must carry on over it.
TEST(a_drone_restart_reaches_the_host_and_the_core_carries_on) {
  GsRig r(40, true);
  r.tlm_seq = 500;                            // a drone that has flown a while
  r.link_up();
  r.ticks(5);
  r.tlm_seq = 0;                              // a new maburd counts from 0 again
  r.ticks(30);                                // past the next Telem
  REQUIRE(r.g->core().telem().has_value());
  CHECK(r.g->core().telem()->tlm_seq < 10);   // the new drone's Telem was taken
  r.feed(gen_bodies(30, 16.0, 0));
  CHECK(r.g->stats().session);
  CHECK(!r.aus.empty());
}

// The page's requests while no drone is linked: nothing but beacons leaves,
// a parameter set is refused with a reason, the IDR count is kept.
TEST(page_requests_while_unlinked) {
  GsRig r(40, true);
  r.g->set_vtx_rec(true);
  r.g->set_idr_requests(1);
  const uint8_t junk[4] = {0xFD, 0, 0, 0};
  r.g->mav_push_outbound(junk, sizeof junk);
  std::string why;
  CHECK(!r.g->param_set("RADIO_PWR_MODE", "offset", &why));
  CHECK(!why.empty());
  CHECK(!r.g->param_set("NO_SUCH_PARAM", "1", &why));
  CHECK(why == "no such parameter");
  r.ticks(200);
  for (const auto& b : r.card.sent)
    CHECK(mabur::rc::frozen_type(b.data(), b.size()) == mabur::rc::T_DISC);
  CHECK(r.g->stats().idr_req == 1);
}

// stats() takes the core's NACK window: a second call right after the first
// reports an empty window, not the same one again. link_up()'s own stats()
// calls opened the window, so the first call here spans the run and has a
// fill rate; the second spans nothing (interval 0) and has none.
TEST(stats_twice_reports_the_nack_window_once) {
  GsRig r(40, true); r.c.link.nack.enable = true; r.rebuild();
  r.link_up();                                // answers the card's DISC, feeds Telem
  r.feed(gen_bodies(60, 10, /*drop_every=*/5));
  r.ticks(120);
  const auto a = r.g->stats();
  const auto b = r.g->stats();
  REQUIRE(a.nack.has_value());
  REQUIRE(b.nack.has_value());
  CHECK(b.nack->cum.requests == a.nack->cum.requests);   // cumulative, not windowed
  REQUIRE(a.nack->fill_pps.has_value());
  CHECK(!b.nack->fill_pps.has_value());
}

TEST(gs_needs_a_card) {
  maburgs::Config c = cfg();
  bool threw = false;
  try { WebGs g(c, 40, {}, 0, Io{}); } catch (const std::invalid_argument&) { threw = true; }
  CHECK(threw);
}

// The page's RADIO_WIDTH row is the core's to set: a page set is refused.
TEST(param_set_refuses_radio_width) {
  GsRig r(40, true);
  r.link_up();
  std::string why;
  CHECK(!r.g->param_set("RADIO_WIDTH", "20", &why));
  CHECK(why.find("managed by the GS") != std::string::npos);
}

// The core's 1 Hz "stats:" line is not the page's: it never reaches on_log.
TEST(core_stats_line_stays_off_the_page_log) {
  GsRig r(40, true);
  r.ticks(300);
  CHECK(r.has_log("maburgs radio card 0"));
  for (const auto& l : r.logs) CHECK(l.rfind("stats:", 0) != 0);
}

// ---- link state on the page ----

// The ack is tagged under the configured link key, so a non-default key
// still opens SESSION.
TEST(replay_ack_links_under_a_non_default_key) {
  GsRig r(40, true);
  r.c.link.key[0] ^= 0x5a;
  r.rebuild();
  r.link_up();
  CHECK(r.g->stats().session);
}

TEST(web_state_reports_version_mismatch) {
  GsRig r(40, true);
  CHECK(stats_json(r.g->stats()).find("\"version_mismatch\":false") != std::string::npos);
  r.ticks(30);
  // A genuine ack from a drone at another RC version, tagged under our key,
  // through the page's receive path (aggregator -> rc sink).
  const auto ack = r.ack_for_last_disc(7);
  REQUIRE(ack.has_value());
  r.pass(rc_body(rc_test::ack_at_version(mabur::rc::pack_disc_ack(*ack, r.c.link.key), 18,
                                         r.c.link.key),
                 r.t, 40));
  r.ticks(1);
  const std::string j = stats_json(r.g->stats());
  CHECK(j.find("\"version_mismatch\":true") != std::string::npos);
  CHECK(j.find("\"drone_rc_version\":18") != std::string::npos);
  CHECK(j.find("\"rc_version\":" + std::to_string(mabur::rc::RC_VERSION)) != std::string::npos);
  CHECK(j.find("\"key_mismatch\":false") != std::string::npos);
}

// Another version's Telem is not video: it must not hold or reopen a
// session. Here the session is lost to silence (BEACONING with the nonce
// held), and a stream of RC 18 Telem must leave it there.
TEST(other_version_telem_never_reopens_a_session) {
  GsRig r(40, true);
  r.link_up();
  r.telem = false;
  r.ticks(150);                               // 1.5 s of silence
  REQUIRE(!r.g->stats().session);
  mabur::rc::Telem tl;
  for (int i = 0; i < 20; ++i) {
    tl.tlm_seq = static_cast<uint16_t>(i);
    r.t += 10'000;
    r.pass(rc_body(rc_test::untagged_at_version(mabur::rc::pack_telem(tl), 18), r.t));
  }
  CHECK(!r.g->stats().session);
}

TEST(gs_beacons_then_rcf_after_ack) {
  GsRig r(40, true);
  r.ticks(50);                                // 500 ms, no drone
  REQUIRE(!r.card.sent.empty());
  for (auto& s : r.card.sent) CHECK(mabur::rc::frame_type(s.data(), s.size()) == mabur::rc::T_DISC);
  // Beacons are sends but not RCFs: "RCF heard %" divides the drone's
  // RCF-only rcf_rx by rcf_sent, never by sends.
  CHECK(r.g->stats().sends == r.card.sent.size());
  CHECK(r.g->stats().rcf_sent == 0);
  r.link_up();
  const size_t from = r.card.sent.size();
  r.feed(gen_bodies(120, 16.0, 0));
  const int rcf = count_type({r.card.sent.begin() + static_cast<long>(from), r.card.sent.end()},
                             mabur::rc::T_RCF);
  // ~1.9 s at link.feedback_ms: at least half the nominal count gets out
  const int nominal = static_cast<int>(1900 / r.c.link.feedback_ms);
  CHECK(rcf >= nominal / 2);
  const Stats st = r.g->stats();
  CHECK(st.session);
  CHECK(st.rcf_sent == static_cast<uint64_t>(count_type(r.card.sent, mabur::rc::T_RCF)));
  CHECK(st.sends == r.card.sent.size());
  CHECK(st.rcf_sent < st.sends);
  CHECK(stats_json(st).find("\"rcf_sent\":" + std::to_string(st.rcf_sent)) != std::string::npos);
}

TEST(no_cap_without_offset) {
  GsRig r(40, true);
  r.link_up();                                // its Telem echo no RCF: no RTT offset
  r.feed(gen_bodies(30, 16.0, 0));
  REQUIRE(!r.aus.empty());
  CHECK(!r.aus.back().cap_to_complete_us.has_value());
}

// Uplink delivery (UplinkDelivery): fed only RCFs that left and the
// drone's Telem. With every RCF heard the window reads 100 % even though
// DISC beacons went out too -- they are sends, not RCFs.
TEST(gs_uplink_counts_only_rcfs) {
  GsRig r(40, true);
  r.ticks(50);                                // beacons only
  CHECK(r.g->stats().uplink == "none");
  CHECK(!r.g->stats().uplink_pct);
  r.telem_us = 1'000'000;                     // the drone's 1 Hz Telem: the window holds 16
  r.link_up();                                // its Telem hears every RCF sent
  r.feed(gen_bodies(760, 16.0, 0));           // ~12 s of video
  const Stats st = r.g->stats();
  CHECK(st.sends > st.rcf_sent);
  REQUIRE(st.uplink_pct);
  CHECK(*st.uplink_pct == 100);
  CHECK(st.uplink == "ok");
  const std::string j = stats_json(st);
  CHECK(j.find("\"uplink_pct\":100") != std::string::npos);
  CHECK(j.find("\"uplink\":\"ok\"") != std::string::npos);
}

TEST(cap_to_complete_from_telem_offset) {
  // A Telem echoing a sent RCF's seq gives the RttEstimator an RTT and a pts
  // offset; AUs completed afterwards carry cap_to_complete_us.
  GsRig r(40, true);
  r.link_up();
  r.telem = false;
  // One drone run: 90 AUs, the Telem lands after AU 59. The drone's pts is
  // gen's 0-based t_ms, so pts = mono - t0: offset = -t0 (mod 2^32).
  const uint64_t t0 = r.t;
  auto bodies = gen_bodies(90, 16.0, 0);
  const uint64_t split_us = 60 * 16'000;
  std::vector<uint8_t> last_sent;
  uint64_t last_sent_us = 0;
  size_t i = 0;
  for (; i < bodies.size() && bodies[i].mono_us < split_us; ++i) {
    bodies[i].mono_us += t0;
    const size_t before = r.card.sent.size();
    r.pass(bodies[i]);
    for (size_t k = before; k < r.card.sent.size(); ++k)
      if (mabur::rc::frame_type(r.card.sent[k].data(), r.card.sent[k].size()) == mabur::rc::T_RCF) {
        last_sent = r.card.sent[k];
        last_sent_us = r.t;
      }
  }
  CHECK(r.aus.size() > 50);
  REQUIRE(!last_sent.empty());
  const auto rcf = mabur::rc::parse_rcf(last_sent.data(), last_sent.size());
  REQUIRE(rcf.has_value());
  // Telem 4 ms after the send, aged 0: rtt ~4 ms.
  const uint64_t rx_us = last_sent_us + 4000;
  const int64_t off = (int64_t{1} << 32) - static_cast<int64_t>(t0);
  const int64_t rtt_us = static_cast<int64_t>(rx_us - last_sent_us);
  mabur::rc::Telem tm;
  tm.tlm_seq = 1;
  tm.flags = 0x08;
  tm.rcf_seq_echo = rcf->seq;
  tm.rcf_age_ms = 0;
  tm.pts_at_build = static_cast<uint64_t>(static_cast<int64_t>(rx_us) + off - rtt_us / 2);
  r.pass(rc_body(mabur::rc::pack_telem(tm), rx_us));
  REQUIRE(r.g->stats().pts_off_us.has_value());
  CHECK(r.g->stats().rtt_ms.has_value());
  r.aus.clear();
  for (; i < bodies.size(); ++i) {
    bodies[i].mono_us += t0;
    r.pass(bodies[i]);
  }
  CHECK(r.aus.size() > 25);
  REQUIRE(r.aus.back().cap_to_complete_us.has_value());
  // Bodies land at their capture stamp, so capture->complete is ~0 (+/- the
  // ms quantization of the send stamp and the RTT/2 split).
  CHECK(*r.aus.back().cap_to_complete_us > -3000);
  CHECK(*r.aus.back().cap_to_complete_us < 50'000);
}

// ---- page requests ----

TEST(vtx_rec_wish_reaches_rcf_byte) {
  GsRig r(40, true);
  r.link_up();
  r.feed(gen_bodies(30, 16.0, 0));
  auto r0 = last_of_type(r.card.sent, mabur::rc::T_RCF);
  REQUIRE(!r0.empty());
  CHECK(mabur::rc::parse_rcf(r0.data(), r0.size())->rec == 0);   // never pressed: unknown

  r.g->set_vtx_rec(true);
  r.feed(gen_bodies(30, 16.0, 0));
  auto r1 = last_of_type(r.card.sent, mabur::rc::T_RCF);
  CHECK(mabur::rc::parse_rcf(r1.data(), r1.size())->rec ==
        (mabur::rc::kRecKnown | mabur::rc::kRecOn));

  r.g->set_vtx_rec(false);
  r.feed(gen_bodies(30, 16.0, 0));
  auto r2 = last_of_type(r.card.sent, mabur::rc::T_RCF);
  CHECK(mabur::rc::parse_rcf(r2.data(), r2.size())->rec == mabur::rc::kRecKnown);
}

// The page's IDR count is a refresh request to the core: a change moves the
// RCF's idr_epoch (the core decides the byte), and idr_req reports the count.
TEST(idr_requests_reach_rcf_epoch_byte) {
  GsRig r(40, true);
  r.link_up();
  r.feed(gen_bodies(30, 16.0, 0));
  auto r0 = last_of_type(r.card.sent, mabur::rc::T_RCF);
  REQUIRE(!r0.empty());
  const uint8_t e0 = mabur::rc::parse_rcf(r0.data(), r0.size())->idr_epoch;
  CHECK(e0 == 0);

  r.g->set_idr_requests(3);
  CHECK(r.has_log("maburgs: refresh request from the player: decoder"));
  r.ticks(10);
  auto r1 = last_of_type(r.card.sent, mabur::rc::T_RCF);
  const uint8_t e1 = mabur::rc::parse_rcf(r1.data(), r1.size())->idr_epoch;
  CHECK(e1 != e0);

  r.g->set_idr_requests(256 + 5);
  CHECK(r.g->stats().idr_req == 261u);
  CHECK(stats_json(r.g->stats()).find("\"idr_req\":261") != std::string::npos);
}

// The T_MAV_UP rc-sink branch (mav_tunnel.h, drone -> GS, tagged under the
// live session): one whole heartbeat packet in one frame reaches
// mav_take_inbound byte for byte, and nothing is left queued after it is
// drained. A second packet queued ahead of any take() call still comes out
// one at a time (mav_take_inbound's contract: at most one packet per call),
// not merged.
TEST(mav_inbound_frame_delivers_whole_packet_to_take) {
  GsRig r(40, true);
  r.link_up();
  const auto hb = mav_heartbeat_bytes(1, 191);
  r.pass(r.mav_body(hb, 1));
  uint8_t buf[256];
  const size_t n = r.g->mav_take_inbound(buf, sizeof buf);
  REQUIRE(n == hb.size());
  CHECK(std::vector<uint8_t>(buf, buf + n) == hb);
  CHECK(r.g->mav_take_inbound(buf, sizeof buf) == 0);   // nothing left queued

  const auto hb2 = mav_heartbeat_bytes(2, 192);
  rx(*r.g, r.mav_body(hb, 2));
  rx(*r.g, r.mav_body(hb2, 3));
  r.pass();
  const size_t n1 = r.g->mav_take_inbound(buf, sizeof buf);
  REQUIRE(n1 == hb.size());
  CHECK(std::vector<uint8_t>(buf, buf + n1) == hb);
  const size_t n2 = r.g->mav_take_inbound(buf, sizeof buf);
  REQUIRE(n2 == hb2.size());
  CHECK(std::vector<uint8_t>(buf, buf + n2) == hb2);
  CHECK(r.g->mav_take_inbound(buf, sizeof buf) == 0);
}

// Outbound bytes pushed before any session exists never reach the air: the
// rendezvous beacon still goes out (unrelated to MAVLink), so the check is
// "no T_MAV frame", not "nothing sent".
TEST(mav_outbound_drops_while_unlinked) {
  GsRig r(40, true);
  CHECK(!r.g->stats().session);
  const auto hb = mav_heartbeat_bytes(255, 190);
  r.g->mav_push_outbound(hb.data(), hb.size());
  r.ticks(10);
  REQUIRE(!r.card.sent.empty());
  CHECK(count_type(r.card.sent, mabur::rc::T_MAV) == 0);
}

// A T_MAV (the GS's own uplink heard on another card) tagged under the live
// session is never delivered; a T_MAV_UP forged under another key is not
// delivered either.
TEST(own_uplink_heard_and_forged_up_are_not_delivered) {
  GsRig r(40, true);
  r.link_up();
  const auto hb = mav_heartbeat_bytes(1, 191);
  r.pass(r.mav_body(hb, 1, mabur::rc::T_MAV));
  uint8_t buf[256];
  CHECK(r.g->mav_take_inbound(buf, sizeof buf) == 0);
  auto other = r.c.link.key;
  other[0] ^= 0xff;
  r.pass(r.mav_body(hb, 2, mabur::rc::T_MAV_UP, &other));
  CHECK(r.g->mav_take_inbound(buf, sizeof buf) == 0);
}

// ---- the VTX tab ----

// A drone PARAM_EXT_VALUE lands on the right row and shows up in the page's
// params_json, keyed by its MAVLink id.
TEST(drone_values_reach_the_client) {
  GsRig r(40, true);
  r.link_up();
  REQUIRE(r.g->params() != nullptr);
  r.pass(r.mav_body(venc_mode_value_pkt(), 1));
  CHECK(r.g->params()->state().rows[mabur::cfgparam::kVencModeRow].value.s == "60@1920x1080/binned");
  const std::string j = params_json(r.g->params(), r.t / 1000);
  CHECK(j.find("\"id\":\"VENC_MODE\"") != std::string::npos);
  CHECK(j.find("\"value\":\"60@1920x1080/binned\"") != std::string::npos);
}

// "alive" is null between link-up and the drone's first HEARTBEAT (no
// verdict yet, so a page shows no "no heartbeat" flash), then a bool.
TEST(params_json_alive_is_null_until_the_first_heartbeat) {
  GsRig r(40, true);
  CHECK(params_json(r.g->params(), r.t / 1000).find("\"alive\":null") != std::string::npos);   // unlinked
  r.link_up();
  REQUIRE(r.g->params()->state().linked);
  CHECK(params_json(r.g->params(), r.t / 1000).find("\"alive\":null") != std::string::npos);
  r.pass(r.mav_body(mav_heartbeat_bytes(1, 191), 1));
  CHECK(params_json(r.g->params(), r.t / 1000).find("\"alive\":true") != std::string::npos);
  // 3.5 s with no further heartbeat
  CHECK(params_json(r.g->params(), r.t / 1000 + 3500).find("\"alive\":false") != std::string::npos);
}

// The page's refresh reaches the core: a new list round (the drone here
// answers nothing, so the list is still pending and the round is a second
// PARAM_EXT_REQUEST_LIST on the air).
TEST(param_refresh_reaches_the_core) {
  GsRig r(40, true);
  r.link_up();
  r.ticks(10);
  const uint64_t tx = r.g->params()->stats().tx;
  r.g->param_refresh();
  CHECK(r.g->params()->stats().tx == tx + 1);
}

// A page set reaches the client: the row goes to sending.
TEST(param_set_reaches_the_client) {
  GsRig r(40, true);
  r.link_up();
  r.pass(r.mav_body(venc_mode_value_pkt(), 1));
  std::string why;
  CHECK(r.g->param_set("VENC_MODE", "90@1920x1080/binned", &why));
  CHECK(r.g->params()->state().rows[mabur::cfgparam::kVencModeRow].st ==
        maburgs::ParamRowState::Sending);
  r.ticks(1);
  CHECK(r.has_log("maburgs: vtx set VENC_MODE 90@1920x1080/binned"));
}

// drone_lp (Telem flags bit7, low_power): true/false while the Telem that
// set it is <= 3 s old on the pass clock, else null -- never left pointing
// at a drone that went quiet.
TEST(stats_report_drone_low_power) {
  GsRig r(40, true);
  mabur::rc::Telem t;
  t.tlm_seq = 1;
  t.flags = 0x80;
  r.pass(rc_body(mabur::rc::pack_telem(t), r.t));
  CHECK(stats_json(r.g->stats()).find("\"drone_lp\":true") != std::string::npos);
  r.ticks(100);
  t.tlm_seq = 2;
  t.flags = 0;
  r.pass(rc_body(mabur::rc::pack_telem(t), r.t));
  CHECK(stats_json(r.g->stats()).find("\"drone_lp\":false") != std::string::npos);
  r.ticks(350);                               // 3.5 s past the last Telem: stale
  CHECK(stats_json(r.g->stats()).find("\"drone_lp\":null") != std::string::npos);
}

// drone_armed (mabur::rc::kTelemArmKnown + mabur::rc::kTelemArmed): true/false
// while kTelemArmKnown is set and Telem is <= 3 s old on the pass clock, else
// null.
TEST(stats_report_drone_armed) {
  GsRig r(40, true);
  mabur::rc::Telem t;
  t.tlm_seq = 1;
  t.flags = 0x00;
  r.pass(rc_body(mabur::rc::pack_telem(t), r.t));
  CHECK(!r.g->stats().drone_armed.has_value());
  CHECK(stats_json(r.g->stats()).find("\"drone_armed\":null") != std::string::npos);

  r.ticks(50);
  t.tlm_seq = 2;
  t.flags = mabur::rc::kTelemArmed;  // armed bit without known bit -> unknown
  r.pass(rc_body(mabur::rc::pack_telem(t), r.t));
  CHECK(!r.g->stats().drone_armed.has_value());
  CHECK(stats_json(r.g->stats()).find("\"drone_armed\":null") != std::string::npos);

  r.ticks(50);
  t.tlm_seq = 3;
  t.flags = mabur::rc::kTelemArmKnown;  // arm_known, disarmed
  r.pass(rc_body(mabur::rc::pack_telem(t), r.t));
  REQUIRE(r.g->stats().drone_armed.has_value());
  CHECK(!*r.g->stats().drone_armed);
  CHECK(stats_json(r.g->stats()).find("\"drone_armed\":false") != std::string::npos);

  r.ticks(50);
  t.tlm_seq = 4;
  t.flags = mabur::rc::kTelemArmKnown | mabur::rc::kTelemArmed;  // arm_known + armed
  r.pass(rc_body(mabur::rc::pack_telem(t), r.t));
  REQUIRE(r.g->stats().drone_armed.has_value());
  CHECK(*r.g->stats().drone_armed);
  CHECK(stats_json(r.g->stats()).find("\"drone_armed\":true") != std::string::npos);

  r.ticks(350);  // 3.5 s past the last Telem: stale
  CHECK(!r.g->stats().drone_armed.has_value());
  CHECK(stats_json(r.g->stats()).find("\"drone_armed\":null") != std::string::npos);
}

// ---- the OSD ----

TEST(gs_mode_shows_osd_before_session) {
  // MSP is independent of the video gate: the OSD shows while rendezvous
  // is still beaconing.
  GsRig r(40, true);
  for (const auto& b : msp_bodies("GS", r.t)) r.pass(b);
  CHECK(!r.g->stats().peer_acked);
  REQUIRE(r.osd.size() == 1);
  CHECK(r.osd[0].cells[1] == 'S');
  CHECK(r.g->stats().osd_snaps == 1);
  CHECK(r.g->stats().osd_screens == 1);
}

// ---- the channel on the page ----

// One card, auto: the core's boot pick commits off a blocked start channel,
// retunes the card and stores the pick (the page's CHANNEL line).
TEST(gs_roster_builds_core_and_one_card_prelude_commits_and_stores) {
  GsRig r;
  r.card.nhm_busy_pct_on[40] = 100;           // the start pair is blocked
  CHECK(r.g->stats().chan.has_value());
  CHECK(r.g->stats().chan->scan_state == "scouting");
  for (int i = 0; i < 800 && !r.has_log("one-card prelude ranking picks"); ++i) r.ticks(1);
  REQUIRE(r.has_log("one-card prelude ranking picks"));
  // the prelude committed away from 40: the card was retuned and CHANNEL fired
  bool retuned = false;
  for (auto& call : r.card.calls) retuned = retuned || call.rfind("retune", 0) == 0;
  CHECK(retuned);
  REQUIRE(!r.stored.empty());
  CHECK(r.stored.back() != 40);
  // "channel" is the card's LIVE channel: with one card that can be a scout
  // dwell channel rather than op -- intended, and what the page shows.
  CHECK(r.g->stats().channel == r.card.ch);
  CHECK(stats_json(r.g->stats()).find("\"channel\":" + std::to_string(r.card.ch)) != std::string::npos);
}

TEST(stats_json_carries_channel_fields_gs) {
  GsRig r(40, true);                          // pinned: the card stays on 40
  r.ticks(2);
  const std::string js = stats_json(r.g->stats());
  CHECK(js.find("\"channel\":40") != std::string::npos);
  CHECK(js.find("\"scan_state\":\"off\"") != std::string::npos);     // pinned
  CHECK(js.find("\"scan_pick\":40") != std::string::npos);
  CHECK(js.find("\"hop\":{") != std::string::npos);
  CHECK(js.find("\"state\":\"idle\"") != std::string::npos);
  CHECK(js.find("\"target\":null") != std::string::npos);
}

TEST(stats_json_follow_fields_null_in_gs) {
  GsRig g(40, true);
  g.ticks(1);
  const std::string js = stats_json(g.g->stats());
  CHECK(js.find("\"follow_state\":null") != std::string::npos);
  CHECK(js.find("\"follows\":null") != std::string::npos);
}

// ---- the software NACK on the page ----

namespace {
mabur::node::RxBody telem_nack_body(uint16_t tlm_seq, uint16_t rx, uint16_t syms, uint16_t refused,
                                   uint64_t mono_us) {
  mabur::rc::Telem t;
  t.tlm_seq = tlm_seq;
  t.nack_rx = rx;
  t.retx_syms = syms;
  t.retx_refused = refused;
  return rc_body(mabur::rc::pack_telem(t), mono_us);
}
}  // namespace

TEST(gs_nack_stats_block_tracker_counters_and_drone_telem_once_per_tlm_seq) {
  GsRig r(40, true);
  r.c.link.nack.enable = true;
  r.rebuild();
  r.link_up();
  r.telem = false;
  r.feed(gen_bodies(120, 16.0, 2));
  const auto st = r.g->stats();
  REQUIRE(st.nack.has_value());
  CHECK(st.nack->cum.requests >= 1);
  CHECK(st.nack->cum.syms_requested >= st.nack->cum.requests);
  CHECK(st.nack->sent == static_cast<uint64_t>(count_type(r.card.sent, mabur::rc::T_NACK)));
  CHECK(st.nack->settle_ms >= r.c.link.nack.settle_min_ms);
  CHECK(st.nack->settle_ms <= r.c.link.nack.settle_max_ms);
  // Telem is repeated per record on the sideport; here the drone's per-period
  // counters are summed once per tlm_seq (as flightreport.py does).
  r.t += 1000;
  r.pass(telem_nack_body(7, 3, 5, 1, r.t));
  r.t += 1000;
  r.pass(telem_nack_body(7, 3, 5, 1, r.t));   // same period again: not re-added
  r.t += 1000;
  r.pass(telem_nack_body(8, 1, 2, 0, r.t));
  const auto s2 = r.g->stats();
  REQUIRE(s2.nack.has_value());
  CHECK(s2.nack->drone_rx == 4);
  CHECK(s2.nack->drone_retx_syms == 7);
  CHECK(s2.nack->drone_retx_refused == 1);
  const std::string js = stats_json(s2);
  CHECK(js.find("\"nack\":{") != std::string::npos);
  CHECK(js.find("\"drone_rx\":4") != std::string::npos);
  CHECK(js.find("\"req\":" + std::to_string(s2.nack->cum.requests)) != std::string::npos);
  CHECK(js.find("\"settle_ms\":") != std::string::npos);
}

TEST(nack_stats_null_with_nack_off) {
  GsRig r(40, true);
  r.c.link.nack.enable = false;
  r.rebuild();
  CHECK(!r.g->stats().nack.has_value());
  CHECK(stats_json(r.g->stats()).find("\"nack\":null") != std::string::npos);
}

// ---- pure page helpers ----

TEST(cap_to_complete_basic_and_wrap) {
  // pts clock = GS-mono + off. Captured at mono 1000 us -> pts = 1000 + off.
  const int64_t off = 5'000'000;
  CHECK(cap_to_complete_us(static_cast<uint32_t>(1000 + off), 41'000, off) == 40'000);
  // pts wrapped: capture just before 2^32 in pts space, complete after.
  const int64_t off2 = (int64_t{1} << 32) - 20'000;   // pts = mono + off2
  const uint64_t cap_mono = 10'000;                   // pts = 2^32 - 10'000 (pre-wrap)
  const uint32_t pts = static_cast<uint32_t>(cap_mono + off2);
  CHECK(cap_to_complete_us(pts, cap_mono + 35'000, off2) == 35'000);
}

TEST(stats_json_has_mode_and_nulls) {
  Stats s;
  s.mode = Mode::Spotter;
  const std::string j = stats_json(s);
  CHECK(j.find("\"mode\":\"spotter\"") != std::string::npos);
  CHECK(j.find("\"rtt_ms\":null") != std::string::npos);
  CHECK(j.find("\"uplink_pct\":null") != std::string::npos);
  CHECK(j.find("\"uplink\":\"none\"") != std::string::npos);
  CHECK(j.find("\"drone_lp\":null") != std::string::npos);
  CHECK(j.find('\n') == std::string::npos);
}

TEST(channel_width_override_validation) {
  auto c = cfg();
  c.link.ladder_cfg.ladder = {{0, 0.5, 0.25, 20}, {3, 0.5, 0.25, 40}};   // one 40 MHz rung
  c.radio.channels = {136};   // the start channel must be a member (set checks: the test below)
  CHECK(!channel_width_error(c, Mode::Gs, 136, 40));
  CHECK(!channel_width_error(c, Mode::Spotter, 136, 40));
  CHECK(channel_width_error(c, Mode::Gs, 0, 20).has_value());
  CHECK(channel_width_error(c, Mode::Gs, 201, 20).has_value());
  CHECK(channel_width_error(c, Mode::Spotter, 136, 80).has_value());
  // Gs mode's width isn't an independent pick: c's ladder has a 40 MHz
  // rung, so the link settings derive 40, and a page width of 20 is
  // refused as disagreeing with it.
  auto g = channel_width_error(c, Mode::Gs, 136, 20);      // c has a 40 rung → derives 40
  REQUIRE(g.has_value());
  CHECK(*g == "page width 20 but the link settings derive 40");

  c.radio.channels = {165};
  auto e = channel_width_error(c, Mode::Spotter, 165, 40);   // no HT40 pair: the set check says so
  REQUIRE(e.has_value());
  CHECK(e->find("radio.channels") != std::string::npos && e->find("165") != std::string::npos);
  CHECK(!channel_width_error(c, Mode::Spotter, 165, 20));  // spotter: the pick stands
}

TEST(channel_width_error_checks_the_set_membership_and_pin) {
  auto c = cfg();
  c.link.ladder_cfg.ladder = {{0, 0.5, 0.25, 20}, {3, 0.5, 0.25, 40}};   // derives 40: the Gs checks below use width 40
  c.radio.channels = {40, 64, 112, 144};
  CHECK(!channel_width_error(c, Mode::Gs, 40, 40).has_value());
  CHECK(!channel_width_error(c, Mode::Spotter, 144, 20).has_value());
  // Review Focus 2: a non-member start
  auto e = channel_width_error(c, Mode::Gs, 136, 40);
  REQUIRE(e.has_value());
  CHECK(e->find("136") != std::string::npos && e->find("member") != std::string::npos);
  // Review Focus 1: pinned, --ch is a stale remembered member
  c.radio.pin = 40;
  e = channel_width_error(c, Mode::Gs, 64, 40);
  REQUIRE(e.has_value());
  CHECK(e->find("pinned to 40") != std::string::npos);
  CHECK(!channel_width_error(c, Mode::Gs, 40, 40).has_value());
  // the set itself vs the PAGE width: 40 needs pairs on one offset
  c.radio.pin.reset();
  c.radio.channels = {40, 44};                // 44 is HT40-, 40 is HT40+
  e = channel_width_error(c, Mode::Gs, 40, 40);
  REQUIRE(e.has_value());
  CHECK(e->find("radio.channels") != std::string::npos);
  CHECK(!channel_width_error(c, Mode::Spotter, 40, 20).has_value());   // fine at 20 (Spotter: the ladder's 40 MHz rung refuses a 20 MHz GS)
}

TEST(relay_stats_fields_keeps_the_page_keys) {
  maburgs::RelayStatsIn r;
  r.state = 0; r.ch = 136; r.sec = 2; r.owned = true; r.frames = 1000; r.gaps = 3;
  r.your_drops = 4; r.tx = 20; r.tx_fail = 1; r.tx_refused = 2; r.reconnects = 0;
  r.you_own = true; r.rx_drops = 5; r.tx_drops = 6;
  r.tx_scan_drop = 7; r.sweeps = 8;
  const std::string s = relay_stats_fields(r);
  CHECK(s == ",\"radio\":\"relay\",\"relay_state\":0,\"relay_ch\":136,\"relay_sec\":2,"
             "\"relay_owned\":1,\"relay_you_own\":1,\"relay_frames\":1000,\"relay_gaps\":3,"
             "\"relay_rx_drops\":5,\"relay_tx_ring_drops\":6,\"relay_tx\":20,\"relay_tx_fail\":1,"
             "\"relay_tx_refused\":2,\"relay_your_drops\":4,\"relay_tx_scan_drop\":7,\"relay_sweeps\":8");
}

// MavRing (web_main.cpp's page bridge, and WebGs's own inbound buffer):
// bounded by total bytes, drops the OLDEST queued packets to make room for
// a new one, and counts every drop -- this is what keeps the bridge's
// inbound buffer from growing forever when nothing ever calls
// webgs_mav_take (no page MAVLink UI yet).
TEST(mav_ring_drops_oldest_when_full) {
  webgs::MavRing r(10);   // 10 bytes total
  const std::vector<uint8_t> a(4, 'a'), b(4, 'b'), c(4, 'c');
  r.push(a.data(), a.size());
  r.push(b.data(), b.size());
  CHECK(r.bytes() == 8);
  CHECK(r.dropped() == 0);
  r.push(c.data(), c.size());   // 8 + 4 > 10: drops `a` (4 B) to fit
  CHECK(r.bytes() == 8);        // b (4) + c (4)
  CHECK(r.dropped() == 1);
  uint8_t buf[16];
  size_t n = r.take(buf, sizeof buf);
  REQUIRE(n == b.size());
  CHECK(std::vector<uint8_t>(buf, buf + n) == b);   // a is gone, b survived
  n = r.take(buf, sizeof buf);
  REQUIRE(n == c.size());
  CHECK(std::vector<uint8_t>(buf, buf + n) == c);
  CHECK(r.take(buf, sizeof buf) == 0);
  CHECK(r.empty());

  // A single packet bigger than the whole cap is dropped on its own,
  // never stored partially.
  const std::vector<uint8_t> big(11, 'z');
  r.push(big.data(), big.size());
  CHECK(r.empty());
  CHECK(r.dropped() == 2);

  // take() leaves a too-big-for-this-call packet queued rather than
  // splitting it.
  r.push(a.data(), a.size());
  CHECK(r.take(buf, 2) == 0);   // cap smaller than the queued packet
  CHECK(!r.empty());
  CHECK(r.take(buf, sizeof buf) == a.size());
}

TEST(osd_screen_publishes_one_snapshot) {
  std::vector<Pub> pubs;
  OsdScreen o(collect(pubs));
  const auto b = osd_blob("HELLO");
  o.feed(b.data(), b.size(), 1000);
  REQUIRE(pubs.size() == 1);
  CHECK(pubs[0].rows == 18);
  CHECK(pubs[0].cols == 50);
  CHECK(pubs[0].cells[0] == 'H');
  CHECK(pubs[0].cells[4] == 'O');
  CHECK(pubs[0].cells[5] == 0);
  CHECK(o.screens() == 1);
}

TEST(osd_screen_holds_inside_interval_latest_wins) {
  std::vector<Pub> pubs;
  OsdScreen o(collect(pubs));
  const auto a = osd_blob("AAA"), b = osd_blob("BBB"), c = osd_blob("CCC");
  o.feed(a.data(), a.size(), 1000);
  o.feed(b.data(), b.size(), 1010);
  o.feed(c.data(), c.size(), 1020);
  CHECK(pubs.size() == 1);
  o.tick(1029);
  CHECK(pubs.size() == 1);
  o.tick(1030);
  REQUIRE(pubs.size() == 2);
  CHECK(pubs[1].cells[0] == 'C');   // latest wins, B never shown
  o.tick(2000);
  CHECK(pubs.size() == 2);          // nothing pending: no re-publish
  CHECK(o.screens() == 2);
}

TEST(osd_screen_ignores_garbage_and_unfinished) {
  std::vector<Pub> pubs;
  OsdScreen o(collect(pubs));
  const std::string junk = "not msp at all $M< garbage";
  o.feed(reinterpret_cast<const uint8_t*>(junk.data()), junk.size(), 1000);
  const auto part = osd_blob("XYZ", -1, /*finish=*/false);
  o.feed(part.data(), part.size(), 1100);
  o.tick(5000);
  CHECK(pubs.empty());
  CHECK(o.screens() == 0);
}

TEST(osd_screen_held_copy_survives_later_partial) {
  // A held screen is the copy taken at its DRAW_SCREEN: a later unfinished
  // snapshot (CLEAR + DRAW_STRING, no DRAW_SCREEN) must not leak into it.
  std::vector<Pub> pubs;
  OsdScreen o(collect(pubs));
  const auto a = osd_blob("AAA"), b = osd_blob("BBB"), z = osd_blob("ZZZ", -1, false);
  o.feed(a.data(), a.size(), 1000);
  o.feed(b.data(), b.size(), 1010);   // held
  o.feed(z.data(), z.size(), 1015);   // unfinished
  o.tick(1040);
  REQUIRE(pubs.size() == 2);
  CHECK(pubs[1].cells[0] == 'B');
}

TEST(osd_screen_sd_canvas_from_set_options) {
  std::vector<Pub> pubs;
  OsdScreen o(collect(pubs));
  const auto sd = osd_blob("SD", /*hd_option=*/0);   // msp_hd_options_e 0 = SD 30x16
  o.feed(sd.data(), sd.size(), 1000);
  REQUIRE(pubs.size() == 1);
  CHECK(pubs[0].rows == 16);
  CHECK(pubs[0].cols == 30);
  CHECK(pubs[0].cells.size() == 480);
  CHECK(pubs[0].cells[1] == 'D');
  const auto hd = osd_blob("HD", /*hd_option=*/1);   // back to HD 50x18
  o.feed(hd.data(), hd.size(), 1100);
  REQUIRE(pubs.size() == 2);
  CHECK(pubs[1].rows == 18);
  CHECK(pubs[1].cols == 50);
}

// The page's overlay (web/ui/src/lib/config.js toOverlayToml, GS mode) carries
// [link.nack] between [link] and the ladder; the loader must take the switch
// and leave the bundle's other NACK keys alone. The string matches the JS
// test's pinned fixture (config.test.mjs "overlay TOML, pinned"), byte for
// byte -- neither carries a "width =" line under [radio]: the receiver
// width is derived from [link] (static_bw / the ladder), not loaded from a
// radio.width key.
TEST(web_overlay_link_nack_switch_loads_over_the_bundle) {
  const std::string overlay =
      "[radio]\nchannels = [40, 64, 112, 144]\nchannel = \"auto\"\n"
      "\n[link]\nstatic_mcs = 3\nstatic_bw = 20\nmax_mcs = 7\n"
      "\n[link.nack]\nenable = true\n"
      "\n[[link.ladder]]\nmcs = 3\nbw = 20\noverhead_base = 0.5\noverhead_enh = 0.25\n";
  const std::string path = "/tmp/webgs_nack_overlay_test.toml";
  { FILE* f = std::fopen(path.c_str(), "w"); REQUIRE(f); std::fputs(overlay.c_str(), f); std::fclose(f); }
  const auto c = maburgs::load_config(MABUR_SOURCE_DIR "/gs/bundle/maburgs.default.toml", nullptr, path);
  CHECK(c.link.nack.enable);
  CHECK(c.link.nack.lookback == 256);
  CHECK(c.link.nack.max_tries == 2);
  CHECK(c.link.static_mcs == 3);
  std::string off = overlay;
  off.replace(off.find("enable = true"), 13, "enable = false");
  { FILE* f = std::fopen(path.c_str(), "w"); REQUIRE(f); std::fputs(off.c_str(), f); std::fclose(f); }
  CHECK(!maburgs::load_config(MABUR_SOURCE_DIR "/gs/bundle/maburgs.default.toml", nullptr, path).link.nack.enable);
  std::remove(path.c_str());
}

MTEST_MAIN

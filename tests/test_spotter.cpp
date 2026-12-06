// Spotter (web/src/spotter.h): the browser GS's passive mode on RxPath. Pins
// its silence, the receive path, the drone-restart reset, the MSP OSD and
// the channel follower on its one card.
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "body_gen.h"
#include "fake_link_card.h"
#include "mabur/config_params.h"
#include "mabur/msp_dp.h"
#include "mabur/msp_source.h"
#include "mabur/sbi.h"
#include "mtest.h"
#include "spotter.h"
#include "web_gs.h"
using namespace webgs;

namespace {
// One body as its own batch: the drain stamp is the body's own.
void rx(Engine& g, const mabur::node::RxBody& m) { g.on_rx(m, m.mono_us); }
maburgs::Config cfg() {
  return maburgs::load_config(MABUR_SOURCE_DIR "/gs/bundle/maburgs.default.toml");
}
// Feed a fresh gen_bodies run (new drone encoder: new seqs, frame_ids from 0)
// shifted to start at t0_us, ticking after every body. Returns the last stamp.
uint64_t feed(Spotter& g, int n_aus, uint64_t t0_us, int drop_every = 0) {
  uint64_t t = t0_us;
  for (auto& b : gen_bodies(n_aus, 16.0, drop_every)) {
    b.mono_us += t0_us;
    t = b.mono_us;
    rx(g, b);
    g.tick(t);
  }
  return t;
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
mabur::node::RxBody telem_body(uint16_t tlm_seq, uint64_t mono_us) {
  mabur::rc::Telem t;
  t.tlm_seq = tlm_seq;
  return rc_body(mabur::rc::pack_telem(t), mono_us);
}
// One full DisplayPort screen: CLEAR, `text` at row 0 col 0, DRAW_SCREEN.
std::vector<uint8_t> osd_blob(const std::string& text) {
  std::vector<uint8_t> s;
  const uint8_t clr = mabur::MSP_DP_CLEAR;
  mabur::msp_append_message(s, mabur::MSP_CMD_DISPLAYPORT, &clr, 1);
  std::vector<uint8_t> ds = {mabur::MSP_DP_DRAW_STRING, 0, 0, 0};
  for (char ch : text) ds.push_back(static_cast<uint8_t>(ch));
  mabur::msp_append_message(s, mabur::MSP_CMD_DISPLAYPORT, ds.data(), ds.size());
  const uint8_t scr = mabur::MSP_DP_DRAW_SCREEN;
  mabur::msp_append_message(s, mabur::MSP_CMD_DISPLAYPORT, &scr, 1);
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
}  // namespace

TEST(spotter_never_sends_over_lossy_replay) {
  int aus = 0;
  Io io;
  io.on_au = [&](Au&&) { ++aus; };
  Spotter g(cfg(), 136, 40, {}, io, {});
  uint64_t t = 0;
  for (auto& b : gen_bodies(/*aus=*/600, /*dt_ms=*/16.0, /*drop_every=*/7)) {
    t = b.mono_us;
    rx(g, b);
    g.tick(t);
  }
  for (int i = 0; i < 400; ++i) g.tick(t += 10000);   // 4 s idle: no keep-alive
  CHECK(g.stats().sends == 0);
  CHECK(aus > 500);
}

// The spotter's LOSS row with the width-only op: the op no
// longer tracks the flying rung, so TransitionEdge fires once at start and
// never again. Pre-FEC must still read real erasures, post-FEC must stay a
// valid number, and a clean link must read ~0 -- bodies tagged at a real
// rate (mcs 4) the fixed op never names.
TEST(spotter_loss_row_reads_real_loss) {
  auto run = [](int drop_every) {
    Io io;
    io.on_au = [](Au&&) {};
    Spotter g(cfg(), 136, 40, {}, io, {});
    uint64_t t = 0;
    for (auto& b : gen_bodies(/*aus=*/600, /*dt_ms=*/16.0, drop_every)) {
      b.mcs = 4;
      t = b.mono_us;
      rx(g, b);
      g.tick(t);
    }
    return g.stats();
  };
  const auto lossy = run(7);
  REQUIRE(lossy.pre_fec_loss.has_value());
  REQUIRE(lossy.residual.has_value());
  CHECK(*lossy.pre_fec_loss > 0.05);                   // ~1 in 7 bodies gone
  const auto clean = run(0);
  REQUIRE(clean.pre_fec_loss.has_value());
  REQUIRE(clean.residual.has_value());
  CHECK(*clean.pre_fec_loss < 0.001);
  CHECK(*clean.residual < 0.001);
  const auto heavy = run(2);                           // half gone: past what FEC repairs
  REQUIRE(heavy.residual.has_value());
  CHECK(*heavy.residual > 0.0);
}

// trunc_base: the sid-0 share of the truncated AUs, the
// layer the NACK protects. Counted from the same AU-end the page sees.
TEST(trunc_base_counts_sid0_truncations) {
  uint64_t base_trunc = 0, enh_trunc = 0;
  Io io;
  io.on_au = [&](Au&& au) {
    if (!au.complete) ++(au.sid == 0 ? base_trunc : enh_trunc);
  };
  Spotter g(cfg(), 136, 40, {}, io, {});
  uint64_t t = 0;
  // A payload bigger than gen_layers()'s window (128 symbols) so most of the
  // frame spends repair credit continuously (frame_hold_syms only holds the
  // last few symbols to the frame end) -- a default-size AU fits the window
  // whole, so every drop_every lands on either an all-source or an
  // all-repair body, which a frame-end batch sized for exactly the frame it
  // covers always survives alone.
  for (auto& b : gen_bodies(/*aus=*/600, /*dt_ms=*/16.0, /*drop_every=*/3,
                            /*payload_bytes=*/45000)) {
    t = b.mono_us;
    rx(g, b);
    g.tick(t);
  }
  REQUIRE(base_trunc > 0);
  REQUIRE(enh_trunc > 0);
  CHECK(g.stats().aus_truncated_base == base_trunc);
  CHECK(g.stats().aus_truncated == base_trunc + enh_trunc);
  CHECK(stats_json(g.stats()).find("\"trunc_base\":" + std::to_string(base_trunc)) !=
        std::string::npos);
}

// A spotter sends nothing and is never fed: no claim, whatever it hears.
TEST(spotter_uplink_stays_none) {
  Io io;
  io.on_au = [](Au&&) {};
  Spotter g(cfg(), 136, 40, {}, io, {});
  uint64_t t = 1'000'000;
  for (uint16_t i = 1; i <= 12; ++i) {
    mabur::rc::Telem tm;
    tm.tlm_seq = i;
    tm.state = 2;
    tm.rcf_rx = 20u * i;
    rx(g, rc_body(mabur::rc::pack_telem(tm), t += 1'000'000));
    g.tick(t);
  }
  CHECK(g.stats().uplink == "none");
  CHECK(!g.stats().uplink_pct);
}

// A spotter has no send path to carry a record wish or an IDR request: the
// calls do not exist on it (web_main makes them on a WebGs only).
template <class T>
constexpr bool takes_vtx_rec = requires(T& t) { t.set_vtx_rec(true); };
template <class T>
constexpr bool takes_idr_requests = requires(T& t) { t.set_idr_requests(4u); };

TEST(spotter_has_no_vtx_rec_call) {
  static_assert(takes_vtx_rec<WebGs> && !takes_vtx_rec<Spotter>);
}

TEST(spotter_has_no_idr_request_call) {
  static_assert(takes_idr_requests<WebGs> && !takes_idr_requests<Spotter>);
}

// Spotter has no tunnel to list parameters over: it has no ParamClient and
// the page's params_json falls back to the static table, every value null.
TEST(spotter_has_no_param_client) {
  const std::string j = params_json(nullptr, 1000);
  CHECK(j.find("\"mode\":\"spotter\"") != std::string::npos);
  CHECK(j.find("\"linked\":false") != std::string::npos);
  size_t pos = 0;
  int id_count = 0, null_value_count = 0;
  while ((pos = j.find("\"id\":", pos)) != std::string::npos) { ++id_count; pos += 5; }
  pos = 0;
  while ((pos = j.find("\"value\":null", pos)) != std::string::npos) {
    ++null_value_count;
    pos += 12;
  }
  CHECK(id_count == static_cast<int>(mabur::cfgparam::kCount));
  CHECK(null_value_count == static_cast<int>(mabur::cfgparam::kCount));
}

// A spotter's link setting is just the configured width (the drone's
// applied-op echo is not in Telem). Its mcs readout comes off the air
// (spotter_mcs_is_base_stream_rx_mcs), never from a Telem.
TEST(spotter_op_is_configured_width_no_mcs) {
  Io io;
  io.on_au = [](Au&&) {};
  Spotter g(cfg(), 136, 40, {}, io, {});
  g.tick(1'000'000);
  CHECK(g.stats().bw == 40);
  CHECK(g.stats().mcs == -1);
  mabur::rc::Telem t;
  t.tlm_seq = 1;
  rx(g, rc_body(mabur::rc::pack_telem(t), 1'000'000));
  g.tick(1'000'000);
  CHECK(g.stats().bw == 40);
  CHECK(g.stats().mcs == -1);
  CHECK(stats_json(g.stats()).find("drone_idr_gs") == std::string::npos);
  Spotter g20(cfg(), 136, 20, {}, io, {});
  CHECK(g20.stats().bw == 20);
}

// The spotter's MCS readout is read off the air: the RX-descriptor MCS of
// CRC-clean BASE-stream (sid 0) bodies only -- enh, probe (next rung's
// candidate MCS) and corrupt bodies never move it, and an unknown rate
// (255: legacy/VHT, or a relay frame without one) keeps the last value.
// Display only: the spotter's link-health op stays width-only.
TEST(spotter_mcs_is_base_stream_rx_mcs) {
  Io io;
  io.on_au = [](Au&&) {};
  Spotter g(cfg(), 136, 40, {}, io, {});
  CHECK(g.stats().mcs == -1);                          // nothing heard yet
  uint64_t t = 1'000'000;
  for (auto b : gen_bodies(20, 16.0, 0)) {
    const int sid = mabur::sbi_peek_stream_id(b.body.data(), b.body.size());
    b.mcs = sid == 0 ? 4 : 7;                          // enh at a different rate
    b.mono_us += t;
    rx(g, b);
  }
  CHECK(g.stats().mcs == 4);
  auto bodies = gen_bodies(2, 16.0, 0);
  mabur::node::RxBody base;
  for (auto& b : bodies)
    if (mabur::sbi_peek_stream_id(b.body.data(), b.body.size()) == 0) base = b;
  base.mcs = 2; base.crc_ok = false;                   // corrupt: ignored
  rx(g, base);
  CHECK(g.stats().mcs == 4);
  base.mcs = 255; base.crc_ok = true;                  // unknown rate: ignored
  rx(g, base);
  CHECK(g.stats().mcs == 4);
  base.mcs = 3;                                        // a real change lands
  rx(g, base);
  CHECK(g.stats().mcs == 3);
}

TEST(drone_temp_from_telem_in_stats_json) {
  Io io;
  io.on_au = [](Au&&) {};
  Spotter g(cfg(), 136, 40, {}, io, {});
  CHECK(stats_json(g.stats()).find("\"drone_temp_c\":null") != std::string::npos);
  mabur::rc::Telem t;
  t.tlm_seq = 1;   // soc_temp_c defaults to -128 = unavailable
  rx(g, rc_body(mabur::rc::pack_telem(t), 1'000'000));
  g.tick(1'000'000);
  CHECK(stats_json(g.stats()).find("\"drone_temp_c\":null") != std::string::npos);
  t.tlm_seq = 2;
  t.soc_temp_c = 67;
  rx(g, rc_body(mabur::rc::pack_telem(t), 2'000'000));
  g.tick(2'000'000);
  CHECK(stats_json(g.stats()).find("\"drone_temp_c\":67") != std::string::npos);
}

TEST(rec_status_from_telem_in_stats_json) {
  Io io;
  io.on_au = [](Au&&) {};
  Spotter g(cfg(), 136, 40, {}, io, {});
  CHECK(!g.stats().rec_status.has_value());
  CHECK(stats_json(g.stats()).find("\"rec_state\":null") != std::string::npos);
  mabur::rc::Telem t;
  t.tlm_seq = 1;
  t.rec_status = static_cast<uint8_t>(2 | (5 << 2));   // Error, LowSpace
  rx(g, rc_body(mabur::rc::pack_telem(t), 1'000'000));
  g.tick(1'000'000);
  REQUIRE(g.stats().rec_status.has_value());
  const std::string j = stats_json(g.stats());
  CHECK(j.find("\"rec_state\":2") != std::string::npos);
  CHECK(j.find("\"rec_err\":5") != std::string::npos);
}

TEST(spotter_drone_restart_resets_and_flows) {
  int n = 0;
  Io io;
  io.on_au = [&](Au&&) { ++n; };
  Spotter g(cfg(), 136, 40, {}, io, {});
  uint64_t t = 1'000'000;
  rx(g, telem_body(5000, t));
  t = feed(g, 60, t);
  rx(g, telem_body(5001, t));
  CHECK(n > 50);
  CHECK(g.resets() == 0);
  t += 100'000;
  rx(g, telem_body(0, t));                           // maburd restarted
  g.tick(t);
  CHECK(g.resets() == 1);
  n = 0;
  feed(g, 60, t + 16'000);
  CHECK(n > 50);
  CHECK(g.stats().sends == 0);
}

TEST(spotter_msp_bodies_reach_on_osd) {
  std::vector<Pub> pubs;
  Io io;
  io.on_au = [](Au&&) {};
  io.on_osd = collect(pubs);
  Spotter g(cfg(), 136, 40, {}, io, {});
  const uint64_t t = 1'000'000;
  const auto bodies = msp_bodies("HELLO", t);
  REQUIRE(!bodies.empty());
  for (const auto& b : bodies) { rx(g, b); g.tick(t); }
  REQUIRE(pubs.size() == 1);
  CHECK(pubs[0].rows == 18);
  CHECK(pubs[0].cells[0] == 'H');
  CHECK(g.stats().osd_snaps == 1);
  CHECK(g.stats().osd_screens == 1);
  CHECK(g.stats().sends == 0);   // OSD never opens a send path in Spotter
  const auto j = stats_json(g.stats());
  CHECK(j.find("\"osd_snaps\":1") != std::string::npos);
  CHECK(j.find("\"osd_screens\":1") != std::string::npos);
}

TEST(msp_disabled_publishes_nothing) {
  std::vector<Pub> pubs;
  Io io;
  io.on_au = [](Au&&) {};
  io.on_osd = collect(pubs);
  auto c = cfg();
  c.msp.enable = false;
  Spotter g(c, 136, 40, {}, io, {});
  const uint64_t t = 1'000'000;
  for (const auto& b : msp_bodies("OFF", t)) { rx(g, b); g.tick(t); }
  CHECK(pubs.empty());
  CHECK(g.stats().osd_snaps == 0);
  CHECK(g.stats().osd_screens == 0);
}

TEST(osd_without_on_osd_is_counted_not_crashing) {
  // Replay/Node builds leave Io::on_osd unset.
  Io io;
  io.on_au = [](Au&&) {};
  Spotter g(cfg(), 136, 40, {}, io, {});
  const uint64_t t = 1'000'000;
  for (const auto& b : msp_bodies("X", t)) { rx(g, b); g.tick(t); }
  CHECK(g.stats().osd_screens == 1);
}

namespace {
// Spotter mode on one fake card at the link width, the bundle config with
// the channel set. The follower runs on tick(); the card is the fake, so a
// retune is synchronous unless retune_deferred (relay-style).
struct SpotRig {
  maburgs::Config c = cfg();
  FakeCard card;
  std::unique_ptr<Spotter> g;
  uint64_t t = 1'000'000;
  int aus = 0;
  explicit SpotRig(uint8_t start = 40) {
    c.radio.channels = {40, 64, 112, 144};
    card.ch = start; card.width_mhz = 40;
    Io io;
    io.on_au = [this](Au&&) { ++aus; };
    g = std::make_unique<Spotter>(c, start, 40, std::vector<maburgs::LinkCard*>{&card}, io, Spotter::Opts{});
  }
  SpotRig(const SpotRig&) = delete;
  SpotRig& operator=(const SpotRig&) = delete;
  void ticks(int n, int step_ms = 10) {
    for (int i = 0; i < n; ++i) {
      t += static_cast<uint64_t>(step_ms) * 1000;
      g->begin_pass(t);
      g->tick(t);
    }
  }
  // One video body heard on `ch` (a CRC-good canonical body).
  void frame_on(uint8_t ch) {
    auto b = gen_bodies(1, 16.0, 0).front();
    b.mono_us = t;
    b.rx_channel = ch;
    rx(*g, b);
  }
  // The real GS's RCF heard on rx_ch, ordering hop_ch/epoch (tagged with the
  // default key: the spotter never checks it).
  void rcf_on(uint8_t rx_ch, uint8_t hop_ch, uint8_t epoch) {
    mabur::rc::Rcf r;
    r.hop_ch = hop_ch;
    r.hop_epoch = epoch;
    rx(*g, rc_body(mabur::rc::pack_rcf(r), t, rx_ch));
  }
  int retunes() const {
    int n = 0;
    for (auto& s : card.calls) n += s.rfind("retune ", 0) == 0;
    return n;
  }
  std::string state() const { return g->stats().follow_state.value_or("none"); }
};
}  // namespace

TEST(spotter_roster_sweeps_from_start_and_retunes_the_card) {
  SpotRig r(40);
  CHECK(r.state() == "sweeping");
  r.ticks(1);                                     // on 40 already: no retune, the dwell starts
  CHECK(r.retunes() == 0);
  r.ticks(15);                                    // 150 ms, nothing heard
  CHECK(r.card.ch == 64);
  CHECK(r.card.calls.back() == "retune 64");
  r.ticks(15);
  CHECK(r.card.ch == 112);
  CHECK(r.g->stats().channel == 112);             // the card's live channel
  CHECK(r.g->stats().follows == 0);
  CHECK(r.g->stats().sends == 0);
}

TEST(spotter_locks_on_a_frame_follows_an_rcf_and_confirms) {
  SpotRig r(40);
  r.ticks(1);
  r.frame_on(40);
  CHECK(r.state() == "locked");
  r.rcf_on(40, 64, 1);
  CHECK(r.state() == "following");
  CHECK(r.retunes() == 0);                        // the card moves on the next tick
  r.ticks(1);
  CHECK(r.card.ch == 64);
  CHECK(r.card.calls.back() == "retune 64");
  r.frame_on(64);
  CHECK(r.state() == "locked");
  CHECK(r.g->stats().channel == 64);
  CHECK(r.g->stats().follows == 1);
  // DISC (any GS frame) refreshes the lock, no transmit in response
  mabur::rc::Disc d;
  r.ticks(90);                                    // 900 ms quiet
  rx(*r.g, rc_body(mabur::rc::pack_disc(d), r.t, 64));
  r.ticks(50);                                    // 500 ms more: < silence_ms since the DISC
  CHECK(r.state() == "locked");
  CHECK(r.g->stats().sends == 0);
  // the move left the video path alone: AUs keep coming on 64
  const int before = r.aus;
  for (auto& b : gen_bodies(5, 16.0, 0)) { b.mono_us = (r.t += 16000); b.rx_channel = 64; rx(*r.g, b); r.g->tick(r.t); }
  CHECK(r.aus > before);
}

TEST(spotter_follow_timeout_returns_the_card) {
  SpotRig r(40);
  r.ticks(1);
  r.frame_on(40);
  r.rcf_on(40, 64, 1);
  r.ticks(1);
  REQUIRE(r.card.ch == 64);
  r.ticks(201);                                   // > confirm_ms with nothing on 64
  CHECK(r.state() == "locked");
  CHECK(r.card.ch == 40);
  CHECK(r.card.calls.back() == "retune 40");
}

// Review Focus 4 (glue half): the retune is re-issued every tick until the
// card takes it (a RadioFrontend refuses pre-ready).
TEST(spotter_retune_is_retried_until_the_card_takes_it) {
  SpotRig r(40);
  r.ticks(16);                                    // dwell over: wants 64
  r.card.retune_ok = false;
  r.card.ch = 40;                                 // the fake refused: still on 40
  const int n0 = r.retunes();
  r.ticks(3);
  CHECK(r.retunes() == n0 + 3);
  r.card.retune_ok = true;
  r.ticks(1);
  CHECK(r.card.ch == 64);
}

TEST(spotter_relay_style_card_dwell_counts_from_ready) {
  SpotRig r(40);
  r.card.retune_deferred = true;
  r.ticks(16);                                    // -> retune 64, card not ready yet
  REQUIRE(r.card.ch == 64);
  REQUIRE(!r.card.is_ready);
  const int n = r.retunes();
  r.ticks(30);                                    // 300 ms: no second retune, no advance (dwell not started)
  CHECK(r.retunes() == n);
  CHECK(r.card.ch == 64);
  r.card.is_ready = true;                         // STATUS: tuned
  r.ticks(1);                                     // reported
  r.ticks(14);
  CHECK(r.card.ch == 64);
  r.ticks(1);                                     // 150 ms on the member
  CHECK(r.card.ch == 112);
}

TEST(spotter_needs_no_send) {
  Io io;
  Spotter s(cfg(), 136, 40, {}, io, {});   // there is no send path to supply
  CHECK(s.stats().sends == 0);
}

TEST(stats_json_carries_channel_fields_spotter) {
  // spotter with a card: channel from the card, no core fields
  FakeCard sc; sc.ch = 64; sc.width_mhz = 40;
  Io io; io.on_au = [](Au&&) {};
  Spotter s(cfg(), 64, 40, {&sc}, io, {});
  const std::string sj = stats_json(s.stats());
  CHECK(sj.find("\"channel\":64") != std::string::npos);
  CHECK(sj.find("\"scan_state\":null") != std::string::npos);
  CHECK(sj.find("\"hop\":null") != std::string::npos);
}

TEST(stats_json_carries_follow_fields_for_spotter_only) {
  SpotRig r(40);
  std::string js = stats_json(r.g->stats());
  CHECK(js.find("\"follow_state\":\"sweeping\"") != std::string::npos);
  CHECK(js.find("\"follows\":0") != std::string::npos);
  CHECK(js.find("\"scan_state\":null") != std::string::npos);
  // spotter without a roster (replay): no follower, null
  Io io; io.on_au = [](Au&&) {};
  Spotter s(cfg(), 136, 40, {}, io, {});
  js = stats_json(s.stats());
  CHECK(js.find("\"follow_state\":null") != std::string::npos);
  CHECK(!s.stats().follow_state.has_value());
}

TEST(nack_stats_null_in_spotter) {
  Io io;
  io.on_au = [](Au&&) {};
  Spotter s(cfg(), 136, 40, {}, io, {});
  CHECK(!s.stats().nack.has_value());
  CHECK(stats_json(s.stats()).find("\"nack\":null") != std::string::npos);
}

TEST(stats_report_drone_armed_spotter) {
  Io io;
  io.on_au = [](Au&&) {};
  Spotter s(cfg(), 136, 40, {}, io, {});
  mabur::rc::Telem t;
  t.tlm_seq = 1;
  t.flags = mabur::rc::kTelemArmKnown | mabur::rc::kTelemArmed;
  uint64_t now = 1'000'000;
  s.begin_pass(now);
  rx(s, rc_body(mabur::rc::pack_telem(t), now));
  s.tick(now);
  const Stats st = s.stats();
  REQUIRE(st.drone_armed.has_value());
  CHECK(*st.drone_armed);
  CHECK(!st.drone_lp.has_value());
  const std::string sj = stats_json(st);
  CHECK(sj.find("\"drone_armed\":true") != std::string::npos);
  CHECK(sj.find("\"drone_lp\":null") != std::string::npos);

  now += 3'500'000;
  s.begin_pass(now);
  s.tick(now);
  CHECK(!s.stats().drone_armed.has_value());
  CHECK(stats_json(s.stats()).find("\"drone_armed\":null") != std::string::npos);
}


MTEST_MAIN

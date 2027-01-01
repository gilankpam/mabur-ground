// RxPath (gs/src/rx_path.h): the shared receive path. Pins the session gate,
// the arrival meta, the gap policy switch, the half-AU drop on a session edge
// and the switch to the drone's blocks per packet, all against the real
// Aggregator and FrameStream.
#include <cstdint>
#include <utility>
#include <vector>

#include "body_gen.h"
#include "config.h"
#include "mtest.h"
#include "rx_path.h"

namespace {
maburgs::Config cfg() {
  return maburgs::load_config(MABUR_SOURCE_DIR "/gs/bundle/maburgs.default.toml");
}

struct Rec {
  int begins = 0;
  std::vector<std::vector<uint8_t>> aus;  // bytes per begun AU
  std::vector<bool> complete;             // per end_frame
  std::vector<maburgs::AuLatMeta> lats;   // per end_frame
  int n_complete() const {
    int n = 0;
    for (bool c : complete) n += c ? 1 : 0;
    return n;
  }
};

// A test clock the feed advances to each body's stamp.
struct Clk {
  uint64_t us = 0;
  maburgs::RxPath::Clock clock() {
    return {[this] { return us / 1000; }, [this] { return us; }};
  }
};

maburgs::FrameStream::Callbacks callbacks(Rec& r) {
  auto add = [&r](const uint8_t* d, size_t n) {
    if (!r.aus.empty()) r.aus.back().insert(r.aus.back().end(), d, d + n);
  };
  return {[&r](const mabur::framewire::FrameHdr&, uint8_t, uint8_t) {
            ++r.begins;
            r.aus.emplace_back();
          },
          add,
          [&r](bool c, const maburgs::AuLatMeta& lat) {
            r.complete.push_back(c);
            r.lats.push_back(lat);
          },
          add};
}

// Feeds bodies[from, to) the way the radio loop does: the clock follows the
// body stamps, one drain stamp per body (kDrainLead ahead of the clock, so
// the two stamps are told apart), a poll after each.
constexpr uint64_t kDrainLead = 7;
void feed(maburgs::RxPath& rx, Clk& clk, const std::vector<mabur::node::RxBody>& b,
          size_t from, size_t to) {
  for (size_t i = from; i < to && i < b.size(); ++i) {
    clk.us = b[i].mono_us;
    rx.set_batch_drain_us(clk.us + kDrainLead);
    rx.on_rx_body(b[i]);
    rx.poll(clk.us / 1000);
  }
}

// Index of the first body of AU `au` (gen_bodies stamps AU i at i * dt_ms).
size_t au_start(const std::vector<mabur::node::RxBody>& b, int au, double dt_ms) {
  const uint64_t t = static_cast<uint64_t>(au * dt_ms * 1000.0);
  size_t i = 0;
  while (i < b.size() && b[i].mono_us < t) ++i;
  return i;
}

// AU i's Annex-B bytes exactly as gen_bodies builds them (default payload).
std::vector<uint8_t> au_bytes(int i) {
  const int sid = i % 2;
  std::vector<uint8_t> ab = {0, 0, 0, 1, static_cast<uint8_t>((i == 0 ? 19 : 1) << 1),
                             static_cast<uint8_t>(sid + 1)};
  for (int b = 0; b < 2400; ++b) ab.push_back(static_cast<uint8_t>((b * 131 + i * 7) & 0xFF));
  return ab;
}

// gen_bodies starting at t0_ms.
std::vector<mabur::node::RxBody> bodies_at(int n_aus, double dt_ms, double t0_ms) {
  auto b = gen_bodies(n_aus, dt_ms, 0);
  for (auto& m : b) m.mono_us += static_cast<uint64_t>(t0_ms * 1000.0);
  return b;
}

// A gap timeout floor under the wait feed_with_gap's stream needs (~35 ms), so
// the policy leaves it.
maburgs::Config low_floor_cfg() {
  auto c = cfg();
  c.video.frame_gap_timeout_ms = 20;
  return c;
}

// 2 s of AUs every 10 ms, update_gap each AU: enough for the policy to learn
// a send rate and leave low_floor_cfg's floor.
void feed_with_gap(maburgs::RxPath& rx, Clk& clk, double t0_ms = 0) {
  const auto b = bodies_at(200, 10.0, t0_ms);
  uint64_t last_ms = 0;
  for (const auto& m : b) {
    clk.us = m.mono_us;
    rx.on_rx_body(m);
    const uint64_t ms = clk.us / 1000;
    if (ms != last_ms) rx.update_gap(ms);
    last_ms = ms;
    rx.poll(ms);
  }
  rx.update_gap(last_ms + 10);
}
}  // namespace

TEST(gate_blocks_until_frame_wire) {
  const auto c = cfg();
  Rec r;
  Clk clk;
  maburgs::RxPath rx(c, 1, {}, callbacks(r), clk.clock());
  const auto b = gen_bodies(20, 16.0, 0);
  const size_t mid = au_start(b, 10, 16.0);
  feed(rx, clk, b, 0, mid);
  CHECK(r.begins == 0);
  CHECK(rx.agg().card(0).video_bodies > 0);
  CHECK(!rx.frame_wire());
  CHECK(rx.set_frame_wire(true));
  CHECK(rx.frame_wire());
  feed(rx, clk, b, mid, b.size());
  CHECK(rx.frames().frames_clean() == 10);
}

TEST(set_frame_wire_same_value_is_noop) {
  const auto c = cfg();
  Rec r;
  Clk clk;
  maburgs::RxPath rx(c, 1, {}, callbacks(r), clk.clock());
  CHECK(!rx.set_frame_wire(false));
  CHECK(rx.set_frame_wire(true));
  CHECK(!rx.set_frame_wire(true));
}

TEST(no_gate_feeds_always) {
  const auto c = cfg();
  Rec r;
  Clk clk;
  maburgs::RxPath rx(c, 1, {.session_gate = false}, callbacks(r), clk.clock());
  CHECK(rx.frame_wire());
  const auto b = gen_bodies(10, 16.0, 0);
  feed(rx, clk, b, 0, b.size());
  CHECK(rx.frames().frames_clean() == 10);
  CHECK(r.n_complete() == 10);
}

TEST(arrival_meta_reaches_end_frame) {
  const auto c = cfg();
  // FrameStream reads a 0 stamp as "unknown", so start the run off zero.
  auto b = gen_bodies(4, 16.0, 0);
  for (auto& m : b) m.mono_us += 1'000'000;
  for (bool meta : {true, false}) {
    Rec r;
    Clk clk;
    maburgs::RxPath rx(c, 1, {.arrival_meta = meta}, callbacks(r), clk.clock());
    rx.set_frame_wire(true);
    feed(rx, clk, b, 0, b.size());
    REQUIRE(!r.lats.empty());
    CHECK(r.lats[0].t_first_us == (meta ? b[0].mono_us : 0));
    const auto& l = r.lats[0];
    CHECK(l.t_push_us == (meta ? l.t_drain_us - kDrainLead : 0));
    CHECK(meta ? l.t_push_us >= b[0].mono_us : l.t_drain_us == 0);
  }
}

TEST(fixed_gap_when_not_adaptive) {
  const auto c = low_floor_cfg();
  Rec r;
  Clk clk;
  maburgs::RxPath rx(c, 1, {.adaptive_gap = false}, callbacks(r), clk.clock());
  rx.set_frame_wire(true);
  feed_with_gap(rx, clk);
  rx.update_gap(5000);
  CHECK(rx.frames().gap_ms(0) == static_cast<uint64_t>(c.video.frame_gap_timeout_ms));
}

TEST(adaptive_gap_follows_policy) {
  const auto c = low_floor_cfg();
  Rec r;
  Clk clk;
  maburgs::RxPath rx(c, 1, {}, callbacks(r), clk.clock());
  rx.set_frame_wire(true);
  feed_with_gap(rx, clk);
  CHECK(rx.frames().gap_ms(0) == static_cast<uint64_t>(rx.gap_policy().timeout_ms(0)));
  // The policy left its floor, so the fixed-gap test above is not vacuous.
  CHECK(rx.frames().gap_ms(0) != static_cast<uint64_t>(c.video.frame_gap_timeout_ms));
  // At most one update a second.
  const uint64_t t = 100'000;
  rx.update_gap(t);
  rx.frames().set_gap_timeout(0, 1);
  rx.update_gap(t + 999);
  CHECK(rx.frames().gap_ms(0) == 1);
  rx.update_gap(t + 1000);
  CHECK(rx.frames().gap_ms(0) == static_cast<uint64_t>(rx.gap_policy().timeout_ms(0)));
}

TEST(frame_wire_drop_discards_half_au) {
  const auto c = cfg();
  Rec r;
  Clk clk;
  maburgs::RxPath rx(c, 1, {}, callbacks(r), clk.clock());
  rx.set_frame_wire(true);
  const auto b = gen_bodies(2, 16.0, 0);
  const size_t au1 = au_start(b, 1, 16.0);
  // AU 0's first body only: FEC rebuilds a whole AU from all but one of its
  // bodies, so anything more could complete it before the edge.
  REQUIRE(au1 >= 2);
  feed(rx, clk, b, 0, 1);
  CHECK(r.begins == 1);
  CHECK(r.complete.empty());
  CHECK(rx.set_frame_wire(false));
  CHECK(rx.set_frame_wire(true));
  feed(rx, clk, b, au1, b.size());
  // AU 0's half ends truncated at the edge; AU 1 is the only complete AU
  // and carries none of AU 0's bytes.
  REQUIRE(r.complete.size() == 2 && r.aus.size() == 2);
  CHECK(!r.complete[0] && r.complete[1]);
  CHECK(r.n_complete() == 1);
  CHECK(r.aus[1] == au_bytes(1));
}

MTEST_MAIN

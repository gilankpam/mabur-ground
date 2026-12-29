// RxPath (gs/src/rx_path.h): the shared receive path. Pins the session gate,
// the arrival meta, the gap policy switch, the half-AU drop on a session edge
// and the switch to the drone's blocks per packet, all against the real
// Aggregator and FrameStream.
#include <cstdint>
#include <utility>
#include <vector>

#include "block_limits.h"
#include "body_gen.h"
#include "config.h"
#include "mabur/probe_wire.h"
#include "mabur/sbi.h"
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

// gen_bodies at `blocks` per packet, starting at t0_ms.
std::vector<mabur::node::RxBody> bodies_at(int n_aus, double dt_ms, double t0_ms,
                                           int blocks) {
  auto b = gen_bodies(n_aus, dt_ms, 0, 2400, 0, blocks);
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
void feed_with_gap(maburgs::RxPath& rx, Clk& clk, double t0_ms = 0, int blocks = 4) {
  const auto b = bodies_at(200, 10.0, t0_ms, blocks);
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

TEST(block_limits_scale_with_the_blocks_in_a_packet) {
  for (int n : {1, 2, 4}) {
    const auto l = maburgs::block_limits(n);
    const auto u = static_cast<uint32_t>(n);
    CHECK(l.seq_horizon == 128 * u && l.arrival_guard == 48 * u && l.nack_lookback == 64 * u);
    CHECK(l.s3_min_syms == 13 * u && l.probe_min_syms == 4 * u);
  }
}

TEST(follows_the_drone_from_a_cold_start) {
  const auto c = cfg();
  for (int n : {1, 2, 4}) {
    Rec r;
    Clk clk;
    maburgs::RxPath rx(c, 1, {.session_gate = false}, callbacks(r), clk.clock());
    std::vector<int> calls;
    rx.set_blocks_sink([&](int blocks) { calls.push_back(blocks); });
    CHECK(rx.agg().blocks_per_packet() == 1);
    const auto b = gen_bodies(10, 16.0, 0, 2400, 0, n);
    feed(rx, clk, b, 0, b.size());
    CHECK(rx.frames().frames_clean() == 10);  // the first packet counts too
    CHECK(rx.agg().blocks_per_packet() == n);
    CHECK(rx.agg().decoder().arrival_guard(0) == static_cast<uint32_t>(48 * n));
    CHECK(calls == (n == 1 ? std::vector<int>{} : std::vector<int>{n}));
  }
}

TEST(follows_a_drone_that_restarts_with_another_value) {
  const auto c = cfg();
  Rec r;
  Clk clk;
  maburgs::RxPath rx(c, 1, {.session_gate = false}, callbacks(r), clk.clock());
  std::vector<int> calls;
  rx.set_blocks_sink([&](int blocks) { calls.push_back(blocks); });
  size_t fed = 0;
  double t0 = 0;
  for (int n : {1, 4, 2}) {
    const bool last = n == 2;
    const auto b = bodies_at(last ? 10 : 11, 16.0, t0, n);
    // A run cut after the first body of AU 10 ends in half a frame.
    const size_t to = last ? b.size() : au_start(b, 1, t0 + 160.0) + 1;
    feed(rx, clk, b, 0, to);
    fed += to;
    t0 += 2000;
  }
  CHECK(calls == std::vector<int>({4, 2}));
  REQUIRE(r.complete.size() == 32 && r.begins == 32);
  for (size_t i = 0; i < r.complete.size(); ++i)
    CHECK(r.complete[i] == (i != 10 && i != 21));
  // The cards' own counts run through the switches.
  CHECK(rx.agg().card(0).frames == fed);
  CHECK(rx.agg().card(0).video_bodies == fed);
}

TEST(damaged_or_unknown_sizes_never_switch) {
  const auto c = cfg();
  Rec r;
  Clk clk;
  maburgs::RxPath rx(c, 1, {.session_gate = false}, callbacks(r), clk.clock());
  std::vector<int> calls;
  rx.set_blocks_sink([&](int blocks) { calls.push_back(blocks); });
  const auto four = gen_bodies(1, 16.0, 0);
  REQUIRE(four.size() >= 3);
  auto damaged = four[0];
  damaged.crc_ok = false;
  auto unknown = four[1];
  unknown.body[4] = 500 & 0xFF;
  unknown.body[5] = 500 >> 8;
  auto msp = four[2];
  msp.body[3] = mabur::kMspStreamId;
  REQUIRE(mabur::sbi_peek_block_payload(msp.body.data(), msp.body.size()) == 346);
  feed(rx, clk, {damaged, unknown, msp}, 0, 3);
  CHECK(calls.empty());
  CHECK(rx.agg().blocks_per_packet() == 1);
  const auto b = bodies_at(10, 16.0, 100, 1);
  feed(rx, clk, b, 0, b.size());
  CHECK(rx.frames().frames_clean() == 10);
  CHECK(calls.empty());
}

TEST(own_video_returns_after_another_drone_is_heard) {
  const auto c = cfg();
  Rec r;
  Clk clk;
  maburgs::RxPath rx(c, 1, {.session_gate = false}, callbacks(r), clk.clock());
  std::vector<int> calls;
  rx.set_blocks_sink([&](int blocks) { calls.push_back(blocks); });
  const auto own = gen_bodies(12, 16.0, 0, 2400, 0, 1);
  const auto other = gen_bodies(12, 16.0, 0, 2400, 0, 4);
  std::vector<mabur::node::RxBody> mixed;
  size_t o = au_start(other, 4, 16.0);
  const size_t o_end = au_start(other, 7, 16.0);
  for (size_t i = 0; i < own.size(); ++i) {
    mixed.push_back(own[i]);
    if (own[i].mono_us >= 64'000 && o < o_end) {
      mixed.push_back(other[o++]);
      mixed.back().mono_us = own[i].mono_us;
    }
  }
  REQUIRE(o > au_start(other, 4, 16.0));
  feed(rx, clk, mixed, 0, mixed.size());
  CHECK(calls.size() >= 2);
  CHECK(rx.agg().blocks_per_packet() == 1);
  REQUIRE(r.complete.size() == r.aus.size() && r.aus.size() >= 4);
  for (int au = 8; au < 12; ++au) {
    const size_t i = r.aus.size() - 12 + static_cast<size_t>(au);
    CHECK(r.complete[i]);
    CHECK(r.aus[i] == au_bytes(au));
  }
}

// Two drones, each at its own count, the other one heard only where the link
// does not live: every frame of ours comes out as if we were alone.
TEST(bodies_that_may_not_switch_leave_the_own_stream_whole) {
  const auto c = cfg();
  for (const auto& [own_n, other_n] : {std::pair{1, 4}, std::pair{4, 1}}) {
    Rec r;
    Clk clk;
    maburgs::RxPath rx(c, 2, {.session_gate = false}, callbacks(r), clk.clock());
    std::vector<int> calls;
    rx.set_blocks_sink([&](int blocks) { calls.push_back(blocks); });
    const auto own = gen_bodies(12, 16.0, 0, 2400, 0, own_n);
    auto other = gen_bodies(12, 16.0, 0, 2400, 0, other_n);
    size_t o = 0;
    for (const auto& m : own) {
      clk.us = m.mono_us;
      rx.on_rx_body(m);
      for (; o < other.size() && other[o].mono_us <= clk.us; ++o) {
        other[o].card_id = 1;
        rx.on_rx_body(other[o], /*may_switch=*/false);
      }
      rx.poll(clk.us / 1000);
    }
    REQUIRE(o == other.size());
    CHECK(calls == (own_n == 1 ? std::vector<int>{} : std::vector<int>{own_n}));
    CHECK(rx.agg().blocks_per_packet() == own_n);
    REQUIRE(r.aus.size() == 12);
    CHECK(r.n_complete() == 12);
    for (int au = 0; au < 12; ++au) CHECK(r.aus[static_cast<size_t>(au)] == au_bytes(au));
  }
}

TEST(a_probe_packet_alone_switches) {
  const auto c = cfg();
  Rec r;
  Clk clk;
  maburgs::RxPath rx(c, 1, {.session_gate = false}, callbacks(r), clk.clock());
  std::vector<int> order;  // the blocks sink's value, 0 for the probe sink
  rx.set_blocks_sink([&](int blocks) { order.push_back(blocks); });
  rx.agg().set_probe_sink([&](uint8_t, const mabur::node::RxBody&) { order.push_back(0); });
  mabur::node::RxBody m;
  m.crc_ok = true;
  m.body = mabur::probe::build_probe_body({}, 2, 694);
  rx.on_rx_body(m);
  CHECK(rx.agg().blocks_per_packet() == 2);
  CHECK(order == std::vector<int>({2, 0}));
}

// The new drone's seqs start anywhere, and its symbols are another size: the
// send rate learned before the switch must not reach the wait after it.
TEST(a_switch_restarts_the_gap_policy) {
  const auto c = low_floor_cfg();
  Rec r;
  Clk clk;
  maburgs::RxPath rx(c, 1, {.session_gate = false}, callbacks(r), clk.clock());
  const auto floor = static_cast<uint64_t>(c.video.frame_gap_timeout_ms);
  feed_with_gap(rx, clk, 0, 4);
  REQUIRE(rx.gap_policy().us_per_symbol(0) > 0 && rx.frames().gap_ms(0) != floor);
  // A probe is the first packet of the new drone: neither video layer has a
  // seq yet when the policy next looks.
  mabur::node::RxBody m;
  m.crc_ok = true;
  m.body = mabur::probe::build_probe_body({}, 1, 1390);
  rx.on_rx_body(m);
  rx.update_gap(2005);
  CHECK(rx.gap_policy().us_per_symbol(0) == 0);
  CHECK(rx.frames().gap_ms(0) == floor && rx.frames().gap_ms(1) == floor);
  feed_with_gap(rx, clk, 3000, 1);
  // A layer's AU is 2 symbols of 1376 B every 20 ms, 10 ms each.
  for (int s = 0; s < 2; ++s) {
    CHECK(rx.gap_policy().us_per_symbol(s) >= 9'000);
    CHECK(rx.gap_policy().us_per_symbol(s) < 11'000);
  }
}

MTEST_MAIN

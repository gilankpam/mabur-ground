// The rung-transition edge-detect wiring (gs/src/transition_edge.h): which
// instant-demote windows get settle-blanked at an op change. Both residual
// windows are blanked: with only the base (base) one blanked, the enh (enh)
// window kept the abandonment-horizon's late booking of old-rung loss and
// re-fired the demote the tick the controller's enh_settle_ms gate opened
// (flights 20/21: 13 of 14 enh_residual cascades double-stepped at exactly
// 300 ms and were promoted straight back). The dry-run e2e never runs the
// ladder, so this is the host-side pin for that wiring.
// The util windows are on the edge too (flight 0026): attribution keeps
// debris out of them, but nothing else empties the 500 ms of legitimately
// booked old-rung loss the cascade would re-decide on. They are cleared,
// not settle-blanked.
#include <type_traits>

#include "mtest.h"
#include "transition_edge.h"
#include "mabur/uep_encoder.h"
using namespace maburgs;

namespace {

mabur::UepDecoder make_dec() {
  std::array<mabur::UepLayerCfg, 2> layers{};
  for (auto& l : layers) {
    l.fec = mabur::SwConfig{512, 8, 0.5};
  }
  return mabur::UepDecoder(layers);
}

OpPoint op_at(int mcs, double ov = 1.0, int bw = 20) {
  OpPoint o;
  o.mcs = mcs;
  o.overhead_base = ov;
  o.bw = bw;
  return o;
}

// Old-rung loss sitting in a window: 40 % abandoned, would demote for 500 ms.
void book_loss(LossWindow& w, double t) {
  w.add(0, 0, t - 100.0);
  w.add(100, 60, t);
}

}  // namespace

TEST(mcs_edge_blanks_both_residual_windows) {
  auto dec = make_dec();
  LossWindow base(500), enh(500), u_base(500), u_enh(500);
  TransitionEdge edge;
  CHECK(edge.on_tick(op_at(5), dec, base, enh, u_base, u_enh, 1000.0));  // first sight arms both
  book_loss(base, 2000.0);
  book_loss(enh, 2000.0);
  CHECK(base.sample(2000.0).valid && base.sample(2000.0).loss > 0.0);
  CHECK(enh.sample(2000.0).valid && enh.sample(2000.0).loss > 0.0);

  // Demote 5 -> 4 at t=2050: both residual inputs cleared at once.
  CHECK(edge.on_tick(op_at(4), dec, base, enh, u_base, u_enh, 2050.0));
  CHECK(!base.sample(2050.0).valid);
  CHECK(!enh.sample(2050.0).valid);

  // Horizon-lag booking of old-rung abandonment inside the settle is
  // swallowed, and after the settle the window is still empty.
  base.add(200, 120, 2100.0);
  enh.add(200, 120, 2100.0);
  CHECK(!base.sample(2350.0).valid);
  CHECK(!enh.sample(2350.0).valid);

  // Fresh current-rung loss after the settle still demotes.
  enh.add(300, 170, 2400.0);
  auto fresh = enh.sample(2400.0);
  CHECK(fresh.valid);
  CHECK(fresh.loss > 0.49 && fresh.loss < 0.51);
}

// Loss attributed by rate: an MCS edge clears the residual windows and
// swallows only the edge tick; the new rung's loss counts from the next one.
// A width-only edge cannot be told apart by rate and keeps the settle.
TEST(with_loss_attributed_by_rate_an_mcs_edge_settles_nothing) {
  auto dec = make_dec();
  LossWindow base(500), enh(500), u_base(500), u_enh(500);
  TransitionEdge edge;
  edge.on_tick(op_at(5), dec, base, enh, u_base, u_enh, 1000.0, true);
  book_loss(base, 2000.0);
  book_loss(enh, 2000.0);
  CHECK(edge.on_tick(op_at(4), dec, base, enh, u_base, u_enh, 2050.0, true));
  base.add(200, 120, 2050.0);                 // settled before the new rate was named
  CHECK(!base.sample(2050.0).valid);
  base.add(300, 170, 2060.0);                 // the new rung's own loss
  enh.add(300, 170, 2060.0);
  CHECK(base.sample(2060.0).valid && base.sample(2060.0).loss > 0.49);
  CHECK(enh.sample(2060.0).valid && enh.sample(2060.0).loss > 0.4);

  OpPoint wide = op_at(4);
  wide.bw = 40;
  CHECK(edge.on_tick(wide, dec, base, enh, u_base, u_enh, 3000.0, true));
  base.add(400, 200, 3100.0);
  CHECK(!base.sample(3100.0).valid);
}

TEST(mcs_edge_clears_both_util_windows_without_a_swallow) {
  // Flight 0026: the 500 ms util windows were never cleared at
  // a transition, only the residual ones, so in the fade regime (100 ms
  // confirm, 150 ms spacing) one real demote kept stepping every 150 ms on
  // the same old-rung bookings -- u collapsed to 0 in one tick exactly
  // 500 ms after the booking, two or three rungs lower. The edge now clears
  // the two util windows too. No settle swallow: the arrival tracker's
  // open boundary already books every post-edge old-rung seq as stale, so
  // the window must start taking the new rung's entries at once.
  TransitionEdge e;
  auto dec = make_dec();
  LossWindow base_r, enh_r, base_u, enh_u;
  e.on_tick(op_at(5), dec, base_r, enh_r, base_u, enh_u, 0.0);
  book_loss(base_u, 1000.0);
  book_loss(enh_u, 1000.0);
  CHECK(base_u.sample(1000.0).valid && base_u.sample(1000.0).loss > 0.3);
  CHECK(e.on_tick(op_at(4), dec, base_r, enh_r, base_u, enh_u, 1050.0));
  CHECK(!base_u.sample(1050.0).valid);          // old-rung loss gone
  CHECK(!enh_u.sample(1050.0).valid);
  base_u.add(200, 150, 1050.0);                 // an add AT the edge tick is kept (10 lost of 100)
  base_u.add(300, 200, 1100.0);                 // 50 lost of 100 -> 60/200 over the window
  CHECK(base_u.sample(1100.0).valid);
  CHECK(base_u.sample(1100.0).loss > 0.29 && base_u.sample(1100.0).loss < 0.31);
}

TEST(overhead_only_step_blanks_base_not_enh) {
  auto dec = make_dec();
  LossWindow base(500), enh(500), u_base(500), u_enh(500);
  TransitionEdge edge;
  edge.on_tick(op_at(4, 1.0), dec, base, enh, u_base, u_enh, 1000.0);
  book_loss(base, 2000.0);
  book_loss(enh, 2000.0);
  CHECK(edge.on_tick(op_at(4, 0.5), dec, base, enh, u_base, u_enh, 2050.0));
  CHECK(!base.sample(2050.0).valid);
  CHECK(enh.sample(2050.0).valid);
}

TEST(width_only_step_blanks_both_residual_windows) {
  // 20/3 -> 40/3 (40 MHz rungs): same MCS, different PHY rate
  // and airtime -- a real rung transition, so both edges fire.
  auto dec = make_dec();
  LossWindow base(500), enh(500), u_base(500), u_enh(500);
  TransitionEdge edge;
  edge.on_tick(op_at(3, 1.0, 20), dec, base, enh, u_base, u_enh, 1000.0);
  book_loss(base, 2000.0);
  book_loss(enh, 2000.0);
  CHECK(edge.on_tick(op_at(3, 1.0, 40), dec, base, enh, u_base, u_enh, 2050.0));
  CHECK(!base.sample(2050.0).valid);
  CHECK(!enh.sample(2050.0).valid);
  CHECK(!edge.on_tick(op_at(3, 1.0, 40), dec, base, enh, u_base, u_enh, 2100.0));   // and only once
}

TEST(no_change_never_blanks) {
  auto dec = make_dec();
  LossWindow base(500), enh(500), u_base(500), u_enh(500);
  TransitionEdge edge;
  edge.on_tick(op_at(3), dec, base, enh, u_base, u_enh, 1000.0);
  book_loss(base, 2000.0);
  book_loss(enh, 2000.0);
  CHECK(!edge.on_tick(op_at(3), dec, base, enh, u_base, u_enh, 2050.0));
  CHECK(base.sample(2050.0).valid);
  CHECK(enh.sample(2050.0).valid);
}

TEST(settle_is_shorter_than_the_enh_gate) {
  // The controller refuses to read enh for enh_settle_ms (300); the window
  // blank must expire before that, or a genuine continuing fade could never
  // be seen at the gate's first read.
  CHECK(TransitionEdge::kResidSettleMs < 300.0);
}

MTEST_MAIN

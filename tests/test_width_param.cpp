#include "mtest.h"
#include "width_param.h"
using namespace maburgs;

static WidthReconcileIn base() {
  WidthReconcileIn in;
  in.linked = true;
  in.vtx_nonce = 7;
  in.want = 20;
  in.drone_width = 40;
  in.list = ParamListState::Complete;
  return in;
}

TEST(sends_when_drone_differs_and_guards_pass) {
  WidthReconciler r;
  auto in = base();
  auto s = r.tick(in);
  REQUIRE(s.has_value());
  CHECK(*s == "20");
  CHECK(!r.tick(in).has_value());
}

TEST(no_send_while_unlinked_list_incomplete_mismatch_unknown_width_pending_or_cal) {
  { WidthReconciler r; auto in = base(); in.linked = false; CHECK(!r.tick(in)); }
  { WidthReconciler r; auto in = base(); in.list = ParamListState::Partial; CHECK(!r.tick(in)); }
  { WidthReconciler r; auto in = base(); in.table_mismatch = true; CHECK(!r.tick(in)); }
  { WidthReconciler r; auto in = base(); in.drone_width = 0; CHECK(!r.tick(in)); }
  { WidthReconciler r; auto in = base(); in.pending_row = 3; CHECK(!r.tick(in)); }
  { WidthReconciler r; auto in = base(); in.cal_running = true; CHECK(!r.tick(in)); }
}

TEST(settled_drone_forgets_sent) {
  WidthReconciler r;
  auto in = base();
  CHECK(!r.settled(in));
  CHECK(r.tick(in).has_value());
  in.drone_width = 20;
  CHECK(!r.tick(in));
  CHECK(r.settled(in));
}

TEST(failed_target_is_held_until_new_session_or_target) {
  WidthReconciler r;
  auto in = base();
  in.now_ms = 1000;
  CHECK(r.tick(in).has_value());
  in.row_st = ParamRowState::Sending;
  CHECK(!r.tick(in));
  in.row_st = ParamRowState::Failed;
  in.row_result_ms = 1500;
  CHECK(!r.tick(in));
  auto h = r.take_newly_held();
  REQUIRE(h.has_value());
  CHECK(*h == 20);
  CHECK(!r.take_newly_held());
  CHECK(!r.tick(in));
  CHECK(r.settled(in));
  in.row_st = ParamRowState::Idle;
  in.want = 40;
  in.drone_width = 20;
  auto s = r.tick(in);
  REQUIRE(s.has_value());
  CHECK(*s == "40");
  in.want = 20;
  in.drone_width = 40;
  in.vtx_nonce = 8;
  s = r.tick(in);
  REQUIRE(s.has_value());
  CHECK(*s == "20");
}

TEST(hand_set_after_settle_is_reverted) {
  WidthReconciler r;
  auto in = base();
  CHECK(r.tick(in).has_value());
  in.drone_width = 20;
  CHECK(!r.tick(in));
  in.drone_width = 40;
  auto s = r.tick(in);
  REQUIRE(s.has_value());
  CHECK(*s == "20");
}
TEST(stale_failed_row_does_not_hold_a_fresh_target) {
  WidthReconciler r;
  auto in = base();
  in.row_st = ParamRowState::Failed;  // left over from an earlier set
  in.row_result_ms = 500;
  in.now_ms = 1000;
  CHECK(r.tick(in).has_value());
  CHECK(!r.tick(in));
  CHECK(!r.take_newly_held());
  CHECK(!r.settled(in));
  in.row_st = ParamRowState::Sending;
  CHECK(!r.tick(in));
  in.row_st = ParamRowState::Failed;
  in.row_result_ms = 1600;
  CHECK(!r.tick(in));
  CHECK(r.take_newly_held() == 20);
}

TEST(stale_failed_row_after_new_session_does_not_hold) {
  WidthReconciler r;
  auto in = base();
  in.now_ms = 1000;
  CHECK(r.tick(in).has_value());
  in.row_st = ParamRowState::Failed;
  in.row_result_ms = 1100;
  r.tick(in);
  CHECK(r.take_newly_held() == 20);
  in.vtx_nonce = 8;  // row still Failed, stamped before the new send
  in.now_ms = 5000;
  auto s = r.tick(in);
  REQUIRE(s.has_value());
  CHECK(*s == "20");
  CHECK(!r.tick(in));
  CHECK(!r.take_newly_held());
}

TEST(immediate_failure_before_next_tick_is_held) {
  WidthReconciler r;
  auto in = base();
  in.now_ms = 1000;
  CHECK(r.tick(in).has_value());
  in.row_st = ParamRowState::Failed;  // never observed Sending
  in.row_result_ms = 1003;
  CHECK(!r.tick(in));
  CHECK(r.take_newly_held() == 20);
}

TEST(refused_send_is_retried) {
  WidthReconciler r;
  auto in = base();
  CHECK(r.tick(in).has_value());
  r.note_send_refused();
  auto s = r.tick(in);
  REQUIRE(s.has_value());
  CHECK(*s == "20");
}
MTEST_MAIN

TEST(held_target_rearms_after_want_moves_away_and_back) {
  WidthReconciler r;
  auto in = base();
  in.want = 40;
  in.drone_width = 20;
  in.now_ms = 1000;
  REQUIRE(r.tick(in).has_value());
  in.row_st = ParamRowState::Failed;
  in.row_result_ms = 1100;
  in.now_ms = 1200;
  CHECK(!r.tick(in));
  CHECK(r.settled(in));
  in.want = 20;  // the ladder moves away; the drone is already there
  in = [&] { auto c = in; c.row_st = ParamRowState::Idle; return c; }();
  CHECK(!r.tick(in));
  CHECK(r.settled(in));
  in.want = 40;
  auto s = r.tick(in);
  REQUIRE(s.has_value());
  CHECK(*s == "40");
}

TEST(mismatch_warning_fires_once_after_5s_and_rearms) {
  WidthReconciler r;
  auto in = base();
  in.now_ms = 1000;
  CHECK(!r.take_mismatch_warning(in));
  in.now_ms = 6000;
  CHECK(!r.take_mismatch_warning(in));  // exactly 5 s: not yet
  in.now_ms = 6001;
  CHECK(r.take_mismatch_warning(in));
  in.now_ms = 20000;
  CHECK(!r.take_mismatch_warning(in));  // once per stretch
  in.drone_width = in.want;             // settles: re-arm
  CHECK(!r.take_mismatch_warning(in));
  in.drone_width = 0 + (in.want == 20 ? 40 : 20);
  in.now_ms = 30000;
  CHECK(!r.take_mismatch_warning(in));
  in.now_ms = 35001;
  CHECK(r.take_mismatch_warning(in));
}

TEST(mismatch_warning_not_while_unlinked) {
  WidthReconciler r;
  auto in = base();
  in.linked = false;
  in.now_ms = 1000;
  CHECK(!r.take_mismatch_warning(in));
  in.now_ms = 60000;
  CHECK(!r.take_mismatch_warning(in));
}

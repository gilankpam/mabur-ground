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
  CHECK(r.tick(in).has_value());
  in.row_st = ParamRowState::Failed;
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
MTEST_MAIN

#include "mtest.h"
#include "auto_walls.h"
#include "cal_plan.h"

using namespace maburgs;
namespace cal = mabur::cal;
using Specs = std::vector<cal::SweepSpec>;

static cal::SweepSpec W(uint8_t ch, uint8_t bw) { return {cal::Kind::Wall, bw, ch}; }
static bool same(const cal::SweepSpec& a, const cal::SweepSpec& b) {
  return a.kind == b.kind && a.bw == b.bw && a.channel == b.channel;
}
static bool eq(const Specs& a, const Specs& b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i)
    if (!same(a[i], b[i])) return false;
  return true;
}
static bool has(const Specs& v, uint8_t ch, uint8_t bw) {
  for (const auto& s : v)
    if (s.channel == ch && s.bw == bw) return true;
  return false;
}
static Rung R(int mcs, int bw) { Rung r; r.mcs = mcs; r.bw = bw; return r; }

TEST(every_channel_at_every_ladder_width) {
  const auto n = needed_walls({R(0, 20), R(1, 20), R(2, 40), R(3, 40)}, -1, 20, 40, {64, 40});
  CHECK(eq(n, {W(40, 20), W(64, 20), W(40, 40), W(64, 40)}));
}
TEST(a_width_carrying_only_low_rates_is_still_needed) {
  CHECK(has(needed_walls({R(0, 20), R(4, 40)}, -1, 20, 40, {40}), 40, 20));
}
TEST(forty_needs_an_effective_width_of_forty) {
  const auto n = needed_walls({R(0, 20), R(4, 40)}, -1, 20, 20, {40, 64});
  CHECK(eq(n, {W(40, 20), W(64, 20)}));
}
TEST(a_pin_adds_its_width_only_while_pinned) {
  const std::vector<Rung> l{R(0, 20), R(1, 20)};
  CHECK(has(needed_walls(l, 3, 40, 40, {64}), 64, 40));
  CHECK(!has(needed_walls(l, -1, 40, 40, {64}), 64, 40));
}
TEST(two_point_four_ghz_members_are_left_out) {
  const auto n = needed_walls({R(0, 20)}, -1, 20, 20, {6, 64});
  CHECK(eq(n, {W(64, 20)}));
}

static AutoWallsIn ok(const Specs& n) {
  AutoWallsIn i;
  i.in_session = i.cal_capable = i.params_complete = i.mode_offset = i.video = true;
  i.needed = n;
  return i;
}
static CalSnapshot snap(CalSession::State st) {
  CalSnapshot s;
  s.state = st;
  return s;
}
static void run(AutoWalls& a, const Specs& n, CalSession::State end) {
  a.note_started(n);
  a.observe(snap(CalSession::State::Sweep), n);
  a.observe(snap(end), n);
}

TEST(fires_once_when_everything_holds) {
  AutoWalls a;
  const Specs n{W(64, 20)};
  CHECK(a.due(ok(n)));
  a.note_started(n);
  CHECK(a.active());
  a.observe(snap(CalSession::State::Sweep), n);
  CHECK(a.active());
  a.observe(snap(CalSession::State::Done), n);
  CHECK(!a.active());
  CHECK(a.runs() == 1 && a.last() != nullptr);
  CHECK(!a.due(ok(n)));
}
TEST(a_new_session_does_not_fire_again) {
  AutoWalls a;
  const Specs n{W(64, 20)};
  CHECK(a.due(ok(n)));
  run(a, n, CalSession::State::Done);
  auto i = ok(n);
  i.in_session = false;
  i.mode_offset = false;  // the row is unknown between sessions
  CHECK(!a.due(i));
  i = ok(n);
  i.params_complete = false;
  i.mode_offset = false;
  CHECK(!a.due(i));
  CHECK(!a.due(ok(n)));
}
TEST(an_ended_run_does_not_fire_again) {
  for (auto end : {CalSession::State::Failed, CalSession::State::Idle}) {
    AutoWalls a;
    const Specs n{W(64, 20)};
    CHECK(a.due(ok(n)));
    run(a, n, end);
    CHECK(!a.active() && a.runs() == 1);
    CHECK(!a.due(ok(n)));
  }
}
TEST(a_new_width_fires) {
  AutoWalls a;
  const Specs n20{W(64, 20)};
  CHECK(a.due(ok(n20)));
  run(a, n20, CalSession::State::Done);
  CHECK(a.due(ok({W(64, 20), W(64, 40)})));
}
TEST(a_shrunk_needed_set_does_not_fire) {
  AutoWalls a;
  const Specs n{W(64, 20), W(64, 40)};
  CHECK(a.due(ok(n)));
  run(a, n, CalSession::State::Done);
  CHECK(!a.due(ok({W(64, 20)})));
}
TEST(none_to_offset_fires_again) {
  AutoWalls a;
  const Specs n{W(64, 20)};
  CHECK(a.due(ok(n)));
  run(a, n, CalSession::State::Done);
  auto i = ok(n);
  i.mode_offset = false;
  CHECK(!a.due(i));
  CHECK(a.due(ok(n)));
}
// A trigger is served only in the session it was seen in: a re-link (maybe
// in the air) never starts a run the previous session left waiting.
TEST(a_boot_pick_open_through_the_first_session_is_dismissed_at_the_drop) {
  AutoWalls a;
  const Specs n{W(64, 20)};
  auto i = ok(n);
  i.pick_open = true;
  CHECK(!a.due(i));
  CHECK(!a.due(i));
  i.in_session = false;
  CHECK(!a.due(i));
  CHECK(!a.due(ok(n)));
}
TEST(a_parameter_list_partial_through_the_first_session_is_dismissed_at_the_drop) {
  AutoWalls a;
  const Specs n{W(64, 20)};
  auto i = ok(n);
  i.params_complete = false;
  i.mode_offset = false;  // unknown until the list completes
  CHECK(!a.due(i));
  i.in_session = false;
  CHECK(!a.due(i));
  CHECK(!a.due(ok(n)));
}
TEST(a_mode_edge_held_back_until_the_drop_is_dismissed) {
  AutoWalls a;
  const Specs n{W(64, 20)};
  CHECK(a.due(ok(n)));
  run(a, n, CalSession::State::Done);
  auto i = ok(n);
  i.mode_offset = false;
  CHECK(!a.due(i));
  i = ok(n);
  i.cal_busy = true;  // a manual run holds the none -> offset edge back
  CHECK(!a.due(i));
  i.in_session = false;
  CHECK(!a.due(i));
  CHECK(!a.due(ok(n)));
}
TEST(after_a_dismissal_a_new_width_in_the_next_session_still_fires) {
  AutoWalls a;
  auto i = ok({W(64, 20)});
  i.pick_open = true;
  CHECK(!a.due(i));
  i.in_session = false;
  CHECK(!a.due(i));
  CHECK(!a.due(ok({W(64, 20)})));
  CHECK(a.due(ok({W(64, 20), W(64, 40)})));
}
// A booting drone's first session lapses before its encoder runs: the GS-up-
// first order must still get its first run.
TEST(a_session_without_video_dismisses_nothing) {
  AutoWalls a;
  const Specs n{W(64, 20)};
  auto i = ok(n);
  i.pick_open = true;
  i.video = false;
  CHECK(!a.due(i));
  i.in_session = false;
  CHECK(!a.due(i));
  CHECK(a.dismissals() == 0);
  CHECK(a.due(ok(n)));
}
// A calibration sweep silences the drone and lapses the session.
TEST(a_calibration_lapse_dismisses_nothing) {
  AutoWalls a;
  const Specs n{W(64, 20)};
  auto i = ok(n);
  i.cal_busy = i.cal_air = true;  // a manual run holds the trigger back
  CHECK(!a.due(i));
  i.in_session = false;
  CHECK(!a.due(i));
  CHECK(a.dismissals() == 0);
  CHECK(a.due(ok(n)));
}
TEST(a_dismissal_counts_only_where_the_drone_could_have_triggered) {
  using F = void (*)(AutoWallsIn&);
  const F cant[] = {
      [](AutoWallsIn& i) { i.cal_capable = false; },
      [](AutoWallsIn& i) { i.params_complete = false; i.mode_offset = false; },
  };
  for (F f : cant) {
    AutoWalls a;
    const Specs n{W(64, 20)};
    auto i = ok(n);
    f(i);
    CHECK(!a.due(i));
    i.in_session = false;
    CHECK(!a.due(i));
    CHECK(a.dismissals() == 0);
    CHECK(!a.due(ok(n)));  // still dismissed
  }
  AutoWalls a;
  auto i = ok({W(64, 20)});
  i.pick_open = true;
  CHECK(!a.due(i));
  i.in_session = false;
  CHECK(!a.due(i));
  CHECK(a.dismissals() == 1);
}
TEST(each_condition_holds_it_back) {
  const Specs n{W(64, 20)};
  using F = void (*)(AutoWallsIn&, bool);
  const F flips[] = {
      [](AutoWallsIn& i, bool v) { i.in_session = v; },
      [](AutoWallsIn& i, bool v) { i.cal_capable = v; },
      [](AutoWallsIn& i, bool v) { i.mode_offset = v; },
      [](AutoWallsIn& i, bool v) { i.cal_busy = !v; },
      [](AutoWallsIn& i, bool v) { i.pick_open = !v; },
      [](AutoWallsIn& i, bool v) { if (!v) i.needed.clear(); else i.needed = {W(64, 20)}; },
  };
  for (F f : flips) {
    AutoWalls a;
    auto i = ok(n);
    f(i, false);
    CHECK(!a.due(i));
    f(i, true);
    CHECK(a.due(i));
  }
}
TEST(no_complete_parameter_list_never_fires) {
  AutoWalls a;
  auto i = ok({W(64, 20)});
  i.params_complete = false;
  CHECK(!a.due(i));
}
TEST(not_due_while_its_own_run_is_active) {
  AutoWalls a;
  const Specs n{W(64, 20)};
  a.note_started(n);
  CHECK(!a.due(ok({W(112, 20)})));
}

TEST(result_sorts_entries_into_held_measured_and_failed) {
  const Specs sw{W(64, 20), W(64, 40), W(112, 40), W(144, 40)};
  auto s = snap(CalSession::State::Failed);
  s.sweep_i = 2;
  s.skipped = {cal_sweep_token(W(64, 20)), cal_sweep_token(W(64, 40))};
  s.skip_reason = {"held", "disturbed"};
  s.fail_reason = "no wall report from the drone";
  const auto r = auto_walls_result(sw, s);
  CHECK(r.needed == 4 && r.held == 1 && r.measured == 0);
  CHECK(r.failed.size() == 3);
  CHECK(r.failed[0].ch == 64 && r.failed[0].bw == 40 && r.failed[0].why == "disturbed");
  CHECK(r.failed[1].ch == 112 && r.failed[1].bw == 40 &&
        r.failed[1].why == "no wall report from the drone");
  CHECK(r.failed[2].ch == 144 && r.failed[2].why == "no wall report from the drone");
}
TEST(entries_before_the_failure_point_count_as_measured) {
  const Specs sw{W(64, 20), W(64, 40), W(112, 40)};
  auto s = snap(CalSession::State::Failed);
  s.sweep_i = 1;
  s.fail_reason = "no wall report from the drone";
  const auto r = auto_walls_result(sw, s);
  CHECK(r.measured == 1 && r.held == 0 && r.failed.size() == 2);
}
TEST(an_aborted_run_does_not_count_the_rest_as_measured) {
  AutoWalls a;
  const Specs n{W(64, 20), W(64, 40)};
  a.note_started(n);
  auto s = snap(CalSession::State::Idle);
  s.sweep_i = 1;
  a.observe(s, n);
  CHECK(a.last() != nullptr);
  CHECK(a.last()->measured == 1 && a.last()->failed.size() == 1);
}
TEST(a_run_nobody_announced_records_nothing) {
  AutoWalls a;
  a.observe(snap(CalSession::State::Done), {W(64, 20)});
  CHECK(a.runs() == 0 && a.last() == nullptr);
}
TEST(picking_is_still_the_run) {
  AutoWalls a;
  const Specs n{W(64, 20)};
  a.note_started(n);
  a.observe(snap(CalSession::State::Picking), n);
  CHECK(a.active() && a.runs() == 0);
}
TEST(result_of_a_finished_run_counts_the_rest_as_measured) {
  const Specs sw{W(64, 20), W(64, 40), W(112, 40), W(144, 40)};
  auto s = snap(CalSession::State::Done);
  s.skipped = {cal_sweep_token(W(64, 20))};
  s.skip_reason = {"held"};
  const auto r = auto_walls_result(sw, s);
  CHECK(r.held == 1 && r.measured == 3 && r.failed.empty());
}

TEST(a_wall_the_drone_reports_after_the_stop_moves_from_failed_to_measured) {
  AutoWalls a;
  const Specs n{W(64, 40), W(144, 40), W(161, 40)};
  a.note_started(n);
  auto s = snap(CalSession::State::Idle);
  s.sweep_i = 1;
  s.fail_reason = "operator abort";
  a.observe(s, n);
  REQUIRE(a.last() != nullptr);
  REQUIRE(a.last()->measured == 1 && a.last()->failed.size() == 2);
  // A late report for an entry not in failed changes nothing.
  s.late_ok = {cal_sweep_token(W(64, 40))};
  a.observe(s, n);
  CHECK(a.last()->measured == 1 && a.last()->failed.size() == 2);
  s.late_ok.push_back(cal_sweep_token(W(144, 40)));
  a.observe(s, n);
  CHECK(a.last()->measured == 2);
  REQUIRE(a.last()->failed.size() == 1);
  CHECK(a.last()->failed[0].ch == 161 && a.last()->failed[0].why == "operator abort");
  a.observe(s, n);  // seen again: counted once
  CHECK(a.last()->measured == 2 && a.last()->failed.size() == 1);
  CHECK(a.runs() == 1);
  // Once another run has started, a late report is no longer this run's.
  a.observe(snap(CalSession::State::AwaitAck), n);
  s.late_ok.push_back(cal_sweep_token(W(161, 40)));
  a.observe(s, n);
  CHECK(a.last()->measured == 2 && a.last()->failed.size() == 1);
}

MTEST_MAIN

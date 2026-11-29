#include "mtest.h"
#include "walls_notice.h"
using namespace maburplay;

static WallsState st(bool running, uint32_t run, bool measuring = false, uint32_t k = 0,
                     uint32_t n = 0, int ch = 0, int bw = 0) {
  WallsState w;
  w.running = running;
  w.run = run;
  w.measuring = measuring;
  w.k = k;
  w.n = n;
  w.ch = ch;
  w.bw = bw;
  return w;
}

static const char* kMeasuring6 = "Measuring TX power — channel 64, 40 MHz (6 of 8) — video pauses";
static const char* kFailed2 =
    "⚠ TX power not measured on 64 (40 MHz), 144 (40 MHz) — default power there";

TEST(shows_the_entry_being_measured) {
  WallsNotice nt;
  WallsState a = st(true, 1);
  CHECK(nt.tick(&a, 0) == "");
  WallsState b = st(true, 1, true, 6, 8, 64, 40);
  CHECK(nt.tick(&b, 100) == kMeasuring6);
}

TEST(keeps_the_line_between_entries) {
  WallsNotice nt;
  WallsState a = st(true, 1);
  nt.tick(&a, 0);
  WallsState b = st(true, 1, true, 6, 8, 64, 40);
  nt.tick(&b, 100);
  WallsState c = st(true, 1, false, 7, 8, 64, 40);
  CHECK(nt.tick(&c, 200) == kMeasuring6);
}

TEST(names_failures_for_ten_seconds) {
  WallsNotice nt;
  WallsState a = st(true, 1, true, 1, 2, 64, 40);
  nt.tick(&a, 0);
  WallsState e = st(false, 1);
  e.failed = {{64, 40, "disturbed"}, {144, 40, "disturbed"}};
  const uint64_t t0 = 5000;
  CHECK(nt.tick(&e, t0) == kFailed2);
  CHECK(nt.tick(&e, t0 + 9999) == kFailed2);
  CHECK(nt.tick(&e, t0 + 10000) == "");
}

TEST(a_clean_run_confirms_for_three_seconds) {
  WallsNotice nt;
  WallsState a = st(true, 1, true, 1, 2, 64, 40);
  nt.tick(&a, 0);
  WallsState e = st(false, 1);
  e.measured = 2;
  const uint64_t t0 = 5000;
  CHECK(nt.tick(&e, t0) == "TX power measured");
  CHECK(nt.tick(&e, t0 + 2999) == "TX power measured");
  CHECK(nt.tick(&e, t0 + 3000) == "");
}

TEST(a_run_that_measured_nothing_shows_nothing) {
  WallsNotice nt;
  WallsState a = st(true, 1);
  CHECK(nt.tick(&a, 0) == "");
  CHECK(nt.tick(&a, 100) == "");
  WallsState e = st(false, 1);
  CHECK(nt.tick(&e, 200) == "");
  CHECK(nt.tick(&e, 300) == "");
}

TEST(a_result_already_standing_at_first_sight_shows_nothing) {
  WallsNotice nt;
  WallsState e = st(false, 3);
  e.failed = {{64, 40, "disturbed"}};
  CHECK(nt.tick(&e, 0) == "");
  CHECK(nt.tick(&e, 100) == "");
  CHECK(nt.tick(&e, 5000) == "");
}

TEST(a_run_that_passed_between_two_reads_still_shows_its_failure) {
  WallsNotice nt;
  WallsState a = st(false, 3);
  CHECK(nt.tick(&a, 0) == "");
  WallsState b = st(false, 4);
  b.failed = {{64, 40, "disturbed"}};
  CHECK(nt.tick(&b, 100) == "⚠ TX power not measured on 64 (40 MHz) — default power there");
}

TEST(a_failure_line_follows_walls_the_drone_reports_after_the_stop) {
  WallsNotice nt;
  WallsState a = st(true, 1, true, 2, 3, 144, 40);
  nt.tick(&a, 0);
  WallsState e = st(false, 1);
  e.measured = 1;
  e.failed = {{144, 40, "operator abort"}, {161, 40, "operator abort"}};
  const uint64_t t0 = 5000;
  CHECK(nt.tick(&e, t0) ==
        "⚠ TX power not measured on 144 (40 MHz), 161 (40 MHz) — default power there");
  e.measured = 2;
  e.failed = {{161, 40, "operator abort"}};
  const char* k161 = "⚠ TX power not measured on 161 (40 MHz) — default power there";
  CHECK(nt.tick(&e, t0 + 1000) == k161);
  CHECK(nt.tick(&e, t0 + 9999) == k161);
  CHECK(nt.tick(&e, t0 + 10000) == "");  // the correction did not restart the timer
  // Every failure corrected: nothing more for that run, no confirmation.
  WallsNotice m;
  m.tick(&a, 0);
  e.failed = {{144, 40, "operator abort"}};
  CHECK(m.tick(&e, t0) != "");
  e.failed.clear();
  CHECK(m.tick(&e, t0 + 100) == "");
  CHECK(m.tick(&e, t0 + 200) == "");
}

TEST(no_walls_block_shows_nothing) {
  WallsNotice nt;
  CHECK(nt.tick(nullptr, 0) == "");
}

MTEST_MAIN

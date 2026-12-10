#include <algorithm>
#include <string>
#include <vector>

#include "mtest.h"
#include "card_roster.h"
#include "fake_link_card.h"

using V = std::vector<std::string>;

namespace {
struct FakeCore {
  V log;
  bool scout_working_ = false;
  int scout_card = -1;
  struct Hold {
    V* l; int i;
    Hold(V* l_, int i_) : l(l_), i(i_) { l->push_back("hold " + std::to_string(i)); }
    Hold(Hold&& o) noexcept : l(o.l), i(o.i) { o.l = nullptr; }
    ~Hold() { if (l) l->push_back("release " + std::to_string(i)); }
  };
  void on_card_died(int i) { log.push_back("died " + std::to_string(i)); }
  void on_card_reopened(int i) { log.push_back("reopened " + std::to_string(i)); }
  bool scout_working() const { return scout_working_; }
  bool scout_owns_card(int i) const { return i == scout_card; }
  Hold hold_card(int i) { return Hold(&log, i); }
};
int count(const V& v, const std::string& s) { return static_cast<int>(std::count(v.begin(), v.end(), s)); }
}  // namespace

TEST(a_dead_card_is_reported_and_reopened_under_the_lock) {
  FakeCard a, b; a.is_alive = false;
  FakeCore core;
  a.shared_log = &core.log;
  maburgs::CardRoster r({&a, &b}, {});
  r.pass(core, 0);
  CHECK(core.log == (V{"died 0", "hold 0", "stop", "open", "release 0", "reopened 0"}));
  CHECK(count(a.calls, "open") == 1 && a.is_alive);
  CHECK(r.alive() == 2);
}   // Revert: stop/open_and_start moved out of the hold scope -> "stop","open" land before "hold 0", the first CHECK fires.

TEST(a_failed_open_waits_out_the_backoff) {
  FakeCard a; a.is_alive = false; a.open_ok = false;
  FakeCore core; V logs;
  maburgs::CardRoster::Opts o; o.log = [&](const std::string& s) { logs.push_back(s); };
  maburgs::CardRoster r({&a}, o);
  r.pass(core, 0); r.pass(core, 1999);
  CHECK(count(a.calls, "open") == 1);
  r.pass(core, 2000);
  CHECK(count(a.calls, "open") == 2);
  CHECK(count(logs, "card 0: open failed, retrying") == 2);
  CHECK(count(core.log, "reopened 0") == 0);
  CHECK(r.alive() == 0);
}   // Revert: no retry_at check -> the first CHECK reads 2.

TEST(the_working_scouts_card_waits_for_it_to_park) {
  FakeCard a; a.is_alive = false;
  FakeCore core; core.scout_working_ = true; core.scout_card = 0;
  maburgs::CardRoster r({&a}, {});
  r.pass(core, 0);
  CHECK(core.log == (V{"died 0"}) && count(a.calls, "open") == 0);
  core.scout_working_ = false; r.pass(core, 1);
  CHECK(count(a.calls, "open") == 1);
}   // Revert: ignoring the scout -> open count 1 after the first pass.

TEST(a_scout_owning_card_0_does_not_block_card_1) {
  FakeCard a, b; a.is_alive = false; b.is_alive = false;
  FakeCore core; core.scout_working_ = true; core.scout_card = 0;
  maburgs::CardRoster r({&a, &b}, {});
  r.pass(core, 0);
  CHECK(count(a.calls, "open") == 0 && count(b.calls, "open") == 1);
}   // Revert: skipping the whole pass (or all cards) while a scout works -> b's open count reads 0.

TEST(the_last_card_is_left_alone_when_told) {
  FakeCard a, b; a.is_alive = false; b.is_alive = false;
  FakeCore core;
  maburgs::CardRoster::Opts o; o.reopen_when_none_alive = false;
  maburgs::CardRoster r({&a, &b}, o);
  r.pass(core, 0);
  CHECK(count(a.calls, "open") == 0 && count(b.calls, "open") == 0);
  CHECK(r.alive() == 0);
  CHECK(core.log == (V{"died 0", "died 1"}));   // reporting is not reopening
  b.is_alive = true; r.pass(core, 1);
  CHECK(count(a.calls, "open") == 1);
  CHECK(r.alive() == 2);
}   // Revert: ignoring the option -> the first CHECK fires.

TEST(a_card_opted_out_of_reopen_is_stopped_once_and_never_opened) {
  FakeCard a, b; a.is_alive = false; b.is_alive = false;
  FakeCore core;
  maburgs::CardRoster::Opts o; o.reopen = {false, true};
  maburgs::CardRoster r({&a, &b}, o);
  r.pass(core, 0); r.pass(core, 5000);
  // Stopped so its dead device is freed and ready() reads false: the window
  // sampler and the scout gate their register reads on ready().
  CHECK(count(a.calls, "stop") == 1 && !a.ready());
  CHECK(count(a.calls, "open") == 0);
  CHECK(count(core.log, "died 0") == 2);   // reported every pass
  CHECK(count(b.calls, "open") == 1 && count(core.log, "reopened 1") == 1);
}   // Revert: skipping the stop for an opted-out card -> a's stop count reads 0,
    // the first CHECK fires; ignoring Opts::reopen -> a's open count reads 1.

TEST(every_card_is_ticked_each_pass) {
  FakeCard a, b; b.is_alive = false;
  FakeCore core;
  maburgs::CardRoster r({&a, &b}, {});
  r.pass(core, 0); r.pass(core, 1);
  CHECK(a.ticks == 2 && b.ticks == 2);
}   // Revert: dropping the tick loop -> both counts read 0.

MTEST_MAIN

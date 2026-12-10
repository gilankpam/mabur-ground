#include "debug_session.h"
#include "mtest.h"

#include <sys/stat.h>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>

namespace {
std::string make_root(const char* tag) {
  std::string dir = std::string(MABUR_TEST_SCRATCH_DIR) + "/dbgses-" + tag;
  (void)std::system(("rm -rf " + dir).c_str());
  ::mkdir(MABUR_TEST_SCRATCH_DIR, 0777);
  ::mkdir(dir.c_str(), 0755);
  return dir;
}
std::string marker_for(const char* tag) {
  return std::string(MABUR_TEST_SCRATCH_DIR) + "/dbgses-marker-" + tag;
}
std::string slurp(const std::string& p) {
  std::ifstream f(p);
  std::stringstream ss;
  ss << f.rdbuf();
  return ss.str();
}
bool is_dir(const std::string& p) {
  struct stat st{};
  return ::stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}
}  // namespace

TEST(fresh_root_allocates_index_zero_and_writes_marker) {
  const std::string root = make_root("fresh");
  const std::string mk = marker_for("fresh");
  std::remove(mk.c_str());
  maburgs::DebugSession s(root, true, mk.c_str());
  REQUIRE(s.ok());
  CHECK(s.index() == 0);
  CHECK(s.dir() == root + "/0000");
  CHECK(is_dir(s.dir()));
  CHECK(!s.rejoined());
  CHECK(slurp(mk) == root + "/0000");
}

TEST(existing_dirs_pick_max_plus_one_and_ignore_junk) {
  const std::string root = make_root("maxplus");
  const std::string mk = marker_for("maxplus");
  std::remove(mk.c_str());
  ::mkdir((root + "/0000").c_str(), 0755);
  ::mkdir((root + "/0003").c_str(), 0755);
  ::mkdir((root + "/notanumber").c_str(), 0755);
  { std::ofstream(root + "/0009.txt") << "not a dir\n"; }
  maburgs::DebugSession s(root, true, mk.c_str());
  REQUIRE(s.ok());
  CHECK(s.index() == 4);
  CHECK(s.dir() == root + "/0004");
}

TEST(marker_pointing_at_live_dir_rejoins_without_allocating) {
  const std::string root = make_root("rejoin");
  const std::string mk = marker_for("rejoin");
  std::remove(mk.c_str());
  maburgs::DebugSession first(root, true, mk.c_str());
  REQUIRE(first.ok());
  maburgs::DebugSession second(root, true, mk.c_str());
  REQUIRE(second.ok());
  CHECK(second.dir() == first.dir());
  CHECK(second.index() == first.index());
  CHECK(second.rejoined());
  CHECK(!is_dir(root + "/0001"));  // nothing new allocated
}

TEST(stale_marker_allocates_fresh_index) {
  const std::string root = make_root("stale");
  const std::string mk = marker_for("stale");
  { std::ofstream(mk) << root + "/0007"; }  // names a dir that does not exist
  maburgs::DebugSession s(root, true, mk.c_str());
  REQUIRE(s.ok());
  CHECK(s.index() == 0);
  CHECK(s.dir() == root + "/0000");
  CHECK(!s.rejoined());
}

TEST(disabled_removes_marker_and_is_not_ok) {
  const std::string root = make_root("disabled");
  const std::string mk = marker_for("disabled");
  { std::ofstream(mk) << root + "/0000"; }
  maburgs::DebugSession s(root, false, mk.c_str());
  CHECK(!s.ok());
  CHECK(s.dir().empty());
  std::ifstream f(mk);
  CHECK(!f.good());  // marker gone
}

TEST(unwritable_root_is_nonfatal) {
  const std::string mk = marker_for("unwritable");
  std::remove(mk.c_str());
  maburgs::DebugSession s("/nonexistent-root-xyz", true, mk.c_str());
  CHECK(!s.ok());
  CHECK(s.dir().empty());
}

TEST(file_collision_on_claimed_name_is_nonfatal) {
  const std::string root = make_root("file-collision");
  const std::string mk = marker_for("file-collision");
  std::remove(mk.c_str());
  // Create a FILE (not directory) at the name the allocator would claim.
  { std::ofstream(root + "/0000") << "collision\n"; }
  maburgs::DebugSession s(root, true, mk.c_str());
  CHECK(!s.ok());
  CHECK(s.dir().empty());
}

TEST(five_digit_directory_counted_in_next_allocation) {
  const std::string root = make_root("five-digit");
  const std::string mk = marker_for("five-digit");
  std::remove(mk.c_str());
  ::mkdir((root + "/10000").c_str(), 0755);
  maburgs::DebugSession s(root, true, mk.c_str());
  REQUIRE(s.ok());
  CHECK(s.index() == 10001);
  CHECK(s.dir() == root + "/10001");
  CHECK(is_dir(s.dir()));
}

TEST(debug_session_enable_allocates_and_disable_removes_the_marker) {
  const std::string root = make_root("enable-disable");
  const std::string mk = marker_for("enable-disable");
  std::remove(mk.c_str());
  maburgs::DebugSession s(root, /*enable=*/false, mk.c_str());
  CHECK(!s.ok());
  REQUIRE(s.enable());
  CHECK(s.ok());
  CHECK(s.index() == 0);
  CHECK(slurp(mk) == s.dir());
  s.disable();
  CHECK(!s.ok());
  { std::ifstream f(mk); CHECK(!f.good()); }  // marker gone
  REQUIRE(s.enable());
  CHECK(s.index() == 1);
}

TEST(debug_session_enable_fails_cleanly_on_unwritable_root) {
  const std::string mk = marker_for("enable-unwritable");
  std::remove(mk.c_str());
  maburgs::DebugSession s("/proc/no-such-root", false, mk.c_str());
  CHECK(!s.enable());
  CHECK(!s.ok());
  { std::ifstream f(mk); CHECK(!f.good()); }  // nothing published
}

TEST(rotate_allocates_next_index_and_moves_marker) {
  // A new link session mid-run starts a new directory: rotate() behaves like a
  // fresh allocation (next NNNN, marker rewritten last) without a process
  // restart, so the video tail never blinks.
  const std::string root = make_root("rotate");
  const std::string mk = marker_for("rotate");
  std::remove(mk.c_str());
  maburgs::DebugSession s(root, true, mk.c_str());
  REQUIRE(s.ok());
  const int idx0 = s.index();
  const std::string dir0 = s.dir();
  REQUIRE(s.rotate());
  CHECK(s.ok());
  CHECK(s.index() == idx0 + 1);
  CHECK(s.dir() != dir0);
  CHECK(is_dir(s.dir()));
  CHECK(is_dir(dir0));  // the old flight's directory is left alone
  CHECK(slurp(mk) == s.dir());
  CHECK(!s.rejoined());
}

namespace {
// A fresh session in its own root, marker removed first.
struct Fresh {
  std::string root, mk;
  explicit Fresh(const char* tag) : root(make_root(tag)), mk(marker_for(tag)) {
    std::remove(mk.c_str());
  }
};
}  // namespace

TEST(claim_link_on_a_fresh_session_keeps_the_first_link) {
  Fresh f("claim-fresh");
  maburgs::DebugSession s(f.root, true, f.mk.c_str());
  REQUIRE(s.ok());
  CHECK(!s.claim_link());  // the boot directory keeps the first link
  CHECK(s.claim_link());   // a second link in it asks for a rotation
}

TEST(claim_link_on_a_rejoined_session_rotates_at_once) {
  Fresh f("claim-rejoin");
  maburgs::DebugSession a(f.root, true, f.mk.c_str());
  REQUIRE(a.ok());
  maburgs::DebugSession b(f.root, true, f.mk.c_str());
  REQUIRE(b.rejoined());
  CHECK(b.claim_link());
}

TEST(claim_link_after_rotate_counts_the_rotating_link) {
  Fresh f("claim-rotate");
  maburgs::DebugSession s(f.root, true, f.mk.c_str());
  REQUIRE(s.ok());
  CHECK(!s.claim_link());
  REQUIRE(s.rotate());
  CHECK(s.claim_link());
}

TEST(claim_link_after_enable_keeps_the_next_link) {
  Fresh f("claim-enable");
  maburgs::DebugSession s(f.root, false, f.mk.c_str());
  REQUIRE(s.enable());
  CHECK(!s.claim_link());
}

TEST(claim_link_after_enable_during_a_link_rotates_on_the_next) {
  // Turned on mid-link: the new directory takes that link's tail, so the
  // next link session gets its own.
  Fresh f("claim-enable-linked");
  maburgs::DebugSession s(f.root, false, f.mk.c_str());
  REQUIRE(s.enable(/*link_up=*/true));
  CHECK(s.claim_link());
}

TEST(claim_link_on_a_disabled_session_is_false) {
  Fresh f("claim-off");
  maburgs::DebugSession s(f.root, false, f.mk.c_str());
  CHECK(!s.claim_link());
  CHECK(!s.claim_link());
}

MTEST_MAIN

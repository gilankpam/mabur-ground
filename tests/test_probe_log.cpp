#include "probe_log.h"
#include "log_writer.h"
#include "mtest.h"
#include <cmath>
#include <fstream>
#include <sstream>
#include <sys/stat.h>
static std::string read_all(const std::string& p) {
  std::ifstream f(p); std::stringstream ss; ss << f.rdbuf(); return ss.str();
}
TEST(probe_log_header_row_and_name) {
  std::string dir = "build_probe_log_test";
  (void)std::system(("rm -rf " + dir).c_str()); mkdir(dir.c_str(), 0755);
  maburgs::LogWriter w;
  maburgs::ProbeLog log(w, dir);
  REQUIRE(log.ok());
  CHECK(log.path() == dir + "/probe.log");
  log.row(1234, 99, 6, 40, 17, 3, 0b11, 30.5, std::nan(""), -24.0, -22.5, 1130.4375);
  w.flush_now();
  std::string text = read_all(log.path());
  CHECK(text.rfind("probelog 3 bpb=1\n", 0) == 0);
  // first_ms is the radio's µs-resolution arrival stamp: printed to 3
  // decimals so the completion->probe offset (a 1-10 ms quantity) survives.
  CHECK(text.find("\n1234 99 6 40 17 3 3 30.5 nan -24.0 -22.5 1130.438\n") != std::string::npos);
}
TEST(a_rotation_opens_the_next_file_on_the_same_header) {
  const std::string dir = "build_probe_log_test_rot", dir2 = dir + "_2";
  (void)std::system(("rm -rf " + dir + " " + dir2).c_str());
  mkdir(dir.c_str(), 0755);
  mkdir(dir2.c_str(), 0755);
  maburgs::LogWriter w;
  maburgs::ProbeLog log(w, dir);
  log.row(1000, 1, 6, 20, 1, 1, 1, 30, 30, -24, -24, 1000);
  log.rotate(dir2);
  log.row(3000, 3, 6, 20, 3, 1, 1, 30, 30, -24, -24, 3000);
  w.flush_now();
  CHECK(read_all(dir + "/probe.log").rfind("probelog 3 bpb=1\n1000 ", 0) == 0);
  CHECK(read_all(dir2 + "/probe.log").rfind("probelog 3 bpb=1\n3000 ", 0) == 0);
}
TEST(probe_log_bad_dir_is_nonfatal) {
  maburgs::LogWriter w;
  maburgs::ProbeLog log(w, "/nonexistent-dir-xyz");
  CHECK(!log.ok());
  log.row(0, 0, 0, 20, 0, 0, 0, 0, 0, 0, 0, 0);
}
MTEST_MAIN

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
  maburgs::ProbeLog log(w, dir, /*bpb=*/4);
  REQUIRE(log.ok());
  CHECK(log.path() == dir + "/probe.log");
  log.row(1234, 99, 6, 40, 17, 3, 0b11, 30.5, std::nan(""), -24.0, -22.5, 1130.4375);
  w.flush_now();
  std::string text = read_all(log.path());
  CHECK(text.rfind("probelog 3 bpb=4\n", 0) == 0);
  // first_ms is the radio's µs-resolution arrival stamp: printed to 3
  // decimals so the completion->probe offset (a 1-10 ms quantity) survives.
  CHECK(text.find("\n1234 99 6 40 17 3 3 30.5 nan -24.0 -22.5 1130.438\n") != std::string::npos);
}
// The last header line above the row whose t_ms is `t`.
static std::string header_before_row(const std::string& text, const std::string& t) {
  std::istringstream in(text);
  std::string header;
  for (std::string line; std::getline(in, line);) {
    if (line.rfind("probelog ", 0) == 0) header = line;
    if (line.rfind(t + " ", 0) == 0) return header;
  }
  return "no row";
}
TEST(the_block_count_follows_and_survives_rotation) {
  const std::string dir = "build_probe_log_test_bpb", dir2 = dir + "_2";
  (void)std::system(("rm -rf " + dir + " " + dir2).c_str());
  mkdir(dir.c_str(), 0755);
  mkdir(dir2.c_str(), 0755);
  maburgs::LogWriter w;
  maburgs::ProbeLog log(w, dir, 1);
  log.row(1000, 1, 6, 20, 1, 1, 1, 30, 30, -24, -24, 1000);
  log.set_bpb(2);
  log.set_bpb(2);   // no change: no second line
  log.row(2000, 2, 6, 20, 2, 2, 1, 30, 30, -24, -24, 2000);
  log.rotate(dir2);
  log.row(3000, 3, 6, 20, 3, 2, 1, 30, 30, -24, -24, 3000);
  w.flush_now();
  const std::string first = read_all(dir + "/probe.log"), second = read_all(dir2 + "/probe.log");
  CHECK(header_before_row(first, "1000") == "probelog 3 bpb=1");
  CHECK(header_before_row(first, "2000") == "probelog 3 bpb=2");
  CHECK(header_before_row(second, "3000") == "probelog 3 bpb=2");
  CHECK(second.rfind("probelog 3 bpb=2\n3000 ", 0) == 0);
  CHECK(first.find("bpb=2") == first.rfind("bpb=2"));
}
// Two drones in range can switch the count per packet with no probe between.
TEST(switches_with_no_row_write_nothing) {
  const std::string dir = "build_probe_log_test_switch", dir2 = dir + "_2";
  (void)std::system(("rm -rf " + dir + " " + dir2).c_str());
  mkdir(dir.c_str(), 0755);
  mkdir(dir2.c_str(), 0755);
  maburgs::LogWriter w;
  maburgs::ProbeLog log(w, dir, 1);
  for (int i = 0; i < 100; ++i) log.set_bpb(i % 2 ? 1 : 4);
  w.flush_now();
  CHECK(read_all(dir + "/probe.log") == "probelog 3 bpb=1\n");
  log.row(1000, 1, 6, 20, 1, 1, 1, 30, 30, -24, -24, 1000);  // back at 1: the header still holds
  w.flush_now();
  CHECK(read_all(dir + "/probe.log").rfind("probelog 3 bpb=1\n1000 ", 0) == 0);
  // A rotation opens on the pending count, and switching back is a change again.
  log.set_bpb(4);
  log.rotate(dir2);
  log.set_bpb(1);
  log.row(2000, 2, 6, 20, 2, 1, 1, 30, 30, -24, -24, 2000);
  w.flush_now();
  CHECK(read_all(dir + "/probe.log").find("bpb=4") == std::string::npos);
  CHECK(read_all(dir2 + "/probe.log").rfind("probelog 3 bpb=4\nprobelog 3 bpb=1\n2000 ", 0) == 0);
}
TEST(probe_log_bad_dir_is_nonfatal) {
  maburgs::LogWriter w;
  maburgs::ProbeLog log(w, "/nonexistent-dir-xyz", 4);
  CHECK(!log.ok());
  log.set_bpb(1);
  log.row(0, 0, 0, 20, 0, 0, 0, 0, 0, 0, 0, 0);
}
MTEST_MAIN

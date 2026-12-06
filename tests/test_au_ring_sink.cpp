#include <cstring>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <vector>

#include "au_ring_sink.h"
#include "mtest.h"

namespace {
maburgs::AuRingOutCfg cfg(const char* tag) {
  maburgs::AuRingOutCfg c;
  c.enable = true;
  const std::string s = std::string("/tmp/test_au_ring_sink_") + tag + "_" +
                        std::to_string(getpid());
  c.path = s + ".ring";
  c.socket = s + ".sock";
  c.slot_kb = 4;
  c.slot_count = 4;
  return c;
}

// Connects to the doorbell, lets the sink accept it and swallows the hello.
int connect_bell(maburgs::AuRingSink& s, const std::string& path) {
  int fd = socket(AF_UNIX, SOCK_SEQPACKET, 0);
  REQUIRE(fd >= 0);
  sockaddr_un a{};
  a.sun_family = AF_UNIX;
  std::strncpy(a.sun_path, path.c_str(), sizeof(a.sun_path) - 1);
  REQUIRE(connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0);
  s.poll();
  uint8_t hello[16];
  REQUIRE(recv(fd, hello, sizeof(hello), 0) == 16);
  return fd;
}

int count_datagrams(int fd) {
  int n = 0;
  uint64_t rec;
  while (recv(fd, &rec, sizeof(rec), MSG_DONTWAIT) == 8) ++n;
  return n;
}

void cleanup(const maburgs::AuRingOutCfg& c) {
  unlink(c.path.c_str());
  unlink(c.socket.c_str());
}
}  // namespace

TEST(closed_sink_is_inert) {
  maburgs::AuRingSink s;
  mabur::framewire::FrameHdr h;
  const uint8_t b[8] = {};
  CHECK(!s.on());
  s.begin(h, 0, 1);
  s.data(b, sizeof(b));
  s.tail(b, sizeof(b));
  s.poll();
  CHECK(s.end(true, {}) == UINT64_MAX);
}

TEST(disabled_config_does_not_open) {
  auto c = cfg("off");
  c.enable = false;
  maburgs::AuRingSink s;
  CHECK(!s.open(c));
  CHECK(!s.on());
  struct stat st;
  CHECK(stat(c.path.c_str(), &st) != 0);
}

TEST(whole_au_published_on_end) {
  const auto c = cfg("whole");
  maburgs::AuRingSink s;
  REQUIRE(s.open(c));
  CHECK(s.on());
  int fd = connect_bell(s, c.socket);

  maburgs::AuRingReader r;
  REQUIRE(r.open(c.path));
  mabur::framewire::FrameHdr h;
  std::vector<uint8_t> au(40, 0x5a);
  s.begin(h, 0, 1);
  s.data(au.data(), au.size());
  CHECK(count_datagrams(fd) == 0);  // single-slice AU: nothing before end
  CHECK(s.end(true, {}) == 0);

  maburgs::AuRecordMeta m;
  std::vector<uint8_t> got;
  REQUIRE(r.next(&m, &got) == maburgs::AuRingReader::Res::kOk);
  CHECK(got == au);
  CHECK(count_datagrams(fd) == 1);
  close(fd);
  cleanup(c);
}

TEST(split_au_rings_per_slice) {
  const auto c = cfg("split");
  maburgs::AuRingSink s;
  REQUIRE(s.open(c));
  int fd = connect_bell(s, c.socket);
  mabur::framewire::FrameHdr h;
  const std::vector<uint8_t> p(10, 1);
  s.begin(h, 0, 3);
  for (int i = 0; i < 3; ++i) s.data(p.data(), p.size());
  s.end(true, {});
  CHECK(count_datagrams(fd) == 4);
  close(fd);
  cleanup(c);
}

TEST(tail_is_in_len_not_valid_len) {
  const auto c = cfg("tail");
  maburgs::AuRingSink s;
  REQUIRE(s.open(c));
  maburgs::AuRingReader r;
  REQUIRE(r.open(c.path));
  mabur::framewire::FrameHdr h;
  const std::vector<uint8_t> a(100, 1), b(50, 2);
  s.begin(h, 0, 2);
  s.data(a.data(), a.size());
  s.tail(b.data(), b.size());
  CHECK(s.end(false, {}) == 0);
  CHECK(s.ring().last_record().len == 150u);
  maburgs::AuRecordMeta m;
  std::vector<uint8_t> got;
  REQUIRE(r.next(&m, &got) == maburgs::AuRingReader::Res::kOk);
  std::vector<uint8_t> want(a);
  want.insert(want.end(), b.begin(), b.end());
  CHECK(got == want);
  cleanup(c);
}

MTEST_MAIN

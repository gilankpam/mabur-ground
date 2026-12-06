#include <string>

#include "mtest.h"
#include "strf.h"

using maburgs::strf;

TEST(strf_formats_like_printf) {
  CHECK(strf("a=%d b=%s", 7, "x") == "a=7 b=x");
}

TEST(strf_plain_and_empty) {
  CHECK(strf("plain") == "plain");
  CHECK(strf("%s", "") == "");
}

TEST(strf_does_not_truncate_long_output) {
  const std::string big(2000, 'q');
  CHECK(strf("%s", big.c_str()).size() == 2000);
  CHECK(strf("%s", big.c_str()) == big);
}

MTEST_MAIN

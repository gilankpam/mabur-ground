// CardLoss (gs/src/card_loss.h): the page's and the Quest's rule for when a
// card is lost, the lost/back log lines, and when the session is over.
#include <string>
#include <vector>

#include "mtest.h"
#include "card_loss.h"

using maburgs::CardLoss;
using H = maburgs::RemoteCard::Health;
using V = std::vector<std::string>;

namespace {
CardLoss::Seen usb(bool alive) { return {false, H::Connecting, alive}; }
CardLoss::Seen relay(H h) { return {true, h, false}; }
// One pass over a USB card 0 and a relay card 1.
V pass(CardLoss& l, CardLoss::Seen a, CardLoss::Seen b) {
  V log;
  l.see(0, a);
  l.see(1, b);
  l.finish([&](const std::string& m) { log.push_back(m); });
  return log;
}
}  // namespace

TEST(relay_lost_then_back_while_usb_lives) {
  CardLoss l(2);
  CHECK(pass(l, usb(true), relay(H::Connecting)).empty());   // not yet owned: never lost
  CHECK(pass(l, usb(true), relay(H::Owned)).empty());
  CHECK((pass(l, usb(true), relay(H::Lost)) == V{"card 1 lost (relay lost)"}));
  CHECK(!l.all_lost());
  CHECK(pass(l, usb(true), relay(H::Connecting)).empty());   // left Lost but not Owned: not back
  CHECK(pass(l, usb(true), relay(H::TuneFailed)).empty());   // a retune is not a loss
  CHECK((pass(l, usb(true), relay(H::Owned)) == V{"card 1 back"}));
}

TEST(a_relay_never_owned_is_not_lost) {
  CardLoss l(2);
  CHECK(pass(l, usb(true), relay(H::Lost)).empty());
  CHECK(pass(l, usb(true), relay(H::Refused)).empty());
  CHECK(!l.all_lost());
}

TEST(every_card_lost_ends_with_the_last_loss) {
  CardLoss l(2);
  pass(l, usb(true), relay(H::Owned));
  CHECK((pass(l, usb(false), relay(H::Owned)) == V{"card 0 lost (card lost)"}));
  CHECK(pass(l, usb(false), relay(H::Taken)).empty());   // no line: the session ends with it
  CHECK(l.all_lost());
  CHECK(std::string(l.reason()) == "relay taken by another client");
}

TEST(one_card_session_logs_nothing_and_ends) {
  CardLoss l(1);
  V log;
  l.see(0, usb(false));
  l.finish([&](const std::string& m) { log.push_back(m); });
  CHECK(log.empty());
  CHECK(l.all_lost());
  CHECK(std::string(l.reason()) == "card lost");
}

MTEST_MAIN

// The Quest's card pick (quest/app/src/main/cpp/quest_cards.h): which of the
// granted USB fds and the configured relay a session opens, per mode.
#include "mtest.h"
#include "quest_cards.h"

#include <vector>

using maburgs::EngineMode;

TEST(gs_takes_every_usb_card_and_the_relay) {
  const QuestCardPick p = pick_cards(EngineMode::Gs, {3, 4}, true);
  CHECK((p.usb_fds == std::vector<int>{3, 4}));
  CHECK(p.relay);
}

TEST(spotter_takes_the_first_usb_card_only) {
  const QuestCardPick p = pick_cards(EngineMode::Spotter, {3, 4}, true);
  CHECK((p.usb_fds == std::vector<int>{3}));
  CHECK(!p.relay);
}

TEST(spotter_without_usb_takes_the_relay) {
  const QuestCardPick p = pick_cards(EngineMode::Spotter, {}, true);
  CHECK(p.usb_fds.empty());
  CHECK(p.relay);
}

TEST(gs_with_nothing_picks_nothing) {
  const QuestCardPick p = pick_cards(EngineMode::Gs, {}, false);
  CHECK(p.usb_fds.empty());
  CHECK(!p.relay);
}

MTEST_MAIN

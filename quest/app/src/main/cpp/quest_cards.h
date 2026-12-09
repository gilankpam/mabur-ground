#pragma once
// Which radios a Quest session opens. GS mode takes every granted USB card
// and the relay when one is configured, all in one roster. The spotter
// follows the link on one radio (maburgs::Spotter listens on its first
// card only): the first granted USB card, else the relay, never both.
// An empty pick means there is no radio to open.
#include <vector>

#include "gs_engine.h"

struct QuestCardPick {
  std::vector<int> usb_fds;
  bool relay = false;
};

inline QuestCardPick pick_cards(maburgs::EngineMode mode, const std::vector<int>& fds,
                                bool relay_configured) {
  if (mode == maburgs::EngineMode::Gs) return {fds, relay_configured};
  if (!fds.empty()) return {{fds.front()}, false};
  return {{}, relay_configured};
}

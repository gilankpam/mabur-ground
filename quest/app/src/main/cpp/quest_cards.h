#pragma once
// Which radios a Quest session opens. GS mode takes every granted USB card
// and the relay when one is configured, all in one roster. The spotter
// follows the link on one radio (maburgs::Spotter listens on its first
// card only): the first granted USB card, else the relay, never both.
// An empty pick means there is no radio to open.
#include <string>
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

// A granted card that fails to open fails the session, naming the card
// (1-based, in grant order). open_errors[i] is card i's open error, empty
// when it opened. Returns "" when every card opened.
inline std::string card_open_failure(const std::vector<std::string>& open_errors) {
  for (size_t i = 0; i < open_errors.size(); ++i) {
    if (open_errors[i].empty()) continue;
    const std::string& e = open_errors[i];
    return "USB card " + std::to_string(i + 1) + " failed to open: " + (e == "no device" ? "no RTL card" : e);
  }
  return "";
}

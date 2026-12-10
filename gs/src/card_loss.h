#pragma once
// What a session host (the page, the Quest) shares about its card roster:
// the loss rule below and the roster's fields on the stats line.
//
// CardLoss: which roster cards count as lost, for a host whose session ends
// when every card is lost (the page, the Quest; maburgs reopens forever
// instead). A USB card is lost while it is not alive. A relay is lost only
// after it was once Owned: then Lost, or Taken / Refused (another client
// holds it; the hosts run restart_when_refused off, so a refusal stays),
// ends it. TuneFailed and Connecting do not: a relay retune during a hop
// reads not-tuned for ~50 ms, and RelayClient::tune_failed()'s window is
// measured from start(), so it reads true during any later retune.
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "gs_engine.h"
#include "link_card.h"
#include "radio_frontend.h"
#include "remote_card.h"

namespace maburgs {

class CardLoss {
 public:
  // One card as seen this pass: a relay's health, or a USB card's alive().
  struct Seen {
    bool relay = false;
    RemoteCard::Health health = RemoteCard::Health::Connecting;
    bool alive = false;
  };
  static Seen seen(LinkCard& c) {
    if (auto* r = dynamic_cast<RemoteCard*>(&c)) return {true, r->health(), false};
    return {false, RemoteCard::Health::Connecting, c.alive()};
  }

  explicit CardLoss(size_t n) : owned_(n, 0), down_(n, 0), healthy_(n, 0), lost_(n, nullptr) {}

  // Re-evaluates every card. log gets "card <i> lost (<why>)" once per loss
  // while another card lives, and "card <i> back" once the card is healthy
  // again (a relay that left Lost is back only when Owned).
  template <class Log>
  void pass(const std::vector<std::unique_ptr<LinkCard>>& cards, Log&& log) {
    for (size_t i = 0; i < cards.size(); ++i) see(i, seen(*cards[i]));
    finish(log);
  }

  // The same pass for a test: see() every card, then finish().
  void see(size_t i, const Seen& s) {
    const char* lost = nullptr;
    if (s.relay) {
      if (s.health == RemoteCard::Health::Owned) owned_[i] = 1;
      healthy_[i] = s.health == RemoteCard::Health::Owned;
      if (owned_[i]) {
        switch (s.health) {
          case RemoteCard::Health::Lost: lost = "relay lost"; break;
          case RemoteCard::Health::Taken:
          case RemoteCard::Health::Refused: lost = "relay taken by another client"; break;
          default: break;
        }
      }
    } else {
      healthy_[i] = s.alive;
      if (!s.alive) lost = "card lost";
    }
    lost_[i] = lost;
  }
  template <class Log>
  void finish(Log&& log) {
    const size_t n = lost_.size();
    n_lost_ = 0;
    for (const char* l : lost_) n_lost_ += l != nullptr;
    for (size_t i = 0; i < n; ++i) {
      if (lost_[i] && !down_[i]) {
        down_[i] = 1;
        last_down_ = i;
        if (n > 1 && n_lost_ < n) log("card " + std::to_string(i) + " lost (" + lost_[i] + ")");
      } else if (!lost_[i] && down_[i] && healthy_[i]) {
        down_[i] = 0;
        if (n > 1) log("card " + std::to_string(i) + " back");
      }
    }
  }

  // Every card is lost at once: the host ends its session (once its batch
  // is drained) with reason(), the loss of the card that went down last.
  bool all_lost() const { return !lost_.empty() && n_lost_ == lost_.size(); }
  const char* reason() const { return lost_[last_down_]; }

 private:
  std::vector<char> owned_, down_, healthy_;
  std::vector<const char*> lost_;
  size_t n_lost_ = 0;
  size_t last_down_ = 0;
};

// The roster's stats-line fields: "radio" once (a JSON object keeps only the
// last of a repeated key), each relay's fields, then the first USB card's
// USB latency and TX-fail counters. Drains that card's latency window.
inline std::string roster_stats_fields(const std::vector<std::unique_ptr<LinkCard>>& cards) {
  std::string relay;
  bool has_relay = false;
  RadioFrontend* usb = nullptr;
  for (auto& c : cards) {
    if (auto* r = dynamic_cast<RemoteCard*>(c.get())) {
      has_relay = true;
      if (const auto st = r->relay_stats()) relay += relay_stats_fields(*st);
    } else if (!usb) {
      usb = dynamic_cast<RadioFrontend*>(c.get());
    }
  }
  std::string out = std::string(",\"radio\":\"") + (has_relay ? (usb ? "usb+relay" : "relay") : "usb") + "\"" + relay;
  if (usb) {
    int64_t p99 = 0, mx = 0;
    usb->take_usb_late(p99, mx);
    char b[160];
    std::snprintf(b, sizeof b, ",\"usb_p99_us\":%lld,\"usb_max_us\":%lld,\"txfail\":%llu",
                  static_cast<long long>(p99), static_cast<long long>(mx),
                  static_cast<unsigned long long>(usb->tx_fail()));
    out += b;
  }
  return out;
}

}  // namespace maburgs

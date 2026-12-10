#pragma once
// CardRoster: the lifecycle of a fixed roster of cards -- report the dead,
// (re)open them with a backoff, tick them all. The host calls pass() once
// per loop, before the core's begin_pass.
#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "link_card.h"

namespace maburgs {

class CardRoster {
 public:
  struct Opts {
    uint64_t retry_ms = 2000;
    // false: a roster with no card alive is left alone (the host ends its
    // session instead of blocking in a reopen).
    bool reopen_when_none_alive = true;
    // Per roster card: false = a dead card is reported every pass, stopped
    // once, and never reopened (a host that cannot reopen the same device).
    // Empty = every card reopens.
    std::vector<bool> reopen;
    std::function<void(const std::string&)> log;   // "card <i>: open failed, retrying"
  };

  CardRoster(std::vector<LinkCard*> cards, Opts opts)
      : cards_(std::move(cards)), opts_(std::move(opts)), retry_at_(cards_.size(), 0) {}

  // Cards start dead with no backoff, so the first pass is also each
  // card's first open.
  template <class Core>
  void pass(Core& core, uint64_t now_ms) {
    const int n = static_cast<int>(cards_.size());
    bool any_alive = false;
    for (auto* c : cards_) any_alive = any_alive || c->alive();
    const bool reopen = any_alive || opts_.reopen_when_none_alive;
    for (int i = 0; i < n; ++i) {
      LinkCard& fe = *cards_[static_cast<size_t>(i)];
      // A working scout owns this card's control plane, so it must be off
      // the card before the card is stopped and reopened underneath it. A
      // dead card also fails every retune, which costs the scout its dwell
      // sleeps and spins it; freezing the pick on what it has measured so
      // far and holding the search until the reopen lets it park.
      if (!fe.alive()) core.on_card_died(i);
      // Not while the scout thread is still on the card (it parks first);
      // working(), not ownership: the very first open happens here too,
      // before the scout thread exists.
      const bool may_reopen = opts_.reopen.empty() || opts_.reopen[static_cast<size_t>(i)];
      // A dead card that will not be reopened is still stopped once: until
      // stop() frees its device, ready() reads true and the window sampler
      // keeps reading registers of a device that is gone (a throw).
      if (!may_reopen && !fe.alive() && fe.ready() &&
          !(core.scout_working() && core.scout_owns_card(i))) {
        auto hold = core.hold_card(i);
        fe.stop();
      }
      if (reopen && may_reopen && !fe.alive() && !(core.scout_working() && core.scout_owns_card(i)) &&
          now_ms >= retry_at_[static_cast<size_t>(i)]) {
        bool opened = false;
        {
          // Off the card's device first: a window-sampler pass or an
          // in-flight dwell on it finishes before stop() frees the device.
          auto hold = core.hold_card(i);
          fe.stop();
          opened = fe.open_and_start();
        }
        if (!opened) {
          if (opts_.log) opts_.log("card " + std::to_string(i) + ": open failed, retrying");
        } else {
          // USB: InitWrite tunes start_ch; the relay re-asserts its last target.
          core.on_card_reopened(i);
        }
        retry_at_[static_cast<size_t>(i)] = now_ms + opts_.retry_ms;
      }
    }
    alive_ = 0;
    for (auto* c : cards_) {
      c->tick(now_ms);
      if (c->alive()) ++alive_;
    }
  }

  // Cards alive at the end of the last pass, after its reopen attempts.
  int alive() const { return alive_; }

 private:
  std::vector<LinkCard*> cards_;
  Opts opts_;
  std::vector<uint64_t> retry_at_;
  int alive_ = 0;
};

}  // namespace maburgs

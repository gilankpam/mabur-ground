#include "walls_notice.h"

namespace maburplay {

std::string WallsNotice::tick(const WallsState* w, uint64_t now_ms) {
  if (!w) return std::string();
  // A result already standing when the player first looks is old news. A
  // run's end shows either as running -> not running, or, when a whole run
  // fits between two reads, as the run count going up while idle.
  const bool ended = seen_ && !w->running && (prev_running_ || w->run > prev_run_);
  const bool new_run = w->running && (!seen_ || !prev_running_ || w->run != prev_run_);
  seen_ = true;
  prev_running_ = w->running;
  prev_run_ = w->run;

  if (new_run) {
    measuring_.clear();
    result_.clear();
    failing_ = false;
  }
  if (w->running && w->measuring)
    measuring_ = "Measuring TX power — channel " + std::to_string(w->ch) + ", " +
                 std::to_string(w->bw) + " MHz (" + std::to_string(w->k) + " of " +
                 std::to_string(w->n) + ") — video pauses";
  if (ended) {
    measuring_.clear();
    result_.clear();
    failing_ = !w->failed.empty();
    if (failing_) {
      until_ms_ = now_ms + kFailedMs;
    } else if (w->measured > 0) {
      result_ = "TX power measured";
      until_ms_ = now_ms + kDoneMs;
    }
  }
  // Rebuilt every pass: an entry the drone finished after the run stopped
  // leaves the failed list once its report arrives.
  if (failing_ && !w->running) {
    result_.clear();
    for (size_t i = 0; i < w->failed.size(); ++i) {
      result_ += i ? ", " : "⚠ TX power not measured on ";
      result_ += std::to_string(w->failed[i].ch) + " (" + std::to_string(w->failed[i].bw) + " MHz)";
    }
    if (!result_.empty()) result_ += " — default power there";
  }
  if (w->running) return measuring_;
  return now_ms < until_ms_ ? result_ : std::string();
}

}  // namespace maburplay

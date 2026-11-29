#ifndef MABUR_PLAYER_WALLS_NOTICE_H_
#define MABUR_PLAYER_WALLS_NOTICE_H_

#include <cstdint>
#include <string>

#include "gs_snapshot.h"

namespace maburplay {

// The menu banner's line for the automatic TX-power run: what is being
// measured while it runs, then, when it ends, which entries could not be
// measured (or a short confirmation when it measured something). The
// failure line follows the failed list while it is up: an entry the drone
// finished after an abort drops out, and an emptied list shows nothing.
class WallsNotice {
 public:
  static constexpr uint64_t kFailedMs = 10000, kDoneMs = 3000;

  // The banner line for now; "" for none. `w` null: no walls block (or a
  // stale sideport). Call it every pass so the timers run whatever the
  // banner shows.
  std::string tick(const WallsState* w, uint64_t now_ms);

 private:
  bool seen_ = false;
  bool prev_running_ = false;
  uint32_t prev_run_ = 0;
  std::string measuring_;  // the last measuring line, kept until the run ends
  std::string result_;
  bool failing_ = false;  // result_ is the failure line of the last run
  uint64_t until_ms_ = 0;
};

}  // namespace maburplay

#endif  // MABUR_PLAYER_WALLS_NOTICE_H_

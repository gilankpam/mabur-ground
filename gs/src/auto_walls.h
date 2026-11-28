#pragma once
#include <cstdint>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "cal_session.h"
#include "ladder_controller.h"
#include "mabur/cal_proto.h"

namespace maburgs {

// Every channel above 14 at every width some rung has (any MCS: a low rate on a
// width still needs that width's wall), plus the pin's width while pin_mcs >= 0.
// A 40 MHz entry only when eff_width is 40: a 20 MHz receiver cannot hear it.
// Kind::Wall, channel explicit. Order: width ascending, then channel ascending.
std::vector<mabur::cal::SweepSpec> needed_walls(const std::vector<Rung>& ladder, int pin_mcs,
                                                int pin_bw, uint8_t eff_width,
                                                const std::vector<uint8_t>& channels);

struct AutoWallsIn {
  bool in_session = false, cal_capable = false, params_complete = false, mode_offset = false;
  bool cal_busy = false;   // a session is running or picking
  bool pick_open = false;  // the boot channel pick has not closed
  std::vector<mabur::cal::SweepSpec> needed;
};

struct AutoWallsResult {
  struct Failed { uint8_t ch = 0, bw = 0; std::string why; };
  uint32_t needed = 0, held = 0, measured = 0;
  std::vector<Failed> failed;
};

// Entry i of `sweeps`: skipped "held" -> held; skipped otherwise -> failed with that reason;
// else measured when the run is Done or i < snap.sweep_i; else failed with snap.fail_reason.
AutoWallsResult auto_walls_result(const std::vector<mabur::cal::SweepSpec>& sweeps,
                                  const CalSnapshot& snap);

// Decides when the GS asks the drone for the walls its ladder needs, without
// repeating itself: a (channel, width) is asked once per process, and again
// only when the drone's mode returns to offset from something else. A session
// ending or starting resets nothing, so a reconnect does not re-run.
class AutoWalls {
 public:
  // true: start a run over in.needed now. It also updates the mode memory, so call it
  // on every tick, including while a run is active or cal_busy holds it back.
  bool due(const AutoWallsIn& in);
  void note_started(const std::vector<mabur::cal::SweepSpec>& asked);
  // Every tick. Once the run note_started() announced is no longer running, stores its result.
  void observe(const CalSnapshot& snap, const std::vector<mabur::cal::SweepSpec>& sweeps);
  bool active() const { return active_; }
  uint32_t runs() const { return runs_; }
  const AutoWallsResult* last() const { return runs_ ? &last_ : nullptr; }

 private:
  std::set<std::pair<uint8_t, uint8_t>> asked_;  // (channel, bw)
  bool seen_offset_ = false;   // the last mode read was offset
  bool edge_ = false;          // not-offset -> offset since the last run started
  bool active_ = false;
  uint32_t runs_ = 0;
  AutoWallsResult last_;
};

}  // namespace maburgs

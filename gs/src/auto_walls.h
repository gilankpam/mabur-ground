#pragma once
#include <cstdint>
#include <optional>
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

// The drone's IDENT chip can measure its own walls: only the 8812EU (devourer's
// RTL8822E) can; any other card refuses every wall sweep `unsupported`.
inline bool chip_self_measures(const std::string& chip) { return chip == "RTL8822E"; }

struct AutoWallsIn {
  bool in_session = false, cal_capable = false, params_complete = false, mode_offset = false;
  bool cal_busy = false;   // a session is running or picking
  bool pick_open = false;  // the boot channel pick has not closed
  bool video = false;      // link video is flowing (VrxController::video_flowing)
  bool cal_air = false;    // a calibration run owns the air (CalSession::running)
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
// only when the drone's mode returns to offset from none. A trigger is served
// only in the session it was seen in: when the link drops before the run
// could start, the needed set last seen counts as asked and a pending mode
// edge is dropped, so a re-link (maybe in the air) never starts what the
// previous session left waiting. Only a session video flowed in counts: a
// lapse before any video (a booting drone acks DISC before its encoder runs)
// or while a calibration run owns the air (its sweeps silence the drone)
// dismisses nothing and does not end the session for this rule. A run active
// at the drop ends through the session as any run does.
class AutoWalls {
 public:
  // true: start a run over in.needed now. It also updates the mode and session
  // memory, so call it on every tick, including while a run is active, cal_busy
  // holds it back or the link is down.
  bool due(const AutoWallsIn& in);
  void note_started(const std::vector<mabur::cal::SweepSpec>& asked);
  // The run note_started() announced was stopped on the operator's word: its
  // result names no failed entry.
  void note_stopped() { stopped_ = true; }
  // Every tick. Once the run note_started() announced is no longer running, stores its result.
  // Until another run starts, an entry of its failed list that the snapshot's late_ok
  // names (the drone finished it after the stop) moves to measured.
  void observe(const CalSnapshot& snap, const std::vector<mabur::cal::SweepSpec>& sweeps);
  bool active() const { return active_; }
  uint32_t runs() const { return runs_; }
  const AutoWallsResult* last() const { return runs_ ? &last_ : nullptr; }
  // Link drops that dismissed a trigger a later run would otherwise have
  // served: entries not yet asked (unless the mode last read was none, whose
  // return to offset asks everything anyway), or a pending mode edge. Only
  // drops from a session where the drone could have triggered (cal_capable
  // with a complete list) count.
  uint32_t dismissals() const { return dismissals_; }

 private:
  std::set<std::pair<uint8_t, uint8_t>> asked_;  // (channel, bw)
  std::optional<bool> offset_;  // the last mode read (offset or not); none read yet
  bool edge_ = false;           // none -> offset since the last run started
  bool in_session_ = false;     // the last tick's in_session
  bool video_seen_ = false;     // video flowed in this session
  bool could_trigger_ = false;  // cal_capable with a complete list in this session
  std::vector<mabur::cal::SweepSpec> seen_;  // the needed set last seen in session
  bool active_ = false;
  bool stopped_ = false;
  bool late_open_ = false;  // last_ still takes the ended run's late reports
  uint32_t runs_ = 0;
  uint32_t dismissals_ = 0;
  AutoWallsResult last_;
};

}  // namespace maburgs

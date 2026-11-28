#include "auto_walls.h"

#include <algorithm>

#include "cal_plan.h"

namespace maburgs {
namespace cal = mabur::cal;

std::vector<cal::SweepSpec> needed_walls(const std::vector<Rung>& ladder, int pin_mcs, int pin_bw,
                                         uint8_t eff_width, const std::vector<uint8_t>& channels) {
  std::set<uint8_t> widths;
  for (const auto& r : ladder) widths.insert(static_cast<uint8_t>(r.bw));
  if (pin_mcs >= 0) widths.insert(static_cast<uint8_t>(pin_bw));
  std::set<uint8_t> chs;
  for (uint8_t c : channels)
    if (c > 14) chs.insert(c);
  std::vector<cal::SweepSpec> out;
  for (uint8_t w : widths) {
    if (w == 40 && eff_width != 40) continue;
    for (uint8_t c : chs) out.push_back({cal::Kind::Wall, w, c});
  }
  return out;
}

AutoWallsResult auto_walls_result(const std::vector<cal::SweepSpec>& sweeps,
                                  const CalSnapshot& snap) {
  AutoWallsResult r;
  r.needed = static_cast<uint32_t>(sweeps.size());
  for (size_t i = 0; i < sweeps.size(); ++i) {
    const std::string tok = cal_sweep_token(sweeps[i]);
    size_t k = 0;
    while (k < snap.skipped.size() && snap.skipped[k] != tok) ++k;
    const std::string* why = k < snap.skip_reason.size() && k < snap.skipped.size()
                                 ? &snap.skip_reason[k] : nullptr;
    if (k < snap.skipped.size() && why) {
      if (*why == "held") ++r.held;
      else r.failed.push_back({sweeps[i].channel, sweeps[i].bw, *why});
    } else if (snap.state == CalSession::State::Done || i < snap.sweep_i) {
      ++r.measured;
    } else {
      r.failed.push_back({sweeps[i].channel, sweeps[i].bw, snap.fail_reason});
    }
  }
  return r;
}

bool AutoWalls::due(const AutoWallsIn& in) {
  // The mode is only meaningful once the parameter list is complete.
  if (in.in_session && in.params_complete) {
    if (in.mode_offset && !seen_offset_) edge_ = true;
    seen_offset_ = in.mode_offset;
  }
  if (!in.in_session || !in.cal_capable || !in.params_complete || !in.mode_offset ||
      in.cal_busy || in.pick_open || in.needed.empty() || active_)
    return false;
  if (edge_) return true;
  for (const auto& s : in.needed)
    if (!asked_.count({s.channel, s.bw})) return true;
  return false;
}

void AutoWalls::note_started(const std::vector<cal::SweepSpec>& asked) {
  for (const auto& s : asked) asked_.insert({s.channel, s.bw});
  edge_ = false;
  active_ = true;
}

void AutoWalls::observe(const CalSnapshot& snap, const std::vector<cal::SweepSpec>& sweeps) {
  // Picking is not in is_running() but is still part of the run.
  if (!active_ || CalSession::is_running(snap.state) || snap.state == CalSession::State::Picking)
    return;
  last_ = auto_walls_result(sweeps, snap);
  active_ = false;
  ++runs_;
}

}  // namespace maburgs

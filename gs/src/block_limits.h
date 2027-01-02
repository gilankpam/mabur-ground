#pragma once
#include <cstdint>

namespace maburgs {

// The receive path's limits, counted in packets (one FEC block each).
//
// seq_horizon, arrival_guard and nack_lookback are what a receiver without
// the loss record (link.exact_loss off, a relay card) goes by. With the
// record they decide nothing: the decoder's floor, the loss numbers and the
// re-send list come from it (frame_ledger.h).
struct BlockLimits {
  uint32_t seq_horizon;     // how far behind the newest a block can still be repaired
  // How far behind the newest a block counts as lost. Shorter reads reorder as
  // loss.
  uint32_t arrival_guard;
  uint32_t nack_lookback;   // how far behind the newest a re-send is asked for
  uint64_t enh_min_syms;     // fewest enh blocks a loss reading needs
  // Fewest probe blocks a probe reading needs; below it the ladder's gate
  // reads NoInfo and holds the promote. 4 packets is "no traffic" (shed, a
  // stalled encoder) and has to stay under the low-power stream's 15 fps, 7
  // probes in the 500 ms window, or no disarmed link ever promotes.
  uint64_t probe_min_syms;
};

constexpr BlockLimits block_limits() { return {128, 48, 64, 13, 4}; }

}  // namespace maburgs

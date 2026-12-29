#pragma once
#include <cstdint>

namespace maburgs {

// The receive path's limits that count FEC blocks. Each holds a fixed span of
// radio packets, so it scales with the blocks one packet carries.
struct BlockLimits {
  uint32_t seq_horizon;     // how far behind the newest a block can still be repaired
  // How far behind the newest a block counts as lost. Shorter reads reorder as
  // loss: the drone's USB TX pool has about 12 packets in flight.
  uint32_t arrival_guard;
  uint32_t nack_lookback;   // how far behind the newest a re-send is asked for
  uint64_t s3_min_syms;     // fewest enh blocks a loss reading needs
  // Fewest probe blocks a probe reading needs; below it the ladder's gate
  // reads NoInfo and holds the promote. 4 packets is "no traffic" (shed, a
  // stalled encoder) and has to stay under the low-power stream's 15 fps, 7
  // probes in the 500 ms window, or no disarmed link ever promotes.
  uint64_t probe_min_syms;
};

constexpr BlockLimits block_limits(int blocks) {
  const auto n = static_cast<uint32_t>(blocks);
  return {128 * n, 48 * n, 64 * n, 13 * n, 4 * n};
}

}  // namespace maburgs

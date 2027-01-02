#pragma once
#include <cstdint>
#include <vector>

namespace maburgs {

// Per-card RF inputs to the label selection below. Mirrors the fields of the
// base+enh pooled ClassTrack (CardTrack::rf_pool) that the choice depends on, so
// the choice itself stays pure (no clock, no IO, no Aggregator) and is
// unit-testable -- the main loop is otherwise unreachable from the host suite.
struct CardLabelInput {
  bool has_ema = false;      // has folded at least one base or enh frame ever
  uint64_t frames = 0;       // cumulative base+enh pooled frame count
  uint64_t prev_frames = 0;  // same counter at the previous feedback window
  double snr_ema = 0.0;      // pooled base+enh SNR EMA, devourer raw half-dB
  bool snr_ok = true;  // CardCaps::snr_ok: false = SNR is not a measurement, never a label source
};

// Picks the card whose RF labels (SNR/EVM/RSSI) go to the ladder
// controller this window, or -1 for "no card measured base or enh this window"
// — the caller then NaNs all three labels.
//
// The freshness term is the point: ClassTrack's EMAs are never decayed, they
// simply freeze at their last value when frames stop arriving — exactly what
// a deep fade does. A frozen EMA must never be logged as if it were a
// live measurement, and it must not win this argmax either: a wedged
// front-end whose pooled EMA froze high would otherwise outrank a live
// sibling card forever, blanking the labels on a multi-card GS for as long as
// it stayed wedged.
inline int select_label_card(const std::vector<CardLabelInput>& cards) {
  int best = -1;
  for (size_t i = 0; i < cards.size(); ++i) {
    const CardLabelInput& c = cards[i];
    if (!c.has_ema) continue;                 // snr_ema not meaningful yet
    if (!c.snr_ok) continue;                  // no real SNR to offer as a label
    if (c.frames <= c.prev_frames) continue;  // frozen EMA, not a measurement
    if (best < 0 || c.snr_ema > cards[static_cast<size_t>(best)].snr_ema)
      best = static_cast<int>(i);
  }
  return best;
}

}  // namespace maburgs

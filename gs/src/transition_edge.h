#pragma once
// Rung-transition edge-detect for loss attribution, extracted from the
// control step in gs/src/gs_core.cpp so the wiring is testable: the dry-run
// e2e never runs the ladder, so without this nothing on the host could pin
// which decision windows get settle-blanked at an edge.
//
// On a COMMANDED op change (mcs, bw or base overhead) this (1) marks the
// decoder's per-sid transition watermark, (2) settle-blanks the two
// residual decision windows and (3) clears the two util decision windows
// (flight 0026; see on_tick). The util windows are not blanked: they read
// the ArrivalTracker. The base residual window is blanked because
// unblanked, one residual event walked the ladder to rung 0 at 50 ms/rung
// (flight ctl-0160); the enh residual window because unblanked, 13 of
// 14 enh_residual cascades took a second step at exactly enh_settle_ms and
// were promoted straight back (flights 20/21). The controller's enh_blank_until only gates
// READING for enh_settle_ms; the 500 ms window behind it kept the
// abandonment-horizon's ~80 ms late booking of old-rung loss, so the tick
// the gate opened it demoted again on a 0 ms confirm. Bench ctl-0287's
// enh_util re-fire was NOT completion-counter debris the tracker fails to
// attribute: the 500 ms enh_loss_cur window was still holding genuine
// pre-demote (old-rung) loss entries when the 300 ms gate opened, and the
// arrival tracker still books those -- it just (i) stamps them ~80 ms
// earlier, so more have aged out of the window by the time the gate opens,
// (ii) contributes no entries from the boundary-open interval, and (iii)
// dilutes them faster with post-close current entries. The residual
// exposure that left -- old-rung util entries surviving up to 500 ms into
// the new rung while the in-regime confirm is fade.confirm_ms (100 ms);
// bench campaign 2 (8 pulses, docs/findings/2026-09-05-arrival-loss.md)
// showed zero re-fires, but the control arm also showed none -- is what
// flight 0026 then showed in every 5->0 cascade, hence (3). Observability
// windows (pool_resid*, base_loss, enh_loss) stay untouched -- they report,
// they don't decide.
#include "mabur/profile.h"
#include "mabur/uep_decoder.h"
#include "op_point.h"
#include "loss_window.h"

namespace maburgs {

struct TransitionEdge {
  // Post-transition settle for the instant-demote windows: one 50 ms
  // edge-detect tick + the ~80 ms abandonment-horizon booking lag + margin.
  // Deliberately half of enh_settle_ms (300): a genuine continuing fade then
  // steps ~200 ms/rung on base, and enh still reads only after its own gate,
  // by which time the window holds nothing older than settle_ms.
  static constexpr double kResidSettleMs = 150.0;
  // With loss attributed by the rate each frame was heard at, a change of
  // MCS leaves nothing to settle: old-rate frames are left out where they
  // are booked. Only the edge tick's own delta, settled before the new rate
  // was named, is swallowed.
  static constexpr double kByRateSwallowMs = 1.0;

  // A rung is (mcs, bw) with the 40 MHz rungs: 20/3 -> 40/3
  // changes the PHY rate and airtime with the MCS unchanged, so the width
  // is part of every "changed" test below.
  int last_op_mcs = -1;
  int last_op_bw = -1;
  double last_op_ov = -1.0;
  int last_enh_mcs = -1;
  int last_enh_bw = -1;

  // Returns true when any edge fired this tick. The two RESIDUAL (post-FEC)
  // windows are settle-blanked: abandonment books ~80 ms late. The two
  // UTIL (pre-FEC) windows are CLEARED, with no swallow: they read the
  // ArrivalTracker, which classifies every missing symbol
  // by the watermark at booking time, so nothing booked after the edge is
  // old-rung debris -- but the 500 ms of old-rung loss legitimately booked
  // BEFORE the edge stayed in them, and in the fade regime (100 ms confirm,
  // 150 ms spacing) one real demote kept re-deciding on it every 150 ms,
  // two or three rungs past where the fade stopped (flight 0026: u
  // collapsed to 0 in one tick exactly 500 ms after the booking, 17 of 82
  // cascade steps). That loss already produced its
  // demote; the new rung is judged on its own entries only, so a genuine
  // continuing fade now steps ~250 ms/rung (confirm on fresh entries)
  // instead of 150.
  bool on_tick(const OpPoint& op, mabur::UepDecoder& dec,
               LossWindow& base_resid_cur, LossWindow& enh_resid_cur,
               LossWindow& base_loss_cur, LossWindow& enh_loss_cur,
               double now_ms, bool by_rate = false) {
    bool fired = false;
    // sid 0 (base) rides the rung mcs (rc::ladder_from(...)[0].mcs, the same
    // mcs as enh) and always tracks the op. Overhead-only steps mark sid 0 too
    // (FEC re-key debris exists without a PHY change; the decoder then uses
    // the plain same-MCS fallback). Static-pin mode: nothing ever arms.
    if (op.mcs != last_op_mcs || op.bw != last_op_bw || op.overhead_base != last_op_ov) {
      const auto base_spec = mabur::rc::ladder_from(
          op.vht ? mabur::rc::PhyMode::VHT : mabur::rc::PhyMode::HT,
          static_cast<uint8_t>(op.mcs), static_cast<uint8_t>(op.bw))[0];
      dec.mark_transition(0, static_cast<uint8_t>(base_spec.mcs),
                          static_cast<uint64_t>(now_ms));
      base_resid_cur.blank_until(
          now_ms + (by_rate && last_op_mcs >= 0 && op.mcs != last_op_mcs ? kByRateSwallowMs
                                                                       : kResidSettleMs));
      base_loss_cur.blank_until(now_ms);  // clear only; adds from this tick on are kept
      last_op_mcs = op.mcs;
      last_op_bw = op.bw;
      last_op_ov = op.overhead_base;
      fired = true;
    }
    // sid 1 (enh) runs the op MCS too -- probing rides the continuous probe
    // stream, so the enh layer is never diverted to a candidate rate.
    if (op.mcs != last_enh_mcs || op.bw != last_enh_bw) {
      dec.mark_transition(1, static_cast<uint8_t>(op.mcs),
                          static_cast<uint64_t>(now_ms));
      enh_resid_cur.blank_until(
          now_ms + (by_rate && last_enh_mcs >= 0 && op.mcs != last_enh_mcs ? kByRateSwallowMs
                                                                        : kResidSettleMs));
      enh_loss_cur.blank_until(now_ms);
      last_enh_mcs = op.mcs;
      last_enh_bw = op.bw;
      fired = true;
    }
    return fired;
  }
};

}  // namespace maburgs

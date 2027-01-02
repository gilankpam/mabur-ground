#include "ladder_controller.h"

#include <algorithm>
#include <cassert>
#include <cmath>

#include "block_limits.h"

namespace maburgs {

const char* to_string(CtlReason r) {
  // Lowercase: this is the operator-visible contract (the ctl: stderr line
  // and the sideport's link.ctl.last_event.reason), one of the reason enum
  // (residual | util | probation | starved | timeout | promote).
  switch (r) {
    case CtlReason::None: return "none";
    case CtlReason::Residual: return "residual";
    case CtlReason::Util: return "util";
    case CtlReason::Probation: return "probation";
    case CtlReason::Starved: return "starved";
    case CtlReason::Timeout: return "timeout";
    case CtlReason::Promote: return "promote";
    case CtlReason::EnhResidual: return "enh_residual";
    case CtlReason::EnhUtil: return "enh_util";
    case CtlReason::PromoteProbed: return "promote_probed";
    case CtlReason::HopRestore: return "hop_restore";
    case CtlReason::LadderSwap: return "ladder_swap";
    case CtlReason::Unpin: return "unpin";
  }
  return "unknown";
}

const char* to_string(ProbeGateState s) {
  switch (s) {
    case ProbeGateState::Off: return "off";
    case ProbeGateState::NoInfo: return "noinfo";
    case ProbeGateState::Clean: return "clean";
    case ProbeGateState::Lossy: return "lossy";
  }
  return "?";
}

LadderController::LadderController(LadderCfg cfg)
    : cfg_(std::move(cfg)), store_(cfg_.ladder.size(), cfg_.rung_stats) {
  assert(!cfg_.ladder.empty());
  fail_count_.assign(cfg_.ladder.size(), 0);
  penalty_until_.assign(cfg_.ladder.size(), -1e18);
  mark_mcs_ = cfg_.ladder[0].mcs;
}

double LadderController::budget_base() const {
  const double ov = op().overhead_base;
  return ov / (1.0 + ov);
}

double LadderController::budget_base_for(int rung) const {
  const double ov = cfg_.ladder[static_cast<std::size_t>(rung)].overhead_base;
  return ov / (1.0 + ov);
}

double LadderController::budget_enh_for(int rung) const {
  const double ov = cfg_.ladder[static_cast<std::size_t>(rung)].overhead_enh;
  return ov / (1.0 + ov);
}

double LadderController::probe_util_threshold() const {
  return cfg_.probe.max_util < 0 ? cfg_.down_util : cfg_.probe.max_util;
}

double LadderController::enh_util_threshold() const {
  return cfg_.enh_down_util < 0 ? cfg_.down_util : cfg_.enh_down_util;
}

// An enh window only carries information when it actually saw traffic: the
// enhancement layer is shed under load, so "0 missing of 3 expected" says
// nothing about the candidate MCS.
bool LadderController::enh_usable(const LinkHealth& h) const {
  return h.enh_valid &&
         h.enh_expected_syms >= block_limits().enh_min_syms;
}

void LadderController::mark_transition(double now_ms) {
  const int mcs = cfg_.ladder[static_cast<std::size_t>(idx_)].mcs;
  const bool by_rate = cfg_.exact_attrib && mcs != mark_mcs_;
  mark_mcs_ = mcs;
  enh_blank_until_ms_ = now_ms + (by_rate ? 0 : cfg_.enh_settle_ms);
  enh_util_start_ms_ = -1.0;
  // The new rung's probe has measured nothing yet: drop the streak and the
  // last-sample stamp, and log the NoInfo edge so the ctl log shows the gap
  // rather than an inherited verdict from the rung the link just left. The
  // next update() with a usable sample flips it to Clean or Lossy and logs
  // that edge too.
  probe_streak_open_ = false;
  probe_last_sample_ms_ = -1e18;
  probe_hold_active_ = false;
  if (probe_state_ != ProbeGateState::Off)
    set_probe_state(ProbeGateState::NoInfo, probe_rung(), probe_u_, now_ms);
}

int LadderController::probe_rung() const {
  if (!cfg_.probe.enable) return -1;
  const int top = static_cast<int>(cfg_.ladder.size()) - 1;
  if (idx_ >= top) return -1;
  return std::min(idx_ + cfg_.probe.rung_offset, top);
}

ProbeGate LadderController::probe_gate(double now_ms) const {
  ProbeGate g;
  g.state = probe_state_;
  g.rung = probe_rung();
  g.u = probe_u_;
  (void)now_ms;
  g.streak_bodies = (probe_state_ == ProbeGateState::Clean && probe_streak_open_)
                        ? probe_bodies_total_ - probe_streak_start_bodies_ : 0;
  return g;
}

void LadderController::set_probe_state(ProbeGateState s, int rung, double u,
                                        double now_ms) {
  if (s == probe_state_) return;
  last_probe_edge_ = ProbeEdge{now_ms, rung, s, u, snr_now_, evm_now_,
                               now_ms - probe_state_since_ms_};
  probe_state_ = s;
  probe_state_since_ms_ = now_ms;
}

// Continuous probe verdict. Runs on every valid
// sample before the decision blocks so the RungStore sees the sample that
// triggers a decision, and so the gate is current when block 6 consults it.
void LadderController::update_probe_gate(const LinkHealth& h, double now_ms) {
  const int pr = probe_rung();
  if (pr < 0) {
    probe_streak_open_ = false;
    set_probe_state(ProbeGateState::Off, -1, 0.0, now_ms);
    return;
  }
  // h.probe_rung == pr is always true in practice -- LinkHealthAssembler
  // fills health.probe_rung from this same probe_rung() on the same tick --
  // so it is a cheap invariant check, not the staleness guard. The real guard
  // against a sample surviving a profile switch is the 150 ms
  // probe_loss.blank_until() set at the switch edge (gs/src/link_health.cpp) plus
  // mark_transition()'s streak reset.
  const bool usable = h.probe_valid && h.probe_rung == pr &&
                      h.probe_expected_syms >= block_limits().probe_min_syms;
  if (usable) {
    const double b = budget_enh_for(idx_ + 1);  // the CANDIDATE's enh budget
    probe_u_ = b > 0.0 ? h.probe_loss / b : (h.probe_loss > 0.0 ? 1e9 : 0.0);
    probe_last_sample_ms_ = now_ms;
    if (now_ms >= blank_store_until_ms_) store_.observe_probe(pr, probe_u_, now_ms);
    // A counter that went backwards (maburgs restart of the track) reopens
    // the streak at the new total rather than reading a huge unsigned gap.
    if (h.probe_bodies_total < probe_bodies_total_) probe_streak_open_ = false;
    probe_bodies_total_ = h.probe_bodies_total;
    if (probe_u_ <= probe_util_threshold()) {
      if (!probe_streak_open_) {
        probe_streak_open_ = true;
        probe_streak_start_bodies_ = probe_bodies_total_;
      }
      set_probe_state(ProbeGateState::Clean, pr, probe_u_, now_ms);
    } else {
      probe_streak_open_ = false;
      set_probe_state(ProbeGateState::Lossy, pr, probe_u_, now_ms);
    }
  } else if (now_ms - probe_last_sample_ms_ > cfg_.probe.silence_ms) {
    // A commanded probe that has gone quiet says nothing, and saying nothing
    // holds the promote (block 6) exactly as a Lossy verdict does.
    probe_streak_open_ = false;
    set_probe_state(ProbeGateState::NoInfo, pr, probe_u_, now_ms);
  }
}

void LadderController::reset_windows() {
  confirm_start_ms_ = -1.0;
  clean_start_ms_ = -1.0;
  probe_hold_active_ = false;
}

void LadderController::set_event(double now_ms, int from, int to,
                                  CtlReason reason, double u, double snr) {
  store_.on_transition(from, to, reason, now_ms);
  last_event_.t_ms = now_ms;
  last_event_.from = from;
  last_event_.to = to;
  last_event_.reason = reason;
  last_event_.u = u;
  last_event_.snr_db = snr;
  last_event_.evm_db = evm_now_;
}

// A rung's probation is "survived" once the clock crosses probation_until_ms_
// while the controller is still parked on the rung that was promoted into
// (no demote consumed the probation window first). Surviving resets that
// rung's consecutive-failure count, so a later failure again costs only the
// base penalty duration instead of compounding.
void LadderController::check_probation_survival(double now_ms) {
  if (probation_active_ && idx_ == probation_rung_ &&
      now_ms >= probation_until_ms_) {
    fail_count_[static_cast<std::size_t>(idx_)] = 0;
    probation_active_ = false;
  }
}

void LadderController::penalize_rung(int rung, double now_ms) {
  const auto r = static_cast<std::size_t>(rung);
  // Cap the consecutive-failure count itself, not just the resulting
  // duration: shifting a (long long) by an exponent >= its bit width is UB
  // regardless of the eventual std::min saturation to penalty_max_ms below,
  // and a persistently marginal link can accumulate failures indefinitely
  // (fail_count_ only resets on surviving probation). kMaxShiftExp is a
  // generous constant bound -- for any realistic penalty_base_ms/
  // penalty_max_ms the duration already saturates well before k reaches it
  // (typically k~4-7), so clamping here never changes observable behavior,
  // it only stops the counter (and the shift amount derived from it) from
  // growing without limit.
  constexpr int kMaxShiftExp = 32;
  if (fail_count_[r] < kMaxShiftExp) ++fail_count_[r];
  const int k = fail_count_[r];
  const long long shifted = static_cast<long long>(cfg_.penalty_base_ms) << (k - 1);
  const double dur = std::min(static_cast<double>(cfg_.penalty_max_ms),
                               static_cast<double>(shifted));
  penalty_until_[r] = now_ms + dur;
  last_penalty_ = PenaltyEvent{now_ms, rung, k, penalty_until_[r]};
}

bool LadderController::is_penalized(int rung, double now_ms) const {
  return now_ms < penalty_until_[static_cast<std::size_t>(rung)];
}

std::vector<std::pair<int, int>> LadderController::penalized(double now_ms) const {
  std::vector<std::pair<int, int>> out;
  for (std::size_t r = 0; r < penalty_until_.size(); ++r) {
    if (now_ms < penalty_until_[r]) {
      out.emplace_back(static_cast<int>(r),
                        static_cast<int>(penalty_until_[r] - now_ms));
    }
  }
  return out;
}

int LadderController::probation_ms_left(double now_ms) const {
  if (probation_active_ && idx_ == probation_rung_ && now_ms < probation_until_ms_) {
    return static_cast<int>(probation_until_ms_ - now_ms);
  }
  return 0;
}

// Check order (a contract; the block numbers below follow it):
//   starved -> base residual -> fade -> enh residual -> base util -> enh util ->
//   clean/probe-gated promote.
// The probe verdict is not a check: it is scored once, up front, and only
// the promote block consults it.
bool LadderController::update(const LinkHealth& h, double now_ms) {
  check_probation_survival(now_ms);

  // Label only, stashed for every set_event()/probe edge below. NaN is legal
  // (no SNR known this window) and never influences a decision.
  snr_now_ = h.rf_snr_db;
  evm_now_ = h.rf_evm_db;

  // No sample has measured enh yet this tick, so nothing may be reported for
  // it. Cleared here rather than in block 5a so the promise util_enh() makes —
  // never a persisted stale value — also holds on the paths that early-return
  // before 5a ever runs (starved, and !sample_valid).
  u_enh_ = 0.0;

  // 1. Starvation forces the failsafe rung regardless of anything else.
  // Deliberately does NOT stamp last_feedback_ms_ (see the sample_valid gate
  // below): starvation already forces rung 0 directly, so it doesn't need
  // the blind-side timeout's help, and a real "no measurement" run should
  // still be free to trip the timeout independently.
  if (h.video_starved) {
    if (starved_since_ms_ < 0.0) starved_since_ms_ = now_ms;
    // Debounce: a rung transition re-keys the drone's FEC stream and
    // reliably yields 1-2 zero-completion decode windows on a healthy link
    // (hw). Withhold decisions but do not demote until the
    // starved run has persisted starved_confirm_ms.
    if (now_ms - starved_since_ms_ < cfg_.starved_confirm_ms) return false;
    if (idx_ == 0) return false;
    const int from = idx_;
    idx_ = 0;
    last_down_ms_ = now_ms;
    last_change_ms_ = now_ms;
    probation_active_ = false;
    reset_windows();
    mark_transition(now_ms);
    ++counters_.starved_drops;
    set_event(now_ms, from, 0, CtlReason::Starved, 0.0, snr_now_);
    return true;
  }

  starved_since_ms_ = -1.0;  // any non-starved sample ends the starved run

  // 2. No data this window -> no decision, and — critically — no feedback
  // stamp. update() is called on every RCF slot regardless of whether the
  // base window produced a real sample; stamping last_feedback_ms_ here would
  // let a stream of sample_valid=false health (with video still arriving)
  // suppress on_tick()'s blind-side timeout forever, holding an aggressive
  // rung on zero real measurements (reviewer finding). Only a
  // genuine sample counts as "feedback received."
  if (!h.sample_valid) return false;

  last_feedback_ms_ = now_ms;
  // Before ANY decision block: this sample's loss numbers belong to the rung
  // the link is on right now, not to whatever a demote below steps us to.
  measured_rung_ = idx_;

  // The RSSI/SNR delta labels. Fed HERE, above every decision block: the
  // residual demote below returns early, which is exactly the loss phase of
  // a fade, and a feed after it would freeze the labels through the episodes
  // they are logged for. The starved and !sample_valid paths above do not
  // feed: the alphas are dt-derived, so the next sample catches up.
  if (!std::isnan(h.rf_rssi_dbm)) fade_rssi_.feed(h.rf_rssi_dbm, now_ms);
  if (!std::isnan(h.rf_snr_db)) fade_snr_.feed(h.rf_snr_db, now_ms);

  pre_fec_loss_ = h.pre_fec_loss;
  u_ = h.pre_fec_loss / budget_base();

  // 3. Probe verdict. Scored before every decision block: a demote below
  // returns early, and the gate (plus its RungStore column and its edge log)
  // must still reflect the sample that caused it. Nothing here decides
  // anything — only block 6 reads the verdict.
  update_probe_gate(h, now_ms);

  // Observe-only rung statistics: gated on the same
  // post-transition blank as enh decisions — FEC re-key artifacts must not
  // be attributed to the new rung (up to ~200 ms of pre-transition symbols
  // can outlive the blanking; see docs/link-adaptation.md "Demote inputs and transition handling"). Fed BEFORE
  // the decision blocks so the sample that triggers a demote still lands
  // on the rung it actually measured.
  if (now_ms >= enh_blank_until_ms_ && now_ms >= blank_store_until_ms_) {
    store_.observe_base(idx_, u_, h.residual_loss > 0.0, now_ms);
    if (!std::isnan(h.rf_evm_db))
      store_.observe_evm(idx_, h.rf_evm_db, now_ms);
  }

  // 4. Residual (post-FEC) loss demotes immediately, exempt from
  // min_between_changes_ms. If the current rung was on probation, this also
  // books a probation failure and penalizes the rung.
  if (h.residual_loss > 0.0 && idx_ > 0) {
    const int from = idx_;
    const bool was_probation = probation_active_ && idx_ == probation_rung_;
    if (was_probation) {
      ++counters_.probation_fails;
      penalize_rung(from, now_ms);
      probation_active_ = false;
    }
    idx_ = from - 1;
    last_down_ms_ = now_ms;
    last_change_ms_ = now_ms;
    reset_windows();
    mark_transition(now_ms);
    ++counters_.demotes_residual;
    fade_until_ms_ = now_ms + cfg_.fade.hold_ms;
    set_event(now_ms, from, idx_, CtlReason::Residual, u_, snr_now_);
    return true;
  }

  // 5a. enh steady-state measurement and early warning: enh's smaller FEC
  // budget exhausts before base's, so confirmed enh residual/util pressure
  // demotes without waiting for the base layer to degrade. Suspended
  // inside the post-transition blanking window (FEC
  // re-key artifacts read as loss). The probe stream is its own sid and does
  // not disturb this reading any more, so there is nothing else to suspend
  // it for.
  //
  // The measurement is computed once here so BOTH enh checks see the same
  // number, and it is left at the 0 stamped at update() entry whenever enh is
  // not measurable this window: a persisted last-good value would make util_enh()
  // (sideport link.ctl.util_enh) report a frozen stale reading after enh goes quiet.
  const bool enh_live = enh_usable(h) && now_ms >= enh_blank_until_ms_;

  // Continuity gate. The enh util confirm window below is an elapsed-time test
  // against a start stamp, which only means "sustained" while the
  // measurement is unbroken. A stamp that survives a gap measures wall clock
  // instead: one bad window, 800 ms of nothing, one more bad window would
  // read as 800 ms of confirmed pressure and demote on two samples — the
  // very instant demote the confirm window exists to prevent (review
  // finding). Breaking the run on any discontinuity errs toward NOT
  // demoting, which is the right way to be wrong for an early-warning signal
  // on the expendable layer.
  //
  // This check is what covers the gaps the !enh_live branch below cannot see:
  // update() early-returns above on a starved or invalid sample and never
  // reaches this block at all.
  if (now_ms - enh_last_live_ms_ > cfg_.enh_settle_ms) {
    enh_util_start_ms_ = -1.0;
  }

  if (!enh_live) {
    // u_enh_ stays at the 0 stamped at entry, and an unmeasurable window is a
    // discontinuity in its own right: break the run.
    enh_util_start_ms_ = -1.0;
  } else {
    enh_last_live_ms_ = now_ms;
    // A ladder entry whose enh overhead is zero has no enh budget at all; any
    // loss there is infinite utilization rather than a division by zero.
    // With same-rate fixed pairs, enh rides sid 1's own literal
    // overhead_enh, not sid 0's — budget3_for() is gone, this is
    // budget_enh_for() directly.
    const double b_enh = budget_enh_for(idx_);
    u_enh_ = b_enh > 0.0 ? h.enh_pre_fec_loss / b_enh
                   : (h.enh_pre_fec_loss > 0.0 ? 1e9 : 0.0);
    if (now_ms >= blank_store_until_ms_)
      store_.observe_enh(idx_, u_enh_, h.enh_residual_loss > 0.0, now_ms);
  }

  // Same bookkeeping as the base util/probation demotes above, deliberately —
  // only the reason and the counter differ. set_event()'s u argument carries
  // u_enh for enh events.
  auto enh_demote_now = [&](CtlReason reason, uint64_t& counter) {
    const int from = idx_;
    if (probation_active_ && idx_ == probation_rung_) {
      ++counters_.probation_fails;
      penalize_rung(from, now_ms);
      probation_active_ = false;
    }
    idx_ = from - 1;
    last_down_ms_ = now_ms;
    last_change_ms_ = now_ms;
    reset_windows();
    mark_transition(now_ms);
    ++counter;
    fade_until_ms_ = now_ms + cfg_.fade.hold_ms;
    set_event(now_ms, from, idx_, reason, u_enh_, snr_now_);
  };

  // enh residual (post-FEC abandonment) demotes IMMEDIATELY, like base's, and
  // like it is exempt from min_between_changes_ms. It needs no confirm
  // window even though a single abandoned window could look like a
  // normal shed/blip -- a shed window carries no enh traffic at all, so
  // enh_live is false and no enh decision runs. What actually needed the
  // window was transition debris, and attribution removes that from the
  // input outright: the watermark is in symbol-sequence space
  // (sw_decoder.h), exact and permanent, not a settling heuristic. Checked
  // BEFORE the base util block so that when both ripen on the same tick the
  // event reason attributes to enh.
  //
  // Deliberately still lives in block 5a rather than beside the base residual
  // block (block 4) above: this check needs enh_live, computed in the 5a
  // preamble, so hoisting it means hoisting that whole preamble too, and
  // staying here keeps this check's position relative to the 4b fade
  // trigger unchanged from before the branch. Do not "fix" this into 4.
  if (cfg_.enh_demote && enh_live && h.enh_residual_loss > 0.0 && idx_ > 0) {
    enh_demote_now(CtlReason::EnhResidual, counters_.demotes_enh_residual);
    return true;
  }

  // 5. Utilization pressure: immediate demote during probation, otherwise a
  // confirm window that must stay above down_util continuously.
  if (u_ > cfg_.down_util) {
    if (confirm_start_ms_ < 0.0) confirm_start_ms_ = now_ms;

    const bool in_probation = probation_active_ && idx_ == probation_rung_;
    if (in_probation) {
      const int from = idx_;
      ++counters_.probation_fails;
      penalize_rung(from, now_ms);
      probation_active_ = false;
      idx_ = from - 1;
      last_down_ms_ = now_ms;
      last_change_ms_ = now_ms;
      reset_windows();
      mark_transition(now_ms);
      set_event(now_ms, from, idx_, CtlReason::Probation, u_, snr_now_);
      return true;
    }

    if (idx_ > 0 && now_ms - confirm_start_ms_ >= eff_confirm_ms(now_ms) &&
        now_ms - last_change_ms_ >= cfg_.min_between_changes_ms) {
      const int from = idx_;
      idx_ = from - 1;
      last_down_ms_ = now_ms;
      last_change_ms_ = now_ms;
      reset_windows();
      mark_transition(now_ms);
      ++counters_.demotes_util;
      fade_until_ms_ = now_ms + cfg_.fade.hold_ms;
      set_event(now_ms, from, idx_, CtlReason::Util, u_, snr_now_);
      return true;
    }
  } else {
    confirm_start_ms_ = -1.0;
  }

  // 5b. enh utilization pressure, on the same confirm_ms window as base's. Ranked
  // after the base util block (and, like it, uses u_enh_ computed in 5a above) so a
  // tick where both layers are over threshold still attributes to base's own
  // reason; enh leads only on the residual signal in 5a.
  if (cfg_.enh_demote && enh_live) {
    if (u_enh_ > enh_util_threshold()) {
      if (enh_util_start_ms_ < 0.0) enh_util_start_ms_ = now_ms;
      if (idx_ > 0 &&
          now_ms - enh_util_start_ms_ >= eff_enh_util_confirm_ms(now_ms) &&
          now_ms - last_change_ms_ >= cfg_.min_between_changes_ms) {
        enh_demote_now(CtlReason::EnhUtil, counters_.demotes_enh_util);
        return true;
      }
    } else {
      enh_util_start_ms_ = -1.0;
    }
  }

  // 6. Clean margin: accrue a clean window and promote once it has been
  // sustained long enough, clear of a recent downgrade and the min-between
  // gate, with a next rung that exists and isn't penalized.
  if (u_ < cfg_.up_util) {
    if (clean_start_ms_ < 0.0) clean_start_ms_ = now_ms;

    const std::size_t next = static_cast<std::size_t>(idx_) + 1;
    if (next < cfg_.ladder.size() &&
        now_ms - clean_start_ms_ >= cfg_.clean_ms &&
        now_ms - last_down_ms_ >= cfg_.hold_after_down_ms &&
        now_ms - last_change_ms_ >= cfg_.min_between_changes_ms &&
        !is_penalized(static_cast<int>(next), now_ms)) {
      // Probe gate: with a probe commanded, only a
      // clean streak of probe.clean_bodies may commit; Lossy AND NoInfo hold —
      // a commanded-but-absent probe is exactly the blind promote the
      // stream exists to prevent. No penalty: nothing was tried.
      //
      // probe_holds counts Lossy/NoInfo hold EPISODES only. A
      // Clean-but-short streak is "wait, it's working, just not long
      // enough yet" -- a fundamentally different reason to not promote --
      // so it returns false without touching probe_hold_active_ or the
      // counter.
      const ProbeGate g = probe_gate(now_ms);
      CtlReason reason = CtlReason::Promote;
      if (g.state != ProbeGateState::Off) {
        if (g.state == ProbeGateState::Clean &&
            g.streak_bodies >= static_cast<uint64_t>(cfg_.probe.clean_bodies)) {
          reason = CtlReason::PromoteProbed;
        } else if (g.state == ProbeGateState::Clean) {
          return false;  // clean but streak too short: not a hold
        } else {
          if (!probe_hold_active_) { probe_hold_active_ = true; ++counters_.probe_holds; }
          return false;
        }
      }
      const int from = idx_;
      idx_ = static_cast<int>(next);
      last_change_ms_ = now_ms;
      reset_windows();
      probation_active_ = true;
      probation_rung_ = idx_;
      probation_until_ms_ = now_ms + cfg_.probation_ms;
      mark_transition(now_ms);
      ++counters_.promotes;
      if (reason == CtlReason::PromoteProbed) ++counters_.promotes_probed;
      set_event(now_ms, from, idx_, reason, u_, snr_now_);
      return true;
    }
  } else {
    clean_start_ms_ = -1.0;
    probe_hold_active_ = false;
  }

  return false;
}

bool LadderController::on_tick(double now_ms) {
  check_probation_survival(now_ms);

  if (now_ms - last_feedback_ms_ > cfg_.feedback_timeout_ms && idx_ > 0) {
    const int from = idx_;
    idx_ = 0;
    last_down_ms_ = now_ms;
    last_change_ms_ = now_ms;
    probation_active_ = false;
    reset_windows();
    mark_transition(now_ms);
    ++counters_.timeout_drops;
    set_event(now_ms, from, 0, CtlReason::Timeout, 0.0, snr_now_);
    return true;
  }
  return false;
}

void LadderController::restore(int rung, double now_ms) {
  reenter_(rung, now_ms, CtlReason::HopRestore);
}

void LadderController::swap_restore(int rung, double now_ms, double last_feedback_ms) {
  last_feedback_ms_ = last_feedback_ms;
  reenter_(rung, now_ms, CtlReason::LadderSwap);
}

void LadderController::unpin_restore(int rung, double now_ms) {
  last_feedback_ms_ = now_ms;
  reenter_(rung, now_ms, CtlReason::Unpin);
}

void LadderController::reenter_(int rung, double now_ms, CtlReason why) {
  rung = std::clamp(rung, 0, static_cast<int>(cfg_.ladder.size()) - 1);
  const int from = idx_;
  idx_ = rung;
  last_change_ms_ = now_ms;
  probation_active_ = false;
  probation_until_ms_ = -1e18;
  probation_rung_ = -1;
  reset_windows();
  mark_transition(now_ms);
  set_event(now_ms, from, rung, why, u_, snr_now_);
}

void LadderController::blank_store(double until_ms) {
  blank_store_until_ms_ = std::max(blank_store_until_ms_, until_ms);
}

}  // namespace maburgs

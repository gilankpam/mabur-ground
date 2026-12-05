// Record on arm: mirrors gs/player/src/arm_record.{h,cpp} and menu_tree.cpp
// so Quest DVR automation matches maburplay.

export const ARM_STATE = Object.freeze({
  UNKNOWN: 'unknown',
  DISARMED: 'disarmed',
  ARMED: 'armed',
});

export const ARM_ACTION = Object.freeze({
  NONE: 'none',
  START: 'start',
  STOP: 'stop',
});

export const DISARM_STOP_CHOICES = Object.freeze([0, 5, 10, 30]);
export const DEFAULT_DISARM_STOP_S = 5;

export function normalizeDisarmStopS(v) {
  if (v === null || v === undefined || v === '') return DEFAULT_DISARM_STOP_S;
  const n = typeof v === 'number' ? v : (/^-?\d+$/.test(String(v).trim()) ? Number(String(v).trim()) : NaN);
  if (!Number.isInteger(n) || n < 0 || n > 300) return DEFAULT_DISARM_STOP_S;
  return n;
}

export function armStateFromCore(core) {
  if (core?.drone_armed === true) return ARM_STATE.ARMED;
  if (core?.drone_armed === false) return ARM_STATE.DISARMED;
  return ARM_STATE.UNKNOWN;
}

export function armStateMissingWarning({ recordOnArm, live, core }) {
  return (
    Boolean(recordOnArm) &&
    Boolean(live) &&
    core != null &&
    core.drone_armed == null &&
    (core.drone_lp != null || core.drone_state != null)
  );
}

export class ArmRecord {
  #last = ARM_STATE.UNKNOWN;
  #stopPending = false;
  #stopAtMs = 0;

  step(enabled, stopDelayS, state, recOn, nowMs) {
    if (!enabled) {
      this.#last = ARM_STATE.UNKNOWN;
      this.#stopPending = false;
      return ARM_ACTION.NONE;
    }
    if (state === ARM_STATE.UNKNOWN) return ARM_ACTION.NONE;
    const was = this.#last;
    this.#last = state;
    if (state === ARM_STATE.ARMED) {
      if (was === ARM_STATE.ARMED) return ARM_ACTION.NONE;
      this.#stopPending = false;
      return recOn ? ARM_ACTION.NONE : ARM_ACTION.START;
    }
    // Disarmed.
    if (was === ARM_STATE.ARMED) {
      this.#stopPending = true;
      const delayS = Number.isFinite(Number(stopDelayS)) ? Math.max(0, Number(stopDelayS)) : 0;
      this.#stopAtMs = nowMs + delayS * 1000;
    }
    if (!this.#stopPending || nowMs < this.#stopAtMs) return ARM_ACTION.NONE;
    this.#stopPending = false;
    return recOn ? ARM_ACTION.STOP : ARM_ACTION.NONE;
  }

  onManual() {
    this.#stopPending = false;
  }

  get stopPending() {
    return this.#stopPending;
  }
}

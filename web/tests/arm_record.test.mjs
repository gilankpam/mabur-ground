import test from 'node:test';
import assert from 'node:assert/strict';
import {
  ARM_ACTION,
  ARM_STATE,
  ArmRecord,
  DEFAULT_DISARM_STOP_S,
  DISARM_STOP_CHOICES,
  armStateFromCore,
  armStateMissingWarning,
  normalizeDisarmStopS,
} from '../ui/src/lib/arm_record.mjs';

const A = ARM_ACTION;
const S = ARM_STATE;

test('disabled_never_acts', () => {
  const r = new ArmRecord();
  assert.equal(r.step(false, 5, S.ARMED, false, 0), A.NONE);
  assert.equal(r.step(false, 5, S.DISARMED, true, 100), A.NONE);
  assert.equal(r.step(false, 5, S.ARMED, false, 200), A.NONE);
});

test('first_known_armed_starts', () => {
  const r = new ArmRecord();
  assert.equal(r.step(true, 5, S.UNKNOWN, false, 0), A.NONE);
  assert.equal(r.step(true, 5, S.ARMED, false, 100), A.START);
  assert.equal(r.step(true, 5, S.ARMED, true, 200), A.NONE);
});

test('first_known_disarmed_does_nothing', () => {
  const r = new ArmRecord();
  assert.equal(r.step(true, 5, S.DISARMED, false, 0), A.NONE);
  assert.equal(r.stopPending, false);
  assert.equal(r.step(true, 5, S.DISARMED, false, 60_000), A.NONE);
});

test('disarm_stops_after_delay', () => {
  const r = new ArmRecord();
  assert.equal(r.step(true, 5, S.ARMED, false, 0), A.START);
  assert.equal(r.step(true, 5, S.DISARMED, true, 10_000), A.NONE);
  assert.equal(r.stopPending, true);
  assert.equal(r.step(true, 5, S.DISARMED, true, 14_999), A.NONE);
  assert.equal(r.step(true, 5, S.DISARMED, true, 15_000), A.STOP);
  assert.equal(r.stopPending, false);
  assert.equal(r.step(true, 5, S.DISARMED, false, 16_000), A.NONE);
});

test('zero_delay_stops_on_the_edge', () => {
  const r = new ArmRecord();
  assert.equal(r.step(true, 0, S.ARMED, false, 0), A.START);
  assert.equal(r.step(true, 0, S.DISARMED, true, 1_000), A.STOP);
});

test('rearm_within_delay_keeps_one_recording', () => {
  const r = new ArmRecord();
  assert.equal(r.step(true, 5, S.ARMED, false, 0), A.START);
  assert.equal(r.step(true, 5, S.DISARMED, true, 10_000), A.NONE);
  assert.equal(r.step(true, 5, S.ARMED, true, 12_000), A.NONE);
  assert.equal(r.stopPending, false);
  assert.equal(r.step(true, 5, S.ARMED, true, 20_000), A.NONE);
});

test('unknown_changes_nothing', () => {
  const r = new ArmRecord();
  assert.equal(r.step(true, 5, S.ARMED, false, 0), A.START);
  for (let t = 0; t <= 600_000; t += 1_000) {
    assert.equal(r.step(true, 5, S.UNKNOWN, true, t), A.NONE);
  }
  assert.equal(r.step(true, 5, S.ARMED, true, 601_000), A.NONE);
  assert.equal(r.step(true, 5, S.DISARMED, true, 700_000), A.NONE);
  assert.equal(r.step(true, 5, S.UNKNOWN, true, 710_000), A.NONE);
  assert.equal(r.step(true, 5, S.DISARMED, true, 711_000), A.STOP);
});

test('manual_stop_while_armed_is_respected', () => {
  const r = new ArmRecord();
  assert.equal(r.step(true, 5, S.ARMED, false, 0), A.START);
  for (let t = 1_000; t <= 60_000; t += 1_000) {
    assert.equal(r.step(true, 5, S.ARMED, false, t), A.NONE);
  }
});

test('manual_press_cancels_pending_stop', () => {
  const r = new ArmRecord();
  assert.equal(r.step(true, 5, S.ARMED, false, 0), A.START);
  assert.equal(r.step(true, 5, S.DISARMED, true, 10_000), A.NONE);
  r.onManual();
  assert.equal(r.stopPending, false);
  assert.equal(r.step(true, 5, S.DISARMED, true, 20_000), A.NONE);
});

test('enabling_while_armed_starts', () => {
  const r = new ArmRecord();
  assert.equal(r.step(false, 5, S.ARMED, false, 0), A.NONE);
  assert.equal(r.step(true, 5, S.ARMED, false, 100), A.START);
});

test('disabling_drops_a_pending_stop', () => {
  const r = new ArmRecord();
  assert.equal(r.step(true, 5, S.ARMED, false, 0), A.START);
  assert.equal(r.step(true, 5, S.DISARMED, true, 1_000), A.NONE);
  assert.equal(r.step(false, 5, S.DISARMED, true, 2_000), A.NONE);
  assert.equal(r.stopPending, false);
  assert.equal(r.step(true, 5, S.DISARMED, true, 10_000), A.NONE);
});

test('no_start_when_already_recording', () => {
  const r = new ArmRecord();
  assert.equal(r.step(true, 5, S.ARMED, true, 0), A.NONE);
});

test('normalizeDisarmStopS and helper functions match SBC bounds', () => {
  assert.deepEqual(DISARM_STOP_CHOICES, [0, 5, 10, 30]);
  assert.equal(DEFAULT_DISARM_STOP_S, 5);
  assert.equal(normalizeDisarmStopS(0), 0);
  assert.equal(normalizeDisarmStopS('10'), 10);
  assert.equal(normalizeDisarmStopS(300), 300);
  assert.equal(normalizeDisarmStopS(-1), 5);
  assert.equal(normalizeDisarmStopS(301), 5);
  assert.equal(normalizeDisarmStopS('abc'), 5);
  assert.equal(normalizeDisarmStopS(null), 5);

  assert.equal(armStateFromCore(null), S.UNKNOWN);
  assert.equal(armStateFromCore({ drone_armed: null }), S.UNKNOWN);
  assert.equal(armStateFromCore({ drone_armed: false }), S.DISARMED);
  assert.equal(armStateFromCore({ drone_armed: true }), S.ARMED);

  assert.equal(armStateMissingWarning({ recordOnArm: false, live: true, core: { drone_state: 1, drone_armed: null } }), false);
  assert.equal(armStateMissingWarning({ recordOnArm: true, live: false, core: { drone_state: 1, drone_armed: null } }), false);
  assert.equal(armStateMissingWarning({ recordOnArm: true, live: true, core: null }), false);
  assert.equal(armStateMissingWarning({ recordOnArm: true, live: true, core: { drone_state: null, drone_lp: null, drone_armed: null } }), false);
  assert.equal(armStateMissingWarning({ recordOnArm: true, live: true, core: { drone_state: 1, drone_armed: null } }), true);
  assert.equal(armStateMissingWarning({ recordOnArm: true, live: true, core: { drone_lp: false, drone_armed: false } }), false);
});

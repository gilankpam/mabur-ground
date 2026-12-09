import { test } from 'node:test';
import assert from 'node:assert/strict';
import {
  isQuestHost,
  defaultQuestState,
  clampScreenWidth,
  clampGogglesFov,
  createQuestController,
} from '../ui/src/lib/quest_bridge.js';
import {
  defaultCalState,
  canStartCal,
  formatEff,
  formatCalReport,
} from '../ui/src/lib/cal_view.mjs';
import {
  defaultOtaState,
  defaultOtaCheck,
  defaultOtaDownload,
  compareSemver,
  canCheckOta,
  otaProgressInfo,
} from '../ui/src/lib/ota_view.mjs';

test('isQuestHost detects MaburQuest global or ?quest=1 query param', () => {
  assert.equal(isQuestHost({}), false);
  assert.equal(isQuestHost({ MaburQuest: {} }), true);
  assert.equal(isQuestHost({ location: { search: '?quest=1' } }), true);
  assert.equal(isQuestHost({ location: { search: '?mode=gs' } }), false);
});

test('clampScreenWidth and clampGogglesFov bound values cleanly', () => {
  assert.equal(clampScreenWidth(0.1), 0.7);
  assert.equal(clampScreenWidth(10), 3.6);
  assert.equal(clampScreenWidth(1.924), 1.92);
  assert.equal(clampScreenWidth('bad'), defaultQuestState().screenWidthM);

  assert.equal(clampGogglesFov(10), 35);
  assert.equal(clampGogglesFov(140), 95);
  assert.equal(clampGogglesFov(62.4), 62);
  assert.equal(clampGogglesFov(undefined), defaultQuestState().gogglesFovDeg);
});

test('createQuestController forwards commands to native host and dispatches callbacks', () => {
  const calls = [];
  const host = {
    connect: (...a) => calls.push(['connect', ...a]),
    disconnect: () => calls.push(['disconnect']),
    setRec: (on) => calls.push(['setRec', on]),
    setLocalRec: (name) => calls.push(['setLocalRec', name]),
    setBurnDvr: (name) => calls.push(['setBurnDvr', name]),
    setQuestRec: (on) => calls.push(['setQuestRec', on]),
    paramSet: (id, text) => calls.push(['paramSet', id, text]),
    paramRefresh: () => calls.push(['paramRefresh']),
    calStart: (tokensCsv) => calls.push(['calStart', tokensCsv]),
    calAbort: () => calls.push(['calAbort']),
    otaCheck: (ch, board, ver) => calls.push(['otaCheck', ch, board, ver]),
    otaStart: (url, shaUrl, ver) => calls.push(['otaStart', url, shaUrl, ver]),
    otaCancel: () => calls.push(['otaCancel']),
    otaRefreshIdent: () => calls.push(['otaRefreshIdent']),
    setColortrans: (on) => calls.push(['setColortrans', on]),
    setOsdFont: (id) => calls.push(['setOsdFont', id]),
    setPhaseLock: (on) => calls.push(['setPhaseLock', on]),
    setFpvGoggles: (on) => calls.push(['setFpvGoggles', on]),
    recenterWindows: () => calls.push(['recenterWindows']),
    setScreenWidth: (m) => calls.push(['setScreenWidth', m]),
    setGogglesFov: (d) => calls.push(['setGogglesFov', d]),
    setGogglesSettingsVisible: (v) => calls.push(['setGogglesSettingsVisible', v]),
    setHandTracking: (on) => calls.push(['setHandTracking', on]),
    setDisableHandsWhenArmed: (on) => calls.push(['setDisableHandsWhenArmed', on]),
    setLinkStatsOnFpv: (on) => calls.push(['setLinkStatsOnFpv', on]),
    setLinkStatsFloating: (on) => calls.push(['setLinkStatsFloating', on]),
    requestState: () => calls.push(['requestState']),
    listRecordings: () => JSON.stringify({ available: true, items: [{ name: 'a.mp4', size: 123 }] }),
  };

  const events = [];
  const ctl = createQuestController(host, {
    onSessionState: (s) => events.push(['session', s]),
    onStats: (raw, s) => events.push(['stats', raw, s]),
    onParams: (p) => events.push(['params', p]),
    onCalState: (c) => events.push(['cal', c]),
    onOtaState: (o) => events.push(['ota', o]),
    onOtaCheck: (c) => events.push(['otaCheck', c]),
    onOtaDownload: (d) => events.push(['otaDl', d]),
    onChannel: (ch) => events.push(['channel', ch]),
    onRecClosed: (name, bytes, err) => events.push(['recClosed', name, bytes, err]),
    onQuestState: (q) => events.push(['quest', q]),
    onRecordings: (r) => events.push(['recordings', r]),
  });

  assert.equal(ctl.native, true);
  ctl.connect({ mode: 'gs', ch: 40, w: 40, overlayToml: '[radio]\n', relay: '' });
  ctl.setFpvGoggles(true);
  ctl.setScreenWidth(5.0);
  ctl.setGogglesFov(20);
  ctl.setHandTracking(false);
  ctl.setDisableHandsWhenArmed(false);
  ctl.setLinkStatsOnFpv(false);
  ctl.setLinkStatsFloating(true);
  ctl.setColortrans(false);
  ctl.setOsdFont('paddy_green');
  ctl.setPhaseLock(true);
  ctl.paramSet('VENC_MODE', '90@1920x1080/binned');
  ctl.calStart(['power20', 'cap20']);
  ctl.calStart();
  ctl.calAbort();
  ctl.otaCheck('stable', 'ssc338q_fpv_emax-wyvern-link-alpha', 'v0.2.1');
  ctl.otaStart('https://example.invalid/maburd', 'https://example.invalid/maburd.sha256', 'v0.3.0');
  ctl.otaCancel();
  ctl.otaRefreshIdent();
  ctl.setBurnDvr('mabur-1.mp4');
  ctl.setBurnDvr(null);
  ctl.setQuestRec(true);
  ctl.setQuestRec(false);
  const recs = ctl.listRecordings();
  assert.equal(recs.items.length, 1);

  assert.deepEqual(calls, [
    ['connect', 'gs', 40, 40, '[radio]\n', ''],
    ['setFpvGoggles', true],
    ['setScreenWidth', 3.6],
    ['setGogglesFov', 35],
    ['setHandTracking', false],
    ['setDisableHandsWhenArmed', false],
    ['setLinkStatsOnFpv', false],
    ['setLinkStatsFloating', true],
    ['setColortrans', false],
    ['setOsdFont', 'paddy_green'],
    ['setPhaseLock', true],
    ['paramSet', 'VENC_MODE', '90@1920x1080/binned'],
    ['calStart', 'power20,cap20'],
    ['calStart', ''],
    ['calAbort'],
    ['otaCheck', 'stable', 'ssc338q_fpv_emax-wyvern-link-alpha', 'v0.2.1'],
    ['otaStart', 'https://example.invalid/maburd', 'https://example.invalid/maburd.sha256', 'v0.3.0'],
    ['otaCancel'],
    ['otaRefreshIdent'],
    ['setBurnDvr', 'mabur-1.mp4'],
    ['setBurnDvr', ''],
    ['setQuestRec', true],
    ['setQuestRec', false],
  ]);

  ctl.handlers.onSessionState(JSON.stringify({ state: 'live', mode: 'gs', ch: 40, w: 40 }));
  ctl.handlers.onStats(JSON.stringify({ mcs: 3, channel: 40 }));
  ctl.handlers.onCalState(JSON.stringify({ state: 'sweep', sweepIdx: 1, sweepCount: 2 }));
  ctl.handlers.onOtaState(JSON.stringify({ state: 'running', phase: 'send', sent: 100, total: 200 }));
  ctl.handlers.onOtaCheck(JSON.stringify({ checking: false, channel: 'stable', release: { version: 'v0.3.0' } }));
  ctl.handlers.onOtaDownload(JSON.stringify({ state: 'downloading', done: 50, total: 100 }));
  ctl.handlers.onChannel('64');
  ctl.handlers.onQuestState(JSON.stringify({ fpvGoggles: true, passthrough: false }));
  ctl.handlers.onRecClosed('flight.mp4', 4096, 0);

  assert.deepEqual(events, [
    ['recordings', { available: true, items: [{ name: 'a.mp4', size: 123 }] }],
    ['session', { state: 'live', mode: 'gs', ch: 40, w: 40 }],
    ['stats', '{"mcs":3,"channel":40}', { mcs: 3, channel: 40 }],
    ['cal', { state: 'sweep', sweepIdx: 1, sweepCount: 2 }],
    ['ota', { state: 'running', phase: 'send', sent: 100, total: 200 }],
    ['otaCheck', { checking: false, channel: 'stable', release: { version: 'v0.3.0' } }],
    ['otaDl', { state: 'downloading', done: 50, total: 100 }],
    ['channel', 64],
    ['quest', { fpvGoggles: true, passthrough: false }],
    ['recClosed', 'flight.mp4', 4096, 0],
  ]);
});

test('createQuestController works gracefully in browser preview without native host', () => {
  const events = [];
  const ctl = createQuestController(null, {
    onSessionState: (s) => events.push(['session', s]),
    onQuestState: (q) => events.push(['quest', q]),
  });
  assert.equal(ctl.native, false);
  assert.equal(defaultQuestState().handTrackingEnabled, true);
  assert.equal(defaultQuestState().disableHandsWhenArmed, true);
  assert.equal(defaultQuestState().droneArmed, false);
  assert.equal(defaultQuestState().linkStatsOnFpv, true);
  assert.equal(defaultQuestState().linkStatsFloating, false);
  assert.equal(defaultQuestState().dvrBurnOsd, true);
  assert.equal(defaultQuestState().recordOnArm, false);
  assert.equal(defaultQuestState().disarmStopS, 5);
  assert.equal(defaultQuestState().burnDvr, false);
  assert.equal(defaultQuestState().questRec, false);
  ctl.setFpvGoggles(true);
  ctl.setScreenWidth(2.4);
  ctl.setHandTracking(false);
  ctl.setDisableHandsWhenArmed(false);
  ctl.setLinkStatsFloating(true);
  ctl.setLinkStatsOnFpv(true);
  ctl.setBurnDvr('mabur-preview.mp4');
  ctl.setQuestRec(true);
  ctl.connect({ mode: 'spotter', ch: 40, w: 20, overlayToml: '', relay: '' });
  assert.equal(events[0][1].fpvGoggles, true);
  assert.equal(events[1][1].screenWidthM, 2.4);
  assert.equal(events[2][1].handTrackingEnabled, false);
  assert.equal(events[3][1].disableHandsWhenArmed, false);
  assert.deepEqual(events[4][1], { linkStatsFloating: true, linkStatsOnFpv: false });
  assert.deepEqual(events[5][1], { linkStatsOnFpv: true, linkStatsFloating: false });
  assert.equal(events[6][1].burnDvr, true);
  assert.equal(events[6][1].burnDvrName, 'mabur-preview.mp4');
  assert.equal(events[7][1].questRec, true);
  assert.equal(events[8][1].state, 'error');
});

test('cal_view helpers validate readiness and format reports', () => {
  const base = defaultCalState();
  assert.equal(canStartCal(base).ok, false);
  assert.equal(
    canStartCal({ ...base, connected: true, mode: 'gs', linked: true, capable: false }).ok,
    false,
  );
  assert.equal(
    canStartCal({ ...base, connected: true, mode: 'gs', linked: true, capable: true }).ok,
    true,
  );
  assert.equal(formatEff(0.73), '.73');
  assert.equal(formatEff(1.0), '1.00');
  assert.equal(formatEff(null), '-');

  const rep = formatCalReport({
    ...base,
    state: 'done',
    channel: 149,
    pickNote: 'auto ch 149',
    marginDb: 1.0,
    skipped: [{ token: 'power40@149', reason: 'held' }],
    results: [
      {
        bw: 20,
        haveWalls: true,
        wallChannel: 149,
        anchor: 44,
        floorEvmDb: -21.5,
        haveEff: true,
        effUnknown: false,
        applied: true,
        applyReason: 'ok',
        rates: [{ rate: 0, wall: 12, park: 8, eff: 0.72, flags: [] }],
      },
    ],
    logs: ['calibration done'],
  });
  assert.match(rep, /=== 20 MHz \(applied: ok\) \[ch=149 anchor=44 floor=-21\.5dB\] ===/);
  assert.match(rep, /mcs0\s+12\s+8\s+\.72/);
  assert.match(rep, /skipped: power40@149\(held\)/);
  assert.match(rep, /calibration done/);
});

test('ota_view helpers compare versions, gate checks, and summarize progress', () => {
  assert.equal(compareSemver('v0.2.1', 'v0.3.0'), 'newer');
  assert.equal(compareSemver('v0.3.0', 'v0.3.0'), 'same');
  assert.equal(compareSemver('v0.3.1', 'v0.3.0'), 'older');
  assert.equal(compareSemver('snapshot-abc', 'v0.3.0'), 'different');

  const ota = defaultOtaState();
  const dl = defaultOtaDownload();
  assert.equal(defaultOtaCheck().channel, 'stable');
  assert.equal(canCheckOta(ota).ok, false);
  assert.equal(
    canCheckOta({
      ...ota,
      connected: true,
      mode: 'gs',
      versionMismatch: true,
      ident: { version: 'v0.2.1', board: 'emax', chip: '8812eu' },
    }).ok,
    true,
  );

  const dlProg = otaProgressInfo(ota, { ...dl, state: 'downloading', done: 512 * 1024, total: 1024 * 1024 });
  assert.equal(dlProg.active, true);
  assert.equal(dlProg.pct, 50);
  assert.equal(dlProg.canCancel, true);

  const sendProg = otaProgressInfo({ ...ota, state: 'running', phase: 'send', sent: 500, total: 1000, canCancel: true }, dl);
  assert.equal(sendProg.active, true);
  assert.equal(sendProg.pct, 50);
  assert.equal(sendProg.canCancel, true);

  const trialProg = otaProgressInfo({ ...ota, state: 'running', phase: 'trial', trialS: 25, canCancel: false }, dl);
  assert.equal(trialProg.active, true);
  assert.equal(trialProg.canCancel, false);
  assert.match(trialProg.label, /25s left/);

  const startingProg = otaProgressInfo(ota, { ...dl, state: 'starting', done: 1024, total: 1024 });
  assert.equal(startingProg.active, true);
  assert.equal(startingProg.phase, 'starting');

  const runningOverStarting = otaProgressInfo(
    { ...ota, state: 'running', phase: 'open', canCancel: true },
    { ...dl, state: 'starting', done: 1024, total: 1024 },
  );
  assert.equal(runningOverStarting.active, true);
  assert.equal(runningOverStarting.phase, 'open');
});

test('a sideport line from the native engine reaches onStats in the shape the page flattens', async () => {
  const { flatten } = await import('../ui/src/lib/view.js');
  const line = {
    t_ms: 1000, mode: 'gs',
    link: { state: 'session', channel: 144, op: { mcs: 5, bw: 40 }, ctl: { rung: { idx: 4 } } },
    drone: { state: 'linked', tlm_age_ms: 200, low_power: false, armed: true },
    cards: [{ id: 0, frames: 10 }, { id: 1, frames: 5 }],
    peer_acked: true, lrec_state: 0,
    quest_video: { page: { fps: 60 } },
  };
  const got = [];
  const ctl = createQuestController({}, { onStats: (raw, s) => got.push([raw, s]) });
  ctl.handlers.onStats(JSON.stringify(line));
  assert.equal(got.length, 1);
  const f = flatten(got[0][1]);
  assert.equal(f.mcs, line.link.op.mcs);
  assert.equal(f.channel, 144);
  assert.equal(f.session, true);
  assert.equal(f.drone_armed, true);
  assert.equal(f.bodies, 15);
  assert.deepEqual(f, flatten(line));
});

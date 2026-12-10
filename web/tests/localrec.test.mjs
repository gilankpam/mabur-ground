import test from 'node:test';
import assert from 'node:assert/strict';
import {
  effectiveTarget, targetCovers, recFileName, localView, combinedRec, headroomWarning,
  formatBytes, listRecordings, downloadRecording, deleteRecording,
  sessionRec, LocalRecRate, vtxRecReady, localRecReady, recGate, recTitle,
} from '../ui/src/lib/localrec.js';

test('spotter always records locally, whatever the saved target', () => {
  assert.equal(effectiveTarget('vtx', 'spotter'), 'web');
  assert.equal(effectiveTarget('both', 'spotter'), 'web');
  assert.equal(effectiveTarget('both', 'gs'), 'both');
  assert.equal(effectiveTarget('bogus', 'gs'), 'web');
  assert.deepEqual(targetCovers('both'), { web: true, vtx: true });
  assert.deepEqual(targetCovers('vtx'), { web: false, vtx: true });
  assert.deepEqual(targetCovers('web'), { web: true, vtx: false });
});

test('file name from the local clock, suffixed on collision', () => {
  const d = new Date(2026, 8, 28, 7, 5, 9);   // local time, month 0-based
  assert.equal(recFileName(d, []), 'mabur-20260928-070509.mp4');
  assert.equal(recFileName(d, ['mabur-20260928-070509.mp4']), 'mabur-20260928-070509-2.mp4');
  assert.equal(recFileName(d, ['mabur-20260928-070509.mp4', 'mabur-20260928-070509-2.mp4']),
    'mabur-20260928-070509-3.mp4');
  assert.match(recFileName(d, []), /^[A-Za-z0-9.-]+$/);   // core writes it into JSON unescaped
});

test('a roll file never blocks or gets reused as a new recording name', () => {
  // mabur-20261030-101500-r1.mp4 is 101500's OWN roll, not a prior
  // recording's name: the base being taken still bumps to -2, not -r1.
  assert.equal(
    recFileName(new Date(2026, 9, 30, 10, 15, 0),
      ['mabur-20261030-101500.mp4', 'mabur-20261030-101500-r1.mp4']),
    'mabur-20261030-101500-2.mp4');
});

test('local view from core stats', () => {
  assert.deepEqual(localView(null), { state: 'unknown', err: null, bytes: 0 });
  assert.deepEqual(localView({ lrec_state: 0, lrec_err: 0, lrec_bytes: 0 }), { state: 'off', err: null, bytes: 0 });
  assert.equal(localView({ lrec_state: 1, lrec_err: 0, lrec_bytes: 0 }).state, 'waiting');
  assert.deepEqual(localView({ lrec_state: 2, lrec_err: 0, lrec_bytes: 5 }), { state: 'recording', err: null, bytes: 5 });
  const e = localView({ lrec_state: 3, lrec_err: 2, lrec_bytes: 9 });
  assert.equal(e.state, 'error');
  assert.equal(e.err, 'Local recording: storage full or write failed');
  assert.equal(localView({ lrec_state: 3, lrec_err: 3 }).err, 'Local recording: browser storage unavailable');
});

test('combined indicator', () => {
  const off = { state: 'off', err: null }, rec = { state: 'recording', err: null };
  const lOff = { state: 'off', err: null, bytes: 0 }, lWait = { state: 'waiting', err: null, bytes: 0 };
  const lRec = { state: 'recording', err: null, bytes: 1 };
  const lErr = { state: 'error', err: 'Local recording: cannot create file', bytes: 0 };
  // web target: VTX state ignored (a maburgs-started VTX rec is not "ours")
  assert.equal(combinedRec({ target: 'web', vtx: rec, local: lOff }).state, 'off');
  assert.equal(combinedRec({ target: 'web', vtx: off, local: lWait }).state, 'waiting');
  assert.equal(combinedRec({ target: 'web', vtx: off, local: lRec }).state, 'recording');
  // stop before sync: waiting -> off, no error
  assert.deepEqual(combinedRec({ target: 'web', vtx: off, local: lOff }), { state: 'off', err: null });
  // vtx target: local ignored
  assert.equal(combinedRec({ target: 'vtx', vtx: rec, local: lErr }).state, 'recording');
  // both: first confirmation wins; any error shows
  assert.equal(combinedRec({ target: 'both', vtx: off, local: lRec }).state, 'recording');
  assert.equal(combinedRec({ target: 'both', vtx: rec, local: lWait }).state, 'recording');
  assert.deepEqual(combinedRec({ target: 'both', vtx: rec, local: lErr }),
    { state: 'error', err: 'Local recording: cannot create file' });
  assert.equal(combinedRec({ target: 'both', vtx: { state: 'error', err: 'SD card full' }, local: lRec }).err,
    'VTX: SD card full');
});

test('headroom warning below 1 GiB free', () => {
  const G = 1024 * 1024 * 1024;
  assert.equal(headroomWarning(null), null);
  assert.equal(headroomWarning({ quota: 10 * G, usage: 1 * G }), null);
  assert.equal(headroomWarning({ quota: G + 500 * 1024 * 1024, usage: G }), 'Low browser storage: ~500 MB free');
  assert.equal(formatBytes(0), '0 B');
  assert.equal(formatBytes(1536), '1.5 KB');
  assert.equal(formatBytes(3 * 1024 * 1024 * 1024), '3.00 GB');
});

// Minimal OPFS directory-handle fake.
function fakeRoot(files) {
  const map = new Map(Object.entries(files));
  return {
    removed: [],
    async *entries() { for (const [n, f] of map) yield [n, { kind: 'file', getFile: async () => f }]; },
    async getFileHandle(n) { if (!map.has(n)) throw new Error('NotFoundError'); return { getFile: async () => map.get(n) }; },
    async removeEntry(n) { map.delete(n); this.removed.push(n); },
  };
}

test('recordings list: mp4 only, newest first', async () => {
  const root = fakeRoot({
    'mabur-a.mp4': { size: 10, lastModified: 1 },
    'mabur-b.mp4': { size: 20, lastModified: 3 },
    '.probe': { size: 1, lastModified: 9 },
  });
  assert.deepEqual(await listRecordings(root), [
    { name: 'mabur-b.mp4', size: 20, lastModified: 3 },
    { name: 'mabur-a.mp4', size: 10, lastModified: 1 },
  ]);
});

test('download clicks an object-URL anchor; delete removes the entry', async () => {
  const file = { size: 1, lastModified: 1 };
  const root = fakeRoot({ 'x.mp4': file });
  const clicked = [];
  const doc = { createElement: () => ({ click() { clicked.push({ href: this.href, download: this.download }); } }) };
  const origC = URL.createObjectURL, origR = URL.revokeObjectURL;
  URL.createObjectURL = (f) => { assert.equal(f, file); return 'blob:x'; };
  URL.revokeObjectURL = () => {};
  try {
    await downloadRecording(root, 'x.mp4', doc, (fn) => fn());
  } finally { URL.createObjectURL = origC; URL.revokeObjectURL = origR; }
  assert.deepEqual(clicked, [{ href: 'blob:x', download: 'x.mp4' }]);
  await deleteRecording(root, 'x.mp4');
  assert.deepEqual(root.removed, ['x.mp4']);
});

test('sessionRec: unknown while not live, else the target\'s combined recorders', () => {
  const core = { lrec_state: 2, lrec_bytes: 10, drone: { rec: { state: 0 } } };
  assert.deepEqual(sessionRec(false, 'both', core), { local: { state: 'unknown', err: null, bytes: 0 },
    rec: { state: 'unknown', err: null } });
  const r = sessionRec(true, 'both', core);
  assert.equal(r.rec.state, 'recording');
  assert.equal(r.local.bytes, 10);
  assert.equal(sessionRec(true, 'vtx', core).rec.state, 'off');
});

test('LocalRecRate: rate from byte changes, held between them, null after the session', () => {
  const r = new LocalRecRate();
  const lv = (state, bytes) => ({ state, err: null, bytes });
  assert.equal(r.update(true, lv('waiting', 0), 0).rateBps, 0);
  assert.equal(r.update(true, lv('recording', 1000), 1000).rateBps, 0);   // first change: no prior stamp
  const a = r.update(true, lv('recording', 3000), 2000);
  assert.equal(a.rateBps, 2000);
  assert.equal(r.update(true, lv('recording', 3000), 2200), a);            // unchanged: same object
  assert.equal(r.update(true, lv('off', 3000), 2400).rateBps, 2000);       // state change keeps the rate
  assert.equal(r.update(false, lv('unknown', 3000), 2600), null);
});

test('record readiness and the button gate', () => {
  const acked = { link: { state: 'session' }, peer_acked: true };
  assert.equal(vtxRecReady(true, 'gs', acked), true);
  assert.equal(vtxRecReady(true, 'spotter', acked), false);
  assert.equal(vtxRecReady(true, 'gs', { ...acked, peer_acked: false }), false);
  assert.equal(localRecReady(true, true, { lrec_avail: 1 }), true);
  assert.equal(localRecReady(true, true, { lrec_avail: 0 }), false);
  assert.equal(localRecReady(true, true, { lrec_avail: 0 }, true), true);
  assert.equal(localRecReady(true, false, { lrec_avail: 1 }, true), false);
  assert.deepEqual(recGate({ target: 'vtx', vtxReady: true, localReady: false }), { vtxFallback: false, disabled: false });
  assert.deepEqual(recGate({ target: 'web', vtxReady: true, localReady: false }), { vtxFallback: false, disabled: true });
  assert.deepEqual(recGate({ target: 'both', vtxReady: true, localReady: false }), { vtxFallback: true, disabled: false });
  assert.deepEqual(recGate({ target: 'both', vtxReady: false, localReady: true }), { vtxFallback: false, disabled: false });
});

test('recTitle: errors first, then storage fallbacks, then the target', () => {
  const off = { state: 'off', err: null };
  const t = (o) => recTitle({ rec: off, target: 'web', live: true, localReady: true, vtxFallback: false, ...o });
  assert.equal(t({ rec: { state: 'error', err: 'SD card full' }, burnErr: 'burn' }), 'SD card full');
  assert.equal(t({ burnErr: 'burn failed' }), 'burn failed');
  assert.match(t({ target: 'both', vtxFallback: true }), /VTX only/);
  assert.match(t({ localReady: false }), /local recording is off/);
  assert.equal(t({ localReady: false, live: false }), 'Record in this browser (R)');
  assert.equal(t({ target: 'vtx' }), 'Record on the VTX (R)');
});

// VTX recorder state from the sideport line's drone.rec.
// drone/src/vtx_recorder.h RecErr codes.
export const REC_ERR_TEXT = {
  1: 'Recorder disabled on the VTX', 2: 'No SD slot', 3: 'No SD card',
  4: 'SD card not mounted', 5: 'SD card full', 6: 'SD write error',
};

export function recView(core) {
  const r = core?.drone?.rec;
  if (!r) return { state: 'unknown', err: null };
  if (r.state === 1) return { state: 'recording', err: null };
  if (r.state === 2) {
    return { state: 'error', err: REC_ERR_TEXT[r.err] || `VTX recorder error ${r.err}` };
  }
  return { state: 'off', err: null };
}

// The clock runs from the drone's FIRST "recording" report, not the click.
export class RecClock {
  constructor() { this.since = null; }
  update(state, nowMs) {
    if (state === 'recording') { if (this.since === null) this.since = nowMs; }
    else this.since = null;
  }
  elapsedMs(nowMs) { return this.since === null ? 0 : nowMs - this.since; }
}

export function formatClock(ms) {
  const s = Math.floor(ms / 1000);
  const p = (x) => String(x).padStart(2, '0');
  return `${p(Math.floor(s / 3600))}:${p(Math.floor(s / 60) % 60)}:${p(s % 60)}`;
}

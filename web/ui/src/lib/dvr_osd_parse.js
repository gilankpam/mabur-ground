// Parser and time-indexed lookup for Walksnail/msposd-compatible .osd binaries
// written by mabur's OsdFileWriter (40-byte FC header + 2124-byte frames).

export const OSD_HEADER_BYTES = 40;
export const OSD_GRID_ROWS = 20;
export const OSD_GRID_COLS = 53;
export const OSD_GRID_CELLS = OSD_GRID_ROWS * OSD_GRID_COLS;   // 1060
export const OSD_FRAME_BYTES = 4 + OSD_GRID_CELLS * 2;        // 2124

export const OSD_GRIDS = Object.freeze([
  { id: 'auto', label: 'Auto', rows: 0, cols: 0 },
  { id: '50x18', label: '50×18 (HD)', rows: 18, cols: 50 },
  { id: '53x20', label: '53×20 (Walksnail)', rows: 20, cols: 53 },
  { id: '30x16', label: '30×16 (SD)', rows: 16, cols: 30 },
]);

export function resolveOsdGrid(presetId, detectedGrid) {
  if (presetId && presetId !== 'auto') {
    const found = OSD_GRIDS.find((g) => g.id === presetId);
    if (found && found.rows > 0) return { rows: found.rows, cols: found.cols, label: found.label };
  }
  return detectedGrid || { rows: 18, cols: 50, label: '50×18' };
}

function toBytes(input) {
  if (input instanceof Uint8Array) return input;
  if (input instanceof ArrayBuffer) return new Uint8Array(input);
  if (ArrayBuffer.isView(input)) return new Uint8Array(input.buffer, input.byteOffset, input.byteLength);
  throw new TypeError('parseOsd expects an ArrayBuffer or Uint8Array');
}

function isOsdCellBlank(cell) {
  const ch = cell & 0xff;
  return ch === 0 || ch === 0x20;
}

// Detect the smallest standard grid bounding all non-blank cells so Betaflight HD
// (50x18) or SD (30x16) OSDs scale naturally without empty right/bottom padding.
export function detectOsdGrid(frames) {
  if (!Array.isArray(frames) || frames.length === 0) {
    return { rows: 18, cols: 50, label: '50×18' };
  }
  let maxRow = -1;
  let maxCol = -1;
  for (const frame of frames) {
    const cells = frame.cells;
    for (let r = 0; r < OSD_GRID_ROWS; r++) {
      const base = r * OSD_GRID_COLS;
      for (let c = 0; c < OSD_GRID_COLS; c++) {
        if (!isOsdCellBlank(cells[base + c])) {
          if (r > maxRow) maxRow = r;
          if (c > maxCol) maxCol = c;
        }
      }
    }
  }
  if (maxRow < 0) return { rows: 18, cols: 50, label: '50×18' };
  if (maxRow < 16 && maxCol < 30) return { rows: 16, cols: 30, label: '30×16' };
  if (maxRow < 18 && maxCol < 50) return { rows: 18, cols: 50, label: '50×18' };
  return { rows: OSD_GRID_ROWS, cols: OSD_GRID_COLS, label: '53×20' };
}

export function parseOsd(buffer) {
  const bytes = toBytes(buffer);
  if (bytes.byteLength < OSD_HEADER_BYTES) {
    throw new Error(`Invalid .osd file: expected at least ${OSD_HEADER_BYTES} bytes, got ${bytes.byteLength}`);
  }

  let fcRaw = '';
  for (let i = 0; i < 4; i++) {
    const b = bytes[i];
    if (b >= 0x20 && b <= 0x7e) fcRaw += String.fromCharCode(b);
  }
  const fcId = fcRaw.trim() || 'BTFL';

  const dv = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
  const frameCount = Math.floor((bytes.byteLength - OSD_HEADER_BYTES) / OSD_FRAME_BYTES);
  const frames = new Array(frameCount);

  for (let i = 0; i < frameCount; i++) {
    const off = OSD_HEADER_BYTES + i * OSD_FRAME_BYTES;
    const timeMs = dv.getUint32(off, true);
    const cells = new Uint16Array(OSD_GRID_CELLS);
    let cellOff = off + 4;
    for (let k = 0; k < OSD_GRID_CELLS; k++, cellOff += 2) {
      cells[k] = dv.getUint16(cellOff, true);
    }
    frames[i] = { timeMs, cells };
  }

  const durationMs = frames.length > 0 ? frames[frames.length - 1].timeMs : 0;
  const detectedGrid = detectOsdGrid(frames);
  return { fcId, frames, durationMs, detectedGrid };
}

// Binary search for the latest OSD frame at or before timeMs.
export function osdFrameAt(parsed, timeMs) {
  const frames = parsed?.frames;
  if (!frames || frames.length === 0 || !Number.isFinite(timeMs) || timeMs < frames[0].timeMs) {
    return null;
  }
  let lo = 0;
  let hi = frames.length - 1;
  while (lo < hi) {
    const mid = (lo + hi + 1) >> 1;
    if (frames[mid].timeMs <= timeMs) lo = mid;
    else hi = mid - 1;
  }
  return frames[lo];
}

// Parser and time-indexed lookup for SubRip (.srt) link telemetry sidecars.

const TIME_LINE_RE =
  /^\s*(\d{1,3}):(\d{2}):(\d{2})[,.](\d{1,3})\s*-->\s*(\d{1,3}):(\d{2}):(\d{2})[,.](\d{1,3})(?:\s.*)?$/;

function toMs(h, m, s, msStr) {
  const ms = Number(msStr.padEnd(3, '0').slice(0, 3));
  return ((Number(h) * 60 + Number(m)) * 60 + Number(s)) * 1000 + ms;
}

function stripSuffix(val, suffix) {
  return val.endsWith(suffix) ? val.slice(0, -suffix.length) : val;
}

function countCards(str) {
  if (!str || str === '--') return 0;
  return Math.min(4, Math.max(1, str.split('/').length));
}

// Parse a mabur format_gs_srt_line() telemetry block (Row 0 link + Row 1 video)
// into structured values matching GsCompactBar display strings (without units).
// Returns null if the cue contains no recognized mabur telemetry tokens.
export function parseGsSrtCue(linesOrText) {
  const text = Array.isArray(linesOrText) ? linesOrText.join('\n') : String(linesOrText || '');
  const tokens = text.trim().split(/\s+/);
  const map = new Map();
  let matched = 0;

  for (const tok of tokens) {
    const colon = tok.indexOf(':');
    if (colon <= 0) continue;
    const key = tok.slice(0, colon);
    const val = tok.slice(colon + 1);
    map.set(key, val);
    if (
      key === 'CH' || key === 'MCS' || key === 'Air' || key === 'RSSI' ||
      key === 'SNR' || key === 'Temp' || key === 'UL' || key === 'Bitrate' ||
      key === 'Res' || key === 'FPS' || key === 'Jit' || key === 'Delay' || key === 'Loss'
    ) {
      matched++;
    }
  }

  if (matched === 0) return null;

  const chRaw = map.get('CH') || '--';
  const keyOrUpd = chRaw === 'KEY?' || chRaw === 'UPD?';
  const mcs = map.get('MCS') || '--';
  const air = map.get('Air') || '--';
  const rssi = stripSuffix(map.get('RSSI') || '--', 'dBm');
  const snr = stripSuffix(map.get('SNR') || '--', 'dB');

  const tempRaw = map.get('Temp');
  const temp = tempRaw ? stripSuffix(stripSuffix(tempRaw, '°C'), 'C') : '--';
  const tempNum = Number(temp);
  const tempC = temp !== '--' && Number.isFinite(tempNum) ? tempNum : null;

  const ulRaw = map.get('UL') || '--';
  const ulNoPct = stripSuffix(ulRaw, '%');
  const ulNum = Number(ulNoPct);
  const uplinkPct = ulRaw !== '--' && Number.isFinite(ulNum) ? ulNum : null;

  const bitrate = stripSuffix(map.get('Bitrate') || '--', 'Mbps');
  const res = map.get('Res') || '--';
  const fps = map.get('FPS') || '--';
  const rateMismatch = fps.includes('/');
  const jit = stripSuffix(map.get('Jit') || '--', 'ms');
  const lat = stripSuffix(map.get('Delay') || '--/--', 'ms');
  const loss = stripSuffix(map.get('Loss') || '--/--', '%');

  const cardCount = Math.min(4, Math.max(1, countCards(rssi), countCards(snr)));

  return {
    ch: chRaw,
    keyOrUpd,
    mcs,
    air,
    rssi,
    snr,
    temp,
    tempC,
    uplink: ulRaw,
    uplinkPct,
    bitrate,
    res,
    fps,
    rateMismatch,
    jit,
    lat,
    loss,
    cardCount,
  };
}

export function parseSrt(text) {
  if (typeof text !== 'string') {
    throw new TypeError('parseSrt expects a string');
  }
  const clean = text.replace(/^\uFEFF/, '').replace(/\r\n?/g, '\n').trim();
  if (!clean) return { cues: [], durationMs: 0, maxCards: 0 };

  const blocks = clean.split(/\n{2,}/);
  const cues = [];
  let maxCards = 0;

  for (const block of blocks) {
    const rawLines = block.split('\n');
    let timeIdx = -1;
    let match = null;
    for (let i = 0; i < rawLines.length; i++) {
      const m = rawLines[i].match(TIME_LINE_RE);
      if (m) {
        timeIdx = i;
        match = m;
        break;
      }
    }
    if (!match) continue;

    const startMs = toMs(match[1], match[2], match[3], match[4]);
    const endMs = toMs(match[5], match[6], match[7], match[8]);
    const lines = rawLines
      .slice(timeIdx + 1)
      .map((l) => l.trimEnd())
      .filter((l, idx, arr) => l.length > 0 || (idx > 0 && idx < arr.length - 1));
    if (lines.length === 0) continue;

    const gs = parseGsSrtCue(lines);
    if (gs && gs.cardCount > maxCards) maxCards = gs.cardCount;

    cues.push({
      startMs,
      endMs: Math.max(endMs, startMs),
      lines,
      text: lines.join('\n'),
      gs,
    });
  }

  cues.sort((a, b) => a.startMs - b.startMs);
  const durationMs = cues.length > 0 ? cues[cues.length - 1].endMs : 0;
  return { cues, durationMs, maxCards };
}

// Binary search for the active SRT cue covering timeMs.
// If overlapping cues exist, prefers the latest cue whose interval includes timeMs.
export function srtCueAt(parsed, timeMs) {
  const cues = parsed?.cues;
  if (!cues || cues.length === 0 || !Number.isFinite(timeMs) || timeMs < cues[0].startMs) {
    return null;
  }
  let lo = 0;
  let hi = cues.length - 1;
  while (lo < hi) {
    const mid = (lo + hi + 1) >> 1;
    if (cues[mid].startMs <= timeMs) lo = mid;
    else hi = mid - 1;
  }
  for (let i = lo; i >= 0; i--) {
    const cue = cues[i];
    if (timeMs >= cue.startMs && timeMs <= cue.endMs) return cue;
    if (i < lo && cue.endMs < timeMs && cues[i + 1].startMs > cue.endMs) break;
  }
  return null;
}

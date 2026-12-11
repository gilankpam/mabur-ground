// Canvas renderer reproducing maburplay and Quest's two-row GsCompactBar
// link-status overlay (gs/player/src/gs_compact.h, gs_compact.cpp, gs_layer.h).

export const GS_TOK = Object.freeze({
  textPrimary: '#F2F3F5',
  textSecondary: '#B0B4B8',
  textLabel: '#93989D',
  statusCaution: '#DFA63A',
  statusCritical: '#E5484D',
});

// Baked glyph sizes in gs_osd.gfont so pixel size picks match native GS scaling
// (25 px at 720p, 37 px at 1080p, 48 px at 1440p, 75 px at 2160p).
const BAKED_PX_SIZES = [
  13, 14, 15, 16, 17, 19, 21, 22, 23, 24, 25, 26, 28, 29, 32,
  34, 35, 37, 38, 42, 44, 45, 48, 51, 52, 56, 68, 75, 76, 112,
];

const K_INSET_X = 32;
const K_INSET_Y = 24;
const K_ROW_GAP = 4;
const K_SIZING_CHARS = 76;
const K_SIZING_ITEMS = 6;
const K_MAX_CARDS = 4;
const K_TEMP_CAUTION_C = 70;
const K_UPLINK_LOW_PCT = 80;
const ADV_RATIO = 0.6; // JetBrains Mono Medium advance width / font px

// Material Design Icons (24x24) matching gs_compact.h namespace gs_icon.
export const GS_ICON_PATHS = Object.freeze({
  ch: 'M12 18c1.1 0 2 .9 2 2s-.9 2-2 2-2-.9-2-2 .9-2 2-2zm-4.95-2.83l1.41 1.41a5 5 0 0 1 7.08 0l1.41-1.41a7 7 0 0 0-9.9 0zm-2.83-2.83l1.42 1.42a9 9 0 0 1 12.72 0l1.42-1.42a11 11 0 0 0-15.56 0zM1.39 9.51l1.42 1.42a13 13 0 0 1 18.38 0l1.42-1.42a15 15 0 0 0-21.22 0z',
  mcs: 'M5 3v9h2V3H5zm12 0v5h2V3h-2zm-6 0v3h2V3h-2zM3 13v2h2v6h2v-6h2v-2H3zm12-4v2h2v10h2V11h2V9h-6zm-6-2v2h2v12h2V9h2V7H9z',
  air: 'M13 2.05v3.03c3.39.49 6 3.39 6 6.92 0 .9-.18 1.75-.5 2.54l2.62 1.53c.56-1.24.88-2.62.88-4.07 0-5.18-3.95-9.45-9-9.95zM12 19c-3.87 0-7-3.13-7-7 0-3.53 2.61-6.43 6-6.92V2.05c-5.06.5-9 4.76-9 9.95 0 5.52 4.47 10 9.99 10 3.31 0 6.24-1.61 8.06-4.09l-2.6-1.53C16.17 17.98 14.21 19 12 19z',
  rssi: 'M3 21h3v-4H3v4zm5 0h3v-8H8v8zm5 0h3V9h-3v12zm5 0h3V3h-3v18z',
  snr: 'M3 13h2v-2H3v2zm4 4h2V7H7v10zm4 4h2V3h-2v18zm4-6h2V9h-2v6zm4-2h2v-2h-2v2z',
  temp: 'M15 13V5a3 3 0 0 0-6 0v8a5 5 0 1 0 6 0zM12 4a1 1 0 0 1 1 1v3h-2V5a1 1 0 0 1 1-1z',
  uplink: 'M13 20h-2V8l-5.5 5.5-1.42-1.42L12 4.16l7.92 7.92-1.42 1.42L13 8v12z',
  bitrate: 'M12 16a3 3 0 0 1-3-3c0-1.12.61-2.1 1.52-2.61l9.3-5.11-5.11 9.3C14.2 15.39 13.22 16 12 16zm0-12a9 9 0 0 1 9 9c0 1.48-.36 2.88-1 4.11l-1.76-1.01A7 7 0 0 0 19 13a7 7 0 0 0-7-7 7 7 0 0 0-7 7c0 1.12.26 2.18.73 3.11l-1.75 1A9 9 0 0 1 3 13a9 9 0 0 1 9-9z',
  res: 'M19 12h-2v3h-3v2h5v-5zM7 9h3V7H5v5h2V9zm14-6H3c-1.1 0-2 .9-2 2v14c0 1.1.9 2 2 2h18c1.1 0 2-.9 2-2V5c0-1.1-.9-2-2-2zm0 16.01H3V4.99h18v14.02z',
  fps: 'M18 3v2h-2V3H8v2H6V3H4v18h2v-2h2v2h8v-2h2v2h2V3h-2zM8 17H6v-2h2v2zm0-4H6v-2h2v2zm0-4H6V7h2v2zm10 8h-2v-2h2v2zm0-4h-2v-2h2v2zm0-4h-2V7h2v2z',
  jit: 'M3 13h2.79l2.63-6.56 3.55 10.66 2.53-5.85L16.29 13H21v-2h-3.45l-2.05-3.42-2.55 5.9L9.45 2.9 5.42 11H3v2z',
  lat: 'M15 1H9v2h6V1zm-4 13h2V8h-2v6zm8.03-6.61l1.42-1.42c-.43-.51-.9-.99-1.41-1.41l-1.42 1.42A8.962 8.962 0 0 0 12 4c-4.97 0-9 4.03-9 9s4.02 9 9 9a8.994 8.994 0 0 0 7.03-14.61zM12 20c-3.87 0-7-3.13-7-7s3.13-7 7-7 7 3.13 7 7-3.13 7-7 7z',
  loss: 'M17 7h-4v1.9h4c1.71 0 3.1 1.39 3.1 3.1 0 1.43-.98 2.63-2.31 2.98l1.46 1.46C20.88 15.61 22 13.95 22 12c0-2.76-2.24-5-5-5zm-1 4h-2.19l2 2H16v-2zM2 4.27l3.11 3.11C3.29 8.12 2 9.91 2 12c0 2.76 2.24 5 5 5h4v-1.9H7c-1.71 0-3.1-1.39-3.1-3.1 0-1.59 1.21-2.9 2.76-3.07L8.73 11H8v2h2.73l6.99 6.99L19 18.72 3.27 3 2 4.27z',
});

const COL_PAIRS = [
  ['ch', 'bitrate'],
  ['mcs', 'res'],
  ['air', 'fps'],
  ['rssi', 'jit'],
  ['snr', 'lat'],
  ['temp', 'loss'],
];

// Exact character counts from GsCompactBar::worst_case(id, n_cards) (including
// 1-char icon + 1-char space).
export function worstCaseChars(fieldId, nCards = 1) {
  const n = Math.max(0, Math.min(K_MAX_CARDS, Math.round(nCards || 0)));
  switch (fieldId) {
    case 'ch':      return 2 + 6;  // "999(a)"
    case 'mcs':     return 2 + 4;  // "9/40"
    case 'air':     return 2 + 4;  // "100%"
    case 'rssi':    return n <= 0 ? 4 : 2 + n * 4 + (n - 1); // "-999/-999..."
    case 'snr':     return n <= 0 ? 4 : 2 + n * 3 + (n - 1); // "-99/-99..."
    case 'temp':    return 2 + 3;  // "127"
    case 'uplink':  return 2 + 4;  // "100%"
    case 'bitrate': return 2 + 5;  // "999.9"
    case 'res':     return 2 + 5;  // "9999p"
    case 'fps':     return 2 + 7;  // "999/999"
    case 'jit':     return 2 + 5;  // "999.9"
    case 'lat':     return 2 + 7;  // "999/999"
    case 'loss':    return 2 + 11; // "100.0/100.0"
    default:        return 4;
  }
}

function measureWorstGridWidth(adv, gap, nCards) {
  let sumCols = 0;
  let lastColW = 0;
  for (let k = 0; k < COL_PAIRS.length; k++) {
    const [topId, botId] = COL_PAIRS[k];
    const cw = Math.max(worstCaseChars(topId, nCards), worstCaseChars(botId, nCards)) * adv;
    sumCols += cw;
    if (k === COL_PAIRS.length - 1) lastColW = cw;
  }
  const tempW = worstCaseChars('temp', nCards) * adv;
  const uplinkW = worstCaseChars('uplink', nCards) * adv;
  const overhang = Math.max(0, tempW + gap + uplinkW - lastColW);
  return sumCols + (COL_PAIRS.length - 1) * gap + overhang;
}

// Compute pinned type size, shared 6-column x positions, and row y origins
// following GsCompactBar::layout + place_.
export function computeGsBarLayout(width, height, nCards = 1, position = 'bottom') {
  const safeW = Math.max(1, Math.round(width || 0));
  const safeH = Math.max(1, Math.round(height || 0));
  const cards = Math.max(1, Math.min(K_MAX_CARDS, Math.round(nCards || 1)));
  const scale = safeH / 1080;
  const insetX = Math.round(K_INSET_X * scale);
  const insetY = Math.round(K_INSET_Y * scale);
  const rowGap = Math.round(K_ROW_GAP * scale);
  const availW = safeW - 2 * insetX;

  let bestPx = BAKED_PX_SIZES[0];
  for (const px of BAKED_PX_SIZES) {
    const adv = Math.round(px * ADV_RATIO);
    const gap = adv;
    const sizingW = K_SIZING_CHARS * adv + (K_SIZING_ITEMS - 1) * gap;
    const worstW = measureWorstGridWidth(adv, gap, K_MAX_CARDS);
    const lineH = Math.round(px * 1.25);
    const blockH = lineH * 2 + rowGap;
    if (sizingW <= availW && worstW <= availW && blockH + insetY <= safeH) {
      bestPx = px;
    }
  }

  // Fallback shrink only if viewport is unusually narrow (e.g. square/portrait clip).
  let fontPx = bestPx;
  while (fontPx > 10) {
    const advTest = fontPx * ADV_RATIO;
    if (measureWorstGridWidth(advTest, advTest, cards) <= availW) break;
    fontPx--;
  }

  const adv = fontPx * ADV_RATIO;
  const gap = adv;
  const lineH = Math.round(fontPx * 1.22);

  const colW = COL_PAIRS.map(([topId, botId]) =>
    Math.max(worstCaseChars(topId, cards), worstCaseChars(botId, cards)) * adv,
  );
  const tempW = worstCaseChars('temp', cards) * adv;
  const uplinkW = worstCaseChars('uplink', cards) * adv;
  const trailOverhang = Math.max(0, tempW + gap + uplinkW - colW[colW.length - 1]);
  const totalW = colW.reduce((a, b) => a + b, 0) + (colW.length - 1) * gap + trailOverhang;

  const colX = new Array(COL_PAIRS.length);
  colX[0] = Math.max(Math.round((safeW - totalW) / 2), insetX);
  for (let k = 1; k < COL_PAIRS.length; k++) {
    colX[k] = colX[k - 1] + colW[k - 1] + gap;
  }
  const uplinkX = colX[COL_PAIRS.length - 1] + tempW + gap;

  let row0Top;
  let row1Top;
  if (position === 'top') {
    row0Top = insetY;
    row1Top = row0Top + lineH + rowGap;
  } else {
    row1Top = safeH - insetY - lineH;
    row0Top = row1Top - rowGap - lineH;
  }

  const fields = {
    ch:      { x: colX[0], y: row0Top },
    mcs:     { x: colX[1], y: row0Top },
    air:     { x: colX[2], y: row0Top },
    rssi:    { x: colX[3], y: row0Top },
    snr:     { x: colX[4], y: row0Top },
    temp:    { x: colX[5], y: row0Top },
    uplink:  { x: uplinkX, y: row0Top },
    bitrate: { x: colX[0], y: row1Top },
    res:     { x: colX[1], y: row1Top },
    fps:     { x: colX[2], y: row1Top },
    jit:     { x: colX[3], y: row1Top },
    lat:     { x: colX[4], y: row1Top },
    loss:    { x: colX[5], y: row1Top },
  };

  return {
    fontPx,
    advanceX: adv,
    lineHeight: lineH,
    insetX,
    insetY,
    totalWidth: totalW,
    fields,
  };
}

let cachedPath2D = null;
function getIconPath(id) {
  if (typeof Path2D === 'undefined') return null;
  if (!cachedPath2D) {
    cachedPath2D = new Map();
    for (const [k, d] of Object.entries(GS_ICON_PATHS)) {
      cachedPath2D.set(k, new Path2D(d));
    }
  }
  return cachedPath2D.get(id) || null;
}

function fieldVisualState(gs, id) {
  switch (id) {
    case 'ch':
      if (gs.keyOrUpd) return { text: gs.ch, color: GS_TOK.statusCaution, icon: false };
      return { text: gs.ch, color: GS_TOK.textPrimary, icon: true };
    case 'mcs':
      return { text: gs.mcs, color: GS_TOK.textPrimary, icon: true };
    case 'air':
      return { text: gs.air, color: GS_TOK.textPrimary, icon: true };
    case 'rssi':
      return { text: gs.rssi, color: GS_TOK.textPrimary, icon: true };
    case 'snr':
      return { text: gs.snr, color: GS_TOK.textPrimary, icon: true };
    case 'temp': {
      const caution = gs.tempC !== null && gs.tempC >= K_TEMP_CAUTION_C;
      return { text: gs.temp, color: caution ? GS_TOK.statusCaution : GS_TOK.textPrimary, icon: true };
    }
    case 'uplink': {
      let color = GS_TOK.textPrimary;
      if (gs.uplinkPct === 0) color = GS_TOK.statusCritical;
      else if (gs.uplinkPct !== null && gs.uplinkPct < K_UPLINK_LOW_PCT) color = GS_TOK.statusCaution;
      else if (gs.uplink === '--') color = GS_TOK.textLabel;
      return { text: gs.uplink, color, icon: true };
    }
    case 'bitrate':
      return { text: gs.bitrate, color: GS_TOK.textPrimary, icon: true };
    case 'res':
      return { text: gs.res, color: GS_TOK.textPrimary, icon: true };
    case 'fps':
      return { text: gs.fps, color: gs.rateMismatch ? GS_TOK.statusCaution : GS_TOK.textPrimary, icon: true };
    case 'jit':
      return { text: gs.jit, color: GS_TOK.textPrimary, icon: true };
    case 'lat':
      return { text: gs.lat, color: GS_TOK.textPrimary, icon: true };
    case 'loss':
      return { text: gs.loss, color: GS_TOK.textPrimary, icon: true };
    default:
      return { text: '--', color: GS_TOK.textPrimary, icon: true };
  }
}

export function drawGsCompactBar(ctx, width, height, gsCue, { maxCards = 1, position = 'bottom' } = {}) {
  if (!gsCue || width <= 0 || height <= 0) return;

  const cards = Math.max(1, Math.min(K_MAX_CARDS, maxCards || gsCue.cardCount || 1));
  const layout = computeGsBarLayout(width, height, cards, position);
  const scale = height / 1080;

  ctx.save();
  ctx.font = `500 ${layout.fontPx}px "JetBrains Mono", ui-monospace, SFMono-Regular, Menlo, Consolas, monospace`;
  ctx.textAlign = 'left';
  ctx.textBaseline = 'middle';

  // Match gs_osd.gfont baked drop shadow: 0 1px 3px rgba(0,0,0,0.92) scaled with surface height.
  ctx.shadowColor = 'rgba(0, 0, 0, 0.92)';
  ctx.shadowBlur = Math.max(2, Math.round(3 * scale));
  ctx.shadowOffsetX = 0;
  ctx.shadowOffsetY = Math.max(1, Math.round(1 * scale));

  // Center vector icons vertically over glyph midline and size them proportionally
  // to JetBrains Mono Nerd Font Mono icons.
  const iconSize = layout.fontPx * 0.92;
  const iconScale = iconSize / 24;
  const rowCenterOff = layout.lineHeight * 0.5;
  const iconLeftPad = (layout.advanceX - iconSize) * 0.5;
  const textLeadOffset = layout.advanceX * 1.85; // 1 icon cell + ~0.85 space

  const drawOrder = [
    'ch', 'mcs', 'air', 'rssi', 'snr', 'temp', 'uplink',
    'bitrate', 'res', 'fps', 'jit', 'lat', 'loss',
  ];

  for (const id of drawOrder) {
    const pos = layout.fields[id];
    const vis = fieldVisualState(gsCue, id);
    const cy = pos.y + rowCenterOff;

    ctx.fillStyle = vis.color;

    if (vis.icon) {
      const path = getIconPath(id);
      if (path) {
        ctx.save();
        ctx.translate(pos.x + iconLeftPad, cy - iconSize * 0.52);
        ctx.scale(iconScale, iconScale);
        ctx.fill(path);
        ctx.restore();
      }
      ctx.fillText(vis.text, pos.x + textLeadOffset, cy);
    } else {
      ctx.fillText(vis.text, pos.x, cy);
    }
  }

  ctx.restore();
}

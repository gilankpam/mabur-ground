// Shared video + ColorTrans + OSD + SRT frame compositor for live preview and export.
import { ColorTransGl } from './colortrans.js';
import { atlasRect, cellRect, isBlank } from './osd.js';
import { OSD_GRID_ROWS, OSD_GRID_COLS } from './dvr_osd_parse.js';
import { drawGsCompactBar, GS_TOK } from './gs_compact_draw.js';

function createGlCanvas(width, height) {
  if (typeof OffscreenCanvas !== 'undefined') return new OffscreenCanvas(width, height);
  if (typeof document !== 'undefined') {
    const c = document.createElement('canvas');
    c.width = width;
    c.height = height;
    return c;
  }
  return null;
}

export class DvrCompositor {
  constructor() {
    this.glCanvas = null;
    this.glCt = null;
    this.glFailed = false;
  }

  _ensureGl(width, height) {
    if (this.glFailed) return false;
    if (this.glCt && this.glCt.ok) return true;
    try {
      this.glCanvas = createGlCanvas(width, height);
      if (!this.glCanvas) {
        this.glFailed = true;
        return false;
      }
      this.glCt = new ColorTransGl(this.glCanvas);
      return this.glCt.ok;
    } catch {
      this.glFailed = true;
      this.glCt = null;
      return false;
    }
  }

  drawVideo(ctx, width, height, videoSource, colortrans, strictColortrans = false) {
    ctx.imageSmoothingEnabled = true;
    ctx.imageSmoothingQuality = 'high';
    if (colortrans) {
      if (!this._ensureGl(width, height)) {
        if (strictColortrans) throw new Error('Color correction needs WebGL');
      } else {
        let tempFrame = null;
        try {
          let frameArg = videoSource;
          if (typeof VideoFrame !== 'undefined' && typeof videoSource?.displayWidth !== 'number') {
            tempFrame = new VideoFrame(videoSource, { timestamp: 0 });
            frameArg = tempFrame;
          }
          if (typeof frameArg?.displayWidth === 'number') {
            this.glCt.draw(frameArg);
            // drawImage must execute synchronously after gl.drawArrays because
            // ColorTransGl creates the WebGL context with preserveDrawingBuffer: false.
            ctx.drawImage(this.glCanvas, 0, 0, width, height);
            return;
          }
          if (strictColortrans) throw new Error('Color correction needs WebGL');
        } catch (e) {
          if (strictColortrans) {
            throw new Error(`Color correction needs WebGL (${e?.message || e})`);
          }
          // Fall back to direct 2D draw if WebGL upload fails during preview.
        } finally {
          tempFrame?.close();
        }
      }
    }
    ctx.drawImage(videoSource, 0, 0, width, height);
  }

  drawOsd(ctx, width, height, osdFrame, osdAtlas, osdGrid) {
    if (!osdFrame || !osdAtlas || !osdGrid) return;
    const rows = osdGrid.rows;
    const cols = osdGrid.cols;
    const cells = osdFrame.cells;

    ctx.save();
    ctx.imageSmoothingEnabled = true;
    ctx.imageSmoothingQuality = 'high';
    const drawRows = Math.min(rows, OSD_GRID_ROWS);
    const drawCols = Math.min(cols, OSD_GRID_COLS);
    for (let r = 0; r < drawRows; r++) {
      const rowBase = r * OSD_GRID_COLS;
      for (let c = 0; c < drawCols; c++) {
        const cell = cells[rowBase + c];
        if (isBlank(cell)) continue;
        const s = atlasRect(cell);
        const d = cellRect(width, height, rows, cols, r, c);
        ctx.drawImage(osdAtlas, s.sx, s.sy, s.sw, s.sh, d.x, d.y, d.w, d.h);
      }
    }
    ctx.restore();
  }

  drawSrt(ctx, width, height, srtCue, position = 'bottom', maxCards = 1) {
    if (!srtCue) return;
    if (srtCue.gs) {
      drawGsCompactBar(ctx, width, height, srtCue.gs, {
        maxCards: maxCards || srtCue.gs.cardCount || 1,
        position,
      });
      return;
    }

    const lines = srtCue.lines;
    if (!lines || lines.length === 0) return;

    const scale = height / 1080;
    ctx.save();
    let fontPx = Math.max(12, Math.round(32 * scale));
    const fontFamily = '"JetBrains Mono", ui-monospace, SFMono-Regular, Menlo, Consolas, monospace';
    ctx.font = `500 ${fontPx}px ${fontFamily}`;

    const maxAllowedTextW = width * 0.92;
    let maxLineW = 0;
    for (const line of lines) {
      const w = ctx.measureText(line).width;
      if (w > maxLineW) maxLineW = w;
    }
    if (maxLineW > maxAllowedTextW && maxLineW > 0) {
      fontPx = Math.max(10, Math.floor((fontPx * maxAllowedTextW) / maxLineW));
      ctx.font = `500 ${fontPx}px ${fontFamily}`;
    }

    const lineHeight = Math.round(fontPx * 1.25);
    const margin = Math.round(24 * scale);

    ctx.fillStyle = GS_TOK.textPrimary;
    ctx.textAlign = 'center';
    ctx.textBaseline = 'top';
    ctx.shadowColor = 'rgba(0, 0, 0, 0.92)';
    ctx.shadowBlur = Math.max(2, Math.round(3 * scale));
    ctx.shadowOffsetX = 0;
    ctx.shadowOffsetY = Math.max(1, Math.round(1 * scale));

    const totalH = lines.length * lineHeight;
    const startY = position === 'top' ? margin : Math.round(height - margin - totalH);
    const textCenterX = width / 2;
    for (let i = 0; i < lines.length; i++) {
      ctx.fillText(lines[i], textCenterX, startY + i * lineHeight);
    }
    ctx.restore();
  }

  drawFrame(ctx, width, height, videoSource, opts = {}) {
    if (!videoSource || width <= 0 || height <= 0) return;
    this.drawVideo(ctx, width, height, videoSource, !!opts.colortrans, !!opts.strictColortrans);
    if (opts.showOsd && opts.osdFrame && opts.osdAtlas) {
      this.drawOsd(ctx, width, height, opts.osdFrame, opts.osdAtlas, opts.osdGrid);
    }
    if (opts.showSrt && opts.srtCue) {
      this.drawSrt(ctx, width, height, opts.srtCue, opts.srtPosition || 'bottom', opts.srtMaxCards || 1);
    }
  }

  dispose() {
    this.glCt = null;
    this.glCanvas = null;
  }
}

<script>
  import { onMount, onDestroy } from 'svelte';
  import { loadFontList, fontFile, DEFAULT_FONT } from '../lib/osdfonts.js';
  import { parseOsd, osdFrameAt, resolveOsdGrid, OSD_GRIDS } from '../lib/dvr_osd_parse.js';
  import { parseSrt, srtCueAt } from '../lib/dvr_srt_parse.js';
  import { demuxMp4, selectTrimSamples } from '../lib/mp4_demux.js';
  import { DvrCompositor } from '../lib/dvr_render.js';
  import { probeEncoder, transcodeDvr, resolveOutputDimensions } from '../lib/dvr_transcode.js';

  // Loaded media state
  let videoFile = $state(null);
  let videoUrl = $state('');
  let demuxed = $state.raw(null);
  let demuxError = $state('');
  let demuxLoading = $state(false);

  let osdFile = $state(null);
  let osdParsed = $state.raw(null);
  let osdError = $state('');

  let srtFile = $state(null);
  let srtParsed = $state.raw(null);
  let srtError = $state('');

  // Fonts & OSD atlas
  let fontList = $state([{ id: DEFAULT_FONT, name: 'Betaflight', file: 'fonts/btfl.png' }]);
  let fontId = $state(DEFAULT_FONT);
  let osdAtlas = $state.raw(null);
  let atlasError = $state('');

  // Render options
  let colortrans = $state(false);
  let showOsd = $state(true);
  let gridPreset = $state('auto');
  let showSrt = $state(true);
  let srtPosition = $state('bottom');

  // Transcode options
  let bitrateMbps = $state(20);
  let codecPreference = $state('auto');
  let upscale1440 = $state(false);
  let probedCodec = $state.raw(null);
  let probingCodec = $state(false);

  // Playback & trim state (seconds)
  let previewCanvas = $state(null);
  let videoEl = $state(null);
  let timelineEl = $state(null);
  let playing = $state(false);
  let currentTime = $state(0);
  let duration = $state(0);
  let trimStart = $state(0);
  let trimEnd = $state(0);
  let useWcFallback = $state(false);
  let dragOver = $state(false);
  let activeDrag = $state(null); // 'start' | 'end' | 'head' | null

  // Export state
  let exporting = $state(false);
  let exportProgress = $state(null);
  let exportError = $state('');
  let exportDoneUrl = $state('');
  let exportDoneName = $state('');
  let exportSummary = $state('');
  let exportAbort = null;

  const compositor = new DvrCompositor();
  let wcCanvas = null;
  let wcCtx = null;
  let wcReqId = 0;
  let wcBusy = false;
  let wcRaf = 0;
  let wcPlayingLastWall = 0;
  let rvfcId = 0;

  let activeGrid = $derived(resolveOsdGrid(gridPreset, osdParsed?.detectedGrid));
  let videoReady = $derived(!!demuxed && duration > 0);
  let outputDims = $derived(
    resolveOutputDimensions(demuxed?.width || 1920, demuxed?.height || 1080, upscale1440),
  );
  let trimDuration = $derived(Math.max(0, trimEnd - trimStart));
  let estimatedSizeMb = $derived(((bitrateMbps * trimDuration) / 8).toFixed(1));
  let currentOsdFrame = $derived(
    showOsd && osdParsed ? osdFrameAt(osdParsed, currentTime * 1000) : null,
  );
  let currentSrtCue = $derived(
    showSrt && srtParsed ? srtCueAt(srtParsed, currentTime * 1000) : null,
  );

  function fmtTime(sec) {
    if (!Number.isFinite(sec) || sec < 0) sec = 0;
    const totalMs = Math.round(sec * 1000);
    const ms = totalMs % 1000;
    const s = Math.floor(totalMs / 1000) % 60;
    const m = Math.floor(totalMs / 60000) % 60;
    const h = Math.floor(totalMs / 3600000);
    const pad2 = (n) => String(n).padStart(2, '0');
    const pad3 = (n) => String(n).padStart(3, '0');
    return h > 0
      ? `${h}:${pad2(m)}:${pad2(s)}.${pad3(ms)}`
      : `${pad2(m)}:${pad2(s)}.${pad3(ms)}`;
  }

  function fmtBytes(bytes) {
    if (!bytes) return '0 B';
    if (bytes < 1024 * 1024) return `${(bytes / 1024).toFixed(1)} KB`;
    return `${(bytes / (1024 * 1024)).toFixed(1)} MB`;
  }

  function baseStem(name) {
    const idx = name.lastIndexOf('.');
    return idx > 0 ? name.slice(0, idx) : name;
  }

  async function loadAtlasFor(id) {
    if (exporting) return;
    atlasError = '';
    try {
      const file = fontFile(fontList, id);
      const url = new URL(file, document.baseURI);
      const resp = await fetch(url);
      if (!resp.ok) throw new Error(`HTTP ${resp.status}`);
      const blob = await resp.blob();
      const bmp = await createImageBitmap(blob);
      osdAtlas = bmp;
      drawCurrentFrame();
    } catch (e) {
      atlasError = `Font load failed: ${e?.message || e}`;
    }
  }

  async function refreshCodecProbe() {
    const w = outputDims.width;
    const h = outputDims.height;
    const fps = demuxed?.fps || 60;
    probingCodec = true;
    try {
      probedCodec = await probeEncoder({
        width: w,
        height: h,
        fps,
        bitrateBps: bitrateMbps * 1_000_000,
        preference: codecPreference,
      });
    } finally {
      probingCodec = false;
    }
  }

  function drawCurrentFrame() {
    if (!previewCanvas) return;
    const w = demuxed?.width || videoEl?.videoWidth || 0;
    const h = demuxed?.height || videoEl?.videoHeight || 0;
    if (w <= 0 || h <= 0) return;

    if (previewCanvas.width !== w || previewCanvas.height !== h) {
      previewCanvas.width = w;
      previewCanvas.height = h;
    }
    const ctx = previewCanvas.getContext('2d', { alpha: false });
    const src = useWcFallback ? wcCanvas : videoEl;
    if (!src) return;
    if (!useWcFallback && videoEl.readyState < 2) return;

    const ms = currentTime * 1000;
    const osdFrame = showOsd && osdParsed ? osdFrameAt(osdParsed, ms) : null;
    const srtCue = showSrt && srtParsed ? srtCueAt(srtParsed, ms) : null;

    compositor.drawFrame(ctx, w, h, src, {
      colortrans,
      showOsd,
      osdFrame,
      osdAtlas,
      osdGrid: activeGrid,
      showSrt,
      srtCue,
      srtPosition,
      srtMaxCards: srtParsed?.maxCards || 1,
    });
  }

  // Decode a single target frame via WebCodecs when <video> cannot decode the container/codec.
  async function decodeWcFrameAt(targetSec) {
    if (!demuxed || typeof VideoDecoder === 'undefined') return;
    const req = ++wcReqId;
    wcBusy = true;
    const targetUs = Math.round(targetSec * 1_000_000);
    const { decodeStartIdx } = selectTrimSamples(demuxed.samples, targetUs, targetUs);

    let endIdx = decodeStartIdx;
    while (endIdx < demuxed.samples.length - 1 && demuxed.samples[endIdx].timestampUs < targetUs) {
      endIdx++;
    }

    if (!wcCanvas) {
      wcCanvas = document.createElement('canvas');
      wcCtx = wcCanvas.getContext('2d', { alpha: false });
    }
    if (wcCanvas.width !== demuxed.width || wcCanvas.height !== demuxed.height) {
      wcCanvas.width = demuxed.width;
      wcCanvas.height = demuxed.height;
    }

    let bestFrame = null;
    const decoder = new VideoDecoder({
      output(frame) {
        if (req !== wcReqId) {
          frame.close();
          return;
        }
        bestFrame?.close();
        bestFrame = frame;
      },
      error() {},
    });

    try {
      decoder.configure({
        codec: demuxed.codec,
        codedWidth: demuxed.width,
        codedHeight: demuxed.height,
        ...(demuxed.description ? { description: demuxed.description } : {}),
      });
      for (let i = decodeStartIdx; i <= endIdx; i++) {
        if (req !== wcReqId) break;
        const s = demuxed.samples[i];
        const data = await demuxed.readSample(i);
        decoder.decode(new EncodedVideoChunk({
          type: s.isKey ? 'key' : 'delta',
          timestamp: s.timestampUs,
          duration: s.durationUs || 16667,
          data,
        }));
      }
      await decoder.flush();
      if (req === wcReqId && bestFrame) {
        wcCtx.drawImage(bestFrame, 0, 0, demuxed.width, demuxed.height);
        drawCurrentFrame();
      }
    } catch {
      // Ignore transient seek cancellations.
    } finally {
      if (req === wcReqId) wcBusy = false;
      bestFrame?.close();
      try { if (decoder.state !== 'closed') decoder.close(); } catch { /* ignore */ }
    }
  }

  function scheduleRvfc() {
    if (!videoEl || typeof videoEl.requestVideoFrameCallback !== 'function') return;
    if (rvfcId) videoEl.cancelVideoFrameCallback(rvfcId);
    const step = (_now, meta) => {
      if (!videoEl || useWcFallback) return;
      currentTime = meta?.mediaTime ?? videoEl.currentTime;
      if (playing && trimEnd > trimStart && currentTime >= trimEnd) {
        videoEl.pause();
        videoEl.currentTime = trimEnd;
        currentTime = trimEnd;
        playing = false;
      }
      drawCurrentFrame();
      if (playing) rvfcId = videoEl.requestVideoFrameCallback(step);
    };
    rvfcId = videoEl.requestVideoFrameCallback(step);
  }

  function stepWcPlayback(now) {
    if (!playing || !useWcFallback) return;
    const dt = wcPlayingLastWall ? (now - wcPlayingLastWall) / 1000 : 0;
    wcPlayingLastWall = now;
    let next = currentTime + dt;
    if (trimEnd > trimStart && next >= trimEnd) {
      next = trimEnd;
      playing = false;
    } else if (next >= duration) {
      next = duration;
      playing = false;
    }
    currentTime = next;
    if (!wcBusy || !playing) decodeWcFrameAt(next);
    if (playing) wcRaf = requestAnimationFrame(stepWcPlayback);
  }

  function seekTo(sec) {
    if (!videoReady) return;
    const clamped = Math.max(0, Math.min(duration, sec));
    currentTime = clamped;
    if (useWcFallback) {
      decodeWcFrameAt(clamped);
    } else if (videoEl) {
      videoEl.currentTime = clamped;
    }
  }

  function togglePlay() {
    if (!videoReady) return;
    if (playing) {
      playing = false;
      if (useWcFallback) {
        cancelAnimationFrame(wcRaf);
      } else {
        videoEl?.pause();
      }
      return;
    }
    if (currentTime < trimStart || currentTime >= trimEnd - 0.01) {
      seekTo(trimStart);
    }
    playing = true;
    if (useWcFallback) {
      wcPlayingLastWall = performance.now();
      wcRaf = requestAnimationFrame(stepWcPlayback);
    } else if (videoEl) {
      videoEl.play().then(() => scheduleRvfc()).catch(() => {});
    }
  }

  function stepFrame(delta) {
    if (!videoReady) return;
    if (playing) togglePlay();
    const fps = demuxed?.fps || 60;
    seekTo(currentTime + delta / fps);
  }

  function setTrimIn(val = currentTime) {
    const fps = demuxed?.fps || 60;
    const minGap = 1 / fps;
    trimStart = Math.max(0, Math.min(val, trimEnd - minGap));
  }

  function setTrimOut(val = currentTime) {
    const fps = demuxed?.fps || 60;
    const minGap = 1 / fps;
    trimEnd = Math.min(duration, Math.max(val, trimStart + minGap));
  }

  function resetTrim() {
    trimStart = 0;
    trimEnd = duration;
  }

  async function loadVideoFile(file) {
    wcReqId++;
    wcBusy = false;
    const newStem = baseStem(file.name).toLowerCase();
    if (!osdFile || baseStem(osdFile.name).toLowerCase() !== newStem) {
      osdFile = null;
      osdParsed = null;
      osdError = '';
    }
    if (!srtFile || baseStem(srtFile.name).toLowerCase() !== newStem) {
      srtFile = null;
      srtParsed = null;
      srtError = '';
    }
    demuxError = '';
    demuxLoading = true;
    exportError = '';
    if (playing) togglePlay();
    if (videoUrl) URL.revokeObjectURL(videoUrl);
    if (exportDoneUrl) {
      URL.revokeObjectURL(exportDoneUrl);
      exportDoneUrl = '';
    }
    exportSummary = '';
    videoFile = file;
    videoUrl = URL.createObjectURL(file);
    useWcFallback = false;

    try {
      const parsed = await demuxMp4(file);
      demuxed = parsed;
      const dur = parsed.durationUs / 1_000_000;
      duration = dur;
      trimStart = 0;
      trimEnd = dur;
      currentTime = 0;
      await refreshCodecProbe();
      if (videoEl) {
        videoEl.src = videoUrl;
        videoEl.load();
      }
    } catch (e) {
      demuxed = null;
      duration = 0;
      demuxError = e?.message || 'Failed to parse MP4 file';
    } finally {
      demuxLoading = false;
    }
  }

  async function loadOsdFile(file) {
    osdError = '';
    try {
      const buf = await file.arrayBuffer();
      osdParsed = parseOsd(buf);
      osdFile = file;
      drawCurrentFrame();
    } catch (e) {
      osdParsed = null;
      osdFile = null;
      osdError = e?.message || 'Failed to parse .osd file';
    }
  }

  async function loadSrtFile(file) {
    srtError = '';
    try {
      const txt = await file.text();
      srtParsed = parseSrt(txt);
      srtFile = file;
      drawCurrentFrame();
    } catch (e) {
      srtParsed = null;
      srtFile = null;
      srtError = e?.message || 'Failed to parse .srt file';
    }
  }

  async function handleFiles(fileList) {
    if (exporting || !fileList || fileList.length === 0) return;
    const videos = [];
    const sidecars = [];
    for (const f of fileList) {
      const low = f.name.toLowerCase();
      if (low.endsWith('.mp4') || low.endsWith('.m4v') || low.endsWith('.mov')) videos.push(f);
      else if (low.endsWith('.osd') || low.endsWith('.srt')) sidecars.push(f);
    }
    for (const f of videos) await loadVideoFile(f);
    for (const f of sidecars) {
      if (f.name.toLowerCase().endsWith('.osd')) await loadOsdFile(f);
      else await loadSrtFile(f);
    }
  }

  function onFileInput(e) {
    handleFiles(e.target.files);
    e.target.value = '';
  }

  function pointerToTime(clientX) {
    if (!timelineEl || duration <= 0) return 0;
    const rect = timelineEl.getBoundingClientRect();
    const frac = Math.max(0, Math.min(1, (clientX - rect.left) / Math.max(1, rect.width)));
    return frac * duration;
  }

  function startTimelineDrag(kind, e) {
    if (!videoReady || exporting) return;
    e.stopPropagation();
    e.preventDefault();
    activeDrag = kind;
    if (playing) togglePlay();
    const t = pointerToTime(e.clientX);
    if (kind === 'start') { setTrimIn(t); seekTo(trimStart); }
    else if (kind === 'end') { setTrimOut(t); seekTo(trimEnd); }
    else seekTo(t);
  }

  function onWindowPointerMove(e) {
    if (!activeDrag) return;
    const t = pointerToTime(e.clientX);
    if (activeDrag === 'start') { setTrimIn(t); seekTo(trimStart); }
    else if (activeDrag === 'end') { setTrimOut(t); seekTo(trimEnd); }
    else seekTo(t);
  }

  function onWindowPointerUp() {
    activeDrag = null;
  }

  function onKeyDown(e) {
    const tag = e.target?.tagName;
    if (tag === 'INPUT' || tag === 'SELECT' || tag === 'TEXTAREA') return;
    if (!videoReady || exporting) return;
    if (e.code === 'Space') { e.preventDefault(); togglePlay(); }
    else if (e.code === 'ArrowLeft') { e.preventDefault(); stepFrame(-1); }
    else if (e.code === 'ArrowRight') { e.preventDefault(); stepFrame(1); }
    else if (e.key === 'i' || e.key === 'I') { e.preventDefault(); setTrimIn(); }
    else if (e.key === 'o' || e.key === 'O') { e.preventDefault(); setTrimOut(); }
  }

  function triggerDownload(url, filename) {
    const a = document.createElement('a');
    a.href = url;
    a.download = filename;
    document.body.appendChild(a);
    a.click();
    a.remove();
  }

  async function startExport() {
    if (!demuxed || exporting || demuxLoading) return;
    exporting = true;
    exportError = '';
    exportSummary = '';
    if (exportDoneUrl) {
      URL.revokeObjectURL(exportDoneUrl);
      exportDoneUrl = '';
    }
    if (playing) togglePlay();
    exportProgress = { phase: 'starting', percent: 0, framesDone: 0, totalFrames: 0, fps: 0 };
    exportAbort = new AbortController();
    const sourceVideoName = videoFile?.name || 'mabur_dvr';

    try {
      const res = await transcodeDvr({
        demuxed,
        trimStartUs: Math.round(trimStart * 1_000_000),
        trimEndUs: Math.round(trimEnd * 1_000_000),
        bitrateMbps,
        codecPreference,
        upscale1440,
        colortrans,
        showOsd: showOsd && !!osdParsed,
        osdParsed,
        osdAtlas,
        osdGrid: activeGrid,
        showSrt: showSrt && !!srtParsed,
        srtParsed,
        srtPosition,
        signal: exportAbort.signal,
        onProgress: (p) => { exportProgress = p; },
      });

      const stem = baseStem(sourceVideoName);
      const ctTag = colortrans ? '_ct' : '';
      const scaleTag = res.upscaled ? '_1440p' : '';
      exportDoneName = `${stem}_render${ctTag}${scaleTag}.mp4`;
      exportDoneUrl = URL.createObjectURL(res.blob);
      exportSummary = `${res.codecLabel} · ${res.outputWidth}×${res.outputHeight} · ${res.framesEncoded} frames${res.framesSkipped ? ` (${res.framesSkipped} skipped)` : ''} · ${fmtBytes(res.byteLength)} in ${(res.elapsedMs / 1000).toFixed(1)}s`;
      triggerDownload(exportDoneUrl, exportDoneName);
    } catch (e) {
      if (e?.name === 'AbortError') {
        exportError = 'Export cancelled';
      } else {
        exportError = e?.message || 'Transcode failed';
      }
    } finally {
      exporting = false;
      exportAbort = null;
    }
  }

  function cancelExport() {
    exportAbort?.abort();
  }

  // Redraw preview whenever render controls or loaded sidecars change.
  $effect(() => {
    void colortrans;
    void showOsd;
    void activeGrid;
    void osdAtlas;
    void osdParsed;
    void showSrt;
    void srtPosition;
    void srtParsed;
    if (!playing) drawCurrentFrame();
  });

  // Re-probe encoder when codec preference, bitrate, resolution, or upscale toggle changes.
  $effect(() => {
    void codecPreference;
    void bitrateMbps;
    void upscale1440;
    void demuxed;
    refreshCodecProbe();
  });

  onMount(async () => {
    try {
      fontList = await loadFontList(fetch, document.baseURI);
    } catch {
      // Keep default font entry if manifest fetch fails.
    }
    await loadAtlasFor(fontId);
    await refreshCodecProbe();
    try {
      await document.fonts?.ready;
      drawCurrentFrame();
    } catch {
      // Ignore font readiness check failures.
    }
  });

  onDestroy(() => {
    cancelAnimationFrame(wcRaf);
    if (videoEl && rvfcId && typeof videoEl.cancelVideoFrameCallback === 'function') {
      videoEl.cancelVideoFrameCallback(rvfcId);
    }
    if (videoUrl) URL.revokeObjectURL(videoUrl);
    if (exportDoneUrl) URL.revokeObjectURL(exportDoneUrl);
    osdAtlas?.close?.();
    compositor.dispose();
  });
</script>

<svelte:window
  onpointermove={onWindowPointerMove}
  onpointerup={onWindowPointerUp}
  onkeydown={onKeyDown}
/>

<div
  class="studio"
  role="region"
  aria-label="mabur DVR render studio"
  ondragover={(e) => { e.preventDefault(); if (!exporting) dragOver = true; }}
  ondragleave={(e) => { if (e.currentTarget === e.target) dragOver = false; }}
  ondrop={(e) => { e.preventDefault(); dragOver = false; if (!exporting) handleFiles(e.dataTransfer?.files); }}
>
  <header class="topbar">
    <div class="brand">
      <span class="brand-name">mabur</span>
      <span class="tag tag-accent">DVR Render</span>
    </div>
    <div class="topbar-meta">
      {#if probingCodec}
        <span class="tag tag-neutral mono">probing encoder…</span>
      {:else if probedCodec}
        <span class="tag tag-outline mono" title={probedCodec.config.codec}>{probedCodec.label}</span>
      {:else}
        <span class="tag tag-neutral mono">WebCodecs unavailable</span>
      {/if}
      <a class="btn btn-secondary btn-sm" href="./index.html">Web GS</a>
    </div>
  </header>

  <main class="workspace">
    <section class="stage-col">
      <div class="viewport" class:drag-active={dragOver}>
        <video
          bind:this={videoEl}
          class="hidden-video"
          muted
          playsinline
          preload="auto"
          onloadeddata={() => { useWcFallback = false; drawCurrentFrame(); }}
          onseeked={() => { if (!useWcFallback) { currentTime = videoEl.currentTime; drawCurrentFrame(); } }}
          ontimeupdate={() => { if (!useWcFallback && !playing) { currentTime = videoEl.currentTime; drawCurrentFrame(); } }}
          onerror={() => {
            if (demuxed) {
              useWcFallback = true;
              decodeWcFrameAt(currentTime);
            }
          }}
        ></video>

        {#if videoReady}
          <canvas bind:this={previewCanvas} class="preview-canvas"></canvas>
          {#if useWcFallback}
            <div class="preview-badge mono">WebCodecs preview</div>
          {/if}
        {:else}
          <label class="dropzone">
            <input type="file" multiple accept=".mp4,.m4v,.mov,.osd,.srt" onchange={onFileInput} hidden />
            <div class="dropzone-title">Drop flight files here or click to open</div>
            <div class="dropzone-sub text-muted">
              Accepts <span class="mono">.mp4</span> + companion <span class="mono">.osd</span> and <span class="mono">.srt</span> together
            </div>
            {#if demuxLoading}
              <div class="dropzone-status mono">Parsing MP4 container…</div>
            {:else if demuxError}
              <div class="dropzone-err">{demuxError}</div>
            {/if}
          </label>
        {/if}
      </div>

      <div class="timeline-card">
        <div
          bind:this={timelineEl}
          class="trim-track"
          class:disabled={!videoReady || exporting}
          role="slider"
          aria-label="Timeline scrubber"
          aria-valuemin={0}
          aria-valuemax={duration}
          aria-valuenow={currentTime}
          tabindex="0"
          onpointerdown={(e) => startTimelineDrag('head', e)}
        >
          {#if videoReady}
            {@const pStart = (trimStart / duration) * 100}
            {@const pEnd = (trimEnd / duration) * 100}
            {@const pHead = (currentTime / duration) * 100}
            <div class="trim-dim" style:left="0%" style:width="{pStart}%"></div>
            <div class="trim-dim" style:left="{pEnd}%" style:width="{100 - pEnd}%"></div>
            <div class="trim-active" style:left="{pStart}%" style:width="{Math.max(0, pEnd - pStart)}%"></div>
            <div class="playhead" style:left="{pHead}%"></div>
            <button
              type="button"
              class="handle handle-in"
              style:left="{pStart}%"
              aria-label="Trim start handle"
              onpointerdown={(e) => startTimelineDrag('start', e)}
            ></button>
            <button
              type="button"
              class="handle handle-out"
              style:left="{pEnd}%"
              aria-label="Trim end handle"
              onpointerdown={(e) => startTimelineDrag('end', e)}
            ></button>
          {/if}
        </div>

        <div class="transport">
          <div class="transport-left">
            <button type="button" class="btn btn-primary btn-sm" disabled={!videoReady || exporting} onclick={togglePlay}>
              {playing ? 'Pause' : 'Play'}
            </button>
            <button type="button" class="btn btn-secondary btn-sm" disabled={!videoReady || exporting} onclick={() => stepFrame(-1)} title="Previous frame (Left arrow)">
              -1f
            </button>
            <button type="button" class="btn btn-secondary btn-sm" disabled={!videoReady || exporting} onclick={() => stepFrame(1)} title="Next frame (Right arrow)">
              +1f
            </button>
            <span class="timecode mono num">
              {fmtTime(currentTime)} <span class="text-muted">/ {fmtTime(duration)}</span>
            </span>
          </div>

          <div class="transport-right">
            <button type="button" class="btn btn-secondary btn-sm" disabled={!videoReady || exporting} onclick={() => setTrimIn()} title="Set trim start (I)">
              Set In
            </button>
            <button type="button" class="btn btn-secondary btn-sm" disabled={!videoReady || exporting} onclick={() => setTrimOut()} title="Set trim end (O)">
              Set Out
            </button>
            <button
              type="button"
              class="btn btn-ghost btn-sm"
              disabled={!videoReady || exporting || (trimStart === 0 && trimEnd === duration)}
              onclick={resetTrim}
            >
              Reset
            </button>
            <span class="trim-readout mono num text-muted">
              {fmtTime(trimStart)} → {fmtTime(trimEnd)} ({fmtTime(trimDuration)})
            </span>
          </div>
        </div>
      </div>
    </section>

    <aside class="sidebar scroll-thin">
      <fieldset class="export-lock" disabled={exporting}>
        <section class="panel-group">
        <div class="panel-head">
          <h6>Files</h6>
          <label class="btn btn-secondary btn-sm">
            <input type="file" multiple accept=".mp4,.m4v,.mov,.osd,.srt" onchange={onFileInput} hidden />
            Open files…
          </label>
        </div>

        <div class="file-row">
          <div class="file-info">
            <span class="file-kind mono">MP4</span>
            <span class="file-name">{videoFile ? videoFile.name : 'No video selected'}</span>
          </div>
          {#if demuxed}
            <div class="file-sub mono text-muted">
              {demuxed.width}×{demuxed.height} · {demuxed.fps} fps · {demuxed.codec}
            </div>
          {:else if demuxError}
            <div class="file-err">{demuxError}</div>
          {/if}
        </div>

        <div class="file-row">
          <div class="file-info">
            <span class="file-kind mono">OSD</span>
            <span class="file-name">{osdFile ? osdFile.name : 'Optional .osd'}</span>
            {#if osdFile}
              <button type="button" class="btn btn-ghost btn-xs" onclick={() => { osdFile = null; osdParsed = null; osdError = ''; }}>Clear</button>
            {/if}
          </div>
          {#if osdParsed}
            <div class="file-sub mono text-muted">
              {osdParsed.fcId} · {osdParsed.frames.length} frames · {osdParsed.detectedGrid.label}
            </div>
          {:else if osdError}
            <div class="file-err">{osdError}</div>
          {/if}
        </div>

        <div class="file-row">
          <div class="file-info">
            <span class="file-kind mono">SRT</span>
            <span class="file-name">{srtFile ? srtFile.name : 'Optional .srt'}</span>
            {#if srtFile}
              <button type="button" class="btn btn-ghost btn-xs" onclick={() => { srtFile = null; srtParsed = null; srtError = ''; }}>Clear</button>
            {/if}
          </div>
          {#if srtParsed}
            <div class="file-sub mono text-muted">
              {srtParsed.cues.length} link cues
            </div>
          {:else if srtError}
            <div class="file-err">{srtError}</div>
          {/if}
        </div>
      </section>

      <section class="panel-group">
        <h6>Color &amp; Overlays</h6>

        <label class="check-row">
          <input type="checkbox" bind:checked={colortrans} />
          <span>Reverse colortrans</span>
        </label>

        <div class="control-block">
          <label class="check-row">
            <input type="checkbox" bind:checked={showOsd} />
            <span>Burn OSD</span>
            {#if showOsd && osdParsed && !currentOsdFrame}
              <span class="mono text-muted hint">(no frame at cursor)</span>
            {/if}
          </label>
          <div class="grid-two">
            <div class="field">
              <label for="osd-font">OSD Font</label>
              <select
                id="osd-font"
                class="input"
                bind:value={fontId}
                onchange={() => loadAtlasFor(fontId)}
              >
                {#each fontList as f}
                  <option value={f.id}>{f.name}</option>
                {/each}
              </select>
            </div>
            <div class="field">
              <label for="osd-grid">Grid</label>
              <select id="osd-grid" class="input" bind:value={gridPreset}>
                {#each OSD_GRIDS as g}
                  <option value={g.id}>
                    {g.id === 'auto' && osdParsed ? `Auto (${osdParsed.detectedGrid.label})` : g.label}
                  </option>
                {/each}
              </select>
            </div>
          </div>
          {#if atlasError}
            <div class="file-err">{atlasError}</div>
          {/if}
        </div>

        <div class="control-block">
          <label class="check-row">
            <input type="checkbox" bind:checked={showSrt} />
            <span>Burn SRT link stats</span>
            {#if showSrt && srtParsed && !currentSrtCue}
              <span class="mono text-muted hint">(idle)</span>
            {/if}
          </label>
          <div class="seg full-w">
            <label class="seg-opt">
              <input type="radio" name="srt-pos" value="bottom" bind:group={srtPosition} />
              <span>Bottom</span>
            </label>
            <label class="seg-opt">
              <input type="radio" name="srt-pos" value="top" bind:group={srtPosition} />
              <span>Top</span>
            </label>
          </div>
        </div>
      </section>
      </fieldset>

      <section class="panel-group panel-last">
        <fieldset class="export-lock" disabled={exporting}>
          <h6>Hardware Transcode</h6>

          <div class="field">
            <label for="codec-pref">Codec priority</label>
            <select id="codec-pref" class="input" bind:value={codecPreference}>
              <option value="auto">Auto (H.265 if available, else H.264)</option>
              <option value="h265">H.265 / HEVC only</option>
              <option value="h264">H.264 / AVC only</option>
            </select>
          </div>

          <div class="control-block">
            <label class="check-row">
              <input type="checkbox" bind:checked={upscale1440} />
              <span>Upscale to 1440p (YouTube HQ codec)</span>
            </label>
            {#if demuxed}
              <div class="file-sub mono text-muted">
                {#if outputDims.upscaled}
                  {demuxed.width}×{demuxed.height} → {outputDims.width}×{outputDims.height}
                {:else}
                  native {outputDims.width}×{outputDims.height}
                {/if}
              </div>
            {/if}
          </div>

          <div class="field">
            <div class="label-row">
              <label for="bitrate-range">Target bitrate</label>
              <span class="mono num">{bitrateMbps} Mbps · ~{estimatedSizeMb} MB</span>
            </div>
            <div class="bitrate-row">
              <input
                id="bitrate-range"
                class="slider"
                type="range"
                min="2"
                max="80"
                step="1"
                bind:value={bitrateMbps}
              />
              <input
                aria-label="Bitrate Mbps"
                class="input bitrate-num mono num"
                type="number"
                min="1"
                max="150"
                step="1"
                bind:value={bitrateMbps}
              />
            </div>
          </div>
        </fieldset>

        {#if exporting && exportProgress}
          <div class="progress-box">
            <div class="progress-bar">
              <div class="progress-fill" style:width="{exportProgress.percent}%"></div>
            </div>
            <div class="progress-meta mono num text-muted">
              <span>{exportProgress.percent}% · {exportProgress.framesDone}/{exportProgress.totalFrames}</span>
              <span>{exportProgress.fps ? `${exportProgress.fps.toFixed(1)} fps` : ''}</span>
            </div>
          </div>
          <button type="button" class="btn btn-secondary btn-block" onclick={cancelExport}>
            Cancel Export
          </button>
        {:else}
          <button
            type="button"
            class="btn btn-primary btn-block"
            disabled={!videoReady || !probedCodec || demuxLoading}
            onclick={startExport}
          >
            Export {probedCodec ? probedCodec.codecFamily : 'MP4'}
          </button>
        {/if}

        {#if exportSummary}
          <div class="export-ok mono">
            <div>{exportSummary}</div>
            {#if exportDoneUrl}
              <a href={exportDoneUrl} download={exportDoneName}>Download {exportDoneName}</a>
            {/if}
          </div>
        {/if}
        {#if exportError}
          <div class="file-err">{exportError}</div>
        {/if}
      </section>
    </aside>
  </main>
</div>

<style>
  .studio {
    display: flex;
    flex-direction: column;
    height: 100%;
    background: var(--color-bg);
    color: var(--color-text);
  }

  .topbar {
    flex: none;
    display: flex;
    align-items: center;
    justify-content: space-between;
    padding: var(--space-2) var(--space-4);
    border-bottom: 1px solid var(--color-divider);
    background: color-mix(in srgb, var(--color-surface) 75%, var(--color-bg));
  }

  .brand {
    display: flex;
    align-items: center;
    gap: var(--space-2);
  }

  .brand-name {
    font-weight: 500;
    font-size: 16px;
    letter-spacing: -0.01em;
  }

  .topbar-meta {
    display: flex;
    align-items: center;
    gap: var(--space-2);
  }

  .workspace {
    flex: 1;
    min-height: 0;
    display: grid;
    grid-template-columns: minmax(0, 1fr) 340px;
  }

  .stage-col {
    display: flex;
    flex-direction: column;
    min-width: 0;
    min-height: 0;
    padding: var(--space-3);
    gap: var(--space-3);
  }

  .viewport {
    position: relative;
    flex: 1;
    min-height: 0;
    display: flex;
    align-items: center;
    justify-content: center;
    background: #0c0d13;
    border: 1px solid var(--color-divider);
    border-radius: var(--radius-md);
    overflow: hidden;
  }

  .viewport.drag-active {
    border-color: var(--color-accent);
    box-shadow: inset 0 0 0 2px color-mix(in srgb, var(--color-accent) 45%, transparent);
  }

  .hidden-video {
    position: absolute;
    width: 1px;
    height: 1px;
    opacity: 0;
    pointer-events: none;
  }

  .preview-canvas {
    max-width: 100%;
    max-height: 100%;
    width: auto;
    height: auto;
    object-fit: contain;
    display: block;
  }

  .preview-badge {
    position: absolute;
    top: 10px;
    right: 10px;
    font-size: 11px;
    padding: 2px 8px;
    border-radius: var(--radius-sm);
    background: rgba(14, 16, 22, 0.78);
    border: 1px solid var(--color-divider);
  }

  .dropzone {
    display: flex;
    flex-direction: column;
    align-items: center;
    justify-content: center;
    text-align: center;
    gap: var(--space-2);
    width: 100%;
    height: 100%;
    padding: var(--space-6);
    cursor: pointer;
  }

  .dropzone-title {
    font-size: 16px;
    font-weight: 500;
  }

  .dropzone-sub {
    font-size: 13px;
  }

  .dropzone-status {
    margin-top: var(--space-2);
    font-size: 12px;
    color: var(--color-accent);
  }

  .dropzone-err {
    margin-top: var(--space-2);
    font-size: 12px;
    color: var(--color-status-critical, #e5484d);
  }

  .timeline-card {
    flex: none;
    display: flex;
    flex-direction: column;
    gap: var(--space-2);
    padding: var(--space-3);
    background: var(--color-surface);
    border: 1px solid var(--color-divider);
    border-radius: var(--radius-md);
  }

  .trim-track {
    position: relative;
    height: 26px;
    border-radius: var(--radius-sm);
    background: color-mix(in srgb, var(--color-bg) 85%, transparent);
    border: 1px solid var(--color-divider);
    cursor: pointer;
    user-select: none;
    touch-action: none;
  }

  .trim-track.disabled {
    opacity: 0.45;
    pointer-events: none;
  }

  .trim-dim {
    position: absolute;
    top: 0;
    bottom: 0;
    background: rgba(0, 0, 0, 0.48);
    pointer-events: none;
  }

  .trim-active {
    position: absolute;
    top: 0;
    bottom: 0;
    background: color-mix(in srgb, var(--color-accent) 22%, transparent);
    border-top: 2px solid var(--color-accent);
    border-bottom: 2px solid var(--color-accent);
    pointer-events: none;
  }

  .playhead {
    position: absolute;
    top: -2px;
    bottom: -2px;
    width: 2px;
    background: #ffffff;
    transform: translateX(-1px);
    pointer-events: none;
    z-index: 2;
  }

  .handle {
    position: absolute;
    top: -3px;
    bottom: -3px;
    width: 10px;
    padding: 0;
    border: 1px solid #fff;
    border-radius: 3px;
    background: var(--color-accent);
    transform: translateX(-5px);
    cursor: ew-resize;
    z-index: 3;
  }

  .transport {
    display: flex;
    flex-wrap: wrap;
    align-items: center;
    justify-content: space-between;
    gap: var(--space-2);
  }

  .transport-left,
  .transport-right {
    display: flex;
    flex-wrap: wrap;
    align-items: center;
    gap: 6px;
  }

  .timecode,
  .trim-readout {
    font-size: 12px;
  }

  .sidebar {
    overflow-y: auto;
    border-left: 1px solid var(--color-divider);
    background: color-mix(in srgb, var(--color-surface) 55%, var(--color-bg));
    padding: 0 var(--space-4) var(--space-4);
  }

  .export-lock {
    border: 0;
    padding: 0;
    margin: 0;
    min-width: 0;
    display: flex;
    flex-direction: column;
    gap: inherit;
  }

  .export-lock:disabled {
    opacity: 0.6;
  }

  .export-lock:disabled label.btn {
    pointer-events: none;
    opacity: 0.65;
  }

  .panel-group {
    display: flex;
    flex-direction: column;
    gap: var(--space-3);
    padding: var(--space-4) 0;
    background: var(--rule-h);
  }

  .panel-last {
    background: none;
  }

  .panel-head {
    display: flex;
    align-items: center;
    justify-content: space-between;
  }

  .panel-head h6,
  .panel-group > h6 {
    margin: 0;
  }

  .file-row {
    display: flex;
    flex-direction: column;
    gap: 3px;
    padding: 7px 9px;
    border-radius: var(--radius-sm);
    background: color-mix(in srgb, var(--color-bg) 60%, transparent);
    border: 1px solid var(--color-divider);
  }

  .file-info {
    display: flex;
    align-items: center;
    gap: 8px;
    min-width: 0;
  }

  .file-kind {
    flex: none;
    font-size: 11px;
    padding: 1px 6px;
    border-radius: 3px;
    background: var(--color-neutral-800);
    color: var(--color-neutral-100);
  }

  .file-name {
    flex: 1;
    min-width: 0;
    overflow: hidden;
    text-overflow: ellipsis;
    white-space: nowrap;
    font-size: 13px;
  }

  .file-sub {
    font-size: 11px;
  }

  .file-err {
    font-size: 12px;
    color: var(--color-status-critical, #e5484d);
  }

  .control-block {
    display: flex;
    flex-direction: column;
    gap: var(--space-2);
  }

  .check-row {
    display: flex;
    align-items: center;
    gap: 8px;
    cursor: pointer;
    font-size: 14px;
  }

  .check-row input[type='checkbox'] {
    width: 16px;
    height: 16px;
    accent-color: var(--color-accent);
    margin: 0;
  }

  .hint {
    font-size: 11px;
  }

  .grid-two {
    display: grid;
    grid-template-columns: 1fr 1fr;
    gap: var(--space-2);
  }

  .full-w {
    width: 100%;
  }

  .label-row {
    display: flex;
    align-items: center;
    justify-content: space-between;
    font-size: 12px;
    margin-bottom: 5px;
    color: color-mix(in srgb, var(--color-text) 70%, transparent);
  }

  .label-row label {
    margin: 0;
  }

  .bitrate-row {
    display: flex;
    align-items: center;
    gap: var(--space-2);
  }

  .slider {
    flex: 1;
    accent-color: var(--color-accent);
  }

  .bitrate-num {
    width: 72px;
    text-align: right;
  }

  .progress-box {
    display: flex;
    flex-direction: column;
    gap: 5px;
  }

  .progress-bar {
    height: 8px;
    border-radius: 4px;
    overflow: hidden;
    background: var(--color-neutral-900);
    border: 1px solid var(--color-divider);
  }

  .progress-fill {
    height: 100%;
    background: var(--color-accent);
    transition: width 80ms linear;
  }

  .progress-meta {
    display: flex;
    justify-content: space-between;
    font-size: 11px;
  }

  .export-ok {
    display: flex;
    flex-direction: column;
    gap: 4px;
    font-size: 12px;
    padding: 8px 10px;
    border-radius: var(--radius-sm);
    background: color-mix(in srgb, var(--color-accent) 12%, transparent);
    border: 1px solid var(--color-accent);
  }

  .btn-sm {
    padding: 4px 10px;
    font-size: 12px;
  }

  .btn-xs {
    padding: 2px 6px;
    font-size: 11px;
  }

  @media (max-width: 900px) {
    .workspace {
      grid-template-columns: 1fr;
      grid-template-rows: minmax(260px, 1fr) auto;
      overflow-y: auto;
    }
    .sidebar {
      border-left: 0;
      border-top: 1px solid var(--color-divider);
      overflow-y: visible;
    }
  }
</style>

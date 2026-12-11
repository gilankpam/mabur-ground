// Hardware-preferred WebCodecs DVR transcoder (H.265 if available, else H.264).
import { DvrCompositor } from './dvr_render.js';
import { osdFrameAt } from './dvr_osd_parse.js';
import { srtCueAt } from './dvr_srt_parse.js';
import { selectTrimSamples } from './mp4_demux.js';
import { Mp4Muxer } from './mp4_mux.js';

export function resolveOutputDimensions(srcWidth, srcHeight, upscale1440 = false) {
  const safeW = Math.max(2, Math.round(srcWidth || 0) & ~1);
  const safeH = Math.max(2, Math.round(srcHeight || 0) & ~1);
  if (upscale1440 && safeH < 1440) {
    const outH = 1440;
    const outW = Math.max(2, Math.round((safeW * outH) / safeH / 2) * 2);
    return { width: outW, height: outH, upscaled: true };
  }
  return { width: safeW, height: safeH, upscaled: false };
}

function pickHevcLevel(width, height, fps) {
  const macroRate = width * height * Math.max(1, fps);
  // Level 4.1 (~133M samples/s), 5.0 (~267M), 5.1 (~534M), 5.2 (~1069M)
  if (width <= 1920 && height <= 1080 && fps <= 62) return 'L123';
  if (macroRate <= 267_386_880) return 'L150';
  if (macroRate <= 534_773_760) return 'L153';
  return 'L156';
}

function pickAvcLevelHex(width, height, fps) {
  const mbsPerSec = Math.ceil(width / 16) * Math.ceil(height / 16) * Math.max(1, fps);
  if (mbsPerSec <= 522240 && width <= 1920 && height <= 1080) return '2A'; // 4.2 (1080p60)
  if (mbsPerSec <= 983040) return '33';                                     // 5.1 (4K30/2.7K60)
  return '34';                                                              // 5.2 (4K60)
}

export function buildEncoderCandidates({ width, height, fps = 60, bitrateBps = 20_000_000, preference = 'auto' }) {
  const w = Math.max(2, Math.round(width) & ~1);
  const h = Math.max(2, Math.round(height) & ~1);
  const f = Math.max(1, Math.min(240, Math.round(fps || 60)));
  const bitrate = Math.max(500_000, Math.round(bitrateBps));

  const hevcLvl = pickHevcLevel(w, h, f);
  const avcLvl = pickAvcLevelHex(w, h, f);

  const hevcStrings = [...new Set([
    `hvc1.1.6.${hevcLvl}.B0`,
    `hev1.1.6.${hevcLvl}.B0`,
    'hvc1.1.6.L120.B0',
    'hvc1.1.6.L150.B0',
    'hev1.1.6.L150.B0',
  ])];

  const avcStrings = [...new Set([
    `avc1.6400${avcLvl}`, // High
    `avc1.4D00${avcLvl}`, // Main
    `avc1.4200${avcLvl}`, // Baseline
    'avc1.640033',
    'avc1.64002A',
    'avc1.4D002A',
  ])];

  const makeHevc = (hw) => hevcStrings.map((codec) => ({
    codecFamily: 'H.265',
    containerCodec: 'hvc1',
    hardware: hw === 'prefer-hardware',
    label: hw === 'prefer-hardware' ? 'H.265 (HW)' : 'H.265 (SW)',
    config: {
      codec,
      width: w,
      height: h,
      bitrate,
      bitrateMode: 'variable',
      framerate: f,
      hardwareAcceleration: hw,
      latencyMode: 'quality',
      hevc: { format: 'hevc' },
    },
  }));

  const makeAvc = (hw) => avcStrings.map((codec) => ({
    codecFamily: 'H.264',
    containerCodec: 'avc1',
    hardware: hw === 'prefer-hardware',
    label: hw === 'prefer-hardware' ? 'H.264 (HW)' : 'H.264 (SW)',
    config: {
      codec,
      width: w,
      height: h,
      bitrate,
      bitrateMode: 'variable',
      framerate: f,
      hardwareAcceleration: hw,
      latencyMode: 'quality',
      avc: { format: 'avc' },
    },
  }));

  if (preference === 'h265') {
    return [...makeHevc('prefer-hardware'), ...makeHevc('no-preference')];
  }
  if (preference === 'h264') {
    return [...makeAvc('prefer-hardware'), ...makeAvc('no-preference')];
  }
  return [
    ...makeHevc('prefer-hardware'),
    ...makeAvc('prefer-hardware'),
    ...makeHevc('no-preference'),
    ...makeAvc('no-preference'),
  ];
}

export async function probeEncoder({ width, height, fps = 60, bitrateBps = 20_000_000, preference = 'auto' }) {
  if (typeof VideoEncoder === 'undefined' || typeof VideoEncoder.isConfigSupported !== 'function') {
    return null;
  }
  const candidates = buildEncoderCandidates({ width, height, fps, bitrateBps, preference });
  for (const cand of candidates) {
    try {
      const res = await VideoEncoder.isConfigSupported(cand.config);
      if (res?.supported) {
        return {
          ...cand,
          config: res.config || cand.config,
        };
      }
    } catch {
      // Try next candidate if the browser rejects codec syntax or parameter combination.
    }
  }
  return null;
}

function createWorkCanvas(width, height) {
  if (typeof OffscreenCanvas !== 'undefined') return new OffscreenCanvas(width, height);
  const c = document.createElement('canvas');
  c.width = width;
  c.height = height;
  return c;
}

function sleep(ms) {
  return new Promise((r) => setTimeout(r, ms));
}

export async function transcodeDvr({
  demuxed,
  trimStartUs = 0,
  trimEndUs = Infinity,
  bitrateMbps = 20,
  codecPreference = 'auto',
  upscale1440 = false,
  colortrans = false,
  showOsd = true,
  osdParsed = null,
  osdAtlas = null,
  osdGrid = null,
  showSrt = true,
  srtParsed = null,
  srtPosition = 'bottom',
  signal = null,
  onProgress = null,
}) {
  if (typeof VideoDecoder === 'undefined' || typeof VideoEncoder === 'undefined') {
    throw new Error('WebCodecs API (VideoDecoder / VideoEncoder) is not available in this browser');
  }
  if (!demuxed || !demuxed.samples || demuxed.samples.length === 0) {
    throw new Error('No demuxed video samples available');
  }

  const width = demuxed.width;
  const height = demuxed.height;
  const { width: outW, height: outH, upscaled } = resolveOutputDimensions(width, height, upscale1440);
  const bitrateBps = Math.max(500_000, Math.round(bitrateMbps * 1_000_000));
  const probed = await probeEncoder({
    width: outW,
    height: outH,
    fps: demuxed.fps || 60,
    bitrateBps,
    preference: codecPreference,
  });
  if (!probed) {
    throw new Error('No supported H.265 or H.264 WebCodecs VideoEncoder configuration found');
  }

  const decCfg = {
    codec: demuxed.codec,
    codedWidth: width,
    codedHeight: height,
    hardwareAcceleration: 'prefer-hardware',
    ...(demuxed.description ? { description: demuxed.description } : {}),
  };
  const decSup = await VideoDecoder.isConfigSupported(decCfg);
  if (!decSup?.supported) {
    throw new Error(`Browser VideoDecoder cannot decode ${demuxed.codec}`);
  }

  const { decodeStartIdx, decodeEndIdx, estimatedOutputFrames } = selectTrimSamples(
    demuxed.samples,
    trimStartUs,
    trimEndUs,
  );

  const canvas = createWorkCanvas(outW, outH);
  const ctx = canvas.getContext('2d', { alpha: false, desynchronized: true });
  const compositor = new DvrCompositor();
  const muxer = new Mp4Muxer({
    width: outW,
    height: outH,
    codecType: probed.containerCodec,
  });

  const startMs = performance.now();
  const defaultFrameDurUs = Math.max(1000, Math.round(1_000_000 / (demuxed.fps || 60)));
  let firstOutPtsUs = null;
  let lastOutPtsUs = -1;
  let lastKeyPtsUs = -1;
  let framesOut = 0;
  let fatalErr = null;

  const encoder = new VideoEncoder({
    output(chunk, meta) {
      const buf = new Uint8Array(chunk.byteLength);
      chunk.copyTo(buf);
      const desc = meta?.decoderConfig?.description
        ? new Uint8Array(meta.decoderConfig.description)
        : null;
      muxer.addSample(
        buf,
        chunk.timestamp,
        chunk.duration || defaultFrameDurUs,
        chunk.type === 'key',
        desc,
      );
    },
    error(e) {
      fatalErr = e instanceof Error ? e : new Error(String(e));
    },
  });
  encoder.configure(probed.config);

  const decoder = new VideoDecoder({
    output(frame) {
      try {
        if (fatalErr || signal?.aborted) return;
        const ptsUs = frame.timestamp;
        if (ptsUs < trimStartUs - 500 || ptsUs > trimEndUs + 500) {
          return;
        }
        if (firstOutPtsUs === null) firstOutPtsUs = ptsUs;
        let outPtsUs = Math.max(0, ptsUs - firstOutPtsUs);
        if (outPtsUs <= lastOutPtsUs) {
          outPtsUs = lastOutPtsUs + 1;
        }
        lastOutPtsUs = outPtsUs;

        const sourceMs = ptsUs / 1000;
        const osdFrame = showOsd && osdParsed ? osdFrameAt(osdParsed, sourceMs) : null;
        const srtCue = showSrt && srtParsed ? srtCueAt(srtParsed, sourceMs) : null;

        compositor.drawFrame(ctx, outW, outH, frame, {
          colortrans,
          showOsd,
          osdFrame,
          osdAtlas,
          osdGrid,
          showSrt,
          srtCue,
          srtPosition,
          srtMaxCards: srtParsed?.maxCards || 1,
        });

        const durUs = frame.duration && frame.duration > 0 ? frame.duration : defaultFrameDurUs;
        const keyFrame = framesOut === 0 || outPtsUs - lastKeyPtsUs >= 2_000_000;
        if (keyFrame) lastKeyPtsUs = outPtsUs;

        const outFrame = new VideoFrame(canvas, { timestamp: outPtsUs, duration: durUs });
        try {
          encoder.encode(outFrame, { keyFrame });
        } finally {
          outFrame.close();
        }
        framesOut++;

        if (onProgress) {
          const elapsedSec = Math.max(0.001, (performance.now() - startMs) / 1000);
          const fpsActual = framesOut / elapsedSec;
          const pct = Math.min(99, Math.round((framesOut / estimatedOutputFrames) * 100));
          const remFrames = Math.max(0, estimatedOutputFrames - framesOut);
          const etaSec = fpsActual > 0 ? remFrames / fpsActual : 0;
          onProgress({
            phase: 'encoding',
            framesDone: framesOut,
            totalFrames: estimatedOutputFrames,
            percent: pct,
            fps: fpsActual,
            realtimeFactor: (outPtsUs / 1_000_000) / elapsedSec,
            etaSec,
            codecLabel: probed.label,
          });
        }
      } catch (e) {
        fatalErr = e instanceof Error ? e : new Error(String(e));
      } finally {
        frame.close();
      }
    },
    error(e) {
      fatalErr = e instanceof Error ? e : new Error(String(e));
    },
  });
  decoder.configure(decSup.config || decCfg);

  try {
    for (let i = decodeStartIdx; i <= decodeEndIdx; i++) {
      if (signal?.aborted) throw new DOMException('Transcode cancelled', 'AbortError');
      if (fatalErr) throw fatalErr;

      // Apply backpressure so decoded/encoded frame queues stay bounded in GPU/RAM.
      while (decoder.decodeQueueSize >= 8 || encoder.encodeQueueSize >= 8) {
        if (signal?.aborted) throw new DOMException('Transcode cancelled', 'AbortError');
        if (fatalErr) throw fatalErr;
        await sleep(8);
      }

      const s = demuxed.samples[i];
      const payload = await demuxed.readSample(i);
      const chunk = new EncodedVideoChunk({
        type: s.isKey ? 'key' : 'delta',
        timestamp: s.timestampUs,
        duration: s.durationUs > 0 ? s.durationUs : defaultFrameDurUs,
        data: payload,
      });
      decoder.decode(chunk);
    }

    if (signal?.aborted) throw new DOMException('Transcode cancelled', 'AbortError');
    await decoder.flush();
    if (fatalErr) throw fatalErr;
    await encoder.flush();
    if (fatalErr) throw fatalErr;

    if (onProgress) {
      onProgress({
        phase: 'muxing',
        framesDone: framesOut,
        totalFrames: Math.max(1, framesOut),
        percent: 99,
        fps: 0,
        realtimeFactor: 0,
        etaSec: 0,
        codecLabel: probed.label,
      });
    }

    const result = muxer.finalize();
    return {
      ...result,
      outputWidth: outW,
      outputHeight: outH,
      upscaled,
      codecLabel: probed.label,
      codecFamily: probed.codecFamily,
      hardware: probed.hardware,
      framesEncoded: framesOut,
      elapsedMs: performance.now() - startMs,
    };
  } finally {
    try { if (decoder.state !== 'closed') decoder.close(); } catch { /* ignore */ }
    try { if (encoder.state !== 'closed') encoder.close(); } catch { /* ignore */ }
    compositor.dispose();
  }
}

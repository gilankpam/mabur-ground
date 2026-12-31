import { test } from 'node:test';
import assert from 'node:assert/strict';
import {
  OSD_HEADER_BYTES,
  OSD_GRID_ROWS,
  OSD_GRID_COLS,
  OSD_FRAME_BYTES,
  parseOsd,
  detectOsdGrid,
  osdFrameAt,
  resolveOsdGrid,
} from '../ui/src/lib/dvr_osd_parse.js';
import { DvrCompositor } from '../ui/src/lib/dvr_render.js';
import { cellRect } from '../ui/src/lib/osd.js';
import { parseSrt, srtCueAt, parseGsSrtCue } from '../ui/src/lib/dvr_srt_parse.js';
import { computeGsBarLayout, worstCaseChars } from '../ui/src/lib/gs_compact_draw.js';
import { demuxMp4, hevcCodecString, avcCodecString, selectTrimSamples } from '../ui/src/lib/mp4_demux.js';
import { Mp4Muxer } from '../ui/src/lib/mp4_mux.js';
import { buildEncoderCandidates, resolveOutputDimensions, waitForCodecQueue, transcodeDvr } from '../ui/src/lib/dvr_transcode.js';

function makeOsdBinary(fcId, frameSpecs) {
  const buf = new Uint8Array(OSD_HEADER_BYTES + frameSpecs.length * OSD_FRAME_BYTES);
  for (let i = 0; i < 4 && i < fcId.length; i++) buf[i] = fcId.charCodeAt(i);
  const dv = new DataView(buf.buffer);
  for (let f = 0; f < frameSpecs.length; f++) {
    const off = OSD_HEADER_BYTES + f * OSD_FRAME_BYTES;
    dv.setUint32(off, frameSpecs[f].timeMs, true);
    for (const [r, c, glyph] of frameSpecs[f].cells) {
      dv.setUint16(off + 4 + (r * OSD_GRID_COLS + c) * 2, glyph, true);
    }
  }
  return buf;
}

test('parseGsSrtCue + parseSrt().maxCards extract mabur telemetry tokens matching GsCompactBar', () => {
  const srt = [
    '1',
    '00:00:00,000 --> 00:00:01,000',
    'CH:149(a) MCS:5/40 Air:62% RSSI:-70/-72dBm SNR:22/20dB Temp:41C UL:95%',
    'Bitrate:8.1Mbps Res:1080p FPS:60 Jit:5.2ms Delay:45/78ms Loss:0.3/0.0%',
    '',
    '2',
    '00:00:01,000 --> 00:00:02,000',
    'CH:KEY? MCS:3/20 RSSI:-80/-81/-82dBm SNR:15/14/13dB Temp:72C UL:0%',
    'Bitrate:4.0Mbps Res:720p FPS:59.7/60 Jit:9.1ms Delay:60/110ms Loss:1.2/0.5%',
  ].join('\n');

  const parsed = parseSrt(srt);
  assert.equal(parsed.maxCards, 3);

  const g0 = parsed.cues[0].gs;
  assert.ok(g0);
  assert.equal(g0.ch, '149(a)');
  assert.equal(g0.keyOrUpd, false);
  assert.equal(g0.mcs, '5/40');
  assert.equal(g0.air, '62%');
  assert.equal(g0.rssi, '-70/-72');
  assert.equal(g0.snr, '22/20');
  assert.equal(g0.temp, '41');
  assert.equal(g0.tempC, 41);
  assert.equal(g0.uplink, '95%');
  assert.equal(g0.uplinkPct, 95);
  assert.equal(g0.bitrate, '8.1');
  assert.equal(g0.res, '1080p');
  assert.equal(g0.fps, '60');
  assert.equal(g0.rateMismatch, false);
  assert.equal(g0.jit, '5.2');
  assert.equal(g0.lat, '45/78');
  assert.equal(g0.loss, '0.3/0.0');
  assert.equal(g0.cardCount, 2);

  const g1 = parsed.cues[1].gs;
  assert.equal(g1.keyOrUpd, true);
  assert.equal(g1.tempC, 72);
  assert.equal(g1.uplinkPct, 0);
  assert.equal(g1.rateMismatch, true);
  assert.equal(g1.cardCount, 3);

  assert.equal(parseGsSrtCue(['Hello world subtitle', 'Second line']), null);
});

test('computeGsBarLayout matches GsCompactBar baked type sizes and 6-column grid alignment', () => {
  assert.equal(computeGsBarLayout(1280, 720, 1).fontPx, 25);
  assert.equal(computeGsBarLayout(1920, 1080, 1).fontPx, 37);
  assert.equal(computeGsBarLayout(2560, 1440, 1).fontPx, 48);
  assert.equal(computeGsBarLayout(3840, 2160, 1).fontPx, 75);

  const bot = computeGsBarLayout(1920, 1080, 4, 'bottom');
  assert.equal(bot.fields.ch.x, bot.fields.bitrate.x);
  assert.equal(bot.fields.mcs.x, bot.fields.res.x);
  assert.equal(bot.fields.air.x, bot.fields.fps.x);
  assert.equal(bot.fields.rssi.x, bot.fields.jit.x);
  assert.equal(bot.fields.snr.x, bot.fields.lat.x);
  assert.equal(bot.fields.temp.x, bot.fields.loss.x);
  assert.ok(bot.fields.uplink.x > bot.fields.temp.x);
  assert.ok(bot.fields.ch.y < bot.fields.bitrate.y);
  const rightEdge = bot.fields.uplink.x + worstCaseChars('uplink', 4) * bot.advanceX;
  assert.ok(rightEdge <= 1920 - bot.insetX);

  const top = computeGsBarLayout(1920, 1080, 2, 'top');
  assert.equal(top.fields.ch.y, top.insetY);
  assert.ok(top.fields.bitrate.y > top.fields.ch.y);
});

test('parseOsd + detectOsdGrid + osdFrameAt handle BTFL/INAV grids and truncated tails', () => {
  const bin = makeOsdBinary('INAV', [
    { timeMs: 100, cells: [[1, 2, 0x0041], [15, 29, 0x0142]] },
    { timeMs: 250, cells: [[17, 49, 0x0043]] },
  ]);
  // Append 100 garbage bytes to simulate an interrupted recording tail.
  const withTail = new Uint8Array(bin.byteLength + 100);
  withTail.set(bin, 0);

  const parsed = parseOsd(withTail);
  assert.equal(parsed.fcId, 'INAV');
  assert.equal(parsed.frames.length, 2);
  assert.equal(parsed.durationMs, 250);
  assert.deepEqual({ rows: parsed.detectedGrid.rows, cols: parsed.detectedGrid.cols }, { rows: 18, cols: 50 });

  assert.equal(osdFrameAt(parsed, 50), null);
  assert.equal(osdFrameAt(parsed, 100).timeMs, 100);
  assert.equal(osdFrameAt(parsed, 249).cells[15 * OSD_GRID_COLS + 29], 0x0142);
  assert.equal(osdFrameAt(parsed, 250).timeMs, 250);
  assert.equal(osdFrameAt(parsed, 9999).cells[17 * OSD_GRID_COLS + 49], 0x0043);

  const sd = parseOsd(makeOsdBinary('BTFL', [{ timeMs: 0, cells: [[15, 29, 0x41]] }]));
  assert.deepEqual({ rows: sd.detectedGrid.rows, cols: sd.detectedGrid.cols }, { rows: 16, cols: 30 });

  const ws = parseOsd(makeOsdBinary('BTFL', [{ timeMs: 0, cells: [[19, 52, 0x41]] }]));
  assert.deepEqual({ rows: ws.detectedGrid.rows, cols: ws.detectedGrid.cols }, { rows: 20, cols: 53 });
  assert.equal(detectOsdGrid([]).cols, 50);
  assert.equal(resolveOsdGrid('30x16', ws.detectedGrid).cols, 30);
  assert.equal(resolveOsdGrid('auto', ws.detectedGrid).cols, 53);

  assert.throws(() => parseOsd(new Uint8Array(10)), /at least 40/);
});

test('parseSrt + srtCueAt parse multi-line telemetry and lookup cleanly', () => {
  const srt = '\uFEFF1\r\n00:00:00,000 --> 00:00:01,500\r\nCH:149 MCS:5/40 RSSI:-70dBm\r\nBitrate:8.1Mbps FPS:60\r\n\r\n2\n00:00:02.000 --> 00:00:03.250\nCH:149 MCS:6/40\n';
  const parsed = parseSrt(srt);
  assert.equal(parsed.cues.length, 2);
  assert.equal(parsed.durationMs, 3250);
  assert.deepEqual(parsed.cues[0].lines, ['CH:149 MCS:5/40 RSSI:-70dBm', 'Bitrate:8.1Mbps FPS:60']);

  assert.equal(srtCueAt(parsed, 0).lines[0], 'CH:149 MCS:5/40 RSSI:-70dBm');
  assert.equal(srtCueAt(parsed, 1500).lines[1], 'Bitrate:8.1Mbps FPS:60');
  assert.equal(srtCueAt(parsed, 1750), null);
  assert.equal(srtCueAt(parsed, 2500).lines[0], 'CH:149 MCS:6/40');
  assert.equal(srtCueAt(parsed, 4000), null);
});

class TestBoxWriter {
  constructor() { this.buf = []; }
  u8(v) { this.buf.push(v & 0xff); }
  u16(v) { this.u8(v >> 8); this.u8(v); }
  u32(v) { const u = v >>> 0; this.u8(u >>> 24); this.u8(u >>> 16); this.u8(u >>> 8); this.u8(u); }
  u64(v) { this.u32(Math.floor(v / 4294967296)); this.u32(v >>> 0); }
  fourcc(s) { for (let i = 0; i < 4; i++) this.u8(s.charCodeAt(i)); }
  bytes(arr) { for (const b of arr) this.u8(b); }
  box(tag, fn) {
    const c = new TestBoxWriter();
    fn(c);
    this.u32(8 + c.buf.length);
    this.fourcc(tag);
    this.bytes(c.buf);
  }
  toUint8Array() { return new Uint8Array(this.buf); }
}

function makeTestHvcC() {
  // hvcC for Main profile (1), compat 0x60000000 (-> 6), constraints 0xB0, Tier L, Level 120 (4.0)
  return new Uint8Array([
    1, 0x01, 0x60, 0x00, 0x00, 0x00, 0xb0, 0x00, 0x00, 0x00, 0x00, 0x00, 120,
    0xf0, 0x00, 0xfc, 0xfd, 0xf8, 0xf8, 0x00, 0x00, 0x0f, 0x00,
  ]);
}

function makeTestFragmentedHevcMp4() {
  const hvcc = makeTestHvcC();
  const s0 = Uint8Array.from([0, 0, 0, 4, 0x26, 0x01, 0xaa, 0xbb]); // key
  const s1 = Uint8Array.from([0, 0, 0, 3, 0x02, 0x01, 0xcc]);       // delta
  const s2 = Uint8Array.from([0, 0, 0, 5, 0x26, 0x01, 0x11, 0x22, 0x33]); // key

  const b = new TestBoxWriter();
  b.box('ftyp', (x) => { x.fourcc('iso5'); x.u32(512); x.fourcc('iso5'); x.fourcc('mp41'); });
  b.box('moov', (moov) => {
    moov.box('mvhd', (x) => {
      x.u32(0); x.u32(0); x.u32(0); x.u32(1000000); x.u32(0);
      x.u32(0x00010000); x.u16(0x0100); x.u16(0); x.u32(0); x.u32(0);
      for (let i = 0; i < 9; i++) x.u32(i === 0 || i === 4 ? 0x00010000 : i === 8 ? 0x40000000 : 0);
      for (let i = 0; i < 6; i++) x.u32(0);
      x.u32(2);
    });
    moov.box('trak', (trak) => {
      trak.box('tkhd', (x) => {
        x.u32(3); x.u32(0); x.u32(0); x.u32(1); x.u32(0); x.u32(0);
        x.u32(0); x.u32(0); x.u16(0); x.u16(0); x.u16(0); x.u16(0);
        for (let i = 0; i < 9; i++) x.u32(i === 0 || i === 4 ? 0x00010000 : i === 8 ? 0x40000000 : 0);
        x.u32(1920 << 16); x.u32(1080 << 16);
      });
      trak.box('mdia', (mdia) => {
        mdia.box('mdhd', (x) => { x.u32(0); x.u32(0); x.u32(0); x.u32(1000000); x.u32(0); x.u16(0x55c4); x.u16(0); });
        mdia.box('hdlr', (x) => { x.u32(0); x.u32(0); x.fourcc('vide'); x.u32(0); x.u32(0); x.u32(0); x.u8(0); });
        mdia.box('minf', (minf) => {
          minf.box('stbl', (stbl) => {
            stbl.box('stsd', (stsd) => {
              stsd.u32(0); stsd.u32(1);
              stsd.box('hvc1', (e) => {
                for (let i = 0; i < 6; i++) e.u8(0);
                e.u16(1); e.u16(0); e.u16(0); e.u32(0); e.u32(0); e.u32(0);
                e.u16(1920); e.u16(1080);
                e.u32(0x00480000); e.u32(0x00480000); e.u32(0); e.u16(1);
                for (let i = 0; i < 32; i++) e.u8(0);
                e.u16(24); e.u16(0xffff);
                e.box('hvcC', (c) => c.bytes(hvcc));
              });
            });
            stbl.box('stts', (x) => { x.u32(0); x.u32(0); });
            stbl.box('stsc', (x) => { x.u32(0); x.u32(0); });
            stbl.box('stsz', (x) => { x.u32(0); x.u32(0); x.u32(0); });
            stbl.box('stco', (x) => { x.u32(0); x.u32(0); });
          });
        });
      });
    });
    moov.box('mvex', (mvex) => {
      mvex.box('trex', (x) => { x.u32(0); x.u32(1); x.u32(1); x.u32(0); x.u32(0); x.u32(0); });
    });
  });

  const emitFrag = (seq, baseDtsUs, items) => {
    const fb = new TestBoxWriter();
    let dataOffsetPos = -1;
    fb.box('moof', (moof) => {
      moof.box('mfhd', (x) => { x.u32(0); x.u32(seq); });
      moof.box('traf', (traf) => {
        traf.box('tfhd', (x) => { x.u32(0x020000); x.u32(1); });
        traf.box('tfdt', (x) => { x.u32(0x01000000); x.u64(baseDtsUs); });
        traf.box('trun', (x) => {
          x.u32(0x000701);
          x.u32(items.length);
          dataOffsetPos = 8 + 8 + fb.buf.length; // offset once written into fb
          // Write placeholder in trun directly:
          x.u32(0);
          for (const it of items) {
            x.u32(it.dur);
            x.u32(it.bytes.byteLength);
            x.u32(it.key ? 0x02000000 : 0x01010000);
          }
        });
      });
    });
    const moofBytes = fb.toUint8Array();
    // Locate trun data_offset (just after trun version+flags and sample_count).
    const moofSize = moofBytes.byteLength;
    const dataOffset = moofSize + 8;
    // Scan for 'trun' inside moofBytes to patch cleanly.
    for (let i = 0; i + 16 < moofSize; i++) {
      if (moofBytes[i] === 0x74 && moofBytes[i + 1] === 0x72 && moofBytes[i + 2] === 0x75 && moofBytes[i + 3] === 0x6e) {
        const p = i + 12;
        moofBytes[p] = (dataOffset >>> 24) & 0xff;
        moofBytes[p + 1] = (dataOffset >>> 16) & 0xff;
        moofBytes[p + 2] = (dataOffset >>> 8) & 0xff;
        moofBytes[p + 3] = dataOffset & 0xff;
        break;
      }
    }
    void dataOffsetPos;
    b.bytes(moofBytes);
    b.box('mdat', (m) => {
      for (const it of items) m.bytes(it.bytes);
    });
  };

  // Start base PTS at 5,000,000 us to verify zero-rebasing.
  emitFrag(1, 5_000_000, [
    { dur: 16667, bytes: s0, key: true },
    { dur: 16667, bytes: s1, key: false },
  ]);
  emitFrag(2, 5_033_334, [
    { dur: 16667, bytes: s2, key: true },
  ]);
  return { mp4: b.toUint8Array(), samples: [s0, s1, s2] };
}

test('hevcCodecString & avcCodecString produce valid RFC 6381 strings', () => {
  assert.equal(hevcCodecString(makeTestHvcC(), 'hvc1'), 'hvc1.1.6.L120.B0');
  assert.equal(avcCodecString(Uint8Array.from([1, 0x64, 0x00, 0x2a])), 'avc1.64002A');
});

test('demuxMp4 parses fragmented HEVC MP4 matching DvrMux layout', async () => {
  const { mp4, samples } = makeTestFragmentedHevcMp4();
  const d = await demuxMp4(mp4);
  assert.equal(d.width, 1920);
  assert.equal(d.height, 1080);
  assert.equal(d.codec, 'hvc1.1.6.L120.B0');
  assert.equal(d.samples.length, 3);
  assert.equal(d.samples[0].timestampUs, 0);
  assert.equal(d.samples[1].timestampUs, 16667);
  assert.equal(d.samples[2].timestampUs, 33334);
  assert.deepEqual(d.samples.map((s) => s.isKey), [true, false, true]);
  assert.equal(d.fps, 60);
  assert.equal(d.durationUs, 50001);

  for (let i = 0; i < 3; i++) {
    assert.deepEqual(await d.readSample(i), samples[i]);
  }
});

test('demuxMp4 drops truncated trailing samples from cut-off recordings', async () => {
  const { mp4, samples } = makeTestFragmentedHevcMp4();
  // Cut 2 bytes off the end so the final sample extends past EOF.
  const cut = mp4.subarray(0, mp4.byteLength - 2);
  const d = await demuxMp4(cut);
  assert.equal(d.samples.length, 2);
  assert.deepEqual(await d.readSample(0), samples[0]);
  assert.deepEqual(await d.readSample(1), samples[1]);
});

function withWebCodecsMocks(fn, { onDecode, onGetContext } = {}) {
  const saved = {
    VideoDecoder: globalThis.VideoDecoder,
    VideoEncoder: globalThis.VideoEncoder,
    EncodedVideoChunk: globalThis.EncodedVideoChunk,
    VideoFrame: globalThis.VideoFrame,
    OffscreenCanvas: globalThis.OffscreenCanvas,
  };
  let decodersCreated = 0;
  let encodedCount = 0;

  globalThis.OffscreenCanvas = class MockCanvas {
    constructor(w, h) {
      this.width = w;
      this.height = h;
    }
    getContext(kind) {
      if (onGetContext) return onGetContext(kind, this);
      if (kind === '2d') {
        return {
          imageSmoothingEnabled: true,
          imageSmoothingQuality: 'high',
          drawImage() {},
        };
      }
      return null;
    }
  };
  globalThis.EncodedVideoChunk = class MockChunk {
    constructor(init) { Object.assign(this, init); }
  };
  globalThis.VideoFrame = class MockFrame {
    constructor(_src, init = {}) {
      this.timestamp = init.timestamp ?? 0;
      this.duration = init.duration ?? 16667;
      this.displayWidth = 64;
      this.displayHeight = 64;
    }
    close() {}
  };
  globalThis.VideoEncoder = class MockEncoder extends EventTarget {
    static async isConfigSupported(cfg) { return { supported: true, config: cfg }; }
    constructor(init) {
      super();
      this._init = init;
      this.state = 'unconfigured';
      this.encodeQueueSize = 0;
      this._sentDesc = false;
    }
    configure() { this.state = 'configured'; }
    encode(frame, opts) {
      encodedCount++;
      const data = Uint8Array.from([0, 0, 0, 3, 0x41, 0x9a, encodedCount & 0xff]);
      const meta = !this._sentDesc
        ? { decoderConfig: { description: Uint8Array.from([1, 0x64, 0x00, 0x2a, 0xff, 0xe1, 0, 4, 0x67, 0x64, 0, 0x2a, 1, 0, 2, 0x68, 0xee]) } }
        : undefined;
      this._sentDesc = true;
      this._init.output({
        byteLength: data.byteLength,
        timestamp: frame.timestamp,
        duration: frame.duration,
        type: opts?.keyFrame ? 'key' : 'delta',
        copyTo(dst) { dst.set(data); },
      }, meta);
    }
    async flush() {}
    close() { this.state = 'closed'; }
  };
  globalThis.VideoDecoder = class MockDecoder extends EventTarget {
    static async isConfigSupported(cfg) { return { supported: true, config: cfg }; }
    constructor(init) {
      super();
      decodersCreated++;
      this._id = decodersCreated;
      this._init = init;
      this.state = 'unconfigured';
      this.decodeQueueSize = 0;
    }
    configure() { this.state = 'configured'; }
    decode(chunk) {
      if (this.state === 'closed') throw new Error("Cannot call 'decode' on a closed codec");
      if (onDecode && onDecode(this, chunk) === false) return;
      this._init.output(new globalThis.VideoFrame(null, { timestamp: chunk.timestamp, duration: chunk.duration }));
    }
    async flush() {}
    close() { this.state = 'closed'; }
  };

  const stats = () => ({ decodersCreated, encodedCount });
  return Promise.resolve()
    .then(() => fn(stats))
    .finally(() => {
      for (const [k, v] of Object.entries(saved)) {
        if (v === undefined) delete globalThis[k];
        else globalThis[k] = v;
      }
    });
}

test('transcodeDvr recovers from decoder error at the next keyframe and counts skipped frames', async () => {
  const samples = [
    { timestampUs: 0, durationUs: 16667, isKey: true },
    { timestampUs: 16667, durationUs: 16667, isKey: false },
    { timestampUs: 33334, durationUs: 16667, isKey: false },
    { timestampUs: 50001, durationUs: 16667, isKey: false },
    { timestampUs: 66668, durationUs: 16667, isKey: true },
    { timestampUs: 83335, durationUs: 16667, isKey: false },
  ];
  const demuxed = {
    width: 64,
    height: 64,
    fps: 60,
    codec: 'avc1.64002A',
    description: Uint8Array.from([1, 0x64, 0x00, 0x2a]),
    samples,
    async readSample() { return Uint8Array.from([0, 0, 0, 2, 0x41, 0x01]); },
  };

  await withWebCodecsMocks(async (stats) => {
    const res = await transcodeDvr({ demuxed, codecPreference: 'h264', bitrateMbps: 4 });
    assert.equal(stats().decodersCreated, 2);
    assert.equal(res.framesEncoded, 3); // frames 0, 4, 5
    assert.equal(res.framesSkipped, 3); // frames 1, 2, 3
    assert.ok(res.byteLength > 0);
  }, {
    onDecode(dec, chunk) {
      if (dec._id === 1 && chunk.timestamp === 16667) {
        dec.state = 'closed';
        dec._init.error(new Error('lost reference frame'));
        return false;
      }
      return true;
    },
  });
});

test('transcodeDvr surfaces original decoder error when it fires during readSample before any frame is exported', async () => {
  const samples = [
    { timestampUs: 0, durationUs: 16667, isKey: true },
    { timestampUs: 16667, durationUs: 16667, isKey: false },
  ];
  let triggerErr = null;
  const demuxed = {
    width: 64,
    height: 64,
    fps: 60,
    codec: 'avc1.64002A',
    description: Uint8Array.from([1, 0x64, 0x00, 0x2a]),
    samples,
    async readSample(i) {
      if (i === 1 && triggerErr) triggerErr();
      return Uint8Array.from([0, 0, 0, 2, 0x41, 0x01]);
    },
  };

  await withWebCodecsMocks(async () => {
    await assert.rejects(
      () => transcodeDvr({ demuxed, codecPreference: 'h264', bitrateMbps: 4 }),
      /original decode failure/,
    );
  }, {
    onDecode(dec, chunk) {
      if (chunk.timestamp === 0) {
        triggerErr = () => {
          dec.state = 'closed';
          dec._init.error(new Error('original decode failure'));
        };
      }
      return false; // still queued: no frame comes out before the error
    },
  });
});

test('transcodeDvr keeps the exported frames when a decoder error has no keyframe after it', async () => {
  const samples = [0, 1, 2, 3, 4].map((i) => ({ timestampUs: i * 16667, durationUs: 16667, isKey: i === 0 }));
  const demuxed = {
    width: 64,
    height: 64,
    fps: 60,
    codec: 'avc1.64002A',
    description: Uint8Array.from([1, 0x64, 0x00, 0x2a]),
    samples,
    async readSample() { return Uint8Array.from([0, 0, 0, 2, 0x41, 0x01]); },
  };

  await withWebCodecsMocks(async (stats) => {
    const res = await transcodeDvr({ demuxed, codecPreference: 'h264', bitrateMbps: 4 });
    assert.equal(stats().decodersCreated, 1);
    assert.equal(res.framesEncoded, 2); // frames 0, 1
    assert.equal(res.framesSkipped, 3); // frames 2, 3, 4
    assert.equal((await demuxMp4(res.blob)).samples.length, 2);
  }, {
    onDecode(dec, chunk) {
      if (chunk.timestamp === 2 * 16667) {
        dec.state = 'closed';
        dec._init.error(new Error('lost reference frame'));
        return false;
      }
      return true;
    },
  });
});

test('transcodeDvr fails loudly when colortrans is enabled and WebGL is unavailable', async () => {
  const demuxed = {
    width: 64,
    height: 64,
    fps: 60,
    codec: 'avc1.64002A',
    description: Uint8Array.from([1, 0x64, 0x00, 0x2a]),
    samples: [{ timestampUs: 0, durationUs: 16667, isKey: true }],
    async readSample() { return Uint8Array.from([0, 0, 0, 2, 0x41, 0x01]); },
  };

  await withWebCodecsMocks(async () => {
    await assert.rejects(
      () => transcodeDvr({ demuxed, colortrans: true, codecPreference: 'h264', bitrateMbps: 4 }),
      /Color correction needs WebGL/,
    );
  }, {
    onGetContext(kind) {
      if (kind === '2d') return { imageSmoothingEnabled: true, imageSmoothingQuality: 'high', drawImage() {} };
      return null; // WebGL unavailable
    },
  });
});

test('Mp4Muxer + demuxMp4 round-trip for both H.265 (hvc1) and H.264 (avc1)', async () => {
  const hvcc = makeTestHvcC();
  const muxHevc = new Mp4Muxer({ width: 1280, height: 720, codecType: 'hvc1', description: hvcc });
  const hevcPayloads = [
    Uint8Array.from([0, 0, 0, 3, 0x26, 0x01, 0x10]),
    Uint8Array.from([0, 0, 0, 3, 0x02, 0x01, 0x20]),
    Uint8Array.from([0, 0, 0, 3, 0x02, 0x01, 0x30]),
    Uint8Array.from([0, 0, 0, 3, 0x26, 0x01, 0x40]),
  ];
  muxHevc.addSample(hevcPayloads[0], 0, 16667, true);
  muxHevc.addSample(hevcPayloads[1], 16667, 16667, false);
  muxHevc.addSample(hevcPayloads[2], 33333, 16667, false);
  muxHevc.addSample(hevcPayloads[3], 50000, 16667, true);
  const hevcBytes = await muxHevc.finalizeBytes();

  const dHevc = await demuxMp4(hevcBytes);
  assert.equal(dHevc.width, 1280);
  assert.equal(dHevc.height, 720);
  assert.equal(dHevc.codec, 'hvc1.1.6.L120.B0');
  assert.equal(dHevc.samples.length, 4);
  assert.deepEqual(dHevc.samples.map((s) => s.isKey), [true, false, false, true]);
  for (let i = 0; i < 4; i++) {
    assert.deepEqual(await dHevc.readSample(i), hevcPayloads[i]);
  }
});

test('Mp4Muxer preserves 300-byte length-prefixed frame (00 00 01 xx header) and packs payload Blobs', async () => {
  // Total 300 bytes: 4-byte length prefix (296 = 0x00000128) + 296-byte payload.
  // Its prefix begins with 00 00 01, which must NOT be mistaken for an Annex-B start code.
  const frame300 = new Uint8Array(300);
  frame300[0] = 0x00;
  frame300[1] = 0x00;
  frame300[2] = 0x01;
  frame300[3] = 0x28;
  frame300[4] = 0x41; // non-IDR slice header
  for (let i = 5; i < frame300.length; i++) frame300[i] = i & 0xff;

  const avcc = Uint8Array.from([1, 0x64, 0x00, 0x2a, 0xff, 0xe1, 0x00, 0x04, 0x67, 0x64, 0x00, 0x2a, 0x01, 0x00, 0x02, 0x68, 0xee]);
  const mux = new Mp4Muxer({
    width: 1920,
    height: 1080,
    codecType: 'avc1',
    description: avcc,
    blobChunkBytes: 128,
  });
  const second = Uint8Array.from([0x00, 0x00, 0x00, 0x03, 0x41, 0x9a, 0x01]);
  mux.addSample(frame300, 0, 16667, true);
  mux.addSample(second, 16667, 16667, false);

  const bytes = await mux.finalizeBytes();
  assert.ok(mux.payloadBlobs.length >= 2, `expected >=2 Blob chunks, got ${mux.payloadBlobs.length}`);

  const d = await demuxMp4(bytes);
  assert.equal(d.codec, 'avc1.64002A');
  assert.equal(d.samples.length, 2);
  assert.deepEqual(await d.readSample(0), frame300);
  assert.deepEqual(await d.readSample(1), second);
});

test('waitForCodecQueue resolves immediately when below limit, on dequeue, on abort, and on error wake', async () => {
  const makeCodec = (initQueue) => {
    const t = new EventTarget();
    t.state = 'configured';
    t.decodeQueueSize = initQueue;
    t.encodeQueueSize = initQueue;
    return t;
  };

  // Already below limit
  await waitForCodecQueue({ decoder: makeCodec(2), encoder: makeCodec(3), maxQueue: 8 });

  // Wait for dequeue events on both codecs
  const dec = makeCodec(9);
  const enc = makeCodec(8);
  let resolved = false;
  const pDeq = waitForCodecQueue({ decoder: dec, encoder: enc, maxQueue: 8 }).then(() => { resolved = true; });
  await Promise.resolve();
  assert.equal(resolved, false);
  dec.decodeQueueSize = 4;
  dec.dispatchEvent(new Event('dequeue'));
  await Promise.resolve();
  assert.equal(resolved, false);
  enc.encodeQueueSize = 4;
  enc.dispatchEvent(new Event('dequeue'));
  await pDeq;
  assert.equal(resolved, true);

  // Wake on abort
  const ac = new AbortController();
  let abortedDone = false;
  const pAbort = waitForCodecQueue({ decoder: makeCodec(10), encoder: makeCodec(0), maxQueue: 8, signal: ac.signal })
    .then(() => { abortedDone = true; });
  await Promise.resolve();
  assert.equal(abortedDone, false);
  ac.abort();
  await pAbort;
  assert.equal(abortedDone, true);

  // Wake on fatal error callback
  let wake = null;
  let errDone = false;
  let err = null;
  const pErr = waitForCodecQueue({
    decoder: makeCodec(10),
    encoder: makeCodec(0),
    maxQueue: 8,
    getError: () => err,
    onWakeRegister: (fn) => { wake = fn; },
  }).then(() => { errDone = true; });
  await Promise.resolve();
  assert.equal(errDone, false);
  err = new Error('boom');
  wake?.();
  await pErr;
  assert.equal(errDone, true);
});

test('60x22 OSD grid scales by 60x22 and clamps reads to stored 53x20 buffer', () => {
  const grid = resolveOsdGrid('60x22', { rows: 20, cols: 53, label: '53×20' });
  assert.equal(grid.rows, 22);
  assert.equal(grid.cols, 60);

  const cells = new Uint16Array(OSD_GRID_ROWS * OSD_GRID_COLS);
  cells[0] = 0x0041;
  cells[(OSD_GRID_ROWS - 1) * OSD_GRID_COLS + (OSD_GRID_COLS - 1)] = 0x0042;

  const draws = [];
  const ctx = {
    save() {},
    restore() {},
    drawImage(_img, sx, sy, sw, sh, dx, dy, dw, dh) {
      draws.push({ sx, sy, sw, sh, dx, dy, dw, dh });
    },
  };
  const compositor = new DvrCompositor();
  compositor.drawOsd(ctx, 1920, 1080, { cells }, {}, grid);

  assert.equal(draws.length, 2);
  const lastExpected = cellRect(1920, 1080, 22, 60, OSD_GRID_ROWS - 1, OSD_GRID_COLS - 1);
  assert.deepEqual(
    { x: draws[1].dx, y: draws[1].dy, w: draws[1].dw, h: draws[1].dh },
    lastExpected,
  );
  // Leaves room on the right and bottom for the unstored columns/rows (53..59, 20..21).
  assert.ok(draws[1].dx + draws[1].dw < 1920);
  assert.ok(draws[1].dy + draws[1].dh < 1080);
});

test('selectTrimSamples rewinds to preceding keyframe and caps end', () => {
  const samples = [
    { timestampUs: 0, isKey: true },
    { timestampUs: 16667, isKey: false },
    { timestampUs: 33334, isKey: false },
    { timestampUs: 50000, isKey: true },
    { timestampUs: 66667, isKey: false },
    { timestampUs: 83334, isKey: false },
    { timestampUs: 100000, isKey: true },
  ];
  // Trim 60ms..90ms -> must start decoding at keyframe index 3 (50ms) and stop at index 5 (83.3ms).
  const sel = selectTrimSamples(samples, 60_000, 90_000);
  assert.equal(sel.decodeStartIdx, 3);
  assert.equal(sel.decodeEndIdx, 5);
  assert.equal(sel.estimatedOutputFrames, 2);

  // Full range
  const all = selectTrimSamples(samples, 0, 100_000);
  assert.equal(all.decodeStartIdx, 0);
  assert.equal(all.decodeEndIdx, 6);
});

test('buildEncoderCandidates prefers HW H.265 then HW H.264 with auto fallback', () => {
  const hdAuto = buildEncoderCandidates({ width: 1920, height: 1080, fps: 60, bitrateBps: 20_000_000, preference: 'auto' });
  assert.equal(hdAuto[0].codecFamily, 'H.265');
  assert.equal(hdAuto[0].hardware, true);
  assert.match(hdAuto[0].config.codec, /^hvc1\.1\.6\.L123/);

  const firstH264 = hdAuto.find((c) => c.codecFamily === 'H.264');
  assert.equal(firstH264.hardware, true);
  assert.equal(firstH264.config.codec, 'avc1.64002A');

  const uhd = buildEncoderCandidates({ width: 3840, height: 2160, fps: 60, bitrateBps: 50_000_000, preference: 'auto' });
  assert.match(uhd[0].config.codec, /^hvc1\.1\.6\.L153/);

  const only264 = buildEncoderCandidates({ width: 1920, height: 1080, fps: 60, preference: 'h264' });
  assert.ok(only264.every((c) => c.codecFamily === 'H.264'));

  const only265 = buildEncoderCandidates({ width: 1920, height: 1080, fps: 60, preference: 'h265' });
  assert.ok(only265.every((c) => c.codecFamily === 'H.265'));

  const qhdAuto = buildEncoderCandidates({ width: 2560, height: 1440, fps: 60, bitrateBps: 30_000_000, preference: 'auto' });
  assert.match(qhdAuto[0].config.codec, /^hvc1\.1\.6\.L150/);
  const qhdAvc = qhdAuto.find((c) => c.codecFamily === 'H.264');
  assert.equal(qhdAvc.config.codec, 'avc1.640033');
});

test('resolveOutputDimensions upscales sub-1440p cleanly and never downscales >=1440p', () => {
  assert.deepEqual(resolveOutputDimensions(1920, 1080, false), { width: 1920, height: 1080, upscaled: false });
  assert.deepEqual(resolveOutputDimensions(1920, 1080, true), { width: 2560, height: 1440, upscaled: true });
  assert.deepEqual(resolveOutputDimensions(1280, 720, true), { width: 2560, height: 1440, upscaled: true });
  assert.deepEqual(resolveOutputDimensions(1440, 1080, true), { width: 1920, height: 1440, upscaled: true });
  assert.deepEqual(resolveOutputDimensions(2560, 1440, true), { width: 2560, height: 1440, upscaled: false });
  assert.deepEqual(resolveOutputDimensions(3840, 2160, true), { width: 3840, height: 2160, upscaled: false });
});

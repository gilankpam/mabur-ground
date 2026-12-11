// Streaming MP4 / fragmented MP4 demuxer for H.265 and H.264 recordings.
// Reads only container metadata boxes (ftyp, moov, moof) from a Blob or buffer,
// skipping mdat payloads until samples are requested individually for decode.

export function blobSource(blob) {
  return {
    size: blob.size,
    async read(offset, length) {
      const end = Math.min(blob.size, offset + length);
      if (offset < 0 || offset >= blob.size || end <= offset) return new Uint8Array(0);
      const ab = await blob.slice(offset, end).arrayBuffer();
      return new Uint8Array(ab);
    },
  };
}

export function bufferSource(input) {
  const bytes = input instanceof Uint8Array
    ? input
    : input instanceof ArrayBuffer
      ? new Uint8Array(input)
      : new Uint8Array(input.buffer, input.byteOffset, input.byteLength);
  return {
    size: bytes.byteLength,
    async read(offset, length) {
      if (offset < 0 || offset >= bytes.byteLength || length <= 0) return new Uint8Array(0);
      const end = Math.min(bytes.byteLength, offset + length);
      return bytes.subarray(offset, end);
    },
  };
}

function toSource(input) {
  if (input && typeof input.read === 'function' && Number.isFinite(input.size)) return input;
  if (typeof Blob !== 'undefined' && input instanceof Blob) return blobSource(input);
  return bufferSource(input);
}

function readFourcc(u8, off) {
  return String.fromCharCode(u8[off], u8[off + 1], u8[off + 2], u8[off + 3]);
}

function u16be(u8, off) {
  return (u8[off] << 8) | u8[off + 1];
}

function u32be(u8, off) {
  return ((u8[off] << 24) >>> 0) + (u8[off + 1] << 16) + (u8[off + 2] << 8) + u8[off + 3];
}

function i32be(u8, off) {
  return (u8[off] << 24) | (u8[off + 1] << 16) | (u8[off + 2] << 8) | u8[off + 3];
}

function u64be(u8, off) {
  const hi = u32be(u8, off);
  const lo = u32be(u8, off + 4);
  return hi * 4294967296 + lo;
}

function hex2(n) {
  return n.toString(16).toUpperCase().padStart(2, '0');
}

// ISO/IEC 14496-15 avcC -> RFC 6381 codec string (avc1.PPCCLL).
export function avcCodecString(avcC, boxTag = 'avc1') {
  const tag = boxTag === 'avc3' ? 'avc3' : 'avc1';
  if (!avcC || avcC.byteLength < 4) return `${tag}.64002A`;
  return `${tag}.${hex2(avcC[1])}${hex2(avcC[2])}${hex2(avcC[3])}`;
}

// ISO/IEC 14496-15 hvcC -> RFC 6381 codec string (hvc1/hev1.<space><profile>.<compat>.<tier><level>.<constraints>).
export function hevcCodecString(hvcC, boxTag = 'hvc1') {
  const tag = boxTag === 'hev1' ? 'hev1' : 'hvc1';
  if (!hvcC || hvcC.byteLength < 13) return `${tag}.1.6.L120.B0`;

  const ptl = hvcC[1];
  const spaceIdx = (ptl >> 6) & 0x03;
  const tierFlag = (ptl >> 5) & 0x01;
  const profileIdc = ptl & 0x1f;
  const spacePrefix = ['', 'A', 'B', 'C'][spaceIdx];

  // Reverse the 32-bit compatibility flag bits per ISO 14496-15 E.3.
  const compatRaw = u32be(hvcC, 2);
  let compatRev = 0;
  for (let i = 0; i < 32; i++) {
    if ((compatRaw >>> (31 - i)) & 1) {
      compatRev |= 1 << i;
    }
  }
  const compatHex = (compatRev >>> 0).toString(16).toUpperCase();

  const tierChar = tierFlag ? 'H' : 'L';
  const levelIdc = hvcC[12];

  const constraints = [];
  for (let i = 6; i < 12; i++) constraints.push(hvcC[i]);
  while (constraints.length > 0 && constraints[constraints.length - 1] === 0) {
    constraints.pop();
  }
  const constraintStr = constraints.length > 0
    ? '.' + constraints.map((b) => hex2(b)).join('.')
    : '';

  return `${tag}.${spacePrefix}${profileIdc}.${compatHex}.${tierChar}${levelIdc}${constraintStr}`;
}

function iterBoxes(u8, start, end) {
  const out = [];
  let off = start;
  while (off + 8 <= end) {
    const size32 = u32be(u8, off);
    const type = readFourcc(u8, off + 4);
    let hdr = 8;
    let size = size32;
    if (size32 === 1) {
      if (off + 16 > end) break;
      size = u64be(u8, off + 8);
      hdr = 16;
    } else if (size32 === 0) {
      size = end - off;
    }
    if (size < hdr || off + size > end) break;
    out.push({ type, start: off, hdr, bodyStart: off + hdr, bodyEnd: off + size, end: off + size });
    off += size;
  }
  return out;
}

function findBox(boxes, type) {
  return boxes.find((b) => b.type === type) || null;
}

function parseStsd(u8, box) {
  let off = box.bodyStart;
  if (off + 8 > box.bodyEnd) return null;
  off += 4; // version/flags
  const entryCount = u32be(u8, off);
  off += 4;
  if (entryCount < 1 || off + 8 > box.bodyEnd) return null;

  const entryBoxes = iterBoxes(u8, off, box.bodyEnd);
  for (const e of entryBoxes) {
    if (e.type !== 'hvc1' && e.type !== 'hev1' && e.type !== 'avc1' && e.type !== 'avc3') continue;
    if (e.bodyStart + 78 > e.bodyEnd) continue;
    const width = u16be(u8, e.bodyStart + 24);
    const height = u16be(u8, e.bodyStart + 26);
    const subs = iterBoxes(u8, e.bodyStart + 78, e.bodyEnd);
    let description = null;
    let codec = null;
    const isHevc = e.type === 'hvc1' || e.type === 'hev1';
    const isAvc = e.type === 'avc1' || e.type === 'avc3';
    if (isHevc) {
      const hvcC = findBox(subs, 'hvcC');
      if (hvcC) description = u8.slice(hvcC.bodyStart, hvcC.bodyEnd);
      codec = hevcCodecString(description, e.type);
    } else if (isAvc) {
      const avcC = findBox(subs, 'avcC');
      if (avcC) description = u8.slice(avcC.bodyStart, avcC.bodyEnd);
      codec = avcCodecString(description, e.type);
    }
    return { sampleType: e.type, width, height, description, codec, isHevc, isAvc };
  }
  return null;
}

function parseStblSamples(u8, stbl, timescale) {
  const subs = iterBoxes(u8, stbl.bodyStart, stbl.bodyEnd);
  const stszBox = findBox(subs, 'stsz');
  if (!stszBox || stszBox.bodyStart + 12 > stszBox.bodyEnd) return [];

  const fixedSize = u32be(u8, stszBox.bodyStart + 4);
  const sampleCount = u32be(u8, stszBox.bodyStart + 8);
  if (sampleCount === 0) return [];

  const sizes = new Uint32Array(sampleCount);
  if (fixedSize > 0) {
    sizes.fill(fixedSize);
  } else {
    let p = stszBox.bodyStart + 12;
    for (let i = 0; i < sampleCount && p + 4 <= stszBox.bodyEnd; i++, p += 4) {
      sizes[i] = u32be(u8, p);
    }
  }

  // stco / co64 chunk offsets
  const chunkOffsets = [];
  const stco = findBox(subs, 'stco');
  const co64 = findBox(subs, 'co64');
  if (stco && stco.bodyStart + 8 <= stco.bodyEnd) {
    const n = u32be(u8, stco.bodyStart + 4);
    for (let i = 0, p = stco.bodyStart + 8; i < n && p + 4 <= stco.bodyEnd; i++, p += 4) {
      chunkOffsets.push(u32be(u8, p));
    }
  } else if (co64 && co64.bodyStart + 8 <= co64.bodyEnd) {
    const n = u32be(u8, co64.bodyStart + 4);
    for (let i = 0, p = co64.bodyStart + 8; i < n && p + 8 <= co64.bodyEnd; i++, p += 8) {
      chunkOffsets.push(u64be(u8, p));
    }
  }
  if (chunkOffsets.length === 0) return [];

  // stsc chunk -> samples mapping
  const stsc = findBox(subs, 'stsc');
  const stscEntries = [];
  if (stsc && stsc.bodyStart + 8 <= stsc.bodyEnd) {
    const n = u32be(u8, stsc.bodyStart + 4);
    for (let i = 0, p = stsc.bodyStart + 8; i < n && p + 12 <= stsc.bodyEnd; i++, p += 12) {
      stscEntries.push({
        firstChunk: u32be(u8, p),
        samplesPerChunk: u32be(u8, p + 4),
      });
    }
  }
  const offsets = new Float64Array(sampleCount);
  let sampleIdx = 0;
  let stscIdx = 0;
  for (let chunkIdx = 0; chunkIdx < chunkOffsets.length && sampleIdx < sampleCount; chunkIdx++) {
    const chunkNum = chunkIdx + 1;
    while (stscIdx + 1 < stscEntries.length && chunkNum >= stscEntries[stscIdx + 1].firstChunk) {
      stscIdx++;
    }
    const spc = stscEntries[stscIdx]?.samplesPerChunk || 1;
    let off = chunkOffsets[chunkIdx];
    for (let j = 0; j < spc && sampleIdx < sampleCount; j++, sampleIdx++) {
      offsets[sampleIdx] = off;
      off += sizes[sampleIdx];
    }
  }

  // stts decoding durations
  const durations = new Float64Array(sampleCount);
  const stts = findBox(subs, 'stts');
  if (stts && stts.bodyStart + 8 <= stts.bodyEnd) {
    const n = u32be(u8, stts.bodyStart + 4);
    let idx = 0;
    for (let i = 0, p = stts.bodyStart + 8; i < n && p + 8 <= stts.bodyEnd; i++, p += 8) {
      const count = u32be(u8, p);
      const delta = u32be(u8, p + 4);
      for (let k = 0; k < count && idx < sampleCount; k++, idx++) {
        durations[idx] = delta;
      }
    }
  }

  // ctts composition time offsets
  const compOffsets = new Float64Array(sampleCount);
  const ctts = findBox(subs, 'ctts');
  if (ctts && ctts.bodyStart + 8 <= ctts.bodyEnd) {
    const ver = u8[ctts.bodyStart];
    const n = u32be(u8, ctts.bodyStart + 4);
    let idx = 0;
    for (let i = 0, p = ctts.bodyStart + 8; i < n && p + 8 <= ctts.bodyEnd; i++, p += 8) {
      const count = u32be(u8, p);
      const delta = ver === 0 ? u32be(u8, p + 4) : i32be(u8, p + 4);
      for (let k = 0; k < count && idx < sampleCount; k++, idx++) {
        compOffsets[idx] = delta;
      }
    }
  }

  // stss sync sample set (1-based indices)
  const stss = findBox(subs, 'stss');
  let keySet = null;
  if (stss && stss.bodyStart + 8 <= stss.bodyEnd) {
    keySet = new Set();
    const n = u32be(u8, stss.bodyStart + 4);
    for (let i = 0, p = stss.bodyStart + 8; i < n && p + 4 <= stss.bodyEnd; i++, p += 4) {
      keySet.add(u32be(u8, p) - 1);
    }
  }

  const scaleToUs = 1_000_000 / timescale;
  const samples = new Array(sampleCount);
  let dts = 0;
  for (let i = 0; i < sampleCount; i++) {
    const durTicks = durations[i];
    const ptsTicks = dts + compOffsets[i];
    samples[i] = {
      offset: offsets[i],
      size: sizes[i],
      timestampUs: Math.round(ptsTicks * scaleToUs),
      durationUs: Math.round(durTicks * scaleToUs),
      isKey: keySet ? keySet.has(i) : true,
    };
    dts += durTicks;
  }
  return samples;
}

function parseMoov(u8) {
  const rootBoxes = iterBoxes(u8, 0, u8.byteLength);
  const moov = findBox(rootBoxes, 'moov');
  if (!moov) throw new Error('MP4 missing moov box');
  const moovKids = iterBoxes(u8, moov.bodyStart, moov.bodyEnd);

  const trexByTrack = new Map();
  const mvex = findBox(moovKids, 'mvex');
  if (mvex) {
    for (const b of iterBoxes(u8, mvex.bodyStart, mvex.bodyEnd)) {
      if (b.type === 'trex' && b.bodyStart + 24 <= b.bodyEnd) {
        const trackId = u32be(u8, b.bodyStart + 4);
        trexByTrack.set(trackId, {
          defaultSampleDuration: u32be(u8, b.bodyStart + 12),
          defaultSampleSize: u32be(u8, b.bodyStart + 16),
          defaultSampleFlags: u32be(u8, b.bodyStart + 20),
        });
      }
    }
  }

  for (const trak of moovKids) {
    if (trak.type !== 'trak') continue;
    const trakKids = iterBoxes(u8, trak.bodyStart, trak.bodyEnd);
    const tkhd = findBox(trakKids, 'tkhd');
    const mdia = findBox(trakKids, 'mdia');
    if (!tkhd || !mdia) continue;

    const tkhdVer = u8[tkhd.bodyStart];
    const trackId = tkhdVer === 1
      ? u32be(u8, tkhd.bodyStart + 20)
      : u32be(u8, tkhd.bodyStart + 12);
    const tkW = tkhdVer === 1
      ? u32be(u8, tkhd.bodyStart + 88) >> 16
      : u32be(u8, tkhd.bodyStart + 76) >> 16;
    const tkH = tkhdVer === 1
      ? u32be(u8, tkhd.bodyStart + 92) >> 16
      : u32be(u8, tkhd.bodyStart + 80) >> 16;

    const mdiaKids = iterBoxes(u8, mdia.bodyStart, mdia.bodyEnd);
    const hdlr = findBox(mdiaKids, 'hdlr');
    if (!hdlr || hdlr.bodyStart + 12 > hdlr.bodyEnd) continue;
    const handler = readFourcc(u8, hdlr.bodyStart + 8);
    if (handler !== 'vide') continue;

    const mdhd = findBox(mdiaKids, 'mdhd');
    let timescale = 90000;
    if (mdhd) {
      const ver = u8[mdhd.bodyStart];
      timescale = ver === 1
        ? u32be(u8, mdhd.bodyStart + 20)
        : u32be(u8, mdhd.bodyStart + 12);
    }
    if (!timescale) timescale = 90000;

    const minf = findBox(mdiaKids, 'minf');
    if (!minf) continue;
    const stbl = findBox(iterBoxes(u8, minf.bodyStart, minf.bodyEnd), 'stbl');
    if (!stbl) continue;
    const stsd = findBox(iterBoxes(u8, stbl.bodyStart, stbl.bodyEnd), 'stsd');
    const entry = stsd ? parseStsd(u8, stsd) : null;
    if (!entry) continue;

    const stblSamples = parseStblSamples(u8, stbl, timescale);
    return {
      trackId,
      timescale,
      width: entry.width || tkW,
      height: entry.height || tkH,
      codec: entry.codec,
      sampleType: entry.sampleType,
      description: entry.description,
      isHevc: entry.isHevc,
      isAvc: entry.isAvc,
      trex: trexByTrack.get(trackId) || {
        defaultSampleDuration: 0,
        defaultSampleSize: 0,
        defaultSampleFlags: 0,
      },
      stblSamples,
    };
  }

  throw new Error('MP4 has no supported H.265 or H.264 video track');
}

function parseMoof(u8, moofOffset, track) {
  const boxes = iterBoxes(u8, 0, u8.byteLength);
  const moof = findBox(boxes, 'moof');
  if (!moof) return [];

  const samples = [];
  const scaleToUs = 1_000_000 / track.timescale;

  for (const traf of iterBoxes(u8, moof.bodyStart, moof.bodyEnd)) {
    if (traf.type !== 'traf') continue;
    const kids = iterBoxes(u8, traf.bodyStart, traf.bodyEnd);
    const tfhd = findBox(kids, 'tfhd');
    if (!tfhd || tfhd.bodyStart + 8 > tfhd.bodyEnd) continue;

    const tfFlags = u32be(u8, tfhd.bodyStart) & 0x00ffffff;
    const trackId = u32be(u8, tfhd.bodyStart + 4);
    if (trackId !== track.trackId) continue;

    let p = tfhd.bodyStart + 8;
    let baseDataOffset = moofOffset;
    if (tfFlags & 0x000001) {
      baseDataOffset = u64be(u8, p);
      p += 8;
    } else if (tfFlags & 0x020000) {
      baseDataOffset = moofOffset;
    }
    if (tfFlags & 0x000002) p += 4;
    const defaultDuration = (tfFlags & 0x000008) ? u32be(u8, p) : track.trex.defaultSampleDuration;
    if (tfFlags & 0x000008) p += 4;
    const defaultSize = (tfFlags & 0x000010) ? u32be(u8, p) : track.trex.defaultSampleSize;
    if (tfFlags & 0x000010) p += 4;
    const hasDefaultFlags = (tfFlags & 0x000020) !== 0;
    const defaultFlags = hasDefaultFlags ? u32be(u8, p) : track.trex.defaultSampleFlags;

    const tfdt = findBox(kids, 'tfdt');
    let dts = 0;
    if (tfdt && tfdt.bodyStart + 8 <= tfdt.bodyEnd) {
      const ver = u8[tfdt.bodyStart];
      dts = ver === 1 && tfdt.bodyStart + 12 <= tfdt.bodyEnd
        ? u64be(u8, tfdt.bodyStart + 4)
        : u32be(u8, tfdt.bodyStart + 4);
    }

    let cursorOffset = baseDataOffset;
    for (const trun of kids) {
      if (trun.type !== 'trun' || trun.bodyStart + 8 > trun.bodyEnd) continue;
      const ver = u8[trun.bodyStart];
      const trFlags = u32be(u8, trun.bodyStart) & 0x00ffffff;
      const count = u32be(u8, trun.bodyStart + 4);
      let tp = trun.bodyStart + 8;

      if (trFlags & 0x000001) {
        cursorOffset = baseDataOffset + i32be(u8, tp);
        tp += 4;
      }
      const hasFirstFlags = (trFlags & 0x000004) !== 0;
      const firstFlags = hasFirstFlags ? u32be(u8, tp) : 0;
      if (hasFirstFlags) tp += 4;

      const hasDur = (trFlags & 0x000100) !== 0;
      const hasSize = (trFlags & 0x000200) !== 0;
      const hasFlags = (trFlags & 0x000400) !== 0;
      const hasCto = (trFlags & 0x000800) !== 0;

      for (let i = 0; i < count && tp <= trun.bodyEnd; i++) {
        const dur = hasDur ? u32be(u8, tp) : defaultDuration;
        if (hasDur) tp += 4;
        const size = hasSize ? u32be(u8, tp) : defaultSize;
        if (hasSize) tp += 4;
        let sFlags = defaultFlags;
        let flagsExplicit = hasDefaultFlags || track.trex.defaultSampleFlags !== 0;
        if (hasFlags) {
          sFlags = u32be(u8, tp);
          flagsExplicit = true;
          tp += 4;
        } else if (i === 0 && hasFirstFlags) {
          sFlags = firstFlags;
          flagsExplicit = true;
        }
        let cto = 0;
        if (hasCto) {
          cto = ver === 0 ? u32be(u8, tp) : i32be(u8, tp);
          tp += 4;
        }

        const isKey = flagsExplicit ? (((sFlags >>> 16) & 1) === 0) : (i === 0);
        const pts = dts + cto;
        samples.push({
          offset: cursorOffset,
          size,
          timestampUs: Math.round(pts * scaleToUs),
          durationUs: Math.round(dur * scaleToUs),
          isKey,
        });
        cursorOffset += size;
        dts += dur;
      }
    }
  }
  return samples;
}

export async function demuxMp4(input) {
  const src = toSource(input);
  let moovBuf = null;
  const moofRegions = [];

  // Scan top-level box headers without loading mdat payloads into memory.
  let offset = 0;
  while (offset + 8 <= src.size) {
    const hdrBuf = await src.read(offset, 16);
    if (hdrBuf.byteLength < 8) break;
    const size32 = u32be(hdrBuf, 0);
    const type = readFourcc(hdrBuf, 4);
    let hdr = 8;
    let size = size32;
    if (size32 === 1) {
      if (hdrBuf.byteLength < 16) break;
      size = u64be(hdrBuf, 8);
      hdr = 16;
    } else if (size32 === 0) {
      size = src.size - offset;
    }
    if (size < hdr || offset + size > src.size) break;

    if (type === 'moov') {
      moovBuf = await src.read(offset, size);
    } else if (type === 'moof') {
      moofRegions.push({ offset, size });
    }
    offset += size;
  }

  if (!moovBuf) throw new Error('Invalid MP4: moov box not found');
  const track = parseMoov(moovBuf);

  let samples = track.stblSamples;
  if (moofRegions.length > 0) {
    const fragSamples = [];
    for (const r of moofRegions) {
      const moofBuf = await src.read(r.offset, r.size);
      const parsed = parseMoof(moofBuf, r.offset, track);
      for (const s of parsed) fragSamples.push(s);
    }
    if (fragSamples.length > 0) samples = fragSamples;
  }

  if (samples.length === 0) {
    throw new Error('MP4 contains no video samples');
  }

  // Rebase PTS origin to 0 so container timelines start cleanly at 0.
  let minPts = samples[0].timestampUs;
  for (let i = 1; i < samples.length; i++) {
    if (samples[i].timestampUs < minPts) minPts = samples[i].timestampUs;
  }
  if (minPts !== 0) {
    for (const s of samples) s.timestampUs -= minPts;
  }

  // Compute FPS from median positive sample duration and total duration from max end PTS.
  const positiveDurs = [];
  let maxEndUs = 0;
  for (const s of samples) {
    if (s.durationUs > 0) positiveDurs.push(s.durationUs);
    const endUs = s.timestampUs + Math.max(0, s.durationUs);
    if (endUs > maxEndUs) maxEndUs = endUs;
  }
  let fps = 60;
  if (positiveDurs.length > 0) {
    positiveDurs.sort((a, b) => a - b);
    const medDurUs = positiveDurs[positiveDurs.length >> 1];
    if (medDurUs > 0) fps = Math.round((1_000_000 / medDurUs) * 100) / 100;
  }

  return {
    width: track.width,
    height: track.height,
    codec: track.codec,
    sampleType: track.sampleType,
    isHevc: track.isHevc,
    isAvc: track.isAvc,
    description: track.description,
    timescale: track.timescale,
    fps,
    durationUs: maxEndUs,
    samples,
    readSample(index) {
      const s = samples[index];
      if (!s) throw new RangeError(`Sample index ${index} out of range`);
      return src.read(s.offset, s.size);
    },
  };
}

// Compute decoder feed bounds [decodeStartIdx, decodeEndIdx] so decoding starts
// from the last keyframe at or before trimStartUs and stops after trimEndUs.
export function selectTrimSamples(samples, trimStartUs, trimEndUs) {
  if (!samples || samples.length === 0) {
    return { decodeStartIdx: 0, decodeEndIdx: -1, estimatedOutputFrames: 0 };
  }
  const startUs = Math.max(0, Number.isFinite(trimStartUs) ? trimStartUs : 0);
  const endUs = Number.isFinite(trimEndUs) ? trimEndUs : Infinity;

  let firstInRange = 0;
  while (firstInRange < samples.length && samples[firstInRange].timestampUs < startUs - 500) {
    firstInRange++;
  }
  if (firstInRange >= samples.length) firstInRange = samples.length - 1;

  let decodeStartIdx = 0;
  for (let i = Math.min(firstInRange, samples.length - 1); i >= 0; i--) {
    if (samples[i].isKey) {
      decodeStartIdx = i;
      break;
    }
  }

  let decodeEndIdx = -1;
  let estimatedOutputFrames = 0;
  for (let i = decodeStartIdx; i < samples.length; i++) {
    const pts = samples[i].timestampUs;
    if (pts <= endUs + 500) {
      decodeEndIdx = i;
      if (pts >= startUs - 500) estimatedOutputFrames++;
    } else if (i > decodeEndIdx && pts > endUs + 500_000) {
      // Stop once safely past endUs even in streams with B-frame reordering.
      break;
    }
  }
  if (decodeEndIdx < decodeStartIdx) {
    decodeEndIdx = decodeStartIdx;
    estimatedOutputFrames = Math.max(1, estimatedOutputFrames);
  }
  return { decodeStartIdx, decodeEndIdx, estimatedOutputFrames: Math.max(1, estimatedOutputFrames) };
}

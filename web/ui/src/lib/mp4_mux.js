// Fast-start standard MP4 muxer (ftyp + moov + mdat) for WebCodecs H.265 and H.264.

const DEFAULT_TIMESCALE = 90000;

class BoxBuilder {
  constructor() {
    this.chunks = [];
    this.byteLength = 0;
  }

  _push(u8) {
    this.chunks.push(u8);
    this.byteLength += u8.byteLength;
  }

  toUint8Array() {
    const out = new Uint8Array(this.byteLength);
    let off = 0;
    for (const c of this.chunks) {
      out.set(c, off);
      off += c.byteLength;
    }
    return out;
  }

  u8(v) {
    this._push(Uint8Array.of(v & 0xff));
  }

  u16(v) {
    this._push(Uint8Array.of((v >> 8) & 0xff, v & 0xff));
  }

  u32(v) {
    const u = v >>> 0;
    this._push(Uint8Array.of((u >>> 24) & 0xff, (u >>> 16) & 0xff, (u >>> 8) & 0xff, u & 0xff));
  }

  u64(v) {
    const hi = Math.floor(v / 4294967296);
    const lo = v >>> 0;
    this.u32(hi);
    this.u32(lo);
  }

  fourcc(tag) {
    this._push(Uint8Array.of(
      tag.charCodeAt(0) & 0xff,
      tag.charCodeAt(1) & 0xff,
      tag.charCodeAt(2) & 0xff,
      tag.charCodeAt(3) & 0xff,
    ));
  }

  bytes(u8) {
    if (u8 && u8.byteLength > 0) this._push(u8 instanceof Uint8Array ? u8 : new Uint8Array(u8));
  }

  box(tag, buildFn) {
    const child = new BoxBuilder();
    buildFn(child);
    this.u32(8 + child.byteLength);
    this.fourcc(tag);
    this._push(child.toUint8Array());
  }
}

export function isAnnexB(data) {
  if (!data || data.byteLength < 4) return false;
  return (data[0] === 0 && data[1] === 0 && data[2] === 1) ||
    (data[0] === 0 && data[1] === 0 && data[2] === 0 && data[3] === 1);
}

// Split Annex-B byte stream into individual NAL units (without start codes).
export function splitAnnexBNals(data) {
  const nals = [];
  const n = data.byteLength;
  let i = 0;
  let nalStart = -1;

  while (i < n) {
    let scLen = 0;
    if (i + 2 < n && data[i] === 0 && data[i + 1] === 0 && data[i + 2] === 1) {
      scLen = 3;
    } else if (i + 3 < n && data[i] === 0 && data[i + 1] === 0 && data[i + 2] === 0 && data[i + 3] === 1) {
      scLen = 4;
    }
    if (scLen > 0) {
      if (nalStart >= 0 && i > nalStart) {
        nals.push(data.subarray(nalStart, i));
      }
      i += scLen;
      nalStart = i;
    } else {
      i++;
    }
  }
  if (nalStart >= 0 && n > nalStart) {
    nals.push(data.subarray(nalStart, n));
  }
  return nals;
}

export function annexBToLengthPrefixed(data) {
  const nals = splitAnnexBNals(data);
  let total = 0;
  for (const nal of nals) total += 4 + nal.byteLength;
  const out = new Uint8Array(total);
  let off = 0;
  for (const nal of nals) {
    const len = nal.byteLength;
    out[off] = (len >>> 24) & 0xff;
    out[off + 1] = (len >>> 16) & 0xff;
    out[off + 2] = (len >>> 8) & 0xff;
    out[off + 3] = len & 0xff;
    out.set(nal, off + 4);
    off += 4 + len;
  }
  return out;
}

// Build a minimal AVCDecoderConfigurationRecord (avcC) from Annex-B SPS/PPS NALs
// as a fallback if a WebCodecs encoder omits metadata.decoderConfig.description.
export function buildAvcCFromAnnexB(data) {
  const nals = splitAnnexBNals(data);
  let sps = null;
  let pps = null;
  for (const nal of nals) {
    const type = nal[0] & 0x1f;
    if (type === 7 && !sps) sps = nal;
    else if (type === 8 && !pps) pps = nal;
  }
  if (!sps || sps.byteLength < 4 || !pps) return null;

  const b = new BoxBuilder();
  b.u8(1);        // configurationVersion
  b.u8(sps[1]);   // AVCProfileIndication
  b.u8(sps[2]);   // profile_compatibility
  b.u8(sps[3]);   // AVCLevelIndication
  b.u8(0xff);     // lengthSizeMinusOne = 3 (4-byte NAL length)
  b.u8(0xe1);     // numOfSequenceParameterSets = 1
  b.u16(sps.byteLength);
  b.bytes(sps);
  b.u8(1);        // numOfPictureParameterSets = 1
  b.u16(pps.byteLength);
  b.bytes(pps);
  return b.toUint8Array();
}

// Remove ISO 14496-10/H.265 emulation_prevention_three_byte (00 00 03 -> 00 00).
function nalToRbsp(nal) {
  const out = [];
  let zeros = 0;
  for (let i = 0; i < nal.byteLength; i++) {
    const b = nal[i];
    if (zeros >= 2 && b === 3) {
      zeros = 0;
      continue;
    }
    out.push(b);
    zeros = b === 0 ? zeros + 1 : 0;
  }
  return new Uint8Array(out);
}

// Build an HEVCDecoderConfigurationRecord (hvcC) from Annex-B VPS/SPS/PPS NALs
// as a fallback when a WebCodecs encoder emits Annex-B without hvcC.
export function buildHvcCFromAnnexB(data) {
  const nals = splitAnnexBNals(data);
  let vps = null;
  let sps = null;
  let pps = null;
  for (const nal of nals) {
    const type = (nal[0] >> 1) & 0x3f;
    if (type === 32 && !vps) vps = nal;
    else if (type === 33 && !sps) sps = nal;
    else if (type === 34 && !pps) pps = nal;
  }
  if (!vps || !sps || !pps) return null;

  const vpsRbsp = nalToRbsp(vps);
  const ptlOff = vpsRbsp.byteLength >= 18 ? 6 : -1;
  const b = new BoxBuilder();
  b.u8(1); // configurationVersion
  if (ptlOff >= 0) {
    b.bytes(vpsRbsp.subarray(ptlOff, ptlOff + 12)); // profile_space/tier/profile, compat(4), constraints(6), level
  } else {
    b.u8(0x01); b.u32(0x60000000); b.u32(0x90000000); b.u16(0); b.u8(120);
  }
  b.u16(0xf000); // min_spatial_segmentation_idc
  b.u8(0xfc);    // parallelismType
  b.u8(0xfd);    // chromaFormat (4:2:0)
  b.u8(0xf8);    // bitDepthLumaMinus8
  b.u8(0xf8);    // bitDepthChromaMinus8
  b.u16(0);      // avgFrameRate
  b.u8(0x0f);    // constantFrameRate=0, numTemporalLayers=1, temporalIdNested=1, lengthSizeMinusOne=3 (4 bytes)
  b.u8(3);       // numOfArrays: VPS, SPS, PPS

  for (const [nalType, nal] of [[32, vps], [33, sps], [34, pps]]) {
    b.u8(0x80 | (nalType & 0x3f)); // array_completeness=1 | nal_unit_type
    b.u16(1);                      // numNalus
    b.u16(nal.byteLength);
    b.bytes(nal);
  }
  return b.toUint8Array();
}

function putUnityMatrix(b) {
  b.u32(0x00010000); b.u32(0); b.u32(0);
  b.u32(0); b.u32(0x00010000); b.u32(0);
  b.u32(0); b.u32(0); b.u32(0x40000000);
}

export class Mp4Muxer {
  constructor({ width, height, codecType = 'avc1', description = null, timescale = DEFAULT_TIMESCALE }) {
    this.width = width;
    this.height = height;
    this.codecType = codecType === 'hev1' || codecType === 'hvc1' ? 'hvc1' : 'avc1';
    this.description = description ? new Uint8Array(description) : null;
    this.timescale = timescale;
    this.samples = [];
    this.samplePayloads = [];
    this.totalPayloadBytes = 0;
  }

  addSample(rawBytes, timestampUs, durationUs, isKey, decoderConfigDescription = null) {
    if (decoderConfigDescription && !this.description) {
      this.description = decoderConfigDescription instanceof Uint8Array
        ? new Uint8Array(decoderConfigDescription)
        : new Uint8Array(decoderConfigDescription);
    }

    let payload = rawBytes instanceof Uint8Array ? rawBytes : new Uint8Array(rawBytes);
    if (isAnnexB(payload)) {
      if (!this.description) {
        this.description = this.codecType === 'hvc1'
          ? buildHvcCFromAnnexB(payload)
          : buildAvcCFromAnnexB(payload);
      }
      payload = annexBToLengthPrefixed(payload);
    } else if (payload.byteLength > 0) {
      // Detach a standalone copy so callers reusing scratch buffers are safe.
      payload = new Uint8Array(payload);
    }

    this.samples.push({
      size: payload.byteLength,
      timestampUs,
      durationUs: Math.max(1, durationUs || 0),
      isKey: !!isKey,
    });
    this.samplePayloads.push(payload);
    this.totalPayloadBytes += payload.byteLength;
  }

  _buildLayout() {
    const n = this.samples.length;
    if (n === 0) throw new Error('Cannot finalize empty MP4');
    if (!this.description || this.description.byteLength === 0) {
      throw new Error(`Missing decoder configuration (${this.codecType === 'hvc1' ? 'hvcC' : 'avcC'})`);
    }

    // Derive frame durations in track timescale from PTS deltas when available
    // so playback timing matches the encoded timestamps cleanly.
    const dursTicks = new Uint32Array(n);
    const ts = this.timescale;
    let totalTicks = 0;
    for (let i = 0; i < n; i++) {
      let durUs;
      if (i + 1 < n && this.samples[i + 1].timestampUs > this.samples[i].timestampUs) {
        durUs = this.samples[i + 1].timestampUs - this.samples[i].timestampUs;
      } else {
        durUs = this.samples[i].durationUs || (i > 0 ? Math.round((dursTicks[i - 1] * 1_000_000) / ts) : 16667);
      }
      const ticks = Math.max(1, Math.round((durUs * ts) / 1_000_000));
      dursTicks[i] = ticks;
      totalTicks += ticks;
    }

    // Group consecutive samples into chunks (split on keyframes) to keep stco small.
    const chunks = [];
    let cur = null;
    for (let i = 0; i < n; i++) {
      if (!cur || (this.samples[i].isKey && cur.count > 0)) {
        cur = { firstSample: i, count: 0, bytes: 0 };
        chunks.push(cur);
      }
      cur.count++;
      cur.bytes += this.samples[i].size;
    }

    // RLE stts entries
    const sttsRuns = [];
    for (let i = 0; i < n; i++) {
      const d = dursTicks[i];
      if (sttsRuns.length > 0 && sttsRuns[sttsRuns.length - 1].delta === d) {
        sttsRuns[sttsRuns.length - 1].count++;
      } else {
        sttsRuns.push({ count: 1, delta: d });
      }
    }

    // RLE stsc entries
    const stscRuns = [];
    for (let c = 0; c < chunks.length; c++) {
      const cnt = chunks[c].count;
      if (stscRuns.length === 0 || stscRuns[stscRuns.length - 1].samplesPerChunk !== cnt) {
        stscRuns.push({ firstChunk: c + 1, samplesPerChunk: cnt });
      }
    }

    // 1-based sync sample list
    const syncSamples = [];
    for (let i = 0; i < n; i++) {
      if (this.samples[i].isKey) syncSamples.push(i + 1);
    }

    // ftyp
    const ftypB = new BoxBuilder();
    ftypB.box('ftyp', (b) => {
      b.fourcc('isom');
      b.u32(0x00000200);
      b.fourcc('isom');
      b.fourcc('iso2');
      b.fourcc(this.codecType);
      b.fourcc('mp41');
    });
    const ftypBytes = ftypB.toUint8Array();

    const use64Mdat = 8 + this.totalPayloadBytes > 0xffffffff;
    const mdatHeaderSize = use64Mdat ? 16 : 8;

    const buildMoov = (useCo64, baseMdatPayloadOffset) => {
      const mb = new BoxBuilder();
      mb.box('moov', (moov) => {
        moov.box('mvhd', (b) => {
          const use64 = totalTicks > 0xffffffff;
          b.u32(use64 ? 0x01000000 : 0);
          if (use64) { b.u64(0); b.u64(0); } else { b.u32(0); b.u32(0); }
          b.u32(ts);
          if (use64) b.u64(totalTicks); else b.u32(totalTicks);
          b.u32(0x00010000);
          b.u16(0x0100);
          b.u16(0);
          b.u32(0); b.u32(0);
          putUnityMatrix(b);
          for (let i = 0; i < 6; i++) b.u32(0);
          b.u32(2);
        });

        moov.box('trak', (trak) => {
          trak.box('tkhd', (b) => {
            const use64 = totalTicks > 0xffffffff;
            b.u32((use64 ? 0x01000000 : 0) | 0x00000003);
            if (use64) { b.u64(0); b.u64(0); } else { b.u32(0); b.u32(0); }
            b.u32(1);
            b.u32(0);
            if (use64) b.u64(totalTicks); else b.u32(totalTicks);
            b.u32(0); b.u32(0);
            b.u16(0); b.u16(0); b.u16(0); b.u16(0);
            putUnityMatrix(b);
            b.u32((this.width << 16) >>> 0);
            b.u32((this.height << 16) >>> 0);
          });

          trak.box('mdia', (mdia) => {
            mdia.box('mdhd', (b) => {
              const use64 = totalTicks > 0xffffffff;
              b.u32(use64 ? 0x01000000 : 0);
              if (use64) { b.u64(0); b.u64(0); } else { b.u32(0); b.u32(0); }
              b.u32(ts);
              if (use64) b.u64(totalTicks); else b.u32(totalTicks);
              b.u16(0x55c4); // 'und'
              b.u16(0);
            });

            mdia.box('hdlr', (b) => {
              b.u32(0);
              b.u32(0);
              b.fourcc('vide');
              b.u32(0); b.u32(0); b.u32(0);
              b.bytes(new TextEncoder().encode('mabur DVR render\0'));
            });

            mdia.box('minf', (minf) => {
              minf.box('vmhd', (b) => {
                b.u32(0x00000001);
                b.u16(0); b.u16(0); b.u16(0); b.u16(0);
              });

              minf.box('dinf', (dinf) => {
                dinf.box('dref', (b) => {
                  b.u32(0);
                  b.u32(1);
                  b.box('url ', (u) => { u.u32(0x00000001); });
                });
              });

              minf.box('stbl', (stbl) => {
                stbl.box('stsd', (b) => {
                  b.u32(0);
                  b.u32(1);
                  b.box(this.codecType, (e) => {
                    e.u32(0); e.u16(0);
                    e.u16(1);
                    e.u16(0); e.u16(0);
                    e.u32(0); e.u32(0); e.u32(0);
                    e.u16(this.width);
                    e.u16(this.height);
                    e.u32(0x00480000);
                    e.u32(0x00480000);
                    e.u32(0);
                    e.u16(1);
                    for (let i = 0; i < 32; i++) e.u8(0);
                    e.u16(24);
                    e.u16(0xffff);
                    e.box(this.codecType === 'hvc1' ? 'hvcC' : 'avcC', (cfg) => {
                      cfg.bytes(this.description);
                    });
                  });
                });

                stbl.box('stts', (b) => {
                  b.u32(0);
                  b.u32(sttsRuns.length);
                  for (const r of sttsRuns) {
                    b.u32(r.count);
                    b.u32(r.delta);
                  }
                });

                stbl.box('stss', (b) => {
                  b.u32(0);
                  b.u32(syncSamples.length);
                  for (const s of syncSamples) b.u32(s);
                });

                stbl.box('stsc', (b) => {
                  b.u32(0);
                  b.u32(stscRuns.length);
                  for (const r of stscRuns) {
                    b.u32(r.firstChunk);
                    b.u32(r.samplesPerChunk);
                    b.u32(1);
                  }
                });

                stbl.box('stsz', (b) => {
                  b.u32(0);
                  b.u32(0);
                  b.u32(n);
                  for (const s of this.samples) b.u32(s.size);
                });

                stbl.box(useCo64 ? 'co64' : 'stco', (b) => {
                  b.u32(0);
                  b.u32(chunks.length);
                  let rel = 0;
                  for (const c of chunks) {
                    const abs = baseMdatPayloadOffset + rel;
                    if (useCo64) b.u64(abs);
                    else b.u32(abs);
                    rel += c.bytes;
                  }
                });
              });
            });
          });
        });
      });
      return mb.toUint8Array();
    };

    // Two-pass size resolve: first measure moov length (co64 only if needed),
    // then patch exact mdat payload offsets into stco/co64.
    let useCo64 = false;
    let moovBytes = buildMoov(false, 0);
    let mdatPayloadStart = ftypBytes.byteLength + moovBytes.byteLength + mdatHeaderSize;
    if (mdatPayloadStart + this.totalPayloadBytes > 0xffffffff) {
      useCo64 = true;
      moovBytes = buildMoov(true, 0);
      mdatPayloadStart = ftypBytes.byteLength + moovBytes.byteLength + mdatHeaderSize;
    }
    moovBytes = buildMoov(useCo64, mdatPayloadStart);

    const mdatHeader = new BoxBuilder();
    if (use64Mdat) {
      mdatHeader.u32(1);
      mdatHeader.fourcc('mdat');
      mdatHeader.u64(16 + this.totalPayloadBytes);
    } else {
      mdatHeader.u32(8 + this.totalPayloadBytes);
      mdatHeader.fourcc('mdat');
    }
    const mdatHeaderBytes = mdatHeader.toUint8Array();

    return {
      parts: [ftypBytes, moovBytes, mdatHeaderBytes, ...this.samplePayloads],
      byteLength: ftypBytes.byteLength + moovBytes.byteLength + mdatHeaderBytes.byteLength + this.totalPayloadBytes,
    };
  }

  finalize() {
    const { parts, byteLength } = this._buildLayout();
    const blob = new Blob(parts, { type: 'video/mp4' });
    return { blob, byteLength, sampleCount: this.samples.length };
  }

  finalizeBytes() {
    const { parts, byteLength } = this._buildLayout();
    const out = new Uint8Array(byteLength);
    let off = 0;
    for (const p of parts) {
      out.set(p, off);
      off += p.byteLength;
    }
    return out;
  }
}

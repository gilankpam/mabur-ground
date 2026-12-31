// Fast-start standard MP4 muxer (ftyp + moov + mdat) for WebCodecs H.265 and H.264.

const DEFAULT_TIMESCALE = 90000;
const PAYLOAD_BLOB_CHUNK_BYTES = 4 * 1024 * 1024;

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

function putUnityMatrix(b) {
  b.u32(0x00010000); b.u32(0); b.u32(0);
  b.u32(0); b.u32(0x00010000); b.u32(0);
  b.u32(0); b.u32(0); b.u32(0x40000000);
}

export class Mp4Muxer {
  constructor({
    width,
    height,
    codecType = 'avc1',
    description = null,
    timescale = DEFAULT_TIMESCALE,
    blobChunkBytes = PAYLOAD_BLOB_CHUNK_BYTES,
  }) {
    this.width = width;
    this.height = height;
    this.codecType = codecType === 'hev1' || codecType === 'hvc1' ? 'hvc1' : 'avc1';
    this.description = description ? new Uint8Array(description) : null;
    this.timescale = timescale;
    this.blobChunkBytes = Math.max(1, blobChunkBytes);
    this.samples = [];
    this.payloadBlobs = [];
    this.pendingPayloads = [];
    this.pendingBytes = 0;
    this.totalPayloadBytes = 0;
  }

  _flushPendingPayloads() {
    if (this.pendingPayloads.length === 0) return;
    this.payloadBlobs.push(new Blob(this.pendingPayloads));
    this.pendingPayloads = [];
    this.pendingBytes = 0;
  }

  addSample(rawBytes, timestampUs, durationUs, isKey, decoderConfigDescription = null) {
    if (decoderConfigDescription && !this.description) {
      this.description = decoderConfigDescription instanceof Uint8Array
        ? decoderConfigDescription.slice()
        : new Uint8Array(decoderConfigDescription).slice();
    }

    // Encoder is configured with length-prefixed avc/hevc format; copy verbatim
    // so callers reusing scratch buffers are safe and lengths like 0x000001xx are never misread.
    const payload = rawBytes instanceof Uint8Array
      ? rawBytes.slice()
      : new Uint8Array(rawBytes).slice();

    this.samples.push({
      size: payload.byteLength,
      timestampUs,
      durationUs: Math.max(1, durationUs || 0),
      isKey: !!isKey,
    });
    this.pendingPayloads.push(payload);
    this.pendingBytes += payload.byteLength;
    this.totalPayloadBytes += payload.byteLength;
    if (this.pendingBytes >= this.blobChunkBytes) {
      this._flushPendingPayloads();
    }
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

    this._flushPendingPayloads();
    return {
      parts: [ftypBytes, moovBytes, mdatHeaderBytes, ...this.payloadBlobs],
      byteLength: ftypBytes.byteLength + moovBytes.byteLength + mdatHeaderBytes.byteLength + this.totalPayloadBytes,
    };
  }

  finalize() {
    const { parts, byteLength } = this._buildLayout();
    const blob = new Blob(parts, { type: 'video/mp4' });
    return { blob, byteLength, sampleCount: this.samples.length };
  }

  async finalizeBytes() {
    const { blob } = this.finalize();
    return new Uint8Array(await blob.arrayBuffer());
  }
}

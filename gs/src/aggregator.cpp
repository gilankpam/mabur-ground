#include "aggregator.h"

#include <cstdio>
#include <cstdlib>

#include "block_limits.h"
#include "mabur/rc_proto.h"
#include "mabur/sw_wire.h"
#include "strf.h"


namespace maburgs {
namespace {
// A monster gap is a link outage, not per-frame information — cap its
// contribution so one outage doesn't dominate the delivery ratio (same
// bounded-walk stance the since-deleted common/src/uep_decoder.cpp's
// note_delivery() used).
constexpr uint16_t kMaxSeqGap = 512;
constexpr double kEmaAlpha = 0.1;

// EVM fold shared by CardTrack and ClassTrack (identical field names).
// Unlike rssi/snr, zero samples are skipped per chain — devourer's own
// RxQualityAccumulator does the same so mixed streams don't bias toward 0.
template <typename Track>
static void fold_evm(Track& t, int8_t a, int8_t b) {
  // 0 = no phy status on this frame; -128 (int8 min) = the chip's
  // "not measured" sentinel for an absent spatial stream (every 1SS
  // non-STBC frame carries evm[1] = -128 — bench-measured,
  // txagcbench sweep). Neither is a sample; folding -128 would peg the
  // EMA (and the best-of min below) at an impossible -64 dB.
  auto sampled = [](int8_t v) { return v != 0 && v != INT8_MIN; };
  auto fold = [](double& ema, bool& has, double v) {
    if (!has) { ema = v; has = true; }
    else ema = (1 - kEmaAlpha) * ema + kEmaAlpha * v;
  };
  if (sampled(a)) fold(t.evm_a_ema, t.evm_a_has, a);
  if (sampled(b)) fold(t.evm_b_ema, t.evm_b_has, b);
  const int8_t best = (sampled(a) && sampled(b)) ? (a < b ? a : b)
                                                 : (sampled(a) ? a : b);
  if (sampled(best)) fold(t.evm_ema, t.evm_has, best);
}

// RSSI/SNR fold shared by CardTrack, ClassTrack and the base+enh pool
// (identical field names). Mirrors fold_evm's shape, but the validity gate
// is frame-level, not per-chain: under A-MPDU, non-first aggregated
// subframes carry no PHY status at all (rx_pkt_attrib.physt false) and
// their rssi/snr read 0/garbage on both chains, not just one. Callers must
// check RxBody.phy_valid before calling fold_rf — this function itself
// trusts its caller and always folds.
template <typename Track>
static void fold_rf(Track& t, double rssi, double snr, const uint8_t* rssi_ab,
                    const int8_t* snr_ab) {
  if (!t.has_ema) {
    t.rssi_ema = rssi;
    t.rssi_a_ema = rssi_ab[0];
    t.rssi_b_ema = rssi_ab[1];
    t.snr_ema = snr;
    t.snr_a_ema = snr_ab[0];
    t.snr_b_ema = snr_ab[1];
    t.has_ema = true;
    return;
  }
  t.rssi_ema = (1 - kEmaAlpha) * t.rssi_ema + kEmaAlpha * rssi;
  t.rssi_a_ema = (1 - kEmaAlpha) * t.rssi_a_ema + kEmaAlpha * rssi_ab[0];
  t.rssi_b_ema = (1 - kEmaAlpha) * t.rssi_b_ema + kEmaAlpha * rssi_ab[1];
  t.snr_ema = (1 - kEmaAlpha) * t.snr_ema + kEmaAlpha * snr;
  t.snr_a_ema = (1 - kEmaAlpha) * t.snr_a_ema + kEmaAlpha * snr_ab[0];
  t.snr_b_ema = (1 - kEmaAlpha) * t.snr_b_ema + kEmaAlpha * snr_ab[1];
}
}  // namespace

bool is_video_body(const uint8_t* body, size_t len) {
  if (mabur::rc::frame_type(body, len) >= 0 || mabur::rc::is_foreign_rc_version(body, len))
    return false;
  const int sid = mabur::sw::peek_sid(body, len);
  return sid != mabur::kMspStreamId && sid != mabur::kProbeStreamId;
}

Aggregator::Aggregator(const std::array<mabur::UepLayerCfg, 2>& layers,
                       uint32_t seq_horizon, int n_cards, uint32_t arrival_guard)
    : dec_(layers, seq_horizon, arrival_guard),
      ledger_(n_cards),
      cards_(static_cast<size_t>(n_cards)) {}

void Aggregator::on_rx_body(const mabur::node::RxBody& m) {
  if (m.card_id >= cards_.size()) {
    ++bad_card_msgs_;
    return;
  }
  CardTrack& c = cards_[m.card_id];

  // Classify once: GS-self-originated RC frames heard back on the GS's own
  // monitor-mode capture are diverted before any accounting — they never
  // touch frames/rx_bytes/seq/EMA, only self_frames + the rc routing. That
  // is every type the GS sends: RCF, NACK, T_MAV and DISC (DISC at any
  // version, it is frozen). The drone's T_MAV_UP and DISC_ACK are drone
  // traffic and walk like its other RC frames. A self frame carries the
  // GS's seq counter: let into the walk, one landing ahead of the drone's
  // mark makes every drone frame after it read as "behind", stalling the
  // card's expected count for up to 2047 frames while received climbs.
  // Gated on crc_ok: real self frames are point-blank captures and always
  // CRC-clean, so a corrupt frame whose bytes happen to parse as one must
  // NOT be diverted here — it still owes frames/crc_fail/rx_bytes
  // accounting like any other received frame.
  const int rc_t = mabur::rc::frame_type(m.body.data(), m.body.size());
  const bool is_self =
      m.crc_ok && (rc_t == mabur::rc::T_RCF || rc_t == mabur::rc::T_NACK ||
                   rc_t == mabur::rc::T_MAV ||
                   mabur::rc::frozen_type(m.body.data(), m.body.size()) ==
                       mabur::rc::T_DISC);
  if (is_self) {
    ++c.self_frames;
    if (gaplog_)
      gaplog_(strf(
                   "self card=%u seq=%u mono=%llu tsfl=%u len=%zu mcs=%u "
                   "physt=%d rssi=%d/%d snr=%d/%d rc=%d dprev_tsf=%u "
                   "dprev_mono=%llu prev_agg=%u",
                   static_cast<unsigned>(m.card_id),
                   static_cast<unsigned>(m.mac_seq),
                   static_cast<unsigned long long>(m.mono_us), m.tsfl,
                   m.body.size(), static_cast<unsigned>(m.mcs),
                   m.phy_valid ? 1 : 0, m.rssi[0], m.rssi[1], m.snr[0],
                   m.snr[1], rc_t, m.tsfl - c.gap_prev_tsfl,
                   static_cast<unsigned long long>(m.mono_us - c.gap_prev_mono_us),
                   static_cast<unsigned>(c.gap_prev_agg_pos)));
    ++c.rc_frames;
    if (rc_sink_) rc_sink_(m.card_id, m.body, m.mono_us);
    return;
  }

  const int stream_id = mabur::sw::peek_sid(m.body.data(), m.body.size());

  // SPIKE: MABUR_PKTLOG=<file>, one line per drone body, for the offline
  // order analysis. sid is the raw byte (bit 7 = retransmit).
  static FILE* pktlog = [] {
    const char* p = std::getenv("MABUR_PKTLOG");
    FILE* f = p ? std::fopen(p, "w") : nullptr;
    if (f) std::setvbuf(f, nullptr, _IOFBF, 1 << 20);
    return f;
  }();
  if (pktlog) {
    mabur::sw::SwHeader h;
    const bool sw = mabur::sw::parse_header(m.body.data(), m.body.size(), &h);
    mabur::sw::SwHeader hv;  // last column: the packet parses and is whole
    const bool whole = mabur::sw::verify(m.body.data(), m.body.size(), &hv);
    std::fprintf(pktlog, "%u %llu %u %u %d %u %d %zu %d %u %u %u %d\n",
                 static_cast<unsigned>(m.card_id),
                 static_cast<unsigned long long>(m.mono_us), m.tsfl,
                 static_cast<unsigned>(m.mac_seq), m.crc_ok ? 1 : 0,
                 static_cast<unsigned>(m.mcs),
                 m.body.size() > 8 ? m.body[8] : -1, m.body.size(),
                 sw ? (h.repair ? 1 : 0) : -1, sw ? h.seq : 0,
                 sw ? h.window_len : 0, sw ? h.repair_key : 0, whole ? 1 : 0);
  }

#ifdef MABUR_LOSS_SIM
  // BENCH RIG (MABUR_LOSS_SIM): injected loss, --loss-sim.
  // Placed BEFORE any accounting so a dropped body is indistinguishable from
  // one the air ate — no frames/rx_bytes/seq credit, no EMA, no class track,
  // never reaches the decoder. The seq gap appears on its own: last_seq is a
  // high-water mark, so the next surviving body advances it by more than one
  // and books the loss exactly as real loss would.
  // crc_ok gate: a corrupt body's peeked stream_id is untrustworthy, and
  // injecting on it would drop a randomly-misidentified stream.
  if (m.crc_ok && loss_sim_.should_drop(m.card_id, stream_id)) return;
  // MABUR_FADE_CARD=<n>: the fade hits that card alone (one card fading
  // while the other hears). MABUR_HANDOVER_US=<us>: the loss record's
  // hand-over time, for an A/B against waiting for every card.
  static const int fade_card = [] { const char* e = std::getenv("MABUR_FADE_CARD"); return e ? std::atoi(e) : -1; }();
  static const bool ho_set = [this] {
    if (const char* e = std::getenv("MABUR_HANDOVER_US")) ledger_.set_hand_over_us(std::strtoull(e, nullptr, 10));
    return true;
  }();
  (void)ho_set;
  if (m.crc_ok && (fade_card < 0 || fade_card == m.card_id) &&
      loss_sim_.fade_drop(m.body.data(), m.body.size(), stream_id,
                          static_cast<int>(m.mcs), m.mono_us)) return;
#endif

  ++c.frames;
  c.rx_bytes += m.body.size();
  c.last_frame_us = m.mono_us;
  if (m.crc_ok && stream_id == 0) last_base_us_ = m.mono_us;
  if (m.crc_ok && stream_id == 1) last_enh_us_ = m.mono_us;

  if (!m.crc_ok) {
    ++c.crc_fail;
    if (gaplog_)
      gaplog_(strf(
                   "crcfail card=%u seq=%u mono=%llu tsfl=%u len=%zu mcs=%u "
                   "physt=%d rssi=%d/%d snr=%d/%d sid=%d",
                   static_cast<unsigned>(m.card_id),
                   static_cast<unsigned>(m.mac_seq),
                   static_cast<unsigned long long>(m.mono_us), m.tsfl,
                   m.body.size(), static_cast<unsigned>(m.mcs),
                   m.phy_valid ? 1 : 0, m.rssi[0], m.rssi[1], m.snr[0],
                   m.snr[1], stream_id));
  } else {
    // Per-card delivery from 12-bit hw-seq gaps. The drone's VIDEO counter
    // numbers every injected decoder-bound body. last_seq is a MAX-seq
    // high-water mark, not the previous frame: the drone's parallel USB feed
    // can swap ≤3-frame URB batches on air, and a late-but-delivered frame
    // must credit delivery (received++ with no expected bump — its slot was
    // already counted when the leading frame advanced the mark). Walking the
    // previous frame instead booked every swap as an outage AND re-counted
    // the gap on the way back up.
    //
    // Walk EVERY drone frame. The GS reads the 12-bit seq the 8812EU
    // stamps in hardware: devourer sets EN_HWSEQ on the TX descriptor
    // (FrameParserJaguar3.h), so the chip's single counter numbers every
    // injected frame — video bodies, MSP bodies AND the drone's RC frames
    // (DISC_ACK, the 1 Hz T_TELEM) — and the software seq_ctl maburd writes
    // (RadioTx::seq_, control_seq) never reaches the air. The old walk
    // excluded MSP and RC on the belief that they carried their own
    // counters and booked one phantom lost frame per such frame (~0.3 % of
    // loss_pct on the bench; measured, both classes matched the
    // missing seqs exactly — docs/findings/2026-09-02-gs-uplink-self-blanking.md).
    // Self-originated frames were diverted above and never reach here.
    const bool decoder_bound_seq = true;
    if (gaplog_ && !decoder_bound_seq) {
      gaplog_(strf("nonvid card=%u seq=%u mono=%llu len=%zu sid=%d rc=%d",
                   static_cast<unsigned>(m.card_id),
                   static_cast<unsigned>(m.mac_seq),
                   static_cast<unsigned long long>(m.mono_us), m.body.size(),
                   stream_id, rc_t));
    }
    if (decoder_bound_seq) {
      c.agg_pos = m.phy_valid ? 0 : c.agg_pos + 1;
      if (c.has_seq) {
        const uint16_t adv =
            static_cast<uint16_t>((m.mac_seq - c.last_seq) & 0x0FFF);
        if (gaplog_ && adv >= 2048) {
          gaplog_(strf("late card=%u seq=%u behind=%u mono=%llu len=%zu",
                       static_cast<unsigned>(m.card_id),
                       static_cast<unsigned>(m.mac_seq),
                       static_cast<unsigned>(4096 - adv),
                       static_cast<unsigned long long>(m.mono_us), m.body.size()));
        }
        if (adv == 0) {
          c.seq_expected += 1;  // duplicate/retry: count as one delivered frame
        } else if (adv < 2048) {
          c.seq_expected += adv > kMaxSeqGap ? 1 : adv;
          // MABUR_GAPLOG=1: one stderr line per per-card seq gap. dtsf =
          // chip-TSF advance across the gap (air-time actually consumed),
          // dhost = host mono advance; n = missing seqs. Diagnostic only.
          if (gaplog_ && adv > 1 && adv <= kMaxSeqGap) {
            gaplog_(strf(
                         "gap card=%u seq=%u..%u n=%u dtsf=%u dhost=%llu "
                         "mono=%llu prev_len=%zu len=%zu sid=%d prev_agg=%u "
                         "after_physt=%d prev_mcs=%u mcs=%u prev_sid=%d",
                         static_cast<unsigned>(m.card_id),
                         static_cast<unsigned>(c.gap_prev_seq),
                         static_cast<unsigned>(m.mac_seq),
                         static_cast<unsigned>(adv - 1),
                         static_cast<unsigned>(m.tsfl - c.gap_prev_tsfl),
                         static_cast<unsigned long long>(m.mono_us - c.gap_prev_mono_us),
                         static_cast<unsigned long long>(m.mono_us),
                         c.gap_prev_len, m.body.size(), stream_id,
                         static_cast<unsigned>(c.gap_prev_agg_pos),
                         m.phy_valid ? 1 : 0,
                         static_cast<unsigned>(c.gap_prev_mcs),
                         static_cast<unsigned>(m.mcs), c.gap_prev_sid));
          }
          c.last_seq = m.mac_seq;
        }
        // adv >= 2048: behind the mark (reorder) — expected already counted.
      } else {
        c.seq_expected += 1;
        c.has_seq = true;
        c.last_seq = m.mac_seq;
      }
      c.seq_received += 1;
      last_video_seq_ = m.mac_seq;
      if (c.last_seq == m.mac_seq) {  // in-order/high-water frame: new gap anchor
        c.gap_prev_mono_us = m.mono_us;
        c.gap_prev_tsfl = m.tsfl;
        c.gap_prev_seq = m.mac_seq;
        c.gap_prev_len = m.body.size();
        c.gap_prev_agg_pos = c.agg_pos;
        c.gap_prev_mcs = m.mcs;
        c.gap_prev_sid = stream_id;
      }
    }

    const double rssi = static_cast<double>(m.rssi[0] > m.rssi[1] ? m.rssi[0] : m.rssi[1]);
    const double snr = static_cast<double>(m.snr[0] > m.snr[1] ? m.snr[0] : m.snr[1]);
    if (m.phy_valid) fold_rf(c, rssi, snr, m.rssi, m.snr);
    fold_evm(c, m.evm[0], m.evm[1]);

    // Per-RF-class EMA, mirroring the pooled block above exactly. Ctrl
    // (non-self rc frames, e.g. DISC_ACK) takes priority over stream id;
    // an unparseable/misrouted body gets no class (card totals only).
    int class_idx = -1;
    if (rc_t >= 0) {
      class_idx = static_cast<int>(RfClass::Ctrl);
    } else if (stream_id == mabur::kMspStreamId) {
      class_idx = static_cast<int>(RfClass::Msp);
    } else if (stream_id == mabur::kProbeStreamId) {
      class_idx = static_cast<int>(RfClass::Probe);
    } else if (stream_id >= 0 && stream_id < 2) {
      class_idx = stream_id;
    }
    if (class_idx >= 0) {
      ClassTrack& ct = c.cls[static_cast<size_t>(class_idx)];
      ++ct.frames;
      ct.bytes += m.body.size();
      if (m.phy_valid) fold_rf(ct, rssi, snr, m.rssi, m.snr);
      fold_evm(ct, m.evm[0], m.evm[1]);

      // base+enh pooled track (scoped to the 2-stream split-rate
      // ladder): the RF label source and the fade trigger read
      // this. Deliberately excludes msp and ctrl.
      if (class_idx == static_cast<int>(RfClass::S0) ||
          class_idx == static_cast<int>(RfClass::S1)) {
        ClassTrack& pt = c.rf_pool;
        ++pt.frames;
        pt.bytes += m.body.size();
        if (m.phy_valid) fold_rf(pt, rssi, snr, m.rssi, m.snr);
        fold_evm(pt, m.evm[0], m.evm[1]);
      }
    }
  }

  // RC frames at our version, plus a DISC_ACK at any version (the frozen
  // ack is how the rc sink learns a drone at another RC_VERSION is there)
  // and a CRC-clean T_MAV_UP at any version (the update pair's replies).
  const int frozen_t = mabur::rc::frozen_type(m.body.data(), m.body.size());
  if (rc_t >= 0 || frozen_t == mabur::rc::T_DISC_ACK ||
      (m.crc_ok && frozen_t == mabur::rc::T_MAV_UP)) {
    ++c.rc_frames;
    if (rc_sink_) rc_sink_(m.card_id, m.body, m.mono_us);
    return;
  }
  // Any other RC frame of another version (its Telem): no RC
  // path reads it, and it is never video. crc_ok: the two-byte magic alone
  // matches about one corrupt video body in 65536.
  if (m.crc_ok && mabur::rc::is_foreign_rc_version(m.body.data(), m.body.size())) return;
  // A packet has no checksum of its own: one the radio flagged as damaged
  // was counted above (crc_fail) and goes no further than the decoder's
  // own per-stream count.
  if (stream_id == mabur::kMspStreamId) {
    if (m.crc_ok && msp_sink_) msp_sink_(m.body.data(), m.body.size(), m.mono_us);
    return;
  }
  if (stream_id == mabur::kProbeStreamId) {
    // Probe stream: scored by ProbeTrack, never decoded.
    if (m.crc_ok && probe_sink_) probe_sink_(m.card_id, m);
    return;
  }
  ++c.video_bodies;
  last_video_us_ = m.mono_us;
  // SPIKE: the send-order record, fed before the decoder so a fragment the
  // decoder hands out already sees this packet's consequences.
  if (m.crc_ok && (stream_id == 0 || stream_id == 1)) {
    mabur::sw::SwHeader h;
    if (mabur::sw::verify(m.body.data(), m.body.size(), &h) && h.frame) {
      FrameLedger::Pkt p;
      p.card = m.card_id;
      p.sid = static_cast<uint8_t>(stream_id);
      p.repair = h.repair;
      p.retx = h.retx;
      p.frame_no = static_cast<uint16_t>(h.repair_key >> 16);
      p.idx = static_cast<uint8_t>(h.repair_key >> 8);
      p.r = static_cast<uint8_t>(h.repair_key);
      p.n = h.window_len;
      p.seq = h.seq;
      p.mcs = m.mcs;
      p.us = m.mono_us;
      ledger_.on_packet(p);
    }
  }
  for (const auto& r :
       dec_.add_body(m.body.data(), m.body.size(), m.mono_us / 1000, m.mcs,
                     m.mono_us, m.crc_ok))
    if (frag_sink_) frag_sink_(r);
}

}  // namespace maburgs

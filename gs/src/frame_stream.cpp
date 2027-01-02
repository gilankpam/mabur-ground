#include "frame_stream.h"

#include <cstdio>

#include "mabur/hevc_params.h"
#include "strf.h"

namespace maburgs {

void FrameStream::push_fragment(uint8_t sid, const uint8_t* pkt, size_t len,
                                uint64_t now_ms, const FragArrival& arr) {
  if (!pkt || len < 6) { ++bad_frags_; return; }
  last_push_ms_ = now_ms;
  // Stall watchdog: frames have been arriving for stall_reset_ms with nothing
  // emitted — the emit cursor is wedged above the incoming id64 space (e.g. a
  // producer restart whose discont signal never landed). A receiver must not
  // sit discarding a healthy stream; re-base from scratch.
  if (stall_armed_ && cfg_.stall_reset_ms &&
      now_ms - stall_arm_ms_ >= cfg_.stall_reset_ms) {
    if (last_stall_log_ms_ == 0 ||
        now_ms - last_stall_log_ms_ >= 5000) {  // one line per onset, not per frame
      last_stall_log_ms_ = now_ms;
      log_(strf(
                   "maburgs: frame stall: no emit for %llu ms with frames "
                   "arriving (next_emit=%llu last_id64=%llu discont_seen=%d) "
                   "-> reset",
                   static_cast<unsigned long long>(now_ms - stall_arm_ms_),
                   static_cast<unsigned long long>(next_emit_id64_),
                   static_cast<unsigned long long>(last_id64_),
                   discont_seen_since_emit_ ? 1 : 0));
    }
    ++stall_resets_;
    reset();
  }
  uint16_t fseq = static_cast<uint16_t>(pkt[0] | (pkt[1] << 8));
  uint16_t idx = static_cast<uint16_t>(pkt[2] | (pkt[3] << 8));
  uint16_t count = static_cast<uint16_t>(pkt[4] | (pkt[5] << 8));
  if (count == 0 || idx >= count) { ++bad_frags_; return; }
  uint32_t key = (static_cast<uint32_t>(sid) << 16) | fseq;
  Slot& s = slots_[key];
  if (s.chunks.empty()) { s.sid = sid; s.fseq = fseq; s.first_ms = now_ms;
                          s.last_progress_ms = now_ms; s.count = count; }
  s.chunks[idx].assign(pkt + 6, pkt + len);
  if (arr.have_sw_seq && (!s.have_seq_at_max || idx > s.max_idx)) {
    s.max_idx = idx;
    s.seq_at_max = arr.sw_seq;
    s.have_seq_at_max = true;
  }
  s.last_arrival_ms = now_ms;
  s.nacked |= arr.retx;
  if (arr.body_mono_us &&
      (s.lat.t_first_us == 0 || arr.body_mono_us < s.lat.t_first_us))
    s.lat.t_first_us = arr.body_mono_us;
  if (arr.body_mono_us > s.lat.t_last_arr_us)
    s.lat.t_last_arr_us = arr.body_mono_us;
  // The AU completes on its last-pushed fragment: latch that fragment's
  // drain and push stamps together, so both describe the same body.
  if (arr.push_mono_us && arr.push_mono_us >= s.lat.t_push_us) {
    s.lat.t_push_us = arr.push_mono_us;
    s.lat.t_drain_us = arr.drain_mono_us;
  }
  if (idx == 0 && !s.have_hdr) {
    auto h = mabur::framewire::parse_frame_hdr(s.chunks[0].data(), s.chunks[0].size());
    if (!h) { ++bad_frags_; slots_.erase(key); return; }
    s.have_hdr = true;
    s.lat.drone_q_ms = arr.q_ms;
    s.lat.enc_us = arr.enc_us;
    s.lat.drone_air_ms = arr.air_ms;
    s.lat.hdr_retx = arr.retx;
    s.hdr = *h;
    bool rebased = false;
    s.id64 = unwrap_id(h->frame_id, h->flags, &rebased);
    s.discont = rebased;
    s.emits_at_hdr = clean_ + truncated_;
    if (rebased) params_.reset();  // producer restart may change resolution
    if ((h->flags & mabur::framewire::kFlagDiscont) != 0)
      discont_seen_since_emit_ = true;
    if (have_next_emit_ && !stall_armed_) {
      stall_armed_ = true;
      stall_arm_ms_ = now_ms;
    }
  }
  try_emit(now_ms);
}

uint64_t FrameStream::unwrap_id(uint16_t id, uint8_t flags, bool* rebased) {
  bool discont = (flags & mabur::framewire::kFlagDiscont) != 0;
  int16_t d = static_cast<int16_t>(id - static_cast<uint16_t>(last_id64_));
  // Ids that step back past zero (the first base is 0x10000, so 0x10000 net
  // backwards; only forged or corrupt headers do that) re-base like a
  // producer restart instead of wrapping the id, the gap count and the emit
  // cursor around 2^64.
  bool below_zero = d < 0 && static_cast<uint64_t>(-static_cast<int32_t>(d)) > last_id64_;
  if (!have_id_base_ || (discont && !in_discont_run_) || below_zero) {
    // First frame, or producer restart: re-base far above anything emitted
    // so ordering never waits on pre-discontinuity ids. The drone flags every
    // frame of its ~1 s discont window, so only the first flagged frame of a
    // run re-bases — the rest delta-track below to keep in-window ordering.
    have_id_base_ = true;
    uint64_t base = have_next_emit_ ? (next_emit_id64_ + 0x20000) : 0x10000;
    base &= ~static_cast<uint64_t>(0xFFFF);  // low16(base)=0 so low16(last_id64_)=id
    last_id64_ = base + id;
    in_discont_run_ = discont;
    *rebased = true;
    return last_id64_;
  }
  in_discont_run_ = discont;
  last_id64_ = static_cast<uint64_t>(static_cast<int64_t>(last_id64_) + d);
  return last_id64_;
}

void FrameStream::try_emit(uint64_t now_ms) {
  for (;;) {
    // Evict late arrivals: a known-id slot behind the emit cursor decoded
    // after we already advanced past it — never emitted (cold-start emits
    // the first-known head immediately for zero start latency, so a frame
    // decoding entirely after its successor is late by definition).
    for (auto it = slots_.begin(); it != slots_.end();) {
      if (it->second.have_hdr && have_next_emit_ &&
          it->second.id64 < next_emit_id64_ && !it->second.began) {
        ++dropped_;
        it = slots_.erase(it);
      } else {
        ++it;
      }
    }
    // Head-of-line: known-header slot with the lowest id64. Of two slots
    // with one id (a repeated frame id on another fseq or layer: forged, or
    // a corrupt header the block CRC let through) the one already begun
    // stays the head, so a second frame never begins inside an open one;
    // the other is late once the head finishes.
    // Lone frames (see lone()) do not count as the stream having run ahead.
    Slot* head = nullptr;
    uint64_t max_known = 0;
    for (auto& [k, s] : slots_) {
      if (!s.have_hdr) continue;
      if (s.id64 > max_known && !lone(s)) max_known = s.id64;
      if (!head || s.id64 < head->id64 || (s.id64 == head->id64 && s.began)) head = &s;
    }
    if (!head) return;
    if (have_next_emit_ && head->id64 > next_emit_id64_) {
      if (head->discont) {
        // Producer restart: the re-based id64 is a synthetic jump, not lost
        // frames. Advance the cursor without booking it as dropped.
        next_emit_id64_ = head->id64;
      } else {
        // Gap of whole frames before head. Skip only when the gap frame is
        // stale (timeout) or the pipeline has run ahead (lookahead). The
        // missing frame's sid is unknowable, so wait the slower stream out.
        const bool enh_gap = ledger_ && gap_is_enhance(*head);
        bool stale = now_ms >= head->first_ms + gap_ms_max();
        // Every frame sent before head is settled: the missing frames can no
        // longer arrive, but for a base frame somebody asks to be sent again.
        if (ledger_ && (enh_gap || !resend_wait_) && head->have_seq_at_max &&
            ledger_->settled_before(head->sid, head->seq_at_max))
          stale = true;
        if (lone(*head)) {
          if (!stale) return;
          // Frames were emitted after this one arrived, so the stream is
          // alive below it: the far id is forged or corrupt, not the next
          // frame after an outage. Skipping to it would make every real
          // frame late until the stall watchdog fired.
          if (clean_ + truncated_ != head->emits_at_hdr) {
            ++dropped_;
            slots_.erase((static_cast<uint32_t>(head->sid) << 16) | head->fseq);
            continue;
          }
        } else {
          bool ahead = max_known >= next_emit_id64_ + static_cast<uint64_t>(cfg_.lookahead);
          if (!stale && !ahead) return;
        }
        dropped_ += head->id64 - next_emit_id64_;
        // Nothing but its own group references a lost enhance frame: it must
        // not count as a skipped AU, which asks the drone for an IDR.
        if (enh_gap) {
          enh_skipped_ += head->id64 - next_emit_id64_;
          enh_lost_ += head->id64 - next_emit_id64_;
          enh_broken_ = true;
        } else {
          head->lat.skipped_before += static_cast<uint32_t>(head->id64 - next_emit_id64_);
        }
        next_emit_id64_ = head->id64;
      }
    }
    if (!have_next_emit_) { have_next_emit_ = true; next_emit_id64_ = head->id64; }

    if (head->sid == 0) {
      enh_broken_ = false;
    } else if (enh_broken_ && !head->began) {
      ++enh_group_dropped_;
      ++dropped_;
      const uint8_t sid = head->sid;
      const uint16_t fseq = head->fseq;
      if (sid <= 1) { have_fseq_[sid] = true; last_fseq_[sid] = fseq; }
      next_emit_id64_ = head->id64 + 1;
      stall_armed_ = false;
      slots_.erase((static_cast<uint32_t>(sid) << 16) | fseq);
      continue;
    }

    if (!head->began) {
      head->began = true;
      if (head->hdr.slice_rows > 0 && params_.usable())
        head->sa.emplace(params_.sps(), params_.pps(), head->hdr.slice_rows, head->count,
                         mabur::framewire::kFrameHdrLen);
      cb_.begin_frame(head->hdr, head->sid, head->sa ? head->sa->slices() : 1);
    }
    // Stream the contiguous chunk prefix (fragment 0 minus the FrameHdr) --
    // through the slice assembler for a split AU, raw otherwise.
    while (true) {
      auto it = head->chunks.find(head->emitted_upto);
      if (it == head->chunks.end()) break;
      if (!head->sa) {
        const auto& c = it->second;
        size_t skip = head->emitted_upto == 0 ? mabur::framewire::kFrameHdrLen : 0;
        if (c.size() > skip) cb_.frame_data(c.data() + skip, c.size() - skip);
      }
      ++head->emitted_upto;
      head->last_progress_ms = now_ms;
    }
    if (head->sa) head->sa->drain(head->chunks, cb_.frame_data);
    if (head->emitted_upto == head->count) { finish(*head, true); continue; }
    // Mid-frame gap: give repairs the frame's gap timeout to fill it;
    // force-advance if the stream has run lookahead frames ahead.
    const bool known = ledger_ && head->sid <= 1 && head->have_seq_at_max;
    // A frame that can still heal has packets to come, its repairs last: it
    // is timed against the last fragment of any frame, so only a link gone
    // quiet gives it up.
    const bool heal = known && ledger_->may_heal(head->sid, head->seq_at_max);
    bool stale = now_ms >= (heal ? std::max(head->last_progress_ms, last_push_ms_)
                                 : head->last_progress_ms) + frame_gap_ms(*head);
    bool ahead = max_known >= head->id64 + static_cast<uint64_t>(cfg_.lookahead);
    // The loss record says this frame cannot heal: give it up now, unless it
    // is a base frame a re-send may still fill.
    const bool skip = known && (head->sid == 1 || !resend_wait_) &&
                      ledger_->dead(head->sid, head->seq_at_max);
    if (skip && head->sid == 1 && !stale && !ahead) ++enh_skipped_;
    if (stale || ahead || skip) { finish(*head, false); continue; }
    return;
  }
}

// A frame at least lookahead ids past the emit cursor, without the discont
// flag, with no other known frame within lookahead ids of it. Video carries
// no key tag, so one forged or corrupt header can name any id; a real
// stream that resumes after an outage confirms the jump with its next frame.
bool FrameStream::lone(const Slot& s) const {
  if (!have_next_emit_ || s.discont || cfg_.lookahead <= 0) return false;
  const uint64_t la = static_cast<uint64_t>(cfg_.lookahead);
  if (s.id64 < next_emit_id64_ + la) return false;
  for (const auto& [k, t] : slots_)
    if (t.have_hdr && t.id64 != s.id64 &&
        (t.id64 > s.id64 ? t.id64 - s.id64 : s.id64 - t.id64) <= la)
      return false;
  return true;
}

bool FrameStream::gap_is_enhance(const Slot& head) const {
  if (head.sid > 1 || !have_fseq_[head.sid]) return false;
  const uint64_t gap = head.id64 - next_emit_id64_;
  const uint16_t own = static_cast<uint16_t>(head.fseq - last_fseq_[head.sid] - 1);
  return head.sid == 0 ? own == 0 : own == gap;
}

void FrameStream::finish(Slot& s, bool complete) {
  if (s.sa) {
    s.sa->finish(s.chunks, cb_.frame_data, cb_.frame_tail);
    s.lat.slice = s.sa->result();
  } else if (!complete && s.hdr.slice_rows > 0) {
    s.lat.slice.fallback = params_.unsupported() ? kSliceFbUnsupported : kSliceFbNoParams;
  }
  if (complete) feed_params(s);
  if (s.lat.slice.salvaged) {
    ++slice_salvaged_;
    slices_kept_ += s.lat.slice.kept;
    slices_filled_ += s.lat.slice.filled;
    slices_after_hole_ += s.lat.slice.kept_after_hole;
  } else if (!complete && s.lat.slice.fallback < kSliceFbCount && s.lat.slice.fallback != kSliceFbNone) {
    ++slice_fallback_[s.lat.slice.fallback];
  }
  cb_.end_frame(complete, s.lat);
  complete ? ++clean_ : ++truncated_;
  if (s.sid == 1 && !complete) ++enh_lost_;
  if (s.sid == 0 && !complete) ++base_lost_;
  if (s.sid == 0 && complete && s.nacked) ++base_nack_saved_;
  // A salvaged picture is still a usable reference; a truncated one is not.
  if (ledger_ && s.sid == 1 && !complete && !s.lat.slice.salvaged) enh_broken_ = true;
  if (s.sid <= 1) { have_fseq_[s.sid] = true; last_fseq_[s.sid] = s.fseq; }
  next_emit_id64_ = s.id64 + 1;
  stall_armed_ = false;
  discont_seen_since_emit_ = false;
  slots_.erase((static_cast<uint32_t>(s.sid) << 16) | s.fseq);
}

// A complete AU that opens with a parameter set (refresh start, IDR) feeds
// the slice-salvage tracker, 2 Hz at GOP 0.5 s. Only the leading parameter
// sets are copied: chunks are appended until a VCL NAL has started, so
// every VPS/SPS/PPS before it is whole, and the slice data (tens of kB)
// is never copied or scanned. That runs inside the AU's publish tail, and
// a whole-AU copy plus NAL scan cost ~0.4 ms per refresh frame on the GS.
void FrameStream::feed_params(Slot& s) {
  const auto c0 = s.chunks.find(0);
  if (c0 == s.chunks.end()) return;
  const auto& b = c0->second;
  const size_t h = mabur::framewire::kFrameHdrLen;
  size_t p = h;
  if (b.size() >= h + 5 && b[h] == 0 && b[h + 1] == 0 && b[h + 2] == 0 && b[h + 3] == 1) p = h + 4;
  else if (b.size() >= h + 4 && b[h] == 0 && b[h + 1] == 0 && b[h + 2] == 1) p = h + 3;
  else return;
  const uint8_t type = static_cast<uint8_t>((b[p] >> 1) & 0x3F);
  if (type < 32 || type > 34) return;
  std::vector<uint8_t> head(b.begin() + static_cast<long>(h), b.end());
  const auto vcl_started = [&head] {
    for (const mabur::NalView& v : mabur::split_nals(head.data(), head.size()))
      if (v.type < 32) return true;
    return false;
  };
  for (uint16_t i = 1; i < s.count && !vcl_started(); ++i) {
    const auto it = s.chunks.find(i);
    if (it == s.chunks.end()) return;
    head.insert(head.end(), it->second.begin(), it->second.end());
  }
  for (const mabur::NalView& v : mabur::split_nals(head.data(), head.size()))
    if (v.type < 32) { s.lat.vcl_nal = v.type; break; }
  params_.feed(head.data(), head.size());
}

void FrameStream::poll(uint64_t now_ms) {
  // Age out slots that never got fragment 0 (can't be ordered or begun).
  for (auto it = slots_.begin(); it != slots_.end();) {
    if (!it->second.have_hdr &&
        now_ms >= it->second.first_ms + frame_gap_ms(it->second)) {
      ++dropped_;
      it = slots_.erase(it);
    } else {
      ++it;
    }
  }
  try_emit(now_ms);
}

std::optional<TailView> FrameStream::tail_view(uint8_t sid) const {
  const Slot* best = nullptr;
  for (const auto& [k, s] : slots_)
    if (s.sid == sid && s.have_hdr && s.have_seq_at_max && s.emitted_upto < s.count &&
        (!best || s.id64 > best->id64))
      best = &s;
  if (!best) return std::nullopt;
  return TailView{best->count, best->max_idx, best->seq_at_max, best->last_arrival_ms, best->first_ms};
}

void FrameStream::reset() {
  // Close any in-flight frame at the packetizer with a truncated end so its
  // in-flight FU doesn't dangle across the session/format-flip boundary.
  // Deliberately NOT through finish()/sa->finish(): reset must not touch the
  // counters, so a split AU in flight emits only its drained NAL-aligned prefix.
  for (auto& [k, s] : slots_)
    if (s.began) cb_.end_frame(false, s.lat);
  slots_.clear();
  have_id_base_ = false;
  last_id64_ = 0;
  next_emit_id64_ = 0;
  have_next_emit_ = false;
  in_discont_run_ = false;
  stall_armed_ = false;
  discont_seen_since_emit_ = false;
  enh_broken_ = false;
  have_fseq_[0] = have_fseq_[1] = false;
  // Also implied: have_id_base_ is cleared, so the next AU header rebases and
  // resets params_ again. Kept so reset() alone never leaves a stale SPS/PPS.
  params_.reset();
}

}  // namespace maburgs

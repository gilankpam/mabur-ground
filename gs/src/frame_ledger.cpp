#include "frame_ledger.h"

#include <algorithm>

namespace maburgs {

void FrameLedger::reset() {
  frames_.clear();
  std::fill(pos_.begin(), pos_.end(), kNone);
  passed_.clear();
  aged_ = kNone;
  have_ = false;
  new_dead_.clear();
  end_[0] = end_[1] = End{};
  ++resets_;
}

FrameLedger::Frame* FrameLedger::find(uint64_t id) {
  for (auto it = frames_.rbegin(); it != frames_.rend(); ++it) {
    if (it->id == id) return &*it;
    if (it->id < id) break;
  }
  return nullptr;
}

const FrameLedger::Frame* FrameLedger::find_seq(uint8_t sid, uint32_t seq) const {
  for (auto it = frames_.rbegin(); it != frames_.rend(); ++it)
    if (it->sid == sid && seq - it->first_seq < it->n) return &*it;
  return nullptr;
}

void FrameLedger::on_packet(const Pkt& p) {
  // n and r come off an unauthenticated header: a frame larger than any encoder
  // can build is not one.
  if (p.n == 0 || p.n + p.r > kMaxPkts || p.card >= pos_.size()) return;
  const uint32_t first_seq = p.repair ? p.seq : p.seq - p.idx;
  // Unwrap the 16-bit frame number around the newest frame seen.
  uint64_t id = p.frame_no;
  if (have_) {
    const int16_t d = static_cast<int16_t>(p.frame_no - static_cast<uint16_t>(newest_));
    const int64_t v = static_cast<int64_t>(newest_) + d;
    const Frame* known = v >= 0 ? find(static_cast<uint64_t>(v)) : nullptr;
    // The send order is strict, so only a re-send can reach behind the
    // record. Anything else from there, a jump far ahead, or a frame number
    // already on record as another frame, is a new encoder: start over.
    const bool behind = v < 0 || (!frames_.empty() && static_cast<uint64_t>(v) < frames_.front().id);
    if (behind && p.retx) return;
    if (behind || d > 512 || (known && (known->sid != p.sid || known->first_seq != first_seq)))
      reset();
    else
      id = static_cast<uint64_t>(v);
  }
  if (!have_) {
    have_ = true;
    newest_ = id;
    cursor_ = {static_cast<int64_t>(id), 0};
  }
  if (id > newest_) newest_ = id;

  Frame* f = find(id);
  if (!f) {
    Frame nf;
    nf.id = id;
    nf.sid = p.sid;
    nf.n = p.n;
    nf.r = p.r;
    nf.mcs = p.mcs;
    nf.first_seq = first_seq;
    auto at = std::upper_bound(frames_.begin(), frames_.end(), id,
                               [](uint64_t v, const Frame& x) { return v < x.id; });
    frames_.insert(at, nf);
    while (frames_.size() > kKeep) frames_.pop_front();
    f = find(id);
    if (!f) return;
  }
  const int place = p.repair ? f->n + p.idx : p.idx;
  if (place >= f->n + f->r) return;   // not a place this frame has
  if (!f->got[static_cast<size_t>(place)]) {
    f->got[static_cast<size_t>(place)] = true;
    ++f->got_n;
    if (f->lost[static_cast<size_t>(place)] && !p.retx) ++late_n_;
  }
  if (!p.retx) {
    const Pos here{static_cast<int64_t>(id), place};
    if (here > *std::max_element(pos_.begin(), pos_.end())) {
      passed_.emplace_back(p.us, here);
      if (passed_.size() > 1024) passed_.pop_front();   // a clock that stands still
    }
    if (here > pos_[p.card]) pos_[p.card] = here;
  }
  now_us_ = std::max(now_us_, p.us);
  scan();
}

void FrameLedger::settle(uint64_t now_us) {
  now_us_ = std::max(now_us_, now_us);
  scan();
}

void FrameLedger::scan() {
  Pos lead = kNone, lag{INT64_MAX, 0};
  for (const Pos& c : pos_) {
    lead = std::max(lead, c);
    lag = std::min(lag, c);
  }
  if (lead == kNone) return;
  for (; !passed_.empty() && passed_.front().first + kHandOverUs <= now_us_; passed_.pop_front())
    aged_ = std::max(aged_, passed_.front().second);
  // A card is waited for one hand-over time, a deaf one too.
  const Pos limit = std::min(lead, std::max(lag, aged_));
  while (cursor_ < limit) {
    Frame* f = find(static_cast<uint64_t>(cursor_.first));
    if (!f) {
      // No packet of this frame was ever delivered.
      if (cursor_.second == 0) ++missing_n_;
      cursor_ = {cursor_.first + 1, 0};
      continue;
    }
    const int total = f->n + f->r;
    const int end = cursor_.first < limit.first ? total : std::min(total, limit.second);
    Counts& c = counts_[f->sid & 1];
    const bool was = old(f->mcs);
    for (int k = cursor_.second; k < end; ++k) {
      const bool got = f->got[static_cast<size_t>(k)];
      ++c.pkts;
      c.pkts_got += got;
      c.pkts_old += was;
      c.pkts_got_old += was && got;
      if (got) continue;
      f->lost[static_cast<size_t>(k)] = true;
      ++lost_n_;
    }
    // Still missing, not ever called lost: a packet that came late is no loss.
    if (!f->dead && f->got_n < f->n && (f->lost & ~f->got).count() > f->r) {
      f->dead = true;
      ++dead_n_[f->sid & 1];
      // Only a host that runs the exact-loss rule takes these.
      if (new_dead_.size() < kMaxNewDead) new_dead_.push_back({f->sid, f->first_seq, f->n, f->id, f->mcs});
    }
    if (cursor_.first < limit.first) { close(*f); cursor_ = {cursor_.first + 1, 0}; }
    else { cursor_.second = std::max(cursor_.second, end); break; }
  }
}

// Every packet of f is settled: book its sources, and the sources of the
// frames of its layer no card heard any packet of since the last one.
void FrameLedger::close(const Frame& f) {
  Counts& c = counts_[f.sid & 1];
  End& e = end_[f.sid & 1];
  const uint32_t gap = e.have ? f.first_seq - e.seq : 0;
  if (gap > 0 && gap <= 4 * kMaxPkts) {
    // Sent at the earlier frame's rate or at this one's: the earlier one's is
    // named, so a frame lost across a step down is not the new rung's loss.
    const bool was = old(e.mcs);
    c.pkts += gap;
    c.pkts_old += was ? gap : 0;
    c.src += gap;
    c.src_lost += gap;
    c.src_lost_old += was ? gap : 0;
    ++dead_n_[f.sid & 1];
    if (new_dead_.size() < kMaxNewDead)
      new_dead_.push_back({f.sid, e.seq, static_cast<uint8_t>(std::min<uint32_t>(gap, 255)),
                           f.id - 1, e.mcs});
  }
  e = {true, f.first_seq + f.n, f.mcs};
  c.src += f.n;
  if (f.dead && f.got_n < f.n) {
    int lost = 0;
    for (int k = 0; k < f.n; ++k) lost += !f.got[static_cast<size_t>(k)];
    c.src_lost += static_cast<uint64_t>(lost);
    if (old(f.mcs)) c.src_lost_old += static_cast<uint64_t>(lost);
  }
}

// How many packets a dead frame is asked for. Any n of the frame's packets
// rebuild it, and its repairs make up for as many lost ones: it is short by
// the packets lost beyond that. The rest of the frame may still be on its
// way and counts as coming.
//
// A re-send crosses the same link at the same rate, so the ask carries the
// frame's own protection: (n + r) / n packets for each one it is short of.
// Asking for the bare shortfall needs every re-sent packet to arrive.
int FrameLedger::want(const Frame& f) {
  const int short_by = static_cast<int>((f.lost & ~f.got).count()) - f.r;
  return (short_by * (f.n + f.r) + f.n - 1) / f.n;
}

int FrameLedger::verdict(uint8_t sid, uint32_t seq) const {
  const Frame* f = find_seq(sid, seq);
  if (!f) {
    // Between two frames of this layer on record: a frame no card heard any
    // packet of. Lost for certain once the later frame's start is settled.
    const Frame *prev = nullptr, *next = nullptr;
    for (const auto& x : frames_) {
      if (x.sid != sid) continue;
      if (static_cast<int32_t>(seq - x.first_seq) >= x.n) prev = &x;
      else if (static_cast<int32_t>(x.first_seq - seq) > 0 && !next) next = &x;
    }
    return prev && next && prev->id < next->id && cursor_.first >= static_cast<int64_t>(next->id) ? 1 : -1;
  }
  if (!f->dead || f->got_n >= f->n) return 0;
  const size_t place = seq - f->first_seq;
  if (!f->lost[place] || f->got[place]) return 0;
  // The earliest lost sources are the ones asked for.
  const auto gone = f->lost & ~f->got;
  int before = 0;
  for (size_t k = 0; k < place; ++k) before += gone[k];
  return before < want(*f) ? 1 : 0;
}

std::vector<uint32_t> FrameLedger::wanted(uint8_t sid) const {
  std::vector<uint32_t> out;
  const Frame* prev = nullptr;
  for (const auto& f : frames_) {
    if (f.sid != sid) continue;
    // The sources of frames no card heard, once the frame after them is settled.
    const uint32_t gap = prev ? f.first_seq - (prev->first_seq + prev->n) : 0;
    if (gap > 0 && gap <= 4 * kMaxPkts && cursor_.first >= static_cast<int64_t>(f.id))
      for (uint32_t k = 0; k < gap; ++k) out.push_back(prev->first_seq + prev->n + k);
    prev = &f;
    if (!f.dead || f.got_n >= f.n) continue;
    const auto gone = f.lost & ~f.got;
    const int w = want(f);
    for (int k = 0, taken = 0; k < f.n && taken < w; ++k)
      if (gone[static_cast<size_t>(k)]) {
        out.push_back(f.first_seq + static_cast<uint32_t>(k));
        ++taken;
      }
  }
  return out;
}

bool FrameLedger::may_heal(uint8_t sid, uint32_t seq) const {
  const Frame* f = find_seq(sid, seq);
  return f && !f->dead && f->got_n < f->n &&
         cursor_ < Pos{static_cast<int64_t>(f->id), f->n + f->r};
}

std::optional<uint32_t> FrameLedger::oldest_seq(uint8_t sid) const {
  for (const auto& f : frames_)
    if (f.sid == sid) return f.first_seq;
  return std::nullopt;
}

bool FrameLedger::dead(uint8_t sid, uint32_t seq) const {
  const Frame* f = find_seq(sid, seq);
  return f && f->dead && f->got_n < f->n;
}

bool FrameLedger::settled_before(uint8_t sid, uint32_t seq) const {
  const Frame* f = find_seq(sid, seq);
  return f && cursor_.first >= static_cast<int64_t>(f->id);
}

}  // namespace maburgs

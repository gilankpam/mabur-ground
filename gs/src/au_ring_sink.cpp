#include "au_ring_sink.h"

#include <cstdio>

namespace maburgs {

bool AuRingSink::open(const AuRingOutCfg& c) {
  if (!c.enable) return false;
  const AuRingGeom geom{static_cast<uint32_t>(c.slot_kb) * 1024u,
                        static_cast<uint32_t>(c.slot_count)};
  on_ = ring_.open(c.path, geom);
  if (on_ && !bell_.open(c.socket, ring_.geom()))
    std::fprintf(stderr, "warning: au_ring doorbell %s unusable\n",
                 c.socket.c_str());
  if (!on_)
    std::fprintf(stderr, "warning: au_ring %s unusable; disabled\n",
                 c.path.c_str());
  return on_;
}

void AuRingSink::begin(const mabur::framewire::FrameHdr& h, uint8_t sid,
                       uint8_t nslices) {
  nslices_ = nslices;
  if (on_) ring_.begin(h, sid, nslices);
}

void AuRingSink::data(const uint8_t* d, size_t n) {
  if (!on_) return;
  ring_.append(d, n);
  if (nslices_ >= 2) bell_.notify(ring_.published());
}

void AuRingSink::tail(const uint8_t* d, size_t n) {
  if (on_) ring_.append_unaligned(d, n);
}

uint64_t AuRingSink::end(bool complete, const AuLatMeta& lat) {
  if (!on_) return UINT64_MAX;
  const uint64_t rec = ring_.finish(complete, lat);
  if (rec != UINT64_MAX) bell_.notify(rec);
  return rec;
}

}  // namespace maburgs

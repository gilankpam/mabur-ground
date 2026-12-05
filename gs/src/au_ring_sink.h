#pragma once
#include <cstddef>
#include <cstdint>

#include "au_doorbell.h"
#include "au_ring.h"
#include "config.h"
#include "mabur/frame_wire.h"

namespace maburgs {

// The AU ring and its doorbell as one video sink: what the FrameStream
// callbacks do with them, in both the radio and the dry-run path. Every call
// is inert until open() succeeds.
class AuRingSink {
 public:
  // Opens ring then doorbell from [au_ring]. false when disabled or the ring
  // cannot be opened (an unusable doorbell only warns: the ring still works).
  bool open(const AuRingOutCfg& c);
  bool on() const { return on_; }
  void begin(const mabur::framewire::FrameHdr& h, uint8_t sid, uint8_t nslices);
  // Appends; a split AU is readable while it fills, so every slice rings.
  void data(const uint8_t* d, size_t n);
  // Passthrough tail: counted in len, never exposed as valid; no doorbell.
  void tail(const uint8_t* d, size_t n);
  // Finishes the record and rings for it; returns its number, or UINT64_MAX
  // when nothing was published (closed sink, or the AU was dropped).
  uint64_t end(bool complete, const AuLatMeta& lat);
  void poll() { if (on_) bell_.poll(); }  // doorbell accept/reap
  AuRingWriter& ring() { return ring_; }

 private:
  AuRingWriter ring_;
  AuDoorbell bell_;
  bool on_ = false;
  uint8_t nslices_ = 0;
};

}  // namespace maburgs

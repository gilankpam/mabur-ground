#pragma once
#include <cstdint>
#include <functional>
#include <utility>

#include "aggregator.h"
#include "config.h"
#include "frame_stream.h"
#include "gap_timeout_policy.h"
#include "mabur/node.h"

namespace maburgs {

// The receive path every composition shares: cards' bodies -> Aggregator
// (FEC) -> FrameStream (reassembly) -> the caller's video callbacks. The
// caller sets the Aggregator's rc, msp and probe sinks through agg(); the
// frag sink is RxPath's own.
//
// The drone sends 1, 2 or 4 FEC blocks per radio packet and may restart with
// another count; every packet's header names its block size, and the path
// follows it. It starts at 1.
class RxPath {
 public:
  struct Opts {
    // false: every fragment reaches FrameStream and set_frame_wire is unused
    // (a replay, whose input is the drone's own output).
    bool session_gate = true;
    // false: FrameStream keeps video.frame_gap_timeout_ms.
    bool adaptive_gap = true;
    // false: fragments reach FrameStream without their FragArrival stamps.
    bool arrival_meta = true;
  };
  struct Clock {
    std::function<uint64_t()> now_ms, now_us;
  };

  RxPath(const Config& cfg, int n_cards, Opts opts, FrameStream::Callbacks cb,
         Clock clock);
  // The frag sink captures this.
  RxPath(const RxPath&) = delete;
  RxPath& operator=(const RxPath&) = delete;

  // may_switch: false for a packet heard away from the link's channel. It may
  // be another drone's, so it never changes the count; at another count than
  // the current one it is not decoded.
  void on_rx_body(const mabur::node::RxBody& m, bool may_switch = true) {
    if (may_switch) follow_blocks(m);
    agg_.on_rx_body(m);
  }
  // Called with the new blocks per packet on a switch, before the packet that
  // caused it is processed: the decoder is already the new, empty one.
  void set_blocks_sink(std::function<void(int blocks)> s) { blocks_sink_ = std::move(s); }
  // When the batch being processed left the RX queue (au.log t_drain): the
  // drain stamp of every fragment until the next call.
  void set_batch_drain_us(uint64_t us) { batch_drain_us_ = us; }
  // Session edge. Only fragments from a peer that advertised the frame wire
  // format may reach FrameStream: an older drone's bodies carry a mutually
  // unparseable frag header, and feeding them would produce garbage video
  // rather than an obvious failure. On a change the decoder's continuity and
  // FrameStream are reset, so a half-assembled AU never leaks into the next
  // session; returns true then, false when `on` is the current state.
  bool set_frame_wire(bool on);
  bool frame_wire() const { return frame_wire_; }
  // Rate-aware gap timeout, at most once a second: the decoder's per-stream
  // seq advance into the policy, the policy's timeout and frame span into
  // FrameStream (gap_timeout_policy.h). No-op without adaptive_gap.
  void update_gap(uint64_t now_ms);
  // FrameStream's timeouts; nothing to drive while the frame wire is off.
  void poll(uint64_t now_ms) {
    if (frame_wire_) frames_.poll(now_ms);
  }

  void set_log(std::function<void(const std::string&)> log, bool gaplog) {
    frames_.set_log(log);
    if (gaplog) agg_.set_gaplog(log);
  }
  Aggregator& agg() { return agg_; }
  FrameStream& frames() { return frames_; }
  const GapTimeoutPolicy& gap_policy() const { return gap_; }

 private:
  void follow_blocks(const mabur::node::RxBody& m);

  Opts opts_;
  Clock clock_;
  Aggregator agg_;
  FrameStream frames_;
  GapTimeoutPolicy gap_;
  bool frame_wire_;
  std::function<void(int)> blocks_sink_;
  uint64_t batch_drain_us_ = 0;
  uint64_t gap_update_ms_ = 0;
};

}  // namespace maburgs

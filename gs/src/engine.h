#pragma once
// Engine: what web_main.cpp's replay and live loops call on either core --
// GsEngine (the GS) or Spotter (the passive listener). One pass of the loop:
// begin_pass, on_rx for every body of the drained batch, tick. All calls
// from one thread, on one clock (core mono us).
#include <cstdint>

#include "mabur/node.h"

namespace maburgs {

struct EngineStats;   // gs_engine.h

struct Engine {
  virtual ~Engine() = default;
  // Before the drain: the cards' own ticks.
  virtual void begin_pass(uint64_t now_us) = 0;
  // m.mono_us = core clock. batch_drain_us: when this body's batch left the
  // RX queue.
  virtual void on_rx(const mabur::node::RxBody& m, uint64_t batch_drain_us) = 0;
  // After the drain: control step, timeouts, follower.
  virtual void tick(uint64_t now_us) = 0;
  virtual EngineStats stats() = 0;
};

}  // namespace maburgs

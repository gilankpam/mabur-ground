#pragma once
// What the link logic asks of the process it runs in: the video sink, the
// session rotate and the debug logs it writes rows into. The daemon fills
// these in before the loop starts.
#include <cstdint>
#include <functional>

#include "frame_stream.h"

namespace maburgs {
class CtlLog;
class ProbeLog;
class FecLog;
class ScanLog;

// The debug logs the link logic writes rows into. The host opens, rotates
// and closes them; a null pointer means that log is off.
struct GsLogs {
  CtlLog* ctl = nullptr;
  ProbeLog* probe = nullptr;
  FecLog* fec = nullptr;
  ScanLog* scan = nullptr;
};

// What the link logic asks of the process it runs in. All run on the core thread.
struct GsHost {
  FrameStream::Callbacks video;
  std::function<void(uint16_t from_seq, uint16_t to_seq)> drone_restarted;
};
}  // namespace maburgs

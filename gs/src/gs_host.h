#pragma once
// What the link logic asks of the process it runs in: the video sink, the
// session rotate, the debug logs it writes rows into, its log lines and the
// per-process switches (GsOpts). The daemon fills these in before the loop starts.
#include <cstdint>
#include <functional>
#include <string>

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

// Per-process switches the link logic reads instead of the environment.
struct GsOpts {
  bool gaplog = false;     // per-frame timing lines (MABUR_GAPLOG on the daemon)
  bool hop_debug = false;  // per-body lines while a hop is in flight (MABUR_HOP_DEBUG)
};

// What the link logic asks of the process it runs in. All run on the core thread.
struct GsHost {
  FrameStream::Callbacks video;
  std::function<void(uint16_t from_seq, uint16_t to_seq)> drone_restarted;
  std::function<void(const std::string& line)> log;  // one line, no trailing newline
};
}  // namespace maburgs

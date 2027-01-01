#pragma once
// What the link logic asks of the process it runs in: the video sink, the
// session rotate, the debug logs it writes rows into, its log lines, the
// MAVLink and MSP outputs, the control-port polls, the host's counters and
// the per-process switches (GsOpts). The daemon fills these in before the
// loop starts.
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>

#include "frame_stream.h"

namespace maburgs {
class CtlLog;
class ProbeLog;
class FecLog;
class ScanLog;
class CalLog;

// The debug logs the link logic writes rows into. The host opens, rotates
// and closes them; a null pointer means that log is off. The host may change
// ctl/probe/fec/scan at any time on the core thread, including from inside a
// GsHost callback (the core reads them on every use and holds none across a
// callback); it nulls a pointer before freeing its log and never touches
// these from another thread.
struct GsLogs {
  CtlLog* ctl = nullptr;
  ProbeLog* probe = nullptr;
  FecLog* fec = nullptr;
  ScanLog* scan = nullptr;
  CalLog* cal = nullptr;  // always on: the core reads it only at construction
};

// Per-process switches the link logic reads instead of the environment.
struct GsOpts {
  bool gaplog = false;     // per-frame timing lines (MABUR_GAPLOG on the daemon)
  bool hop_debug = false;  // per-body lines while a hop is in flight (MABUR_HOP_DEBUG)
  bool threaded = true;    // false: no scout or sampler thread, ChannelCore steps inline (tests)
  std::string store_name;  // what the "could not write" line calls the remembered-channel store
  std::string cal_log_path;  // where cal.log is, named on the calibration start line
  uint32_t rz_nonce = 0;   // nonzero pins the rendezvous nonce (a replay); 0: the core draws it from the random device
};

// The host's own counters the link logic reports (the stderr stats line, the
// sideport): the AU ring, the receive queue and the MAVLink endpoint.
struct HostCounters {
  uint64_t ring_published = 0, ring_dropped_oversize = 0, ring_bytes = 0, q_drop = 0;
  bool mav_peer = false;
};

// What the link logic asks of the process it runs in. All run on the core thread, except now_ms, now_us
// and sleep_ms, which the channel scout, in-flight and window-sampler threads
// also call (so they must be thread-safe); msp_out is copied on every msp_start.
struct GsHost {
  FrameStream::Callbacks video;
  // Once per newly adopted drone vtx_nonce, the first link included, inside
  // on_rx. The host decides whether to rotate its log session.
  std::function<void()> link_session_started;
  std::function<void(const std::string& line)> log;  // one line, no trailing newline
  // A row for the session's events.log; unset = not kept. Rows, all
  // starting with a letter and the mono ms:
  //   D <t> <enh|base|both> <from> <to>       ladder step brought forward by a lost frame
  //   C <t> <rcf|nack|other> <held_ms> <card> <ok> <seq>    control frame sent
  //   M <t> <old> <new>                       video MCS changed on the air
  //   F <t> <enh_lost> <base_lost> <base_saved_by_nack> <enh_skipped> <enh_group_dropped>
  //   N <t> <counter> <syms> <repeats> <first_seq> <settle_ms> <gap_ms>    NACK asked
  //   Y <t> <filled> <late> <wasted> <deadline> <suppressed> <lead_skipped>    NACK outcomes
  //   X <t> <sid> <frame> <n> <mcs> <counted>    a frame proven dead (exact_loss); counted 1 = the
  //                                           ladder's loss, 0 = sent at another rate than commanded now
  // F and Y carry what the tick added to each counter.
  std::function<void(const std::string& row)> event;
  std::function<void(const uint8_t*, size_t)> mav_to_peer;  // a MAVLink packet to the ground app
  std::function<void(const uint8_t*, size_t)> msp_out;      // an MSP datagram to the OSD
  std::function<void()> poll_cal;                           // the calibration control port
  std::function<void()> poll_mav;                           // the MAVLink endpoint
  std::function<void(uint64_t now_ms)> poll_ctl;            // record, live config, refresh requests
  std::function<HostCounters()> counters;
  std::function<uint64_t()> now_ms, now_us;       // one steady clock, the timebase of RxBody::mono_us
  // A dwell's observation window: on the scout and in-flight threads, and on
  // the core thread inside tick when a burst runs there (one card, unthreaded).
  std::function<void(int ms)> sleep_ms;
  // The automatic wall run's run nonces. Not the rendezvous nonce: GsOpts::rz_nonce
  // pins that one when nonzero, else the core draws it from the random device.
  std::function<uint32_t()> random_u32;
  std::function<bool(uint8_t ch)> store_channel;  // the remembered channel; false = could not write
};
}  // namespace maburgs

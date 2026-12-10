#pragma once

#include <string>

namespace maburgs {

// Where the current session's directory path is recorded. tmpfs on both the
// drone-image and buildroot GS, which is the point: the marker self-expires
// at reboot (a new session) but survives a 2 s wrapper respawn (the same
// session, appended to). The GS RTC restarts at the same bogus epoch every
// boot, so no wall-clock stamp could tell two sessions apart.
inline constexpr const char* kSessionMarker = "/tmp/mabur-session";

// Resolves which session directory this run's debug logs belong to.
//
// enable=false is not merely "do nothing": it REMOVES the marker, which is
// what makes debug_log.enable one knob for the whole GS -- maburplay follows
// the marker and stops writing too.
//
// Every failure (root missing/unwritable, mkdir failure, marker unwritable)
// is non-fatal: ok() reads false, the reason goes to stderr, and the caller
// simply opens no logs.
class DebugSession {
 public:
  DebugSession(const std::string& root, bool enable,
               const char* marker_path = kSessionMarker);

  DebugSession(const DebugSession&) = delete;
  DebugSession& operator=(const DebugSession&) = delete;

  bool ok() const { return ok_; }
  const std::string& dir() const { return dir_; }  // e.g. /media/dvr/log/0042
  int index() const { return index_; }
  // True when this run adopted a session a previous run created (a respawn
  // inside one boot). Callers open their files in APPEND mode either way;
  // this is for the stderr line only.
  bool rejoined() const { return rejoined_; }
  // Start a new session in place (a new link session): allocates the next
  // NNNN under the same root and rewrites the marker, exactly as a fresh
  // start does, without a process restart. The new directory holds the link
  // that caused the rotation. On failure ok() stays true and dir() is
  // unchanged; the caller keeps logging where it was.
  bool rotate();
  // Records that a link session started in the current directory. True
  // when the directory already held one, and the caller then rotate()s;
  // false for its first link, or when !ok(). A directory opened at startup
  // or by enable() with no link up has held none, so the first link after
  // boot shares it with the boot channel scan. A rejoined directory already held the
  // previous process's link.
  bool claim_link();

  // Opens a session in place when the caller was constructed with
  // enable=false (a live `debug_log.enable` flip). No-op returning true
  // when already ok(). On failure ok() reads false and nothing is
  // published -- same non-fatal contract as the constructor.
  // link_up: a link session is running now; its tail lands in the new
  // directory, so the next one rotates.
  bool enable(bool link_up = false);
  // Closes the session in place: removes the marker and resets to the
  // same state the enable=false constructor branch leaves. Idempotent.
  void disable();

 private:
  bool adopt_marker_(const char* marker_path);
  bool allocate_(const std::string& root, const char* marker_path);

  std::string dir_;
  int index_ = 0;
  bool ok_ = false;
  std::string root_;
  const char* marker_ = nullptr;
  bool rejoined_ = false;
  bool held_link_ = false;
};

}  // namespace maburgs

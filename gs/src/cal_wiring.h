#pragma once
// The glue between maburgs' core loop and its CalSession that is worth a
// test of its own: the drone's calibration replies out of the MAVLink
// tunnel into the session, the sideport's link.cal block, and the stderr
// lines that narrate a run in /tmp/maburgs.log. GsCore's (the web GS hosts
// it with no calibration control), but free of any socket or radio so the
// tests drive it with plain snapshots.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <functional>
#include <string>
#include <vector>

#include "auto_walls.h"
#include "cal_plan.h"
#include "cal_session.h"
#include "ladder_controller.h"
#include "mabur/cal_proto.h"
#include "stats_exporter.h"

namespace maburgs {

// The state name `maburcal status` prints ("await_ack", "sweep", ...).
const char* cal_state_name(CalSession::State st);

// The running sweep's kind: "wall" or "capacity".
const char* cal_kind_name(const CalSnapshot& snap);

// The dot11 header every calibration frame flies under: the drone's
// RadioTx sends QoS-Data, a 24-byte header plus 2 bytes of QoS control.
// The RX path strips it before the body reaches the session, so the
// session is told the frame's size on the air separately.
constexpr size_t kCalDot11HeaderLen = 26;
constexpr size_t kCalFcsLen = 4;

// A received calibration frame's size on the air from its body: header,
// body, FCS. A capacity sweep sums it into the delivered air bits.
constexpr size_t cal_air_bytes(size_t body_len) {
  return kCalDot11HeaderLen + body_len + kCalFcsLen;
}

// A received body off the RX path: when it parses as a calibration frame it
// goes to the session and the return is the frame's size on the air as
// charged to the session; 0 means it is not a calibration frame and the
// caller routes it on as ordinary traffic.
size_t route_cal_body(CalSession& s, int card, const uint8_t* body, size_t len, int rssi_dbm,
                      bool crc_ok, uint64_t now_ms);

// One whole MAVLink packet the tunnel delivered from the drone: every
// calibration message in it goes to the session (anything else is not the
// session's and is skipped). The drone sends its replies whatever the
// session's state; the session itself ignores what does not fit.
void feed_cal_packet(CalSession& s, const uint8_t* bytes, size_t n, uint64_t now_ms);

// The widest sweep a run may ask for: the narrower of the GS's own derived
// receiver width and the linked drone's (its Telem width, 0 = no Telem yet).
// A GS flying 40 still cannot calibrate 40 against a drone that flies only
// 20; unlinked or before the first Telem, the GS's width stands (a start
// refuses on a down link anyway).
uint8_t cal_effective_width(uint8_t gs_width, bool linked, uint8_t peer_width);

// The sideport's link.cal input: present only while the run owns the air.
StatsCalIn cal_sideport(const CalSession& s);

// The sideport's link.walls input: absent until `a` has started a run. While
// `a`'s run is active the session's current entry is the one being asked;
// the tally is the last ended run's.
StatsWallsIn walls_sideport(const AutoWalls& a, const CalSession& s);

// One core tick's view of what the automatic wall run depends on. The
// parameter fields must describe the current drone session: the caller
// reads them after ParamHost::tick() has seen this tick's session.
struct AutoWallsTickIn {
  bool in_session = false;
  bool cal_capable = false;  // the linked peer's caps are known and carry CAP_CALIBRATE
  bool pick_open = false;    // the boot channel pick has not closed
  bool video = false;        // link video is flowing (VrxController::video_flowing)
  ParamListState list = ParamListState::None;
  bool table_mismatch = false;
  std::optional<std::string> pwr_mode;  // RADIO_PWR_MODE's value text; nullopt: none yet
  std::optional<std::string> chip;      // the drone's IDENT chip; nullopt: no answer yet
  bool ident_gave_up = false;           // DroneIdent::gave_up(): no IDENT answer will come
  std::vector<mabur::cal::SweepSpec> needed;
  // The drone's width equals the GS's (or is held): a run waits for it so
  // its walls are asked at the width the link will fly.
  bool width_settled = true;
};

// Runs AutoWalls against the session once per core tick: starts a run when
// it is due (no pick, ask only if missing, go on past a failed entry),
// watches it end, and returns the lines that narrate it, without a prefix.
// A refused start is retried every tick and logged once per distinct reason.
// A link drop that dismissed a waiting trigger of a drone that could have
// triggered says so once. An entry of the ended run's failed list the drone
// reports measured after the stop says so once. RADIO_PWR_MODE read as none (in session, list
// complete) aborts the automatic run, never a manual one, and its result
// names no failed entry.
class AutoWallsDriver {
 public:
  // `nonce` supplies the run nonce of each start.
  explicit AutoWallsDriver(std::function<uint32_t()> nonce) : nonce_(std::move(nonce)) {}
  std::vector<std::string> tick(CalSession& s, const AutoWallsTickIn& in, uint64_t now_ms);
  const AutoWalls& walls() const { return walls_; }

 private:
  AutoWalls walls_;
  std::function<uint32_t()> nonce_;
  std::string refused_;  // the last refusal logged
};

// Turns successive snapshots (one per core tick) into the run's milestone
// lines: the start (at the moment the run first commands the drone, after
// any channel pick), each apply's outcome, each finished sweep and the
// terminal state. Lines come back without a prefix.
class CalNarrator {
 public:
  // `log_path` is where cal.log resolved to, named on the start line.
  explicit CalNarrator(std::string log_path) : log_path_(std::move(log_path)) {}

  std::vector<std::string> observe(const CalSnapshot& snap,
                                   const std::vector<mabur::cal::SweepSpec>& sweeps);

 private:
  std::string log_path_;
  CalSnapshot prev_{};
};

// Wall then capacity for every width the GS flies: 20 always, plus 40 iff the GS's
// receiver width (ChannelCore::width_mhz(), derived from the ladder or a
// static pin) is 40 AND some rung on its ladder actually uses it -- a GS
// that can fly 40 but whose ladder never picks it would be calibrating a
// width nothing lands on.
inline std::vector<mabur::cal::SweepSpec> default_sweeps(uint8_t rx_width,
                                                          const LadderCfg& ladder) {
  std::vector<mabur::cal::SweepSpec> out = {{mabur::cal::Kind::Wall, 20},
                                             {mabur::cal::Kind::Capacity, 20}};
  const bool flies_40 =
      rx_width == 40 &&
      std::any_of(ladder.ladder.begin(), ladder.ladder.end(),
                  [](const Rung& r) { return r.bw == 40; });
  if (flies_40) {
    out.push_back({mabur::cal::Kind::Wall, 40});
    out.push_back({mabur::cal::Kind::Capacity, 40});
  }
  return out;
}

}  // namespace maburgs

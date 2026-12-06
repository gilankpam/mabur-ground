#include "cal_wiring.h"

#include <algorithm>
#include <utility>

#include "mabur/cal_mav.h"

namespace maburgs {
namespace cal = mabur::cal;

namespace {

std::string k_of_n(size_t i, size_t n) {
  return std::to_string(i + 1) + "/" + std::to_string(n);
}

}  // namespace

const char* cal_state_name(CalSession::State st) {
  switch (st) {
    case CalSession::State::Idle: return "idle";
    case CalSession::State::Picking: return "picking";
    case CalSession::State::AwaitAck: return "await_ack";
    case CalSession::State::Sweep: return "sweep";
    case CalSession::State::AwaitDone: return "await_done";
    case CalSession::State::Analyze: return "analyze";
    case CalSession::State::Apply: return "apply";
    case CalSession::State::Done: return "done";
    case CalSession::State::Failed: return "failed";
  }
  return "?";
}

const char* cal_kind_name(const CalSnapshot& snap) {
  return snap.cur.kind == cal::Kind::Capacity ? "capacity" : "wall";
}

size_t route_cal_body(CalSession& s, int card, const uint8_t* body, size_t len, int rssi_dbm,
                      bool crc_ok, uint64_t now_ms) {
  cal::CalFrameInfo info;
  if (!cal::parse_cal_payload(body, len, &info)) return 0;
  // The body may still end in the 802.11 FCS (devourer keeps it on every
  // Realtek chip) or not (a MAC that strips it); cal_air_bytes adds the FCS
  // itself, so it takes the payload length the parse matched.
  const size_t air = cal_air_bytes(info.len);
  s.on_cal_frame(card, info, rssi_dbm, crc_ok, air, now_ms);
  return air;
}

void feed_cal_packet(CalSession& s, const uint8_t* bytes, size_t n, uint64_t now_ms) {
  for (const cal::CalMsg& m : cal::decode_all(bytes, n)) s.on_mav(m, now_ms);
}

uint8_t cal_effective_width(uint8_t gs_width, bool linked, uint8_t peer_width) {
  if (!linked || peer_width == 0) return gs_width;
  return std::min(gs_width, peer_width);
}

StatsCalIn cal_sideport(const CalSession& s) {
  StatsCalIn out;
  if (!s.running()) return out;
  const CalSnapshot snap = s.snapshot();
  out.present = true;
  out.state = cal_state_name(snap.state);
  out.sweep_k = static_cast<uint32_t>(snap.sweep_n ? snap.sweep_i + 1 : 0);
  out.sweep_n = static_cast<uint32_t>(snap.sweep_n);
  out.kind = cal_kind_name(snap);
  out.bw = snap.cur.bw;
  out.cell_i = snap.cell_i;
  out.cell_n = snap.cell_n;
  return out;
}

StatsWallsIn walls_sideport(const AutoWalls& a, const CalSession& s) {
  StatsWallsIn out;
  out.present = a.active() || a.runs() > 0;
  if (!out.present) return out;
  out.running = a.active();
  out.run = a.runs() + (a.active() ? 1 : 0);
  if (out.running) {
    const CalSnapshot snap = s.snapshot();
    out.k = static_cast<uint32_t>(snap.sweep_n ? snap.sweep_i + 1 : 0);
    out.n = static_cast<uint32_t>(snap.sweep_n);
    out.ch = snap.cur.channel;
    out.bw = snap.cur.bw;
    out.measuring = snap.state == CalSession::State::Sweep ||
                    snap.state == CalSession::State::AwaitDone;
  }
  if (const AutoWallsResult* r = a.last()) {
    out.needed = r->needed;
    out.held = r->held;
    out.measured = r->measured;
    out.failed = r->failed;
  }
  return out;
}

std::vector<std::string> AutoWallsDriver::tick(CalSession& s, const AutoWallsTickIn& in,
                                               uint64_t now_ms) {
  std::vector<std::string> out;
  AutoWallsIn win;
  win.in_session = in.in_session;
  // Wait for the drone's IDENT; with none coming, its own refusal is the check.
  const bool measures = in.chip ? chip_self_measures(*in.chip) : in.ident_gave_up;
  win.cal_capable = in.in_session && in.cal_capable && measures;
  win.params_complete = in.list == ParamListState::Complete && !in.table_mismatch;
  win.mode_offset = in.pwr_mode == std::optional<std::string>("offset");
  win.cal_busy = s.running() || s.state() == CalSession::State::Picking;
  win.pick_open = in.pick_open;
  win.video = in.video;
  win.cal_air = s.running();
  win.needed = in.needed;
  const uint32_t dismissed_before = walls_.dismissals();
  const bool due = walls_.due(win);
  if (walls_.dismissals() != dismissed_before)
    out.push_back(
        "CAL auto: link lost before the run could start; toggle TX power or restart maburgs to measure");
  if (due && in.width_settled) {
    std::string err;
    if (s.start(nonce_(), win.needed, now_ms, &err, CalRunOpts{false, true, true})) {
      walls_.note_started(win.needed);
      refused_.clear();
      out.push_back("CAL auto: asking the drone for " + std::to_string(win.needed.size()) +
                    " walls");
    } else if (err != refused_) {
      refused_ = err;
      out.push_back("CAL auto: start refused: " + err);
    }
  }
  // Default read while the automatic run goes: the operator turned the
  // measured power off, so the rest of the run is not wanted.
  if (walls_.active() && s.running() && win.in_session && win.params_complete &&
      in.pwr_mode == std::optional<std::string>("none")) {
    s.abort("TX power set to Default");
    walls_.note_stopped();
    out.push_back("CAL auto: stopped: TX power set to Default");
  }
  const uint32_t runs_before = walls_.runs();
  const std::vector<AutoWallsResult::Failed> failed_before =
      walls_.last() ? walls_.last()->failed : std::vector<AutoWallsResult::Failed>{};
  walls_.observe(s.snapshot(), s.sweeps());
  if (walls_.runs() == runs_before && walls_.last()) {
    // An entry the drone finished after the stop left the failed list.
    const auto& now_failed = walls_.last()->failed;
    for (const auto& f : failed_before)
      if (std::none_of(now_failed.begin(), now_failed.end(),
                       [&](const AutoWallsResult::Failed& e) { return e.ch == f.ch && e.bw == f.bw; }))
        out.push_back("CAL auto: " + std::to_string(f.ch) + "/" + std::to_string(f.bw) +
                      " measured after the stop");
  }
  if (walls_.runs() != runs_before) {
    const AutoWallsResult& r = *walls_.last();
    std::string line = "CAL auto: ended needed=" + std::to_string(r.needed) +
                       " held=" + std::to_string(r.held) +
                       " measured=" + std::to_string(r.measured);
    for (const auto& f : r.failed)
      line += " failed=" + std::to_string(f.ch) + "/" + std::to_string(f.bw) + " (" + f.why + ")";
    out.push_back(std::move(line));
  }
  return out;
}

std::vector<std::string> CalNarrator::observe(const CalSnapshot& snap,
                                              const std::vector<cal::SweepSpec>& sweeps) {
  std::vector<std::string> out;
  const CalSnapshot prev = std::move(prev_);
  prev_ = snap;
  const bool was_running = CalSession::is_running(prev.state);
  const bool now_running = CalSession::is_running(snap.state);

  if (!was_running && now_running) {
    std::string list;
    for (size_t i = 0; i < sweeps.size(); ++i) {
      if (i) list += ",";
      list += cal_sweep_token(sweeps[i]);
    }
    out.push_back("calibration started -> " + log_path_ + " sweeps=[" + list +
                  "] ch=" + std::to_string(snap.channel) + " (" + snap.pick_note + ")");
    return out;
  }
  if (!was_running) {
    // A pick that never reached the drone can still end the run.
    if (prev.state == CalSession::State::Picking && snap.state == CalSession::State::Failed)
      out.push_back("calibration failed: " + snap.fail_reason);
    else if (prev.state == CalSession::State::Picking && snap.state == CalSession::State::Idle)
      out.push_back("calibration aborted: " + snap.fail_reason);
    return out;
  }

  // The run was live last tick: report what ended since.
  const bool same_sweep = snap.sweep_i == prev.sweep_i;
  if (prev.state == CalSession::State::Apply &&
      (snap.state != CalSession::State::Apply || !same_sweep)) {
    const std::string what = "calibration apply " + k_of_n(prev.sweep_i, prev.sweep_n) + " " +
                             cal_sweep_token(prev.cur) + ": ";
    const bool ended = snap.state == CalSession::State::Failed ||
                       snap.state == CalSession::State::Idle;
    out.push_back(what + (ended ? snap.fail_reason : std::string("ok")));
  }
  if (snap.state != CalSession::State::Failed && snap.state != CalSession::State::Idle) {
    const size_t end = snap.state == CalSession::State::Done ? snap.sweep_i + 1 : snap.sweep_i;
    for (size_t i = prev.sweep_i; i < end && i < sweeps.size(); ++i) {
      const std::string tok = cal_sweep_token(sweeps[i]);
      const auto sk = std::find(snap.skipped.begin(), snap.skipped.end(), tok);
      std::string how = " done";
      if (sk != snap.skipped.end()) {
        const size_t k = static_cast<size_t>(sk - snap.skipped.begin());
        const std::string why = k < snap.skip_reason.size() ? snap.skip_reason[k] : "unsupported";
        if (why == "unsupported")
          how = " skipped: the drone cannot measure its walls";
        else if (why == "unparked")
          how = " skipped: the drone cannot measure its walls on this channel";
        else if (why == "held")
          how = " skipped: the drone already has this measurement";
        else  // a keep_going run's refusal or failed result
          how = " failed: " + why;
      }
      out.push_back("calibration sweep " + k_of_n(i, sweeps.size()) + " " + tok + how);
    }
  }
  if (snap.state == CalSession::State::Done)
    out.push_back("calibration done");
  else if (snap.state == CalSession::State::Failed)
    out.push_back("calibration failed: " + snap.fail_reason);
  else if (snap.state == CalSession::State::Idle)
    out.push_back("calibration aborted: " + snap.fail_reason);
  return out;
}

}  // namespace maburgs

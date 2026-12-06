// cal_wiring: the drone's calibration replies out of the tunnel into the
// session, the sideport's link.cal input, and the run's stderr narration.
#include "mtest.h"
#include "cal_wiring.h"
#include "auto_walls.h"
#include "cal_control.h"
#include "ladder_controller.h"
#include "cal_picker.h"
#include "cal_session.h"
#include "mabur/cal_mav.h"
#include "mabur/mav.h"

#include <string>
#include <variant>
#include <vector>

using namespace maburgs;
namespace cal = mabur::cal;
using State = CalSession::State;

namespace {
const std::vector<cal::SweepSpec> kRun = {{cal::Kind::Wall, 20, 36}, {cal::Kind::Capacity, 20}};

std::vector<uint8_t> drone_packet(const cal::CalMsg& m) {
  return cal::encode(m, mabur::mav::kSysId, 191, mabur::mav::kChanGsLocal);
}

// The drone's report of a finished wall measurement.
cal::SweepDone wall_report(uint32_t nonce, uint8_t seq, uint8_t ch, uint8_t bw,
                           cal::WallResult r = cal::WallResult::Ok) {
  cal::SweepDone d;
  d.nonce = nonce;
  d.seq = seq;
  d.wall_result = r;
  d.channel = ch;
  d.bw = bw;
  d.walls = {63, 63, 63, 63, 44, 26, 24, 20};
  d.anchor = 39;
  return d;
}

CalSnapshot snap(State st, size_t sweep_i, cal::SweepSpec cur = {cal::Kind::Wall, 20, 36}) {
  CalSnapshot s;
  s.state = st;
  s.sweep_i = sweep_i;
  s.sweep_n = kRun.size();
  s.cur = cur;
  s.channel = 149;
  s.pick_note = "auto: 149 is the best member";
  return s;
}
}  // namespace

// --- feed_cal_packet ----------------------------------------------------

TEST(air_bytes_count_the_qos_data_header_and_the_fcs) {
  // The drone's RadioTx sends every calibration frame as QoS-Data: a
  // 24-byte dot11 header plus 2 bytes of QoS control, then the body, then
  // the 4-byte FCS.
  CHECK(kCalDot11HeaderLen == 26);
  CHECK(cal_air_bytes(1405) == 1435);
}

TEST(a_received_body_charges_the_fcs_once) {
  // The RX path hands the session the dot11 body with the 802.11 FCS still
  // on its tail (devourer keeps it on every Realtek chip); a body that
  // arrives without one (a MAC that strips it) is charged the same.
  CalSession s(CalSessionCfg{});
  const uint8_t fcs[4] = {0xDE, 0xAD, 0xBE, 0xEF};
  for (const size_t payload : {size_t{64}, size_t{1405}}) {
    auto body = cal::build_cal_payload(cal::Kind::Capacity, 3, 5, 20, cal::kFlagStbc, 9, payload);
    CHECK(route_cal_body(s, 0, body.data(), body.size(), -60, true, 1000) == 26 + payload + 4);
    body.insert(body.end(), fcs, fcs + 4);
    CHECK(route_cal_body(s, 0, body.data(), body.size(), -60, true, 1000) == 26 + payload + 4);
  }
  // Not a calibration frame: nothing charged, the caller routes it on.
  const std::vector<uint8_t> video(200, 0x11);
  CHECK(route_cal_body(s, 0, video.data(), video.size(), -60, true, 1000) == 0);
}

TEST(a_sweep_ack_from_the_tunnel_moves_the_session_on) {
  CalSession s(CalSessionCfg{});
  s.set_peer(true, true);
  std::string err;
  REQUIRE(s.start(77, kRun, 1000, &err));
  auto cmd = s.due_mav(1000);
  REQUIRE(cmd.has_value());
  const auto* sc = std::get_if<cal::SweepCmd>(&*cmd);
  REQUIRE(sc != nullptr);
  cal::SweepAck ack;
  ack.nonce = sc->nonce;
  ack.seq = sc->seq;
  ack.start_in_ms = 0;
  const auto pkt = drone_packet(cal::CalMsg{ack});
  feed_cal_packet(s, pkt.data(), pkt.size(), 1010);
  CHECK(s.state() == State::Sweep);
}

TEST(garbage_and_out_of_place_messages_change_nothing) {
  CalSession s(CalSessionCfg{});
  s.set_peer(true, true);
  std::string err;
  REQUIRE(s.start(77, kRun, 1000, &err));
  REQUIRE(s.due_mav(1000).has_value());
  const std::vector<uint8_t> junk = {0xFD, 1, 2, 3, 4, 5};
  feed_cal_packet(s, junk.data(), junk.size(), 1010);
  cal::SweepDone d;   // a SweepDone before the ack: not this state's
  d.nonce = 77;
  const auto pkt = drone_packet(cal::CalMsg{d});
  feed_cal_packet(s, pkt.data(), pkt.size(), 1010);
  CHECK(s.state() == State::AwaitAck);
}

// --- cal_sideport --------------------------------------------------------

TEST(sideport_block_is_absent_while_no_run_owns_the_air) {
  CalSession s(CalSessionCfg{});
  CHECK(!cal_sideport(s).present);
  s.set_peer(true, true);
  std::string err;
  REQUIRE(s.start(77, kRun, 1000, &err));
  const StatsCalIn in = cal_sideport(s);
  CHECK(in.present);
  CHECK(in.state == "await_ack");
  CHECK(in.sweep_k == 1 && in.sweep_n == 2);
  CHECK(in.kind == "wall");
  CHECK(in.bw == 20);
  s.abort("operator abort");
  CHECK(!cal_sideport(s).present);
}

// --- naming helpers ------------------------------------------------------

TEST(kind_names) {
  CHECK(std::string(cal_kind_name(snap(State::Sweep, 0))) == "wall");
  CHECK(std::string(cal_kind_name(snap(State::Sweep, 1, {cal::Kind::Capacity, 20}))) ==
        "capacity");
  CHECK(std::string(cal_state_name(State::AwaitDone)) == "await_done");
}

// --- CalNarrator ---------------------------------------------------------

TEST(narrator_names_the_run_once_at_the_first_command) {
  CalNarrator n("/x/cal.log");
  CHECK(n.observe(snap(State::Idle, 0), kRun).empty());
  CHECK(n.observe(snap(State::Picking, 0), kRun).empty());
  auto l = n.observe(snap(State::AwaitAck, 0), kRun);
  REQUIRE(l.size() == 1);
  CHECK(l[0] ==
        "calibration started -> /x/cal.log sweeps=[power20@36,cap20] ch=149 "
        "(auto: 149 is the best member)");
  CHECK(n.observe(snap(State::Sweep, 0), kRun).empty());
  CHECK(n.observe(snap(State::AwaitDone, 0), kRun).empty());
}

TEST(narrator_reports_each_apply_each_sweep_and_the_end) {
  CalNarrator n("/x/cal.log");
  n.observe(snap(State::Idle, 0), kRun);
  n.observe(snap(State::AwaitAck, 0), kRun);
  n.observe(snap(State::Sweep, 0), kRun);
  auto l = n.observe(snap(State::AwaitAck, 1, {cal::Kind::Capacity, 20}), kRun);
  REQUIRE(l.size() == 1);
  CHECK(l[0] == "calibration sweep 1/2 power20@36 done");
  n.observe(snap(State::Apply, 1, {cal::Kind::Capacity, 20}), kRun);
  l = n.observe(snap(State::Done, 1, {cal::Kind::Capacity, 20}), kRun);
  REQUIRE(l.size() == 3);
  CHECK(l[0] == "calibration apply 2/2 cap20: ok");
  CHECK(l[1] == "calibration sweep 2/2 cap20 done");
  CHECK(l[2] == "calibration done");
  CHECK(n.observe(snap(State::Done, 1, {cal::Kind::Capacity, 20}), kRun).empty());
}

TEST(narrator_names_a_skipped_wall_sweep) {
  CalNarrator n("/x/cal.log");
  n.observe(snap(State::AwaitAck, 0), kRun);
  CalSnapshot next = snap(State::AwaitAck, 1, {cal::Kind::Capacity, 20});
  next.skipped = {"power20@36"};
  next.skip_reason = {"unsupported"};
  auto l = n.observe(next, kRun);
  REQUIRE(l.size() == 1);
  CHECK(l[0] == "calibration sweep 1/2 power20@36 skipped: the drone cannot measure its walls");
}

TEST(narrator_names_a_wall_sweep_skipped_on_an_unparked_channel) {
  CalNarrator n("/x/cal.log");
  n.observe(snap(State::AwaitAck, 0), kRun);
  CalSnapshot next = snap(State::AwaitAck, 1, {cal::Kind::Capacity, 20});
  next.skipped = {"power20@36"};
  next.skip_reason = {"unparked"};
  auto l = n.observe(next, kRun);
  REQUIRE(l.size() == 1);
  CHECK(l[0] == "calibration sweep 1/2 power20@36 skipped: the drone cannot measure its walls on this channel");
}

TEST(narrator_tells_a_held_wall_sweep_and_a_failed_one_from_an_unmeasurable_one) {
  auto line = [](const char* reason) {
    CalNarrator n("/x/cal.log");
    n.observe(snap(State::AwaitAck, 0), kRun);
    CalSnapshot next = snap(State::AwaitAck, 1, {cal::Kind::Capacity, 20});
    next.skipped = {"power20@36"};
    next.skip_reason = {reason};
    auto l = n.observe(next, kRun);
    return l.size() == 1 ? l[0] : std::string();
  };
  CHECK(line("held") == "calibration sweep 1/2 power20@36 skipped: the drone already has this measurement");
  CHECK(line("disturbed") == "calibration sweep 1/2 power20@36 failed: disturbed");
  CHECK(line("channel not in the drone's set") ==
        "calibration sweep 1/2 power20@36 failed: channel not in the drone's set");
}

TEST(narrator_reports_a_refused_apply_with_its_reason) {
  const cal::SweepSpec cap{cal::Kind::Capacity, 20};
  CalNarrator n("/x/cal.log");
  n.observe(snap(State::AwaitAck, 1, cap), kRun);
  n.observe(snap(State::Apply, 1, cap), kRun);
  CalSnapshot f = snap(State::Failed, 1, cap);
  f.fail_reason = "apply refused by the drone: no offset mode";
  auto l = n.observe(f, kRun);
  REQUIRE(l.size() == 2);
  CHECK(l[0] == "calibration apply 2/2 cap20: apply refused by the drone: no offset mode");
  CHECK(l[1] == "calibration failed: apply refused by the drone: no offset mode");
}

TEST(narrator_reports_an_abort) {
  CalNarrator n("/x/cal.log");
  n.observe(snap(State::AwaitAck, 0), kRun);
  n.observe(snap(State::Sweep, 0), kRun);
  CalSnapshot a = snap(State::Idle, 0);
  a.fail_reason = "operator abort";
  auto l = n.observe(a, kRun);
  REQUIRE(l.size() == 1);
  CHECK(l[0] == "calibration aborted: operator abort");
  // A sweep with no apply goes straight on: one done line, no apply line.
  CalNarrator m("/x/cal.log");
  m.observe(snap(State::AwaitDone, 0), kRun);
  l = m.observe(snap(State::AwaitAck, 1, {cal::Kind::Capacity, 20}), kRun);
  REQUIRE(l.size() == 1);
  CHECK(l[0] == "calibration sweep 1/2 power20@36 done");
}

// --- effective width -----------------------------------------------------

TEST(effective_width_is_the_narrower_of_the_gs_and_the_linked_drone) {
  CHECK(cal_effective_width(40, /*linked=*/true, /*peer_width=*/20) == 20);
  CHECK(cal_effective_width(40, true, 40) == 40);
  CHECK(cal_effective_width(20, true, 40) == 20);
  // No Telem width yet, or no link: the GS's own width.
  CHECK(cal_effective_width(40, true, 0) == 40);
  CHECK(cal_effective_width(40, false, 20) == 40);
}

TEST(a_bare_start_on_a_40_gs_linked_to_a_20_drone_runs_two_sweeps) {
  LadderCfg ladder;
  ladder.ladder.push_back({4, 0.5, 0.5, 40});
  const uint8_t w = cal_effective_width(40, true, 20);
  CalSession s(CalSessionCfg{});
  s.set_peer(true, true);
  std::string reply;
  REQUIRE(CalControl::apply("start", s, &reply, default_sweeps(w, ladder), w));
  REQUIRE(s.sweeps().size() == 2);
  CHECK(s.sweeps()[0].bw == 20 && s.sweeps()[1].bw == 20);
  // And a 40 token is refused against that drone.
  s.abort("x");
  CHECK(!CalControl::apply("start power40", s, &reply, default_sweeps(w, ladder), w));
  CHECK(reply == "err refused: GS receiver width is 20 (load a 40 MHz ladder to calibrate 40 MHz)");
}

// --- CalSession::is_running ----------------------------------------------

TEST(is_running_is_await_ack_through_apply) {
  CHECK(!CalSession::is_running(State::Idle));
  CHECK(!CalSession::is_running(State::Picking));
  CHECK(CalSession::is_running(State::AwaitAck));
  CHECK(CalSession::is_running(State::Analyze));
  CHECK(CalSession::is_running(State::Apply));
  CHECK(!CalSession::is_running(State::Done));
  CHECK(!CalSession::is_running(State::Failed));
}

// --- walls_sideport ------------------------------------------------------

TEST(walls_sideport_follows_the_session) {
  const std::vector<cal::SweepSpec> asked = {{cal::Kind::Wall, 40, 64}, {cal::Kind::Wall, 40, 112}};
  CalSession s(CalSessionCfg{});
  s.set_peer(true, true);
  std::string err;
  REQUIRE(s.start(90, asked, 0, &err, CalRunOpts{false, true, true}));
  AutoWalls a;
  a.note_started(asked);
  CHECK(!walls_sideport(AutoWalls{}, s).present);
  // The first entry is held: the session moves on to the second at once.
  REQUIRE(s.due_mav(0).has_value());
  s.on_mav(cal::SweepAck{90, 0, cal::AckResult::Held, 0, 0}, 10);
  REQUIRE(s.due_mav(20).has_value());
  a.observe(s.snapshot(), s.sweeps());
  REQUIRE(s.state() == State::AwaitAck);
  StatsWallsIn w = walls_sideport(a, s);
  CHECK(w.present && w.running);
  CHECK(w.run == 1);
  CHECK(w.k == 2 && w.n == 2);
  CHECK(w.ch == 112 && w.bw == 40);
  CHECK(!w.measuring);
  s.on_mav(cal::SweepAck{90, 1, cal::AckResult::Accepted, 0, 0}, 30);
  REQUIRE(s.state() == State::Sweep);
  a.observe(s.snapshot(), s.sweeps());
  w = walls_sideport(a, s);
  CHECK(w.running && w.k == 2 && w.n == 2 && w.ch == 112 && w.bw == 40);
  CHECK(w.measuring);
  // Past the sweep's planned end the session waits for the report: still measuring.
  const uint64_t late = 30 + cal::kWallDeadlineMs + 100;
  s.due_mav(late);
  REQUIRE(s.state() == State::AwaitDone);
  a.observe(s.snapshot(), s.sweeps());
  CHECK(walls_sideport(a, s).measuring);
  s.on_mav(wall_report(90, 1, 112, 40), late + 10);
  REQUIRE(s.state() == State::Done);
  a.observe(s.snapshot(), s.sweeps());
  w = walls_sideport(a, s);
  CHECK(w.present && !w.running);
  CHECK(w.run == 1);
  CHECK(w.needed == 2 && w.held == 1 && w.measured == 1);
  CHECK(w.failed.empty());
  // A second run whose one entry comes back disturbed: the tally names it.
  const std::vector<cal::SweepSpec> again = {{cal::Kind::Wall, 20, 64}};
  REQUIRE(s.start(91, again, late + 100, &err, CalRunOpts{false, true, true}));
  a.note_started(again);
  REQUIRE(s.due_mav(late + 100).has_value());
  s.on_mav(cal::SweepAck{91, 0, cal::AckResult::Accepted, 0, 0}, late + 110);
  s.on_mav(wall_report(91, 0, 64, 20, cal::WallResult::Disturbed), late + 200);
  REQUIRE(s.state() == State::Done);
  a.observe(s.snapshot(), s.sweeps());
  w = walls_sideport(a, s);
  CHECK(!w.running && w.run == 2);
  CHECK(w.needed == 1 && w.held == 0 && w.measured == 0);
  REQUIRE(w.failed.size() == 1);
  CHECK(w.failed[0].ch == 64 && w.failed[0].bw == 20 && w.failed[0].why == "disturbed");
}

// --- AutoWallsDriver -----------------------------------------------------

namespace {
const std::vector<cal::SweepSpec> kWalls = {{cal::Kind::Wall, 40, 64}, {cal::Kind::Wall, 40, 112}};

// Everything an automatic run waits for holds.
AutoWallsTickIn ready() {
  AutoWallsTickIn in;
  in.in_session = true;
  in.cal_capable = true;
  in.list = ParamListState::Complete;
  in.pwr_mode = "offset";
  in.chip = "RTL8822E";
  in.video = true;
  in.needed = kWalls;
  return in;
}

// A pick that never finishes: a default start against it stays in Picking.
struct EndlessPick : CalPicker {
  Mode mode() const override { return Mode::Auto; }
  uint8_t op() const override { return 36; }
  void begin_measure(uint64_t) override {}
  std::optional<uint8_t> measured_best() override { return std::nullopt; }
  bool order_relocate(uint8_t) override { return false; }
  std::optional<bool> relocate_settled() override { return std::nullopt; }
  void cancel() override {}
};
}  // namespace

TEST(auto_walls_driver_waits_for_a_whole_table_a_mode_value_and_a_free_session) {
  CalSession s(CalSessionCfg{});
  s.set_peer(true, true);
  AutoWallsDriver d([] { return 4242u; });
  AutoWallsTickIn in = ready();
  in.table_mismatch = true;
  CHECK(d.tick(s, in, 1000).empty());
  in = ready();
  in.list = ParamListState::Partial;
  CHECK(d.tick(s, in, 1010).empty());
  in = ready();
  in.pwr_mode = std::nullopt;
  CHECK(d.tick(s, in, 1020).empty());
  in.pwr_mode = "none";
  CHECK(d.tick(s, in, 1030).empty());
  CHECK(s.state() == State::Idle);
  CHECK(!d.walls().active());
  // A manual run's channel pick holds it back too.
  EndlessPick p;
  CalSession picking(CalSessionCfg{}, nullptr, &p);
  picking.set_peer(true, true);
  std::string err;
  REQUIRE(picking.start(5, kRun, 1040, &err));
  REQUIRE(picking.state() == State::Picking);
  CHECK(d.tick(picking, ready(), 1050).empty());
  CHECK(!d.walls().active());
}

TEST(auto_walls_driver_starts_a_run_and_says_so_once) {
  CalSession s(CalSessionCfg{});
  s.set_peer(true, true);
  AutoWallsDriver d([] { return 4242u; });
  const auto lines = d.tick(s, ready(), 1000);
  REQUIRE(lines.size() == 1);
  CHECK(lines[0] == "CAL auto: asking the drone for 2 walls");
  CHECK(d.walls().active());
  CHECK(s.state() == State::AwaitAck);
  CHECK(s.sweeps().size() == 2);
  const auto cmd = s.due_mav(1000);
  REQUIRE(cmd.has_value());
  const auto* sc = std::get_if<cal::SweepCmd>(&*cmd);
  REQUIRE(sc != nullptr);
  CHECK(sc->if_missing);
  CHECK(sc->channel == 64);
  CHECK(sc->nonce == 4242u);
  CHECK(d.tick(s, ready(), 1010).empty());
}

TEST(auto_walls_driver_never_asks_a_drone_whose_card_cannot_measure) {
  CalSession s(CalSessionCfg{});
  s.set_peer(true, true);
  AutoWallsDriver d([] { return 4242u; });
  AutoWallsTickIn in = ready();
  in.chip = "RTL8822C";
  CHECK(d.tick(s, in, 1000).empty());
  CHECK(d.tick(s, in, 1010).empty());
  CHECK(s.state() == State::Idle);
  CHECK(!d.walls().active());
}

TEST(auto_walls_driver_waits_for_the_drone_ident_unless_it_never_comes) {
  CalSession s(CalSessionCfg{});
  s.set_peer(true, true);
  AutoWallsDriver d([] { return 4242u; });
  AutoWallsTickIn in = ready();
  in.chip = std::nullopt;
  CHECK(d.tick(s, in, 1000).empty());
  CHECK(!d.walls().active());
  // No answer at all: the drone's own refusal is the check.
  in.ident_gave_up = true;
  CHECK(d.tick(s, in, 1010).size() == 1);
  CHECK(d.walls().active());
}

TEST(auto_walls_driver_logs_each_refusal_once) {
  CalSession s(CalSessionCfg{});
  s.set_peer(false, std::nullopt);  // the session's own view: link down
  AutoWallsDriver d([] { return 4242u; });
  auto lines = d.tick(s, ready(), 1000);
  REQUIRE(lines.size() == 1);
  CHECK(lines[0] == "CAL auto: start refused: refused: link is down");
  CHECK(d.tick(s, ready(), 1010).empty());
  CHECK(d.tick(s, ready(), 1020).empty());
  CHECK(!d.walls().active());
  s.set_peer(true, std::nullopt);
  lines = d.tick(s, ready(), 1030);
  REQUIRE(lines.size() == 1);
  CHECK(lines[0] == "CAL auto: start refused: refused: waiting for drone telemetry");
  CHECK(d.tick(s, ready(), 1040).empty());
}

TEST(auto_walls_driver_names_each_failed_entry_when_the_run_ends) {
  CalSession s(CalSessionCfg{});
  s.set_peer(true, true);
  AutoWallsDriver d([] { return 4242u; });
  REQUIRE(d.tick(s, ready(), 1000).size() == 1);
  const auto c0 = s.due_mav(1000);
  REQUIRE(c0.has_value());
  const uint32_t nonce = std::get<cal::SweepCmd>(*c0).nonce;
  s.on_mav(cal::SweepAck{nonce, 0, cal::AckResult::Held, 0, 0}, 1010);
  REQUIRE(s.due_mav(1020).has_value());
  s.on_mav(cal::SweepAck{nonce, 1, cal::AckResult::Accepted, 0, 0}, 1030);
  CHECK(d.tick(s, ready(), 1040).empty());
  s.on_mav(wall_report(nonce, 1, 112, 40, cal::WallResult::Disturbed), 2000);
  REQUIRE(s.state() == State::Done);
  const auto lines = d.tick(s, ready(), 2010);
  REQUIRE(lines.size() == 1);
  CHECK(lines[0] == "CAL auto: ended needed=2 held=1 measured=0 failed=112/40 (disturbed)");
  CHECK(!d.walls().active());
  CHECK(d.walls().runs() == 1);
}

TEST(auto_walls_driver_says_when_a_failed_entry_is_measured_after_the_stop) {
  CalSession s(CalSessionCfg{});
  s.set_peer(true, true);
  AutoWallsDriver d([] { return 4242u; });
  REQUIRE(d.tick(s, ready(), 1000).size() == 1);
  const auto c0 = s.due_mav(1000);
  REQUIRE(c0.has_value());
  const uint32_t nonce = std::get<cal::SweepCmd>(*c0).nonce;
  s.on_mav(cal::SweepAck{nonce, 0, cal::AckResult::Accepted, 0, 0}, 1010);
  s.abort("operator abort");
  auto lines = d.tick(s, ready(), 1020);
  REQUIRE(lines.size() == 1);
  CHECK(lines[0] ==
        "CAL auto: ended needed=2 held=0 measured=0 failed=64/40 (operator abort) failed=112/40 "
        "(operator abort)");
  // The drone heard no Abort while it measured 64: its report comes after.
  s.on_mav(wall_report(nonce, 0, 64, 40), 5000);
  lines = d.tick(s, ready(), 5010);
  REQUIRE(lines.size() == 1);
  CHECK(lines[0] == "CAL auto: 64/40 measured after the stop");
  CHECK(d.tick(s, ready(), 5020).empty());
}

TEST(auto_walls_driver_says_once_when_the_link_drops_before_the_run) {
  CalSession s(CalSessionCfg{});
  s.set_peer(true, true);
  AutoWallsDriver d([] { return 4242u; });
  AutoWallsTickIn in = ready();
  in.pick_open = true;
  CHECK(d.tick(s, in, 1000).empty());
  in.in_session = false;
  const auto lines = d.tick(s, in, 1010);
  REQUIRE(lines.size() == 1);
  CHECK(lines[0] ==
        "CAL auto: link lost before the run could start; toggle TX power or restart maburgs to measure");
  CHECK(d.tick(s, in, 1020).empty());
  // The re-link asks nothing, and its own drop has nothing left to dismiss.
  in = ready();
  CHECK(d.tick(s, in, 1030).empty());
  CHECK(!d.walls().active());
  in.in_session = false;
  CHECK(d.tick(s, in, 1040).empty());
}

TEST(auto_walls_driver_says_nothing_for_a_drone_that_could_not_trigger) {
  using F = void (*)(AutoWallsTickIn&);
  const F cant[] = {
      [](AutoWallsTickIn& i) { i.cal_capable = false; },
      [](AutoWallsTickIn& i) { i.table_mismatch = true; },
  };
  for (F f : cant) {
    CalSession s(CalSessionCfg{});
    s.set_peer(true, true);
    AutoWallsDriver d([] { return 4242u; });
    AutoWallsTickIn in = ready();
    in.pick_open = true;
    f(in);
    CHECK(d.tick(s, in, 1000).empty());
    in.in_session = false;
    CHECK(d.tick(s, in, 1010).empty());
    // Still dismissed: the re-link asks nothing.
    CHECK(d.tick(s, ready(), 1020).empty());
    CHECK(!d.walls().active());
  }
}

TEST(auto_walls_wait_for_width_then_start) {
  CalSession s(CalSessionCfg{});
  s.set_peer(true, true);
  AutoWallsDriver d([] { return 4242u; });
  AutoWallsTickIn in = ready();
  in.width_settled = false;
  CHECK(d.tick(s, in, 1000).empty());
  CHECK(!d.walls().active());
  CHECK(s.state() == State::Idle);
  const auto lines = d.tick(s, ready(), 1010);
  REQUIRE(lines.size() == 1);
  CHECK(lines[0] == "CAL auto: asking the drone for 2 walls");
}

TEST(auto_walls_wait_for_width_does_not_eat_the_trigger) {
  CalSession s(CalSessionCfg{});
  s.set_peer(true, true);
  AutoWallsDriver d([] { return 4242u; });
  AutoWallsTickIn in = ready();
  in.width_settled = false;
  for (uint64_t t = 1000; t < 1030; t += 10) CHECK(d.tick(s, in, t).empty());
  CHECK(d.tick(s, ready(), 1030).size() == 1);
  CHECK(d.walls().active());
}

TEST(auto_walls_driver_keeps_a_trigger_through_a_calibration_lapse) {
  CalSession s(CalSessionCfg{});
  s.set_peer(true, true);
  AutoWallsDriver d([] { return 4242u; });
  std::string err;
  REQUIRE(s.start(5, kRun, 1000, &err, CalRunOpts{false, false, false}));
  CHECK(d.tick(s, ready(), 1010).empty());
  AutoWallsTickIn in = ready();
  in.in_session = false;  // the manual run's sweep lapses the session
  CHECK(d.tick(s, in, 1020).empty());
  s.abort("done");
  REQUIRE(!s.running());
  const auto lines = d.tick(s, ready(), 1030);
  REQUIRE(lines.size() == 1);
  CHECK(lines[0] == "CAL auto: asking the drone for 2 walls");
}

TEST(auto_walls_driver_stops_its_run_when_tx_power_reads_default) {
  CalSession s(CalSessionCfg{});
  s.set_peer(true, true);
  AutoWallsDriver d([] { return 4242u; });
  REQUIRE(d.tick(s, ready(), 1000).size() == 1);
  REQUIRE(s.due_mav(1000).has_value());
  // Not readable yet: a partial list does not stop it.
  AutoWallsTickIn in = ready();
  in.pwr_mode = "none";
  in.list = ParamListState::Partial;
  CHECK(d.tick(s, in, 1010).empty());
  CHECK(s.running());
  in.list = ParamListState::Complete;
  const auto lines = d.tick(s, in, 1020);
  REQUIRE(lines.size() == 2);
  CHECK(lines[0] == "CAL auto: stopped: TX power set to Default");
  CHECK(lines[1] == "CAL auto: ended needed=2 held=0 measured=0");
  CHECK(s.state() == State::Idle);
  CHECK(!d.walls().active());
  REQUIRE(d.walls().last() != nullptr);
  // The operator asked for it: nothing reads as a failed measurement.
  CHECK(d.walls().last()->failed.empty());
  CHECK(walls_sideport(d.walls(), s).failed.empty());

  // A manual run is never stopped by it.
  CalSession m(CalSessionCfg{});
  m.set_peer(true, true);
  AutoWallsDriver dm([] { return 4242u; });
  std::string err;
  REQUIRE(m.start(5, kRun, 2000, &err, CalRunOpts{false, false, false}));
  CHECK(dm.tick(m, in, 2010).empty());
  CHECK(m.running());
}

MTEST_MAIN

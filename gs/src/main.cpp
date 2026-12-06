// maburgs — mabur ground station daemon.
// Plan 1 scope: the dry-run datapath (frame file -> aggregator -> frame tail
// -> AU records; the original RTP output was deleted in PR C).
// Plan 2 scope: real-radio mode (N-card front-ends, control loop, card failover).
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "aggregator.h"
#include "au_doorbell.h"
#include "au_log.h"
#include "au_ring.h"
#include "au_ring_sink.h"
#include "body_queue.h"
#include "cal_control.h"
#include "rec_control.h"
#include "rx_path.h"
#include "cal_log.h"
#include "card_scan.h"
#include "config.h"
#include "ctl_log.h"
#include "debug_session.h"
#include "frame_file_source.h"
#include "frame_stream.h"
#include "gs_config_apply.h"
#include "gs_core.h"
#include "gs_host.h"
#include "ladder_residual.h"
#include "log_writer.h"
#ifdef MABUR_LOSS_SIM
#include "loss_control.h"
#endif
#include "mav_endpoint.h"
#include "mabur/channel_file.h"
#include "mabur/channel_set.h"
#include "mabur/rc_proto.h"
#include "mabur/sw_wire.h"
#include "probe_log.h"
#include "fec_log.h"
#include "refresh_requester.h"
#include "link_card.h"
#include "radio_frontend.h"
#include "remote_card.h"
#include "scan_log.h"
#include "stats_exporter.h"
#include "stats_sink.h"
#include "udp_sink.h"

namespace {

std::atomic<bool> g_stop{false};
std::atomic<bool> g_dump{false};
void on_signal(int) { g_stop.store(true); }
void on_usr1(int) { g_dump.store(true); }

uint64_t mono_ms() {
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now().time_since_epoch()).count());
}

// Same clock the au ring writer stamps t_first_us/t_complete_us with
// (clock_gettime CLOCK_MONOTONIC) -- steady_clock == CLOCK_MONOTONIC on
// this glibc/Linux target, so this µs value and the ring's µs stamps share
// one timebase and are directly subtractable (see the fec-segment comment
// in run_radio's end_frame lambda).
uint64_t mono_us() {
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::microseconds>(
          std::chrono::steady_clock::now().time_since_epoch()).count());
}

void usage() {
  std::fprintf(stderr,
               "usage: maburgs -c <config.toml> --dry-run --in <frames.bin>\n"
               "               [--cards N] [--drop-pct P] [--seed S] [--out-aus <file>]\n"
               "       maburgs -c <config.toml> [--no-usb]"
#ifdef MABUR_LOSS_SIM
               " [--loss-sim [port]]"
#endif
               "\n\n"
               "  --no-usb   skip the USB card scan; receive on radio.relays only\n"
#ifdef MABUR_LOSS_SIM
               "  --loss-sim [port]  BENCH ONLY: bind a loopback UDP command\n"
               "                     socket (default port 8302) for injecting\n"
               "                     per-stream loss. Starts at zero; see\n"
               "                     tools/bench/losssim.py.\n"
               "                     Injection is INDEPENDENT PER CARD, so a\n"
               "                     body only reaches the decoder as lost when\n"
               "                     every card drops it: `sN loss=X` sets the\n"
               "                     per-card rate, `sN eff=X` sets the nominal\n"
               "                     union rate (percard^ncards) and solves for\n"
               "                     per-card. Replies always state both.\n"
               "                     `eff` is NOMINAL -- it assumes every card\n"
               "                     heard every body, which only holds on a\n"
               "                     clean link; on a link already losing\n"
               "                     bodies the true injected loss is higher.\n"
               "                     Record real loss from the stats sideport's\n"
               "                     per-stream counters, never from the dial.\n"
#endif
               );
}

// Dry-run AU capture for the e2e: one LP record per reassembled AU --
// u32 total_len | u8 sid | u8 flags (framewire idr|discont, bit 0x04 =
// complete here (NOT the ring's 0x80 -- this LP format is local to the
// dry-run/e2e pair)) | u32 pts_us | Annex-B bytes. Parsed by
// tests/integration/verify_aus.py; keep the two in sync.
struct AuFileOut {
  FILE* f = nullptr;
  uint64_t written = 0;
  std::vector<uint8_t> au;
  mabur::framewire::FrameHdr hdr{};
  uint8_t sid = 0;
  bool in_au = false;
  bool open(const char* path) { f = fopen(path, "wb"); return f != nullptr; }
  ~AuFileOut() { if (f) fclose(f); }
  void begin(const mabur::framewire::FrameHdr& h, uint8_t s) {
    if (!f) return;
    hdr = h; sid = s; au.clear(); in_au = true;
  }
  void append(const uint8_t* d, size_t n) {
    if (f && in_au) au.insert(au.end(), d, d + n);
  }
  void finish(bool complete) {
    // Host-endian fwrite of the u32 fields; verify_aus.py unpacks "<I".
    // Fine on every LE host in play (the dry-run only runs on the x86-64
    // dev box); explicit LE serialization needed if that ever changes.
    if (!f || !in_au) return;
    in_au = false;
    const uint32_t len = static_cast<uint32_t>(au.size());
    const uint8_t flags = static_cast<uint8_t>(hdr.flags | (complete ? 0x04 : 0));
    fwrite(&len, 4, 1, f);
    fwrite(&sid, 1, 1, f);
    fwrite(&flags, 1, 1, f);
    fwrite(&hdr.pts_us, 4, 1, f);
    if (len) fwrite(au.data(), 1, len, f);
    ++written;
  }
};

// `cfg` is the config the daemon booted with; everything built from it
// below is built once. The keys an operator may change while this runs
// (gs_config_apply.h) are owned by `cfg_apply` and reach the process
// through its hooks, which change live objects -- the core's (static pin,
// ladder, channel pin, NACK switch, MSP sink) and the debug logs. The core
// reads those objects for a live key, never `cfg`: they change at the apply
// and move back on a revert, where the applier's own copy changes only once
// the file holds the value.
#ifdef MABUR_LOSS_SIM
static int run_radio(const maburgs::Config& cfg, const std::string& cfg_path,
                     bool no_usb, int loss_sim_port) {
#else
static int run_radio(const maburgs::Config& cfg, const std::string& cfg_path,
                     bool no_usb) {
#endif
  maburgs::GsHost host;
  maburgs::GsLogs logs;
  maburgs::GsOpts opts;
  opts.gaplog = std::getenv("MABUR_GAPLOG") != nullptr;
  opts.hop_debug = std::getenv("MABUR_HOP_DEBUG") != nullptr;
  opts.store_name = mabur::kGsChannelFile;
  host.log = [](const std::string& l) { std::fprintf(stderr, "%s\n", l.c_str()); };
  host.now_ms = [] { return mono_ms(); };
  host.now_us = [] { return mono_us(); };
  host.sleep_ms = [](int ms) {
    if (ms > 0) std::this_thread::sleep_for(std::chrono::milliseconds(ms));
  };
  std::random_device run_rd;
  host.random_u32 = [&run_rd] { return static_cast<uint32_t>(run_rd()); };
  host.store_channel = [](uint8_t ch) {
    return mabur::write_channel_file(mabur::kGsChannelFile, ch);
  };
  // The receiver width the link config implies (derived_width): 40 if the
  // ladder has a 40 MHz rung (adaptive) or static_bw is 40 (fixed), else
  // 20. There is no radio.width key any more to disagree with this.
  const uint8_t rx_width = maburgs::derived_width(cfg.link);

  std::fprintf(stderr, "fec: symbol_size=[%d,%d] seq_horizon=%d\n",
               cfg.fec.symbol_size[0], cfg.fec.symbol_size[1],
               cfg.fec.seq_horizon);

  // Ladder feasibility log: one line per effective (post-max_mcs-filter)
  // rung, so a boot log alone tells you whether the configured ladder can
  // physically carry the video the encoder is about to be told to produce.
  for (size_t i = 0; i < cfg.link.ladder_cfg.ladder.size(); ++i) {
    const maburgs::Rung& rung = cfg.link.ladder_cfg.ladder[i];
    const auto spec = mabur::rc::ladder_from(mabur::rc::PhyMode::HT,
                                              static_cast<uint8_t>(rung.mcs),
                                              static_cast<uint8_t>(rung.bw));
    // Same-rate fixed pairs: both sids run the same PHY rate,
    // so one `rate` covers the whole rung; only the per-sid overhead
    // (hence per-sid budget) still differs.
    const double rate = mabur::rc::phy_rate_mbps(spec[0]);
    const double denom = 0.5 * (1 + rung.overhead_base) / rate +
                         0.5 * (1 + rung.overhead_enh) / rate;
    const double src_mbps = 0.65 / denom;
    std::fprintf(stderr,
                 "ladder[%zu]: mcs%d/%d ov %.2f/%.2f budgets=%.0f%%/%.0f%% ~%.1f Mbps src\n",
                 i, rung.mcs, rung.bw, rung.overhead_base, rung.overhead_enh,
                 100.0 * rung.overhead_base / (1 + rung.overhead_base),
                 100.0 * rung.overhead_enh / (1 + rung.overhead_enh), src_mbps);
  }

  std::signal(SIGINT, on_signal);
  std::signal(SIGTERM, on_signal);
  std::signal(SIGUSR1, on_usr1);

  // Card discovery. With no [[radio.cards]] in the config the bus is the
  // source of truth: probe every device the chip itself claims as a
  // supported radio and receive on all of them. The wait exists because
  // maburgs starts during boot, with USB enumeration still in flight --
  // deciding on the first poll is how a two-card GS silently becomes a
  // one-card GS for the whole flight. Fixed for the process lifetime once
  // settled: Aggregator, TxSelector and the sideport all size off it.
  // --no-usb never calls into libusb: the scan result is simply empty.
  std::vector<maburgs::ScannedCard> scanned;
  if (cfg.radio.auto_scan && !no_usb) {
    libusb_context* scan_ctx = nullptr;
    if (libusb_init(&scan_ctx) != 0) {
      std::fprintf(stderr, "error: libusb_init failed for the card scan\n");
      return 1;
    }
    const maburgs::ScanPolicy policy;
    std::fprintf(stderr, "cards: scanning USB (settle %d ms, timeout %d ms)\n",
                 policy.settle_ms, policy.timeout_ms);
    scanned = maburgs::scan_until_settled(
        policy, [scan_ctx] { return maburgs::enumerate_supported_cards(scan_ctx); },
        [] { return mono_ms(); },
        [](int ms) {
          std::this_thread::sleep_for(std::chrono::milliseconds(ms));
        });
    libusb_exit(scan_ctx);
  }
  if (cfg.radio.auto_scan) {
    if (scanned.empty() && cfg.radio.relays.empty()) {
      // Nothing to receive on. Exit rather than run blind: S96maburgs
      // respawns at 2 s, which is the retry a late-appearing card needs.
      std::fprintf(stderr, "error: no supported radio found on USB and no radio.relays\n");
      return 1;
    }
    if (scanned.empty())
      std::fprintf(stderr, "cards: no USB radio; running relay-only (%zu relay%s)\n",
                   cfg.radio.relays.size(), cfg.radio.relays.size() == 1 ? "" : "s");
    for (size_t i = 0; i < scanned.size(); ++i)
      std::fprintf(stderr, "cards: card %zu = %04x:%04x at usb %s\n", i,
                   scanned[i].usb_vid, scanned[i].usb_pid,
                   maburgs::port_name(scanned[i]).c_str());
  }

  // Start channel: pinned -> the pin; auto -> the remembered member, else
  // the first.
  const bool pinned = cfg.radio.pin.has_value();
  uint8_t start_ch = cfg.radio.channels.front();
  bool start_remembered = false;
  if (pinned) {
    start_ch = *cfg.radio.pin;
  } else if (auto r = mabur::read_channel_file(mabur::kGsChannelFile);
             r && mabur::channel_set_member(cfg.radio.channels, *r)) {
    start_ch = *r;
    start_remembered = true;
  }
  {
    std::string set;
    for (size_t i = 0; i < cfg.radio.channels.size(); ++i)
      set += (i ? "," : "") + std::to_string(cfg.radio.channels[i]);
    std::fprintf(stderr, "maburgs channel: set [%s] mode %s start %u%s\n", set.c_str(),
                 pinned ? "pinned" : "auto", static_cast<unsigned>(start_ch),
                 start_remembered ? " (remembered)" : "");
  }

  // Roster: USB cards first (0..n_usb-1, possibly none), then radio.relays
  // in config order (a relay-only GS is supported).
  const int n_usb = cfg.radio.auto_scan ? static_cast<int>(scanned.size())
                                        : static_cast<int>(cfg.radio.cards.size());
  const int n_relays = static_cast<int>(cfg.radio.relays.size());
  const int n_cards = n_usb + n_relays;
  maburgs::BodyQueue queue;  // all cards share one queue; card_id tags origin
  std::vector<std::unique_ptr<maburgs::LinkCard>> fronts;
  for (int i = 0; i < n_usb; ++i) {
    maburgs::RadioFrontend::Cfg fc;
    if (cfg.radio.auto_scan) {
      fc.by_port = true;
      fc.port = scanned[static_cast<size_t>(i)];
      fc.usb_vid = fc.port.usb_vid;
      fc.usb_pid = fc.port.usb_pid;
    } else {
      fc.usb_vid = cfg.radio.cards[static_cast<size_t>(i)].usb_vid;
      fc.usb_pid = cfg.radio.cards[static_cast<size_t>(i)].usb_pid;
      fc.index = cfg.radio.cards[static_cast<size_t>(i)].index;
    }
    fc.channel = start_ch;
    fc.width_mhz = rx_width;
    fc.card_id = static_cast<uint8_t>(i);
    fronts.push_back(std::make_unique<maburgs::RadioFrontend>(fc, queue));
  }
  for (int k = 0; k < n_relays; ++k) {
    maburgs::RemoteCard::Cfg rc;
    rc.addr = cfg.radio.relays[static_cast<size_t>(k)];
    rc.channel = start_ch;
    rc.width_mhz = rx_width;
    rc.card_id = static_cast<uint8_t>(n_usb + k);
    fronts.push_back(std::make_unique<maburgs::RemoteCard>(rc, queue));
    std::fprintf(stderr, "cards: card %d = relay %s\n", n_usb + k, rc.addr.c_str());
  }

  std::fprintf(stderr, "maburgs radio: width %u MHz (%s)\n",
               static_cast<unsigned>(rx_width), maburgs::derived_width_reason(cfg.link).c_str());

#ifdef MABUR_LOSS_SIM
  // BENCH RIG (MABUR_LOSS_SIM). Off unless --loss-sim was given; rates
  // always start at zero and are set live, so no config file can carry an
  // injection rate across a reboot.
  maburgs::LossControl loss_ctl;
  if (loss_sim_port > 0) {
    // n_cards is what converts the per-card injection rate into the effective
    // (union) rate the decoder actually sees, so the control socket needs it.
    if (loss_ctl.open(loss_sim_port, n_cards)) {
      std::fprintf(stderr,
                   "maburgs: LOSS-SIM control on udp 127.0.0.1:%d "
                   "(all streams zero, ncards=%d; `loss=` is PER-CARD, `eff=` "
                   "is the NOMINAL union rate = percard^ncards -- nominal "
                   "because it assumes every card heard every body, so record "
                   "real loss from the stats sideport, not from the dial)\n",
                   loss_sim_port, n_cards);
    } else {
      std::fprintf(stderr, "warning: loss-sim port %d unusable; disabled\n",
                   loss_sim_port);
    }
  }
#endif
  // TX-power wall calibration: the loopback command listener. Unlike
  // loss_ctl above, this is compiled
  // into every prod build -- calibration is a real operator workflow, not
  // a bench-only scaffold -- so there is no MABUR_LOSS_SIM-style guard
  // (cal_control.h). Port 8400 is fixed, not 830x: that
  // block belongs to the stats sideport, its UDP sinks and the OSD feed.
  // CalSession itself is constructed further down, once cal_log and the
  // channel core exist -- it writes into the one and picks its channel
  // through the other.
  maburgs::CalControl cal_ctl;
  if (!cal_ctl.open(8400))
    std::fprintf(stderr,
                 "warning: calibration control port 8400 unusable; "
                 "`maburcal start` will not reach this daemon\n");
  // Live config `set`/`get` (gs_config_apply.h), loopback only. The applier
  // it drives is built further down, once every object its hooks change
  // exists.
  maburgs::GsConfigControl cfg_ctl;
  if (!cfg_ctl.open(maburgs::kGsConfigControlPort))
    std::fprintf(stderr,
                 "warning: live config port %d unusable; `set`/`get` will not "
                 "reach this daemon\n", maburgs::kGsConfigControlPort);
  // MAVLink UDP endpoint ([mavlink], docs/mavlink.md): the socket a ground
  // app reaches the drone's parameter component through. A bind failure is
  // a warning, not fatal: the video link does not depend on it.
  maburgs::MavEndpoint mav_ep;
  host.mav_to_peer = [&](const uint8_t* b, size_t n) { mav_ep.send_to_peer(b, n); };
  if (!cfg.mavlink.enable)
    std::fprintf(stderr, "maburgs: mavlink endpoint disabled\n");
  else if (mav_ep.open(cfg.mavlink.bind, cfg.mavlink.port))
    std::fprintf(stderr, "maburgs: mavlink endpoint udp %s:%d\n",
                 cfg.mavlink.bind.c_str(), cfg.mavlink.port);
  else
    std::fprintf(stderr,
                 "warning: mavlink endpoint udp %s:%d unusable; no ground app "
                 "can reach the drone's parameters\n",
                 cfg.mavlink.bind.c_str(), cfg.mavlink.port);
  // VTX onboard recorder wish from maburplay (rec_control.h). Loopback
  // only; a failure just means the drone never gets a known wish.
  maburgs::RecControl rec_ctl;
  if (!rec_ctl.open(maburgs::kRecControlPort))
    std::fprintf(stderr,
                 "warning: record control port %d unusable; the VTX recorder "
                 "will not follow the record button\n", maburgs::kRecControlPort);
  // Debug-log session: one directory for
  // ctl.log/probe.log/au.log/flight.jsonl, one writer thread feeding all of
  // them. Declared here (ahead of the stats block and the FrameStream
  // construction below) so `log_writer` outlives every log object that binds
  // to it. The writer and the logs on it are opened by open_debug_logs()
  // below, at boot when the session is ok and again whenever a live
  // `debug_log.enable = true` opens one.
  maburgs::DebugSession debug(cfg.debug_log.dir, cfg.debug_log.enable);
  // Finishes a session's writer off this thread after a live debug-log off.
  // Declared ahead of the writer and every log, so at shutdown it joins --
  // and every retired writer reaches the disk -- after they are gone.
  maburgs::LogWriterReaper log_reaper;
  std::unique_ptr<maburgs::LogWriter> log_writer;
  // cal.log: the calibration run's raw record (runs, sweeps, walls,
  // capacity cells, applies). Unlike ctl.log/probe.log/au.log below, this
  // uses its own private LogWriter (cal_log.h) rather than the shared
  // `log_writer` -- a calibration run is rare and short-lived, so there is nothing to gain from the fixed-slot session
  // writer. header() writes the file's format marker at most once per
  // FILE.
  //
  // Deliberately NOT gated on debug.ok()/debug_log.enable, unlike every
  // log above -- that flag governs CONTINUOUS per-second flight logging,
  // where the risk is disk volume and flash wear across every second of
  // every flight. A calibration run is a different risk profile: a
  // bounded (under two thousand lines) trace, once per unit, on a
  // deliberate operator action, and the sole record of a measurement
  // written straight into the drone's config. bench/txagcbench's Python
  // analyzer is gone; cal.log + `maburcal report` is the ENTIRE replacement for
  // examining a run's data after the fact -- shipping with debug_log off
  // (as gs/bundle/maburgs.default.toml does since 671c848) must not mean
  // every calibration runs silently and leaves no trace. When debug
  // logging is on, reuse its session directory (one place to look, and
  // one session's worth of context around a run); when it's off, fall back
  // to <debug_log.dir>/cal -- `dir` is present in config independent of
  // `enable`. Either way the once-per-FILE marker decision is the file's
  // own presence (cal_log_header_due), never the session's rejoin state.
  std::string cal_log_dir = debug.dir();
  if (!debug.ok()) {
    cal_log_dir = cfg.debug_log.dir + "/cal";
    // Best-effort, mirroring DebugSession::allocate_(): debug_log.dir may
    // legitimately not exist yet on a unit that has never turned on
    // flight logging. mkdir the parent, then the leaf; EEXIST on either
    // is the expected steady-state, not a failure.
    ::mkdir(cfg.debug_log.dir.c_str(), 0755);
    ::mkdir(cal_log_dir.c_str(), 0755);
  }
  // Ask the FILE, in both branches, and ask before constructing the CalLog
  // that would create it (cal_log.h). A rejoined session directory is not
  // evidence that a cal.log exists in it -- that inference shipped, and the
  // first calibration after any maburgs restart lost its `callog 1` marker
  // and with it every operator-facing rendering of the run.
  opts.cal_log_path = cal_log_dir + "/cal.log";
  const bool cal_log_new_file = maburgs::cal_log_prepare(cal_log_dir);
  std::optional<maburgs::CalLog> cal_log;
  cal_log.emplace(cal_log_dir);
  if (cal_log->ok()) {
    if (cal_log_new_file) cal_log->header();
  } else {
    // Non-fatal by cal_log.h's own contract: the walls still get measured
    // (by the drone) and applied with no trace, which is bad but not as bad as refusing
    // to calibrate over a logging directory problem.
    std::fprintf(stderr,
                 "warning: calibration log directory %s unusable; a "
                 "calibration will still run and apply, but its cal.log "
                 "trace will be lost\n",
                 cal_log_dir.c_str());
  }
  logs.cal = &*cal_log;
  // Stats sideport and flight.jsonl share one
  // StatsExporter snapshot, so the snapshot builder runs whenever either
  // wants it: `cfg.stats.enable` gates the UDP sinks ONLY (:8302 feeds
  // maburplay's GS OSD, so debug logging must never blank it), an open
  // flight.jsonl gates the file. The exporter is built either way, and its
  // file sink reads the stream handle at send time, so a live debug-log
  // enable can open flight.jsonl under it. Declared here (ahead of the
  // FrameStream construction below) so the FrameStream end_frame lambda can
  // capture `stats` by reference; both must also outlive every lambda that
  // captures them.
  // session id: nonzero random u32 so consumers detect restarts.
  // UdpSink has a user-declared destructor and a deleted copy constructor
  // with no declared move constructor, so it has neither -- std::vector
  // growth (even reserve() on an empty vector) instantiates a copy/move
  // path unconditionally and fails to compile against it. unique_ptr sidesteps
  // that: the vector moves pointers, never UdpSink objects.
  std::vector<std::unique_ptr<maburgs::UdpSink>> stats_udp;
  std::optional<maburgs::StatsExporter> stats;
  maburgs::LogWriter::Stream flight_jsonl = maburgs::LogWriter::kBadStream;
  {
    std::function<bool(const std::string&)> to_udp;
    if (cfg.stats.enable) {
      stats_udp.reserve(cfg.stats.out.size());
      for (const auto& o : cfg.stats.out)
        stats_udp.push_back(std::make_unique<maburgs::UdpSink>(o.host, o.port));
      to_udp = [&stats_udp](const std::string& s) {
        // Every destination gets the same buffer. One failing sink must not
        // stop the others -- a dead consumer is not a reason to blind the
        // live ones.
        bool any = false;
        for (auto& u : stats_udp)
          if (u->send(reinterpret_cast<const uint8_t*>(s.data()), s.size()))
            any = true;
        return any;
      };
    }
    std::function<void(const std::string&)> to_file =
        [&log_writer, &flight_jsonl](const std::string& s) {
          if (log_writer && flight_jsonl != maburgs::LogWriter::kBadStream)
            log_writer->line(flight_jsonl, s.data(), s.size());
        };
    uint32_t session = 0;
    std::random_device rd;
    while (session == 0) session = rd();
    stats.emplace(
        session, cfg.stats.interval_ms,
        maburgs::make_stats_sink(std::move(to_udp), std::move(to_file)));
    if (cfg.stats.enable)
      for (const auto& o : cfg.stats.out)
        std::fprintf(stderr, "maburgs: stats sideport -> udp %s:%d every %d ms\n",
                     o.host.c_str(), o.port, cfg.stats.interval_ms);
  }

  // scan.log (scanlog 8): the channel-selection record -- card caps, scout
  // dwells (boot-time AND in-flight), the pick, every link move, and the
  // in-flight hop verdict/hop-event lines. Same session directory and
  // writer as ctl.log, same debug_log.enable gate; opened by
  // open_debug_logs() below.
  std::optional<maburgs::ScanLog> scan_log;

  maburgs::AuRingSink ring;
  if (cfg.au_ring.enable) {
    ring.open(cfg.au_ring);
  } else {
    // PR C: the ring IS the video output. A disabled ring means every
    // reassembled frame is decoded and thrown away -- legal for FEC-only
    // bench work, but never silently.
    std::fprintf(stderr,
                 "warning: au_ring disabled -- NO video output (frames are "
                 "reassembled and discarded)\n");
  }

  // Per-body probe log, alongside ctl.log and au.log in the same session
  // directory (DebugSession). Declared here, before FrameStream/au_log
  // below, and emplaced later once debug_log.enable is known.
  std::optional<maburgs::ProbeLog> probe_log;
  // Per-episode FEC loss log (fec.log), same directory and lifetime.
  std::optional<maburgs::FecLog> fec_log;
  // Per-AU meta log; forward-declared here so the FrameStream callbacks
  // just below can reference it by [&] capture, even though it is only
  // emplaced once debug.ok() is known (ctl/probe/au construction, below,
  // next to ctl_log).
  std::optional<maburgs::AuLog> au_log;

  // Video tail: FrameStream reassembles whole frames from the raw FRAG
  // fragments the decoder emits; whole access units leave maburgs through
  // the shm AU ring (PR C: the RTP packetizer/UDP path is gone — maburplay
  // is the consumer, ausniff the external gate).
  host.video.begin_frame = [&](const mabur::framewire::FrameHdr& h, uint8_t sid,
                               uint8_t nslices) {
    ring.begin(h, sid, nslices);
    if (au_log) au_log->begin();
  };
  host.video.frame_data = [&](const uint8_t* d, size_t n) {
    ring.data(d, n);
    if (au_log) au_log->payload(d, n);
  };
  host.video.end_frame = [&](bool c, const maburgs::AuLatMeta& lat) {
    const uint64_t rec = ring.end(c, lat);
    if (rec != UINT64_MAX && au_log)
      au_log->row(mono_us(), ring.ring().last_record());
    if (stats) stats->on_frame(mono_ms());
  };
  host.video.frame_tail = [&](const uint8_t* d, size_t n) {
    // frame_tail: a passthrough remainder that may end mid-NAL. In the
    // record (len), never published as valid_len, no doorbell: the
    // player must never feed a partial NAL (ring v4 writer contract).
    ring.tail(d, n);
    if (au_log) au_log->payload(d, n);
  };

  // Dedicated adaptive-link log: maburgs' own compact S/E/P/N record of
  // every rung decision, independent of the stats sideport so the learning
  // dataset survives a dead/absent consumer (statsrec once wasn't running
  // and the flight jsonl froze hours before the session).
  //
  // Opened whenever debug_log.enable is set, INCLUDING static-pin mode
  // (static_mcs >= 0). It used to be skipped there -- a pinned link never
  // ticks the adaptive controller, so there were no rung decisions to
  // record -- but the probe stream changed that: the pinned bench runs
  // are exactly the ones whose
  // per-body probe.log matters, and it lives alongside ctl.log in the same
  // session directory so the two files from one boot always pair up.
  //
  // What a pinned S line actually contains: the controller is never
  // updated, so u/util read 0 and E/P/N/R records never fire at all. The
  // three probe columns are `<rung> nan <probe_n>`, and only the last is a
  // measurement. `rung` is probe_rung() off a frozen idx_ == 0 -- pinning
  // does not disable link.probe.enable -- so it prints
  // min(probe.rung_offset, top), i.e. 1 on a normal multi-rung ladder, NOT
  // -1. `u` is nan because the gate never leaves Off. `probe_n` is the real
  // count of expected blocks in the window: with link.probe.pin_mcs >= 0
  // the RCF carries a probe profile, so ProbeTrack books bpb per enh AU and
  // this is nonzero -- exactly the number the pinned bench runs want. It is
  // 0 only when pin_mcs < 0, where nothing commands a probe profile.
  // au_log (AuLog) is forward-declared above, next to probe_log, so the
  // FrameStream callbacks can capture it by reference; only ctl_log is new
  // here.
  std::optional<maburgs::CtlLog> ctl_log;
  // MSP OSD output: the core's MSP sink emits through host.msp_out, built
  // at boot when msp.enable and built/dropped by the live `msp.enable` hook.
  std::unique_ptr<maburgs::UdpSink> msp_udp;
  host.msp_out = [&](const uint8_t* d, size_t n) {
    if (msp_udp) msp_udp->send(d, n);
  };

  std::vector<uint64_t> retry_at_ms(static_cast<size_t>(n_cards), 0);
  std::vector<mabur::node::RxBody> batch;

  // The link logic: everything below the host reaches it through this.
  std::vector<maburgs::LinkCard*> card_ptrs;
  for (auto& fe : fronts) card_ptrs.push_back(fe.get());
  maburgs::GsCore core(cfg, start_ch, n_usb, card_ptrs, host, logs, opts);

  // Every debug log of the session on one writer: at boot when the session
  // is ok, and from the debug_log hook when a live enable opens one. The
  // ctl.log header and the scan.log mode read the live ladder and pin.
  auto open_debug_logs = [&] {
    log_writer = std::make_unique<maburgs::LogWriter>();
    std::fprintf(stderr, "debug-log: session %s%s\n", debug.dir().c_str(),
                 debug.rejoined() ? " (rejoined)" : "");
    flight_jsonl = log_writer->open(debug.dir(), "flight.jsonl", "",
                                    /*mark_drops=*/false);
    if (flight_jsonl != maburgs::LogWriter::kBadStream)
      std::fprintf(stderr, "debug-log: flight jsonl -> %s every %d ms\n",
                   log_writer->path(flight_jsonl).c_str(), cfg.stats.interval_ms);
    {
      const maburgs::ScanCfg& scfg = cfg.radio.scan;
      std::string h;
      for (size_t i = 0; i < cfg.radio.channels.size(); ++i)
        h += (i ? "," : "") + std::to_string(cfg.radio.channels[i]);
      h = "channels=" + h + " mode=" + (core.pinned() ? "pinned" : "auto") +
          " dwell_ms=" + std::to_string(scfg.dwell_ms) +
          " min_rounds=" + std::to_string(scfg.min_rounds) + " cards=" + std::to_string(n_cards);
      scan_log.emplace(*log_writer, debug.dir(), h);
      logs.scan = &*scan_log;
    }
    ctl_log.emplace(*log_writer, debug.dir(), core.ctl_header());
    logs.ctl = &*ctl_log;
    probe_log.emplace(*log_writer, debug.dir(), cfg.uep_layers()[1].blocks_per_body);
    logs.probe = &*probe_log;
    fec_log.emplace(*log_writer, debug.dir());
    logs.fec = &*fec_log;
    // Gated on ring.on() too (not just debug.ok()): with au_ring.enable=false
    // there are never any rows to write, and an emplace here would leave
    // au.log containing only its "# aulog 5" header -- reads as "the
    // logger is broken" rather than "the ring is off".
    if (ring.on()) au_log.emplace(*log_writer, debug.dir());
  };
  // The reverse, for a live `debug_log.enable = false`: the logs first
  // (each holds the writer), then the writer goes to the reaper, whose
  // thread drains what is queued and closes every file -- disk work this
  // loop must not wait on. A fresh writer per session keeps its fixed
  // stream slots from running out across toggles, and a re-enable opens a
  // new session directory, so the old writer's drain never meets the new.
  auto close_debug_logs = [&] {
    logs = {};
    ctl_log.reset();
    probe_log.reset();
    fec_log.reset();
    au_log.reset();
    scan_log.reset();
    flight_jsonl = maburgs::LogWriter::kBadStream;
    log_reaper.retire(std::move(log_writer));
  };
  if (debug.ok()) open_debug_logs();

  // Drone restart = new flight: rotate the debug-log session in place so
  // each maburd start gets its own NNNN directory (ctl/probe/au/flight, and
  // maburplay's lat.log follows the marker within 5 s). Detected from
  // tlm_seq restarting (drone_restart.h); nothing else here resets.
  auto rotate_session = [&](uint16_t from_seq, uint16_t to_seq) {
    if (!debug.ok()) return;
    const std::string old_dir = debug.dir();
    if (!debug.rotate()) {
      std::fprintf(stderr, "debug-log: rotate failed, staying in %s\n",
                   old_dir.c_str());
      return;
    }
    if (flight_jsonl != maburgs::LogWriter::kBadStream)
      log_writer->reopen(flight_jsonl, debug.dir());
    if (ctl_log) ctl_log->rotate(debug.dir());
    if (probe_log) probe_log->rotate(debug.dir());
    if (fec_log) fec_log->rotate(debug.dir());
    if (au_log) au_log->rotate(debug.dir());
    if (scan_log) scan_log->rotate(debug.dir());
    std::fprintf(stderr,
                 "debug-log: drone restart (tlm_seq %u -> %u): session %s -> %s\n",
                 static_cast<unsigned>(from_seq), static_cast<unsigned>(to_seq),
                 old_dir.c_str(), debug.dir().c_str());
  };
  host.drone_restarted = rotate_session;

  auto start_msp = [&](const maburgs::MspCfg& m) {
    const int bp = m.symbol_size + static_cast<int>(mabur::sw::kSwHeaderLen);
    msp_udp = std::make_unique<maburgs::UdpSink>(m.out_host, m.out_port);
    std::fprintf(stderr,
                 "maburgs: MSP OSD -> udp %s:%d symbol_size=%d window=%d block_payload=%d\n",
                 m.out_host.c_str(), m.out_port, m.symbol_size, m.window, bp);
    core.msp_start(m);
  };
  auto stop_msp = [&] {
    core.msp_stop();
    msp_udp.reset();
    std::fprintf(stderr, "maburgs: MSP OSD off\n");
  };
  if (cfg.msp.enable) start_msp(cfg.msp);

  // `observe <ms>`: the goggles' channel picker holding its measure lease
  // on the channel core; every other verb is the parameter client's.
  cfg_ctl.extra_verb = [&](const std::string& v, const std::string& r) -> std::optional<std::string> {
    return core.extra_verb(v, r);
  };

  // The live config applier (gs_config_apply.h). Its hooks run on this
  // thread, from cfg_ctl.poll() in the loop, and change the objects the
  // loop reads; the file work runs on the applier's own worker.
  maburgs::GsApplyHooks hooks;
  hooks.set_pin = [&](uint8_t ch) { return core.set_pin(ch); };
  hooks.set_auto = [&] { core.set_auto(); };
  hooks.set_static = [&](const maburgs::Config& c) { core.set_static(c); };
  hooks.replace_ladder = [&](const maburgs::Config& c) { core.replace_ladder(c); };
  hooks.nack = [&](bool on) { core.set_nack(on); };
  hooks.debug_log = [&](bool on, std::string* err) {
    if (!on) {
      close_debug_logs();
      debug.disable();
      std::fprintf(stderr, "debug-log: off\n");
      return true;
    }
    if (debug.ok()) return true;
    if (!debug.enable()) {
      *err = "debug_log.dir " + cfg.debug_log.dir + " unusable";
      return false;
    }
    open_debug_logs();
    return true;
  };
  hooks.msp = [&](bool on, const maburgs::Config& c) {
    if (on) start_msp(c.msp);
    else stop_msp();
  };
  hooks.pin_refusal = [&](uint8_t ch) { return core.pin_refusal(ch); };
  hooks.width_refusal = [&](uint8_t w) { return core.width_refusal(w); };
  hooks.set_width = [&](uint8_t w) { core.set_width(w); };
  maburgs::GsConfigApplier cfg_apply(cfg_path, cfg, std::move(hooks),
                                     [](const std::string& line) {
                                       std::fprintf(stderr, "%s\n", line.c_str());
                                     });

  host.poll_cal = [&] {
    cal_ctl.poll(core.calibration(), core.calibration_defaults(), core.calibration_width());
  };
  host.poll_mav = [&] { mav_ep.poll(core.mavlink_tunnel()); };
  host.poll_ctl = [&](uint64_t now_ms) {
    rec_ctl.poll(now_ms);
    cfg_ctl.poll(cfg_apply);
    core.set_rec_wish(rec_ctl.wire());
    core.set_snr_off(rec_ctl.snr_off(now_ms));
    for (const std::string& r : rec_ctl.take_refresh()) core.player_refresh(r, now_ms);
  };
  host.counters = [&] {
    return maburgs::HostCounters{ring.ring().published(), ring.ring().dropped_oversize(),
                                 ring.ring().bytes_published(), queue.dropped(),
                                 mav_ep.has_peer()};
  };

  while (!g_stop.load()) {
    // SIGUSR1 is consumed ONCE and shared: both blocks below honour it, so a
    // dump still produces an off-cadence S line AND a stderr line the way it
    // did when the two were one block.
    const bool dump_now = g_dump.exchange(false);
    const uint64_t now_ms_u = mono_ms();

    // ---- host: card lifecycle and the receive drain ----
    // Card lifecycle: (re)open dead front-ends with 2 s backoff.
    for (int i = 0; i < n_cards; ++i) {
      auto& fe = *fronts[static_cast<size_t>(i)];
      // A working scout owns this card's control plane, so it must be off
      // the card before the card is stopped and reopened underneath it. A
      // dead card also fails every retune, which costs the scout its dwell
      // sleeps and spins it; freezing the pick on what it has measured so
      // far and holding the search until the reopen lets it park.
      if (!fe.alive()) core.on_card_died(i);
      // Not while the scout thread is still on the card (it parks first);
      // working(), not ownership: the very first open happens here too,
      // before the scout thread exists.
      if (!fe.alive() && !(core.scout_working() && core.scout_owns_card(i)) &&
          now_ms_u >= retry_at_ms[static_cast<size_t>(i)]) {
        bool opened = false;
        {
          // Off the card's device first: a window-sampler pass or an
          // in-flight dwell on it finishes before stop() frees the device.
          auto hold = core.hold_card(i);
          fe.stop();
          opened = fe.open_and_start();
        }
        if (!opened)
          std::fprintf(stderr, "card %d: open failed, retrying\n", i);
        else {
          // USB: InitWrite tunes start_ch; the relay re-asserts its last target.
          core.on_card_reopened(i);
        }
        retry_at_ms[static_cast<size_t>(i)] = now_ms_u + 2000;
      }
    }
    for (int i = 0; i < n_cards; ++i) fronts[static_cast<size_t>(i)]->tick(now_ms_u);
    core.begin_pass(now_ms_u);

    // Drain (blocks <=10 ms: this IS the control tick cadence).
    batch.clear();
    queue.drain(batch, 10);
    const uint64_t drain_us = mono_us();
    for (const auto& m : batch) core.on_rx(m, drain_us);
#ifdef MABUR_LOSS_SIM
    if (loss_ctl.ok()) loss_ctl.poll(core.loss_sim());
#endif
    // Re-read the clock: the drain above blocked up to 10 ms, and bodies
    // processed in it carry stamps newer than now_ms_u. Timeout/hold math
    // must run on a clock >= every stamp it has seen (the decoder and
    // reorder buffer also guard against stale clocks internally).
    const uint64_t drained_ms = mono_ms();
    core.tick(drained_ms, dump_now);

    // ---- host: doorbell and stats export ----
    ring.poll();
    // The sideport snapshot is built only when the exporter will emit: the
    // loop wakes on every RX batch (~300/s at video rates) and the build is
    // ~200 us of reads on the core thread, which delays the next drain --
    // and so every packet still in the queue -- for a datagram sent at 5 Hz.
    if (stats && (cfg.stats.enable || flight_jsonl != maburgs::LogWriter::kBadStream) &&
        stats->due(drained_ms)) {
      maburgs::StatsInput sin;
      core.fill_stats(sin, drained_ms);
      stats->poll(drained_ms, sin);
    }
  }
  core.shutdown();
  queue.close();
  for (auto& fe : fronts) fe->stop();
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  std::string config_path = "/etc/maburgs.toml";
  std::string in_path, out_aus_path;
  bool dry_run = false;
  bool no_usb = false;
#ifdef MABUR_LOSS_SIM
  int loss_sim_port = 0;
#endif
  maburgs::FrameFileSource::Options src_opt;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    if (a == "-c" && i + 1 < argc) config_path = argv[++i];
    else if (a == "--dry-run") dry_run = true;
    else if (a == "--no-usb") no_usb = true;
    else if (a == "--in" && i + 1 < argc) in_path = argv[++i];
    else if (a == "--cards" && i + 1 < argc) src_opt.cards = std::atoi(argv[++i]);
    else if (a == "--drop-pct" && i + 1 < argc) src_opt.drop_pct = std::atoi(argv[++i]);
    else if (a == "--seed" && i + 1 < argc) src_opt.seed = static_cast<uint32_t>(std::atol(argv[++i]));
    else if (a == "--out-aus" && i + 1 < argc) out_aus_path = argv[++i];
#ifdef MABUR_LOSS_SIM
    else if (a == "--loss-sim") {
      loss_sim_port = 8302;
      if (i + 1 < argc && argv[i + 1][0] != '-') {
        const int p = std::atoi(argv[i + 1]);
        if (p > 0 && p < 65536) { loss_sim_port = p; ++i; }
      }
    }
#endif
    else if (a == "-h" || a == "--help") { usage(); return 0; }
    else { std::fprintf(stderr, "error: unknown arg %s\n", a.c_str()); usage(); return 2; }
  }

  if (!dry_run) {
    // real-radio mode: load config, then run. (Branches off BEFORE the
    // dry-run-only arg checks, exactly where the Plan-1 stub sat.)
    maburgs::Config cfg;
    std::vector<std::string> defaulted;
    try { cfg = maburgs::load_config(config_path, &defaulted); }
    catch (const std::exception& e) { std::fprintf(stderr, "error: %s\n", e.what()); return 2; }
    if (!defaulted.empty()) {
      std::fprintf(stderr, "config: %zu key(s) defaulted:\n", defaulted.size());
      for (const std::string& d : defaulted)
        std::fprintf(stderr, "  %s\n", d.c_str());
    }
    if (no_usb && !cfg.radio.auto_scan) {
      std::fprintf(stderr, "error: --no-usb needs radio.cards empty\n");
      return 2;
    }
    const std::string key_fp = mabur::key_fingerprint(cfg.link.key);
    std::fprintf(stderr, "maburgs: link: key %s (%s)\n",
                 key_fp.c_str(), cfg.link.key_source.c_str());
    if (cfg.link.key_is_default)
      std::fprintf(stderr, "maburgs: link: DEFAULT key in use -- any default-key drone will pair with "
                           "this ground station (and vice versa); see docs/deploy.md 'Pairing'\n");
#ifdef MABUR_LOSS_SIM
    return run_radio(cfg, config_path, no_usb, loss_sim_port);
#else
    return run_radio(cfg, config_path, no_usb);
#endif
  }

  // ---- dry-run path: MUST be byte-identical to Plan 1 ----
  if (in_path.empty()) { usage(); return 2; }
  if (src_opt.cards < 1) {
    std::fprintf(stderr, "error: --cards must be >= 1\n");
    usage();
    return 2;
  }

  maburgs::Config cfg;
  try {
    cfg = maburgs::load_config(config_path);
  } catch (const std::exception& e) {
    std::fprintf(stderr, "error: %s\n", e.what());
    return 2;
  }

  maburgs::FrameFileSource src(in_path, src_opt);
  if (!src.ok()) {
    std::fprintf(stderr, "error: cannot read %s\n", in_path.c_str());
    return 2;
  }

  const int n_cards = src_opt.cards;
  AuFileOut file_out;
  if (!out_aus_path.empty() && !file_out.open(out_aus_path.c_str())) {
    std::fprintf(stderr, "error: cannot write %s\n", out_aus_path.c_str());
    return 2;
  }
  maburgs::AuRingSink ring;
  ring.open(cfg.au_ring);

  // Same video tail as run_radio (fragments -> FrameStream -> AU records),
  // so a replay exercises the real assembly rather than a dry-run-only
  // shortcut. --out-aus captures each reassembled AU as an LP record for
  // the e2e's NAL-exact comparison (tests/integration/verify_aus.py). No
  // session negotiation here: the input file IS the drone's own output.
  uint8_t dry_sid = 0;      // as run_radio's cur_au_sid
  // Clock of the body being fed: FrameStream's gap timeouts and the
  // requester's stamps.
  uint64_t replay_ms = 0;
  // The radio path's demand-refresh requester, fed the same way on the
  // replay clock, so the summary says whether this replay would have asked
  // the drone for an IDR.
  maburgs::RefreshRequester dry_refresh;
  maburgs::RxPath rx(
      cfg, n_cards, {.session_gate = false, .adaptive_gap = false, .arrival_meta = false},
      {[&](const mabur::framewire::FrameHdr& h, uint8_t sid, uint8_t nslices) {
         dry_sid = sid;
         ring.begin(h, sid, nslices);
         file_out.begin(h, sid);
       },
       [&](const uint8_t* d, size_t n) {
         ring.data(d, n);
         file_out.append(d, n);
       },
       [&](bool c, const maburgs::AuLatMeta& lat) {
         dry_refresh.note_au(dry_sid, c, lat.slice.salvaged, lat.vcl_nal, lat.skipped_before, replay_ms);
         ring.end(c, lat);
         file_out.finish(c);
       },
       [&](const uint8_t* d, size_t n) {  // frame_tail, as run_radio
         ring.tail(d, n);
         file_out.append(d, n);
       }},
      {[&] { return replay_ms; }, [&] { return replay_ms * 1000; }});
  rx.set_log([](const std::string& l) { std::fprintf(stderr, "%s\n", l.c_str()); },
             std::getenv("MABUR_GAPLOG") != nullptr);
  uint64_t rc_frames = 0;
  rx.agg().set_rc_sink([&](uint8_t, const std::vector<uint8_t>&, uint64_t) { ++rc_frames; });

  uint64_t last_ms = 0;
  while (auto m = src.next()) {
    replay_ms = m->mono_us / 1000;
    rx.on_rx_body(*m);
    const uint64_t now_ms = m->mono_us / 1000;
    rx.poll(now_ms);
    ring.poll();
    last_ms = now_ms;
  }
  // Let FrameStream time out whatever is still half-assembled (its gap timeout
  // is what turns an unrecoverable hole into a truncated frame). replay_ms
  // follows, so an AU ended by this flush reaches the requester on the
  // flush's clock.
  replay_ms = last_ms + static_cast<uint64_t>(cfg.video.frame_gap_timeout_ms) + 1;
  rx.poll(replay_ms);

  if (ring.on())
    std::fprintf(stderr, "au_ring: published=%llu dropped_oversize=%llu\n",
                 static_cast<unsigned long long>(ring.ring().published()),
                 static_cast<unsigned long long>(ring.ring().dropped_oversize()));

  std::fprintf(stderr, "frames=%llu dropped=%llu malformed=%llu rc=%llu bad_card=%llu\n",
               static_cast<unsigned long long>(src.frames_read()),
               static_cast<unsigned long long>(src.dropped()),
               static_cast<unsigned long long>(src.malformed()),
               static_cast<unsigned long long>(rc_frames),
               static_cast<unsigned long long>(rx.agg().bad_card_msgs()));
  for (int c = 0; c < n_cards; ++c) {
    const auto& t = rx.agg().card(c);
    std::fprintf(stderr,
                 "card %d: frames=%llu crc_fail=%llu video=%llu seq %llu/%llu "
                 "rssiA=%.1f rssiB=%.1f snr=%.1f\n",
                 c, static_cast<unsigned long long>(t.frames),
                 static_cast<unsigned long long>(t.crc_fail),
                 static_cast<unsigned long long>(t.video_bodies),
                 static_cast<unsigned long long>(t.seq_received),
                 static_cast<unsigned long long>(t.seq_expected), t.rssi_a_ema,
                 t.rssi_b_ema, t.snr_ema);
  }
  for (int s = 0; s < 2; ++s) {
    const auto st = rx.agg().decoder().stats(s);
    std::fprintf(stderr,
                 "stream %d: bodies=%llu corrupt=%llu sub_fail=%llu "
                 "salvaged=%llu salvage_only=%llu rec=%llu abn=%llu pkts=%llu "
                 "delivery=%d%%\n",
                 s, static_cast<unsigned long long>(st.bodies),
                 static_cast<unsigned long long>(st.bodies_corrupt),
                 static_cast<unsigned long long>(st.subblocks_failed),
                 static_cast<unsigned long long>(st.subblocks_salvaged),
                 static_cast<unsigned long long>(st.arr_salvage_only),
                 static_cast<unsigned long long>(st.syms_recovered),
                 static_cast<unsigned long long>(st.syms_abandoned),
                 static_cast<unsigned long long>(st.packets_out),
                 maburgs::delivery_pct(
                     maburgs::residual_counts(rx.agg().decoder(), s, false)));
  }
  std::fprintf(stderr,
               "frames_out: clean=%llu truncated=%llu dropped=%llu bad_frag=%llu "
               "refresh_requests=%llu\n",
               static_cast<unsigned long long>(rx.frames().frames_clean()),
               static_cast<unsigned long long>(rx.frames().frames_truncated()),
               static_cast<unsigned long long>(rx.frames().frames_dropped()),
               static_cast<unsigned long long>(rx.frames().bad_fragments()),
               static_cast<unsigned long long>(dry_refresh.counters().requests));
  if (!out_aus_path.empty())
    std::fprintf(stderr, "aus_out=%llu (file)\n",
                 static_cast<unsigned long long>(file_out.written));
  return 0;
}

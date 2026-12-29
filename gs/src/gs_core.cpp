#include "gs_core.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <utility>
#include <variant>

#include "block_limits.h"
#include "cal_log.h"
#include "card_rows.h"
#include "ctl_log.h"
#include "fec_log.h"
#include "hop_burst_gate.h"   // cal_cmd_clear
#include "ladder_residual.h"
#include "mabur/cal_mav.h"
#include "mabur/cal_wire.h"
#include "mabur/profile.h"
#include "mabur/sbi.h"
#include "probe_log.h"
#include "rf_labels.h"
#include "snr_units.h"
#include "strf.h"

namespace {

// The ctl.log header: the ladder (bw:mcs/ovb:ove per rung, overheads x100)
// and the thresholds the rows are scored against. Written at boot and again
// at every live ladder swap.
std::string ctl_header(const maburgs::LadderCfg& l) {
  std::string header = "ladder=";
  for (size_t i = 0; i < l.ladder.size(); ++i) {
    const maburgs::Rung& r = l.ladder[i];
    if (i) header += ",";
    header += std::to_string(r.bw) + ":" + std::to_string(r.mcs) + "/" +
              std::to_string(static_cast<int>(std::lround(r.overhead_base * 100))) + ":" +
              std::to_string(static_cast<int>(std::lround(r.overhead_enh * 100)));
  }
  char tail[96];
  std::snprintf(tail, sizeof(tail), " down_util=%.2f up_util=%.2f probe_offset=%d",
                l.down_util, l.up_util, l.probe.rung_offset);
  return header + tail;
}

}  // namespace

namespace maburgs {

GsCore::GsCore(const Config& config, uint8_t start_ch, int n_usb, std::vector<LinkCard*> cards,
               GsHost& gs_host, GsLogs& gs_logs, GsOpts gs_opts)
    : cfg(config),
      host(gs_host),
      logs(gs_logs),
      opts(std::move(gs_opts)),
      fronts(std::move(cards)),
      n_cards(static_cast<int>(fronts.size())),
      vrx([&] {
        auto vc = maburgs::vrx_cfg_from(cfg, start_ch);
        vc.rz_nonce = opts.rz_nonce;
        return vc;
      }()),
      chan(
          [&] {
            maburgs::ChannelCoreCfg ccfg;
            ccfg.radio = cfg.radio;
            ccfg.width_mhz = rx_width;
            ccfg.hop = cfg.hop;
            ccfg.start_ch = start_ch;
            ccfg.n_usb = n_usb;
            ccfg.leak_per_frame = 1.0;   // bench row 7 pins this (docs/channel-select.md)
            ccfg.store_name = opts.store_name;
            ccfg.threaded = opts.threaded;
            return ccfg;
          }(),
          fronts, vrx, chan_sink,
          host.store_channel, host.now_ms, host.now_us, host.sleep_ms),
      snr_ok([&] {
        std::vector<bool> snr_ok(static_cast<size_t>(n_cards));
        for (int i = 0; i < n_cards; ++i)
          snr_ok[static_cast<size_t>(i)] = fronts[static_cast<size_t>(i)]->caps().snr_ok;
        return snr_ok;
      }()),
      rx(
          cfg, n_cards, {},
          {[this](const mabur::framewire::FrameHdr& h, uint8_t sid, uint8_t nslices) {
             rx_begin_frame(h, sid, nslices);
           },
           [this](const uint8_t* d, size_t n) { rx_frame_data(d, n); },
           [this](bool c, const maburgs::AuLatMeta& lat) { rx_end_frame(c, lat); },
           [this](const uint8_t* d, size_t n) { rx_frame_tail(d, n); }},
          {host.now_ms, host.now_us}),
      mav_tunnel(
          cfg.link.key,
          [this](std::vector<uint8_t> frame) { mav_live_send(std::move(frame)); },
          [this](const uint8_t* b, size_t n) { mav_deliver(b, n); },
          [this](std::vector<uint8_t> frame) { mav_cal_send(std::move(frame)); }) {
  if (tx_card_pin != cfg.radio.tx_card)
    host.log(maburgs::strf(
                           "warning: radio.tx_card %d but only %d card(s) found; "
                           "falling back to auto-select",
                           cfg.radio.tx_card, n_cards));
  rx.set_log(host.log, opts.gaplog);
  agg.set_rc_sink([this](uint8_t card, const std::vector<uint8_t>& f, uint64_t us) {
    rc_sink(card, f, us);
  });
  agg.set_probe_sink([this](uint8_t card, const mabur::node::RxBody& m) { probe_sink(card, m); });
  rx.set_blocks_sink([this](int blocks) { blocks_sink(blocks); });
}

// The one place a control frame leaves the GS (direct or via the RCF
// slotter): card + RTT stamp travel with the frame (SlotFrame). The
// scout gate (ChannelCore::may_send) drops what must stay silent while
// the scout owns its card.
void GsCore::send_control_frame(const maburgs::SlotFrame& f) {
  if (!chan.may_send(f.card)) return;
  ++tx_.sends;
  if (f.stamp_rtt) ++tx_.rcf;
  if (mabur::rc::frame_type(f.frame.data(), f.frame.size()) == mabur::rc::T_NACK) ++tx_.nack;
  if (opts.gaplog) {
    const uint64_t now_ms = host.now_ms();
    host.log(maburgs::strf(
                           "gstx card=%d mono=%llu reason=%d hold=%llu since_au=%llu",
                           f.card, static_cast<unsigned long long>(host.now_us()),
                           static_cast<int>(f.reason),
                           static_cast<unsigned long long>(now_ms - f.offered_ms),
                           static_cast<unsigned long long>(now_ms - rcf_slot.last_au_ms())));
  }
  const bool ok = fronts[static_cast<size_t>(f.card)]->send_control(f.frame);
  if (host.event) {
    const uint64_t t = host.now_ms();
    const auto type = mabur::rc::frame_type(f.frame.data(), f.frame.size());
    host.event(maburgs::strf("C %llu %s %llu %d %d %u", static_cast<unsigned long long>(t),
                             f.stamp_rtt ? "rcf" : type == mabur::rc::T_NACK ? "nack" : "other",
                             static_cast<unsigned long long>(t > f.offered_ms ? t - f.offered_ms : 0),
                             f.card, ok ? 1 : 0, static_cast<unsigned>(f.seq)));
  }
  if (f.stamp_rtt) {
    rtt_est.on_rcf_sent(f.seq, host.now_us());
    uplink.on_rcf_sent(host.now_ms());
  }
  chan.note_sent(ok, f.stamp_rtt);
}

void GsCore::rx_begin_frame(const mabur::framewire::FrameHdr& h, uint8_t sid, uint8_t nslices) {
  cur_au_pts = h.pts_us;
  cur_au_sid = sid;
  host.video.begin_frame(h, sid, nslices);
  rcf_slot.on_au_first(host.now_ms());
  // One probe expectation per video access unit, base and enh alike
  // (probe per AU): the probe body rides the AU's send
  // opportunity, so the AU count is what "expected" means
  // (probe_track.h explains why seq gaps cannot be).
  lha.on_au_begin(sid, h.frame_id, static_cast<double>(host.now_ms()));
}

void GsCore::rx_frame_data(const uint8_t* d, size_t n) {
  host.video.frame_data(d, n);
}

void GsCore::rx_end_frame(bool c, const maburgs::AuLatMeta& lat) {
  // In-flight scout thread's AU-boundary alignment wait: every AU
  // end, clean or truncated, counts -- the scout only needs a
  // boundary to start
  // its dwell on, not a specific outcome.
  chan.note_au_end();
  refresh.note_au(cur_au_sid, c, lat.slice.salvaged, lat.vcl_nal, lat.skipped_before, host.now_ms());
  host.video.end_frame(c, lat);
  // Every video AU is trailed by a probe while one is commanded
  // (probe per AU), so a base completion releases
  // nothing by itself either: the release is the probe's arrival,
  // or the learned tail deadline if it is lost (rcf_slot.h).
  rcf_slot.on_au_complete(
      host.now_ms(),
      cur_au_sid < mabur::UepEncoder::kNumStreams &&
          lha.probe_commanded() != mabur::rc::kNoProbeProfile);
  {
    if (opts.gaplog)
      host.log(maburgs::strf("auc mono=%llu complete=%d",
                             static_cast<unsigned long long>(host.now_us()), c ? 1 : 0));
  }
  // Head-segment latency: t_first_us is the radio's mono stamp on
  // the AU's first body and t_complete_us (via host.now_us() below,
  // the "now" at this closure) shares its timebase -- GsHost::now_us is
  // the clock RxBody::mono_us is stamped on, so the two are
  // directly subtractable with no clock-domain conversion.
  if (lat.t_first_us) {
    // Enc-excess air fix, mirrored in the player's
    // LatTracker::on_submit: the anchor consumes the encode/queue-
    // corrected arrival so its floor means "best post-encoder,
    // post-queue transit"; enc/dq report their full wire values and
    // air is the transit excess. enc + dq + air == t_first - map(pts)
    // exactly (additive invariant unchanged). Corrections come only
    // from FCS-clean bodies and are plausibility-capped; an
    // implausible one withholds the sample rather than dragging the
    // snap-down floor.
    const int64_t adjust = static_cast<int64_t>(lat.enc_us) +
                           static_cast<int64_t>(lat.drone_q_ms) * 1000;
    // A retransmitted fragment 0 (hdr_retx) arrived
    // a NACK round trip late: never let it feed the snap-down floor.
    if (!lat.hdr_retx && adjust <= maburgs::PtsAnchor::kMaxAnchorAdjustUs &&
        static_cast<int64_t>(lat.t_first_us) > adjust) {
      const uint64_t adj_arrival =
          lat.t_first_us - static_cast<uint64_t>(adjust);
      const auto obs = lat_anchor.observe(cur_au_pts, adj_arrival);
      if (!obs.discont && lat_anchor.usable()) {
        const int64_t excess =
            static_cast<int64_t>(adj_arrival) -
            static_cast<int64_t>(lat_anchor.map_us(obs.pts64));
        const uint64_t t_done = host.now_us();
        const uint32_t fec = static_cast<uint32_t>(
            t_done > lat.t_first_us ? t_done - lat.t_first_us : 0);
        lat_win.add(lat.enc_us,
                    static_cast<uint32_t>(lat.drone_q_ms) * 1000,
                    static_cast<uint32_t>(excess > 0 ? excess : 0), fec);
      }
    }
  }
}

void GsCore::rx_frame_tail(const uint8_t* d, size_t n) {
  host.video.frame_tail(d, n);
}

// R-line snapshot of every rung with any data.
void GsCore::emit_rung_lines(double t_ms) {
  if (!logs.ctl) return;
  const maburgs::RungStore& st = vrx.ctl().rungs();
  for (int i = 0; i < static_cast<int>(st.size()); ++i) {
    const maburgs::RungStat& rs = st.stat(i);
    if (rs.u.n == 0 && rs.probe_u.n == 0) continue;
    const double age_s =
        rs.last_sample_ms < 0 ? -1.0 : (t_ms - rs.last_sample_ms) / 1000.0;
    const double sd = rs.evm_n ? std::sqrt(rs.evm_var_db2)
                               : std::numeric_limits<double>::quiet_NaN();
    logs.ctl->rung(t_ms, i, rs.u.v, rs.resid.v, rs.u3.v, rs.s3_resid.v,
                    rs.evm_db, sd, rs.u.n, age_s, rs.probe_u.v,
                    rs.probe_u.n);
  }
}

void GsCore::mav_live_send(std::vector<uint8_t> frame) {
  maburgs::SlotFrame sf{std::move(frame), 0, mav_tick_card, false};
  if (!rcf_slot.offer(sf, mav_tick_ms, false) &&
      !cal_session.radio_silent(mav_tick_ms))
    send_control_frame(sf);
}

// Every packet from the drone reaches the ground app; the
// calibration replies among them also reach the session, whatever
// its state (it ignores what does not fit).
void GsCore::mav_deliver(const uint8_t* b, size_t n) {
  host.mav_to_peer(b, n);
  maburgs::feed_cal_packet(cal_session, b, n, mav_rx_ms);
  params.on_packet(b, n, mav_rx_ms);
  drone_ident.on_packet(b, n);
}

void GsCore::mav_cal_send(std::vector<uint8_t> frame) {
  maburgs::SlotFrame sf{std::move(frame), 0, mav_tick_card, false};
  sf.offered_ms = mav_tick_ms;
  send_control_frame(sf);
}

// `observe <ms>`: the goggles' channel picker holding its measure lease
// on the channel core; every other verb is the parameter client's.
std::optional<std::string> GsCore::extra_verb(const std::string& v, const std::string& r) {
  if (v == "observe") return chan.observe_verb(r);
  return params.handle_verb(v, r, host.now_ms());
}

void GsCore::rc_sink(uint8_t, const std::vector<uint8_t>& f, uint64_t us) {
  if (maburgs::is_mav_frame(mabur::rc::frozen_type(f.data(), f.size()))) {
    mav_rx_ms = us / 1000;
    mav_tunnel.on_rc_frame(f.data(), f.size());
    return;
  }
  if (mabur::rc::frame_type(f.data(), f.size()) == mabur::rc::T_TELEM) {
    // A CRC-clean frame can still fail to parse as a valid Telem (e.g. a
    // corrupted T_TELEM whose CRC happens to pass this layer but whose
    // internal fields don't parse) — only overwrite the holder on success,
    // so a bad frame leaves the last good telemetry (and its rx_ms stamp)
    // untouched rather than clobbering it with nullopt.
    if (auto t = mabur::rc::parse_telem(f.data(), f.size())) {
      latest_telem.t = t;
      latest_telem.rx_ms = us / 1000;
      // LINKED telem = our first RCF verified and the drone is moving:
      // fires the controller's move edge.
      vrx.note_telem(*t, static_cast<double>(us) / 1000.0);
      // link-rtt: every telem is a sync sample. `us` is the radio
      // frontend's stamp on GsHost::now_us's clock — same base as the host.now_us() send
      // stamps below, so the subtraction is one clock throughout.
      rtt_est.on_telem(t->rcf_seq_echo, (t->flags & 0x08) != 0,
                       t->rcf_age_ms, t->pts_at_build, us);
      uplink.on_telem(t->tlm_seq, t->rcf_rx, t->state, us / 1000);
    }
    return;
  }
  const auto link_found = [&] {
    const auto st = vrx.link_state();
    return st == maburgs::VrxState::SESSION || st == maburgs::VrxState::VERSION_MISMATCH;
  };
  const bool was_found = link_found();
  vrx.on_rc_frame(f.data(), f.size(), static_cast<double>(us) / 1000.0);
  if (vrx.take_session_edge()) host.link_session_started();
  // The link forms where the drone is found: on the tick the verified ack
  // opens a session or reveals another RC version, at the channel the ack
  // named (VrxController::agreed_channel(): the drone's own word, so a
  // stranger's drone cannot drag the cards).
  if (!was_found && link_found())
    chan.on_drone_found(vrx.agreed_channel(), static_cast<double>(us) / 1000.0);
}

void GsCore::msp_start(const maburgs::MspCfg& m) {
  maburgs::MspSink::EmitFn emit = host.msp_out;
  msp_sink = std::make_unique<maburgs::MspSink>(m.symbol_size, m.window, emit);
  agg.set_msp_sink([&](const uint8_t* b, size_t n, uint64_t us) {
    msp_sink->on_body(b, n, us / 1000);
  });
}

void GsCore::msp_stop() {
  agg.set_msp_sink({});
  msp_sink.reset();
}

// Probe stream bodies (SBI stream 5). Same core-thread contract as the MSP
// sink: the aggregator calls this from the drain loop below. Every body is
// scored per-card; ProbeTrack merges the cards into the union the ladder
// reads. The RF labels are this body's own, not the card's EMA -- a probe
// sample must carry the radio conditions it actually flew through.
void GsCore::probe_sink(uint8_t card, const mabur::node::RxBody& m) {
  // The probe is the last PPDU of its ENH burst: seeing it (any card,
  // any profile, parseable or not -- the aggregator routed it here by
  // stream id) is the slotter's "burst off air" release (rcf_slot.h).
  rcf_slot.on_probe_tail(host.now_ms());
  lha.on_probe_body(card, m);
}

// The drone changed its FEC blocks per packet, so the decoder is a new one:
// everything here that counts its blocks or holds its seqs starts over.
void GsCore::blocks_sink(int blocks) {
  const uint64_t t = host.now_ms();
  nack.clear();
  lha.set_blocks(blocks, static_cast<double>(t));
  if (logs.probe) logs.probe->set_bpb(blocks);
  // Two drones in range with different counts switch it on nearly every packet.
  if (t < blocks_log_next_ms) return;
  blocks_log_next_ms = t + 1000;
  host.log(maburgs::strf("fec: the drone sends %d block(s) per packet", blocks));
}

std::optional<std::string> GsCore::set_pin(uint8_t ch) { return chan.set_pin(ch); }

void GsCore::set_auto() { chan.set_auto(); }

std::optional<std::string> GsCore::pin_refusal(uint8_t ch) const { return chan.pin_refusal(ch); }

std::optional<std::string> GsCore::width_refusal(uint8_t w) const { return chan.width_refusal(w); }

void GsCore::set_static(const maburgs::Config& c) {
  vrx.set_pin(c.link.static_mcs, c.link.static_bw, c.link.static_overhead_base,
              c.link.static_overhead_enh, static_cast<double>(host.now_ms()));
}

void GsCore::replace_ladder(const maburgs::Config& c) {
  chan.replace_ladder(c.link.ladder_cfg, static_cast<double>(host.now_ms()));
  if (logs.ctl) logs.ctl->header(ctl_header());
  // The new controller starts with no probe edge and no penalty: re-arm
  // their change-detect so the swap writes no phantom P/N line. Its rung
  // restore is a real event and is logged (after the new header).
  last_probe_t_ms = vrx.ctl().last_probe_edge().t_ms;
  last_penalty_t_ms = vrx.ctl().last_penalty().t_ms;
  cal_defaults_width = 0;  // the next tick recomposes cal_defaults
}

void GsCore::set_nack(bool on) {
  // The tracker keeps its own enable (a tracker booted off never
  // requests until it is turned on); off also drops its pending requests.
  nack.set_enable(on);
  if (!on) {
    (void)nack.take_window();
    nack_interval_t0 = 0;
  }
  nack_on = on;
}

void GsCore::set_width(uint8_t w) {
  chan.set_width(w);
  cal_defaults_width = 0;  // the next tick recomposes cal_defaults at the new width
}

CalSession& GsCore::calibration() { return cal_session; }

const std::vector<mabur::cal::SweepSpec>& GsCore::calibration_defaults() const {
  return cal_defaults;
}

uint8_t GsCore::calibration_width() const { return cal_width; }

MavTunnel& GsCore::mavlink_tunnel() { return mav_tunnel; }

void GsCore::param_refresh(uint64_t now_ms) { params.refresh(now_ms); }

void GsCore::set_rec_wish(uint8_t wire) { vrx.set_rec_wish(wire); }

void GsCore::set_snr_off(int16_t off) { vrx.set_snr_off(off); }

void GsCore::player_refresh(const std::string& r, uint64_t now_ms) {
  const auto reason = maburgs::RefreshRequester::reason_from(r);
  if (!reason) {
    host.log(maburgs::strf("maburgs: unknown refresh reason from the player: %s", r.c_str()));
    return;
  }
  host.log(maburgs::strf("maburgs: refresh request from the player: %s", r.c_str()));
  refresh.request(*reason, now_ms);
}

void GsCore::on_card_died(int card) { chan.on_card_died(card); }

bool GsCore::scout_working() const { return chan.scout_working(); }

bool GsCore::scout_owns_card(int card) const { return chan.scout_owns_card(card); }

std::unique_lock<std::mutex> GsCore::hold_card(int card) { return chan.hold_card(card); }

void GsCore::on_card_reopened(int card) { chan.on_card_reopened(card); }

bool GsCore::pinned() const { return chan.pinned(); }

std::string GsCore::ctl_header() const { return ::ctl_header(vrx.ladder()); }

#ifdef MABUR_LOSS_SIM
LossSim& GsCore::loss_sim() { return agg.loss_sim(); }
#endif

void GsCore::begin_pass(uint64_t pass_ms) {
  now_ms_u = pass_ms;
  now_ms = static_cast<double>(now_ms_u);
  // Link logic that runs before the drain's clock re-read: a card's caps, once.
  for (int i = 0; i < n_cards; ++i) {
    auto& fe = *fronts[static_cast<size_t>(i)];
    if (fe.ready() && !caps_logged[static_cast<size_t>(i)]) {
      const maburgs::CardCaps c = fe.caps();
      if (logs.scan) logs.scan->caps(now_ms, i, c);
      caps_logged[static_cast<size_t>(i)] = true;
      host.log(maburgs::strf(
                             "maburgs radio card %d: %s %s %dx%d fast_retune=%d "
                             "sensors fa=%d igi=%d nhm=%d floor=%d snr=%d scout=%d",
                             i, c.chip.c_str(), c.gen.c_str(), c.tx_chains, c.rx_chains,
                             c.fast_retune ? 1 : 0, c.fa_ok ? 1 : 0, c.igi_ok ? 1 : 0,
                             c.nhm_ok ? 1 : 0, c.floor_ok ? 1 : 0, c.snr_ok ? 1 : 0,
                             fe.can_scout() ? 1 : 0));
    }
  }
}

void GsCore::on_rx(const mabur::node::RxBody& m, uint64_t batch_drain_us) {
  rx.set_batch_drain_us(batch_drain_us);
  // Link logic that runs before the drain's clock re-read: per body.
  // Calibration sweep frames (cal_wire.h) are a distinct body type, not
  // video, and must be recognized BEFORE agg.on_rx_body() routes the
  // body -- nothing downstream of on_rx_body() (the decoder, the RC
  // dispatch, the video-silence timer) knows what a sweep frame is, and
  // a frame stamped at TXAGC idx 127 fed to the decoder as garbage
  // video would be silently wrong rather than loudly ignored. Must run
  // even for CRC-bad frames: maburgs sets rx.keep_corrupted
  // unconditionally, so corrupt sweep frames arrive and are tallied as
  // `corrupt`, not silently dropped (design "CRC-bad frames now
  // arrive"). A frame whose corruption flips kind/rate/idx/fill fails
  // parse_cal_payload's fill guard and falls through to the ordinary
  // path below instead of being misattributed to a cell.
  const int cal_rssi_dbm = static_cast<int>(std::max(m.rssi[0], m.rssi[1])) - 110;
  if (maburgs::route_cal_body(cal_session, m.card_id, m.body.data(), m.body.size(),
                              cal_rssi_dbm, m.crc_ok, m.mono_us / 1000) != 0)
    return;
  if (const int sid = host.event && m.crc_ok && m.mcs != air_mcs
                          ? mabur::sbi_peek_stream_id(m.body.data(), m.body.size()) : -1;
      sid == 0 || sid == 1) {
    host.event(maburgs::strf("M %llu %d %d", static_cast<unsigned long long>(m.mono_us / 1000),
                             air_mcs, static_cast<int>(m.mcs)));
    air_mcs = m.mcs;
  }
  chan.on_rc_body(m.rx_channel);   // read by the rc sink inside on_rx_body()
  const bool video = m.crc_ok && maburgs::is_video_body(m.body.data(), m.body.size());
  if (video && m.rx_channel != 0) video_stamped = true;
  // The scout's visits bring in other drones' packets; only the link's own
  // channel says how many blocks ours sends. 0 is also what a card stamps
  // while it retunes, so the end of a visit is full of them: it counts only
  // from a source that stamps nothing else (a replay).
  rx.on_rx_body(m, m.rx_channel == 0 ? !video_stamped : chan.is_link_video(m.rx_channel));
  // A frame of another RC_VERSION other than the frozen DISC_ACK (which
  // the rc sink reads: VERSION_MISMATCH, and T_MAV_UP, the update tunnel) reaches no RC path and is never
  // video. Log it, rate-limited to 1/5s: a mismatched peer transmits
  // continuously and /tmp is tmpfs. Gated on crc_ok because RC_MAGIC is
  // only two bytes: roughly 1 in 65536 corrupt video bodies matches it.
  if (m.crc_ok &&
      mabur::rc::is_foreign_rc_version(m.body.data(), m.body.size()) &&
      mabur::rc::frozen_type(m.body.data(), m.body.size()) != mabur::rc::T_DISC_ACK &&
      mabur::rc::frozen_type(m.body.data(), m.body.size()) != mabur::rc::T_MAV_UP &&
      (!foreign_rc_logged || now_ms_u - last_foreign_rc_ms >= 5000)) {
    foreign_rc_logged = true;
    last_foreign_rc_ms = now_ms_u;
    host.log(maburgs::strf(
                           "maburgs: heard an RC frame at RC_VERSION %u but this "
                           "build speaks %u, so no RC path can read it "
                           "(rate-limited to 1/5s). The pair finds and "
                           "authenticates each other across versions, but runs no "
                           "link: update the older end.",
                           static_cast<unsigned>(m.body[2]),
                           static_cast<unsigned>(mabur::rc::RC_VERSION)));
  }
  if (video) {
    // Only video heard where the link lives refreshes the silence timer
    // (ChannelPlan::is_link_video): a scout dwell catching the drone on
    // another member must not hold the GS in SESSION (bench: 60 s).
    if (chan.is_link_video(m.rx_channel))
      vrx.on_video(static_cast<double>(m.mono_us) / 1000.0);
    // In-flight hop confirmation: the channel THIS
    // video body was actually received on, stamped by the producing
    // RadioFrontend at the instant it lifted the frame off the card
    // (mabur/node.h's RxBody::rx_channel).
    //
    // NOT the card's tuned channel, which is where that card is tuned NOW:
    // this drain runs up to a full control tick behind the RX threads
    // and RadioFrontend::retune() does not flush BodyQueue, so bodies
    // received on the OLD channel and still queued when the lead
    // card's retune landed were being stamped with the target and
    // confirmed the hop ~10 ms after the order -- before the order's
    // RCF had even left the slotter. 0 = received mid-retune (or a
    // replay source): never equal to a real hop target, so it simply
    // fails to confirm, which is the safe direction.
    chan.note_video(m.rx_channel);
    // MABUR_HOP_DEBUG: every CRC-good video body stamped with the hop
    // target while a hop is in flight, next to the latest seq seen on a
    // card NOT stamped with the target -- tells adjacent-channel leakage
    // (current seq, weak RSSI) from a lead card that never left the old
    // channel (current seq, strong RSSI) from USB-pipeline stragglers
    // (old seq, right after the retune).
    if (opts.hop_debug) {
      if (chan.hopping() && m.rx_channel == chan.hop_target()) {
        host.log(maburgs::strf(
                               "hopdbg t=%llu card=%u rx_ch=%u target=%u op=%u seq=%u other_seq=%u "
                               "other_age_ms=%lld mcs=%u rssi=%d/%d snr=%d/%d len=%zu chip_central=%d",
                               static_cast<unsigned long long>(m.mono_us / 1000),
                               static_cast<unsigned>(m.card_id), static_cast<unsigned>(m.rx_channel),
                               static_cast<unsigned>(chan.hop_target()), static_cast<unsigned>(chan.op()),
                               static_cast<unsigned>(m.mac_seq), static_cast<unsigned>(other_seq),
                               static_cast<long long>((m.mono_us - other_mono) / 1000),
                               static_cast<unsigned>(m.mcs), static_cast<int>(m.rssi[0]) - 110,
                               static_cast<int>(m.rssi[1]) - 110, static_cast<int>(m.snr[0]),
                               static_cast<int>(m.snr[1]), m.body.size(),
                               m.card_id < fronts.size() ? fronts[m.card_id]->tuned_central() : -1));
      } else {
        other_seq = m.mac_seq;
        other_mono = m.mono_us;
      }
    }
  }
}

void GsCore::log_event_counters(uint64_t t_ms) {
  if (!host.event) return;
  // Each counter set gets a row only on a tick that moved it.
  auto row = [&](char tag, auto& prev, const auto& now) {
    if (now == prev) return;
    std::string s = maburgs::strf("%c %llu", tag, static_cast<unsigned long long>(t_ms));
    for (size_t i = 0; i < now.size(); ++i)
      s += maburgs::strf(" %llu", static_cast<unsigned long long>(now[i] - prev[i]));
    prev = now;
    host.event(s);
  };
  row('F', ev_frames, std::array<uint64_t, 5>{fstream.enh_lost(), fstream.base_lost(),
                                              fstream.base_nack_saved(), fstream.enh_skipped(),
                                              fstream.enh_group_dropped()});
  const auto& n = nack.stats();
  row('Y', ev_nack, std::array<uint64_t, 6>{n.filled, n.late_fill, n.wasted, n.dropped_deadline,
                                            n.suppressed, n.lead_skipped});
}

bool GsCore::base_hole_open() const {
  return false;
}

void GsCore::tick(uint64_t drained_ms, bool dump_now) {
  // ---- link tick: reaches the process only through host and logs ----
  rx.update_gap(drained_ms);
  // Software NACK: base-layer selective repeat. Direct send, mid-burst --
  // never the RcfSlotter (bench: slotted
  // fill p50 44 ms, past the gap timeout). By design the retransmit fixes
  // the video only; every ladder input still books the loss.
  if (nack_on) {
    const auto sctx = vrx.session_ctx();
    // != 0: session_ctx() keeps reporting the held nonce in BEACONING.
    if (sctx.vtx_nonce != 0 && sctx.vtx_nonce != nack_vtx_seen) {
      nack_vtx_seen = sctx.vtx_nonce;
      nack.restart_counter();
    }
    if (sctx.vtx_nonce == 0 || !rx.frame_wire()) {
      nack.clear();
    } else {
      mabur::NackInputs ni;
      ni.missing = [&] {
        return agg.decoder().missing_sources(
            0, maburgs::block_limits(agg.blocks_per_packet()).nack_lookback);
      };
      ni.state = [&](uint32_t s) { return agg.decoder().source_state(0, s); };
      // The tail trigger maps fragment k of the newest frame to wire seq
      // seq_at_max + (k - max_idx), which holds because one sid-0 fragment
      // is one FEC source symbol at every block size: the drone cuts
      // fragments to the symbol's packet space less Fragmenter::kHdrLen, so
      // a full fragment fills the symbol and no second packet can join it; a
      // frame's short last fragment is sealed alone by the frame-end flush.
      ni.tail = [&]() -> std::optional<mabur::NackTailView> {
        auto tv = fstream.tail_view(0);
        if (!tv) return std::nullopt;
        return mabur::NackTailView{tv->count, tv->max_idx, tv->seq_at_max,
                                   tv->last_progress_ms};
      };
      // The stop rule's util is the ladder's own demote input:
      // LadderController::u_ = base pre-FEC loss / budget_base(), compared
      // against cfg.down_util in its util-pressure block.
      ni.util = [&] { return vrx.ctl().util(); };
      ni.down_util = vrx.ladder().down_util;
      ni.gap_timeout_ms = fstream.gap_ms(0);
      // Ask the moment a base frame is dead, and not while it can still heal.
      if (cfg.link.exact_loss)
        ni.verdict = [&](uint32_t s) { return agg.ledger().verdict(0, s); };
      if (auto n = nack.poll(drained_ms, ni)) {
        if (host.event) {
          int syms = 0;
          for (int i = 0; i < n->n; ++i) syms += __builtin_popcount(n->e[i].bitmap);
          host.event(maburgs::strf("N %llu %u %d %d %u %d %llu",
                                   static_cast<unsigned long long>(drained_ms), n->counter, syms,
                                   n->flags & mabur::rc::kNackFlagRepeat ? 1 : 0, n->e[0].first_seq,
                                   nack.settle_ms(), static_cast<unsigned long long>(fstream.gap_ms(0))));
        }
        mabur::rc::TagCtx ctx = sctx;
        ctx.seq32 = n->counter;
        maburgs::SlotFrame sf{mabur::rc::pack_nack(*n, cfg.link.key, ctx), 0,
                              sel.selected(), false};
        sf.offered_ms = drained_ms;
        if (!cal_session.radio_silent(drained_ms)) send_control_frame(sf);
      }
    }
  }
  // Calibration first, so a run's message goes out in this tick's flush.
  // set_peer before anything reads it: start() (via CalControl, below the
  // operator's `maburcal start`) refuses on a down link, on caps not yet
  // known (no Telem since the ack) or a peer without CAP_CALIBRATE, and
  // the session freezes the pair's tag
  // context when it first commands the drone. The narrower of the GS's
  // and the linked drone's width bounds both what a `start power40`/
  // `cap40` may ask for and what a bare `start` composes. Compiled into
  // every prod build, unlike loss_ctl above (cal_control.h).
  const bool mav_linked = vrx.link_state() == maburgs::VrxState::SESSION;
  cal_session.set_peer(
      mav_linked,
      mav_linked && !vrx.peer_caps_known()
          ? std::nullopt
          : std::optional<bool>(mav_linked && (vrx.peer_caps() & mabur::rc::CAP_CALIBRATE)),
      vrx.session_ctx());
  cal_width =
      maburgs::cal_effective_width(chan.width_mhz(), mav_linked, vrx.peer_width());
  if (cal_width != cal_defaults_width) {
    cal_defaults_width = cal_width;
    cal_defaults = maburgs::default_sweeps(cal_width, vrx.ladder());
  }
  host.poll_cal();
  // Whatever the session offers goes out as is, never gated on
  // radio_silent(): the session offers only when the air is the GS's.
  // The one hold is a SweepCmd while a scout dwell begun just before the
  // start still has a card off-channel (cal_cmd_clear's comment); the
  // session repeats an unacked SweepCmd every 200 ms, so a held one is
  // only late. An ApplyCmd or the closing Abort is never held.
  if (auto m = cal_session.due_mav(drained_ms)) {
    const bool held = std::holds_alternative<mabur::cal::SweepCmd>(*m) &&
                      !maburgs::cal_cmd_clear(cal_session.radio_silent(drained_ms),
                                              chan.dwell_busy());
    if (!held)
      mav_tunnel.push_cal(mabur::cal::encode(*m, 255, 190, mabur::mav::kChanGsLocal),
                          cal_session.tag_ctx());
  }
  for (const std::string& line :
       cal_narrator.observe(cal_session.snapshot(), cal_session.sweeps()))
    host.log(maburgs::strf("maburgs: %s", line.c_str()));
  // MAVLink: tag under the live session only (session_ctx() keeps the
  // held nonce while BEACONING; the drone takes T_MAV only when LINKED and answers T_MAV_UP),
  // then endpoint datagrams -> tunnel -> T_MAV frames. CAP_MAVLINK is
  // display-only: one line per session, nothing is gated on it.
  {
    // Linked: the live session. Version mismatch: the update pair, update
    // lane only. Otherwise none.
    const bool update_only = vrx.version_mismatch();
    const mabur::rc::TagCtx mav_ctx =
        mav_linked ? vrx.session_ctx() : update_only ? vrx.update_ctx() : mabur::rc::TagCtx{};
    // Caps arrive in Telem after the ack: judge them only once heard.
    if (mav_linked && mav_ctx.vtx_nonce != 0 && vrx.peer_caps_known() &&
        mav_ctx.vtx_nonce != mav_vtx_seen) {
      mav_vtx_seen = mav_ctx.vtx_nonce;
      if (cfg.mavlink.enable && (vrx.peer_caps() & mabur::rc::CAP_MAVLINK) == 0)
        host.log(maburgs::strf("maburgs: mavlink: drone lacks CAP_MAVLINK"));
    }
    mav_tunnel.set_session(mav_ctx, update_only);
    if (auto p = drone_ident.tick(mav_ctx.vtx_nonce, drained_ms))
      mav_tunnel.push_outbound(p->data(), p->size());
    // vtx_nonce 0 while unlinked: the same "no drone to list" value
    // mav_ctx itself carries above.
    params.tick(mav_linked, mav_linked ? mav_ctx.vtx_nonce : 0, drained_ms);
    for (const std::string& line : params.take_log_lines())
      host.log(maburgs::strf("maburgs: %s", line.c_str()));
    // The drone's width follows the live receiver width (what a ladder or
    // pin set flipped), over RADIO_WIDTH. Same steady ms clock as the
    // client's result_ms (on_packet gets the frame's steady stamp / 1000).
    maburgs::WidthReconcileIn win_in;
    win_in.linked = mav_linked;
    win_in.vtx_nonce = mav_linked ? mav_ctx.vtx_nonce : 0;
    win_in.want = chan.width_mhz();
    win_in.drone_width = vrx.peer_width();
    win_in.list = params.client().state().list;
    win_in.table_mismatch = params.client().state().table_mismatch;
    win_in.pending_row = params.client().state().pending_row;
    const auto& wrow = params.client().state().rows[mabur::cfgparam::kRadioWidthRow];
    win_in.row_st = wrow.st;
    win_in.cal_running = cal_session.running();
    win_in.now_ms = drained_ms;
    win_in.row_result_ms = wrow.result_ms;
    if (auto text = width_rec.tick(win_in)) {
      std::string why;
      if (!params.set_managed(mabur::cfgparam::kRadioWidthRow, *text, drained_ms, &why)) {
        width_rec.note_send_refused();
        host.log(maburgs::strf("maburgs: drone width set %s refused: %s", text->c_str(),
                               why.c_str()));
      }
    }
    if (auto held = width_rec.take_newly_held())
      host.log(maburgs::strf("maburgs: drone width %u held: %s", static_cast<unsigned>(*held),
                             wrow.status.c_str()));
    if (width_rec.take_mismatch_warning(win_in))
      host.log(maburgs::strf("maburgs: drone width %u MHz differs from the GS's %u MHz for 5 s",
                             static_cast<unsigned>(win_in.drone_width), static_cast<unsigned>(win_in.want)));
    for (const std::string& line : params.take_log_lines())
      host.log(maburgs::strf("maburgs: %s", line.c_str()));
    // After params.tick: on a re-rendezvous under a new nonce that tick is
    // what drops the previous drone session's rows, so the parameter
    // state read here is this session's. A run started here sends its
    // first SweepCmd on the next tick's due_mav.
    maburgs::AutoWallsTickIn awin;
    awin.in_session = mav_linked;
    awin.width_settled = width_rec.settled(win_in);
    awin.cal_capable = vrx.peer_caps_known() && (vrx.peer_caps() & mabur::rc::CAP_CALIBRATE);
    awin.pick_open = chan.pick_open();
    awin.video = vrx.video_flowing(static_cast<double>(drained_ms));
    awin.list = params.client().state().list;
    awin.table_mismatch = params.client().state().table_mismatch;
    awin.pwr_mode = params.value_text("RADIO_PWR_MODE");
    if (drone_ident.ident()) awin.chip = drone_ident.ident()->chip;
    awin.ident_gave_up = drone_ident.gave_up();
    awin.needed = maburgs::needed_walls(vrx.ladder().ladder, vrx.pin_mcs(), vrx.pin_bw(),
                                        cal_width, cfg.radio.channels);
    for (const std::string& line : auto_walls.tick(cal_session, awin, drained_ms))
      host.log(maburgs::strf("maburgs: %s", line.c_str()));
    host.poll_mav();
    mav_tick_ms = drained_ms;
    mav_tick_card = sel.selected();
    mav_tunnel.flush();
  }
  host.poll_ctl(drained_ms);

  // The video tail runs exactly while a session does: on any change, drop
  // FRAG-seq continuity and half-assembled frames -- the new session's seqs
  // and frame_ids are unrelated to the old one's. KEY_MISMATCH and
  // VERSION_MISMATCH are not sessions (no RCFs go out in them).
  in_session = vrx.link_state() == maburgs::VrxState::SESSION;
  const bool key_mismatch = vrx.key_mismatch();
  const bool version_mismatch = vrx.version_mismatch();
  if (key_mismatch != last_key_mismatch) {
    host.log(maburgs::strf("maburgs: link %s (our key %s)",
                           key_mismatch ? "KEY MISMATCH -- the drone rejects our tag; both ends need "
                                          "the same /etc/mabur.key"
                                        : "key accepted",
                           key_fp.c_str()));
    last_key_mismatch = key_mismatch;
  }
  if (version_mismatch != last_version_mismatch) {
    last_version_mismatch = version_mismatch;
    if (version_mismatch) {
      const unsigned drone_v = vrx.drone_rc_version().value_or(0);
      host.log(maburgs::strf("maburgs: VERSION MISMATCH -- drone RC %u, GS RC %u: update the %s",
                             drone_v, static_cast<unsigned>(mabur::rc::RC_VERSION),
                             drone_v < mabur::rc::RC_VERSION ? "drone" : "ground station"));
    }
  }

  // ---- auto channel set + in-flight hop, per tick (gs/src/channel_core.h) ----
  maburgs::ChannelTickIn cin;
  cin.now_ms = now_ms;
  cin.in_session = in_session;
  cin.cal_running = cal_session.running();
  cin.version_mismatch = version_mismatch;
  cin.tx_card = sel.selected();
  cin.agg = &agg;
  chan.tick(cin);
  const bool fw = in_session;
  if (rx.set_frame_wire(fw)) {
    nack.clear();  // tracked seqs dropped; the counter is kept (nack_vtx_seen)
    lat_anchor.reset();  // new session's pts space is unrelated to the old one's
    // Drop any pre-reset samples too: without this, the anchor re-warms
    // (kWarmFrames) before the next flush, but the window itself still
    // holds up to kCap stale pre-reset samples that would silently mix
    // into that first post-reset flush -- worst right after a reconnect.
    lat_win.clear();
    host.log(maburgs::strf("maburgs: video tail -> %s",
                           fw ? "frame wire" : "off (no session)"));
  }
  rx.poll(drained_ms);
  // Demand refresh, after every arming source of this tick (the AUs
  // finished in the drain and the poll above, the player's reports) so
  // this tick's RCF already carries the new epoch. Events are taken every
  // tick whether or not fec.log is open, so they never pile up. Retries
  // only run in a session: with no drone to hear them (the player's boot
  // `start` arrives long before the drone powers up, and every outage)
  // they would only pile up `I` rows; arming still bumps at once, and the
  // first in-session poll retries at once if the last bump is 300 ms old.
  if (in_session) refresh.poll(drained_ms);
  vrx.set_idr_epoch(refresh.epoch());
  for (const auto& e : refresh.take_events()) {
    if (!logs.fec) continue;
    if (e.kind == 'I')
      logs.fec->request(static_cast<double>(e.t_ms),
                        maburgs::RefreshRequester::reason_name(e.reason), e.epoch);
    else
      logs.fec->heal(static_cast<double>(e.t_ms), e.heal_ms, e.retries);
  }

  // Ladder input: every window + the LinkHealth build, gs/src/link_health.cpp.
  const auto lh = lha.tick(now_ms, agg,
                           maburgs::LinkHealthInputs{vrx.cur_op(), vrx.probe_profile(),
                                                     vrx.ctl().probe_rung()});
  if (lh.probe_tail_ms) rcf_slot.set_probe_tail_ms(*lh.probe_tail_ms);
  last_health = lh.health;
  // Held until a step reads it: the ladder decides once per feedback period.
  // Exact loss: a frame that could not heal on its own is the loss, known
  // when the send order proves it. One heard at another rate than the one
  // now commanded was sent before the last change took effect and is not
  // this rung's loss.
  if (cfg.link.exact_loss)
    for (const auto& d : agg.ledger().take_dead()) {
      const bool cur = d.mcs == 255 || d.mcs == vrx.cur_op().mcs;
      if (cur) ++dead_cur[d.sid & 1];
      if (host.event)
        host.event(maburgs::strf("X %llu %d %llu %d %d %d",
                                 static_cast<unsigned long long>(drained_ms), d.sid,
                                 static_cast<unsigned long long>(d.frame), d.n, d.mcs, cur ? 1 : 0));
    }
  const uint64_t enh_lost_now = cfg.link.exact_loss ? dead_cur[1] : fstream.enh_lost();
  const bool new_enh = cfg.link.enh_lost_demote && enh_lost_now != enh_lost_seen;
  if (new_enh) last_health.s3_residual_loss = std::max(last_health.s3_residual_loss, 1e-3);
  // One early decision per loss: the windows hold a loss long after it is new.
  bool new_base = last_health.residual_loss > 0.0 && !base_loss_seen;
  if (cfg.link.exact_loss && dead_cur[0] != base_dead_seen) {
    last_health.residual_loss = std::max(last_health.residual_loss, 1e-3);
    new_base = true;
  }
  if (cfg.link.decide_on_loss) last_health.decide_now = new_enh || new_base;
  log_event_counters(drained_ms);
  const maburgs::LinkHealth& health = last_health;
  // Loss episodes (fec.log): drained every tick whether or not the log is
  // open, so the decoder's closed-episode queue never fills. Stamped with
  // the op and the sid's own commanded overhead as of this tick.
  {
    const auto& fop = vrx.cur_op();
    for (int sid = 0; sid < 2; ++sid)
      for (const auto& e : agg.decoder().take_episodes(sid))
        if (logs.fec)
          logs.fec->row(now_ms, sid, fop.mcs, fop.bw,
                        sid == 0 ? fop.overhead_base : fop.overhead_enh, e);
  }
  if (logs.probe)
    for (const auto& f : lha.probe_finalized()) {
      mabur::rc::PhyMode pmode;
      uint8_t pmcs = 0, pbw = 20;
      mabur::rc::decode_profile(f.profile, pmode, pmcs, pbw);
      logs.probe->row(f.t_ms, f.seq, pmcs, pbw, f.enh_fid, f.blocks_ok,
                      f.card_mask, f.snr_db[0], f.snr_db[1], f.evm_db[0],
                      f.evm_db[1], f.first_ms);
    }

  const int rung_before = vrx.ctl().rung();
  if (auto out = vrx.step(now_ms, health)) {
    if (host.event && !out->is_disc && health.decide_now)
      host.event(maburgs::strf("D %llu %s %d %d", static_cast<unsigned long long>(drained_ms),
                               new_enh && new_base ? "both" : new_enh ? "enh" : "base", rung_before,
                               vrx.ctl().rung()));
    // Window boundary (window == RCF period): the starvation gate's
    // packet snapshot and the RF staleness snapshot, link_health.cpp.
    if (!out->is_disc) {
      lha.on_step_sent(agg);
      enh_lost_seen = enh_lost_now;
      base_dead_seen = dead_cur[0];
      base_loss_seen = health.residual_loss > 0.0;
    }
    std::vector<maburgs::CardSnapshot> snaps;
    for (int i = 0; i < n_cards; ++i) {
      const auto& t = agg.card(i);
      // A card the scout owns is off (or about to go) searching or
      // measuring: never a transmit candidate, whatever its SNR history says.
      const bool scouting = chan.scout_owns_card(i);
      snaps.push_back(maburgs::CardSnapshot{
          !scouting && fronts[static_cast<size_t>(i)]->alive(), t.rssi_ema, t.last_frame_us});
    }
    // Hold the switch decision while the in-flight scout has a card off
    // on a candidate: the dwelling card is never the TX card by
    // construction (the scout thread always picks the NON-TX
    // card), so it could only ever become a challenger here -- and
    // sel.update() is what would act on a challenger and switch onto it
    // mid-dwell, which is exactly what must not happen.
    // Simplest correct fix: skip the update entirely and keep the last
    // selection for this tick. The same hold covers a hop in flight
    // (tx_selection_frozen, hop_burst_gate.h): the lead card is on the
    // target and the RCF that carries the order must keep leaving on
    // the old channel until the drone has been seen there.
    const int tx = chan.tx_frozen() ? sel.selected() : sel.update(snaps, now_ms_u * 1000);
    chan.note_tx_card(sel.selected());
    // Which card(s) carry this frame. RCFs go to the TX selector's card,
    // as they always did. A DISC is rendezvous traffic and, while the
    // scout owns its card, follows it (scout_pick.h scan_disc_targets()): the link
    // card on op (two USB cards), the scout card while it beacons (its
    // search burst on a member; the one-card op window), plus every
    // ready relay. The send gate drops what must stay silent (a quiet()
    // observe, the scout card off a beacon).
    const std::vector<int> targets = out->is_disc ? chan.disc_targets(tx) : std::vector<int>{tx};
    // link-rtt: build_rcf bumped seq_, so rcf_seq() IS this frame's seq;
    // captured now because the slotter may send it later. DISCs are
    // rendezvous traffic, not RCFs — the drone never ages against them,
    // so they are not matchable sends. The 1 Hz DISC keepalive is slotted
    // like any other send (it killed a PPDU per second when it bypassed).
    // Radio silence during a calibration sweep: RcfSlotter hides sends in
    // the drone's inter-AU idle, but a sweep has no AUs at all --
    // rcf_slot.h says plainly that with no recent AU everything passes
    // through, which would put RCF and the DISC keepalive (both ride this
    // one path) into a capacity sweep's back-to-back transmissions or a
    // wall measurement's quiet window.
    // radio_silent() is the predicate that actually knows a sweep is
    // running, so it gates the send itself rather than trusting the
    // slotter's AU-cadence guess to have degraded safely.
    for (size_t k = 0; k < targets.size(); ++k) {
      maburgs::SlotFrame sf{
          k + 1 == targets.size() ? std::move(out->frame) : out->frame,
          vrx.rcf_seq(), targets[k], !out->is_disc};
      if (!rcf_slot.offer(sf, drained_ms, false) &&
          !cal_session.radio_silent(drained_ms))
        send_control_frame(sf);
    }
  }
  // Slotted sends whose hold ended (an AU completed in this iteration's
  // drain, or the hold timed out). Same gate as above: a calibration
  // sweep leaves nothing for the slotter to hold against, so anything
  // still queued from before the sweep started must not go out either.
  for (const auto& f : rcf_slot.take_due(drained_ms))
    if (!cal_session.radio_silent(drained_ms)) send_control_frame(f);
  // ctl: rung transition line — load-bearing for post-mortems (the
  // sideport has its own link.ctl block; this stderr line is independent of
  // it and persists in /tmp/maburgs.log even when no sideport consumer is
  // listening).
  if (const auto& e = vrx.ctl().last_event(); e.t_ms != last_ctl_event_ms) {
    last_ctl_event_ms = e.t_ms;
    host.log(maburgs::strf("ctl: rung %d->%d reason=%s u=%.2f pre=%.3f",
                           e.from, e.to, maburgs::to_string(e.reason), e.u,
                           health.pre_fec_loss));
    if (logs.ctl)
      logs.ctl->event(e.t_ms, e.from, e.to, maburgs::to_string(e.reason),
                      e.u, e.snr_db, e.evm_db);
    if (logs.ctl) emit_rung_lines(now_ms);  // store state at the decision
  }
  // Probe gate EDGE records (ctllog 10): same t_ms-change detect pattern as
  // the rung-transition line above. Off edges are not logged -- the gate
  // leaving/entering Off just tracks whether a candidate rung exists at
  // all (top rung, feature disabled), which the S line's probe_rung column
  // already carries once per dwell sample. Also skip rung < 0: promoting
  // onto the top rung has no candidate rung to probe, and logging it would
  // read on flightreport as a phantom rung -1.
  if (const auto& pe = vrx.ctl().last_probe_edge(); pe.t_ms != last_probe_t_ms) {
    last_probe_t_ms = pe.t_ms;
    if (logs.ctl && pe.state != maburgs::ProbeGateState::Off && pe.rung >= 0)
      logs.ctl->probe(pe.t_ms, pe.rung, maburgs::to_string(pe.state), pe.snr_db,
                      pe.u, static_cast<int>(pe.prev_dur_ms), pe.evm_db);
  }
  if (const auto& n = vrx.ctl().last_penalty(); n.t_ms != last_penalty_t_ms) {
    last_penalty_t_ms = n.t_ms;
    if (logs.ctl) logs.ctl->penalty(n.t_ms, n.rung, n.k, n.until_ms);
  }

  // Adaptive-link log, on its OWN cadence (debug_log.ctl_period_ms, default
  // 1000). Split from the stderr block below: the ctl log is
  // the instrument the ladder is tuned from and wants to run as fast as
  // 50 ms, while the stderr line is human-readable and lands in /tmp, which
  // is tmpfs — running that at 20 Hz would fill RAM for no one's benefit.
  if (logs.ctl &&
      (dump_now || now_ms_u - last_ctl_sample_ms >= static_cast<uint64_t>(
                                                        cfg.debug_log.ctl_period_ms))) {
    last_ctl_sample_ms = now_ms_u;
    const auto& c = vrx.ctl();
    // measured_rung(), not rung(): every other field in this row is a
    // window measurement, and a demote has already stepped the live rung
    // down by the time we get here (see LadderController::measured_rung()).
    // Probe columns: the gate's candidate rung, its scored utilization
    // (NaN unless the gate actually has a verdict) and the window's block
    // count, so a post-mortem can tell "clean probe" from "no probe data".
    const auto pg = vrx.ctl().probe_gate(now_ms);
    logs.ctl->sample(now_ms, c.measured_rung(), c.util(), health.rf_snr_db,
                      lha.residual().value_or(0.0), c.util3(),
                      health.s3_residual_loss, health.rf_evm_db,
                      lha.residual_cur().value_or(0.0), c.fade_drssi(),
                      c.fade_dsnr(), health.rf_rssi_dbm, pg.rung,
                      (pg.state == maburgs::ProbeGateState::Clean ||
                       pg.state == maburgs::ProbeGateState::Lossy)
                          ? pg.u
                          : std::numeric_limits<double>::quiet_NaN(),
                      lha.probe_expected_in_window(now_ms));
    // R lines keep their own, much slower period — they are a store
    // snapshot, not a dwell sample, and must not follow the S cadence.
    if (now_ms - last_rung_log_ms >= cfg.debug_log.rung_period_s * 1000.0) {
      last_rung_log_ms = now_ms;
      emit_rung_lines(now_ms);
    }
  }

  // 1 Hz stats line / SIGUSR1 dump.
  if (dump_now || now_ms_u - last_stats_ms >= 1000) {
    last_stats_ms = now_ms_u;
    if (msp_sink) msp_sink->tick(now_ms_u);  // expire stale repair rows
    const auto& op = vrx.cur_op();
    const auto hc = host.counters();
    std::string stats_line;
    stats_line += maburgs::strf(
                                "stats: state=%d tx_card=%d op=mcs%d/%d/ov%.2f "
                                "ring=%llu ring_drop=%llu q_drop=%llu",
                                static_cast<int>(vrx.link_state()), sel.selected(), op.mcs,
                                op.bw, op.overhead_base,
                                static_cast<unsigned long long>(hc.ring_published),
                                static_cast<unsigned long long>(hc.ring_dropped_oversize),
                                static_cast<unsigned long long>(hc.q_drop));
    for (int i = 0; i < n_cards; ++i) {
      const auto& t = agg.card(i);
      stats_line += maburgs::strf(" c%d[%s f=%llu cf=%llu snr=%.1f a=%.1f b=%.1f]",
                                  i, fronts[static_cast<size_t>(i)]->alive() ? "up" : "DOWN",
                                  static_cast<unsigned long long>(t.frames),
                                  static_cast<unsigned long long>(t.crc_fail), t.snr_ema,
                                  t.snr_a_ema, t.snr_b_ema);
      if (auto rs = fronts[static_cast<size_t>(i)]->relay_stats())
        stats_line += maburgs::strf(" relay[own=%d gaps=%llu drops=%u reconn=%u]",
                                    rs->owned ? 1 : 0, static_cast<unsigned long long>(rs->gaps),
                                    rs->your_drops, rs->reconnects);
    }
    for (int s = 0; s < 2; ++s) {
      const auto st = agg.decoder().stats(s);
      if (st.bodies == 0) continue;  // idle streams: keep the line short
      stats_line += maburgs::strf(
                                  " s%d[p=%llu abn=%llu rec=%llu ra=%llu si=%llu st=%llu"
                                  " bc=%llu sbf=%llu cor=%llu sal=%llu fl=%zu]",
                                  s, static_cast<unsigned long long>(st.packets_out),
                                  static_cast<unsigned long long>(st.syms_abandoned),
                                  static_cast<unsigned long long>(st.syms_recovered),
                                  static_cast<unsigned long long>(st.syms_recovered_arrived),
                                  static_cast<unsigned long long>(st.symbols_in),
                                  static_cast<unsigned long long>(st.symbols_stale),
                                  static_cast<unsigned long long>(st.symbols_bad_cfg),
                                  static_cast<unsigned long long>(st.subblocks_failed),
                                  static_cast<unsigned long long>(st.bodies_corrupt),
                                  static_cast<unsigned long long>(st.subblocks_salvaged),
                                  st.rows_in_flight);
    }
    stats_line += maburgs::strf(" mis=%llu",
                                static_cast<unsigned long long>(agg.decoder().bodies_misrouted()));
    stats_line += maburgs::strf(" frames[clean/trunc/drop]=%llu/%llu/%llu badfrag=%llu stall=%llu",
                                static_cast<unsigned long long>(fstream.frames_clean()),
                                static_cast<unsigned long long>(fstream.frames_truncated()),
                                static_cast<unsigned long long>(fstream.frames_dropped()),
                                static_cast<unsigned long long>(fstream.bad_fragments()),
                                static_cast<unsigned long long>(fstream.stall_resets()));
    if (cfg.video.enh_skip_ms > 0)
      stats_line += maburgs::strf(" enhskip[skip/group]=%llu/%llu",
                                  static_cast<unsigned long long>(fstream.enh_skipped()),
                                  static_cast<unsigned long long>(fstream.enh_group_dropped()));
    if (cfg.link.exact_loss) {
      const auto& lg = agg.ledger();
      stats_line += maburgs::strf(" ledger[dead0/dead1/lost/late/missing/reset]=%llu/%llu/%llu/%llu/%llu/%llu",
                                  static_cast<unsigned long long>(lg.dead_count(0)),
                                  static_cast<unsigned long long>(lg.dead_count(1)),
                                  static_cast<unsigned long long>(lg.lost_packets()),
                                  static_cast<unsigned long long>(lg.late_packets()),
                                  static_cast<unsigned long long>(lg.missing_frames()),
                                  static_cast<unsigned long long>(lg.resets()));
    }
    stats_line += maburgs::strf(" base[nacksaved/lost]=%llu/%llu",
                                static_cast<unsigned long long>(fstream.base_nack_saved()),
                                static_cast<unsigned long long>(fstream.base_lost()));
    // Only while a one-card scout is actually costing us sends.
    if (const uint64_t gated = chan.scout_gated_sends())
      stats_line += maburgs::strf(" scoutgate=%llu", static_cast<unsigned long long>(gated));
#ifdef MABUR_LOSS_SIM
    if (agg.loss_sim().enabled())
      stats_line += maburgs::strf(" LOSS-SIM[s0/s1/s2/s3/s4/s5]=%llu/%llu/%llu/%llu/%llu/%llu",
                                  static_cast<unsigned long long>(agg.loss_sim().dropped(0)),
                                  static_cast<unsigned long long>(agg.loss_sim().dropped(1)),
                                  static_cast<unsigned long long>(agg.loss_sim().dropped(2)),
                                  static_cast<unsigned long long>(agg.loss_sim().dropped(3)),
                                  static_cast<unsigned long long>(agg.loss_sim().dropped(4)),
                                  static_cast<unsigned long long>(agg.loss_sim().dropped(5)));
#endif
    host.log(stats_line);
  }
}

void GsCore::fill_stats(StatsInput& sin, uint64_t drained_ms) {
  // Live channel of the TX card, not the configured home: with a pick
  // committed they differ. Straight off the
  // front-end's atomic -- the core's per-card channel is untracked for the
  // scout card while the scout owns it.
  const maburgs::ChannelSnapshot chs = chan.snapshot(sel.selected());
  sin.channel = chs.channel;
  sin.width = chan.width_mhz();
  sin.drone_width = vrx.peer_width();
  // scan.state / rounds / the latched pick and the in-flight hop
  // snapshot: ChannelCore::snapshot(tx) (gs/src/channel_core.cpp).
  sin.scan_state = chs.scan_state;
  sin.scan_rounds = chs.scan_rounds;
  sin.scan_pick = chs.scan_pick;
  sin.pinned = chs.pinned;
  sin.hop = chs.hop;
  sin.scan_members = chs.members;
  sin.scan_relocate = chs.relocate;
  sin.scan_relocate_seq = chs.relocate_seq;
  sin.in_session = in_session;
  sin.key_mismatch = vrx.key_mismatch();
  sin.version_mismatch = vrx.version_mismatch();
  sin.drone_rc_version = vrx.drone_rc_version();
  sin.drone_ident = drone_ident.ident();
  sin.key_fp = key_fp;
  sin.tx_card = sel.selected();
  sin.op = vrx.cur_op();
  for (int s = 0; s < 2; ++s)
    sin.gap_timeout_ms[s] = rx.gap_policy().timeout_ms(s);
  sin.residual_loss = lha.residual();
  sin.residual_cur = lha.residual_cur();
  // The pooled base+enh window (pre_loss_all), exported unconditionally:
  // static-pin mode never fills sin.ctl below, and the OSD's pre-FEC
  // LOSS figure has to come from somewhere. Left empty on an invalid
  // window rather than defaulted to 0.0 the way LinkHealth does it -- a
  // controller needs a number every tick, a gauge does not, and "no
  // sample" must not render as a real zero-loss link. The ladder's own
  // base-only sample still goes out as link.ctl.pre_fec_loss.
  if (lha.pre_all().valid) sin.pre_fec_loss = lha.pre_all().loss;
  if (const double cms = agg.decoder().last_boundary_close_ms(0); cms >= 0)
    sin.attrib_close_ms = cms;
  for (int s = 0; s < 2; ++s)
    sin.layer_delivery_pct[static_cast<size_t>(s)] = lha.layer_delivery_pct()[static_cast<size_t>(s)];
  for (int i = 0; i < n_cards; ++i) {
    const auto& t = agg.card(i);
    maburgs::StatsCardIn ci;
    fill_card_row(ci, t, *fronts[static_cast<size_t>(i)]);
    ci.energy = chs.energy[static_cast<size_t>(i)];  // last A sample
    ci.dwell = chs.dwell[static_cast<size_t>(i)];  // last in-flight scout dwell
    ci.snr_ok = snr_ok[static_cast<size_t>(i)];
    sin.cards.push_back(ci);
  }
  for (int s = 0; s < 2; ++s) {
    fill_stream_row(sin.streams[static_cast<size_t>(s)], agg.decoder().stats(s));
  }
  sin.frames_clean = fstream.frames_clean();
  sin.frames_truncated = fstream.frames_truncated();
  sin.frames_dropped = fstream.frames_dropped();
  sin.stall_resets = fstream.stall_resets();
  sin.refresh.present = true;
  sin.refresh.armed = refresh.armed();
  sin.refresh.c = refresh.counters();
  sin.slice_salvaged = fstream.slice_salvaged();
  sin.slices_kept = fstream.slices_kept();
  sin.slices_filled = fstream.slices_filled();
  sin.slices_after_hole = fstream.slices_after_hole();
  for (uint8_t r = 0; r < maburgs::kSliceFbCount; ++r) sin.slice_fallback[r] = fstream.slice_fallback(r);
  const auto hc = host.counters();
  sin.ring_published = hc.ring_published;
  sin.ring_dropped_oversize = hc.ring_dropped_oversize;
  sin.ring_bytes = hc.ring_bytes;
  sin.q_drop = hc.q_drop;
  sin.telem = latest_telem.t;
  sin.telem_rx_ms = latest_telem.rx_ms;
  sin.rcf_slot = {rcf_slot.released_au(), rcf_slot.released_timeout(),
                  rcf_slot.passthru(), rcf_slot.released_probe(),
                  rcf_slot.tail_ub_ms()};
  if (cfg.mavlink.enable) {
    sin.mav.enabled = true;
    sin.mav.t = mav_tunnel.stats();
    sin.mav.peer = hc.mav_peer;
  }
  sin.cal = maburgs::cal_sideport(cal_session);
  sin.walls = maburgs::walls_sideport(auto_walls.walls(), cal_session);
  sin.vtx = params.sideport(drained_ms);
  // link.nack: take_window() is destructive; safe here because the
  // block runs only on a poll that will emit.
  if (nack_on) {
    sin.nack.enabled = true;
    sin.nack.cum = nack.stats();
    sin.nack.win = nack.take_window();
    sin.nack.settle_ms = nack.settle_ms();
    sin.nack.interval_s =
        nack_interval_t0 ? (drained_ms - nack_interval_t0) / 1000.0 : 0.0;
    nack_interval_t0 = drained_ms;
  }
  // link-rtt block. floor via floor_us_from (pts_anchor.h), which owns
  // the 32-bit-seed vs 64-bit-MI-domain wrap rule.
  if (rtt_est.has_rtt()) {
    maburgs::StatsRttIn ri;
    ri.rtt_ms = rtt_est.rtt_ms();
    ri.rtt_min_ms = rtt_est.rtt_min_ms();
    ri.n = rtt_est.samples();
    if (rtt_est.has_offset()) {
      ri.pts_off_us = rtt_est.pts_off_us();
      if (lat_anchor.usable())
        ri.floor_ms = static_cast<double>(maburgs::floor_us_from(
                          lat_anchor.base_us(), rtt_est.pts_off_us())) /
                      1000.0;
    }
    sin.rtt = ri;
  }
  sin.uplink = uplink.view(host.now_ms());
  // lat_win.flush() is destructive (reads AND clears); safe here because
  // the block runs only on a poll that will emit, so the window spans
  // the whole interval rather than the last loop tick.
  if (lat_anchor.usable())
    sin.video_lat = lat_win.flush();
  // Ladder controller snapshot: absent in static-pin mode, where the
  // controller exists but is never ticked (see VrxController::ctl()).
  // The live pin and ladder, not the boot config's.
  if (vrx.pin_mcs() < 0) {
    const auto& c = vrx.ctl();
    maburgs::StatsCtlIn ci;
    ci.rung_idx = c.rung();
    ci.rung_mcs = c.op().mcs;
    ci.rung_bw = c.op().bw;
    ci.rung_ov_base = c.op().overhead_base;
    ci.rung_ov_enh = c.op().overhead_enh;
    ci.util = c.util();
    ci.pre_fec_loss = c.pre_fec_loss();
    ci.budget = c.budget_base();
    ci.probation_ms_left = c.probation_ms_left(now_ms);
    for (const auto& p : c.penalized(now_ms)) ci.penalized.push_back(p);
    const maburgs::LadderCfg& lad = vrx.ladder();
    for (const auto& r : lad.ladder)
      ci.ladder.push_back(maburgs::StatsLadderRung{
          r.mcs, r.overhead_base, r.overhead_enh, r.bw});
    ci.down_util = lad.down_util;
    ci.up_util = lad.up_util;
    const auto& cnt = c.counters();
    ci.demotes_residual = cnt.demotes_residual;
    ci.demotes_util = cnt.demotes_util;
    ci.promotes = cnt.promotes;
    ci.probation_fails = cnt.probation_fails;
    ci.starved_drops = cnt.starved_drops;
    ci.timeout_drops = cnt.timeout_drops;
    const auto& e = c.last_event();
    ci.last_event_t_ms = e.t_ms;
    ci.last_event_from = e.from;
    ci.last_event_to = e.to;
    ci.last_event_reason = maburgs::to_string(e.reason);
    ci.last_event_u = e.u;
    ci.last_event_snr_db = e.snr_db;
    ci.last_event_evm_db = e.evm_db;
    ci.util3 = c.util3();
    ci.promotes_probed = cnt.promotes_probed;
    ci.probe_holds = cnt.probe_holds;
    ci.demotes_s3_residual = cnt.demotes_s3_residual;
    ci.demotes_s3_util = cnt.demotes_s3_util;
    ci.demotes_fade = cnt.demotes_fade;
    ci.fade_active = c.fade_active(now_ms);
    ci.fade_drssi = c.fade_drssi();
    ci.fade_dsnr = c.fade_dsnr();
    const maburgs::RungStore& rstore = c.rungs();
    for (std::size_t ri = 0; ri < rstore.size(); ++ri) {
      const maburgs::RungStat& rs = rstore.stat(static_cast<int>(ri));
      maburgs::StatsRungIn rg;
      rg.mcs = lad.ladder[ri].mcs;
      rg.bw = lad.ladder[ri].bw;
      rg.ov_base = lad.ladder[ri].overhead_base;
      rg.ov_enh = lad.ladder[ri].overhead_enh;
      rg.u = rs.u.v;
      rg.resid = rs.resid.v;
      rg.u3 = rs.u3.v;
      rg.resid3 = rs.s3_resid.v;
      rg.evm_db = rs.evm_db;
      rg.evm_sd_db = rs.evm_n
                          ? std::sqrt(rs.evm_var_db2)
                          : std::numeric_limits<double>::quiet_NaN();
      rg.n = rs.u.n;
      rg.probe_n = rs.probe_u.n;
      rg.age_s = rs.last_sample_ms < 0
                      ? -1.0
                      : (now_ms - rs.last_sample_ms) / 1000.0;
      rg.probe_age_s = rs.last_probe_ms < 0
                            ? -1.0
                            : (now_ms - rs.last_probe_ms) / 1000.0;
      rg.dwell_s = rstore.dwell_ms(static_cast<int>(ri), now_ms) / 1000.0;
      rg.visits = rs.visits;
      rg.exits_bad = rs.exits_bad;
      rg.probe_u = rs.probe_u.v;
      ci.rungs.push_back(rg);
    }
    sin.ctl = std::move(ci);
  }
  // Probe snapshot: OUTSIDE the ladder block on purpose, so static-pin
  // mode (link.probe.pin_mcs on the bench) still exports what the probe
  // stream is doing. In that mode the controller is never ticked, so
  // `state` stays "off" and `u`/`loss` export as JSON null (have_sample
  // needs a non-Off gate). `rung` is NOT -1 there: pinning does not
  // disable link.probe.enable, so probe_rung() off a frozen idx_ == 0
  // reports min(probe.rung_offset, top). The informative fields in pin
  // mode are `on`, `mcs`, `n`, `exp`, `rx`, `off_profile` and the
  // per-card rows -- cards[].loss has its own validity flag and does
  // not depend on the gate.
  {
    maburgs::StatsProbeIn pin;
    const uint8_t pc = vrx.probe_profile();
    pin.on = pc != mabur::rc::kNoProbeProfile;
    pin.mcs = pin.on ? (pc & 0x0F) : -1;
    const auto g = vrx.ctl().probe_gate(now_ms);
    pin.rung = g.rung;
    pin.state = maburgs::to_string(g.state);
    pin.have_sample =
        lha.probe_sample().valid && g.state != maburgs::ProbeGateState::Off;
    pin.u = g.u;
    pin.loss = lha.probe_sample().valid ? lha.probe_sample().loss : 0.0;
    pin.streak_bodies = g.streak_bodies;
    pin.n = lha.probe_expected_in_window(now_ms);
    pin.exp = lha.probe_track().union_counts().expected_blocks;
    pin.rx = lha.probe_track().union_counts().bodies_rx;
    pin.off_profile = lha.probe_track().off_profile();
    for (int i = 0; i < n_cards; ++i) {
      const auto cs = lha.probe_card_sample(i, now_ms);
      pin.cards.push_back({cs.valid, cs.valid ? cs.loss : 0.0,
                           lha.probe_track().card_counts(i).bodies_rx});
    }
    sin.probe = std::move(pin);
  }
}

// Shutdown: both scout threads (ChannelCore) must be gone before the
// cards they drive are stopped and destroyed.
void GsCore::shutdown() { chan.shutdown(); }

}  // namespace maburgs

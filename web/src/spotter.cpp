#include "spotter.h"

#include <algorithm>
#include <utility>

#include "mabur/sbi.h"

namespace webgs {

Spotter::Spotter(const maburgs::Config& cfg, uint8_t start_ch, int width,
                 std::vector<maburgs::LinkCard*> cards, Io io, Opts opts)
    : io_(std::move(io)),
      lha_(link_health_cfg(cfg)),
      rx_(cfg, 1, {/*session_gate=*/false, opts.adaptive_gap, /*arrival_meta=*/true},
          {[this](const mabur::framewire::FrameHdr& h, uint8_t sid, uint8_t /*nslices: no streamed decode in the browser*/) {
             cur_ = Au{};
             cur_.pts_us = h.pts_us;
             cur_.sid = sid;
             cur_.flags = h.flags;
             // One probe expectation per video AU (main.cpp begin_frame).
             lha_.on_au_begin(sid, h.frame_id, static_cast<double>(now_us_ / 1000));
           },
           [this](const uint8_t* p, size_t n) { cur_.data.insert(cur_.data.end(), p, p + n); },
           [this](bool complete, const maburgs::AuLatMeta& lat) {
             cur_.complete = complete;
             cur_.salvaged = !complete && lat.slice.salvaged;
             cur_.t_first_us = lat.t_first_us;
             cur_.t_complete_us = now_us_;
             if (!complete && cur_.sid == 0) ++aus_truncated_base_;
             if (io_.on_au) io_.on_au(std::move(cur_));
             cur_ = Au{};
           },
           // frame_tail unset: a split AU's passthrough remainder goes to
           // frame_data, so the page's AU stays whole.
           nullptr},
          {[this] { return now_us_ / 1000; }, [this] { return now_us_; }}),
      osd_([this](int rows, int cols, const uint16_t* cells) {
        if (io_.on_osd) io_.on_osd(rows, cols, cells);
      }),
      key_fp_(mabur::key_fingerprint(cfg.link.key)),
      cards_(std::move(cards)),
      start_ch_(start_ch) {
  // The radio is tuned by the glue. The link setting is just the configured
  // width: it drives no ladder, so it needs no MCS (the readout comes off
  // the air, air_mcs_), and the drone's applied-op echo has left Telem.
  op_.bw = width;
  if (!cards_.empty()) {
    SpotterFollowCfg fc;
    fc.channels = cfg.radio.channels;
    fc.start = start_ch;
    follow_ = std::make_unique<SpotterFollow>(fc);
  }
  rx_.agg().set_rc_sink([this](uint8_t, const std::vector<uint8_t>& f, uint64_t us) {
    const uint8_t type = mabur::rc::frame_type(f.data(), f.size());
    if (type == mabur::rc::T_TELEM) {
      if (auto t = mabur::rc::parse_telem(f.data(), f.size())) {
        telem_ = t;
        telem_rx_ms_ = us / 1000;
        // No session edge here: a maburd restart (new seqs, frame_ids from
        // 0) is the one discontinuity a spotter can see. Safe mid-drain: an
        // RC body never reaches the decoder.
        if (restart_.on_telem(t->tlm_seq, static_cast<double>(us) / 1000.0)) reset_video_();
      }
      return;
    }
    // The real GS's RCF carries the standing hop order in the clear; follow
    // it without verifying the tag. on_rx already fed this body to on_frame
    // (every CRC-good body, DISC included).
    if (follow_ && type == mabur::rc::T_RCF)
      if (const auto r = mabur::rc::parse_rcf(f.data(), f.size()))
        follow_->on_rcf(r->hop_ch, r->hop_epoch, rx_ch_cur_, static_cast<double>(us) / 1000.0);
  });
  rx_.agg().set_probe_sink(
      [this](uint8_t card, const mabur::node::RxBody& m) { lha_.on_probe_body(card, m); });
  // MSP OSD (maburgs main.cpp's msp sink): receive-only.
  if (cfg.msp.enable) {
    msp_ = std::make_unique<maburgs::MspSink>(
        cfg.msp.symbol_size, cfg.msp.window,
        [this](const uint8_t* d, size_t n) { osd_.feed(d, n, now_us_ / 1000); });
    rx_.agg().set_msp_sink([this](const uint8_t* b, size_t n, uint64_t us) {
      msp_->on_body(b, n, us / 1000);
    });
  }
}

void Spotter::reset_video_() {
  rx_.agg().decoder().reset_continuity();
  rx_.frames().reset();   // closes in-flight frames as truncated AUs (end_frame)
  cur_ = Au{};
  ++resets_;
}

// The follower decides, the one card follows. A RadioFrontend retune is a
// synchronous FastRetune at the link width (members are HT40 primaries on
// one offset); a RemoteCard retune is a TUNE whose channel() reads the
// target at once and whose ready() reads false until the relay's STATUS
// confirms (~50 ms) -- so the retune is re-issued while channel() disagrees
// (a pre-ready USB card refuses it: next tick), and the follower hears about
// the member only once the card is ready() on it.
void Spotter::step_follow_(double now_ms) {
  follow_->tick(now_ms);
  auto& c = *cards_[0];
  const uint8_t want = follow_->desired();
  if (c.channel() != want) c.retune(want);
  if (c.ready() && c.channel() == want && follow_reported_ != want) {
    follow_reported_ = want;
    follow_->on_card_channel(want, now_ms);
  }
}

// The clock moves only on body stamps and in tick(): a body queued before
// this pass keeps its own stamp.
void Spotter::begin_pass(uint64_t now_us) {
  for (auto* c : cards_) c->tick(std::max(now_us, now_us_) / 1000);
}

void Spotter::on_rx(const mabur::node::RxBody& m, uint64_t batch_drain_us) {
  if (m.mono_us > now_us_) now_us_ = m.mono_us;
  rx_ch_cur_ = m.rx_channel;
  // Before the aggregator routes it (the rc sink runs inside on_rx_body):
  // a sweep hearing the GS on the member locks before the RCF is read.
  if (follow_ && m.crc_ok) follow_->on_frame(m.rx_channel, static_cast<double>(now_us_) / 1000.0);
  rx_.set_batch_drain_us(batch_drain_us);
  rx_.on_rx_body(m);
  if (!m.crc_ok) return;
  // MCS readout, off the air: base-stream bodies only (enh can differ, the
  // probe rides the next rung's candidate MCS); 255 = no rate on this body
  // (legacy/VHT, or a relay frame without one), keep the last.
  if (mabur::sbi_peek_stream_id(m.body.data(), m.body.size()) == 0 && m.mcs != 255)
    air_mcs_ = m.mcs;
}

void Spotter::tick(uint64_t now_us) {
  if (now_us > now_us_) now_us_ = now_us;
  const uint64_t now_ms_u = now_us_ / 1000;
  const double now_ms = static_cast<double>(now_ms_u);
  if (follow_) step_follow_(now_ms);
  rx_.update_gap(now_ms_u);
  if (msp_ && now_ms_u >= msp_tick_ms_ + 1000) {
    msp_tick_ms_ = now_ms_u;
    msp_->tick(now_ms_u);   // expire stale repair rows (~1 Hz, as maburgs)
  }
  osd_.tick(now_ms_u);      // publishes a held screen once its 30 ms is up
  rx_.poll(now_ms_u);
  maburgs::LinkHealthInputs in;
  in.op = op_;
  const auto lh = lha_.tick(now_ms, rx_.agg(), in);
  last_health_ = lh.health;
}

EngineStats Spotter::stats() {
  EngineStats s;
  s.mode = Mode::Spotter;
  auto& in = s.in;
  in.channel = cards_.empty() ? start_ch_ : cards_[0]->channel();
  in.width = op_.bw;      // configured width
  in.op.bw = op_.bw;
  in.op.mcs = air_mcs_;   // base-stream RX MCS, -1 until one is heard
  in.key_fp = key_fp_;
  const auto pre = lha_.pre_all();
  if (pre.valid) in.pre_fec_loss = pre.loss;
  in.residual_loss = lha_.residual();
  s.snr_db = last_health_.rf_snr_db;
  s.rssi_dbm = last_health_.rf_rssi_dbm;
  auto& fs = rx_.frames();
  in.frames_clean = fs.frames_clean();
  in.frames_truncated = fs.frames_truncated();
  in.frames_dropped = fs.frames_dropped();
  in.stall_resets = fs.stall_resets();
  in.slice_salvaged = fs.slice_salvaged();
  s.aus_truncated_base = aus_truncated_base_;
  // shortcut: the card-row and stream-row fills are GsCore::fill_stats's, share it when maburgs is next gated.
  // One row on the receive path's one card (a replay has no card: always up).
  const auto& t = rx_.agg().card(0);
  maburgs::StatsCardIn ci;
  ci.up = cards_.empty() || cards_[0]->alive();
  ci.frames = t.frames;
  ci.crc_fail = t.crc_fail;
  ci.seq_expected = t.seq_expected;
  ci.seq_received = t.seq_received;
  ci.rx_bytes = t.rx_bytes;
  ci.last_frame_us = t.last_frame_us;
  ci.self_frames = t.self_frames;
  if (!cards_.empty()) {
    ci.foreign = cards_[0]->foreign();
    ci.tx_frames = cards_[0]->tx_frames();
    ci.tx_fail = cards_[0]->tx_fail();
    ci.relay = cards_[0]->relay_stats();
    ci.kind = ci.relay ? "relay" : "usb";
    ci.snr_ok = cards_[0]->caps().snr_ok;
  }
  for (int k = 0; k < maburgs::kNumStatsClasses; ++k) {
    auto& cls = ci.classes[static_cast<size_t>(k)];
    const auto& tcls = t.cls[static_cast<size_t>(k)];
    cls.frames = tcls.frames;
    cls.bytes = tcls.bytes;
    cls.has_ema = tcls.has_ema;
    cls.rssi_ema = tcls.rssi_ema;
    cls.rssi_a_ema = tcls.rssi_a_ema;
    cls.rssi_b_ema = tcls.rssi_b_ema;
    cls.snr_ema = tcls.snr_ema;
    cls.snr_a_ema = tcls.snr_a_ema;
    cls.snr_b_ema = tcls.snr_b_ema;
    cls.evm_ema = tcls.evm_ema;
    cls.evm_a_ema = tcls.evm_a_ema;
    cls.evm_b_ema = tcls.evm_b_ema;
    cls.evm_has = tcls.evm_has;
    cls.evm_a_has = tcls.evm_a_has;
    cls.evm_b_has = tcls.evm_b_has;
  }
  in.cards.push_back(ci);
  for (int sid = 0; sid < 2; ++sid) {
    const auto st = rx_.agg().decoder().stats(sid);
    auto& o = in.streams[static_cast<size_t>(sid)];
    o.bodies = st.bodies;
    o.subblocks_failed = st.subblocks_failed;
    o.bodies_corrupt = st.bodies_corrupt;
    o.subblocks_salvaged = st.subblocks_salvaged;
    o.arr_salvage_only = st.arr_salvage_only;
    o.syms_recovered = st.syms_recovered;
    o.syms_recovered_arrived = st.syms_recovered_arrived;
    o.syms_abandoned = st.syms_abandoned;
    o.syms_abandoned_stale = st.syms_abandoned_stale;
    o.symbols_in = st.symbols_in;
    o.symbols_stale = st.symbols_stale;
    o.symbols_bad_cfg = st.symbols_bad_cfg;
    o.rows_in_flight = st.rows_in_flight;
    o.arr_expected = st.arr_expected;
    o.arr_arrived = st.arr_arrived;
    o.arr_expected_stale = st.arr_expected_stale;
    o.arr_arrived_stale = st.arr_arrived_stale;
    o.arr_late = st.arr_late;
  }
  if (telem_) {
    in.telem = telem_;
    in.telem_rx_ms = telem_rx_ms_;
    s.drone_rcf_rx = telem_->rcf_rx;
  }
  if (follow_) {
    s.follow_state = to_string(follow_->state());
    s.follows = follow_->follows();
  }
  return s;
}

}  // namespace webgs

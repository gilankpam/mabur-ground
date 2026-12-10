#include "gs_engine.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <stdexcept>
#include <thread>
#include <utility>

#include "json.hpp"
#include "mabur/channel_set.h"
#include "mabur/config_params.h"
#include "mabur/sw_wire.h"
#include "width_param.h"

namespace maburgs {

int64_t cap_to_complete_us(uint32_t pts32, uint64_t t_complete_us, int64_t pts_off_us) {
  const uint32_t cap_in_pts =
      static_cast<uint32_t>(t_complete_us + static_cast<uint64_t>(pts_off_us));
  return static_cast<int32_t>(cap_in_pts - pts32);
}

std::optional<std::string> channel_width_error(const maburgs::Config& cfg, EngineMode mode,
                                               int start_ch, int width) {
  if (width != 20 && width != 40) return "page width: must be 20 or 40";
  if (auto e = mabur::channel_set_issue(cfg.radio.channels, static_cast<uint8_t>(width),
                                        "radio.channels"))
    return e->field + ": " + e->why;
  if (start_ch < 1 || start_ch > 177 ||
      !mabur::channel_set_member(cfg.radio.channels, static_cast<uint8_t>(start_ch)))
    return "channel " + std::to_string(start_ch) + " is not a member of radio.channels";
  if (cfg.radio.pin && *cfg.radio.pin != start_ch)
    return "radio.channel: pinned to " + std::to_string(*cfg.radio.pin) +
           " but the start channel is " + std::to_string(start_ch);
  if (auto e = maburgs::radio_width_issue(static_cast<uint8_t>(start_ch), width))
    return e->field + ": " + e->why;
  // Gs mode's width isn't an independent pick: the receiver tunes to the
  // ladder/pin's derived width, so a page width that disagrees would be
  // flying a width the core never actually runs at. Spotter's width is
  // its own choice (no ladder to derive from), so it stands as given.
  if (mode == EngineMode::Gs && width != maburgs::derived_width(cfg.link))
    return "page width " + std::to_string(width) + " but the link settings derive " +
           std::to_string(static_cast<int>(maburgs::derived_width(cfg.link)));
  return std::nullopt;
}

std::string relay_stats_fields(const maburgs::RelayStatsIn& r) {
  char b[640];
  std::snprintf(b, sizeof b,
                ",\"relay_state\":%u,\"relay_ch\":%u,\"relay_sec\":%u,"
                "\"relay_owned\":%d,\"relay_you_own\":%d,\"relay_frames\":%llu,\"relay_gaps\":%llu,"
                "\"relay_rx_drops\":%llu,\"relay_tx_ring_drops\":%llu,\"relay_tx\":%u,\"relay_tx_fail\":%u,"
                "\"relay_tx_refused\":%u,\"relay_your_drops\":%u,\"relay_tx_scan_drop\":%u,\"relay_sweeps\":%llu",
                r.state, r.ch, r.sec, r.owned ? 1 : 0, r.you_own ? 1 : 0,
                static_cast<unsigned long long>(r.frames), static_cast<unsigned long long>(r.gaps),
                static_cast<unsigned long long>(r.rx_drops), static_cast<unsigned long long>(r.tx_drops),
                r.tx, r.tx_fail, r.tx_refused, r.your_drops,
                r.tx_scan_drop, static_cast<unsigned long long>(r.sweeps));
  return b;
}

maburgs::LinkHealthCfg link_health_cfg(const maburgs::Config& cfg) {
  const auto enh = cfg.uep_layers()[1];
  return {1, enh.blocks_per_body,
          static_cast<int>(mabur::sw::kSwHeaderLen) + enh.fec.symbol_size};
}

namespace {
const std::vector<maburgs::LinkCard*>& need_a_card(const std::vector<maburgs::LinkCard*>& cards) {
  if (cards.empty()) throw std::invalid_argument("GsEngine: Gs mode needs a card");
  return cards;
}
}  // namespace

GsEngine::GsEngine(const maburgs::Config& cfg, uint8_t start_ch, std::vector<maburgs::LinkCard*> cards,
                   int n_usb, EngineIo io)
    : GsEngine(cfg, start_ch, std::move(cards), n_usb, std::move(io), Opts{}) {}

GsEngine::GsEngine(const maburgs::Config& cfg, uint8_t start_ch, std::vector<maburgs::LinkCard*> cards,
             int n_usb, EngineIo io, Opts opts)
    : io_(std::move(io)),
      opts_(std::move(opts)),
      cards_(need_a_card(cards)),
      roster_(cards_, [&] {
        maburgs::CardRoster::Opts r;
        r.reopen_when_none_alive = opts_.reopen_when_none_alive;
        r.reopen = opts_.reopen;
        r.log = [this](const std::string& l) { if (io_.on_log) io_.on_log(l); };
        return r;
      }()),
      host_(make_host_()),
      logs_([&] {
        maburgs::GsLogs l;
        l.cal = opts_.cal_log;
        return l;
      }()),
      core_(cfg, start_ch, n_usb, cards_, host_, logs_, [&] {
        maburgs::GsOpts o;
        o.threaded = opts_.core_threads;
        o.store_name = "CHANNEL line";
        o.cal_log_path = opts_.cal_log_path;
        o.rz_nonce = opts_.rz_nonce;
        return o;
      }()) {
  if (cfg.msp.enable) core_.msp_start(cfg.msp);
}

GsEngine::~GsEngine() {
  // The core's threads go while the cards they drive are still alive.
  core_.shutdown();
}

maburgs::GsHost GsEngine::make_host_() {
  maburgs::GsHost h;
  h.video.begin_frame = [this](const mabur::framewire::FrameHdr& hdr, uint8_t sid,
                               uint8_t /*nslices: the engine hands out whole AUs, no streamed decode*/) {
    cur_ = Au{};
    cur_.pts_us = hdr.pts_us;
    cur_.sid = sid;
    cur_.flags = hdr.flags;
  };
  h.video.frame_data = [this](const uint8_t* p, size_t n) {
    cur_.data.insert(cur_.data.end(), p, p + n);
  };
  // A passthrough remainder (it may end mid-NAL) is part of the page's AU,
  // as it was before the core passed it apart from frame_data.
  h.video.frame_tail = [this](const uint8_t* p, size_t n) {
    cur_.data.insert(cur_.data.end(), p, p + n);
  };
  h.video.end_frame = [this](bool complete, const maburgs::AuLatMeta& lat) {
    cur_.complete = complete;
    cur_.salvaged = !complete && lat.slice.salvaged;
    cur_.t_first_us = lat.t_first_us;
    cur_.t_complete_us = now_us_for_core_();
    if (core_.rtt().has_offset())
      cur_.cap_to_complete_us =
          cap_to_complete_us(cur_.pts_us, cur_.t_complete_us, core_.rtt().pts_off_us());
    if (!complete && cur_.sid == 0) ++aus_truncated_base_;
    if (io_.on_au) io_.on_au(std::move(cur_));
    cur_ = Au{};
  };
  h.drone_restarted = [](uint16_t, uint16_t) {};
  h.log = [this](const std::string& line) {
    if (io_.on_log && line.rfind("stats:", 0) != 0) io_.on_log(line);
  };
  h.mav_to_peer = [this](const uint8_t* p, size_t n) { mav_in_.push(p, n); };
  h.msp_out = [this](const uint8_t* p, size_t n) {
    if (io_.on_msp) io_.on_msp(p, n);
  };
  // The host's requests reach the core through GsEngine's methods, between passes.
  h.poll_cal = [] {};
  h.poll_mav = [] {};
  h.poll_ctl = [](uint64_t) {};
  h.counters = [] { return maburgs::HostCounters{}; };
  h.now_us = [this] { return now_us_for_core_(); };
  h.now_ms = [this] { return now_us_for_core_() / 1000; };
  h.sleep_ms = [this](int ms) { sleep_(ms); };
  h.random_u32 = [this] { return opts_.rz_nonce ? opts_.rz_nonce : static_cast<uint32_t>(rd_()); };
  h.store_channel = [this](uint8_t ch) {
    if (io_.on_channel_store) io_.on_channel_store(ch);
    return true;
  };
  return h;
}

uint64_t GsEngine::now_us_for_core_() const {
  if (!opts_.core_threads) return now_us_.load(std::memory_order_relaxed);
  return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                   std::chrono::steady_clock::now().time_since_epoch())
                                   .count());
}

void GsEngine::sleep_(int ms) {
  if (ms <= 0) return;
  if (!opts_.core_threads)
    now_us_.fetch_add(static_cast<uint64_t>(ms) * 1000, std::memory_order_relaxed);
  else
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
  if (opts_.sleep_hook) opts_.sleep_hook(ms);
}

void GsEngine::begin_pass(uint64_t now_us) {
  if (now_us > now_us_) now_us_ = now_us;
  roster_.pass(core_, now_ms_());
  core_.begin_pass(now_ms_());
}

void GsEngine::on_rx(const mabur::node::RxBody& m, uint64_t batch_drain_us) {
  if (m.mono_us > now_us_) now_us_ = m.mono_us;
  core_.on_rx(m, batch_drain_us);
}

void GsEngine::tick(uint64_t now_us) {
  if (now_us > now_us_) now_us_ = now_us;
  core_.tick(now_ms_(), false);
  // The drone's NACK counters are per Telem period: sum each period once.
  if (const auto& t = core_.telem(); t && (!tlm_seen_ || *tlm_seen_ != t->tlm_seq)) {
    tlm_seen_ = t->tlm_seq;
    drone_nack_rx_ += t->nack_rx;
    drone_retx_syms_ += t->retx_syms;
    drone_retx_refused_ += t->retx_refused;
  }
}

void GsEngine::set_vtx_rec(bool on) {
  core_.set_rec_wish(static_cast<uint8_t>(mabur::rc::kRecKnown | (on ? mabur::rc::kRecOn : 0)));
}

void GsEngine::set_idr_requests(uint32_t n) {
  if (n == idr_req_) return;
  idr_req_ = n;
  core_.player_refresh("decoder", now_ms_());
}

void GsEngine::set_snr_off(int16_t off) { core_.set_snr_off(off); }

void GsEngine::mav_push_outbound(const uint8_t* p, size_t n) {
  core_.mavlink_tunnel().push_outbound(p, n);
}

size_t GsEngine::mav_take_inbound(uint8_t* out, size_t cap) { return mav_in_.take(out, cap); }

const maburgs::ParamClient* GsEngine::params() const { return &core_.parameters().client(); }

bool GsEngine::param_set(const std::string& id, const std::string& text, std::string* why) {
  const std::string r = core_.extra_verb("vtx", "set " + id + " " + text).value_or("err no reply");
  if (r == "ok") return true;
  if (why) *why = r.rfind("err ", 0) == 0 ? r.substr(4) : r;
  return false;
}

void GsEngine::param_refresh() { core_.param_refresh(now_ms_()); }

EngineStats GsEngine::stats() {
  EngineStats s;
  const uint64_t now_ms = now_ms_();
  core_.fill_stats(s.in, now_ms);
  s.peer_acked = core_.vrx_controller().peer_acked();
  s.snr_db = core_.link_health().rf_snr_db;
  s.rssi_dbm = core_.link_health().rf_rssi_dbm;
  const auto tx = core_.tx_counts();
  s.sends = tx.sends;
  s.rcf_sent = tx.rcf;
  s.nack_sent = tx.nack;
  s.aus_truncated_base = aus_truncated_base_;
  s.idr_req = idr_req_;
  s.drone_nack_rx = drone_nack_rx_;
  s.drone_retx_syms = drone_retx_syms_;
  s.drone_retx_refused = drone_retx_refused_;
  if (const auto& t = core_.telem()) s.drone_rcf_rx = t->rcf_rx;
  return s;
}

std::string engine_extras_json(const EngineStats& s) {
  nlohmann::json j;
  auto opt = [&](const char* k, const auto& v) { j[k] = v ? nlohmann::json(*v) : nlohmann::json(nullptr); };
  j["mode"] = s.mode == EngineMode::Gs ? "gs" : "spotter";
  j["peer_acked"] = s.peer_acked;
  j["rc_version"] = mabur::rc::RC_VERSION;   // ours, for the page to say which side is older
  j["snr_db"] = s.snr_db;   // NaN dumps as null
  j["rssi_dbm"] = s.rssi_dbm;
  j["sends"] = s.sends;
  j["rcf_sent"] = s.rcf_sent;
  j["nack_sent"] = s.nack_sent;
  j["trunc_base"] = s.aus_truncated_base;
  j["idr_req"] = s.idr_req;
  j["drone_nack_rx"] = s.drone_nack_rx;
  j["drone_retx_syms"] = s.drone_retx_syms;
  j["drone_retx_refused"] = s.drone_retx_refused;
  opt("drone_rcf_rx", s.drone_rcf_rx);
  opt("follow_state", s.follow_state);
  opt("follows", s.follows);
  // Each key as ,"k":v after the caller's line; the object's braces go.
  const std::string d = j.dump();
  return "," + d.substr(1, d.size() - 2);
}

namespace {
const char* param_type_name(mabur::cfgparam::Type t) {
  switch (t) {
    case mabur::cfgparam::Type::Bool: return "bool";
    case mabur::cfgparam::Type::Int32: return "int";
    case mabur::cfgparam::Type::Real32: return "real";
    case mabur::cfgparam::Type::Str: return "str";
  }
  return "?";
}
// accepted/failed/unsupported/timeout: the terminal states a result_ms was
// stamped for, so age_ms means something. Idle/Sending/InProgress have none.
bool param_row_terminal(maburgs::ParamRowState s) {
  return s == maburgs::ParamRowState::Accepted || s == maburgs::ParamRowState::Failed ||
         s == maburgs::ParamRowState::Unsupported || s == maburgs::ParamRowState::Timeout;
}
}  // namespace

std::string params_json(const maburgs::ParamClient* pc, uint64_t now_ms) {
  nlohmann::json j;
  nlohmann::json rows = nlohmann::json::array();
  if (!pc) {
    // Spotter: the static table, every value unknown (no session to read
    // it over), every row idle.
    j["linked"] = false;
    j["mode"] = "spotter";
    for (size_t i = 0; i < mabur::cfgparam::kCount; ++i) {
      const auto& row = mabur::cfgparam::kTable[i];
      nlohmann::json r;
      r["id"] = row.id;
      r["section"] = row.section;
      r["key"] = row.key;
      r["type"] = param_type_name(row.type);
      r["apply"] = mabur::cfgparam::apply_name(row.apply);
      r["help"] = row.help;
      r["value"] = nullptr;
      r["state"] = "idle";
      r["status"] = "";
      r["age_ms"] = nullptr;
      rows.push_back(std::move(r));
    }
    j["rows"] = std::move(rows);
    return j.dump();
  }
  const auto& st = pc->state();
  j["linked"] = st.linked;
  // null until the drone's first HEARTBEAT on this link (set_linked
  // clears alive_ms), so a page doesn't flag "no heartbeat" in the moment
  // between link-up and the first one.
  j["alive"] = st.alive_ms == 0 ? nlohmann::json(nullptr) : nlohmann::json(pc->alive(now_ms));
  j["list"] = maburgs::param_list_state_name(st.list);
  j["mismatch"] = st.table_mismatch;
  j["pending"] = st.pending_row;
  for (size_t i = 0; i < mabur::cfgparam::kCount; ++i) {
    const auto& row = mabur::cfgparam::kTable[i];
    const auto& rs = st.rows[i];
    nlohmann::json r;
    r["id"] = row.id;
    r["section"] = row.section;
    r["key"] = row.key;
    r["type"] = param_type_name(row.type);
    r["apply"] = mabur::cfgparam::apply_name(row.apply);
    r["help"] = row.help;
    r["value"] = rs.have_value ? nlohmann::json(mabur::paramval::format_text(rs.value))
                                : nlohmann::json(nullptr);
    r["state"] = maburgs::param_row_state_name(rs.st);
    r["status"] = rs.status;
    r["age_ms"] = param_row_terminal(rs.st)
                      ? nlohmann::json(static_cast<int64_t>(now_ms - rs.result_ms))
                      : nlohmann::json(nullptr);
    rows.push_back(std::move(r));
  }
  j["rows"] = std::move(rows);
  return j.dump();
}

}  // namespace maburgs

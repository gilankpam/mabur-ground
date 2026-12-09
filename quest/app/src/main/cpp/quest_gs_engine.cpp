#include "quest_gs_engine.h"

#include <android/log.h>
#include <sys/resource.h>
#include <sys/stat.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <fstream>
#include <limits>
#include <optional>
#include <random>
#include <variant>
#include <vector>

#include "body_queue.h"
#include "cal_analysis.h"
#include "cal_log.h"
#include "cal_plan.h"
#include "cal_session.h"
#include "cal_wiring.h"
#include "config.h"
#include "drone_ident.h"
#include "gs_core.h"
#include "gs_host.h"
#include "json.hpp"
#include "link_card.h"
#include "mabur/cal_mav.h"
#include "mabur/cal_park.h"
#include "mabur/config_params.h"
#include "mabur/param_value.h"
#include "mabur/link_key.h"
#include "mabur/mav.h"
#include "mabur/raw_dvr.h"
#include "mabur/sha256.h"
#include "osd_screen.h"
#include "radio_frontend.h"
#include "relay_transport.h"
#include "remote_card.h"
#include "spotter.h"
#include "update_client.h"

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "mabur_gs", __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "mabur_gs", __VA_ARGS__)

namespace maburquest {
namespace {

uint64_t nowUs() {
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::microseconds>(
          std::chrono::steady_clock::now().time_since_epoch())
          .count());
}

const std::vector<maburgs::RadioFrontend::UsbId> kCards = {
    {0x0bda, 0xa81a}, {0x0bda, 0x881a}, {0x0bda, 0x8812}, {0x0bda, 0xc812},
    {0x2357, 0x011e}, {0x2357, 0x0120}, {0x2357, 0x0122},
};

int lrecErrCode(const mabur::RawDvr& d) {
  switch (d.err()) {
    case mabur::RawDvr::Err::Open: return 1;
    case mabur::RawDvr::Err::Write: return 2;
    default: return 0;
  }
}

class AsyncDvr {
 public:
  using RollClosedFn = std::function<void(const std::string& fileName, uint64_t bytes)>;

  AsyncDvr() = default;
  ~AsyncDvr() {
    std::string p;
    uint64_t b = 0;
    int e = 0;
    stop(p, b, e);
  }

  void start(const std::string& fullPath, const std::string& fileName, RollClosedFn onRollClosed) {
    std::string unusedPath;
    uint64_t unusedBytes = 0;
    int unusedErr = 0;
    stop(unusedPath, unusedBytes, unusedErr);

    const auto slash = fullPath.find_last_of('/');
    dirPath_ = (slash == std::string::npos) ? std::string(".") : fullPath.substr(0, slash);
    baseName_ = fileName;
    if (baseName_.size() > 4 && baseName_.compare(baseName_.size() - 4, 4, ".mp4") == 0) {
      baseName_.resize(baseName_.size() - 4);
    }
    rollCount_ = 0;
    onRollClosed_ = std::move(onRollClosed);
    {
      std::lock_guard<std::mutex> lk(mu_);
      curName_ = fileName;
    }

    dvr_.set_next_sink([this](std::string* outPath) -> std::unique_ptr<mabur::DvrSink> {
      const uint64_t sealedBytes = dvr_.last_sealed_bytes();
      std::string prevName;
      std::string nextName;
      {
        std::lock_guard<std::mutex> lk(mu_);
        prevName = curName_;
        nextName = baseName_ + "-r" + std::to_string(++rollCount_) + ".mp4";
      }
      const std::string nextPath = dirPath_ + "/" + nextName;
      auto sink = mabur::open_file_sink(nextPath);
      if (!sink) return nullptr;
      {
        std::lock_guard<std::mutex> lk(mu_);
        curName_ = nextName;
      }
      if (outPath) *outPath = nextPath;
      if (onRollClosed_ && !prevName.empty() && sealedBytes > 0) {
        onRollClosed_(prevName, sealedBytes);
      }
      return sink;
    });

    dvr_.start(fullPath, 0, 0);
    {
      std::lock_guard<std::mutex> lk(mu_);
      stopReq_ = false;
      queue_.clear();
      bytes_.store(0, std::memory_order_relaxed);
      err_.store(lrecErrCode(dvr_), std::memory_order_relaxed);
      state_.store(static_cast<int>(dvr_.state()), std::memory_order_relaxed);
      active_.store(true, std::memory_order_release);
    }
    worker_ = std::thread(&AsyncDvr::loop, this);
  }

  void feed(const uint8_t* data, size_t size, uint64_t ptsUs, bool complete) {
    if (!active_.load(std::memory_order_acquire) || !data || size == 0) return;
    std::lock_guard<std::mutex> lk(mu_);
    if (stopReq_ || queue_.size() >= 256) return;
    Item item;
    item.data.assign(data, data + size);
    item.ptsUs = ptsUs;
    item.complete = complete;
    queue_.push_back(std::move(item));
    cv_.notify_one();
  }

  void stop(std::string& outName, uint64_t& outBytes, int& outErr) {
    if (!active_.exchange(false, std::memory_order_acq_rel) && !worker_.joinable()) {
      outName.clear();
      outBytes = 0;
      outErr = 0;
      return;
    }
    {
      std::lock_guard<std::mutex> lk(mu_);
      stopReq_ = true;
      cv_.notify_all();
    }
    if (worker_.joinable()) worker_.join();
    outErr = lrecErrCode(dvr_);
    outBytes = dvr_.bytes();
    {
      std::lock_guard<std::mutex> lk(mu_);
      outName = curName_;
      curName_.clear();
    }
    const std::string rawPath = dvr_.path();
    dvr_.stop();
    if (outBytes == 0 && !rawPath.empty()) std::remove(rawPath.c_str());
    state_.store(static_cast<int>(mabur::RawDvr::State::Off), std::memory_order_relaxed);
  }

  std::string currentName() const {
    std::lock_guard<std::mutex> lk(mu_);
    return curName_;
  }

  uint64_t bytes() const { return bytes_.load(std::memory_order_relaxed); }
  int err() const { return err_.load(std::memory_order_relaxed); }
  mabur::RawDvr::State state() const {
    return static_cast<mabur::RawDvr::State>(state_.load(std::memory_order_relaxed));
  }

 private:
  struct Item {
    std::vector<uint8_t> data;
    uint64_t ptsUs = 0;
    bool complete = false;
  };

  void loop() {
    while (true) {
      Item item;
      {
        std::unique_lock<std::mutex> lk(mu_);
        cv_.wait(lk, [&] { return stopReq_ || !queue_.empty(); });
        if (queue_.empty() && stopReq_) break;
        item = std::move(queue_.front());
        queue_.pop_front();
      }
      dvr_.feed(item.data.data(), item.data.size(), item.ptsUs, item.complete);
      bytes_.store(dvr_.bytes(), std::memory_order_relaxed);
      err_.store(lrecErrCode(dvr_), std::memory_order_relaxed);
      state_.store(static_cast<int>(dvr_.state()), std::memory_order_relaxed);
    }
  }

  mabur::RawDvr dvr_;
  std::thread worker_;
  mutable std::mutex mu_;
  std::condition_variable cv_;
  std::deque<Item> queue_;
  std::string dirPath_;
  std::string baseName_;
  std::string curName_;
  uint32_t rollCount_ = 0;
  RollClosedFn onRollClosed_;
  bool stopReq_ = false;
  std::atomic<bool> active_{false};
  std::atomic<uint64_t> bytes_{0};
  std::atomic<int> err_{0};
  std::atomic<int> state_{0};
};

std::string buildQuestVideoJson(const VideoMetricsSnapshot& m, bool colortrans,
                                const webgs::WebPhase& phase, bool phaseOn, bool isGs,
                                float panelHz) {
  char buf[768];
  const char* stName = "wait";
  switch (phase.state()) {
    case maburplay::PhaseLock::State::Waiting: stName = "wait"; break;
    case maburplay::PhaseLock::State::Acquiring: stName = "acq"; break;
    case maburplay::PhaseLock::State::Locked: stName = "lock"; break;
    case maburplay::PhaseLock::State::OutOfRange: stName = "oor"; break;
  }
  auto optMs = [](double v, char* out, size_t cap) {
    if (v >= 0.0) std::snprintf(out, cap, "{\"n\":1,\"p50\":%.2f,\"p99\":%.2f,\"max\":%.2f}", v, v, v);
    else std::snprintf(out, cap, "{\"n\":0}");
  };
  char decJson[64], presJson[64], capJson[64];
  optMs(m.decodeMs, decJson, sizeof decJson);
  optMs(m.presentMs, presJson, sizeof presJson);
  optMs(m.capToGlassMs, capJson, sizeof capJson);

  char latField[32];
  if (m.capToGlassMs >= 0.0 && isGs) std::snprintf(latField, sizeof latField, "%.1f", m.capToGlassMs);
  else if (m.decodeMs >= 0.0) std::snprintf(latField, sizeof latField, "%.1f", m.decodeMs);
  else std::snprintf(latField, sizeof latField, "null");

  char vsize[64];
  if (m.videoW > 0 && m.videoH > 0) std::snprintf(vsize, sizeof vsize, "{\"w\":%d,\"h\":%d}", m.videoW, m.videoH);
  else std::snprintf(vsize, sizeof vsize, "null");

  char phaseJson[256];
  if (isGs) {
    std::snprintf(phaseJson, sizeof phaseJson,
                  "{\"enabled\":%s,\"state\":\"%s\",\"errMs\":%.2f,\"offset\":%d,\"centre\":%d,"
                  "\"panelHz\":%.3f,\"srcHz\":%.3f,\"mismatch\":%s,\"held\":0,\"late\":0,\"displaced\":0}",
                  phaseOn ? "true" : "false", stName, phase.err_ms(), static_cast<int>(phase.sent()),
                  static_cast<int>(phase.centre_mfps()), panelHz, phase.src_hz(),
                  phase.mismatch() ? "true" : "false");
  } else {
    std::snprintf(phaseJson, sizeof phaseJson, "null");
  }

  std::snprintf(
      buf, sizeof buf,
      ",\"quest_video\":{\"page\":{\"bitrateMbps\":%.2f,\"fps\":%.1f,\"jitterMs\":%.2f,\"latencyMs\":%s},"
      "\"videoSize\":%s,\"colour\":\"%s\",\"hitches60\":%d,\"hitchesTotal\":%d,"
      "\"seg\":{\"w1\":{\"decode\":%s,\"present\":%s,\"capture\\u2192glass (GS)\":%s},\"w60\":{}},"
      "\"phase\":%s}",
      m.bitrateMbps, m.fps, m.jitterMs, latField, vsize, colortrans ? "colortrans" : "flat",
      m.hitches60, m.hitchesTotal, decJson, presJson, capJson, phaseJson);
  return buf;
}

bool parseCalToken(const std::string& tok, mabur::cal::SweepSpec* spec) {
  if (tok == "cap20") { *spec = {mabur::cal::Kind::Capacity, 20}; return true; }
  if (tok == "cap40") { *spec = {mabur::cal::Kind::Capacity, 40}; return true; }
  const size_t at = tok.find('@');
  const std::string head = tok.substr(0, at);
  if (head != "power20" && head != "power40") return false;
  const uint8_t bw = head == "power20" ? 20 : 40;
  if (at == std::string::npos) {
    *spec = {mabur::cal::Kind::Wall, bw};
    return true;
  }
  const std::string chStr = tok.substr(at + 1);
  if (chStr.empty() || chStr.size() > 3 ||
      !std::all_of(chStr.begin(), chStr.end(), [](unsigned char c) { return std::isdigit(c); })) {
    return false;
  }
  const int ch = std::stoi(chStr);
  if (ch < 1 || ch > 177) return false;
  *spec = {mabur::cal::Kind::Wall, bw, static_cast<uint8_t>(ch)};
  return true;
}

std::vector<std::string> calFlagsArray(uint32_t flags) {
  static constexpr std::pair<uint32_t, const char*> kNames[] = {
      {maburgs::kCalSaturated, "saturated"},
      {maburgs::kCalTxBound, "tx_bound"},
      {maburgs::kCalLossy, "lossy"},
      {maburgs::kCalLost, "lost"},
      {maburgs::kCalShortSpan, "short_span"},
  };
  std::vector<std::string> out;
  for (const auto& kv : kNames) {
    if (flags & kv.first) out.emplace_back(kv.second);
  }
  return out;
}

std::string buildCalStateJson(bool connected, const std::string& modeStr, bool linked,
                              std::optional<bool> capable, uint8_t effectiveWidth,
                              const std::vector<mabur::cal::SweepSpec>& defaultSweeps,
                              const maburgs::CalSession* session, uint64_t nowMs,
                              const std::string& lastError, const std::string& logPath,
                              const std::vector<std::string>& logs, double marginDb) {
  nlohmann::json j;
  j["connected"] = connected;
  j["mode"] = modeStr;
  j["linked"] = linked;
  j["capable"] = capable ? nlohmann::json(*capable) : nlohmann::json(nullptr);
  j["effectiveWidth"] = static_cast<int>(effectiveWidth);
  j["marginDb"] = marginDb;
  nlohmann::json defArr = nlohmann::json::array();
  for (const auto& s : defaultSweeps) defArr.push_back(maburgs::cal_sweep_token(s));
  j["defaultSweeps"] = std::move(defArr);
  j["lastError"] = lastError.empty() ? nlohmann::json(nullptr) : nlohmann::json(lastError);
  j["logPath"] = logPath.empty() ? nlohmann::json(nullptr) : nlohmann::json(logPath);
  j["logs"] = logs;

  if (!session) {
    j["state"] = "idle";
    j["active"] = false;
    j["radioSilent"] = false;
    j["sweeps"] = nlohmann::json::array();
    j["sweepIdx"] = 0;
    j["sweepCount"] = 0;
    j["kind"] = nullptr;
    j["bw"] = nullptr;
    j["cellIdx"] = 0;
    j["cellCount"] = 0;
    j["channel"] = 0;
    j["pickNote"] = "";
    j["stampMismatch"] = 0;
    j["failReason"] = "";
    j["wallReports"] = nlohmann::json::array();
    j["skipped"] = nlohmann::json::array();
    j["lateOk"] = nlohmann::json::array();
    j["results"] = nlohmann::json::array();
    return j.dump();
  }

  const maburgs::CalSnapshot snap = session->snapshot();
  const bool active =
      snap.state == maburgs::CalSession::State::Picking || maburgs::CalSession::is_running(snap.state);
  j["state"] = maburgs::cal_state_name(snap.state);
  j["active"] = active;
  j["radioSilent"] = session->radio_silent(nowMs);
  nlohmann::json swArr = nlohmann::json::array();
  for (const auto& s : session->sweeps()) swArr.push_back(maburgs::cal_sweep_token(s));
  j["sweeps"] = std::move(swArr);
  j["sweepIdx"] = snap.sweep_n ? static_cast<int>(snap.sweep_i + 1) : 0;
  j["sweepCount"] = static_cast<int>(snap.sweep_n);
  j["kind"] = maburgs::cal_kind_name(snap);
  j["bw"] = static_cast<int>(snap.cur.bw);
  j["cellIdx"] = snap.cell_i;
  j["cellCount"] = snap.cell_n;
  j["channel"] = static_cast<int>(snap.channel);
  j["pickNote"] = snap.pick_note;
  j["stampMismatch"] = snap.stamp_mismatch;
  j["failReason"] = snap.fail_reason;

  nlohmann::json wallReportsArr = nlohmann::json::array();
  for (const auto& wr : snap.walls) {
    nlohmann::json wrj;
    wrj["channel"] = static_cast<int>(wr.channel);
    wrj["bw"] = static_cast<int>(wr.bw);
    wrj["anchor"] = wr.anchor;
    wrj["floorEvmDb"] = static_cast<double>(wr.floor_evm_x10) / 10.0;
    nlohmann::json wallsArr = nlohmann::json::array();
    for (int r = 0; r < 8; ++r) {
      wallsArr.push_back(wr.walls[r] == mabur::rc::kWallUndetermined
                             ? nlohmann::json(nullptr)
                             : nlohmann::json(wr.walls[r]));
    }
    wrj["walls"] = std::move(wallsArr);
    wallReportsArr.push_back(std::move(wrj));
  }
  j["wallReports"] = std::move(wallReportsArr);

  nlohmann::json skipArr = nlohmann::json::array();
  for (size_t i = 0; i < snap.skipped.size(); ++i) {
    nlohmann::json sj;
    sj["token"] = snap.skipped[i];
    sj["reason"] = i < snap.skip_reason.size() ? snap.skip_reason[i] : std::string();
    skipArr.push_back(std::move(sj));
  }
  j["skipped"] = std::move(skipArr);
  j["lateOk"] = snap.late_ok;

  nlohmann::json resArr = nlohmann::json::array();
  const int bws[2] = {20, 40};
  const int parkMarginSteps = mabur::margin_steps(marginDb);
  for (int wi = 0; wi < 2; ++wi) {
    const auto& w = snap.width[wi];
    const maburgs::WallReport* matchedWall = nullptr;
    for (auto it = snap.walls.rbegin(); it != snap.walls.rend(); ++it) {
      if (it->bw == bws[wi]) {
        matchedWall = &(*it);
        break;
      }
    }
    nlohmann::json wj;
    wj["bw"] = bws[wi];
    wj["haveWalls"] = (matchedWall != nullptr);
    wj["wallChannel"] = matchedWall ? nlohmann::json(static_cast<int>(matchedWall->channel))
                                    : nlohmann::json(nullptr);
    wj["anchor"] = matchedWall ? nlohmann::json(matchedWall->anchor) : nlohmann::json(nullptr);
    wj["floorEvmDb"] = matchedWall
                           ? nlohmann::json(static_cast<double>(matchedWall->floor_evm_x10) / 10.0)
                           : nlohmann::json(nullptr);
    wj["haveEff"] = w.have_eff;
    wj["effUnknown"] = w.eff_unknown;
    wj["applied"] = w.applied;
    wj["applyReason"] = w.apply_reason;
    nlohmann::json ratesArr = nlohmann::json::array();
    for (int r = 0; r < 8; ++r) {
      nlohmann::json rj;
      rj["rate"] = r;
      const auto& cp = w.cap[r];
      const uint32_t combFlags = w.have_eff ? cp.flags : 0u;
      const bool hasWall =
          matchedWall != nullptr && matchedWall->walls[r] != mabur::rc::kWallUndetermined;
      rj["wall"] = hasWall ? nlohmann::json(matchedWall->walls[r]) : nlohmann::json(nullptr);
      rj["park"] = hasWall ? nlohmann::json(matchedWall->walls[r] - parkMarginSteps)
                           : nlohmann::json(nullptr);
      const bool effHidden =
          !w.have_eff || (cp.flags & (maburgs::kCalTxBound | maburgs::kCalLost)) != 0 || cp.eff <= 0.0;
      rj["eff"] = effHidden ? nlohmann::json(nullptr) : nlohmann::json(cp.eff);
      rj["spanMs"] = cp.span_ms;
      rj["flags"] = calFlagsArray(combFlags);
      ratesArr.push_back(std::move(rj));
    }
    wj["rates"] = std::move(ratesArr);
    resArr.push_back(std::move(wj));
  }
  j["results"] = std::move(resArr);
  return j.dump();
}

std::string formatOtaResultMessage(const std::string& result, const std::string& targetVersion) {
  if (result == "committed") {
    return targetVersion.empty() ? "Drone firmware updated" : ("Updated to " + targetVersion);
  }
  if (result == "rolled_back exited") return "Rolled back: the new build exited";
  if (result == "rolled_back no_link") return "Rolled back: the new build never linked";
  if (result == "rolled_back no_video") return "Rolled back: no video from the new build";
  if (result == "refused bad_hash") return "Refused: the file arrived damaged";
  if (result == "refused wrong_board") return "Refused: built for another board";
  if (result == "refused bad_config") return "Refused: the drone's config does not load";
  if (result == "refused busy") return "Refused: the drone is busy";
  if (result == "refused no_file") return "Refused: the file did not arrive";
  if (result.rfind("error ftp nak ", 0) == 0) {
    return "Transfer refused by the drone (" + result.substr(14) + ")";
  }
  if (result.rfind("error ", 0) == 0) {
    std::string m = result.substr(6);
    if (!m.empty()) {
      m[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(m[0])));
    }
    return m;
  }
  return result.empty() ? "The drone update stopped" : result;
}

std::string buildOtaStateJson(bool connected, const std::string& modeStr, bool linked,
                              bool versionMismatch, std::optional<uint8_t> droneRcVersion,
                              const std::optional<mabur::ota::Ident>& ident, bool identGaveUp,
                              const std::string& otaState, const std::string& otaPhase,
                              uint64_t sent, uint64_t total, int trialS, bool canCancel,
                              const std::string& targetVersion, const std::string& message) {
  nlohmann::json j;
  j["connected"] = connected;
  j["mode"] = modeStr;
  j["linked"] = linked;
  j["versionMismatch"] = versionMismatch;
  j["ourRcVersion"] = static_cast<int>(mabur::rc::RC_VERSION);
  j["droneRcVersion"] =
      droneRcVersion ? nlohmann::json(static_cast<int>(*droneRcVersion)) : nlohmann::json(nullptr);
  if (ident) {
    j["ident"] = {
        {"version", ident->version},
        {"board", ident->board},
        {"chip", ident->chip},
    };
  } else {
    j["ident"] = nullptr;
  }
  j["identGaveUp"] = identGaveUp;
  j["state"] = otaState;
  j["phase"] = otaPhase;
  j["sent"] = sent;
  j["total"] = total;
  j["trialS"] = trialS;
  j["canCancel"] = canCancel;
  j["targetVersion"] = targetVersion;
  j["message"] = message;
  return j.dump();
}

}  // namespace

QuestGsEngine::QuestGsEngine(Callbacks cb) : cb_(std::move(cb)) {}

QuestGsEngine::~QuestGsEngine() { stop(); }

void QuestGsEngine::start(StartOpts opts) {
  stop();
  stopRequested_.store(false, std::memory_order_release);
  recWish_.store(-1, std::memory_order_release);
  idrReq_.store(0, std::memory_order_release);
  displayHz_.store(opts.displayHz > 20.f ? opts.displayHz : 90.f, std::memory_order_relaxed);
  {
    std::lock_guard<std::mutex> lk(lrecMu_);
    lrecOn_ = false;
    lrecPath_.clear();
    lrecName_.clear();
    lrecSeq_ = 0;
  }
  {
    std::lock_guard<std::mutex> lk(paramMu_);
    paramRefresh_ = false;
    paramSets_.clear();
  }
  {
    std::lock_guard<std::mutex> lk(calMu_);
    calStartPending_ = false;
    calStartTokens_.clear();
    calAbortPending_ = false;
  }
  {
    std::lock_guard<std::mutex> lk(otaMu_);
    otaStartPending_ = false;
    otaCancelPending_ = false;
    otaIdentRefreshPending_ = false;
    otaFilePath_.clear();
    otaSha256Hex_.clear();
    otaTargetVersion_.clear();
  }
  {
    std::lock_guard<std::mutex> lk(metricsMu_);
    metrics_ = VideoMetricsSnapshot{};
    latWindow_.clear();
  }
  {
    std::lock_guard<std::mutex> lk(phaseMu_);
    pendingPhase_.clear();
  }
  haveDecodedFrames_.store(false, std::memory_order_release);
  thread_ = std::thread(&QuestGsEngine::run, this, std::move(opts));
}

void QuestGsEngine::stop() {
  stopRequested_.store(true, std::memory_order_release);
  if (thread_.joinable()) thread_.join();
}

void QuestGsEngine::setVtxRec(bool on) { recWish_.store(on ? 1 : 0, std::memory_order_release); }

void QuestGsEngine::setLocalRec(bool on, const std::string& fullPath, const std::string& fileName) {
  std::lock_guard<std::mutex> lk(lrecMu_);
  lrecOn_ = on;
  lrecPath_ = on ? fullPath : "";
  lrecName_ = on ? fileName : "";
  ++lrecSeq_;
}

void QuestGsEngine::requestIdr() { idrReq_.fetch_add(1, std::memory_order_acq_rel); }

void QuestGsEngine::setPhaseLock(bool enabled) {
  phaseLock_.store(enabled, std::memory_order_relaxed);
}

void QuestGsEngine::paramRefresh() {
  if (!running_.load(std::memory_order_acquire)) return;
  std::lock_guard<std::mutex> lk(paramMu_);
  paramRefresh_ = true;
}

void QuestGsEngine::paramSet(const std::string& id, const std::string& text) {
  if (!running_.load(std::memory_order_acquire)) return;
  std::lock_guard<std::mutex> lk(paramMu_);
  paramSets_.emplace_back(id, text);
}

void QuestGsEngine::calStart(const std::vector<std::string>& tokens) {
  if (!running_.load(std::memory_order_acquire)) return;
  std::lock_guard<std::mutex> lk(calMu_);
  calAbortPending_ = false;
  calStartTokens_ = tokens;
  calStartPending_ = true;
}

void QuestGsEngine::calAbort() {
  if (!running_.load(std::memory_order_acquire)) return;
  std::lock_guard<std::mutex> lk(calMu_);
  calStartPending_ = false;
  calAbortPending_ = true;
}

void QuestGsEngine::otaStart(const std::string& filePath, const std::string& sha256Hex,
                             const std::string& targetVersion) {
  LOGI("ota: otaStart(ver=%s, path=%s)", targetVersion.c_str(), filePath.c_str());
  if (!running_.load(std::memory_order_acquire)) {
    LOGE("ota: rejected otaStart because engine is not running");
    if (cb_.onOtaState) {
      cb_.onOtaState(buildOtaStateJson(false, "gs", false, false, std::nullopt, std::nullopt,
                                       false, "error", "error", 0, 0, 0, false, targetVersion,
                                       "Connect in Ground station mode first"));
    }
    return;
  }
  std::lock_guard<std::mutex> lk(otaMu_);
  otaCancelPending_ = false;
  otaFilePath_ = filePath;
  otaSha256Hex_ = sha256Hex;
  otaTargetVersion_ = targetVersion;
  otaStartPending_ = true;
}

void QuestGsEngine::otaCancel() {
  if (!running_.load(std::memory_order_acquire)) return;
  std::lock_guard<std::mutex> lk(otaMu_);
  otaStartPending_ = false;
  otaCancelPending_ = true;
}

void QuestGsEngine::otaRefreshIdent() {
  if (!running_.load(std::memory_order_acquire)) return;
  std::lock_guard<std::mutex> lk(otaMu_);
  otaIdentRefreshPending_ = true;
}

void QuestGsEngine::updateVideoMetrics(const VideoMetricsSnapshot& m) {
  const uint64_t t = nowUs();
  std::lock_guard<std::mutex> lk(metricsMu_);
  metrics_ = m;
  const double sampleMs = (m.capToGlassMs >= 0.0) ? m.capToGlassMs : m.decodeMs;
  if (sampleMs >= 0.0) {
    latWindow_.push_back({t, sampleMs});
  }
  while (!latWindow_.empty() && t - latWindow_.front().tsUs > 1'000'000ULL) {
    latWindow_.pop_front();
  }
}

void QuestGsEngine::onDecodedFrame(uint32_t ptsUs, double marginUs, double periodUs, uint64_t nowUs,
                                   bool discont) {
  haveDecodedFrames_.store(true, std::memory_order_release);
  std::lock_guard<std::mutex> lk(phaseMu_);
  if (pendingPhase_.size() >= 64) pendingPhase_.erase(pendingPhase_.begin());
  pendingPhase_.push_back({ptsUs, marginUs, periodUs, nowUs, discont});
}

void QuestGsEngine::run(StartOpts opts) {
  setpriority(PRIO_PROCESS, 0, -16);
  const std::string modeStr = (opts.mode == webgs::Mode::Gs) ? "gs" : "spotter";
  if (cb_.onSessionState) cb_.onSessionState("connecting", modeStr, opts.ch, opts.width);

  maburgs::Config cfg;
  try {
    std::string overlayPath;
    if (!opts.overlayToml.empty()) {
      const auto slash = opts.defaultConfigPath.find_last_of('/');
      const std::string dir =
          (slash == std::string::npos) ? std::string(".") : opts.defaultConfigPath.substr(0, slash);
      overlayPath = dir + "/maburgs.overlay.toml";
      std::ofstream ofs(overlayPath, std::ios::binary | std::ios::trunc);
      if (!ofs) {
        throw std::runtime_error("cannot write overlay config: " + overlayPath);
      }
      ofs.write(opts.overlayToml.data(), static_cast<std::streamsize>(opts.overlayToml.size()));
      ofs.close();
      if (!ofs) {
        throw std::runtime_error("failed writing overlay config: " + overlayPath);
      }
    }
    cfg = maburgs::load_config(opts.defaultConfigPath, nullptr, overlayPath);
  } catch (const std::exception& e) {
    LOGE("bad config: %s", e.what());
    if (cb_.onError) cb_.onError(std::string("bad config: ") + e.what());
    if (cb_.onSessionState) cb_.onSessionState("error", modeStr, opts.ch, opts.width);
    return;
  }

  if (auto e = webgs::channel_width_error(cfg, opts.mode, opts.ch, opts.width)) {
    LOGE("bad channel/width: %s", e->c_str());
    if (cb_.onError) cb_.onError(std::string("bad channel/width: ") + *e);
    if (cb_.onSessionState) cb_.onSessionState("error", modeStr, opts.ch, opts.width);
    return;
  }

  maburgs::BodyQueue q;
  std::vector<std::unique_ptr<maburgs::LinkCard>> cards;
  int nUsb = 0;

  if (opts.relayAddr.empty()) {
    maburgs::RadioFrontend::Cfg fc;
    fc.ids = kCards;
    fc.usb_fd = opts.usbFd;
    fc.channel = static_cast<uint8_t>(opts.ch);
    fc.width_mhz = static_cast<uint8_t>(opts.width);
    fc.card_id = 0;
    fc.usb_late_gauge = true;
    auto fe = std::make_unique<maburgs::RadioFrontend>(fc, q);
    if (!fe->open_and_start()) {
      const std::string& e = fe->open_error();
      const std::string msg = (e == "no device") ? "no RTL card" : e;
      LOGE("RadioFrontend failed: %s", msg.c_str());
      if (cb_.onError) cb_.onError(msg);
      if (cb_.onSessionState) cb_.onSessionState("error", modeStr, opts.ch, opts.width);
      return;
    }
    cards.push_back(std::move(fe));
    nUsb = 1;
  } else {
    maburgs::RemoteCard::Cfg rcfg;
    rcfg.addr = opts.relayAddr;
    rcfg.channel = static_cast<uint8_t>(opts.ch);
    rcfg.width_mhz = static_cast<uint8_t>(opts.width);
    rcfg.card_id = 0;
    rcfg.restart_when_refused = false;
    auto open = [](const std::string& a, std::string& err) {
      return maburgs::open_udp_transport(a, err);
    };
    auto card = std::make_unique<maburgs::RemoteCard>(rcfg, q, open, [] { return nowUs() / 1000; });
    if (!card->open_and_start()) {
      if (cb_.onError) cb_.onError("relay unreachable");
      if (cb_.onSessionState) cb_.onSessionState("error", modeStr, opts.ch, opts.width);
      return;
    }
    for (;;) {
      if (stopRequested_.load(std::memory_order_acquire)) {
        card->stop();
        if (cb_.onSessionState) cb_.onSessionState("idle", modeStr, opts.ch, opts.width);
        return;
      }
      card->tick(nowUs() / 1000);
      const auto h = card->health();
      if (h == maburgs::RemoteCard::Health::Owned) break;
      const char* err = nullptr;
      switch (h) {
        case maburgs::RemoteCard::Health::Lost: err = "relay unreachable"; break;
        case maburgs::RemoteCard::Health::Refused: err = "relay owned by another client"; break;
        case maburgs::RemoteCard::Health::TuneFailed: err = "relay cannot tune"; break;
        case maburgs::RemoteCard::Health::Taken: err = "relay taken by another client"; break;
        default: break;
      }
      if (err) {
        card->stop();
        if (cb_.onError) cb_.onError(err);
        if (cb_.onSessionState) cb_.onSessionState("error", modeStr, opts.ch, opts.width);
        return;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    cards.push_back(std::move(card));
  }

  AsyncDvr dvr;
  std::string lrecName;
  bool lrecArmed = false;
  int lrecErr = 0;
  uint32_t lrecSeqSeen = 0;
  uint64_t lrecStartUs = 0;
  uint64_t vtxRecStartUs = 0;

  auto sealLocalRec = [&]() {
    lrecStartUs = 0;
    if (!lrecArmed) return;
    std::string closedName;
    uint64_t bytes = 0;
    int err = 0;
    dvr.stop(closedName, bytes, err);
    if (closedName.empty()) closedName = lrecName;
    lrecArmed = false;
    lrecErr = err;
    if (cb_.onRecClosed) cb_.onRecClosed(closedName, bytes, err);
  };

  webgs::WebPhase phase;
  uint64_t nextPhaseTickUs = nowUs();
  double lastReportedSrcHz = 0.0;
  const int vencModeIdx = mabur::cfgparam::find("VENC_MODE");
  int vencModeFps = 0;
  bool lastArmed = false;
  bool seenArmKnown = false;

  std::optional<maburgs::CalLog> calLog;
  std::string calLogPath;
  if (opts.mode == webgs::Mode::Gs && !opts.calLogDir.empty()) {
    ::mkdir(opts.calLogDir.c_str(), 0755);
    const bool calNewFile = maburgs::cal_log_prepare(opts.calLogDir);
    calLog.emplace(opts.calLogDir);
    if (calLog->ok()) {
      if (calNewFile) calLog->header();
      calLogPath = opts.calLogDir + "/cal.log";
    }
  }
  std::unique_ptr<maburgs::CalNarrator> calNarrator;
  std::vector<std::string> calLogs;
  std::string calLastError;
  bool calEmittedOnce = false;
  maburgs::CalSession::State calPrevState = maburgs::CalSession::State::Idle;
  bool calPrevLinked = false;
  int calPrevCapable = -2;
  uint8_t calPrevWidth = 0;
  size_t calPrevSweepIdx = 0;
  uint32_t calPrevCellIdx = 0;
  uint32_t calPrevMismatch = 0;
  size_t calPrevLogCount = 0;
  std::string calPrevErr;
  uint64_t calLastEmitUs = 0;
  std::vector<mabur::cal::SweepSpec> calDefaultsFallback =
      maburgs::default_sweeps(static_cast<uint8_t>(opts.width), cfg.link.ladder_cfg);

  maburgs::DroneIdent droneIdent;
  bool identRetryActive = false;
  std::unique_ptr<maburgs::UpdateClient> updateClient;
  maburgs::UpdateClient* updateClientPtr = nullptr;
  std::string otaState = "idle";
  std::string otaPhase = "idle";
  std::string otaTarget;
  std::string otaMessage;
  bool otaEmittedOnce = false;
  bool otaPrevLinked = false;
  bool otaPrevMismatch = false;
  int otaPrevDroneVer = -1;
  std::string otaPrevIdentStr;
  bool otaPrevIdentGaveUp = false;
  std::string otaPrevState = "idle";
  std::string otaPrevPhase = "idle";
  int otaPrevTrialS = -1;
  bool otaPrevCanCancel = false;
  std::string otaPrevMsg;
  uint64_t otaLastSendEmitUs = 0;
  uint64_t otaPrevSent = 0;

  std::vector<maburgs::LinkCard*> ptrs;
  for (auto& c : cards) ptrs.push_back(c.get());

  int appliedRec = -1;
  uint32_t appliedIdr = 0;
  uint64_t bodies = 0;
  uint64_t ausComplete = 0;
  uint64_t ausTruncated = 0;
  uint64_t ausTruncatedBase = 0;
  uint64_t ausSalvaged = 0;
  uint64_t osdSnaps = 0;
  std::optional<uint16_t> tlmSeen;
  uint64_t droneNackRx = 0, droneRetxSyms = 0, droneRetxRefused = 0;

  webgs::OsdScreen osd([&](int rows, int cols, const uint16_t* cells) {
    if (cb_.onOsd) cb_.onOsd(rows, cols, cells);
  });

  auto handleAu = [&](webgs::Au&& a) {
    dvr.feed(a.data.data(), a.data.size(), a.pts_us, a.complete);
    if (opts.mode == webgs::Mode::Gs && a.complete && a.sid == 0 &&
        !haveDecodedFrames_.load(std::memory_order_acquire)) {
      if ((a.flags & 0x02) != 0) phase.on_discontinuity(nowUs());
      const float hz = displayHz_.load(std::memory_order_relaxed);
      const double periodUs = 1'000'000.0 / (hz > 20.f ? hz : 90.f);
      phase.on_frame(a.pts_us, std::numeric_limits<double>::quiet_NaN(), periodUs, nowUs());
    }
    if (cb_.onAu) cb_.onAu(std::move(a));
  };

  std::unique_ptr<maburgs::GsCore> core;
  maburgs::GsCore* corePtr = nullptr;
  maburgs::GsHost gsHost;
  maburgs::GsLogs gsLogs;
  webgs::Au curAu;
  std::random_device calRd;

  std::unique_ptr<webgs::Spotter> spotter;

  if (opts.mode == webgs::Mode::Gs) {
    calNarrator = std::make_unique<maburgs::CalNarrator>(calLogPath);
    gsLogs.cal = (calLog && calLog->ok()) ? &*calLog : nullptr;

    gsHost.video.begin_frame = [&](const mabur::framewire::FrameHdr& h, uint8_t sid, uint8_t) {
      curAu = webgs::Au{};
      curAu.pts_us = h.pts_us;
      curAu.sid = sid;
      curAu.flags = h.flags;
    };
    gsHost.video.frame_data = [&](const uint8_t* p, size_t n) {
      curAu.data.insert(curAu.data.end(), p, p + n);
    };
    gsHost.video.frame_tail = [&](const uint8_t* p, size_t n) {
      curAu.data.insert(curAu.data.end(), p, p + n);
    };
    gsHost.video.end_frame = [&](bool complete, const maburgs::AuLatMeta& lat) {
      curAu.complete = complete;
      curAu.salvaged = !complete && lat.slice.salvaged;
      if (curAu.salvaged) ++ausSalvaged;
      curAu.t_first_us = lat.t_first_us;
      curAu.t_complete_us = nowUs();
      if (corePtr && corePtr->rtt().has_offset()) {
        curAu.cap_to_complete_us =
            webgs::cap_to_complete_us(curAu.pts_us, curAu.t_complete_us,
                                      corePtr->rtt().pts_off_us());
      }
      ++(complete ? ausComplete : ausTruncated);
      if (!complete && curAu.sid == 0) ++ausTruncatedBase;
      handleAu(std::move(curAu));
      curAu = webgs::Au{};
    };
    gsHost.drone_restarted = [](uint16_t, uint16_t) {};
    gsHost.log = [](const std::string& l) {
      if (l.rfind("stats:", 0) != 0) LOGI("%s", l.c_str());
    };
    gsHost.mav_to_peer = [&](const uint8_t* b, size_t n) {
      droneIdent.on_packet(b, n);
      if (updateClientPtr) updateClientPtr->on_packet(b, n, nowUs() / 1000);
    };
    gsHost.msp_out = [&](const uint8_t* b, size_t n) {
      ++osdSnaps;
      osd.feed(b, n, nowUs() / 1000);
    };
    gsHost.poll_cal = [&]() {
      if (!corePtr) return;
      bool doStart = false, doAbort = false;
      std::vector<std::string> startTokens;
      {
        std::lock_guard<std::mutex> lk(calMu_);
        doAbort = calAbortPending_;
        calAbortPending_ = false;
        doStart = calStartPending_;
        calStartPending_ = false;
        if (doStart) startTokens.swap(calStartTokens_);
      }
      auto& cal = corePtr->calibration();
      if (doAbort) {
        cal.abort("operator abort");
        calLastError.clear();
      }
      if (doStart) {
        calLastError.clear();
        if (updateClient != nullptr) {
          calLastError = "Cannot calibrate while drone update is running";
        }
        const uint8_t calWidth = corePtr->calibration_width();
        std::vector<mabur::cal::SweepSpec> sweeps;
        if (calLastError.empty()) {
          if (startTokens.empty()) {
            sweeps = corePtr->calibration_defaults();
          } else {
            for (const auto& tok : startTokens) {
              mabur::cal::SweepSpec spec;
              if (!parseCalToken(tok, &spec)) {
                calLastError = "bad sweep token: " + tok;
                break;
              }
              if (spec.bw == 40 && calWidth != 40) {
                calLastError = "refused: effective width is " + std::to_string(calWidth) + " MHz";
                break;
              }
              sweeps.push_back(spec);
            }
          }
        }
        if (calLastError.empty()) {
          std::string err;
          if (!cal.start(calRd(), std::move(sweeps), nowUs() / 1000, &err)) {
            calLastError = err;
          }
        }
      }
    };
    gsHost.poll_mav = [&]() {
      if (!corePtr) return;
      const uint64_t nowMs = nowUs() / 1000;
      const auto& vrx = corePtr->vrx_controller();
      const bool mavLinked = vrx.link_state() == maburgs::VrxState::SESSION;
      const bool versionMismatch = vrx.version_mismatch();
      const mabur::rc::TagCtx mavCtx =
          mavLinked ? vrx.session_ctx()
                    : versionMismatch ? vrx.update_ctx() : mabur::rc::TagCtx{};

      bool doRefreshIdent = false, doOtaCancel = false, doOtaStart = false;
      std::string startFilePath, startShaHex, startTargetVer;
      {
        std::lock_guard<std::mutex> lk(otaMu_);
        doRefreshIdent = otaIdentRefreshPending_;
        otaIdentRefreshPending_ = false;
        doOtaCancel = otaCancelPending_;
        otaCancelPending_ = false;
        doOtaStart = otaStartPending_;
        otaStartPending_ = false;
        if (doOtaStart) {
          startFilePath = std::move(otaFilePath_);
          startShaHex = std::move(otaSha256Hex_);
          startTargetVer = std::move(otaTargetVersion_);
          otaFilePath_.clear();
          otaSha256Hex_.clear();
          otaTargetVersion_.clear();
        }
      }

      if (doRefreshIdent) {
        droneIdent = maburgs::DroneIdent{};
        identRetryActive = true;
      }
      if (auto pkt = droneIdent.tick(mavCtx.vtx_nonce, nowMs)) {
        if (identRetryActive) {
          corePtr->mavlink_tunnel().push_outbound(pkt->data(), pkt->size());
        }
      }
      if (identRetryActive &&
          (droneIdent.ident().has_value() || droneIdent.gave_up() || mavCtx.vtx_nonce == 0)) {
        identRetryActive = false;
      }

      if (doOtaCancel && updateClient) {
        const auto p = updateClient->progress().phase;
        if (p == maburgs::UpdateProgress::Phase::kOpen ||
            p == maburgs::UpdateProgress::Phase::kSend) {
          updateClientPtr = nullptr;
          updateClient.reset();
          otaState = "cancelled";
          otaPhase = "idle";
          otaMessage = "Cancelled";
        }
      }

      if (doOtaStart) {
        const auto& cal = corePtr->calibration();
        if (updateClient != nullptr) {
          otaState = "error";
          otaPhase = "error";
          otaMessage = "A drone update is already running";
          LOGE("ota: start rejected (%s)", otaMessage.c_str());
        } else if (cal.running() || cal.state() == maburgs::CalSession::State::Picking) {
          otaState = "error";
          otaPhase = "error";
          otaMessage = "Cannot update while calibration is running";
          LOGE("ota: start rejected (%s)", otaMessage.c_str());
        } else if (!mavLinked && !versionMismatch) {
          otaState = "error";
          otaPhase = "error";
          otaMessage = "No drone link or update lane available";
          LOGE("ota: start rejected (%s)", otaMessage.c_str());
        } else {
          std::ifstream ifs(startFilePath, std::ios::binary);
          std::vector<uint8_t> img((std::istreambuf_iterator<char>(ifs)),
                                   std::istreambuf_iterator<char>());
          const auto wantSha = mabur::sha256_from_hex(startShaHex.c_str());
          if (!ifs.is_open() || img.empty() || !wantSha) {
            otaState = "error";
            otaPhase = "error";
            otaMessage =
                img.empty() ? "Firmware image missing or empty" : "Invalid SHA-256 checksum";
            LOGE("ota: start rejected (%s)", otaMessage.c_str());
          } else {
            mabur::Sha256Ctx shaCtx;
            shaCtx.update(img.data(), img.size());
            const mabur::Sha256 haveSha = shaCtx.final();
            if (haveSha != *wantSha) {
              otaState = "error";
              otaPhase = "error";
              otaMessage = "Firmware image checksum mismatch";
              LOGE("ota: start rejected (%s)", otaMessage.c_str());
            } else {
              updateClient = std::make_unique<maburgs::UpdateClient>(std::move(img), haveSha);
              updateClientPtr = updateClient.get();
              otaState = "running";
              otaPhase = "open";
              otaTarget = startTargetVer;
              otaMessage.clear();
              LOGI("ota: starting drone update (%s, %llu bytes)",
                   otaTarget.empty() ? "local" : otaTarget.c_str(),
                   static_cast<unsigned long long>(updateClient->progress().total));
            }
          }
        }
      }

      if (updateClient) {
        for (const auto& p : updateClient->tick(nowMs)) {
          corePtr->mavlink_tunnel().push_outbound(p.data(), p.size());
        }
        const auto& pr = updateClient->progress();
        switch (pr.phase) {
          case maburgs::UpdateProgress::Phase::kOpen: otaPhase = "open"; break;
          case maburgs::UpdateProgress::Phase::kSend: otaPhase = "send"; break;
          case maburgs::UpdateProgress::Phase::kStart:
            otaPhase = pr.installing ? "install" : "start";
            break;
          case maburgs::UpdateProgress::Phase::kTrial:
            otaPhase = pr.installing ? "install" : "trial";
            break;
          case maburgs::UpdateProgress::Phase::kDone: otaPhase = "done"; break;
        }
        if (otaPhase != otaPrevPhase) {
          LOGI("ota: phase=%s sent=%llu/%llu trial_s=%d", otaPhase.c_str(),
               static_cast<unsigned long long>(pr.sent),
               static_cast<unsigned long long>(pr.total), pr.trial_s);
        }
        if (updateClient->done()) {
          const bool ok = (pr.result == "committed");
          otaState = ok ? "done" : "error";
          otaPhase = ok ? "done" : "error";
          otaMessage = formatOtaResultMessage(pr.result, otaTarget);
          LOGI("ota: finished result=%s msg=%s", pr.result.c_str(), otaMessage.c_str());
          updateClientPtr = nullptr;
          updateClient.reset();
          droneIdent = maburgs::DroneIdent{};
          identRetryActive = true;
        }
      }
    };
    gsHost.poll_ctl = [&](uint64_t nowMs) {
      if (!corePtr) return;
      if (const int rw = recWish_.load(std::memory_order_acquire); rw != appliedRec && rw >= 0) {
        corePtr->set_rec_wish(
            static_cast<uint8_t>(mabur::rc::kRecKnown | (rw == 1 ? mabur::rc::kRecOn : 0)));
        appliedRec = rw;
      }
      if (const uint32_t ir = idrReq_.load(std::memory_order_acquire); ir != appliedIdr) {
        appliedIdr = ir;
        corePtr->player_refresh("decoder", nowMs);
      }
      bool refresh = false;
      std::vector<std::pair<std::string, std::string>> sets;
      {
        std::lock_guard<std::mutex> lk(paramMu_);
        refresh = paramRefresh_;
        paramRefresh_ = false;
        sets.swap(paramSets_);
      }
      for (const auto& kv : sets) {
        (void)corePtr->extra_verb("vtx", "set " + kv.first + " " + kv.second);
      }
      if (refresh) corePtr->param_refresh(nowMs);
    };
    gsHost.counters = [&]() {
      maburgs::HostCounters hc;
      hc.q_drop = q.dropped();
      return hc;
    };
    gsHost.now_us = []() { return nowUs(); };
    gsHost.now_ms = []() { return nowUs() / 1000; };
    gsHost.sleep_ms = [](int ms) {
      if (ms > 0) std::this_thread::sleep_for(std::chrono::milliseconds(ms));
    };
    gsHost.random_u32 = [&]() { return static_cast<uint32_t>(calRd()); };
    gsHost.store_channel = [&](uint8_t ch) {
      if (cb_.onChannel) cb_.onChannel(static_cast<int>(ch));
      return true;
    };

    maburgs::GsOpts gsOpts;
    gsOpts.threaded = true;
    gsOpts.store_name = "Android store";
    gsOpts.cal_log_path = calLogPath.empty() ? "none" : calLogPath;
    core = std::make_unique<maburgs::GsCore>(cfg, static_cast<uint8_t>(opts.ch), nUsb, ptrs,
                                             gsHost, gsLogs, gsOpts);
    corePtr = core.get();
    if (cfg.msp.enable) core->msp_start(cfg.msp);
  } else {
    webgs::Io spIo;
    spIo.on_au = handleAu;
    spIo.on_osd = [&](int rows, int cols, const uint16_t* cells) {
      if (cb_.onOsd) cb_.onOsd(rows, cols, cells);
    };
    spIo.on_log = [](const std::string& l) { LOGI("%s", l.c_str()); };
    spIo.on_channel_store = [&](uint8_t ch) {
      if (cb_.onChannel) cb_.onChannel(static_cast<int>(ch));
    };
    spotter = std::make_unique<webgs::Spotter>(cfg, static_cast<uint8_t>(opts.ch), opts.width,
                                               ptrs, std::move(spIo), webgs::Spotter::Opts{});
    if (cb_.onCalState) {
      cb_.onCalState(buildCalStateJson(true, modeStr, false, std::nullopt,
                                       static_cast<uint8_t>(opts.width), calDefaultsFallback,
                                       nullptr, nowUs() / 1000, "", "", calLogs, 1.0));
    }
    if (cb_.onOtaState) {
      cb_.onOtaState(buildOtaStateJson(true, modeStr, false, false, std::nullopt, std::nullopt,
                                       false, "idle", "idle", 0, 0, 0, false, "", ""));
    }
  }

  running_.store(true, std::memory_order_release);
  if (cb_.onSessionState) cb_.onSessionState("live", modeStr, opts.ch, opts.width);

  uint32_t paramSeqSeen = core ? core->parameters().client().seq() : 0;
  if (cb_.onParams) {
    cb_.onParams(webgs::params_json(core ? &core->parameters().client() : nullptr, nowUs() / 1000));
  }

  webgs::Stats lastStats;
  lastStats.mode = opts.mode;
  lastStats.key_fp = mabur::key_fingerprint(cfg.link.key);
  lastStats.channel = opts.ch;
  lastStats.bw = opts.width;

  bool relayOwned = false;
  std::vector<mabur::node::RxBody> batch;
  uint64_t nextStatUs = nowUs() + 1'000'000;
  uint64_t nextHudUs = nowUs();
  auto lastDvrState = mabur::RawDvr::State::Off;
  bool errorExit = false;

  while (!stopRequested_.load(std::memory_order_acquire)) {
    {
      bool on = false, changed = false;
      std::string path, name;
      {
        std::lock_guard<std::mutex> lk(lrecMu_);
        if (lrecSeq_ != lrecSeqSeen) {
          lrecSeqSeen = lrecSeq_;
          on = lrecOn_;
          path = lrecPath_;
          name = lrecName_;
          changed = true;
        }
      }
      if (changed) {
        sealLocalRec();
        if (on && !path.empty()) {
          lrecName = name;
          lrecErr = 0;
          dvr.start(path, name, [&](const std::string& rolledName, uint64_t bytes) {
            if (cb_.onRecClosed) cb_.onRecClosed(rolledName, bytes, 0);
          });
          idrReq_.fetch_add(1, std::memory_order_acq_rel);
          lrecArmed = true;
        }
        nextStatUs = nowUs();
        nextHudUs = nextStatUs;
      }
    }

    const uint64_t passUs = nowUs();
    if (core) {
      for (auto* c : ptrs) c->tick(passUs / 1000);
      core->begin_pass(passUs / 1000);
    } else {
      spotter->begin_pass(passUs);
    }

    batch.clear();
    q.drain(batch, 5);
    const uint64_t drainUs = nowUs();
    if (core) {
      for (const auto& m : batch) {
        ++bodies;
        core->on_rx(m, drainUs);
      }
    } else {
      for (const auto& m : batch) spotter->on_rx(m, drainUs);
    }

    const uint64_t tNow = nowUs();
    const uint64_t nowMs = tNow / 1000;
    if (core) {
      core->tick(nowMs, false);
      osd.tick(nowMs);
      if (const auto& t = core->telem(); t && (!tlmSeen || *tlmSeen != t->tlm_seq)) {
        tlmSeen = t->tlm_seq;
        droneNackRx += t->nack_rx;
        droneRetxSyms += t->retx_syms;
        droneRetxRefused += t->retx_refused;
      }

      // Calibration observer (GsCore owns CalSession + AutoWalls).
      const auto& vrx = core->vrx_controller();
      const auto& cal = core->calibration();
      const bool mavLinked = vrx.link_state() == maburgs::VrxState::SESSION;
      const std::optional<bool> calCapable =
          (mavLinked && !vrx.peer_caps_known())
              ? std::nullopt
              : std::optional<bool>(mavLinked &&
                                    (vrx.peer_caps() & mabur::rc::CAP_CALIBRATE) != 0);
      const maburgs::CalSnapshot calSnap = cal.snapshot();
      for (const std::string& line : calNarrator->observe(calSnap, cal.sweeps())) {
        LOGI("cal: %s", line.c_str());
        calLogs.push_back(line);
        if (calLogs.size() > 30) calLogs.erase(calLogs.begin());
      }
      if (calLog && calSnap.state != calPrevState &&
          (calSnap.state == maburgs::CalSession::State::Done ||
           calSnap.state == maburgs::CalSession::State::Failed)) {
        calLog->flush();
      }
      const uint8_t calWidth = core->calibration_width();
      const int capCode = !calCapable ? -1 : (*calCapable ? 1 : 0);
      const bool calActive = calSnap.state == maburgs::CalSession::State::Picking ||
                             maburgs::CalSession::is_running(calSnap.state);
      const bool calMajorChanged = !calEmittedOnce || calSnap.state != calPrevState ||
                                   mavLinked != calPrevLinked || capCode != calPrevCapable ||
                                   calWidth != calPrevWidth || calSnap.sweep_i != calPrevSweepIdx ||
                                   calLogs.size() != calPrevLogCount || calLastError != calPrevErr;
      const bool calProgressDue = calActive &&
                                  (calSnap.cell_i != calPrevCellIdx ||
                                   calSnap.stamp_mismatch != calPrevMismatch) &&
                                  (tNow - calLastEmitUs >= 200'000);
      if (calMajorChanged || calProgressDue) {
        calEmittedOnce = true;
        calPrevState = calSnap.state;
        calPrevLinked = mavLinked;
        calPrevCapable = capCode;
        calPrevWidth = calWidth;
        calPrevSweepIdx = calSnap.sweep_i;
        calPrevCellIdx = calSnap.cell_i;
        calPrevMismatch = calSnap.stamp_mismatch;
        calPrevLogCount = calLogs.size();
        calPrevErr = calLastError;
        calLastEmitUs = tNow;
        if (cb_.onCalState) {
          cb_.onCalState(buildCalStateJson(true, modeStr, mavLinked, calCapable, calWidth,
                                           core->calibration_defaults(), &cal, nowMs, calLastError,
                                           calLogPath, calLogs, cal.margin_db()));
        }
      }

      // OTA state emitter.
      const bool versionMismatch = vrx.version_mismatch();
      const auto droneRcVer = vrx.drone_rc_version();
      uint64_t otaSent = 0, otaTotal = 0;
      int otaTrialS = 0;
      bool otaCanCancel = false;
      if (updateClient) {
        const auto& pr = updateClient->progress();
        otaSent = pr.sent;
        otaTotal = pr.total;
        otaTrialS = pr.trial_s;
        otaCanCancel = (pr.phase == maburgs::UpdateProgress::Phase::kOpen ||
                        pr.phase == maburgs::UpdateProgress::Phase::kSend);
      }
      const int droneVerInt = droneRcVer ? static_cast<int>(*droneRcVer) : -1;
      const auto& curIdent = droneIdent.ident();
      const std::string identStr =
          curIdent ? (curIdent->version + "|" + curIdent->board + "|" + curIdent->chip)
                   : std::string();
      const bool identGaveUpNow = droneIdent.gave_up();
      const bool otaSendProgressDue =
          (otaPhase == "send" &&
           ((otaTotal > 0 && otaSent == otaTotal && otaSent != otaPrevSent) ||
            (otaSent != otaPrevSent && tNow - otaLastSendEmitUs >= 200'000)));
      const bool otaChanged =
          !otaEmittedOnce || mavLinked != otaPrevLinked || versionMismatch != otaPrevMismatch ||
          droneVerInt != otaPrevDroneVer || identStr != otaPrevIdentStr ||
          identGaveUpNow != otaPrevIdentGaveUp || otaState != otaPrevState ||
          otaPhase != otaPrevPhase || otaTrialS != otaPrevTrialS ||
          otaCanCancel != otaPrevCanCancel || otaMessage != otaPrevMsg;
      if (otaChanged || otaSendProgressDue) {
        otaEmittedOnce = true;
        otaPrevLinked = mavLinked;
        otaPrevMismatch = versionMismatch;
        otaPrevDroneVer = droneVerInt;
        otaPrevIdentStr = identStr;
        otaPrevIdentGaveUp = identGaveUpNow;
        otaPrevState = otaState;
        otaPrevPhase = otaPhase;
        otaPrevTrialS = otaTrialS;
        otaPrevCanCancel = otaCanCancel;
        otaPrevMsg = otaMessage;
        otaPrevSent = otaSent;
        otaLastSendEmitUs = tNow;
        if (cb_.onOtaState) {
          cb_.onOtaState(buildOtaStateJson(true, modeStr, mavLinked, versionMismatch, droneRcVer,
                                           curIdent, identGaveUpNow, otaState, otaPhase, otaSent,
                                           otaTotal, otaTrialS, otaCanCancel, otaTarget,
                                           otaMessage));
        }
      }

      // Parameters observer.
      const auto& pc = core->parameters().client();
      const uint32_t sq = pc.seq();
      if (sq != paramSeqSeen) {
        paramSeqSeen = sq;
        if (cb_.onParams) cb_.onParams(webgs::params_json(&pc, nowMs));
        const auto& pst = pc.state();
        if (!pst.linked) {
          vencModeFps = 0;
        } else if (vencModeIdx >= 0) {
          const auto& rs = pst.rows[static_cast<size_t>(vencModeIdx)];
          if (rs.have_value) {
            int fps = 0, w = 0, h = 0;
            bool binning = false;
            const std::string text = mabur::paramval::format_text(rs.value);
            if (mabur::cfgparam::parse_mode_text(text, &fps, &w, &h, &binning) && fps > 20) {
              vencModeFps = fps;
              if (cb_.onSourceHz &&
                  std::abs(static_cast<double>(fps) - lastReportedSrcHz) > 0.5) {
                lastReportedSrcHz = static_cast<double>(fps);
                cb_.onSourceHz(static_cast<float>(fps));
              }
            }
          }
        }
      }
    } else {
      spotter->tick(tNow);
    }

    if (opts.mode == webgs::Mode::Gs) {
      std::vector<PhaseSample> samples;
      {
        std::lock_guard<std::mutex> lk(phaseMu_);
        samples.swap(pendingPhase_);
      }
      for (const auto& s : samples) {
        if (s.discont) phase.on_discontinuity(s.nowUs);
        phase.on_frame(s.ptsUs, s.marginUs, s.periodUs, s.nowUs);
      }
    }

    if (tNow >= nextPhaseTickUs) {
      nextPhaseTickUs = tNow + 50'000;
      std::optional<bool> droneLp;
      std::optional<bool> droneArmed;
      if (core) {
        if (const auto& t = core->telem()) {
          constexpr uint64_t kDroneTelemStaleMs = 3000;
          if (nowMs >= core->telem_rx_ms() && nowMs - core->telem_rx_ms() <= kDroneTelemStaleMs) {
            droneLp = (t->flags & 0x80) != 0;
            if ((t->flags & mabur::rc::kTelemArmKnown) != 0)
              droneArmed = (t->flags & mabur::rc::kTelemArmed) != 0;
          }
        }
        const auto lp = !droneLp.has_value()
                            ? maburplay::RateMatch::LowPower::kUnknown
                            : (*droneLp ? maburplay::RateMatch::LowPower::kYes
                                        : maburplay::RateMatch::LowPower::kNo);
        const int16_t off = phase.tick(tNow, displayHz_.load(std::memory_order_relaxed), lp,
                                       phaseLock_.load(std::memory_order_relaxed));
        core->set_snr_off(off);
        if (cb_.onSourceHz && vencModeFps == 0 && !droneLp.value_or(false) &&
            phase.src_hz() > 20.0 && std::abs(phase.src_hz() - lastReportedSrcHz) > 1.0) {
          lastReportedSrcHz = phase.src_hz();
          cb_.onSourceHz(static_cast<float>(lastReportedSrcHz));
        }
      } else {
        const webgs::Stats spSt = spotter->stats();
        droneArmed = spSt.drone_armed;
      }
      if (droneArmed.has_value()) {
        const bool armedNow = *droneArmed;
        if (!seenArmKnown || armedNow != lastArmed) {
          nextStatUs = tNow;
          seenArmKnown = true;
        }
        if (armedNow != lastArmed) {
          lastArmed = armedNow;
          LOGI("arm: drone %s (telem)", lastArmed ? "ARMED" : "DISARMED");
          if (cb_.onDroneArmed) cb_.onDroneArmed(lastArmed);
        }
      }
    }

    if (lrecArmed && dvr.state() == mabur::RawDvr::State::Error) {
      sealLocalRec();
      nextStatUs = tNow;
      nextHudUs = tNow;
    }
    if (dvr.state() != lastDvrState) {
      lastDvrState = dvr.state();
      nextStatUs = tNow;
      nextHudUs = tNow;
    }

    const char* lost = nullptr;
    if (auto* rcard = dynamic_cast<maburgs::RemoteCard*>(cards[0].get())) {
      const auto h = rcard->health();
      if (h == maburgs::RemoteCard::Health::Owned) relayOwned = true;
      if (relayOwned) {
        switch (h) {
          case maburgs::RemoteCard::Health::Lost: lost = "relay lost"; break;
          case maburgs::RemoteCard::Health::Taken:
          case maburgs::RemoteCard::Health::Refused: lost = "relay taken by another client"; break;
          default: break;
        }
      }
    } else if (!cards[0]->alive()) {
      lost = "card lost";
    }
    if (lost && batch.empty()) {
      if (cb_.onError) cb_.onError(lost);
      errorExit = true;
      break;
    }

    const bool dueHud = tNow >= nextHudUs;
    const bool dueStat = tNow >= nextStatUs;
    if (!dueHud && !dueStat) continue;

    if (dueStat) {
      nextStatUs = tNow + 1'000'000;
      if (core) {
        maburgs::StatsInput sin;
        core->fill_stats(sin, nowMs);
        lastStats = webgs::Stats{};
        lastStats.mode = webgs::Mode::Gs;
        lastStats.session = sin.in_session;
        lastStats.key_mismatch = sin.key_mismatch;
        lastStats.version_mismatch = sin.version_mismatch;
        lastStats.drone_rc_version = sin.drone_rc_version;
        lastStats.key_fp = sin.key_fp;
        lastStats.channel = sin.channel;
        lastStats.mcs = sin.op.mcs;
        lastStats.bw = sin.op.bw;
        lastStats.pre_fec_loss = sin.pre_fec_loss;
        lastStats.residual = sin.residual_loss;
        lastStats.uplink_pct = sin.uplink.pct;
        lastStats.uplink = maburgs::to_string(sin.uplink.state);
        lastStats.probe_state = sin.probe.state;
        lastStats.chan = webgs::ChanStats{sin.scan_state, sin.scan_rounds, sin.scan_pick, sin.hop};
        if (sin.nack.enabled) {
          webgs::NackStatsOut n;
          n.cum = sin.nack.cum;
          n.settle_ms = sin.nack.settle_ms;
          auto& w = sin.nack.win;
          if (sin.nack.interval_s > 0) n.fill_pps = static_cast<double>(w.filled) / sin.nack.interval_s;
          n.late_ms_max = w.late_ms_max;
          std::sort(w.fill_ms.begin(), w.fill_ms.end());
          auto pct = [&w](double p) -> std::optional<uint32_t> {
            if (w.fill_ms.empty()) return std::nullopt;
            const double rank = std::ceil(p * static_cast<double>(w.fill_ms.size()));
            const size_t i = rank < 1.0 ? 0 : static_cast<size_t>(rank) - 1;
            return w.fill_ms[std::min(w.fill_ms.size() - 1, i)];
          };
          n.fill_p50_ms = pct(0.5);
          n.fill_p90_ms = pct(0.9);
          if (!w.fill_ms.empty()) n.fill_max_ms = w.fill_ms.back();
          n.sent = core->tx_counts().nack;
          n.drone_rx = droneNackRx;
          n.drone_retx_syms = droneRetxSyms;
          n.drone_retx_refused = droneRetxRefused;
          lastStats.nack = n;
        }
        lastStats.peer_acked = core->vrx_controller().peer_acked();
        lastStats.rung = core->vrx_controller().ctl().rung();
        lastStats.snr_db = core->link_health().rf_snr_db;
        lastStats.rssi_dbm = core->link_health().rf_rssi_dbm;
        const auto& rtt = core->rtt();
        if (rtt.has_rtt()) {
          lastStats.rtt_ms = rtt.rtt_ms();
          lastStats.rtt_min_ms = rtt.rtt_min_ms();
        }
        if (rtt.has_offset()) lastStats.pts_off_us = rtt.pts_off_us();
        const auto tx = core->tx_counts();
        lastStats.sends = tx.sends;
        lastStats.rcf_sent = tx.rcf;
        if (const auto& t = core->telem()) {
          lastStats.drone_rcf_rx = t->rcf_rx;
          lastStats.drone_state = t->state;
          lastStats.rec_status = t->rec_status;
          if (t->soc_temp_c != -128) lastStats.drone_temp_c = t->soc_temp_c;
          constexpr uint64_t kDroneTelemStaleMs = 3000;
          if (nowMs >= core->telem_rx_ms() && nowMs - core->telem_rx_ms() <= kDroneTelemStaleMs) {
            lastStats.drone_lp = (t->flags & 0x80) != 0;
            if ((t->flags & mabur::rc::kTelemArmKnown) != 0)
              lastStats.drone_armed = (t->flags & mabur::rc::kTelemArmed) != 0;
          }
        }
        lastStats.bodies = bodies;
        lastStats.aus_complete = ausComplete;
        lastStats.aus_truncated = ausTruncated;
        lastStats.aus_truncated_base = ausTruncatedBase;
        lastStats.aus_salvaged = ausSalvaged;
        lastStats.idr_req = appliedIdr;
        lastStats.osd_snaps = osdSnaps;
        lastStats.osd_screens = osd.screens();
      } else {
        lastStats = spotter->stats();
      }
    }

    const webgs::Stats& st = lastStats;
    VideoMetricsSnapshot vm;
    bool latValid = false;
    int latP50 = 0, latP99 = 0;
    {
      std::lock_guard<std::mutex> lk(metricsMu_);
      vm = metrics_;
      if (opts.mode == webgs::Mode::Gs || vm.decodeMs >= 0.0) {
        std::vector<double> lats;
        for (const auto& ls : latWindow_) {
          if (tNow - ls.tsUs <= 1'500'000ULL) lats.push_back(ls.ms);
        }
        if (!lats.empty()) {
          std::sort(lats.begin(), lats.end());
          const size_t i50 = (lats.size() - 1) / 2;
          const size_t i99 = std::min(lats.size() - 1, (lats.size() * 99) / 100);
          latP50 = static_cast<int>(std::lround(lats[i50]));
          latP99 = static_cast<int>(std::lround(lats[i99]));
          latValid = true;
        }
      }
    }

    if (dueHud && cb_.onLinkStats) {
      nextHudUs = tNow + 200'000;
      webgs::Stats hudSt = core ? lastStats : spotter->stats();
      if (core) {
        const auto& vrx = core->vrx_controller();
        hudSt.key_mismatch = vrx.key_mismatch();
        hudSt.version_mismatch = vrx.version_mismatch();
        hudSt.mcs = vrx.cur_op().mcs;
        hudSt.bw = vrx.cur_op().bw;
        hudSt.snr_db = core->link_health().rf_snr_db;
        hudSt.rssi_dbm = core->link_health().rf_rssi_dbm;
        if (core->rtt().has_offset()) hudSt.pts_off_us = core->rtt().pts_off_us();
        if (const auto& t = core->telem()) {
          hudSt.drone_state = t->state;
          hudSt.rec_status = t->rec_status;
          if (t->soc_temp_c != -128) hudSt.drone_temp_c = t->soc_temp_c;
          constexpr uint64_t kDroneTelemStaleMs = 3000;
          if (nowMs >= core->telem_rx_ms() && nowMs - core->telem_rx_ms() <= kDroneTelemStaleMs) {
            hudSt.drone_lp = (t->flags & 0x80) != 0;
            if ((t->flags & mabur::rc::kTelemArmKnown) != 0)
              hudSt.drone_armed = (t->flags & mabur::rc::kTelemArmed) != 0;
          } else {
            hudSt.drone_lp.reset();
            hudSt.drone_armed.reset();
          }
        }
      } else if (cb_.onSourceHz && !hudSt.drone_lp.value_or(false) &&
                 vm.fps > 20.0 && std::abs(vm.fps - lastReportedSrcHz) > 2.0) {
        lastReportedSrcHz = vm.fps;
        cb_.onSourceHz(static_cast<float>(vm.fps));
      }

      maburplay::GsSnapshot snap{};
      snap.channel = hudSt.channel > 0 ? std::optional<int>(hudSt.channel) : std::nullopt;
      snap.scan_auto = hudSt.chan && hudSt.chan->scan_state != "off";
      snap.hopped = hudSt.chan && hudSt.chan->hop.target && hudSt.chan->scan_pick &&
                    hudSt.channel == *hudSt.chan->hop.target &&
                    *hudSt.chan->hop.target != *hudSt.chan->scan_pick;
      snap.key_mismatch = hudSt.key_mismatch;
      snap.version_mismatch = hudSt.version_mismatch;
      snap.mcs = hudSt.mcs >= 0 ? std::optional<int>(hudSt.mcs) : std::nullopt;
      snap.bw = hudSt.bw > 0 ? std::optional<int>(hudSt.bw) : std::nullopt;

      maburplay::GsCard card{};
      card.id = 0;
      card.relay = !opts.relayAddr.empty();
      if (std::isfinite(hudSt.rssi_dbm)) card.rssi_dbm = hudSt.rssi_dbm;
      if (std::isfinite(hudSt.snr_db)) card.snr_db = hudSt.snr_db;
      card.heard = card.rssi_dbm.has_value() || card.snr_db.has_value();
      snap.cards.push_back(card);

      snap.soc_temp_c = hudSt.drone_temp_c;
      snap.uplink_pct = hudSt.uplink_pct;
      if (hudSt.uplink == "ok") snap.uplink = maburplay::GsUplink::kOk;
      else if (hudSt.uplink == "low") snap.uplink = maburplay::GsUplink::kLow;
      else if (hudSt.uplink == "dead") snap.uplink = maburplay::GsUplink::kDead;
      else if (hudSt.uplink == "idle") snap.uplink = maburplay::GsUplink::kIdle;
      else if (hudSt.uplink == "stale") snap.uplink = maburplay::GsUplink::kStale;
      else if (hudSt.uplink == "wait") snap.uplink = maburplay::GsUplink::kWait;
      else snap.uplink = maburplay::GsUplink::kNone;

      snap.low_power = hudSt.drone_lp.value_or(false);
      snap.armed = hudSt.drone_armed;
      if (hudSt.pre_fec_loss) snap.pre_loss_pct = *hudSt.pre_fec_loss * 100.0;
      if (hudSt.residual) snap.post_loss_pct = *hudSt.residual * 100.0;

      maburplay::GsPlayerState ps{};
      ps.mbps = vm.bitrateMbps;
      ps.vid_w = vm.videoW;
      ps.vid_h = vm.videoH;
      ps.fps = vm.fps;
      ps.jitter_ms = vm.jitterMs;
      ps.panel_hz = displayHz_.load(std::memory_order_relaxed);
      ps.src_hz = phase.src_hz();
      ps.rate_mismatch = (opts.mode == webgs::Mode::Gs) && phase.mismatch();
      ps.phase_oor = (opts.mode == webgs::Mode::Gs) &&
                     (phase.state() == maburplay::PhaseLock::State::OutOfRange);
      ps.lat_valid = latValid;
      ps.lat_abs = hudSt.pts_off_us.has_value();
      ps.lat_p50_e2e_ms = latP50;
      ps.lat_e2e_ms = latP99;

      const bool lrecRecording = lrecArmed && dvr.state() == mabur::RawDvr::State::Recording;
      if (lrecRecording) {
        if (lrecStartUs == 0) lrecStartUs = tNow;
        ps.rec.gs_target = true;
        ps.rec.kind = maburplay::RecState::Kind::kRecording;
        ps.rec.elapsed_s = static_cast<int>((tNow - lrecStartUs) / 1'000'000ULL);
      } else {
        lrecStartUs = 0;
        ps.rec.gs_target = true;
        ps.rec.kind = lrecErr ? maburplay::RecState::Kind::kFault
                              : maburplay::RecState::Kind::kArmed;
      }

      if (opts.mode == webgs::Mode::Gs && hudSt.rec_status) {
        const int rs = *hudSt.rec_status & 0x03;
        const int re = *hudSt.rec_status >> 2;
        if (rs == 1) {
          if (vtxRecStartUs == 0) vtxRecStartUs = tNow;
          ps.rec.vtx = maburplay::RecState::Vtx::kRecording;
          ps.rec.vtx_elapsed_s = static_cast<int>((tNow - vtxRecStartUs) / 1'000'000ULL);
        } else {
          vtxRecStartUs = 0;
          if (rs == 2) {
            switch (re) {
              case 1: ps.rec.vtx = maburplay::RecState::Vtx::kOff; break;
              case 2:
              case 3:
              case 4: ps.rec.vtx = maburplay::RecState::Vtx::kNoCard; break;
              case 5: ps.rec.vtx = maburplay::RecState::Vtx::kFull; break;
              default: ps.rec.vtx = maburplay::RecState::Vtx::kFault; break;
            }
          } else if (appliedRec == 1) {
            ps.rec.vtx = maburplay::RecState::Vtx::kWait;
          } else {
            ps.rec.vtx = maburplay::RecState::Vtx::kNone;
          }
        }
      } else {
        vtxRecStartUs = 0;
      }

      cb_.onLinkStats(snap, false, ps);
    }

    if (!dueStat) continue;

    std::string j = webgs::stats_json(st);
    j.pop_back();  // '}'
    const int lst = lrecArmed ? (dvr.state() == mabur::RawDvr::State::Recording ? 2 : 1)
                              : (lrecErr ? 3 : 0);
    const std::string curLrecName = lrecArmed ? dvr.currentName() : lrecName;
    char extra[384];
    std::snprintf(extra, sizeof extra,
                  ",\"qdrop\":%llu,\"lrec_avail\":1,\"lrec_state\":%d,\"lrec_bytes\":%llu,"
                  "\"lrec_err\":%d,\"lrec_name\":\"%s\"",
                  static_cast<unsigned long long>(q.dropped()), lst,
                  static_cast<unsigned long long>(dvr.bytes()), lrecErr, curLrecName.c_str());

    std::string extra2;
    if (auto* rcard = dynamic_cast<maburgs::RemoteCard*>(cards[0].get())) {
      if (const auto r = rcard->relay_stats()) extra2 = webgs::relay_stats_fields(*r);
    } else if (auto* fe = dynamic_cast<maburgs::RadioFrontend*>(cards[0].get())) {
      int64_t p99 = 0, mx = 0;
      fe->take_usb_late(p99, mx);
      char b[160];
      std::snprintf(b, sizeof b,
                    ",\"radio\":\"usb\",\"usb_p99_us\":%lld,\"usb_max_us\":%lld,\"txfail\":%llu",
                    static_cast<long long>(p99), static_cast<long long>(mx),
                    static_cast<unsigned long long>(fe->tx_fail()));
      extra2 = b;
    }

    const std::string qv = buildQuestVideoJson(
        vm, colortrans_.load(std::memory_order_relaxed), phase,
        phaseLock_.load(std::memory_order_relaxed), opts.mode == webgs::Mode::Gs,
        displayHz_.load(std::memory_order_relaxed));

    if (cb_.onStats) cb_.onStats(j + extra + extra2 + qv + "}");
  }

  if (core) {
    auto& cal = core->calibration();
    if (cal.running() || cal.state() == maburgs::CalSession::State::Picking) {
      cal.abort("disconnected");
    }
    if (calLog) calLog->flush();
    if (cb_.onCalState) {
      cb_.onCalState(buildCalStateJson(false, modeStr, false, std::nullopt,
                                       core->calibration_width(), core->calibration_defaults(),
                                       &cal, nowUs() / 1000, calLastError, calLogPath, calLogs,
                                       cal.margin_db()));
    }
    core->shutdown();
    corePtr = nullptr;
    core.reset();
  } else if (cb_.onCalState) {
    cb_.onCalState(buildCalStateJson(false, modeStr, false, std::nullopt,
                                     static_cast<uint8_t>(opts.width), calDefaultsFallback, nullptr,
                                     nowUs() / 1000, "", "", calLogs, 1.0));
  }
  updateClientPtr = nullptr;
  updateClient.reset();
  if (cb_.onOtaState) {
    cb_.onOtaState(buildOtaStateJson(false, modeStr, false, false, std::nullopt, std::nullopt,
                                     false, "idle", "idle", 0, 0, 0, false, "", ""));
  }

  sealLocalRec();
  if (lastArmed && cb_.onDroneArmed) cb_.onDroneArmed(false);
  running_.store(false, std::memory_order_release);
  for (auto& c : cards) c->stop();
  q.close();

  if (cb_.onSessionState) {
    cb_.onSessionState(errorExit ? "error" : "idle", modeStr, opts.ch, opts.width);
  }
}

}  // namespace maburquest

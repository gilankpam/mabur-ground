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
#include "cal_control.h"
#include "cal_log.h"
#include "cal_plan.h"
#include "cal_session.h"
#include "cal_wiring.h"
#include "card_loss.h"
#include "config.h"
#include "drone_ident.h"
#include "json.hpp"
#include "link_card.h"
#include "mabur/cal_mav.h"
#include "mabur/cal_park.h"
#include "mabur/config_params.h"
#include "mabur/param_value.h"
#include "mabur/osd_rec.h"
#include "mabur/raw_dvr.h"
#include "mabur/sha256.h"
#include "osd_source.h"
#include "phase_driver.h"
#include "quest_cards.h"
#include "radio_frontend.h"
#include "rate_match.h"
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
      const uint64_t nowMs = nowUs() / 1000;
      sidecar_.close(nowMs, /*durable=*/true);
      lastFrags_ = 0;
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
      osdQueue_.clear();
      srtQueue_.clear();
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

  void onOsd(int rows, int cols, const uint16_t* cells, uint64_t nowMs) {
    if (rows <= 0 || cols <= 0 || !cells) return;
    OsdItem item;
    item.rows = rows;
    item.cols = cols;
    item.nowMs = nowMs;
    item.cells.assign(cells, cells + static_cast<size_t>(rows) * static_cast<size_t>(cols));
    std::lock_guard<std::mutex> lk(mu_);
    latestOsd_ = item;
    haveLatestOsd_ = true;
    if (!active_.load(std::memory_order_acquire) || stopReq_) return;
    if (osdQueue_.size() >= 128) osdQueue_.pop_front();
    osdQueue_.push_back(std::move(item));
    cv_.notify_one();
  }

  void onSrt(const std::string& line, uint64_t nowMs) {
    if (line.empty()) return;
    std::lock_guard<std::mutex> lk(mu_);
    latestSrt_ = line;
    if (!active_.load(std::memory_order_acquire) || stopReq_) return;
    if (srtQueue_.size() >= 64) srtQueue_.pop_front();
    srtQueue_.push_back(SrtItem{nowMs, line});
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
    sidecar_.close(nowUs() / 1000, /*durable=*/true);
    lastFrags_ = 0;
    outErr = lrecErrCode(dvr_);
    outBytes = dvr_.bytes();
    {
      std::lock_guard<std::mutex> lk(mu_);
      outName = curName_;
      curName_.clear();
    }
    const std::string rawPath = dvr_.path();
    dvr_.stop();
    if (outBytes == 0 && !rawPath.empty()) {
      std::remove(rawPath.c_str());
      std::remove(mabur::replace_file_ext(rawPath, ".osd").c_str());
      std::remove(mabur::replace_file_ext(rawPath, ".srt").c_str());
    }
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
  struct OsdItem {
    uint64_t nowMs = 0;
    int rows = 0;
    int cols = 0;
    std::vector<uint16_t> cells;
  };
  struct SrtItem {
    uint64_t nowMs = 0;
    std::string line;
  };

  void loop() {
    while (true) {
      std::deque<Item> items;
      std::deque<OsdItem> osds;
      std::deque<SrtItem> srts;
      OsdItem cachedOsd;
      bool haveOsd = false;
      std::string cachedSrt;
      {
        std::unique_lock<std::mutex> lk(mu_);
        cv_.wait(lk, [&] {
          return stopReq_ || !queue_.empty() || !osdQueue_.empty() || !srtQueue_.empty();
        });
        if (queue_.empty() && osdQueue_.empty() && srtQueue_.empty() && stopReq_) break;
        items.swap(queue_);
        osds.swap(osdQueue_);
        srts.swap(srtQueue_);
        haveOsd = haveLatestOsd_;
        if (haveOsd) cachedOsd = latestOsd_;
        cachedSrt = latestSrt_;
      }

      if (!sidecar_.is_open()) {
        if (haveOsd) sidecar_.on_osd(cachedOsd.rows, cachedOsd.cols, cachedOsd.cells.data(), cachedOsd.nowMs);
        if (!cachedSrt.empty()) sidecar_.on_srt(cachedSrt, nowUs() / 1000);
      }

      for (const Item& item : items) {
        dvr_.feed(item.data.data(), item.data.size(), item.ptsUs, item.complete);
        bytes_.store(dvr_.bytes(), std::memory_order_relaxed);
        err_.store(lrecErrCode(dvr_), std::memory_order_relaxed);
        state_.store(static_cast<int>(dvr_.state()), std::memory_order_relaxed);

        const uint64_t nowMs = nowUs() / 1000;
        if (dvr_.state() == mabur::RawDvr::State::Recording) {
          if (!sidecar_.is_open() || dvr_.path() != sidecar_.mp4_path()) {
            if (sidecar_.is_open()) sidecar_.close(nowMs, /*durable=*/true);
            if (haveOsd) {
              sidecar_.on_osd(cachedOsd.rows, cachedOsd.cols, cachedOsd.cells.data(), cachedOsd.nowMs);
            }
            if (!cachedSrt.empty()) sidecar_.on_srt(cachedSrt, nowMs);
            sidecar_.open(dvr_.path(), nowMs);
            lastFrags_ = dvr_.fragments();
          }
          if (dvr_.fragments() != lastFrags_) {
            lastFrags_ = dvr_.fragments();
            sidecar_.sync();
          }
        } else if (dvr_.state() == mabur::RawDvr::State::Error && sidecar_.is_open()) {
          sidecar_.close(nowMs, /*durable=*/false);
          lastFrags_ = 0;
        }
      }

      for (const OsdItem& o : osds) {
        sidecar_.on_osd(o.rows, o.cols, o.cells.data(), o.nowMs);
      }
      for (const SrtItem& s : srts) {
        sidecar_.on_srt(s.line, s.nowMs);
      }
    }
  }

  mabur::RawDvr dvr_;
  mabur::RawSidecar sidecar_;
  uint64_t lastFrags_ = 0;
  std::thread worker_;
  mutable std::mutex mu_;
  std::condition_variable cv_;
  std::deque<Item> queue_;
  std::deque<OsdItem> osdQueue_;
  std::deque<SrtItem> srtQueue_;
  OsdItem latestOsd_;
  bool haveLatestOsd_ = false;
  std::string latestSrt_;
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
                                const maburplay::PhaseDriver& phase, bool phaseOn, bool isGs,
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
  const bool isGs = opts.mode == maburgs::EngineMode::Gs;
  const std::string modeStr = isGs ? "gs" : "spotter";
  if (cb_.onSessionState) cb_.onSessionState("connecting", modeStr, opts.ch, opts.width);
  auto failStart = [&](const std::string& msg) {
    LOGE("%s", msg.c_str());
    if (cb_.onError) cb_.onError(msg);
    if (cb_.onSessionState) cb_.onSessionState("error", modeStr, opts.ch, opts.width);
  };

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
    failStart(std::string("bad config: ") + e.what());
    return;
  }

  if (auto e = maburgs::channel_width_error(cfg, opts.mode, opts.ch, opts.width)) {
    failStart("bad channel/width: " + *e);
    return;
  }

  const QuestCardPick pick = pick_cards(opts.mode, opts.usbFds, !opts.relayAddr.empty());
  if (pick.usb_fds.empty() && !pick.relay) {
    failStart("no radio");
    return;
  }

  // The roster: USB cards first, then the relay. A USB card that does not
  // open fails the session.
  maburgs::BodyQueue q;
  std::vector<std::unique_ptr<maburgs::LinkCard>> cards;
  auto stopCards = [&] {
    for (auto& c : cards) c->stop();
  };
  std::vector<std::string> openErrors;
  for (const int fd : pick.usb_fds) {
    maburgs::RadioFrontend::Cfg fc;
    fc.ids = kCards;
    fc.usb_fd = fd;
    fc.channel = static_cast<uint8_t>(opts.ch);
    fc.width_mhz = static_cast<uint8_t>(opts.width);
    fc.card_id = static_cast<uint8_t>(cards.size());
    fc.usb_late_gauge = cards.empty();  // only the first USB card's gauge is drained (stats line)
    auto fe = std::make_unique<maburgs::RadioFrontend>(fc, q);
    if (!fe->open_and_start()) {
      LOGE("RadioFrontend fd %d failed: %s", fd, fe->open_error().c_str());
      openErrors.push_back(fe->open_error().empty() ? "open failed" : fe->open_error());
      break;
    }
    openErrors.emplace_back();
    cards.push_back(std::move(fe));
  }
  if (const std::string bad = card_open_failure(openErrors); !bad.empty()) {
    stopCards();
    failStart(bad);
    return;
  }
  const int nUsb = static_cast<int>(cards.size());
  if (pick.relay) {
    maburgs::RemoteCard::Cfg rcfg;
    rcfg.addr = opts.relayAddr;
    rcfg.channel = static_cast<uint8_t>(opts.ch);
    rcfg.width_mhz = static_cast<uint8_t>(opts.width);
    rcfg.card_id = static_cast<uint8_t>(nUsb);
    rcfg.restart_when_refused = false;
    auto open = [](const std::string& a, std::string& err) {
      return maburgs::open_udp_transport(a, err);
    };
    auto card = std::make_unique<maburgs::RemoteCard>(rcfg, q, open, [] { return nowUs() / 1000; });
    if (!card->open_and_start()) {
      stopCards();
      failStart("relay unreachable");
      return;
    }
    for (;;) {
      if (stopRequested_.load(std::memory_order_acquire)) {
        card->stop();
        stopCards();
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
        stopCards();
        failStart(err);
        return;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    cards.push_back(std::move(card));
  }
  if (cards.empty()) {
    failStart("no radio");
    return;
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

  // The phase lock runs here, on the engine thread: its offset is stamped on
  // this clock and handed to the core every pass through snr_off_to_send.
  maburplay::PhaseDriver phase;
  uint64_t nextPhaseTickUs = nowUs();
  int16_t phaseVal = 0;
  uint64_t phaseSetUs = 0;
  double lastReportedSrcHz = 0.0;
  const int vencModeIdx = mabur::cfgparam::find("VENC_MODE");
  int vencModeFps = 0;
  bool lastArmed = false;

  std::optional<maburgs::CalLog> calLog;
  std::string calLogPath;
  if (isGs && !opts.calLogDir.empty()) {
    ::mkdir(opts.calLogDir.c_str(), 0755);
    const bool calNewFile = maburgs::cal_log_prepare(opts.calLogDir);
    calLog.emplace(opts.calLogDir);
    if (calLog->ok()) {
      if (calNewFile) calLog->header();
      calLogPath = opts.calLogDir + "/cal.log";
    }
  }
  maburgs::CalNarrator calNarrator(calLogPath);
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
  const std::vector<mabur::cal::SweepSpec> calDefaultsFallback =
      maburgs::default_sweeps(static_cast<uint8_t>(opts.width), cfg.link.ladder_cfg);

  maburgs::DroneIdent droneIdent;
  bool identRetryActive = false;
  std::unique_ptr<maburgs::UpdateClient> updateClient;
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

  // The sideport line, exactly as the page builds it: StatsExporter at the
  // loop's 1 s cadence (interval 0: every poll emits), then the engine's
  // extras and the Quest's own fields.
  std::string statsLine;
  maburgs::StatsExporter exporter(0, 0, [&statsLine](const std::string& l) {
    statsLine = l;
    return true;
  });
  // The last line, parsed: the HUD's link half, the drone's low-power flag
  // for the phase lock, and the arm state for the hand-tracking option.
  maburplay::GsSnapshot lastSnap{};
  // drone.tlm_age_ms within 3 s: older telemetry is not a reading (view.js
  // flatten() applies the same rule).
  auto telemFresh = [&lastSnap] {
    return lastSnap.drone_tlm_age_ms && *lastSnap.drone_tlm_age_ms <= 3000;
  };

  maburplay::OsdSource osd;
  osd.feed_open();
  const auto emitScreen = [&] {
    const mabur::MspScreen& sc = osd.screen();
    std::vector<uint16_t> cells(static_cast<size_t>(sc.rows()) * static_cast<size_t>(sc.cols()));
    for (int r = 0; r < sc.rows(); ++r)
      for (int c = 0; c < sc.cols(); ++c)
        cells[static_cast<size_t>(r) * static_cast<size_t>(sc.cols()) + static_cast<size_t>(c)] =
            sc.cell(r, c);
    dvr.onOsd(sc.rows(), sc.cols(), cells.data(), nowUs() / 1000);
    if (cb_.onOsd) cb_.onOsd(sc.rows(), sc.cols(), cells.data());
  };

  maburgs::EngineIo io;
  io.on_au = [&](maburgs::Au&& a) {
    exporter.on_frame(nowUs() / 1000);
    dvr.feed(a.data.data(), a.data.size(), a.pts_us, a.complete);
    // Until the decoder reports frames, the AU stream feeds the source-rate
    // estimate (no margin yet).
    if (isGs && a.complete && a.sid == 0 && !haveDecodedFrames_.load(std::memory_order_acquire)) {
      if ((a.flags & 0x02) != 0) phase.on_discontinuity(nowUs());
      const float hz = displayHz_.load(std::memory_order_relaxed);
      const double periodUs = 1'000'000.0 / (hz > 20.f ? hz : 90.f);
      phase.on_frame(a.pts_us, std::numeric_limits<double>::quiet_NaN(), periodUs, nowUs());
    }
    if (cb_.onAu) cb_.onAu(std::move(a));
  };
  io.on_msp = [&](const uint8_t* p, size_t n) {
    if (osd.feed(p, n, nowUs() / 1000)) emitScreen();
  };
  io.on_log = [](const std::string& l) { LOGI("%s", l.c_str()); };
  io.on_channel_store = [&](uint8_t ch) {
    if (cb_.onChannel) cb_.onChannel(static_cast<int>(ch));
  };

  std::unique_ptr<maburgs::Engine> eng;
  maburgs::GsEngine* gs = nullptr;  // null for a spotter: every GS-only step is behind it
  if (isGs) {
    // A USB card is opened from an fd the app was granted: once it dies the
    // fd is gone, so only the relay is reopened.
    maburgs::GsEngine::Opts eo;
    eo.reopen.assign(ptrs.size(), true);
    for (int i = 0; i < nUsb; ++i) eo.reopen[static_cast<size_t>(i)] = false;
    eo.reopen_when_none_alive = false;
    eo.cal_log = (calLog && calLog->ok()) ? &*calLog : nullptr;
    eo.cal_log_path = calLogPath.empty() ? "none" : calLogPath;
    auto g = std::make_unique<maburgs::GsEngine>(cfg, static_cast<uint8_t>(opts.ch), ptrs, nUsb,
                                                 std::move(io), std::move(eo));
    gs = g.get();
    eng = std::move(g);
  } else {
    eng = std::make_unique<maburgs::Spotter>(cfg, static_cast<uint8_t>(opts.ch), opts.width, ptrs,
                                             std::move(io), maburgs::Spotter::Opts{});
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

  uint32_t paramSeqSeen = gs ? gs->params()->seq() : 0;
  if (cb_.onParams) cb_.onParams(maburgs::params_json(gs ? gs->params() : nullptr, nowUs() / 1000));

  maburgs::CardLoss loss(cards.size());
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
          // The file opens on an IRAP only: ask the drone for one now.
          idrReq_.fetch_add(1, std::memory_order_acq_rel);
          lrecArmed = true;
        }
        nextHudUs = nowUs();
      }
    }

    if (gs) {
      if (const int rw = recWish_.load(std::memory_order_acquire); rw != appliedRec && rw >= 0) {
        gs->set_vtx_rec(rw == 1);
        appliedRec = rw;
      }
      if (const uint32_t ir = idrReq_.load(std::memory_order_acquire); ir != appliedIdr) {
        gs->set_idr_requests(ir);
        appliedIdr = ir;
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
        std::string why;
        if (!gs->param_set(kv.first, kv.second, &why))
          LOGE("param set %s refused: %s", kv.first.c_str(), why.c_str());
      }
      if (refresh) gs->param_refresh();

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
      if (doAbort) {
        std::string reply;
        maburgs::CalControl::apply("abort", gs->calibration(), &reply, gs->calibration_defaults(),
                                   gs->calibration_width());
        calLastError.clear();
      }
      if (doStart) {
        calLastError.clear();
        if (updateClient) {
          calLastError = "Cannot calibrate while drone update is running";
        } else {
          std::string cmd = "start";
          for (const auto& t : startTokens) cmd += " " + t;
          std::string reply;
          maburgs::CalControl::apply(cmd, gs->calibration(), &reply, gs->calibration_defaults(),
                                     gs->calibration_width());
          if (reply.rfind("err ", 0) == 0) calLastError = reply.substr(4);
        }
      }
    } else {
      // A spotter transmits nothing: its requests are dropped.
      std::lock_guard<std::mutex> lk(paramMu_);
      paramRefresh_ = false;
      paramSets_.clear();
    }

    eng->begin_pass(nowUs());
    batch.clear();
    q.drain(batch, 5);
    const uint64_t drainUs = nowUs();
    for (const auto& m : batch) eng->on_rx(m, drainUs);
    eng->tick(nowUs());
    if (osd.poll(nowUs() / 1000)) emitScreen();  // releases a screen the gate held

    const uint64_t tNow = nowUs();
    const uint64_t nowMs = tNow / 1000;
    if (gs) {
      // Inbound MAVLink: the drone identity and the update client read it.
      uint8_t mbuf[512];  // > MAVLINK_MAX_PACKET_LEN (~280 B)
      for (size_t n; (n = gs->mav_take_inbound(mbuf, sizeof mbuf)) != 0;) {
        droneIdent.on_packet(mbuf, n);
        if (updateClient) updateClient->on_packet(mbuf, n, nowMs);
      }

      const auto& vrx = gs->core().vrx_controller();
      const bool mavLinked = vrx.link_state() == maburgs::VrxState::SESSION;
      const bool versionMismatch = vrx.version_mismatch();
      // The update lane: in a version mismatch the drone still takes an
      // update over the tunnel, tagged with the update context.
      const mabur::rc::TagCtx mavCtx =
          mavLinked ? vrx.session_ctx() : versionMismatch ? vrx.update_ctx() : mabur::rc::TagCtx{};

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
        if (identRetryActive) gs->mav_push_outbound(pkt->data(), pkt->size());
      }
      if (identRetryActive &&
          (droneIdent.ident().has_value() || droneIdent.gave_up() || mavCtx.vtx_nonce == 0)) {
        identRetryActive = false;
      }

      if (doOtaCancel && updateClient) {
        const auto p = updateClient->progress().phase;
        if (p == maburgs::UpdateProgress::Phase::kOpen ||
            p == maburgs::UpdateProgress::Phase::kSend) {
          updateClient.reset();
          otaState = "cancelled";
          otaPhase = "idle";
          otaMessage = "Cancelled";
        }
      }

      if (doOtaStart) {
        auto& cal = gs->calibration();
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
        for (const auto& p : updateClient->tick(nowMs)) gs->mav_push_outbound(p.data(), p.size());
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
          updateClient.reset();
          droneIdent = maburgs::DroneIdent{};
          identRetryActive = true;
        }
      }

      // Calibration observer (the core owns CalSession + AutoWalls).
      auto& cal = gs->calibration();
      const std::optional<bool> calCapable =
          (mavLinked && !vrx.peer_caps_known())
              ? std::nullopt
              : std::optional<bool>(mavLinked &&
                                    (vrx.peer_caps() & mabur::rc::CAP_CALIBRATE) != 0);
      const maburgs::CalSnapshot calSnap = cal.snapshot();
      for (const std::string& line : calNarrator.observe(calSnap, cal.sweeps())) {
        LOGI("cal: %s", line.c_str());
        calLogs.push_back(line);
        if (calLogs.size() > 30) calLogs.erase(calLogs.begin());
      }
      if (calLog && calSnap.state != calPrevState &&
          (calSnap.state == maburgs::CalSession::State::Done ||
           calSnap.state == maburgs::CalSession::State::Failed)) {
        calLog->flush();
      }
      const uint8_t calWidth = gs->calibration_width();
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
                                           gs->calibration_defaults(), &cal, nowMs, calLastError,
                                           calLogPath, calLogs, cal.margin_db()));
        }
      }

      // OTA state emitter.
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
      const maburgs::ParamClient& pc = *gs->params();
      if (const uint32_t sq = pc.seq(); sq != paramSeqSeen) {
        paramSeqSeen = sq;
        if (cb_.onParams) cb_.onParams(maburgs::params_json(&pc, nowMs));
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

      std::vector<PhaseSample> samples;
      {
        std::lock_guard<std::mutex> lk(phaseMu_);
        samples.swap(pendingPhase_);
      }
      for (const auto& s : samples) {
        if (s.discont) phase.on_discontinuity(s.nowUs);
        phase.on_frame(s.ptsUs, s.marginUs, s.periodUs, s.nowUs);
      }
      if (tNow >= nextPhaseTickUs) {
        nextPhaseTickUs = tNow + 50'000;
        const auto lp = maburplay::low_power_report(true, telemFresh(), lastSnap.low_power);
        phaseVal = phase.tick(tNow, displayHz_.load(std::memory_order_relaxed), lp,
                              phaseLock_.load(std::memory_order_relaxed));
        phaseSetUs = tNow;
        if (cb_.onSourceHz && vencModeFps == 0 && lp != maburplay::RateMatch::LowPower::kYes &&
            phase.src_hz() > 20.0 && std::abs(phase.src_hz() - lastReportedSrcHz) > 1.0) {
          lastReportedSrcHz = phase.src_hz();
          cb_.onSourceHz(static_cast<float>(lastReportedSrcHz));
        }
      }
      gs->set_snr_off(maburplay::snr_off_to_send(phaseVal, phaseSetUs, tNow));
    }

    if (lrecArmed && dvr.state() == mabur::RawDvr::State::Error) {
      sealLocalRec();
      nextHudUs = tNow;
    }
    if (dvr.state() != lastDvrState) {
      lastDvrState = dvr.state();
      nextHudUs = tNow;
    }

    // The session ends when every card is lost at once and the batch is empty.
    loss.pass(cards, [](const std::string& m) { LOGI("%s", m.c_str()); });
    if (loss.all_lost() && batch.empty()) {
      if (cb_.onError) cb_.onError(loss.reason());
      errorExit = true;
      break;
    }

    if (tNow >= nextStatUs) {
      nextStatUs += 1'000'000;
      // stats() takes the core's NACK and latency windows: once a second only.
      const maburgs::EngineStats est = eng->stats();
      exporter.poll(nowMs, est.in);
      std::string j = statsLine;
      j.pop_back();  // '}'
      j += maburgs::engine_extras_json(est);
      const int lst = lrecArmed ? (dvr.state() == mabur::RawDvr::State::Recording ? 2 : 1)
                                : (lrecErr ? 3 : 0);
      const std::string curLrecName = lrecArmed ? dvr.currentName() : lrecName;
      char extra[384];
      std::snprintf(extra, sizeof extra,
                    ",\"qdrop\":%llu,\"lrec_avail\":1,\"lrec_state\":%d,\"lrec_bytes\":%llu,"
                    "\"lrec_err\":%d,\"lrec_name\":\"%s\"",
                    static_cast<unsigned long long>(q.dropped()), lst,
                    static_cast<unsigned long long>(dvr.bytes()), lrecErr, curLrecName.c_str());
      VideoMetricsSnapshot vm;
      {
        std::lock_guard<std::mutex> lk(metricsMu_);
        vm = metrics_;
      }
      const std::string qv = buildQuestVideoJson(
          vm, colortrans_.load(std::memory_order_relaxed), phase,
          phaseLock_.load(std::memory_order_relaxed), isGs,
          displayHz_.load(std::memory_order_relaxed));
      const std::string line = j + extra + maburgs::roster_stats_fields(cards) + qv + "}";

      maburplay::GsSnapshot snap{};
      if (maburplay::parse_gs_snapshot(line.data(), line.size(), &snap)) lastSnap = std::move(snap);
      // Only a fresh, known arm state moves the flag: a telemetry dropout
      // holds the last one (the session's end reports disarmed).
      if (telemFresh() && lastSnap.armed && *lastSnap.armed != lastArmed) {
        lastArmed = *lastSnap.armed;
        LOGI("arm: drone %s", lastArmed ? "ARMED" : "DISARMED");
        if (cb_.onDroneArmed) cb_.onDroneArmed(lastArmed);
      }
      if (cb_.onStats) cb_.onStats(line);
      nextHudUs = tNow;
    }

    if (tNow < nextHudUs || !cb_.onLinkStats) continue;
    nextHudUs = tNow + 200'000;

    VideoMetricsSnapshot vm;
    bool latValid = false;
    int latP50 = 0, latP99 = 0;
    {
      std::lock_guard<std::mutex> lk(metricsMu_);
      vm = metrics_;
      if (isGs || vm.decodeMs >= 0.0) {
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
    if (!isGs && cb_.onSourceHz && !(telemFresh() && lastSnap.low_power) && vm.fps > 20.0 &&
        std::abs(vm.fps - lastReportedSrcHz) > 2.0) {
      lastReportedSrcHz = vm.fps;
      cb_.onSourceHz(static_cast<float>(vm.fps));
    }

    // The HUD: the link half is the last 1 s line; the player half is
    // this pass's video metrics, phase and recording state.
    maburplay::GsSnapshot hud = lastSnap;
    if (!telemFresh()) {
      hud.low_power = false;
      hud.armed.reset();
    }
    maburplay::GsPlayerState ps{};
    ps.mbps = vm.bitrateMbps;
    ps.vid_w = vm.videoW;
    ps.vid_h = vm.videoH;
    ps.fps = vm.fps;
    ps.jitter_ms = vm.jitterMs;
    ps.panel_hz = displayHz_.load(std::memory_order_relaxed);
    ps.src_hz = phase.src_hz();
    ps.rate_mismatch = isGs && phase.mismatch();
    ps.phase_oor = isGs && (phase.state() == maburplay::PhaseLock::State::OutOfRange);
    ps.lat_valid = latValid;
    ps.lat_abs = hud.pts_off_us.has_value();
    ps.lat_p50_e2e_ms = latP50;
    ps.lat_e2e_ms = latP99;

    const bool lrecRecording = lrecArmed && dvr.state() == mabur::RawDvr::State::Recording;
    ps.rec.gs_target = true;
    if (lrecRecording) {
      if (lrecStartUs == 0) lrecStartUs = tNow;
      ps.rec.kind = maburplay::RecState::Kind::kRecording;
      ps.rec.elapsed_s = static_cast<int>((tNow - lrecStartUs) / 1'000'000ULL);
    } else {
      lrecStartUs = 0;
      ps.rec.kind = lrecErr ? maburplay::RecState::Kind::kFault : maburplay::RecState::Kind::kArmed;
    }

    // drone.rec: state 0 off, 1 recording, 2 error (err says which).
    if (isGs && hud.rec_state) {
      const int rs = *hud.rec_state;
      const int re = hud.rec_err.value_or(0);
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

    {
      mabur::GsSrtFields srtFields;
      srtFields.channel = hud.channel;
      srtFields.scan_auto = hud.scan_auto;
      srtFields.hopped = hud.hopped;
      srtFields.key_mismatch = hud.key_mismatch;
      srtFields.version_mismatch = hud.version_mismatch;
      srtFields.mcs = hud.mcs;
      srtFields.bw = hud.bw;
      srtFields.air_pct = hud.air_pct;
      for (size_t i = 0; i < hud.cards.size() && i < static_cast<size_t>(maburplay::kMaxCards);
           ++i) {
        const auto& c = hud.cards[i];
        srtFields.rssi_dbm.push_back(c.heard ? c.rssi_dbm : std::nullopt);
        srtFields.snr_db.push_back(c.heard ? c.snr_db : std::nullopt);
      }
      srtFields.soc_temp_c = hud.soc_temp_c;
      if (hud.uplink == maburplay::GsUplink::kDead) {
        srtFields.uplink_dead = true;
      } else if (hud.uplink == maburplay::GsUplink::kOk ||
                 hud.uplink == maburplay::GsUplink::kLow ||
                 hud.uplink == maburplay::GsUplink::kStale) {
        srtFields.uplink_pct = hud.uplink_pct;
      }
      if (ps.mbps > 0.0 || ps.vid_w > 0) srtFields.mbps = ps.mbps;
      srtFields.vid_w = ps.vid_w;
      srtFields.vid_h = ps.vid_h;
      if (ps.fps > 0.0 || ps.vid_w > 0) srtFields.fps = ps.fps;
      srtFields.rate_mismatch = ps.rate_mismatch;
      srtFields.src_hz = ps.src_hz;
      srtFields.panel_hz = ps.panel_hz;
      if (ps.fps > 0.0 || ps.jitter_ms > 0.0) srtFields.jitter_ms = ps.jitter_ms;
      if (ps.lat_valid) {
        srtFields.lat_p50_ms = ps.lat_p50_e2e_ms;
        srtFields.lat_p99_ms = ps.lat_e2e_ms;
      }
      srtFields.pre_loss_pct = hud.pre_loss_pct;
      srtFields.post_loss_pct = hud.post_loss_pct;
      dvr.onSrt(mabur::format_gs_srt_line(srtFields), tNow / 1000);
    }

    cb_.onLinkStats(hud, false, ps);
  }

  if (gs) {
    auto& cal = gs->calibration();
    if (cal.running() || cal.state() == maburgs::CalSession::State::Picking) {
      cal.abort("disconnected");
    }
    if (calLog) calLog->flush();
    if (cb_.onCalState) {
      cb_.onCalState(buildCalStateJson(false, modeStr, false, std::nullopt,
                                       gs->calibration_width(), gs->calibration_defaults(), &cal,
                                       nowUs() / 1000, calLastError, calLogPath, calLogs,
                                       cal.margin_db()));
    }
  } else if (cb_.onCalState) {
    cb_.onCalState(buildCalStateJson(false, modeStr, false, std::nullopt,
                                     static_cast<uint8_t>(opts.width), calDefaultsFallback, nullptr,
                                     nowUs() / 1000, "", "", calLogs, 1.0));
  }
  updateClient.reset();
  if (cb_.onOtaState) {
    cb_.onOtaState(buildOtaStateJson(false, modeStr, false, false, std::nullopt, std::nullopt,
                                     false, "idle", "idle", 0, 0, 0, false, "", ""));
  }

  sealLocalRec();
  if (lastArmed && cb_.onDroneArmed) cb_.onDroneArmed(false);
  running_.store(false, std::memory_order_release);
  // The engine (and its core threads) goes first: the cards outlive it.
  gs = nullptr;
  eng.reset();
  stopCards();
  q.close();

  if (cb_.onSessionState) {
    cb_.onSessionState(errorExit ? "error" : "idle", modeStr, opts.ch, opts.width);
  }
}

}  // namespace maburquest

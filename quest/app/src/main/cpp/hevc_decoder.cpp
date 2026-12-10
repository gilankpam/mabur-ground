#include "hevc_decoder.h"

#include <android/log.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>
#include <sys/resource.h>
#include <time.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "mabur_dec", __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, "mabur_dec", __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "mabur_dec", __VA_ARGS__)

namespace maburquest {
namespace {

int64_t monoNowNs() {
  struct timespec ts {};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<int64_t>(ts.tv_sec) * 1'000'000'000LL + ts.tv_nsec;
}

struct NalSpan {
  size_t start;
  size_t end;
  int type;
};

std::vector<NalSpan> scanNals(const uint8_t* data, size_t size) {
  struct StartInfo {
    size_t scStart;
    size_t payloadStart;
  };
  std::vector<StartInfo> starts;
  size_t i = 0;
  while (i + 3 < size) {
    if (data[i] == 0 && data[i + 1] == 0) {
      if (data[i + 2] == 1) {
        starts.push_back({i, i + 3});
        i += 3;
        continue;
      }
      if (i + 4 < size && data[i + 2] == 0 && data[i + 3] == 1) {
        starts.push_back({i, i + 4});
        i += 4;
        continue;
      }
    }
    ++i;
  }

  std::vector<NalSpan> out;
  out.reserve(starts.size());
  for (size_t idx = 0; idx < starts.size(); ++idx) {
    const size_t sc = starts[idx].scStart;
    const size_t pl = starts[idx].payloadStart;
    const size_t end = (idx + 1 < starts.size()) ? starts[idx + 1].scStart : size;
    if (pl < end) {
      const int nalType = (data[pl] >> 1) & 0x3F;
      out.push_back({sc, end, nalType});
    }
  }
  return out;
}

std::vector<uint8_t> extractParamSets(const uint8_t* data, const std::vector<NalSpan>& nals) {
  size_t total = 0;
  for (const auto& n : nals) {
    if (n.type >= 32 && n.type <= 34) total += (n.end - n.start);
  }
  std::vector<uint8_t> out(total);
  size_t pos = 0;
  for (const auto& n : nals) {
    if (n.type >= 32 && n.type <= 34) {
      const size_t len = n.end - n.start;
      std::memcpy(out.data() + pos, data + n.start, len);
      pos += len;
    }
  }
  return out;
}

AMediaCodec* createDecoderForCandidate(int candidateIdx, std::string& chosenName) {
  static constexpr const char* kAll[] = {
      "c2.qti.hevc.decoder.low_latency",
      "c2.qti.hevc.decoder",
  };
  if (candidateIdx == 0) {
    for (const char* name : kAll) {
      if (AMediaCodec* c = AMediaCodec_createCodecByName(name)) {
        chosenName = name;
        return c;
      }
    }
  } else if (candidateIdx == 1) {
    if (AMediaCodec* c = AMediaCodec_createCodecByName(kAll[1])) {
      chosenName = kAll[1];
      return c;
    }
  }
  if (AMediaCodec* fallback = AMediaCodec_createDecoderByType("video/hevc")) {
    chosenName = "video/hevc(default)";
    return fallback;
  }
  chosenName.clear();
  return nullptr;
}

void populateFormat(AMediaFormat* fmt, const std::vector<uint8_t>& csd, bool lowLatency) {
  AMediaFormat_setString(fmt, AMEDIAFORMAT_KEY_MIME, "video/hevc");
  AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_WIDTH, 1920);
  AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_HEIGHT, 1080);
  AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_MAX_INPUT_SIZE, 2 * 1024 * 1024);
  AMediaFormat_setBuffer(fmt, AMEDIAFORMAT_KEY_CSD_0, csd.data(), csd.size());
  if (lowLatency) {
    AMediaFormat_setInt32(fmt, "low-latency", 1);
  }
  AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_PRIORITY, 0);
  AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_OPERATING_RATE, 240);
}

std::string formatNalList(const std::vector<NalSpan>& nals) {
  std::string out = "[";
  for (size_t i = 0; i < nals.size() && i < 12; ++i) {
    if (i > 0) out += ',';
    out += std::to_string(nals[i].type);
  }
  if (nals.size() > 12) out += ",...";
  out += ']';
  return out;
}

}  // namespace

NativeHevcDecoder::NativeHevcDecoder(Callbacks cb) : cb_(std::move(cb)) {}

NativeHevcDecoder::~NativeHevcDecoder() {
  stop();
  std::lock_guard<std::mutex> lk(mu_);
  if (oesWindow_) {
    ANativeWindow_release(oesWindow_);
    oesWindow_ = nullptr;
  }
  if (directWindow_) {
    ANativeWindow_release(directWindow_);
    directWindow_ = nullptr;
  }
}

void NativeHevcDecoder::start() {
  std::lock_guard<std::mutex> lk(mu_);
  if (running_) return;
  stopRequested_ = false;
  running_ = true;
  thread_ = std::thread(&NativeHevcDecoder::feedLoop, this);
}

void NativeHevcDecoder::stop() {
  {
    std::lock_guard<std::mutex> lk(mu_);
    if (!running_ && !thread_.joinable()) return;
    stopRequested_ = true;
    cv_.notify_all();
  }
  if (thread_.joinable()) thread_.join();
  {
    std::lock_guard<std::mutex> lk(mu_);
    running_ = false;
    pendingAus_.clear();
  }
}

void NativeHevcDecoder::setOesWindow(ANativeWindow* win) {
  std::lock_guard<std::mutex> lk(mu_);
  if (win == oesWindow_) return;
  if (oesWindow_) ANativeWindow_release(oesWindow_);
  oesWindow_ = win;
  if (oesWindow_) ANativeWindow_acquire(oesWindow_);
  pendingSurfaceSwitch_ = true;
  cv_.notify_one();
}

void NativeHevcDecoder::setDirectWindow(ANativeWindow* win) {
  std::lock_guard<std::mutex> lk(mu_);
  if (win == directWindow_) return;
  if (directWindow_) ANativeWindow_release(directWindow_);
  directWindow_ = win;
  if (directWindow_) ANativeWindow_acquire(directWindow_);
  pendingSurfaceSwitch_ = true;
  cv_.notify_one();
}

void NativeHevcDecoder::setPreferDirect(bool direct) {
  std::lock_guard<std::mutex> lk(mu_);
  if (preferDirect_ == direct) return;
  preferDirect_ = direct;
  pendingSurfaceSwitch_ = true;
  cv_.notify_one();
}

void NativeHevcDecoder::reset(maburgs::EngineMode mode) {
  {
    std::lock_guard<std::mutex> lk(mu_);
    mode_ = mode;
    needReset_ = true;
    armed_ = false;
    inDiscontRun_ = false;
    needInlineCsd_ = false;
    lastCsd_.clear();
    lastIdrReqMs_ = 0;
    idrBackoffMs_ = 300;
    keyPending_ = false;
    ptsHi_ = 0;
    havePts_ = false;
    lastRawPts_ = 0;
    codecCandidateIdx_ = 0;
    codecStartMs_ = 0;
    codecQueued_ = 0;
    codecOutputs_ = 0;
    rxAuTotal_ = 0;
    rxSid0_ = 0;
    rxSid1_ = 0;
    rxTrunc_ = 0;
    rxDiscontEdges_ = 0;
    queuedFrames_ = 0;
    outputFrames_ = 0;
    idrReqCount_ = 0;
    loggedAus_ = 0;
    lastStatLogMs_ = 0;
    pendingAus_.clear();
    hasPicture_.store(false, std::memory_order_release);
    usingDirectSurface_.store(false, std::memory_order_release);
    videoW_.store(1280, std::memory_order_release);
    videoH_.store(720, std::memory_order_release);
    cv_.notify_one();
  }
  if (cb_.onDirectSurfaceChanged) cb_.onDirectSurfaceChanged(false);
  std::lock_guard<std::mutex> mlk(metricsMu_);
  submitted_.clear();
  auBytes_.clear();
  drawTimesMs_.clear();
  hitchTimesMs_.clear();
  hitchesTotal_ = 0;
  lastDrawMs_ = 0;
  lastDecodeMs_ = -1.0;
  lastPresentMs_ = -1.0;
  lastCapToGlassMs_ = -1.0;
  prevPeriodMs_ = 16.67;
  lastPtsUs_ = -1;
}

void NativeHevcDecoder::enqueueAu(maburgs::Au&& au) {
  const int64_t nowMs = monoNowNs() / 1'000'000LL;
  {
    std::lock_guard<std::mutex> mlk(metricsMu_);
    auBytes_.push_back({nowMs, au.data.size()});
    while (!auBytes_.empty() && auBytes_.front().first < nowMs - 1000) {
      auBytes_.pop_front();
    }
  }

  if (au.sid > 1) return;

  std::lock_guard<std::mutex> lk(mu_);
  if (stopRequested_) return;
  ++rxAuTotal_;
  if (au.sid == 0) ++rxSid0_;
  else ++rxSid1_;

  constexpr size_t kMaxQueuedAus = 6;
  if (pendingAus_.size() >= kMaxQueuedAus) {
    auto hasIrap = [](const uint8_t* p, size_t n) {
      const auto nals = scanNals(p, n);
      for (const auto& nal : nals) {
        if (nal.type >= 16 && nal.type <= 21) return true;
      }
      return false;
    };
    const bool incomingBaseKey =
        au.sid == 0 && au.complete && !au.salvaged && hasIrap(au.data.data(), au.data.size());
    if (incomingBaseKey) {
      pendingAus_.clear();
    } else {
      auto isEvictableSid1 = [&](const QueuedAu& q) {
        return q.au.sid == 1 && !hasIrap(q.au.data.data(), q.au.data.size());
      };
      auto it = std::find_if(pendingAus_.begin(), pendingAus_.end(), isEvictableSid1);
      if (it != pendingAus_.end()) {
        pendingAus_.erase(it);
      } else if (au.sid == 1) {
        // Queue is full of base-layer frames: drop the enhancement frame
        // rather than evicting a base-layer reference.
        return;
      } else {
        // Dropping any base-layer non-key AU leaves later P/B frames with a
        // missing reference: flush, disarm until a clean base IRAP, and ask
        // for a key frame.
        pendingAus_.clear();
        armed_ = false;
        pollIdrLocked(nowMs);
        return;
      }
    }
  }
  pendingAus_.push_back({std::move(au), 0});
  cv_.notify_one();
}

ANativeWindow* NativeHevcDecoder::selectTargetWindowLocked() const {
  if (preferDirect_ && directWindow_) return directWindow_;
  return oesWindow_;
}

void NativeHevcDecoder::pollIdrLocked(int64_t nowMs) {
  if (mode_ != maburgs::EngineMode::Gs) return;
  if (nowMs - lastIdrReqMs_ >= idrBackoffMs_) {
    lastIdrReqMs_ = nowMs;
    ++idrReqCount_;
    if (cb_.onWantIdr) cb_.onWantIdr();
  }
}

uint64_t NativeHevcDecoder::unwrapPtsLocked(uint32_t rawPtsUs) {
  if (havePts_ && rawPtsUs < lastRawPts_ && (lastRawPts_ - rawPtsUs) > 0x80000000U) {
    ptsHi_ += 0x100000000ULL;
  }
  havePts_ = true;
  lastRawPts_ = rawPtsUs;
  return ptsHi_ + static_cast<uint64_t>(rawPtsUs);
}

void NativeHevcDecoder::maybeLogStatsLocked(int64_t nowMs) {
  if (rxAuTotal_ == 0) return;
  if (lastStatLogMs_ != 0 && nowMs - lastStatLogMs_ < 5000) return;
  lastStatLogMs_ = nowMs;
  LOGI("stats rxAu=%llu sid0=%llu sid1=%llu trunc=%llu discont=%llu armed=%d queued=%llu out=%llu idrReq=%llu codec=%d cand=%d direct=%d",
       static_cast<unsigned long long>(rxAuTotal_),
       static_cast<unsigned long long>(rxSid0_),
       static_cast<unsigned long long>(rxSid1_),
       static_cast<unsigned long long>(rxTrunc_),
       static_cast<unsigned long long>(rxDiscontEdges_),
       armed_ ? 1 : 0,
       static_cast<unsigned long long>(queuedFrames_),
       static_cast<unsigned long long>(outputFrames_),
       static_cast<unsigned long long>(idrReqCount_),
       activeCodec_ ? 1 : 0,
       codecCandidateIdx_,
       usingDirectSurface_.load(std::memory_order_acquire) ? 1 : 0);
}

void NativeHevcDecoder::destroyCodec() {
  AMediaCodec* c = nullptr;
  {
    std::lock_guard<std::mutex> lk(mu_);
    c = activeCodec_;
    activeCodec_ = nullptr;
    activeWindow_ = nullptr;
    codecStartMs_ = 0;
    codecQueued_ = 0;
    codecOutputs_ = 0;
    usingDirectSurface_.store(false, std::memory_order_release);
  }
  if (cb_.onDirectSurfaceChanged) cb_.onDirectSurfaceChanged(false);
  if (!c) return;
  AMediaCodec_stop(c);
  AMediaCodec_delete(c);
}

bool NativeHevcDecoder::configureCodec(ANativeWindow* win, const std::vector<uint8_t>& csd) {
  destroyCodec();
  if (!win || csd.empty()) return false;

  int cand = 0;
  {
    std::lock_guard<std::mutex> lk(mu_);
    cand = codecCandidateIdx_;
  }

  for (int retry = 0; retry < 3; ++retry) {
    const int tryCand = (cand + retry) % 3;
    std::string chosenName;
    AMediaCodec* c = createDecoderForCandidate(tryCand, chosenName);
    if (!c) return false;

    AMediaFormat* fmt = AMediaFormat_new();
    const bool lowLat = (tryCand == 0);
    populateFormat(fmt, csd, lowLat);
    const media_status_t cfgSt = AMediaCodec_configure(c, fmt, win, nullptr, 0);
    AMediaFormat_delete(fmt);

    if (cfgSt != AMEDIA_OK) {
      LOGW("AMediaCodec_configure failed (%s cand=%d status=%d)", chosenName.c_str(), tryCand,
           static_cast<int>(cfgSt));
      AMediaCodec_delete(c);
      continue;
    }

    if (AMediaCodec_start(c) != AMEDIA_OK) {
      LOGE("AMediaCodec_start failed (%s cand=%d)", chosenName.c_str(), tryCand);
      AMediaCodec_stop(c);
      AMediaCodec_delete(c);
      continue;
    }

    bool direct = false;
    {
      std::lock_guard<std::mutex> lk(mu_);
      codecCandidateIdx_ = tryCand;
      activeCodec_ = c;
      activeWindow_ = win;
      codecError_ = false;
      needReconfigure_ = false;
      codecStartMs_ = monoNowNs() / 1'000'000LL;
      codecQueued_ = 0;
      codecOutputs_ = 0;
      direct = (win == directWindow_ && directWindow_ != nullptr);
      usingDirectSurface_.store(direct, std::memory_order_release);
    }
    LOGI("configured HEVC decoder %s (cand=%d win=%p direct=%d csd=%zu)", chosenName.c_str(),
         tryCand, static_cast<void*>(win), direct ? 1 : 0, csd.size());
    return true;
  }
  return false;
}

bool NativeHevcDecoder::drainOutputs(AMediaCodec* codec, int64_t firstTimeoutUs) {
  if (!codec) return false;
  bool any = false;
  int64_t timeoutUs = firstTimeoutUs;
  for (int iter = 0; iter < 16; ++iter) {
    AMediaCodecBufferInfo info{};
    const ssize_t idx = AMediaCodec_dequeueOutputBuffer(codec, &info, timeoutUs);
    timeoutUs = 0;
    if (idx >= 0) {
      any = true;
      handleOutputAvailable(codec, static_cast<int32_t>(idx), info);
    } else if (idx == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
      any = true;
      if (AMediaFormat* fmt = AMediaCodec_getOutputFormat(codec)) {
        handleFormatChanged(codec, fmt);
        AMediaFormat_delete(fmt);
      }
    } else if (idx == AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED) {
      continue;
    } else if (idx == AMEDIACODEC_INFO_TRY_AGAIN_LATER) {
      break;
    } else {
      LOGW("AMediaCodec_dequeueOutputBuffer error %zd", idx);
      std::lock_guard<std::mutex> lk(mu_);
      if (codec == activeCodec_) codecError_ = true;
      break;
    }
  }
  return any;
}

void NativeHevcDecoder::feedLoop() {
  setpriority(PRIO_PROCESS, 0, -16);

  while (true) {
    bool doReset = false;
    bool doErrorRecovery = false;
    bool doSurfaceSwitch = false;
    ANativeWindow* targetWin = nullptr;
    AMediaCodec* codecSnapshot = nullptr;
    bool hasPending = false;
    std::vector<uint8_t> csdCopy;

    {
      std::lock_guard<std::mutex> lk(mu_);
      const int64_t nowMs = monoNowNs() / 1'000'000LL;
      maybeLogStatsLocked(nowMs);
      if (stopRequested_) break;
      if (needReset_) {
        doReset = true;
        needReset_ = false;
      } else if (codecError_) {
        doErrorRecovery = true;
        codecError_ = false;
      } else if (pendingSurfaceSwitch_ && activeCodec_) {
        targetWin = selectTargetWindowLocked();
        pendingSurfaceSwitch_ = false;
        if (targetWin != activeWindow_) {
          doSurfaceSwitch = true;
          codecSnapshot = activeCodec_;
        }
      } else if (activeCodec_ && codecOutputs_ == 0 && codecQueued_ >= 5 &&
                 codecStartMs_ > 0 && (nowMs - codecStartMs_) >= 2500) {
        LOGW("decoder produced 0 outputs after %llu queued frames (%lld ms), switching candidate",
             static_cast<unsigned long long>(codecQueued_),
             static_cast<long long>(nowMs - codecStartMs_));
        codecCandidateIdx_ = (codecCandidateIdx_ + 1) % 3;
        doErrorRecovery = true;
      } else {
        codecSnapshot = activeCodec_;
        hasPending = !pendingAus_.empty();
      }
    }

    if (doReset) {
      destroyCodec();
      continue;
    }

    if (doErrorRecovery) {
      destroyCodec();
      const int64_t nowMs = monoNowNs() / 1'000'000LL;
      std::lock_guard<std::mutex> lk(mu_);
      if (keyPending_) {
        idrBackoffMs_ = std::min<int64_t>(idrBackoffMs_ * 2, 4800);
        keyPending_ = false;
      }
      armed_ = false;
      pollIdrLocked(nowMs);
      continue;
    }

    if (doSurfaceSwitch) {
      if (!targetWin) {
        destroyCodec();
        continue;
      }
      const media_status_t st = AMediaCodec_setOutputSurface(codecSnapshot, targetWin);
      bool nowDirect = false;
      bool notifyDirect = false;
      if (st == AMEDIA_OK) {
        std::lock_guard<std::mutex> lk(mu_);
        if (activeCodec_ == codecSnapshot) {
          activeWindow_ = targetWin;
          nowDirect = (targetWin == directWindow_ && directWindow_ != nullptr);
          usingDirectSurface_.store(nowDirect, std::memory_order_release);
          notifyDirect = true;
        }
      } else {
        LOGW("setOutputSurface failed (%d), will reconfigure on next IRAP", static_cast<int>(st));
        std::lock_guard<std::mutex> lk(mu_);
        needReconfigure_ = true;
        pollIdrLocked(monoNowNs() / 1'000'000LL);
      }
      if (notifyDirect && cb_.onDirectSurfaceChanged) {
        cb_.onDirectSurfaceChanged(nowDirect);
      }
      continue;
    }

    if (codecSnapshot) {
      drainOutputs(codecSnapshot, hasPending ? 0 : 4000);
    }

    if (!hasPending) {
      std::unique_lock<std::mutex> lk(mu_);
      const auto waitMs = codecSnapshot ? std::chrono::milliseconds(4) : std::chrono::milliseconds(500);
      cv_.wait_for(lk, waitMs, [&] {
        return stopRequested_ || needReset_ || codecError_ ||
               (pendingSurfaceSwitch_ && activeCodec_) || !pendingAus_.empty();
      });
      maybeLogStatsLocked(monoNowNs() / 1'000'000LL);
      continue;
    }

    // Pull one AU to examine or submit.
    QueuedAu qau;
    bool haveAu = false;
    {
      std::lock_guard<std::mutex> lk(mu_);
      if (!pendingAus_.empty()) {
        qau = std::move(pendingAus_.front());
        pendingAus_.pop_front();
        haveAu = true;
      }
    }
    if (!haveAu) continue;

    const auto& data = qau.au.data;
    const int64_t nowMs = monoNowNs() / 1'000'000LL;
    const bool discont = (qau.au.flags & 0x02) != 0;
    const bool salvaged = qau.au.salvaged;
    const std::vector<NalSpan> nals = scanNals(data.data(), data.size());

    bool isIrap = false;
    bool hasVps = false, hasSps = false, hasPps = false;
    for (const auto& n : nals) {
      if (n.type >= 16 && n.type <= 21) isIrap = true;
      if (n.type == 32) hasVps = true;
      else if (n.type == 33) hasSps = true;
      else if (n.type == 34) hasPps = true;
    }
    const bool hasParamSets = hasVps && hasSps && hasPps;

    bool shouldDestroyForDiscont = false;
    bool shouldConfigure = false;
    bool skipAu = false;
    {
      std::lock_guard<std::mutex> lk(mu_);
      if (loggedAus_ < 8) {
        ++loggedAus_;
        const std::string nl = formatNalList(nals);
        LOGI("au#%llu sid=%u len=%zu comp=%d salv=%d flags=0x%02x nals=%s",
             static_cast<unsigned long long>(loggedAus_), qau.au.sid, data.size(),
             qau.au.complete ? 1 : 0, salvaged ? 1 : 0, qau.au.flags, nl.c_str());
      }
      maybeLogStatsLocked(nowMs);
      const bool discontEdge = discont && !inDiscontRun_;
      inDiscontRun_ = discont;
      if (discontEdge) {
        ++rxDiscontEdges_;
        if (armed_ || activeCodec_) {
          armed_ = false;
          shouldDestroyForDiscont = true;
        }
      }
      if (qau.au.complete && hasParamSets) {
        std::vector<uint8_t> newCsd = extractParamSets(data.data(), nals);
        if (!newCsd.empty() && newCsd != lastCsd_) {
          lastCsd_ = std::move(newCsd);
          if (activeCodec_) needReconfigure_ = true;
        }
      }
      if (!qau.au.complete && !salvaged) {
        ++rxTrunc_;
        if (!armed_) pollIdrLocked(nowMs);
        skipAu = true;
      } else if (!armed_) {
        if (qau.au.sid != 0 || !qau.au.complete || salvaged || !isIrap || lastCsd_.empty()) {
          pollIdrLocked(nowMs);
          skipAu = true;
        } else {
          armed_ = true;
          needInlineCsd_ = true;
        }
      }
      if (!skipAu && !shouldDestroyForDiscont &&
          (!activeCodec_ || (needReconfigure_ && qau.au.complete && isIrap))) {
        targetWin = selectTargetWindowLocked();
        if (!targetWin || lastCsd_.empty()) {
          if (lastCsd_.empty()) {
            armed_ = false;
            pollIdrLocked(nowMs);
          }
          skipAu = true;
        } else {
          csdCopy = lastCsd_;
          shouldConfigure = true;
        }
      }
    }

    if (shouldDestroyForDiscont) {
      destroyCodec();
      std::lock_guard<std::mutex> lk(mu_);
      if (!armed_ && qau.au.complete && !salvaged && isIrap && !lastCsd_.empty()) {
        armed_ = true;
        needInlineCsd_ = true;
        targetWin = selectTargetWindowLocked();
        if (targetWin) {
          csdCopy = lastCsd_;
          shouldConfigure = true;
        } else {
          continue;
        }
      } else {
        pollIdrLocked(nowMs);
        continue;
      }
    }

    if (skipAu) continue;

    if (shouldConfigure) {
      if (!configureCodec(targetWin, csdCopy)) {
        std::lock_guard<std::mutex> lk(mu_);
        armed_ = false;
        idrBackoffMs_ = std::min<int64_t>(idrBackoffMs_ * 2, 4800);
        pollIdrLocked(nowMs);
        continue;
      }
      if (cb_.onDirectSurfaceChanged) {
        cb_.onDirectSurfaceChanged(usingDirectSurface_.load(std::memory_order_acquire));
      }
      std::lock_guard<std::mutex> lk(mu_);
      needInlineCsd_ = true;
    }

    {
      std::lock_guard<std::mutex> lk(mu_);
      codecSnapshot = activeCodec_;
    }
    if (!codecSnapshot) continue;

    // Acquire an input buffer synchronously while draining outputs so the codec never backs up.
    ssize_t inIdx = -1;
    bool inputAborted = false;
    bool inputTimedOut = false;
    const int64_t waitStartMs = monoNowNs() / 1'000'000LL;
    while (true) {
      {
        std::lock_guard<std::mutex> lk(mu_);
        if (stopRequested_ || needReset_ || codecError_ || codecSnapshot != activeCodec_) {
          inputAborted = true;
          break;
        }
      }
      const ssize_t idx = AMediaCodec_dequeueInputBuffer(codecSnapshot, 5000);
      if (idx >= 0) {
        inIdx = idx;
        break;
      }
      if (idx == AMEDIACODEC_INFO_TRY_AGAIN_LATER) {
        drainOutputs(codecSnapshot, 2000);
        if ((monoNowNs() / 1'000'000LL) - waitStartMs >= 2000) {
          inputTimedOut = true;
          break;
        }
        continue;
      }
      LOGW("AMediaCodec_dequeueInputBuffer error %zd", idx);
      {
        std::lock_guard<std::mutex> lk(mu_);
        codecError_ = true;
      }
      inputAborted = true;
      break;
    }
    if (inputAborted) continue;
    if (inputTimedOut) {
      LOGW("timed out waiting for AMediaCodec input buffer, resetting decoder");
      destroyCodec();
      std::lock_guard<std::mutex> lk(mu_);
      armed_ = false;
      pollIdrLocked(monoNowNs() / 1'000'000LL);
      continue;
    }

    std::vector<uint8_t> csdPrefix;
    {
      std::lock_guard<std::mutex> lk(mu_);
      if (needInlineCsd_) {
        if (!hasParamSets && !lastCsd_.empty()) {
          csdPrefix = lastCsd_;
        }
        needInlineCsd_ = false;
      }
    }

    const size_t totalSize = csdPrefix.size() + data.size();
    size_t bufCap = 0;
    uint8_t* dst = AMediaCodec_getInputBuffer(codecSnapshot, static_cast<size_t>(inIdx), &bufCap);
    if (!dst || totalSize > bufCap) {
      LOGW("input buffer too small or null (need=%zu cap=%zu)", totalSize, bufCap);
      AMediaCodec_queueInputBuffer(codecSnapshot, static_cast<size_t>(inIdx), 0, 0,
                                   static_cast<uint64_t>(qau.au.pts_us), 0);
      continue;
    }
    if (!csdPrefix.empty()) {
      std::memcpy(dst, csdPrefix.data(), csdPrefix.size());
    }
    if (!data.empty()) {
      std::memcpy(dst + csdPrefix.size(), data.data(), data.size());
    }

    const int64_t submitNs = monoNowNs();
    const int64_t capUs =
        qau.au.cap_to_complete_us ? static_cast<int64_t>(*qau.au.cap_to_complete_us) : -1;
    uint64_t ptsUs = 0;
    {
      std::lock_guard<std::mutex> lk(mu_);
      ptsUs = unwrapPtsLocked(qau.au.pts_us);
    }

    {
      std::lock_guard<std::mutex> mlk(metricsMu_);
      if (submitted_.size() > 64) submitted_.clear();
      submitted_[ptsUs] = {submitNs, capUs, discont, qau.au.pts_us};
      if (lastPtsUs_ >= 0) {
        const int64_t dUs = (static_cast<int64_t>(qau.au.pts_us) - lastPtsUs_) & 0xFFFFFFFFLL;
        if (dUs >= 4000 && dUs <= 100000) {
          prevPeriodMs_ = prevPeriodMs_ * 0.9 + (static_cast<double>(dUs) / 1000.0) * 0.1;
        }
      }
      lastPtsUs_ = static_cast<int64_t>(qau.au.pts_us);
    }

    {
      std::lock_guard<std::mutex> lk(mu_);
      if (isIrap) keyPending_ = true;
    }

    const uint32_t codecFlags = isIrap ? 1u : 0u;  // AMEDIACODEC_BUFFER_FLAG_KEY_FRAME
    const media_status_t qSt = AMediaCodec_queueInputBuffer(
        codecSnapshot, static_cast<size_t>(inIdx), 0, totalSize, ptsUs, codecFlags);
    if (qSt != AMEDIA_OK) {
      LOGE("AMediaCodec_queueInputBuffer failed: %d (size=%zu key=%d)", static_cast<int>(qSt),
           totalSize, isIrap ? 1 : 0);
      std::lock_guard<std::mutex> lk(mu_);
      codecError_ = true;
    } else {
      std::lock_guard<std::mutex> lk(mu_);
      ++queuedFrames_;
      ++codecQueued_;
    }

    drainOutputs(codecSnapshot, 0);
  }

  destroyCodec();
}

void NativeHevcDecoder::handleOutputAvailable(AMediaCodec* codec, int32_t index,
                                              const AMediaCodecBufferInfo& info) {
  {
    std::lock_guard<std::mutex> lk(mu_);
    if (codec != activeCodec_ || stopRequested_) return;
    keyPending_ = false;
    idrBackoffMs_ = 300;
    ++outputFrames_;
    ++codecOutputs_;
  }

  AMediaCodec_releaseOutputBuffer(codec, static_cast<size_t>(index), true);

  const int64_t nowMonoNs = monoNowNs();
  const int64_t nowMs = nowMonoNs / 1'000'000LL;
  uint32_t ptsUs = static_cast<uint32_t>(info.presentationTimeUs);

  double periodUs = 1'000'000.0 / 90.0;
  int64_t lastLatchMonoNs = 0;
  int64_t latchToDisplayNs = 0;
  if (cb_.queryDisplayTiming) {
    cb_.queryDisplayTiming(periodUs, lastLatchMonoNs, latchToDisplayNs);
  }

  double marginUs = std::numeric_limits<double>::quiet_NaN();
  double presentMs = -1.0;
  if (periodUs > 1000.0 && lastLatchMonoNs > 0) {
    const double deltaUs = static_cast<double>(nowMonoNs - lastLatchMonoNs) / 1000.0;
    double intoCycle = std::fmod(deltaUs, periodUs);
    if (intoCycle < 0.0) intoCycle += periodUs;
    marginUs = periodUs - intoCycle;
    const double latchToDispUs = static_cast<double>(std::max<int64_t>(0, latchToDisplayNs)) / 1000.0;
    presentMs = (marginUs + latchToDispUs) / 1000.0;
  }

  double decodeMs = -1.0;
  int64_t capToCompleteUs = -1;
  bool discont = false;
  double capToGlassMs = -1.0;
  bool isGs = false;
  {
    std::lock_guard<std::mutex> lk(mu_);
    isGs = (mode_ == maburgs::EngineMode::Gs);
  }

  {
    std::lock_guard<std::mutex> mlk(metricsMu_);
    const auto it = submitted_.find(static_cast<uint64_t>(info.presentationTimeUs));
    if (it != submitted_.end()) {
      decodeMs = static_cast<double>(nowMonoNs - it->second.submitMonoNs) / 1'000'000.0;
      capToCompleteUs = it->second.capToCompleteUs;
      discont = it->second.discont;
      ptsUs = it->second.rawPtsUs;
      submitted_.erase(it);
    }
    if (isGs && capToCompleteUs >= 0 && decodeMs >= 0.0 && presentMs >= 0.0) {
      capToGlassMs = static_cast<double>(capToCompleteUs) / 1000.0 + decodeMs + presentMs;
    }
    emitMetricsLocked(nowMs, decodeMs, presentMs, capToGlassMs);
  }

  const bool first = !hasPicture_.exchange(true, std::memory_order_acq_rel);
  if (first) {
    LOGI("first decoded output frame %dx%d decodeMs=%.1f direct=%d",
         videoW_.load(std::memory_order_acquire), videoH_.load(std::memory_order_acquire),
         decodeMs, usingDirectSurface_.load(std::memory_order_acquire) ? 1 : 0);
    if (cb_.onVideoSize) {
      cb_.onVideoSize(videoW_.load(std::memory_order_acquire),
                      videoH_.load(std::memory_order_acquire));
    }
  }

  if (cb_.onFrameDecoded) {
    DecodedFrameInfo dfi;
    dfi.ptsUs = ptsUs;
    dfi.decodeDoneMonoUs = static_cast<uint64_t>(nowMonoNs / 1000LL);
    dfi.decodeMs = decodeMs;
    dfi.marginUs = marginUs;
    dfi.periodUs = periodUs;
    dfi.capToCompleteUs = capToCompleteUs;
    dfi.discont = discont;
    cb_.onFrameDecoded(dfi);
  }
}

void NativeHevcDecoder::handleFormatChanged(AMediaCodec* codec, AMediaFormat* format) {
  {
    std::lock_guard<std::mutex> lk(mu_);
    if (codec != activeCodec_) return;
  }
  int32_t w = 0, h = 0;
  AMediaFormat_getInt32(format, AMEDIAFORMAT_KEY_WIDTH, &w);
  AMediaFormat_getInt32(format, AMEDIAFORMAT_KEY_HEIGHT, &h);
  int32_t cl = 0, cr = 0, ct = 0, cb = 0;
  if (AMediaFormat_getInt32(format, "crop-left", &cl) &&
      AMediaFormat_getInt32(format, "crop-right", &cr) && cr >= cl) {
    w = cr - cl + 1;
  }
  if (AMediaFormat_getInt32(format, "crop-top", &ct) &&
      AMediaFormat_getInt32(format, "crop-bottom", &cb) && cb >= ct) {
    h = cb - ct + 1;
  }
  if (w > 0 && h > 0) {
    LOGI("output format %dx%d", w, h);
    videoW_.store(w, std::memory_order_release);
    videoH_.store(h, std::memory_order_release);
    if (cb_.onVideoSize) cb_.onVideoSize(w, h);
  }
}

void NativeHevcDecoder::emitMetricsLocked(int64_t nowMs, double decodeMs, double presentMs,
                                          double capToGlassMs) {
  if (decodeMs >= 0.0) lastDecodeMs_ = decodeMs;
  if (presentMs >= 0.0) lastPresentMs_ = presentMs;
  if (capToGlassMs >= 0.0) lastCapToGlassMs_ = capToGlassMs;

  if (lastDrawMs_ > 0 && static_cast<double>(nowMs - lastDrawMs_) > prevPeriodMs_ * 1.5) {
    hitchTimesMs_.push_back(nowMs);
    ++hitchesTotal_;
  }
  lastDrawMs_ = nowMs;
  drawTimesMs_.push_back(nowMs);
  while (!drawTimesMs_.empty() && drawTimesMs_.front() < nowMs - 1000) {
    drawTimesMs_.pop_front();
  }
  while (!hitchTimesMs_.empty() && hitchTimesMs_.front() < nowMs - 60000) {
    hitchTimesMs_.pop_front();
  }
  while (!auBytes_.empty() && auBytes_.front().first < nowMs - 1000) {
    auBytes_.pop_front();
  }

  size_t totalBytes = 0;
  for (const auto& p : auBytes_) totalBytes += p.second;
  const double bitrateMbps = (static_cast<double>(totalBytes) * 8.0) / 1'000'000.0;
  const double fps = static_cast<double>(drawTimesMs_.size());

  double jitter = 0.0;
  if (drawTimesMs_.size() >= 2) {
    double sumDiff = 0.0;
    for (size_t i = 1; i < drawTimesMs_.size(); ++i) {
      const double dt = static_cast<double>(drawTimesMs_[i] - drawTimesMs_[i - 1]);
      sumDiff += std::abs(dt - prevPeriodMs_);
    }
    jitter = sumDiff / static_cast<double>(drawTimesMs_.size() - 1);
  }

  if (cb_.onMetrics) {
    VideoMetricsSnapshot snap;
    snap.bitrateMbps = bitrateMbps;
    snap.fps = fps;
    snap.jitterMs = jitter;
    snap.decodeMs = lastDecodeMs_;
    snap.presentMs = lastPresentMs_;
    snap.capToGlassMs = lastCapToGlassMs_;
    snap.hitches60 = static_cast<int>(hitchTimesMs_.size());
    snap.hitchesTotal = hitchesTotal_;
    snap.videoW = videoW_.load(std::memory_order_acquire);
    snap.videoH = videoH_.load(std::memory_order_acquire);
    cb_.onMetrics(snap);
  }
}

}  // namespace maburquest

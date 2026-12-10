#pragma once

#include <android/native_window.h>
#include <media/NdkMediaError.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <limits>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

#include "quest_gs_engine.h"

struct AMediaCodec;
struct AMediaCodecBufferInfo;
struct AMediaFormat;

namespace maburquest {

struct DecodedFrameInfo {
  uint32_t ptsUs = 0;
  uint64_t decodeDoneMonoUs = 0;
  double decodeMs = -1.0;
  double marginUs = std::numeric_limits<double>::quiet_NaN();
  double periodUs = 1000000.0 / 90.0;
  int64_t capToCompleteUs = -1;
  bool discont = false;
};

class NativeHevcDecoder {
 public:
  struct Callbacks {
    std::function<void()> onWantIdr;
    std::function<void(int w, int h)> onVideoSize;
    std::function<void(bool direct)> onDirectSurfaceChanged;
    std::function<void(const DecodedFrameInfo&)> onFrameDecoded;
    std::function<void(const VideoMetricsSnapshot&)> onMetrics;
    std::function<void(double& periodUs, int64_t& lastLatchMonoNs, int64_t& latchToDisplayNs)>
        queryDisplayTiming;
  };

  explicit NativeHevcDecoder(Callbacks cb);
  ~NativeHevcDecoder();

  void start();
  void stop();

  void setOesWindow(ANativeWindow* win);
  void setDirectWindow(ANativeWindow* win);
  void setPreferDirect(bool direct);

  void reset(maburgs::EngineMode mode);
  void enqueueAu(maburgs::Au&& au);

  bool hasPicture() const { return hasPicture_.load(std::memory_order_acquire); }
  bool usingDirectSurface() const { return usingDirectSurface_.load(std::memory_order_acquire); }
  int videoWidth() const { return videoW_.load(std::memory_order_acquire); }
  int videoHeight() const { return videoH_.load(std::memory_order_acquire); }

 private:
  struct QueuedAu {
    maburgs::Au au;
    uint64_t capUs = 0;
  };

  struct SubmittedInfo {
    int64_t submitMonoNs = 0;
    int64_t capToCompleteUs = -1;
    bool discont = false;
    uint32_t rawPtsUs = 0;
  };

  void feedLoop();
  void destroyCodec();
  bool configureCodec(ANativeWindow* win, const std::vector<uint8_t>& csd);
  bool drainOutputs(AMediaCodec* codec, int64_t firstTimeoutUs);
  ANativeWindow* selectTargetWindowLocked() const;
  void pollIdrLocked(int64_t nowMs);
  uint64_t unwrapPtsLocked(uint32_t rawPtsUs);
  void maybeLogStatsLocked(int64_t nowMs);
  void emitMetricsLocked(int64_t nowMs, double decodeMs, double presentMs, double capToGlassMs);

  void handleOutputAvailable(AMediaCodec* codec, int32_t index, const AMediaCodecBufferInfo& info);
  void handleFormatChanged(AMediaCodec* codec, AMediaFormat* format);

  Callbacks cb_;
  std::thread thread_;

  mutable std::mutex mu_;
  std::condition_variable cv_;
  bool running_ = false;
  bool stopRequested_ = false;

  maburgs::EngineMode mode_ = maburgs::EngineMode::Spotter;
  bool preferDirect_ = false;
  ANativeWindow* oesWindow_ = nullptr;
  ANativeWindow* directWindow_ = nullptr;
  ANativeWindow* activeWindow_ = nullptr;
  bool pendingSurfaceSwitch_ = false;
  bool needReset_ = false;
  bool codecError_ = false;
  bool needReconfigure_ = false;

  std::deque<QueuedAu> pendingAus_;
  AMediaCodec* activeCodec_ = nullptr;

  int codecCandidateIdx_ = 0;
  int64_t codecStartMs_ = 0;
  uint64_t codecQueued_ = 0;
  uint64_t codecOutputs_ = 0;

  bool armed_ = false;
  bool inDiscontRun_ = false;
  bool needInlineCsd_ = false;
  std::vector<uint8_t> lastCsd_;
  int64_t lastIdrReqMs_ = 0;
  int64_t idrBackoffMs_ = 300;
  bool keyPending_ = false;
  uint64_t ptsHi_ = 0;
  bool havePts_ = false;
  uint32_t lastRawPts_ = 0;

  uint64_t rxAuTotal_ = 0;
  uint64_t rxSid0_ = 0;
  uint64_t rxSid1_ = 0;
  uint64_t rxTrunc_ = 0;
  uint64_t rxDiscontEdges_ = 0;
  uint64_t queuedFrames_ = 0;
  uint64_t outputFrames_ = 0;
  uint64_t idrReqCount_ = 0;
  uint64_t loggedAus_ = 0;
  int64_t lastStatLogMs_ = 0;

  std::atomic<bool> hasPicture_{false};
  std::atomic<bool> usingDirectSurface_{false};
  std::atomic<int> videoW_{1280};
  std::atomic<int> videoH_{720};

  std::mutex metricsMu_;
  std::unordered_map<uint64_t, SubmittedInfo> submitted_;
  std::deque<std::pair<int64_t, size_t>> auBytes_;
  std::deque<int64_t> drawTimesMs_;
  std::deque<int64_t> hitchTimesMs_;
  int hitchesTotal_ = 0;
  int64_t lastDrawMs_ = 0;
  double lastDecodeMs_ = -1.0;
  double lastPresentMs_ = -1.0;
  double lastCapToGlassMs_ = -1.0;
  double prevPeriodMs_ = 16.67;
  int64_t lastPtsUs_ = -1;
};

}  // namespace maburquest

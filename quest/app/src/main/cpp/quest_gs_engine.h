#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "gs_engine.h"
#include "gs_layer.h"
#include "gs_snapshot.h"

namespace maburquest {

struct VideoMetricsSnapshot {
  double bitrateMbps = 0.0;
  double fps = 0.0;
  double jitterMs = 0.0;
  double decodeMs = -1.0;
  double presentMs = -1.0;
  double capToGlassMs = -1.0;
  int hitches60 = 0;
  int hitchesTotal = 0;
  int videoW = 0;
  int videoH = 0;
};

class QuestGsEngine {
 public:
  struct Callbacks {
    std::function<void(maburgs::Au&&)> onAu;
    std::function<void(int rows, int cols, const uint16_t* cells)> onOsd;
    std::function<void(const std::string& json)> onStats;
    std::function<void(const std::string& json)> onParams;
    std::function<void(const std::string& json)> onCalState;
    std::function<void(const std::string& json)> onOtaState;
    std::function<void(int ch)> onChannel;
    std::function<void(const std::string& err)> onError;
    std::function<void(const std::string& state, const std::string& mode, int ch, int w)> onSessionState;
    std::function<void(const std::string& name, uint64_t bytes, int err)> onRecClosed;
    std::function<void(float srcHz)> onSourceHz;
    std::function<void(bool armed)> onDroneArmed;
    std::function<void(const maburplay::GsSnapshot&, bool stale, const maburplay::GsPlayerState&)>
        onLinkStats;
  };

  struct StartOpts {
    std::string defaultConfigPath;
    std::string calLogDir;
    std::string overlayToml;
    maburgs::EngineMode mode = maburgs::EngineMode::Spotter;
    int ch = 40;
    int width = 20;
    std::string relayAddr;    // empty = no relay
    std::vector<int> usbFds;  // granted USB cards, opened by the app (quest_cards.h picks)
    float displayHz = 90.f;
  };

  explicit QuestGsEngine(Callbacks cb);
  ~QuestGsEngine();

  void start(StartOpts opts);
  void stop();

  void setVtxRec(bool on);
  void setLocalRec(bool on, const std::string& fullPath, const std::string& fileName);
  void requestIdr();
  void setPhaseLock(bool enabled);
  void setColortransEnabled(bool enabled) { colortrans_.store(enabled, std::memory_order_relaxed); }
  void setDisplayHz(float hz) { displayHz_.store(hz, std::memory_order_relaxed); }
  void paramRefresh();
  void paramSet(const std::string& id, const std::string& text);
  void calStart(const std::vector<std::string>& tokens);
  void calAbort();
  void otaStart(const std::string& filePath, const std::string& sha256Hex,
                const std::string& targetVersion);
  void otaCancel();
  void otaRefreshIdent();
  void updateVideoMetrics(const VideoMetricsSnapshot& m);
  void onDecodedFrame(uint32_t ptsUs, double marginUs, double periodUs, uint64_t nowUs,
                      bool discont);

 private:
  struct PhaseSample {
    uint32_t ptsUs = 0;
    double marginUs = 0.0;
    double periodUs = 16667.0;
    uint64_t nowUs = 0;
    bool discont = false;
  };

  void run(StartOpts opts);

  Callbacks cb_;
  std::thread thread_;
  std::atomic<bool> stopRequested_{false};
  std::atomic<bool> running_{false};
  std::atomic<int> recWish_{-1};
  std::atomic<uint32_t> idrReq_{0};
  std::atomic<bool> phaseLock_{true};
  std::atomic<bool> colortrans_{true};
  std::atomic<float> displayHz_{90.f};

  std::mutex lrecMu_;
  uint32_t lrecSeq_ = 0;
  bool lrecOn_ = false;
  std::string lrecPath_;
  std::string lrecName_;

  std::mutex paramMu_;
  bool paramRefresh_ = false;
  std::vector<std::pair<std::string, std::string>> paramSets_;

  std::mutex calMu_;
  bool calStartPending_ = false;
  std::vector<std::string> calStartTokens_;
  bool calAbortPending_ = false;

  std::mutex otaMu_;
  bool otaStartPending_ = false;
  bool otaCancelPending_ = false;
  bool otaIdentRefreshPending_ = false;
  std::string otaFilePath_;
  std::string otaSha256Hex_;
  std::string otaTargetVersion_;

  std::mutex metricsMu_;
  VideoMetricsSnapshot metrics_{};
  struct LatSample {
    uint64_t tsUs = 0;
    double ms = 0.0;
  };
  std::deque<LatSample> latWindow_;

  std::atomic<bool> haveDecodedFrames_{false};
  std::mutex phaseMu_;
  std::vector<PhaseSample> pendingPhase_;
};

}  // namespace maburquest

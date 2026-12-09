#pragma once

#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <jni.h>
#include <time.h>
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

#include <atomic>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

#include "gl_renderer.h"
#include "spatial_state.h"

namespace maburquest {

class XrApp {
 public:
  struct Callbacks {
    std::function<void(int oesTex)> onVideoTextureReady;
    std::function<void(ANativeWindow* directWin)> onDirectVideoWindowReady;
    std::function<void(jobject surface, int width, int height)> onSettingsSurfaceReady;
    std::function<void(const std::vector<UiPointerEvent>&)> onUiEvents;
    std::function<void()> onPollVideoTexture;
    std::function<void(bool fpvGoggles, bool passthrough, bool settingsVisible,
                       bool handTrackingEnabled, bool disableHandsWhenArmed, bool droneArmed,
                       bool linkStatsOnFpv, bool linkStatsFloating,
                       float screenW, float gogglesFovDeg, float displayHz)>
        onSpatialStateChanged;
  };

  XrApp(JavaVM* vm, jobject activityGlobalRef, Callbacks cb);
  ~XrApp();

  void start();
  void stop();
  void onActivityResume();
  void onActivityPause();

  GlRenderer& renderer() { return renderer_; }

  void setFpvGogglesMode(bool on);
  void recenterWindows();
  void setScreenWidth(float widthM);
  void setGogglesFovDeg(float fovDeg);
  void setSettingsVisibleInGoggles(bool visible);
  void setHandTrackingEnabled(bool enabled);
  void setDisableHandsWhenArmed(bool enabled);
  void setDroneArmed(bool armed);
  void setLinkStatsOnFpv(bool enabled);
  void setLinkStatsFloating(bool enabled);
  void setColortransEnabled(bool enabled);
  void setBurnDvrActive(bool active);
  void setHasPicture(bool hasPicture);
  void setDecoderUsingDirect(bool direct);
  void setDirectVideoSize(int w, int h);
  void requestRefreshRateForSourceHz(float srcHz);
  void queryDisplayTiming(double& periodUs, int64_t& lastLatchMonoNs,
                          int64_t& latchToDisplayNs) const;
  float displayHz() const { return displayHz_.load(std::memory_order_relaxed); }

 private:
  struct SwapchainInfo {
    XrSwapchain handle = XR_NULL_HANDLE;
    int32_t width = 0;
    int32_t height = 0;
    std::vector<XrSwapchainImageOpenGLESKHR> images;
  };

  void threadMain();
  bool initOpenXr(JNIEnv* env);
  void shutdownOpenXr();
  void loadExtensions();
  bool createSwapchains(JNIEnv* env);
  bool createActions();
  void initPassthrough();
  void destroyPassthrough();
  void syncPassthroughState();
  void initHandTrackers();
  void destroyHandTrackers();
  void applyPerformanceSettings();
  void initDisplayRefreshRates();
  void updateRefreshRate();
  void recordLatchTiming(XrTime predictedDisplayTime, XrTime predictedDisplayPeriod);
  void pollEvents(bool& exitLoop);
  void renderFrame();
  std::array<HandInput, 2> pollHands(XrTime predictedDisplayTime);
  std::array<ControllerInput, 2> pollControllers(XrTime predictedDisplayTime, XrSpace refSpace);
  void notifySpatialState();

  JavaVM* vm_ = nullptr;
  jobject activity_ = nullptr;
  Callbacks cb_;

  GlRenderer renderer_;
  SpatialState spatial_;
  std::mutex cmdMu_;
  bool pendingRecenter_ = false;
  XrTime pendingRecenterAfterTime_ = 0;
  bool spatialDirty_ = true;

  std::thread thread_;
  std::atomic<bool> stopRequested_{false};
  std::atomic<bool> resumed_{false};
  std::atomic<float> displayHz_{90.f};

  XrInstance instance_ = XR_NULL_HANDLE;
  XrSystemId systemId_ = XR_NULL_SYSTEM_ID;
  XrSession session_ = XR_NULL_HANDLE;
  XrSessionState sessionState_ = XR_SESSION_STATE_UNKNOWN;
  bool sessionRunning_ = false;

  XrSpace localSpace_ = XR_NULL_HANDLE;
  XrSpace viewSpace_ = XR_NULL_HANDLE;
  std::vector<XrViewConfigurationView> viewConfigs_;
  std::vector<SwapchainInfo> eyeSwapchains_;
  SwapchainInfo videoSwapchain_{};
  SwapchainInfo osdSwapchain_{};
  SwapchainInfo statsSwapchain_{};
  XrSwapchain directVideoSwapchain_ = XR_NULL_HANDLE;
  ANativeWindow* directVideoWindow_ = nullptr;
  XrSwapchain settingsSwapchain_ = XR_NULL_HANDLE;
  jobject settingsSurface_ = nullptr;
  bool osdHasContent_ = false;
  std::atomic<bool> linkStatsOnFpv_{true};
  std::atomic<bool> colortransEnabled_{true};
  std::atomic<bool> burnDvrActive_{false};
  std::atomic<bool> hasPicture_{false};
  std::atomic<bool> decoderUsingDirect_{false};
  std::atomic<int> directVideoW_{1280};
  std::atomic<int> directVideoH_{720};

  std::vector<float> supportedRefreshRates_;
  std::atomic<float> desiredSourceHz_{0.f};
  float lastAppliedSourceHz_ = -1.f;
  float requestedDisplayHz_ = 0.f;

  mutable std::mutex timingMu_;
  double timingPeriodUs_ = 1000000.0 / 90.0;
  int64_t timingLastLatchMonoNs_ = 0;
  int64_t timingLatchToDisplayNs_ = 0;

  static constexpr int32_t kVideoWidth = 1920;
  static constexpr int32_t kVideoHeight = 1080;
  static constexpr int32_t kSettingsWidth = 920;
  static constexpr int32_t kSettingsHeight = 1280;
  static constexpr int32_t kStatsWidth = 1600;
  static constexpr int32_t kStatsHeight = 250;

  // Actions (controllers)
  XrActionSet actionSet_ = XR_NULL_HANDLE;
  XrAction aimPoseAction_ = XR_NULL_HANDLE;
  XrAction triggerAction_ = XR_NULL_HANDLE;
  XrAction squeezeAction_ = XR_NULL_HANDLE;
  XrAction thumbstickAction_ = XR_NULL_HANDLE;
  XrAction toggleSettingsAction_ = XR_NULL_HANDLE;
  std::array<XrPath, 2> handPaths_{};
  std::array<XrSpace, 2> aimSpaces_{XR_NULL_HANDLE, XR_NULL_HANDLE};

  // Optional Meta/Khronos extensions
  PFN_xrGetOpenGLESGraphicsRequirementsKHR pfnGetGlesReqs_ = nullptr;
  PFN_xrCreateSwapchainAndroidSurfaceKHR pfnCreateAndroidSurface_ = nullptr;
  PFN_xrCreatePassthroughFB pfnCreatePassthroughFB_ = nullptr;
  PFN_xrDestroyPassthroughFB pfnDestroyPassthroughFB_ = nullptr;
  PFN_xrPassthroughStartFB pfnPassthroughStartFB_ = nullptr;
  PFN_xrPassthroughPauseFB pfnPassthroughPauseFB_ = nullptr;
  PFN_xrCreatePassthroughLayerFB pfnCreatePassthroughLayerFB_ = nullptr;
  PFN_xrDestroyPassthroughLayerFB pfnDestroyPassthroughLayerFB_ = nullptr;
  PFN_xrPassthroughLayerPauseFB pfnPassthroughLayerPauseFB_ = nullptr;
  PFN_xrPassthroughLayerResumeFB pfnPassthroughLayerResumeFB_ = nullptr;
  PFN_xrCreateHandTrackerEXT pfnCreateHandTrackerEXT_ = nullptr;
  PFN_xrDestroyHandTrackerEXT pfnDestroyHandTrackerEXT_ = nullptr;
  PFN_xrLocateHandJointsEXT pfnLocateHandJointsEXT_ = nullptr;
  PFN_xrGetHandMeshFB pfnGetHandMeshFB_ = nullptr;
  PFN_xrGetDisplayRefreshRateFB pfnGetDisplayRefreshRateFB_ = nullptr;
  PFN_xrEnumerateDisplayRefreshRatesFB pfnEnumerateDisplayRefreshRatesFB_ = nullptr;
  PFN_xrRequestDisplayRefreshRateFB pfnRequestDisplayRefreshRateFB_ = nullptr;
  PFN_xrConvertTimespecTimeToTimeKHR pfnConvertTimespecTimeToTimeKHR_ = nullptr;
  PFN_xrPerfSettingsSetPerformanceLevelEXT pfnPerfSettingsSetPerformanceLevelEXT_ = nullptr;

  bool hasPassthrough_ = false;
  bool hasHandTracking_ = false;
  bool hasHandMesh_ = false;
  bool hasHandAim_ = false;
  bool hasImageLayout_ = false;
  bool hasPerfSettings_ = false;
  bool hasConvertTimespec_ = false;
  bool passthroughActive_ = false;
  XrPassthroughFB passthrough_ = XR_NULL_HANDLE;
  XrPassthroughLayerFB passthroughLayer_ = XR_NULL_HANDLE;
  std::array<XrHandTrackerEXT, 2> handTrackers_{XR_NULL_HANDLE, XR_NULL_HANDLE};
};

}  // namespace maburquest

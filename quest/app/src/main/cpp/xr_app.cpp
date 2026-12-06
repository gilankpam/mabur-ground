#include "xr_app.h"

#include <GLES3/gl3.h>
#include <android/log.h>
#include <sys/resource.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "mabur_xr", __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, "mabur_xr", __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "mabur_xr", __VA_ARGS__)

namespace maburquest {
namespace {

bool hasExt(const std::vector<XrExtensionProperties>& exts, const char* name) {
  for (const auto& e : exts) {
    if (std::strcmp(e.extensionName, name) == 0) return true;
  }
  return false;
}

void releaseJniRef(JNIEnv* env, jobject obj) {
  if (!env || !obj) return;
  const jobjectRefType t = env->GetObjectRefType(obj);
  if (t == JNILocalRefType) env->DeleteLocalRef(obj);
  else if (t == JNIGlobalRefType) env->DeleteGlobalRef(obj);
}

}  // namespace

XrApp::XrApp(JavaVM* vm, jobject activityGlobalRef, Callbacks cb)
    : vm_(vm), activity_(activityGlobalRef), cb_(std::move(cb)) {}

XrApp::~XrApp() { stop(); }

void XrApp::start() {
  if (thread_.joinable()) return;
  stopRequested_.store(false);
  thread_ = std::thread(&XrApp::threadMain, this);
}

void XrApp::stop() {
  stopRequested_.store(true);
  if (thread_.joinable()) thread_.join();
}

void XrApp::onActivityResume() { resumed_.store(true); }
void XrApp::onActivityPause() { resumed_.store(false); }

void XrApp::setFpvGogglesMode(bool on) {
  std::lock_guard<std::mutex> lk(cmdMu_);
  spatial_.setFpvGogglesMode(on);
  spatialDirty_ = true;
}

void XrApp::recenterWindows() {
  std::lock_guard<std::mutex> lk(cmdMu_);
  if (spatial_.fpvGogglesMode()) {
    spatial_.setFpvGogglesMode(false);
    spatialDirty_ = true;
  }
  pendingRecenter_ = true;
  pendingRecenterAfterTime_ = 0;
}

void XrApp::setScreenWidth(float widthM) {
  std::lock_guard<std::mutex> lk(cmdMu_);
  spatial_.setScreenWidth(widthM);
  spatialDirty_ = true;
}

void XrApp::setGogglesFovDeg(float fovDeg) {
  std::lock_guard<std::mutex> lk(cmdMu_);
  spatial_.setGogglesFovDeg(fovDeg);
  spatialDirty_ = true;
}

void XrApp::setSettingsVisibleInGoggles(bool visible) {
  std::lock_guard<std::mutex> lk(cmdMu_);
  spatial_.setSettingsVisibleInGoggles(visible);
  spatialDirty_ = true;
}

void XrApp::setHandTrackingEnabled(bool enabled) {
  std::lock_guard<std::mutex> lk(cmdMu_);
  spatial_.setHandTrackingEnabled(enabled);
  spatialDirty_ = true;
}

void XrApp::setDisableHandsWhenArmed(bool enabled) {
  std::lock_guard<std::mutex> lk(cmdMu_);
  spatial_.setDisableHandsWhenArmed(enabled);
  spatialDirty_ = true;
}

void XrApp::setDroneArmed(bool armed) {
  std::lock_guard<std::mutex> lk(cmdMu_);
  spatial_.setDroneArmed(armed);
  spatialDirty_ = true;
}

void XrApp::setLinkStatsOnFpv(bool enabled) {
  linkStatsOnFpv_.store(enabled, std::memory_order_release);
  renderer_.setLinkStatsOnFpv(enabled);
  std::lock_guard<std::mutex> lk(cmdMu_);
  if (enabled) {
    spatial_.setLinkStatsFloating(false);
    renderer_.setLinkStatsFloating(false);
  }
  spatialDirty_ = true;
}

void XrApp::setLinkStatsFloating(bool enabled) {
  renderer_.setLinkStatsFloating(enabled);
  std::lock_guard<std::mutex> lk(cmdMu_);
  spatial_.setLinkStatsFloating(enabled);
  if (enabled) {
    linkStatsOnFpv_.store(false, std::memory_order_release);
    renderer_.setLinkStatsOnFpv(false);
  }
  spatialDirty_ = true;
}

void XrApp::setColortransEnabled(bool enabled) {
  colortransEnabled_.store(enabled, std::memory_order_release);
}

void XrApp::setBurnDvrActive(bool active) {
  burnDvrActive_.store(active, std::memory_order_release);
}

void XrApp::setHasPicture(bool hasPicture) {
  hasPicture_.store(hasPicture, std::memory_order_release);
}

void XrApp::setDecoderUsingDirect(bool direct) {
  decoderUsingDirect_.store(direct, std::memory_order_release);
}

void XrApp::setDirectVideoSize(int w, int h) {
  if (w > 0 && h > 0) {
    directVideoW_.store(w, std::memory_order_release);
    directVideoH_.store(h, std::memory_order_release);
  }
}

void XrApp::requestRefreshRateForSourceHz(float srcHz) {
  desiredSourceHz_.store(srcHz, std::memory_order_release);
}

void XrApp::queryDisplayTiming(double& periodUs, int64_t& lastLatchMonoNs,
                               int64_t& latchToDisplayNs) const {
  std::lock_guard<std::mutex> lk(timingMu_);
  periodUs = timingPeriodUs_;
  lastLatchMonoNs = timingLastLatchMonoNs_;
  latchToDisplayNs = timingLatchToDisplayNs_;
}

void XrApp::threadMain() {
  setpriority(PRIO_PROCESS, 0, -16);
  JNIEnv* env = nullptr;
  if (vm_->AttachCurrentThread(&env, nullptr) != JNI_OK) {
    LOGE("AttachCurrentThread failed");
    return;
  }

  if (!renderer_.initEgl()) {
    LOGE("EGL init failed");
    vm_->DetachCurrentThread();
    return;
  }
  if (cb_.onVideoTextureReady) {
    cb_.onVideoTextureReady(static_cast<int>(renderer_.videoOesTexture()));
  }

  if (!initOpenXr(env)) {
    LOGE("OpenXR init failed");
    renderer_.destroyPrograms();
    renderer_.shutdownEgl();
    vm_->DetachCurrentThread();
    return;
  }

  if (cb_.onDirectVideoWindowReady && directVideoWindow_) {
    cb_.onDirectVideoWindowReady(directVideoWindow_);
  }
  if (cb_.onSettingsSurfaceReady && settingsSurface_) {
    cb_.onSettingsSurfaceReady(settingsSurface_, kSettingsWidth, kSettingsHeight);
    releaseJniRef(env, settingsSurface_);
    settingsSurface_ = nullptr;
  }
  notifySpatialState();

  while (!stopRequested_.load()) {
    bool exitLoop = false;
    pollEvents(exitLoop);
    if (exitLoop) break;
    if (!sessionRunning_) {
      std::this_thread::sleep_for(std::chrono::milliseconds(15));
      continue;
    }
    renderFrame();
  }

  if (cb_.onDirectVideoWindowReady) cb_.onDirectVideoWindowReady(nullptr);
  shutdownOpenXr();
  renderer_.destroyPrograms();
  renderer_.shutdownEgl();
  vm_->DetachCurrentThread();
}

bool XrApp::initOpenXr(JNIEnv* env) {
  PFN_xrInitializeLoaderKHR pfnInitLoader = nullptr;
  xrGetInstanceProcAddr(XR_NULL_HANDLE, "xrInitializeLoaderKHR",
                        reinterpret_cast<PFN_xrVoidFunction*>(&pfnInitLoader));
  if (pfnInitLoader) {
    XrLoaderInitInfoAndroidKHR info{XR_TYPE_LOADER_INIT_INFO_ANDROID_KHR};
    info.applicationVM = vm_;
    info.applicationContext = activity_;
    if (XR_FAILED(pfnInitLoader(reinterpret_cast<const XrLoaderInitInfoBaseHeaderKHR*>(&info)))) {
      LOGE("xrInitializeLoaderKHR failed");
      return false;
    }
  }

  uint32_t extCount = 0;
  xrEnumerateInstanceExtensionProperties(nullptr, 0, &extCount, nullptr);
  std::vector<XrExtensionProperties> exts(extCount, {XR_TYPE_EXTENSION_PROPERTIES});
  xrEnumerateInstanceExtensionProperties(nullptr, extCount, &extCount, exts.data());

  std::vector<const char*> enabledExts = {
      XR_KHR_OPENGL_ES_ENABLE_EXTENSION_NAME,
      XR_KHR_ANDROID_SURFACE_SWAPCHAIN_EXTENSION_NAME,
  };
  if (hasExt(exts, XR_FB_PASSTHROUGH_EXTENSION_NAME)) {
    enabledExts.push_back(XR_FB_PASSTHROUGH_EXTENSION_NAME);
    hasPassthrough_ = true;
  }
  if (hasExt(exts, XR_EXT_HAND_TRACKING_EXTENSION_NAME)) {
    enabledExts.push_back(XR_EXT_HAND_TRACKING_EXTENSION_NAME);
    hasHandTracking_ = true;
  }
  if (hasExt(exts, XR_FB_HAND_TRACKING_MESH_EXTENSION_NAME)) {
    enabledExts.push_back(XR_FB_HAND_TRACKING_MESH_EXTENSION_NAME);
    hasHandMesh_ = true;
  }
  if (hasExt(exts, XR_FB_HAND_TRACKING_AIM_EXTENSION_NAME)) {
    enabledExts.push_back(XR_FB_HAND_TRACKING_AIM_EXTENSION_NAME);
    hasHandAim_ = true;
  }
  if (hasExt(exts, XR_FB_COMPOSITION_LAYER_IMAGE_LAYOUT_EXTENSION_NAME)) {
    enabledExts.push_back(XR_FB_COMPOSITION_LAYER_IMAGE_LAYOUT_EXTENSION_NAME);
    hasImageLayout_ = true;
  }
  if (hasExt(exts, XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME)) {
    enabledExts.push_back(XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME);
  }
  if (hasExt(exts, XR_KHR_CONVERT_TIMESPEC_TIME_EXTENSION_NAME)) {
    enabledExts.push_back(XR_KHR_CONVERT_TIMESPEC_TIME_EXTENSION_NAME);
    hasConvertTimespec_ = true;
  }
  if (hasExt(exts, XR_EXT_PERFORMANCE_SETTINGS_EXTENSION_NAME)) {
    enabledExts.push_back(XR_EXT_PERFORMANCE_SETTINGS_EXTENSION_NAME);
    hasPerfSettings_ = true;
  }
  LOGI("OpenXR extensions: passthrough=%d handTracking=%d handMesh=%d handAim=%d imageLayout=%d timespec=%d perf=%d",
       hasPassthrough_, hasHandTracking_, hasHandMesh_, hasHandAim_, hasImageLayout_,
       hasConvertTimespec_, hasPerfSettings_);

  XrInstanceCreateInfo ici{XR_TYPE_INSTANCE_CREATE_INFO};
  std::strncpy(ici.applicationInfo.applicationName, "MaburXR", XR_MAX_APPLICATION_NAME_SIZE);
  ici.applicationInfo.applicationVersion = 1;
  std::strncpy(ici.applicationInfo.engineName, "mabur", XR_MAX_ENGINE_NAME_SIZE);
  ici.applicationInfo.engineVersion = 1;
  ici.applicationInfo.apiVersion = XR_CURRENT_API_VERSION;
  ici.enabledExtensionCount = static_cast<uint32_t>(enabledExts.size());
  ici.enabledExtensionNames = enabledExts.data();
  if (XR_FAILED(xrCreateInstance(&ici, &instance_))) {
    LOGE("xrCreateInstance failed");
    return false;
  }

  loadExtensions();

  XrSystemGetInfo sgi{XR_TYPE_SYSTEM_GET_INFO};
  sgi.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
  if (XR_FAILED(xrGetSystem(instance_, &sgi, &systemId_))) {
    LOGE("xrGetSystem failed");
    return false;
  }

  if (pfnGetGlesReqs_) {
    XrGraphicsRequirementsOpenGLESKHR reqs{XR_TYPE_GRAPHICS_REQUIREMENTS_OPENGL_ES_KHR};
    pfnGetGlesReqs_(instance_, systemId_, &reqs);
  }

  XrGraphicsBindingOpenGLESAndroidKHR gles{XR_TYPE_GRAPHICS_BINDING_OPENGL_ES_ANDROID_KHR};
  gles.display = renderer_.display();
  gles.config = renderer_.config();
  gles.context = renderer_.context();

  XrSessionCreateInfo sci{XR_TYPE_SESSION_CREATE_INFO};
  sci.next = &gles;
  sci.systemId = systemId_;
  if (XR_FAILED(xrCreateSession(instance_, &sci, &session_))) {
    LOGE("xrCreateSession failed");
    return false;
  }

  XrReferenceSpaceCreateInfo rsci{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
  rsci.poseInReferenceSpace = {{0.f, 0.f, 0.f, 1.f}, {0.f, 0.f, 0.f}};
  rsci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
  if (XR_FAILED(xrCreateReferenceSpace(session_, &rsci, &localSpace_))) return false;
  rsci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
  if (XR_FAILED(xrCreateReferenceSpace(session_, &rsci, &viewSpace_))) return false;

  if (!createSwapchains(env) || !createActions()) return false;
  initPassthrough();
  initHandTrackers();

  if (pfnGetDisplayRefreshRateFB_) {
    float hz = 90.f;
    if (XR_SUCCEEDED(pfnGetDisplayRefreshRateFB_(session_, &hz)) && hz > 20.f) {
      displayHz_.store(hz, std::memory_order_relaxed);
    }
  }
  return true;
}

void XrApp::loadExtensions() {
  auto load = [&](const char* name, auto& fn) {
    xrGetInstanceProcAddr(instance_, name, reinterpret_cast<PFN_xrVoidFunction*>(&fn));
  };
  load("xrGetOpenGLESGraphicsRequirementsKHR", pfnGetGlesReqs_);
  load("xrCreateSwapchainAndroidSurfaceKHR", pfnCreateAndroidSurface_);
  load("xrCreatePassthroughFB", pfnCreatePassthroughFB_);
  load("xrDestroyPassthroughFB", pfnDestroyPassthroughFB_);
  load("xrPassthroughStartFB", pfnPassthroughStartFB_);
  load("xrPassthroughPauseFB", pfnPassthroughPauseFB_);
  load("xrCreatePassthroughLayerFB", pfnCreatePassthroughLayerFB_);
  load("xrDestroyPassthroughLayerFB", pfnDestroyPassthroughLayerFB_);
  load("xrPassthroughLayerPauseFB", pfnPassthroughLayerPauseFB_);
  load("xrPassthroughLayerResumeFB", pfnPassthroughLayerResumeFB_);
  load("xrCreateHandTrackerEXT", pfnCreateHandTrackerEXT_);
  load("xrDestroyHandTrackerEXT", pfnDestroyHandTrackerEXT_);
  load("xrLocateHandJointsEXT", pfnLocateHandJointsEXT_);
  if (hasHandMesh_) {
    load("xrGetHandMeshFB", pfnGetHandMeshFB_);
  }
  load("xrGetDisplayRefreshRateFB", pfnGetDisplayRefreshRateFB_);
  load("xrEnumerateDisplayRefreshRatesFB", pfnEnumerateDisplayRefreshRatesFB_);
  load("xrRequestDisplayRefreshRateFB", pfnRequestDisplayRefreshRateFB_);
  if (hasConvertTimespec_) {
    load("xrConvertTimespecTimeToTimeKHR", pfnConvertTimespecTimeToTimeKHR_);
  }
  if (hasPerfSettings_) {
    load("xrPerfSettingsSetPerformanceLevelEXT", pfnPerfSettingsSetPerformanceLevelEXT_);
  }
}

bool XrApp::createSwapchains(JNIEnv* env) {
  uint32_t vcCount = 0;
  xrEnumerateViewConfigurationViews(instance_, systemId_,
                                    XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 0, &vcCount, nullptr);
  viewConfigs_.assign(vcCount, {XR_TYPE_VIEW_CONFIGURATION_VIEW});
  xrEnumerateViewConfigurationViews(instance_, systemId_,
                                    XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, vcCount, &vcCount,
                                    viewConfigs_.data());

  uint32_t fmtCount = 0;
  xrEnumerateSwapchainFormats(session_, 0, &fmtCount, nullptr);
  std::vector<int64_t> fmts(fmtCount);
  xrEnumerateSwapchainFormats(session_, fmtCount, &fmtCount, fmts.data());
  int64_t chosenFmt = GL_RGBA8;
  for (int64_t f : fmts) {
    if (f == GL_SRGB8_ALPHA8) {
      chosenFmt = f;
      break;
    }
    if (f == GL_RGBA8) chosenFmt = f;
  }

  auto makeColorSwapchain = [&](int32_t w, int32_t h, int64_t fmt, SwapchainInfo& out) -> bool {
    XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
    ci.format = fmt;
    ci.sampleCount = 1;
    ci.width = static_cast<uint32_t>(w);
    ci.height = static_cast<uint32_t>(h);
    ci.faceCount = 1;
    ci.arraySize = 1;
    ci.mipCount = 1;
    if (XR_FAILED(xrCreateSwapchain(session_, &ci, &out.handle))) return false;
    out.width = w;
    out.height = h;
    uint32_t imgCount = 0;
    xrEnumerateSwapchainImages(out.handle, 0, &imgCount, nullptr);
    out.images.assign(imgCount, {XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_ES_KHR});
    xrEnumerateSwapchainImages(out.handle, imgCount, &imgCount,
                               reinterpret_cast<XrSwapchainImageBaseHeader*>(out.images.data()));
    return true;
  };

  eyeSwapchains_.resize(viewConfigs_.size());
  for (size_t i = 0; i < viewConfigs_.size(); ++i) {
    const int32_t w = static_cast<int32_t>(viewConfigs_[i].recommendedImageRectWidth);
    const int32_t h = static_cast<int32_t>(viewConfigs_[i].recommendedImageRectHeight);
    if (!makeColorSwapchain(w, h, chosenFmt, eyeSwapchains_[i])) return false;
  }

  if (!makeColorSwapchain(kVideoWidth, kVideoHeight, GL_RGBA8, videoSwapchain_)) return false;
  if (!makeColorSwapchain(kVideoWidth, kVideoHeight, GL_RGBA8, osdSwapchain_)) return false;
  if (!makeColorSwapchain(kStatsWidth, kStatsHeight, GL_RGBA8, statsSwapchain_)) return false;

  if (pfnCreateAndroidSurface_) {
    // XR_KHR_android_surface_swapchain requires format/sampleCount/faceCount/arraySize/mipCount = 0.
    XrSwapchainCreateInfo sci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    sci.createFlags = 0;
    sci.usageFlags = XR_SWAPCHAIN_USAGE_SAMPLED_BIT | XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
    sci.format = 0;
    sci.sampleCount = 0;
    sci.width = kSettingsWidth;
    sci.height = kSettingsHeight;
    sci.faceCount = 0;
    sci.arraySize = 0;
    sci.mipCount = 0;
    const XrResult sRes =
        pfnCreateAndroidSurface_(session_, &sci, &settingsSwapchain_, &settingsSurface_);
    if (XR_FAILED(sRes)) {
      LOGE("xrCreateSwapchainAndroidSurfaceKHR settings failed (%d)", static_cast<int>(sRes));
      return false;
    }
    LOGI("created settings AndroidSurface swapchain (%dx%d)", kSettingsWidth, kSettingsHeight);

    sci.width = kVideoWidth;
    sci.height = kVideoHeight;
    jobject directSurf = nullptr;
    const XrResult dRes =
        pfnCreateAndroidSurface_(session_, &sci, &directVideoSwapchain_, &directSurf);
    if (XR_SUCCEEDED(dRes) && directSurf) {
      directVideoWindow_ = ANativeWindow_fromSurface(env, directSurf);
      releaseJniRef(env, directSurf);
      if (!directVideoWindow_) {
        LOGW("ANativeWindow_fromSurface failed for direct video surface");
      } else {
        LOGI("created direct video AndroidSurface swapchain (%dx%d)", kVideoWidth, kVideoHeight);
      }
    } else {
      LOGW("xrCreateSwapchainAndroidSurfaceKHR direct video unavailable (%d), using GL path",
           static_cast<int>(dRes));
    }
  }
  return true;
}

bool XrApp::createActions() {
  XrActionSetCreateInfo asci{XR_TYPE_ACTION_SET_CREATE_INFO};
  std::strncpy(asci.actionSetName, "mabur_actions", XR_MAX_ACTION_SET_NAME_SIZE);
  std::strncpy(asci.localizedActionSetName, "Mabur Controls", XR_MAX_LOCALIZED_ACTION_SET_NAME_SIZE);
  if (XR_FAILED(xrCreateActionSet(instance_, &asci, &actionSet_))) return false;

  xrStringToPath(instance_, "/user/hand/left", &handPaths_[0]);
  xrStringToPath(instance_, "/user/hand/right", &handPaths_[1]);

  auto mkAction = [&](const char* name, XrActionType type, XrAction& out) {
    XrActionCreateInfo aci{XR_TYPE_ACTION_CREATE_INFO};
    std::strncpy(aci.actionName, name, XR_MAX_ACTION_NAME_SIZE);
    std::strncpy(aci.localizedActionName, name, XR_MAX_LOCALIZED_ACTION_NAME_SIZE);
    aci.actionType = type;
    aci.countSubactionPaths = 2;
    aci.subactionPaths = handPaths_.data();
    return XR_SUCCEEDED(xrCreateAction(actionSet_, &aci, &out));
  };

  if (!mkAction("aim_pose", XR_ACTION_TYPE_POSE_INPUT, aimPoseAction_) ||
      !mkAction("trigger", XR_ACTION_TYPE_FLOAT_INPUT, triggerAction_) ||
      !mkAction("squeeze", XR_ACTION_TYPE_FLOAT_INPUT, squeezeAction_) ||
      !mkAction("thumbstick", XR_ACTION_TYPE_VECTOR2F_INPUT, thumbstickAction_) ||
      !mkAction("toggle_settings", XR_ACTION_TYPE_BOOLEAN_INPUT, toggleSettingsAction_)) {
    return false;
  }

  XrPath oculusTouch = XR_NULL_PATH;
  xrStringToPath(instance_, "/interaction_profiles/oculus/touch_controller", &oculusTouch);
  auto path = [&](const char* p) {
    XrPath out = XR_NULL_PATH;
    xrStringToPath(instance_, p, &out);
    return out;
  };
  const std::vector<XrActionSuggestedBinding> bindings = {
      {aimPoseAction_, path("/user/hand/left/input/aim/pose")},
      {aimPoseAction_, path("/user/hand/right/input/aim/pose")},
      {triggerAction_, path("/user/hand/left/input/trigger/value")},
      {triggerAction_, path("/user/hand/right/input/trigger/value")},
      {squeezeAction_, path("/user/hand/left/input/squeeze/value")},
      {squeezeAction_, path("/user/hand/right/input/squeeze/value")},
      {thumbstickAction_, path("/user/hand/left/input/thumbstick")},
      {thumbstickAction_, path("/user/hand/right/input/thumbstick")},
      {toggleSettingsAction_, path("/user/hand/left/input/y/click")},
      {toggleSettingsAction_, path("/user/hand/right/input/b/click")},
  };
  XrInteractionProfileSuggestedBinding suggest{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
  suggest.interactionProfile = oculusTouch;
  suggest.countSuggestedBindings = static_cast<uint32_t>(bindings.size());
  suggest.suggestedBindings = bindings.data();
  xrSuggestInteractionProfileBindings(instance_, &suggest);

  XrSessionActionSetsAttachInfo attach{XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO};
  attach.countActionSets = 1;
  attach.actionSets = &actionSet_;
  if (XR_FAILED(xrAttachSessionActionSets(session_, &attach))) return false;

  for (int i = 0; i < 2; ++i) {
    XrActionSpaceCreateInfo sp{XR_TYPE_ACTION_SPACE_CREATE_INFO};
    sp.action = aimPoseAction_;
    sp.subactionPath = handPaths_[i];
    sp.poseInActionSpace = {{0.f, 0.f, 0.f, 1.f}, {0.f, 0.f, 0.f}};
    xrCreateActionSpace(session_, &sp, &aimSpaces_[i]);
  }
  return true;
}

void XrApp::initPassthrough() {
  if (!hasPassthrough_ || !pfnCreatePassthroughFB_ || !pfnCreatePassthroughLayerFB_) return;
  XrPassthroughCreateInfoFB pci{XR_TYPE_PASSTHROUGH_CREATE_INFO_FB};
  if (XR_FAILED(pfnCreatePassthroughFB_(session_, &pci, &passthrough_))) {
    hasPassthrough_ = false;
    return;
  }
  XrPassthroughLayerCreateInfoFB lci{XR_TYPE_PASSTHROUGH_LAYER_CREATE_INFO_FB};
  lci.passthrough = passthrough_;
  lci.purpose = XR_PASSTHROUGH_LAYER_PURPOSE_RECONSTRUCTION_FB;
  if (XR_FAILED(pfnCreatePassthroughLayerFB_(session_, &lci, &passthroughLayer_))) {
    hasPassthrough_ = false;
    return;
  }
  syncPassthroughState();
}

void XrApp::destroyPassthrough() {
  if (passthroughLayer_ != XR_NULL_HANDLE && pfnDestroyPassthroughLayerFB_) {
    pfnDestroyPassthroughLayerFB_(passthroughLayer_);
    passthroughLayer_ = XR_NULL_HANDLE;
  }
  if (passthrough_ != XR_NULL_HANDLE && pfnDestroyPassthroughFB_) {
    pfnDestroyPassthroughFB_(passthrough_);
    passthrough_ = XR_NULL_HANDLE;
  }
}

void XrApp::syncPassthroughState() {
  if (!hasPassthrough_ || passthrough_ == XR_NULL_HANDLE) return;
  const bool want = !spatial_.fpvGogglesMode();
  if (want == passthroughActive_) return;
  if (want) {
    pfnPassthroughStartFB_(passthrough_);
    pfnPassthroughLayerResumeFB_(passthroughLayer_);
  } else {
    pfnPassthroughLayerPauseFB_(passthroughLayer_);
    pfnPassthroughPauseFB_(passthrough_);
  }
  passthroughActive_ = want;
}

void XrApp::initHandTrackers() {
  if (!hasHandTracking_ || !pfnCreateHandTrackerEXT_) return;
  for (int i = 0; i < 2; ++i) {
    XrHandTrackerCreateInfoEXT htci{XR_TYPE_HAND_TRACKER_CREATE_INFO_EXT};
    htci.hand = (i == 0) ? XR_HAND_LEFT_EXT : XR_HAND_RIGHT_EXT;
    htci.handJointSet = XR_HAND_JOINT_SET_DEFAULT_EXT;
    if (XR_FAILED(pfnCreateHandTrackerEXT_(session_, &htci, &handTrackers_[i]))) {
      handTrackers_[i] = XR_NULL_HANDLE;
      continue;
    }
    if (!hasHandMesh_ || !pfnGetHandMeshFB_) continue;

    XrHandTrackingMeshFB mesh{XR_TYPE_HAND_TRACKING_MESH_FB};
    if (XR_FAILED(pfnGetHandMeshFB_(handTrackers_[i], &mesh)) ||
        mesh.jointCountOutput == 0 || mesh.vertexCountOutput == 0 || mesh.indexCountOutput == 0) {
      LOGW("xrGetHandMeshFB size query failed for hand[%d]", i);
      continue;
    }
    std::vector<XrPosef> bindPoses(mesh.jointCountOutput);
    std::vector<float> radii(mesh.jointCountOutput);
    std::vector<XrHandJointEXT> parents(mesh.jointCountOutput);
    std::vector<XrVector3f> positions(mesh.vertexCountOutput);
    std::vector<XrVector3f> normals(mesh.vertexCountOutput);
    std::vector<XrVector2f> uvs(mesh.vertexCountOutput);
    std::vector<XrVector4sFB> blendIdx(mesh.vertexCountOutput);
    std::vector<XrVector4f> blendWt(mesh.vertexCountOutput);
    std::vector<int16_t> indices(mesh.indexCountOutput);

    mesh.jointCapacityInput = mesh.jointCountOutput;
    mesh.jointBindPoses = bindPoses.data();
    mesh.jointRadii = radii.data();
    mesh.jointParents = parents.data();
    mesh.vertexCapacityInput = mesh.vertexCountOutput;
    mesh.vertexPositions = positions.data();
    mesh.vertexNormals = normals.data();
    mesh.vertexUVs = uvs.data();
    mesh.vertexBlendIndices = blendIdx.data();
    mesh.vertexBlendWeights = blendWt.data();
    mesh.indexCapacityInput = mesh.indexCountOutput;
    mesh.indices = indices.data();

    if (XR_FAILED(pfnGetHandMeshFB_(handTrackers_[i], &mesh))) {
      LOGW("xrGetHandMeshFB data query failed for hand[%d]", i);
      continue;
    }

    HandMeshData data{};
    data.jointCount = std::min<uint32_t>(mesh.jointCountOutput, 26);
    for (uint32_t j = 0; j < data.jointCount; ++j) {
      Pose bp = fromXrPose(bindPoses[j]);
      bp.rot = normalize(bp.rot);
      data.invBindMats[j] = mat4InverseRigid(bp);
    }
    data.vertices.resize(mesh.vertexCountOutput);
    for (uint32_t v = 0; v < mesh.vertexCountOutput; ++v) {
      auto clampJoint = [](int16_t idx) -> float {
        return static_cast<float>(std::clamp<int>(idx, 0, 25));
      };
      float w0 = blendWt[v].x, w1 = blendWt[v].y, w2 = blendWt[v].z, w3 = blendWt[v].w;
      const float wSum = w0 + w1 + w2 + w3;
      if (wSum > 1e-4f) {
        const float inv = 1.f / wSum;
        w0 *= inv;
        w1 *= inv;
        w2 *= inv;
        w3 *= inv;
      } else {
        w0 = 1.f;
        w1 = w2 = w3 = 0.f;
      }
      data.vertices[v] = {
          positions[v].x, positions[v].y, positions[v].z,
          normals[v].x,   normals[v].y,   normals[v].z,
          clampJoint(blendIdx[v].x), clampJoint(blendIdx[v].y),
          clampJoint(blendIdx[v].z), clampJoint(blendIdx[v].w),
          w0, w1, w2, w3,
      };
    }
    data.indices.resize(mesh.indexCountOutput);
    for (uint32_t k = 0; k < mesh.indexCountOutput; ++k) {
      data.indices[k] = static_cast<uint16_t>(indices[k]);
    }
    data.valid = true;
    renderer_.setHandMesh(i, data);
    LOGI("loaded hand[%d] mesh: %u verts, %zu tris, %u joints",
         i, mesh.vertexCountOutput, data.indices.size() / 3, data.jointCount);
  }
}

void XrApp::destroyHandTrackers() {
  if (!pfnDestroyHandTrackerEXT_) return;
  for (int i = 0; i < 2; ++i) {
    if (handTrackers_[i] != XR_NULL_HANDLE) {
      pfnDestroyHandTrackerEXT_(handTrackers_[i]);
      handTrackers_[i] = XR_NULL_HANDLE;
    }
  }
}

void XrApp::shutdownOpenXr() {
  destroyHandTrackers();
  destroyPassthrough();
  for (auto& s : aimSpaces_) {
    if (s != XR_NULL_HANDLE) xrDestroySpace(s);
    s = XR_NULL_HANDLE;
  }
  if (actionSet_ != XR_NULL_HANDLE) xrDestroyActionSet(actionSet_);
  actionSet_ = XR_NULL_HANDLE;
  for (auto& sw : eyeSwapchains_) {
    if (sw.handle != XR_NULL_HANDLE) xrDestroySwapchain(sw.handle);
  }
  eyeSwapchains_.clear();
  if (videoSwapchain_.handle != XR_NULL_HANDLE) xrDestroySwapchain(videoSwapchain_.handle);
  videoSwapchain_.handle = XR_NULL_HANDLE;
  if (osdSwapchain_.handle != XR_NULL_HANDLE) xrDestroySwapchain(osdSwapchain_.handle);
  osdSwapchain_.handle = XR_NULL_HANDLE;
  if (statsSwapchain_.handle != XR_NULL_HANDLE) xrDestroySwapchain(statsSwapchain_.handle);
  statsSwapchain_.handle = XR_NULL_HANDLE;
  if (directVideoWindow_) {
    ANativeWindow_release(directVideoWindow_);
    directVideoWindow_ = nullptr;
  }
  if (directVideoSwapchain_ != XR_NULL_HANDLE) xrDestroySwapchain(directVideoSwapchain_);
  directVideoSwapchain_ = XR_NULL_HANDLE;
  if (settingsSwapchain_ != XR_NULL_HANDLE) xrDestroySwapchain(settingsSwapchain_);
  settingsSwapchain_ = XR_NULL_HANDLE;
  if (localSpace_ != XR_NULL_HANDLE) xrDestroySpace(localSpace_);
  if (viewSpace_ != XR_NULL_HANDLE) xrDestroySpace(viewSpace_);
  localSpace_ = viewSpace_ = XR_NULL_HANDLE;
  if (session_ != XR_NULL_HANDLE) xrDestroySession(session_);
  session_ = XR_NULL_HANDLE;
  if (instance_ != XR_NULL_HANDLE) xrDestroyInstance(instance_);
  instance_ = XR_NULL_HANDLE;
}

void XrApp::applyPerformanceSettings() {
  if (!hasPerfSettings_ || !pfnPerfSettingsSetPerformanceLevelEXT_ || session_ == XR_NULL_HANDLE) {
    return;
  }
  pfnPerfSettingsSetPerformanceLevelEXT_(session_, XR_PERF_SETTINGS_DOMAIN_CPU_EXT,
                                         XR_PERF_SETTINGS_LEVEL_SUSTAINED_HIGH_EXT);
  pfnPerfSettingsSetPerformanceLevelEXT_(session_, XR_PERF_SETTINGS_DOMAIN_GPU_EXT,
                                         XR_PERF_SETTINGS_LEVEL_SUSTAINED_HIGH_EXT);
}

void XrApp::initDisplayRefreshRates() {
  if (!pfnEnumerateDisplayRefreshRatesFB_ || session_ == XR_NULL_HANDLE) return;
  uint32_t count = 0;
  if (XR_FAILED(pfnEnumerateDisplayRefreshRatesFB_(session_, 0, &count, nullptr)) || count == 0) {
    return;
  }
  supportedRefreshRates_.assign(count, 0.f);
  if (XR_FAILED(pfnEnumerateDisplayRefreshRatesFB_(session_, count, &count,
                                                   supportedRefreshRates_.data()))) {
    supportedRefreshRates_.clear();
    return;
  }
  std::sort(supportedRefreshRates_.begin(), supportedRefreshRates_.end());
  if (!supportedRefreshRates_.empty()) {
    std::string list;
    for (size_t i = 0; i < supportedRefreshRates_.size(); ++i) {
      if (i > 0) list += ", ";
      char buf[24];
      std::snprintf(buf, sizeof(buf), "%.1f", supportedRefreshRates_[i]);
      list += buf;
    }
    LOGI("supported display refresh rates: %s", list.c_str());
  }
  if (!supportedRefreshRates_.empty() && pfnRequestDisplayRefreshRateFB_) {
    const float maxHz = supportedRefreshRates_.back();
    if (XR_SUCCEEDED(pfnRequestDisplayRefreshRateFB_(session_, maxHz))) {
      requestedDisplayHz_ = maxHz;
      LOGI("requested max display refresh rate %.1f Hz", maxHz);
    }
  }
}

void XrApp::updateRefreshRate() {
  if (!pfnRequestDisplayRefreshRateFB_ || supportedRefreshRates_.empty()) return;
  const float srcHz = desiredSourceHz_.load(std::memory_order_acquire);
  if (srcHz <= 20.f || std::abs(srcHz - lastAppliedSourceHz_) < 0.5f) return;
  lastAppliedSourceHz_ = srcHz;

  float bestHz = -1.f;
  float bestDiff = 1e9f;
  for (float r : supportedRefreshRates_) {
    const float diff = std::abs(r - srcHz);
    if (diff <= 2.5f && diff < bestDiff) {
      bestDiff = diff;
      bestHz = r;
    }
  }
  if (bestHz < 0.f) {
    for (float r : supportedRefreshRates_) {
      for (int k = 2; k <= 4; ++k) {
        if (std::abs(r - srcHz * static_cast<float>(k)) <= 2.5f) {
          bestHz = r;
          break;
        }
      }
      if (bestHz > 0.f) break;
    }
  }
  if (bestHz < 0.f) {
    for (float r : supportedRefreshRates_) {
      if (r >= srcHz - 0.5f) {
        bestHz = r;
        break;
      }
    }
  }
  if (bestHz < 0.f) {
    bestHz = supportedRefreshRates_.back();
  }

  if (std::abs(bestHz - requestedDisplayHz_) > 0.5f) {
    const XrResult res = pfnRequestDisplayRefreshRateFB_(session_, bestHz);
    if (XR_SUCCEEDED(res)) {
      requestedDisplayHz_ = bestHz;
      LOGI("matched refresh rate %.1f Hz for %.1f Hz source", bestHz, srcHz);
    } else {
      LOGW("xrRequestDisplayRefreshRateFB(%.1f Hz) for %.1f Hz source failed (%d)", bestHz, srcHz,
           static_cast<int>(res));
    }
  }
}

void XrApp::recordLatchTiming(XrTime predictedDisplayTime, XrTime predictedDisplayPeriod) {
  struct timespec ts {};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  const int64_t latchMonoNs =
      static_cast<int64_t>(ts.tv_sec) * 1'000'000'000LL + static_cast<int64_t>(ts.tv_nsec);
  const float hz = displayHz_.load(std::memory_order_relaxed);
  const int64_t fallbackPeriodNs =
      predictedDisplayPeriod > 0
          ? static_cast<int64_t>(predictedDisplayPeriod)
          : static_cast<int64_t>(1'000'000'000.0 / (hz > 20.f ? hz : 90.f));
  int64_t latchToDispNs = fallbackPeriodNs;
  if (pfnConvertTimespecTimeToTimeKHR_) {
    XrTime xrNow = 0;
    if (XR_SUCCEEDED(pfnConvertTimespecTimeToTimeKHR_(instance_, &ts, &xrNow))) {
      const int64_t diff = static_cast<int64_t>(predictedDisplayTime - xrNow);
      latchToDispNs = std::clamp<int64_t>(diff, 0, 3 * fallbackPeriodNs);
    }
  }
  std::lock_guard<std::mutex> lk(timingMu_);
  timingPeriodUs_ = static_cast<double>(fallbackPeriodNs) / 1000.0;
  timingLastLatchMonoNs_ = latchMonoNs;
  timingLatchToDisplayNs_ = latchToDispNs;
}

void XrApp::pollEvents(bool& exitLoop) {
  XrEventDataBuffer ev{XR_TYPE_EVENT_DATA_BUFFER};
  while (xrPollEvent(instance_, &ev) == XR_SUCCESS) {
    switch (ev.type) {
      case XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED: {
        const auto* ssc = reinterpret_cast<const XrEventDataSessionStateChanged*>(&ev);
        sessionState_ = ssc->state;
        if (sessionState_ == XR_SESSION_STATE_READY) {
          XrSessionBeginInfo bi{XR_TYPE_SESSION_BEGIN_INFO};
          bi.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
          if (XR_SUCCEEDED(xrBeginSession(session_, &bi))) {
            sessionRunning_ = true;
            applyPerformanceSettings();
            initDisplayRefreshRates();
            syncPassthroughState();
          }
        } else if (sessionState_ == XR_SESSION_STATE_STOPPING) {
          sessionRunning_ = false;
          xrEndSession(session_);
        } else if (sessionState_ == XR_SESSION_STATE_EXITING ||
                   sessionState_ == XR_SESSION_STATE_LOSS_PENDING) {
          sessionRunning_ = false;
          exitLoop = true;
        }
        break;
      }
      case XR_TYPE_EVENT_DATA_DISPLAY_REFRESH_RATE_CHANGED_FB: {
        const auto* dr = reinterpret_cast<const XrEventDataDisplayRefreshRateChangedFB*>(&ev);
        if (dr->toDisplayRefreshRate > 20.f) {
          LOGI("display refresh rate changed: %.1f -> %.1f Hz", dr->fromDisplayRefreshRate,
               dr->toDisplayRefreshRate);
          displayHz_.store(dr->toDisplayRefreshRate, std::memory_order_relaxed);
          notifySpatialState();
        }
        break;
      }
      case XR_TYPE_EVENT_DATA_REFERENCE_SPACE_CHANGE_PENDING: {
        const auto* rsc =
            reinterpret_cast<const XrEventDataReferenceSpaceChangePending*>(&ev);
        LOGI("reference space change pending: type=%d changeTime=%lld poseValid=%d",
             static_cast<int>(rsc->referenceSpaceType),
             static_cast<long long>(rsc->changeTime),
             static_cast<int>(rsc->poseValid));
        std::lock_guard<std::mutex> lk(cmdMu_);
        if (spatial_.fpvGogglesMode()) {
          LOGI("exiting FPV focus mode on view recenter");
          spatial_.setFpvGogglesMode(false);
          spatialDirty_ = true;
        }
        pendingRecenter_ = true;
        pendingRecenterAfterTime_ = rsc->changeTime;
        break;
      }
      default:
        break;
    }
    ev = {XR_TYPE_EVENT_DATA_BUFFER};
  }
}

std::array<HandInput, 2> XrApp::pollHands(XrTime predictedDisplayTime) {
  std::array<HandInput, 2> out{};
  if (!spatial_.handsAllowed() || !hasHandTracking_ || !pfnLocateHandJointsEXT_) return out;

  static thread_local std::array<bool, 2> fallbackPinch{false, false};

  for (int i = 0; i < 2; ++i) {
    if (handTrackers_[i] == XR_NULL_HANDLE) continue;
    XrHandJointLocationEXT locs[XR_HAND_JOINT_COUNT_EXT]{};
    XrHandJointLocationsEXT jlocs{XR_TYPE_HAND_JOINT_LOCATIONS_EXT};
    jlocs.jointCount = XR_HAND_JOINT_COUNT_EXT;
    jlocs.jointLocations = locs;

    XrHandTrackingAimStateFB aimState{XR_TYPE_HAND_TRACKING_AIM_STATE_FB};
    XrHandTrackingScaleFB handScale{XR_TYPE_HAND_TRACKING_SCALE_FB};
    void** tail = &jlocs.next;
    if (hasHandAim_) {
      *tail = &aimState;
      tail = &aimState.next;
    }
    if (hasHandMesh_) {
      *tail = &handScale;
      tail = &handScale.next;
    }

    XrHandJointsLocateInfoEXT li{XR_TYPE_HAND_JOINTS_LOCATE_INFO_EXT};
    li.baseSpace = localSpace_;
    li.time = predictedDisplayTime;
    if (XR_FAILED(pfnLocateHandJointsEXT_(handTrackers_[i], &li, &jlocs)) || !jlocs.isActive) {
      fallbackPinch[i] = false;
      continue;
    }

    const auto valid = [&](int idx) {
      return (locs[idx].locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) != 0;
    };
    if (!valid(XR_HAND_JOINT_INDEX_TIP_EXT) || !valid(XR_HAND_JOINT_THUMB_TIP_EXT)) {
      fallbackPinch[i] = false;
      continue;
    }

    out[i].tracked = true;
    out[i].handScale =
        (hasHandMesh_ && handScale.currentOutput > 0.3f && handScale.currentOutput < 2.5f)
            ? handScale.currentOutput
            : 1.f;
    for (int j = 0; j < XR_HAND_JOINT_COUNT_EXT; ++j) {
      Pose jp = fromXrPose(locs[j].pose);
      if ((locs[j].locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT) != 0) {
        jp.rot = normalize(jp.rot);
      } else {
        jp.rot = {0.f, 0.f, 0.f, 1.f};
      }
      out[i].joints[j] = jp.pos;
      out[i].jointPoses[j] = jp;
    }
    out[i].indexTip = out[i].joints[XR_HAND_JOINT_INDEX_TIP_EXT];
    out[i].thumbTip = out[i].joints[XR_HAND_JOINT_THUMB_TIP_EXT];
    out[i].pinchMid = (out[i].indexTip + out[i].thumbTip) * 0.5f;

    if (hasHandAim_) {
      const bool systemGesture = (aimState.status & XR_HAND_TRACKING_AIM_SYSTEM_GESTURE_BIT_FB) != 0;
      const bool aimBit =
          (aimState.status &
           (XR_HAND_TRACKING_AIM_VALID_BIT_FB | XR_HAND_TRACKING_AIM_COMPUTED_BIT_FB)) != 0;
      out[i].dominant = (aimState.status & XR_HAND_TRACKING_AIM_DOMINANT_HAND_BIT_FB) != 0;
      if (!systemGesture && aimBit) {
        Pose ap = fromXrPose(aimState.aimPose);
        ap.rot = normalize(ap.rot);
        const Vec3 dir = normalize(rotateVec(ap.rot, {0.f, 0.f, -1.f}));
        if (length(dir) > 0.1f) {
          out[i].aimValid = true;
          out[i].aimRay = {ap.pos, dir};
        }
      }
      if (!systemGesture && !out[i].aimValid && valid(XR_HAND_JOINT_WRIST_EXT) &&
          valid(XR_HAND_JOINT_INDEX_PROXIMAL_EXT)) {
        const Vec3 wrist = out[i].joints[XR_HAND_JOINT_WRIST_EXT];
        const Vec3 prox = out[i].joints[XR_HAND_JOINT_INDEX_PROXIMAL_EXT];
        const Vec3 dir = normalize(prox - wrist);
        if (length(dir) > 0.1f) {
          out[i].aimValid = true;
          out[i].aimRay = {out[i].pinchMid, dir};
        }
      }
      out[i].pinchStrength = std::clamp(aimState.pinchStrengthIndex, 0.f, 1.f);
      out[i].pinch = !systemGesture &&
                     ((aimState.status & XR_HAND_TRACKING_AIM_INDEX_PINCHING_BIT_FB) != 0);
      out[i].grab = !systemGesture &&
                    ((aimState.status & XR_HAND_TRACKING_AIM_MIDDLE_PINCHING_BIT_FB) != 0);
    } else {
      out[i].dominant = (i == 1);
      const float pinchDist = length(out[i].indexTip - out[i].thumbTip);
      out[i].pinchStrength = std::clamp((0.065f - pinchDist) / (0.065f - 0.022f), 0.f, 1.f);
      if (fallbackPinch[i]) {
        fallbackPinch[i] = pinchDist < 0.032f;
      } else {
        fallbackPinch[i] = pinchDist < 0.024f;
      }
      out[i].pinch = fallbackPinch[i];
      if (valid(XR_HAND_JOINT_MIDDLE_TIP_EXT)) {
        out[i].grab = length(out[i].thumbTip - out[i].joints[XR_HAND_JOINT_MIDDLE_TIP_EXT]) < 0.024f;
      }

      if (valid(XR_HAND_JOINT_WRIST_EXT) && valid(XR_HAND_JOINT_INDEX_PROXIMAL_EXT)) {
        const Vec3 wrist = out[i].joints[XR_HAND_JOINT_WRIST_EXT];
        const Vec3 prox = out[i].joints[XR_HAND_JOINT_INDEX_PROXIMAL_EXT];
        const Vec3 dir = normalize(prox - wrist);
        if (length(dir) > 0.1f) {
          out[i].aimValid = true;
          out[i].aimRay = {out[i].pinchMid, dir};
        }
      }
    }
  }
  return out;
}

std::array<ControllerInput, 2> XrApp::pollControllers(XrTime predictedDisplayTime,
                                                      XrSpace refSpace) {
  std::array<ControllerInput, 2> out{};
  const XrActiveActionSet aas{actionSet_, XR_NULL_PATH};
  XrActionsSyncInfo si{XR_TYPE_ACTIONS_SYNC_INFO};
  si.countActiveActionSets = 1;
  si.activeActionSets = &aas;
  if (XR_FAILED(xrSyncActions(session_, &si))) return out;

  for (int i = 0; i < 2; ++i) {
    XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
    gi.subactionPath = handPaths_[i];

    // Query Y/B click independently of aim-pose tracking so exiting Focus mode
    // works even if the controller is outside the headset camera FOV.
    XrActionStateBoolean bState{XR_TYPE_ACTION_STATE_BOOLEAN};
    gi.action = toggleSettingsAction_;
    xrGetActionStateBoolean(session_, &gi, &bState);
    out[i].toggleSettingsPressed = bState.isActive && bState.currentState == XR_TRUE;
    out[i].exitGogglesHeld = (i == 0) && out[i].toggleSettingsPressed;  // long-press Y

    XrActionStatePose pState{XR_TYPE_ACTION_STATE_POSE};
    gi.action = aimPoseAction_;
    xrGetActionStatePose(session_, &gi, &pState);
    if (!pState.isActive) continue;

    XrSpaceLocation loc{XR_TYPE_SPACE_LOCATION};
    if (XR_FAILED(xrLocateSpace(aimSpaces_[i], refSpace, predictedDisplayTime, &loc))) continue;
    if ((loc.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) == 0 ||
        (loc.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT) == 0) {
      continue;
    }

    out[i].tracked = true;
    const Pose pose = fromXrPose(loc.pose);
    out[i].aimRay = {pose.pos, normalize(rotateVec(pose.rot, {0.f, 0.f, -1.f}))};

    XrActionStateFloat fState{XR_TYPE_ACTION_STATE_FLOAT};
    gi.action = triggerAction_;
    xrGetActionStateFloat(session_, &gi, &fState);
    out[i].triggerPressed = fState.isActive && fState.currentState > 0.65f;

    gi.action = squeezeAction_;
    xrGetActionStateFloat(session_, &gi, &fState);
    out[i].squeezePressed = fState.isActive && fState.currentState > 0.65f;

    XrActionStateVector2f vState{XR_TYPE_ACTION_STATE_VECTOR2F};
    gi.action = thumbstickAction_;
    xrGetActionStateVector2f(session_, &gi, &vState);
    if (vState.isActive) {
      out[i].thumbX = vState.currentState.x;
      out[i].thumbY = vState.currentState.y;
    }
  }
  return out;
}

void XrApp::notifySpatialState() {
  if (!cb_.onSpatialStateChanged) return;
  bool fpv = false, pt = true, setVis = true, ht = true, htArm = true, armed = false;
  bool lsFpv = linkStatsOnFpv_.load(std::memory_order_acquire);
  bool lsFloat = false;
  float sw = 1.92f, fov = 62.f;
  {
    std::lock_guard<std::mutex> lk(cmdMu_);
    fpv = spatial_.fpvGogglesMode();
    pt = !fpv;
    setVis = spatial_.settingsVisibleInGoggles();
    ht = spatial_.handTrackingEnabled();
    htArm = spatial_.disableHandsWhenArmed();
    armed = spatial_.droneArmed();
    lsFloat = spatial_.linkStatsFloating();
    sw = spatial_.screenWidth();
    fov = spatial_.gogglesFovDeg();
  }
  cb_.onSpatialStateChanged(fpv, pt, setVis, ht, htArm, armed, lsFpv, lsFloat, sw, fov,
                            displayHz_.load(std::memory_order_relaxed));
}

void XrApp::renderFrame() {
  updateRefreshRate();

  XrFrameWaitInfo wi{XR_TYPE_FRAME_WAIT_INFO};
  XrFrameState fs{XR_TYPE_FRAME_STATE};
  if (XR_FAILED(xrWaitFrame(session_, &wi, &fs))) return;

  XrFrameBeginInfo bi{XR_TYPE_FRAME_BEGIN_INFO};
  if (XR_FAILED(xrBeginFrame(session_, &bi))) return;

  // Locate head in LOCAL space.
  XrSpaceLocation headLoc{XR_TYPE_SPACE_LOCATION};
  Pose headPose{{0.f, 0.f, 0.f}, {0.f, 0.f, 0.f, 1.f}};
  if (XR_SUCCEEDED(xrLocateSpace(viewSpace_, localSpace_, fs.predictedDisplayTime, &headLoc)) &&
      (headLoc.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) != 0) {
    headPose = fromXrPose(headLoc.pose);
  }

  std::vector<UiPointerEvent> uiEvents;
  bool shouldNotify = false;
  bool prevGoggles = false;
  bool prevSettingsVis = false;
  bool hasActiveControllerRay = false;
  std::array<HandInput, 2> hands{};
  {
    std::lock_guard<std::mutex> lk(cmdMu_);
    if (pendingRecenter_ &&
        (pendingRecenterAfterTime_ == 0 || fs.predictedDisplayTime >= pendingRecenterAfterTime_)) {
      spatial_.recenter(headPose);
      pendingRecenter_ = false;
      pendingRecenterAfterTime_ = 0;
    }
    prevGoggles = spatial_.fpvGogglesMode();
    prevSettingsVis = spatial_.settingsVisibleInGoggles();
    syncPassthroughState();

    const XrSpace ctrlRef = spatial_.fpvGogglesMode() ? viewSpace_ : localSpace_;
    hands = pollHands(fs.predictedDisplayTime);
    const auto ctrls = pollControllers(fs.predictedDisplayTime, ctrlRef);
    const float hz = displayHz_.load(std::memory_order_relaxed);
    const float dt = 1.f / (hz > 20.f ? hz : 90.f);
    uiEvents = spatial_.update(dt, headPose, hands, ctrls);
    hasActiveControllerRay =
        spatial_.controllerRays()[0].active || spatial_.controllerRays()[1].active;

    if (spatialDirty_ || prevGoggles != spatial_.fpvGogglesMode() ||
        prevSettingsVis != spatial_.settingsVisibleInGoggles()) {
      syncPassthroughState();
      spatialDirty_ = false;
      shouldNotify = true;
    }
  }
  if (shouldNotify) notifySpatialState();
  if (!uiEvents.empty() && cb_.onUiEvents) cb_.onUiEvents(uiEvents);

  const bool useDirect = hasPicture_.load(std::memory_order_acquire) &&
                         decoderUsingDirect_.load(std::memory_order_acquire) &&
                         !colortransEnabled_.load(std::memory_order_acquire) &&
                         !burnDvrActive_.load(std::memory_order_acquire) &&
                         directVideoSwapchain_ != XR_NULL_HANDLE;

  if (!useDirect) {
    // Late-latch the OES SurfaceTexture right before rendering the video quad.
    if (cb_.onPollVideoTexture) cb_.onPollVideoTexture();
    recordLatchTiming(fs.predictedDisplayTime, fs.predictedDisplayPeriod);

    if (fs.shouldRender == XR_TRUE && videoSwapchain_.handle != XR_NULL_HANDLE) {
      uint32_t imgIdx = 0;
      XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
      if (XR_SUCCEEDED(xrAcquireSwapchainImage(videoSwapchain_.handle, &ai, &imgIdx))) {
        XrSwapchainImageWaitInfo wii{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
        wii.timeout = XR_INFINITE_DURATION;
        if (XR_SUCCEEDED(xrWaitSwapchainImage(videoSwapchain_.handle, &wii))) {
          renderer_.renderVideoQuad(videoSwapchain_.images[imgIdx].image, videoSwapchain_.width,
                                    videoSwapchain_.height);
          XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
          xrReleaseSwapchainImage(videoSwapchain_.handle, &ri);
        }
      }
      struct timespec ts {};
      clock_gettime(CLOCK_MONOTONIC, &ts);
      const int64_t nowNs =
          static_cast<int64_t>(ts.tv_sec) * 1'000'000'000LL + static_cast<int64_t>(ts.tv_nsec);
      renderer_.syncAndRenderBurnDvr(nowNs, true);
    } else {
      renderer_.syncAndRenderBurnDvr(0, false);
    }
  } else {
    renderer_.syncAndRenderBurnDvr(0, false);
    recordLatchTiming(fs.predictedDisplayTime, fs.predictedDisplayPeriod);
    if (fs.shouldRender == XR_TRUE && osdSwapchain_.handle != XR_NULL_HANDLE &&
        renderer_.hasOsdChangedOrExpired()) {
      uint32_t imgIdx = 0;
      XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
      if (XR_SUCCEEDED(xrAcquireSwapchainImage(osdSwapchain_.handle, &ai, &imgIdx))) {
        XrSwapchainImageWaitInfo wii{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
        wii.timeout = XR_INFINITE_DURATION;
        if (XR_SUCCEEDED(xrWaitSwapchainImage(osdSwapchain_.handle, &wii))) {
          osdHasContent_ = renderer_.renderOsdOnly(osdSwapchain_.images[imgIdx].image,
                                                   osdSwapchain_.width, osdSwapchain_.height);
          XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
          xrReleaseSwapchainImage(osdSwapchain_.handle, &ri);
        }
      }
    }
  }

  bool goggles = false;
  Pose statsPose{};
  float statsW = 1.05f, statsH = 0.164f;
  bool showStats = false;
  Pose videoPose{};
  float vidQuadW = 1.92f, vidQuadH = 1.08f;
  bool showSettings = false;
  Pose settingsPose{};
  float settingsW = 0.30f, settingsH = 0.42f;
  {
    std::lock_guard<std::mutex> lk(cmdMu_);
    goggles = spatial_.fpvGogglesMode();
    showStats = spatial_.isWindowVisible(WindowId::Stats);
    statsPose = spatial_.activePose(WindowId::Stats);
    statsW = spatial_.activeWidthM(WindowId::Stats);
    statsH = spatial_.activeHeightM(WindowId::Stats);
    videoPose = spatial_.activePose(WindowId::Video);
    vidQuadW = spatial_.activeWidthM(WindowId::Video);
    vidQuadH = spatial_.activeHeightM(WindowId::Video);
    showSettings = spatial_.isWindowVisible(WindowId::Settings);
    settingsPose = spatial_.activePose(WindowId::Settings);
    settingsW = spatial_.activeWidthM(WindowId::Settings);
    settingsH = spatial_.activeHeightM(WindowId::Settings);
  }
  if (fs.shouldRender == XR_TRUE && showStats && statsSwapchain_.handle != XR_NULL_HANDLE &&
      renderer_.hasStatsCardChanged()) {
    uint32_t imgIdx = 0;
    XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    if (XR_SUCCEEDED(xrAcquireSwapchainImage(statsSwapchain_.handle, &ai, &imgIdx))) {
      XrSwapchainImageWaitInfo wii{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
      wii.timeout = XR_INFINITE_DURATION;
      if (XR_SUCCEEDED(xrWaitSwapchainImage(statsSwapchain_.handle, &wii))) {
        renderer_.renderLinkStatsCard(statsSwapchain_.images[imgIdx].image, statsSwapchain_.width,
                                      statsSwapchain_.height);
        XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        xrReleaseSwapchainImage(statsSwapchain_.handle, &ri);
      }
    }
  }

  // Locate stereo views and render projection layer only when pointers/overlays need it.
  const bool needProjLayer = !goggles || hasActiveControllerRay;
  std::vector<XrCompositionLayerProjectionView> projViews;
  bool haveProjViews = false;
  uint32_t viewCount = 0;

  if (needProjLayer && fs.shouldRender == XR_TRUE) {
    XrViewState viewState{XR_TYPE_VIEW_STATE};
    std::vector<XrView> views(viewConfigs_.size(), {XR_TYPE_VIEW});
    viewCount = static_cast<uint32_t>(views.size());
    XrViewLocateInfo vli{XR_TYPE_VIEW_LOCATE_INFO};
    vli.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    vli.displayTime = fs.predictedDisplayTime;
    vli.space = goggles ? viewSpace_ : localSpace_;
    xrLocateViews(session_, &vli, &viewState, viewCount, &viewCount, views.data());

    projViews.assign(viewCount, {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW});
    haveProjViews = (viewState.viewStateFlags & XR_VIEW_STATE_POSITION_VALID_BIT) != 0 &&
                    viewCount <= eyeSwapchains_.size();
    if (haveProjViews) {
      for (uint32_t i = 0; i < viewCount; ++i) {
        uint32_t imgIdx = 0;
        XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
        xrAcquireSwapchainImage(eyeSwapchains_[i].handle, &ai, &imgIdx);
        XrSwapchainImageWaitInfo wii{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
        wii.timeout = XR_INFINITE_DURATION;
        xrWaitSwapchainImage(eyeSwapchains_[i].handle, &wii);

        const Pose viewPose = fromXrPose(views[i].pose);
        const Mat4 proj = mat4ProjectionFov(views[i].fov);
        const Mat4 view = mat4InverseRigid(viewPose);
        {
          std::lock_guard<std::mutex> lk(cmdMu_);
          renderer_.renderProjectionEye(eyeSwapchains_[i].images[imgIdx].image,
                                        eyeSwapchains_[i].width, eyeSwapchains_[i].height,
                                        proj * view, viewPose.pos, spatial_, spatial_.renderHands(),
                                        0);
        }

        XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        xrReleaseSwapchainImage(eyeSwapchains_[i].handle, &ri);

        projViews[i].pose = views[i].pose;
        projViews[i].fov = views[i].fov;
        projViews[i].subImage.swapchain = eyeSwapchains_[i].handle;
        projViews[i].subImage.imageRect = {
            {0, 0}, {eyeSwapchains_[i].width, eyeSwapchains_[i].height}};
      }
    }
  }

  // Assemble compositor layers.
  std::vector<const XrCompositionLayerBaseHeader*> layers;
  XrCompositionLayerPassthroughFB ptLayer{XR_TYPE_COMPOSITION_LAYER_PASSTHROUGH_FB};
  if (!goggles && hasPassthrough_ && passthroughLayer_ != XR_NULL_HANDLE) {
    ptLayer.layerHandle = passthroughLayer_;
    ptLayer.flags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    ptLayer.space = XR_NULL_HANDLE;
    layers.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader*>(&ptLayer));
  }

  if (useDirect) {
    const float vw = static_cast<float>(std::max(1, directVideoW_.load(std::memory_order_acquire)));
    const float vh = static_cast<float>(std::max(1, directVideoH_.load(std::memory_order_acquire)));
    const float vidAspect = vw / vh;
    const float quadAspect = vidQuadW / std::max(0.01f, vidQuadH);
    if (vidAspect > quadAspect) {
      vidQuadH = vidQuadW / vidAspect;
    } else if (vidAspect < quadAspect) {
      vidQuadW = vidQuadH * vidAspect;
    }
  }

  XrCompositionLayerImageLayoutFB videoLayout{XR_TYPE_COMPOSITION_LAYER_IMAGE_LAYOUT_FB};
  videoLayout.flags = XR_COMPOSITION_LAYER_IMAGE_LAYOUT_VERTICAL_FLIP_BIT_FB;
  XrCompositionLayerImageLayoutFB settingsLayout{XR_TYPE_COMPOSITION_LAYER_IMAGE_LAYOUT_FB};
  settingsLayout.flags = XR_COMPOSITION_LAYER_IMAGE_LAYOUT_VERTICAL_FLIP_BIT_FB;

  XrCompositionLayerQuad videoQuad{XR_TYPE_COMPOSITION_LAYER_QUAD};
  videoQuad.next = (useDirect && hasImageLayout_) ? &videoLayout : nullptr;
  videoQuad.layerFlags = 0;  // Opaque quad skips blending in the hardware compositor.
  videoQuad.space = goggles ? viewSpace_ : localSpace_;
  videoQuad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
  videoQuad.subImage.swapchain = useDirect ? directVideoSwapchain_ : videoSwapchain_.handle;
  videoQuad.subImage.imageRect = {{0, 0}, {kVideoWidth, kVideoHeight}};
  videoQuad.pose = toXrPose(videoPose);
  videoQuad.size = {vidQuadW, vidQuadH};
  if (fs.shouldRender == XR_TRUE) {
    layers.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader*>(&videoQuad));
  }

  XrCompositionLayerQuad osdQuad{XR_TYPE_COMPOSITION_LAYER_QUAD};
  if (fs.shouldRender == XR_TRUE && useDirect && osdHasContent_ &&
      osdSwapchain_.handle != XR_NULL_HANDLE) {
    Pose osdPose = videoPose;
    osdPose.pos = osdPose.pos + rotateVec(osdPose.rot, {0.f, 0.f, 0.001f});
    osdQuad.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    osdQuad.space = goggles ? viewSpace_ : localSpace_;
    osdQuad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    osdQuad.subImage.swapchain = osdSwapchain_.handle;
    osdQuad.subImage.imageRect = {{0, 0}, {osdSwapchain_.width, osdSwapchain_.height}};
    osdQuad.pose = toXrPose(osdPose);
    osdQuad.size = {vidQuadW, vidQuadH};
    layers.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader*>(&osdQuad));
  }

  XrCompositionLayerQuad statsQuad{XR_TYPE_COMPOSITION_LAYER_QUAD};
  if (fs.shouldRender == XR_TRUE && showStats && statsSwapchain_.handle != XR_NULL_HANDLE) {
    statsQuad.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    statsQuad.space = goggles ? viewSpace_ : localSpace_;
    statsQuad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    statsQuad.subImage.swapchain = statsSwapchain_.handle;
    statsQuad.subImage.imageRect = {{0, 0}, {statsSwapchain_.width, statsSwapchain_.height}};
    statsQuad.pose = toXrPose(statsPose);
    statsQuad.size = {statsW, statsH};
    layers.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader*>(&statsQuad));
  }

  XrCompositionLayerQuad settingsQuad{XR_TYPE_COMPOSITION_LAYER_QUAD};
  settingsQuad.next = hasImageLayout_ ? &settingsLayout : nullptr;
  settingsQuad.pose = toXrPose(settingsPose);
  settingsQuad.size = {settingsW, settingsH};
  if (fs.shouldRender == XR_TRUE && settingsSwapchain_ != XR_NULL_HANDLE && showSettings) {
    settingsQuad.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    settingsQuad.space = goggles ? viewSpace_ : localSpace_;
    settingsQuad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    settingsQuad.subImage.swapchain = settingsSwapchain_;
    settingsQuad.subImage.imageRect = {{0, 0}, {kSettingsWidth, kSettingsHeight}};
    layers.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader*>(&settingsQuad));
  }

  XrCompositionLayerProjection projLayer{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
  if (needProjLayer && haveProjViews) {
    projLayer.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    projLayer.space = goggles ? viewSpace_ : localSpace_;
    projLayer.viewCount = viewCount;
    projLayer.views = projViews.data();
    layers.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader*>(&projLayer));
  }

  XrFrameEndInfo fei{XR_TYPE_FRAME_END_INFO};
  fei.displayTime = fs.predictedDisplayTime;
  fei.environmentBlendMode =
      goggles ? XR_ENVIRONMENT_BLEND_MODE_OPAQUE : XR_ENVIRONMENT_BLEND_MODE_ALPHA_BLEND;
  fei.layerCount = static_cast<uint32_t>(layers.size());
  fei.layers = layers.data();
  xrEndFrame(session_, &fei);
}

}  // namespace maburquest

#include <android/log.h>
#include <android/native_window_jni.h>
#include <jni.h>

#include <chrono>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "hevc_decoder.h"
#include "quest_gs_engine.h"
#include "xr_app.h"

#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "mabur_jni", __VA_ARGS__)

namespace {

uint64_t steadyMs() {
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now().time_since_epoch())
          .count());
}

struct JniRefs {
  JavaVM* vm = nullptr;
  jobject bridge = nullptr;  // NativeBridge global ref
  jmethodID onVideoTextureReady = nullptr;
  jmethodID onSettingsSurfaceReady = nullptr;
  jmethodID onUiEvents = nullptr;
  jmethodID onPollVideoTexture = nullptr;
  jmethodID onSpatialStateChanged = nullptr;
  jmethodID onStats = nullptr;
  jmethodID onParams = nullptr;
  jmethodID onCalState = nullptr;
  jmethodID onOtaState = nullptr;
  jmethodID onChannel = nullptr;
  jmethodID onError = nullptr;
  jmethodID onSessionState = nullptr;
  jmethodID onRecClosed = nullptr;
};

struct EnvScope {
  JavaVM* vm = nullptr;
  JNIEnv* env = nullptr;
  bool attached = false;
  explicit EnvScope(JavaVM* v) : vm(v) {
    if (!vm) return;
    if (vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) == JNI_EDETACHED) {
      if (vm->AttachCurrentThread(&env, nullptr) == JNI_OK) attached = true;
    }
  }
  ~EnvScope() {
    if (attached && vm) vm->DetachCurrentThread();
  }
};

struct NativeContext {
  JniRefs jni;
  std::string defaultConfigPath;
  std::string calLogDir;
  bool colortransEnabled = true;
  bool burnDvrActive = false;
  std::unique_ptr<maburquest::XrApp> xr;
  std::unique_ptr<maburquest::NativeHevcDecoder> decoder;
  std::unique_ptr<maburquest::QuestGsEngine> gs;
};

std::string toStdString(JNIEnv* env, jstring s) {
  if (!s) return {};
  const char* p = env->GetStringUTFChars(s, nullptr);
  std::string out(p ? p : "");
  if (p) env->ReleaseStringUTFChars(s, p);
  return out;
}

}  // namespace

extern "C" {

JNIEXPORT jlong JNICALL Java_com_mabur_quest_NativeBridge_nativeInit(
    JNIEnv* env, jobject thiz, jobject activity, jstring defaultConfigPath, jstring calLogDir,
    jstring gsFontPath) {
  auto* ctx = new NativeContext();
  env->GetJavaVM(&ctx->jni.vm);
  ctx->jni.bridge = env->NewGlobalRef(thiz);
  ctx->defaultConfigPath = toStdString(env, defaultConfigPath);
  ctx->calLogDir = toStdString(env, calLogDir);
  const std::string fontPath = toStdString(env, gsFontPath);

  jclass cls = env->GetObjectClass(thiz);
  ctx->jni.onVideoTextureReady = env->GetMethodID(cls, "onNativeVideoTextureReady", "(I)V");
  ctx->jni.onSettingsSurfaceReady =
      env->GetMethodID(cls, "onNativeSettingsSurfaceReady", "(Landroid/view/Surface;II)V");
  ctx->jni.onUiEvents = env->GetMethodID(cls, "onNativeUiEvents", "([I[F[F[F)V");
  ctx->jni.onPollVideoTexture = env->GetMethodID(cls, "onNativePollVideoTexture", "()V");
  ctx->jni.onSpatialStateChanged =
      env->GetMethodID(cls, "onNativeSpatialStateChanged", "(ZZZZZZZZFFF)V");
  ctx->jni.onStats = env->GetMethodID(cls, "onNativeStats", "(Ljava/lang/String;)V");
  ctx->jni.onParams = env->GetMethodID(cls, "onNativeParams", "(Ljava/lang/String;)V");
  ctx->jni.onCalState = env->GetMethodID(cls, "onNativeCalState", "(Ljava/lang/String;)V");
  ctx->jni.onOtaState = env->GetMethodID(cls, "onNativeOtaState", "(Ljava/lang/String;)V");
  ctx->jni.onChannel = env->GetMethodID(cls, "onNativeChannel", "(I)V");
  ctx->jni.onError = env->GetMethodID(cls, "onNativeError", "(Ljava/lang/String;)V");
  ctx->jni.onSessionState =
      env->GetMethodID(cls, "onNativeSessionState", "(Ljava/lang/String;Ljava/lang/String;II)V");
  ctx->jni.onRecClosed =
      env->GetMethodID(cls, "onNativeRecClosed", "(Ljava/lang/String;JI)V");
  env->DeleteLocalRef(cls);

  jobject actRef = env->NewGlobalRef(activity);

  maburquest::XrApp::Callbacks xrCb;
  xrCb.onVideoTextureReady = [ctx](int tex) {
    EnvScope sc(ctx->jni.vm);
    if (sc.env) sc.env->CallVoidMethod(ctx->jni.bridge, ctx->jni.onVideoTextureReady, tex);
  };
  xrCb.onDirectVideoWindowReady = [ctx](ANativeWindow* directWin) {
    if (ctx->decoder) ctx->decoder->setDirectWindow(directWin);
  };
  xrCb.onSettingsSurfaceReady = [ctx](jobject surface, int w, int h) {
    EnvScope sc(ctx->jni.vm);
    if (sc.env) {
      sc.env->CallVoidMethod(ctx->jni.bridge, ctx->jni.onSettingsSurfaceReady, surface, w, h);
    }
  };
  xrCb.onUiEvents = [ctx](const std::vector<maburquest::UiPointerEvent>& evs) {
    EnvScope sc(ctx->jni.vm);
    if (!sc.env || evs.empty()) return;
    const jsize n = static_cast<jsize>(evs.size());
    jintArray actions = sc.env->NewIntArray(n);
    jfloatArray us = sc.env->NewFloatArray(n);
    jfloatArray vs = sc.env->NewFloatArray(n);
    jfloatArray scrolls = sc.env->NewFloatArray(n);
    std::vector<jint> aBuf(n);
    std::vector<jfloat> uBuf(n), vBuf(n), sBuf(n);
    for (jsize i = 0; i < n; ++i) {
      aBuf[i] = static_cast<jint>(evs[i].action);
      uBuf[i] = evs[i].u;
      vBuf[i] = evs[i].v;
      sBuf[i] = evs[i].scrollY;
    }
    sc.env->SetIntArrayRegion(actions, 0, n, aBuf.data());
    sc.env->SetFloatArrayRegion(us, 0, n, uBuf.data());
    sc.env->SetFloatArrayRegion(vs, 0, n, vBuf.data());
    sc.env->SetFloatArrayRegion(scrolls, 0, n, sBuf.data());
    sc.env->CallVoidMethod(ctx->jni.bridge, ctx->jni.onUiEvents, actions, us, vs, scrolls);
    sc.env->DeleteLocalRef(actions);
    sc.env->DeleteLocalRef(us);
    sc.env->DeleteLocalRef(vs);
    sc.env->DeleteLocalRef(scrolls);
  };
  xrCb.onPollVideoTexture = [ctx]() {
    EnvScope sc(ctx->jni.vm);
    if (sc.env) sc.env->CallVoidMethod(ctx->jni.bridge, ctx->jni.onPollVideoTexture);
  };
  xrCb.onSpatialStateChanged = [ctx](bool fpv, bool pt, bool setVis, bool ht, bool htArm,
                                     bool armed, bool lsFpv, bool lsFloat, float sw, float fov,
                                     float hz) {
    if (ctx->gs) ctx->gs->setDisplayHz(hz);
    EnvScope sc(ctx->jni.vm);
    if (sc.env) {
      sc.env->CallVoidMethod(ctx->jni.bridge, ctx->jni.onSpatialStateChanged,
                             fpv ? JNI_TRUE : JNI_FALSE, pt ? JNI_TRUE : JNI_FALSE,
                             setVis ? JNI_TRUE : JNI_FALSE, ht ? JNI_TRUE : JNI_FALSE,
                             htArm ? JNI_TRUE : JNI_FALSE, armed ? JNI_TRUE : JNI_FALSE,
                             lsFpv ? JNI_TRUE : JNI_FALSE, lsFloat ? JNI_TRUE : JNI_FALSE,
                             sw, fov, hz);
    }
  };

  maburquest::NativeHevcDecoder::Callbacks decCb;
  decCb.onWantIdr = [ctx]() {
    if (ctx->gs) ctx->gs->requestIdr();
  };
  decCb.onVideoSize = [ctx](int w, int h) {
    if (ctx->xr) {
      ctx->xr->setDirectVideoSize(w, h);
      ctx->xr->renderer().setVideoSize(w, h);
    }
  };
  decCb.onDirectSurfaceChanged = [ctx](bool direct) {
    if (ctx->xr) ctx->xr->setDecoderUsingDirect(direct);
  };
  decCb.onFrameDecoded = [ctx](const maburquest::DecodedFrameInfo& info) {
    if (ctx->xr) ctx->xr->setHasPicture(true);
    if (ctx->gs) {
      ctx->gs->onDecodedFrame(info.ptsUs, info.marginUs, info.periodUs, info.decodeDoneMonoUs,
                              info.discont);
    }
  };
  decCb.onMetrics = [ctx](const maburquest::VideoMetricsSnapshot& m) {
    if (ctx->gs) ctx->gs->updateVideoMetrics(m);
  };
  decCb.queryDisplayTiming = [ctx](double& periodUs, int64_t& lastLatchMonoNs,
                                   int64_t& latchToDisplayNs) {
    if (ctx->xr) ctx->xr->queryDisplayTiming(periodUs, lastLatchMonoNs, latchToDisplayNs);
  };

  maburquest::QuestGsEngine::Callbacks gsCb;
  gsCb.onAu = [ctx](maburgs::Au&& a) {
    if (ctx->decoder) ctx->decoder->enqueueAu(std::move(a));
  };
  gsCb.onSourceHz = [ctx](float srcHz) {
    if (ctx->xr) ctx->xr->requestRefreshRateForSourceHz(srcHz);
  };
  gsCb.onDroneArmed = [ctx](bool armed) {
    if (ctx->xr) ctx->xr->setDroneArmed(armed);
  };
  gsCb.onLinkStats = [ctx](const maburplay::GsSnapshot& snap, bool stale,
                           const maburplay::GsPlayerState& ps) {
    if (ctx->xr) ctx->xr->renderer().updateLinkStats(snap, stale, ps);
  };
  gsCb.onOsd = [ctx](int rows, int cols, const uint16_t* cells) {
    if (ctx->xr) ctx->xr->renderer().updateOsdGrid(rows, cols, cells, steadyMs());
  };
  gsCb.onStats = [ctx](const std::string& json) {
    EnvScope sc(ctx->jni.vm);
    if (!sc.env) return;
    jstring js = sc.env->NewStringUTF(json.c_str());
    sc.env->CallVoidMethod(ctx->jni.bridge, ctx->jni.onStats, js);
    sc.env->DeleteLocalRef(js);
  };
  gsCb.onParams = [ctx](const std::string& json) {
    EnvScope sc(ctx->jni.vm);
    if (!sc.env) return;
    jstring js = sc.env->NewStringUTF(json.c_str());
    sc.env->CallVoidMethod(ctx->jni.bridge, ctx->jni.onParams, js);
    sc.env->DeleteLocalRef(js);
  };
  gsCb.onCalState = [ctx](const std::string& json) {
    EnvScope sc(ctx->jni.vm);
    if (!sc.env) return;
    jstring js = sc.env->NewStringUTF(json.c_str());
    sc.env->CallVoidMethod(ctx->jni.bridge, ctx->jni.onCalState, js);
    sc.env->DeleteLocalRef(js);
  };
  gsCb.onOtaState = [ctx](const std::string& json) {
    EnvScope sc(ctx->jni.vm);
    if (!sc.env) return;
    jstring js = sc.env->NewStringUTF(json.c_str());
    sc.env->CallVoidMethod(ctx->jni.bridge, ctx->jni.onOtaState, js);
    sc.env->DeleteLocalRef(js);
  };
  gsCb.onChannel = [ctx](int ch) {
    EnvScope sc(ctx->jni.vm);
    if (sc.env) sc.env->CallVoidMethod(ctx->jni.bridge, ctx->jni.onChannel, ch);
  };
  gsCb.onError = [ctx](const std::string& err) {
    EnvScope sc(ctx->jni.vm);
    if (!sc.env) return;
    jstring js = sc.env->NewStringUTF(err.c_str());
    sc.env->CallVoidMethod(ctx->jni.bridge, ctx->jni.onError, js);
    sc.env->DeleteLocalRef(js);
  };
  gsCb.onSessionState = [ctx](const std::string& st, const std::string& mode, int ch, int w) {
    EnvScope sc(ctx->jni.vm);
    if (!sc.env) return;
    jstring jst = sc.env->NewStringUTF(st.c_str());
    jstring jm = sc.env->NewStringUTF(mode.c_str());
    sc.env->CallVoidMethod(ctx->jni.bridge, ctx->jni.onSessionState, jst, jm, ch, w);
    sc.env->DeleteLocalRef(jst);
    sc.env->DeleteLocalRef(jm);
  };
  gsCb.onRecClosed = [ctx](const std::string& name, uint64_t bytes, int err) {
    EnvScope sc(ctx->jni.vm);
    if (!sc.env) return;
    jstring jn = sc.env->NewStringUTF(name.c_str());
    sc.env->CallVoidMethod(ctx->jni.bridge, ctx->jni.onRecClosed, jn, static_cast<jlong>(bytes),
                           err);
    sc.env->DeleteLocalRef(jn);
  };

  ctx->decoder = std::make_unique<maburquest::NativeHevcDecoder>(std::move(decCb));
  ctx->decoder->start();
  ctx->gs = std::make_unique<maburquest::QuestGsEngine>(std::move(gsCb));
  ctx->xr = std::make_unique<maburquest::XrApp>(ctx->jni.vm, actRef, std::move(xrCb));
  if (!fontPath.empty()) ctx->xr->renderer().loadGsFont(fontPath);
  ctx->xr->start();
  return reinterpret_cast<jlong>(ctx);
}

JNIEXPORT void JNICALL Java_com_mabur_quest_NativeBridge_nativeDestroy(JNIEnv* env, jobject,
                                                                       jlong handle) {
  auto* ctx = reinterpret_cast<NativeContext*>(handle);
  if (!ctx) return;
  if (ctx->gs) ctx->gs->stop();
  if (ctx->decoder) {
    ctx->decoder->setDirectWindow(nullptr);
    ctx->decoder->setOesWindow(nullptr);
    ctx->decoder->stop();
  }
  if (ctx->xr) ctx->xr->stop();
  if (ctx->jni.bridge) env->DeleteGlobalRef(ctx->jni.bridge);
  delete ctx;
}

JNIEXPORT void JNICALL Java_com_mabur_quest_NativeBridge_nativeOnResume(JNIEnv*, jobject,
                                                                        jlong handle) {
  if (auto* ctx = reinterpret_cast<NativeContext*>(handle); ctx && ctx->xr) {
    ctx->xr->onActivityResume();
  }
}

JNIEXPORT void JNICALL Java_com_mabur_quest_NativeBridge_nativeOnPause(JNIEnv*, jobject,
                                                                       jlong handle) {
  if (auto* ctx = reinterpret_cast<NativeContext*>(handle); ctx && ctx->xr) {
    ctx->xr->onActivityPause();
  }
}

JNIEXPORT void JNICALL Java_com_mabur_quest_NativeBridge_nativeSetVideoFrameInfo(
    JNIEnv* env, jobject, jlong handle, jboolean hasPicture, jint width, jint height,
    jfloatArray stMatrix) {
  auto* ctx = reinterpret_cast<NativeContext*>(handle);
  if (!ctx || !ctx->xr) return;
  float mat[16]{};
  if (stMatrix && env->GetArrayLength(stMatrix) >= 16) {
    env->GetFloatArrayRegion(stMatrix, 0, 16, mat);
  }
  ctx->xr->renderer().setVideoFrameInfo(hasPicture == JNI_TRUE, width, height,
                                        stMatrix ? mat : nullptr);
}

JNIEXPORT void JNICALL Java_com_mabur_quest_NativeBridge_nativeSetVideoOesSurface(
    JNIEnv* env, jobject, jlong handle, jobject surface) {
  auto* ctx = reinterpret_cast<NativeContext*>(handle);
  if (!ctx || !ctx->decoder) return;
  ANativeWindow* win = surface ? ANativeWindow_fromSurface(env, surface) : nullptr;
  ctx->decoder->setOesWindow(win);
  if (win) ANativeWindow_release(win);
}

JNIEXPORT void JNICALL Java_com_mabur_quest_NativeBridge_nativeResetVideo(JNIEnv*, jobject,
                                                                         jlong handle) {
  auto* ctx = reinterpret_cast<NativeContext*>(handle);
  if (!ctx) return;
  if (ctx->decoder) ctx->decoder->reset(maburgs::EngineMode::Spotter);
  if (ctx->xr) {
    ctx->xr->setHasPicture(false);
    ctx->xr->setDecoderUsingDirect(false);
    ctx->xr->renderer().resetVideo();
    ctx->xr->renderer().clearOsd();
    ctx->xr->renderer().resetLinkStats();
  }
}

JNIEXPORT void JNICALL Java_com_mabur_quest_NativeBridge_nativeSetColortrans(JNIEnv*, jobject,
                                                                             jlong handle,
                                                                             jboolean enabled) {
  auto* ctx = reinterpret_cast<NativeContext*>(handle);
  if (!ctx) return;
  const bool on = (enabled == JNI_TRUE);
  ctx->colortransEnabled = on;
  if (ctx->xr) {
    ctx->xr->renderer().setColortrans(on);
    ctx->xr->setColortransEnabled(on);
  }
  if (ctx->gs) ctx->gs->setColortransEnabled(on);
  if (ctx->decoder) ctx->decoder->setPreferDirect(!on && !ctx->burnDvrActive);
}

JNIEXPORT void JNICALL Java_com_mabur_quest_NativeBridge_nativeSetBurnDvrSurface(
    JNIEnv* env, jobject, jlong handle, jobject surface, jint width, jint height) {
  auto* ctx = reinterpret_cast<NativeContext*>(handle);
  if (!ctx) return;
  ANativeWindow* win = surface ? ANativeWindow_fromSurface(env, surface) : nullptr;
  ctx->burnDvrActive = (win != nullptr);
  if (ctx->xr) {
    ctx->xr->setBurnDvrActive(ctx->burnDvrActive);
    ctx->xr->renderer().setBurnDvrWindow(win, width, height, win == nullptr);
  }
  if (ctx->decoder) {
    ctx->decoder->setPreferDirect(!ctx->colortransEnabled && !ctx->burnDvrActive);
  }
  if (win) ANativeWindow_release(win);
}

JNIEXPORT jintArray JNICALL Java_com_mabur_quest_NativeBridge_nativeGetVideoSize(JNIEnv* env,
                                                                                 jobject,
                                                                                 jlong handle) {
  jintArray out = env->NewIntArray(2);
  jint vals[2] = {1280, 720};
  if (auto* ctx = reinterpret_cast<NativeContext*>(handle); ctx && ctx->decoder) {
    const int w = ctx->decoder->videoWidth();
    const int h = ctx->decoder->videoHeight();
    if (w > 0 && h > 0) {
      vals[0] = w;
      vals[1] = h;
    }
  }
  env->SetIntArrayRegion(out, 0, 2, vals);
  return out;
}

JNIEXPORT void JNICALL Java_com_mabur_quest_NativeBridge_nativeSetOsdAtlasRgba(
    JNIEnv* env, jobject, jlong handle, jint width, jint height, jbyteArray rgba) {
  auto* ctx = reinterpret_cast<NativeContext*>(handle);
  if (!ctx || !ctx->xr || !rgba) return;
  const jsize len = env->GetArrayLength(rgba);
  if (len <= 0) return;
  std::vector<uint8_t> buf(static_cast<size_t>(len));
  env->GetByteArrayRegion(rgba, 0, len, reinterpret_cast<jbyte*>(buf.data()));
  ctx->xr->renderer().setOsdAtlasRgba(width, height, buf.data(), buf.size());
}

JNIEXPORT void JNICALL Java_com_mabur_quest_NativeBridge_nativeSetFpvGoggles(JNIEnv*, jobject,
                                                                             jlong handle,
                                                                             jboolean enabled) {
  if (auto* ctx = reinterpret_cast<NativeContext*>(handle); ctx && ctx->xr) {
    ctx->xr->setFpvGogglesMode(enabled == JNI_TRUE);
  }
}

JNIEXPORT void JNICALL Java_com_mabur_quest_NativeBridge_nativeRecenterWindows(JNIEnv*, jobject,
                                                                              jlong handle) {
  if (auto* ctx = reinterpret_cast<NativeContext*>(handle); ctx && ctx->xr) {
    ctx->xr->recenterWindows();
  }
}

JNIEXPORT void JNICALL Java_com_mabur_quest_NativeBridge_nativeSetScreenWidth(JNIEnv*, jobject,
                                                                              jlong handle,
                                                                              jfloat widthM) {
  if (auto* ctx = reinterpret_cast<NativeContext*>(handle); ctx && ctx->xr) {
    ctx->xr->setScreenWidth(widthM);
  }
}

JNIEXPORT void JNICALL Java_com_mabur_quest_NativeBridge_nativeSetGogglesFov(JNIEnv*, jobject,
                                                                             jlong handle,
                                                                             jfloat fovDeg) {
  if (auto* ctx = reinterpret_cast<NativeContext*>(handle); ctx && ctx->xr) {
    ctx->xr->setGogglesFovDeg(fovDeg);
  }
}

JNIEXPORT void JNICALL Java_com_mabur_quest_NativeBridge_nativeSetSettingsVisibleInGoggles(
    JNIEnv*, jobject, jlong handle, jboolean visible) {
  if (auto* ctx = reinterpret_cast<NativeContext*>(handle); ctx && ctx->xr) {
    ctx->xr->setSettingsVisibleInGoggles(visible == JNI_TRUE);
  }
}

JNIEXPORT void JNICALL Java_com_mabur_quest_NativeBridge_nativeSetHandTracking(JNIEnv*, jobject,
                                                                               jlong handle,
                                                                               jboolean enabled) {
  if (auto* ctx = reinterpret_cast<NativeContext*>(handle); ctx && ctx->xr) {
    ctx->xr->setHandTrackingEnabled(enabled == JNI_TRUE);
  }
}

JNIEXPORT void JNICALL Java_com_mabur_quest_NativeBridge_nativeSetDisableHandsWhenArmed(
    JNIEnv*, jobject, jlong handle, jboolean enabled) {
  if (auto* ctx = reinterpret_cast<NativeContext*>(handle); ctx && ctx->xr) {
    ctx->xr->setDisableHandsWhenArmed(enabled == JNI_TRUE);
  }
}

JNIEXPORT void JNICALL Java_com_mabur_quest_NativeBridge_nativeSetLinkStatsOnFpv(
    JNIEnv*, jobject, jlong handle, jboolean enabled) {
  if (auto* ctx = reinterpret_cast<NativeContext*>(handle); ctx && ctx->xr) {
    ctx->xr->setLinkStatsOnFpv(enabled == JNI_TRUE);
  }
}

JNIEXPORT void JNICALL Java_com_mabur_quest_NativeBridge_nativeSetLinkStatsFloating(
    JNIEnv*, jobject, jlong handle, jboolean enabled) {
  if (auto* ctx = reinterpret_cast<NativeContext*>(handle); ctx && ctx->xr) {
    ctx->xr->setLinkStatsFloating(enabled == JNI_TRUE);
  }
}

JNIEXPORT void JNICALL Java_com_mabur_quest_NativeBridge_nativeConnect(
    JNIEnv* env, jobject, jlong handle, jstring mode, jint ch, jint width, jstring overlayToml,
    jstring relayAddr, jintArray usbFds) {
  auto* ctx = reinterpret_cast<NativeContext*>(handle);
  if (!ctx || !ctx->gs) return;
  maburquest::QuestGsEngine::StartOpts o;
  o.defaultConfigPath = ctx->defaultConfigPath;
  o.calLogDir = ctx->calLogDir;
  o.overlayToml = toStdString(env, overlayToml);
  o.mode = (toStdString(env, mode) == "gs") ? maburgs::EngineMode::Gs : maburgs::EngineMode::Spotter;
  o.ch = ch;
  o.width = width;
  o.relayAddr = toStdString(env, relayAddr);
  if (usbFds) {
    const jsize n = env->GetArrayLength(usbFds);
    o.usbFds.resize(static_cast<size_t>(n));
    if (n > 0) env->GetIntArrayRegion(usbFds, 0, n, o.usbFds.data());
  }
  o.displayHz = ctx->xr ? ctx->xr->displayHz() : 90.f;
  if (ctx->decoder) ctx->decoder->reset(o.mode);
  if (ctx->xr) {
    ctx->xr->setHasPicture(false);
    ctx->xr->setDecoderUsingDirect(false);
  }
  ctx->gs->start(std::move(o));
}

JNIEXPORT void JNICALL Java_com_mabur_quest_NativeBridge_nativeDisconnect(JNIEnv*, jobject,
                                                                         jlong handle) {
  auto* ctx = reinterpret_cast<NativeContext*>(handle);
  if (!ctx) return;
  if (ctx->gs) ctx->gs->stop();
  if (ctx->decoder) ctx->decoder->reset(maburgs::EngineMode::Spotter);
  if (ctx->xr) {
    ctx->xr->setHasPicture(false);
    ctx->xr->setDecoderUsingDirect(false);
    ctx->xr->renderer().resetVideo();
    ctx->xr->renderer().clearOsd();
    ctx->xr->renderer().resetLinkStats();
  }
}

JNIEXPORT void JNICALL Java_com_mabur_quest_NativeBridge_nativeSetVtxRec(JNIEnv*, jobject,
                                                                        jlong handle, jboolean on) {
  if (auto* ctx = reinterpret_cast<NativeContext*>(handle); ctx && ctx->gs) {
    ctx->gs->setVtxRec(on == JNI_TRUE);
  }
}

JNIEXPORT void JNICALL Java_com_mabur_quest_NativeBridge_nativeSetLocalRec(
    JNIEnv* env, jobject, jlong handle, jboolean on, jstring path, jstring fileName) {
  if (auto* ctx = reinterpret_cast<NativeContext*>(handle); ctx && ctx->gs) {
    ctx->gs->setLocalRec(on == JNI_TRUE, toStdString(env, path), toStdString(env, fileName));
  }
}

JNIEXPORT void JNICALL Java_com_mabur_quest_NativeBridge_nativeRequestIdr(JNIEnv*, jobject,
                                                                         jlong handle) {
  if (auto* ctx = reinterpret_cast<NativeContext*>(handle); ctx && ctx->gs) {
    ctx->gs->requestIdr();
  }
}

JNIEXPORT void JNICALL Java_com_mabur_quest_NativeBridge_nativeSetPhaseLock(JNIEnv*, jobject,
                                                                           jlong handle,
                                                                           jboolean enabled) {
  if (auto* ctx = reinterpret_cast<NativeContext*>(handle); ctx && ctx->gs) {
    ctx->gs->setPhaseLock(enabled == JNI_TRUE);
  }
}

JNIEXPORT void JNICALL Java_com_mabur_quest_NativeBridge_nativeParamRefresh(JNIEnv*, jobject,
                                                                           jlong handle) {
  if (auto* ctx = reinterpret_cast<NativeContext*>(handle); ctx && ctx->gs) {
    ctx->gs->paramRefresh();
  }
}

JNIEXPORT void JNICALL Java_com_mabur_quest_NativeBridge_nativeParamSet(JNIEnv* env, jobject,
                                                                        jlong handle, jstring id,
                                                                        jstring text) {
  if (auto* ctx = reinterpret_cast<NativeContext*>(handle); ctx && ctx->gs) {
    ctx->gs->paramSet(toStdString(env, id), toStdString(env, text));
  }
}

JNIEXPORT void JNICALL Java_com_mabur_quest_NativeBridge_nativeCalStart(JNIEnv* env, jobject,
                                                                        jlong handle,
                                                                        jstring tokensCsv) {
  if (auto* ctx = reinterpret_cast<NativeContext*>(handle); ctx && ctx->gs) {
    const std::string csv = toStdString(env, tokensCsv);
    std::vector<std::string> tokens;
    size_t i = 0;
    while (i < csv.size()) {
      while (i < csv.size() && (csv[i] == ',' || csv[i] == ' ' || csv[i] == '\t')) ++i;
      const size_t start = i;
      while (i < csv.size() && csv[i] != ',' && csv[i] != ' ' && csv[i] != '\t') ++i;
      if (i > start) tokens.push_back(csv.substr(start, i - start));
    }
    ctx->gs->calStart(tokens);
  }
}

JNIEXPORT void JNICALL Java_com_mabur_quest_NativeBridge_nativeCalAbort(JNIEnv*, jobject,
                                                                        jlong handle) {
  if (auto* ctx = reinterpret_cast<NativeContext*>(handle); ctx && ctx->gs) {
    ctx->gs->calAbort();
  }
}

JNIEXPORT void JNICALL Java_com_mabur_quest_NativeBridge_nativeOtaStart(
    JNIEnv* env, jobject, jlong handle, jstring filePath, jstring sha256Hex,
    jstring targetVersion) {
  if (auto* ctx = reinterpret_cast<NativeContext*>(handle); ctx && ctx->gs) {
    ctx->gs->otaStart(toStdString(env, filePath), toStdString(env, sha256Hex),
                      toStdString(env, targetVersion));
  }
}

JNIEXPORT void JNICALL Java_com_mabur_quest_NativeBridge_nativeOtaCancel(JNIEnv*, jobject,
                                                                        jlong handle) {
  if (auto* ctx = reinterpret_cast<NativeContext*>(handle); ctx && ctx->gs) {
    ctx->gs->otaCancel();
  }
}

JNIEXPORT void JNICALL Java_com_mabur_quest_NativeBridge_nativeOtaRefreshIdent(JNIEnv*, jobject,
                                                                              jlong handle) {
  if (auto* ctx = reinterpret_cast<NativeContext*>(handle); ctx && ctx->gs) {
    ctx->gs->otaRefreshIdent();
  }
}

}  // extern "C"

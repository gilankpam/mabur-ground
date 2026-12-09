#include "gl_renderer.h"

#include <GLES2/gl2ext.h>
#include <android/log.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "mabur_gl", __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "mabur_gl", __VA_ARGS__)

namespace maburquest {
namespace {

constexpr int kAtlasCols = 32;
constexpr int kGlyphW = 36;
constexpr int kGlyphH = 54;
constexpr uint64_t kOsdStaleMs = 5000;
constexpr int kHudWidth = 1920;
constexpr int kHudHeight = 1080;

uint64_t steadyMs() {
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now().time_since_epoch())
          .count());
}

const char* kVideoVs = R"GLSL(#version 300 es
layout(location = 0) in vec2 a_pos;
layout(location = 1) in vec2 a_uv;
uniform mat4 u_stMat;
out vec2 v_uv;
void main() {
  // SurfaceTexture matrix transforms standard bottom-left UV (y=0 bottom, y=1 top).
  vec4 tc = u_stMat * vec4(a_uv.x, 1.0 - a_uv.y, 0.0, 1.0);
  v_uv = tc.xy;
  gl_Position = vec4(a_pos, 0.0, 1.0);
}
)GLSL";

// Exact kColorTrans3 constants matching gs/player/src/frame_colortrans.cpp
// and web/ui/src/lib/colortrans.js.
const char* kVideoFs = R"GLSL(#version 300 es
#extension GL_OES_EGL_image_external_essl3 : require
precision highp float;
in vec2 v_uv;
uniform samplerExternalOES u_tex;
uniform int u_colortrans;
out vec4 fragColor;

const float kYoff = 0.04887585532746823;
const float kBlackLift = 0.020;
const mat3 kM = mat3(1.17866031, -0.11147506, 0.03243649,
                     0.17460893,  1.55408099, 0.11275820,
                     0.01571472, -0.07362197, 1.22378927);
const float kGamma = 1.0;
const float kLift = -0.15;
const float kGain = 1.75;
const vec3  kMult = vec3(1.0, 1.0, 1.0);
const float kSat = 0.775;

void main() {
  vec3 c = texture(u_tex, v_uv).rgb;
  if (u_colortrans == 0) {
    fragColor = vec4(c, 1.0);
    return;
  }
  vec3 y = kM * (c - vec3(kYoff)) + vec3(kBlackLift);
  c = clamp(y, 0.0, 1.0);
  y = pow(c, vec3(kGamma));
  y += vec3(kLift);
  y *= kGain;
  y *= kMult;
  float l = dot(y, vec3(0.2126, 0.7152, 0.0722));
  y = mix(vec3(l), y, kSat);
  fragColor = vec4(clamp(y, 0.0, 1.0), 1.0);
}
)GLSL";

const char* kOsdVs = R"GLSL(#version 300 es
layout(location = 0) in vec2 a_pos;
layout(location = 1) in vec2 a_uv;
out vec2 v_uv;
void main() {
  v_uv = a_uv;
  gl_Position = vec4(a_pos, 0.0, 1.0);
}
)GLSL";

const char* kOsdFs = R"GLSL(#version 300 es
precision mediump float;
in vec2 v_uv;
uniform sampler2D u_tex;
out vec4 fragColor;
void main() {
  fragColor = texture(u_tex, v_uv);
}
)GLSL";

// GsDraw writes premultiplied 0xAARRGGBB words (BGRA bytes on little-endian ARM64).
const char* kGsHudFs = R"GLSL(#version 300 es
precision mediump float;
in vec2 v_uv;
uniform sampler2D u_tex;
out vec4 fragColor;
void main() {
  vec4 c = texture(u_tex, v_uv);
  fragColor = vec4(c.b, c.g, c.r, c.a);
}
)GLSL";

const char* kStatsCardFs = R"GLSL(#version 300 es
precision mediump float;
in vec2 v_uv;
uniform vec2 u_size;
out vec4 fragColor;
void main() {
  vec2 halfSize = max(u_size * 0.5 - vec2(1.0), vec2(4.0));
  float radius = min(22.0, min(halfSize.x, halfSize.y) - 1.0);
  vec2 p = abs((v_uv - 0.5) * u_size) - (halfSize - vec2(radius));
  float d = length(max(p, 0.0)) + min(max(p.x, p.y), 0.0) - radius;
  float mask = 1.0 - smoothstep(-0.9, 0.9, d);
  if (mask <= 0.001) discard;
  float border = smoothstep(-2.4, -0.8, d) * mask;
  vec3 fillCol = vec3(0.055, 0.068, 0.105);
  float fillAlpha = 0.86 * mask;
  vec3 rimCol = vec3(0.74, 0.80, 0.94);
  float rimAlpha = 0.36 * border;
  float outA = clamp(fillAlpha + rimAlpha * (1.0 - fillAlpha), 0.0, 1.0);
  vec3 outRgb = mix(fillCol * fillAlpha, rimCol * rimAlpha, border * 0.55);
  fragColor = vec4(outRgb, outA);
}
)GLSL";

const char* kLineVs = R"GLSL(#version 300 es
layout(location = 0) in vec3 a_pos;
layout(location = 1) in vec4 a_col;
uniform mat4 u_mvp;
out vec4 v_col;
void main() {
  v_col = a_col;
  gl_Position = u_mvp * vec4(a_pos, 1.0);
}
)GLSL";

const char* kLineFs = R"GLSL(#version 300 es
precision mediump float;
in vec4 v_col;
out vec4 fragColor;
void main() {
  fragColor = v_col;
}
)GLSL";

const char* kHandVs = R"GLSL(#version 300 es
layout(location = 0) in vec3 a_pos;
layout(location = 1) in vec3 a_norm;
layout(location = 2) in vec4 a_jIdx;
layout(location = 3) in vec4 a_jWt;
uniform mat4 u_viewProj;
uniform mat4 u_joints[26];
out vec3 v_worldPos;
out vec3 v_worldNorm;
void main() {
  mat4 skin = mat4(0.0);
  int i0 = clamp(int(a_jIdx.x + 0.5), 0, 25);
  int i1 = clamp(int(a_jIdx.y + 0.5), 0, 25);
  int i2 = clamp(int(a_jIdx.z + 0.5), 0, 25);
  int i3 = clamp(int(a_jIdx.w + 0.5), 0, 25);
  skin += u_joints[i0] * a_jWt.x;
  skin += u_joints[i1] * a_jWt.y;
  skin += u_joints[i2] * a_jWt.z;
  skin += u_joints[i3] * a_jWt.w;
  vec4 wp = skin * vec4(a_pos, 1.0);
  vec3 wn = mat3(skin) * a_norm;
  float nl = length(wn);
  v_worldNorm = (nl > 1e-5) ? (wn / nl) : vec3(0.0, 1.0, 0.0);
  v_worldPos = wp.xyz;
  gl_Position = u_viewProj * wp;
}
)GLSL";

const char* kHandFs = R"GLSL(#version 300 es
precision mediump float;
in vec3 v_worldPos;
in vec3 v_worldNorm;
uniform vec3 u_eyePos;
uniform vec3 u_indexTip;
uniform vec3 u_thumbTip;
uniform vec3 u_wristPos;
uniform vec3 u_wristFwd;
uniform float u_pinch;
out vec4 fragColor;
void main() {
  vec3 N = normalize(v_worldNorm);
  vec3 V = normalize(u_eyePos - v_worldPos);
  float ndv = abs(dot(N, V));
  float fresnel = pow(clamp(1.0 - ndv, 0.0, 1.0), 2.2);
  float topKey = 0.5 + 0.5 * N.y;

  vec3 glassBase = vec3(0.20, 0.24, 0.32) + vec3(0.05, 0.06, 0.08) * topKey;
  vec3 idleRim = vec3(0.94, 0.97, 1.00);
  vec3 pinchRim = vec3(0.72, 0.68, 1.00);
  float pinchAmt = clamp(u_pinch, 0.0, 1.0);
  vec3 rimCol = mix(idleRim, pinchRim, pinchAmt);

  float idxGlow = smoothstep(0.032, 0.004, length(v_worldPos - u_indexTip));
  float thmGlow = smoothstep(0.032, 0.004, length(v_worldPos - u_thumbTip));
  float tipGlow = max(idxGlow, thmGlow) * pinchAmt;

  vec3 col = mix(glassBase, rimCol, clamp(fresnel * 1.25, 0.0, 1.0));
  col += vec3(0.82, 0.80, 1.00) * (tipGlow * 0.45);

  float along = dot(v_worldPos - u_wristPos, u_wristFwd);
  float wristFade = smoothstep(-0.034, 0.016, along);

  float alpha = clamp(0.04 + fresnel * 0.58 + tipGlow * 0.26, 0.0, 0.86) * wristFade;
  fragColor = vec4(col, alpha);
}
)GLSL";

}  // namespace

GlRenderer::~GlRenderer() {
  destroyPrograms();
  shutdownEgl();
}

bool GlRenderer::initEgl() {
  dpy_ = eglGetDisplay(EGL_DEFAULT_DISPLAY);
  if (dpy_ == EGL_NO_DISPLAY) return false;
  if (!eglInitialize(dpy_, nullptr, nullptr)) return false;

  const EGLint cfgAttribsRec[] = {
      EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
      EGL_SURFACE_TYPE, EGL_PBUFFER_BIT | EGL_WINDOW_BIT,
      EGL_RED_SIZE, 8,
      EGL_GREEN_SIZE, 8,
      EGL_BLUE_SIZE, 8,
      EGL_ALPHA_SIZE, 8,
      EGL_DEPTH_SIZE, 16,
      EGL_RECORDABLE_ANDROID, 1,
      EGL_NONE,
  };
  const EGLint cfgAttribsWin[] = {
      EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
      EGL_SURFACE_TYPE, EGL_PBUFFER_BIT | EGL_WINDOW_BIT,
      EGL_RED_SIZE, 8,
      EGL_GREEN_SIZE, 8,
      EGL_BLUE_SIZE, 8,
      EGL_ALPHA_SIZE, 8,
      EGL_DEPTH_SIZE, 16,
      EGL_NONE,
  };
  const EGLint cfgAttribsPb[] = {
      EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
      EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
      EGL_RED_SIZE, 8,
      EGL_GREEN_SIZE, 8,
      EGL_BLUE_SIZE, 8,
      EGL_ALPHA_SIZE, 8,
      EGL_DEPTH_SIZE, 16,
      EGL_NONE,
  };
  EGLint n = 0;
  if ((!eglChooseConfig(dpy_, cfgAttribsRec, &cfg_, 1, &n) || n == 0) &&
      (!eglChooseConfig(dpy_, cfgAttribsWin, &cfg_, 1, &n) || n == 0) &&
      (!eglChooseConfig(dpy_, cfgAttribsPb, &cfg_, 1, &n) || n == 0)) {
    LOGE("eglChooseConfig failed");
    return false;
  }
  pfnEglPresentationTime_ = reinterpret_cast<PFNEGLPRESENTATIONTIMEANDROIDPROC>(
      eglGetProcAddress("eglPresentationTimeANDROID"));

  const EGLint ctxAttribs[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
  ctx_ = eglCreateContext(dpy_, cfg_, EGL_NO_CONTEXT, ctxAttribs);
  if (ctx_ == EGL_NO_CONTEXT) {
    LOGE("eglCreateContext failed");
    return false;
  }

  const EGLint pbAttribs[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE};
  surf_ = eglCreatePbufferSurface(dpy_, cfg_, pbAttribs);
  if (surf_ == EGL_NO_SURFACE || !eglMakeCurrent(dpy_, surf_, surf_, ctx_)) {
    LOGE("eglMakeCurrent failed");
    return false;
  }
  return initPrograms();
}

void GlRenderer::shutdownEgl() {
  if (dpy_ != EGL_NO_DISPLAY) {
    eglMakeCurrent(dpy_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    if (ctx_ != EGL_NO_CONTEXT) eglDestroyContext(dpy_, ctx_);
    if (surf_ != EGL_NO_SURFACE) eglDestroySurface(dpy_, surf_);
    eglTerminate(dpy_);
  }
  dpy_ = EGL_NO_DISPLAY;
  ctx_ = EGL_NO_CONTEXT;
  surf_ = EGL_NO_SURFACE;
  cfg_ = nullptr;
}

GLuint GlRenderer::compileShader(GLenum type, const char* src) {
  const GLuint sh = glCreateShader(type);
  glShaderSource(sh, 1, &src, nullptr);
  glCompileShader(sh);
  GLint ok = 0;
  glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
  if (!ok) {
    char buf[512];
    glGetShaderInfoLog(sh, sizeof(buf), nullptr, buf);
    LOGE("shader compile error: %s", buf);
    glDeleteShader(sh);
    return 0;
  }
  return sh;
}

GLuint GlRenderer::linkProgram(const char* vs, const char* fs) {
  const GLuint v = compileShader(GL_VERTEX_SHADER, vs);
  const GLuint f = compileShader(GL_FRAGMENT_SHADER, fs);
  if (!v || !f) {
    if (v) glDeleteShader(v);
    if (f) glDeleteShader(f);
    return 0;
  }
  const GLuint p = glCreateProgram();
  glAttachShader(p, v);
  glAttachShader(p, f);
  glLinkProgram(p);
  glDeleteShader(v);
  glDeleteShader(f);
  GLint ok = 0;
  glGetProgramiv(p, GL_LINK_STATUS, &ok);
  if (!ok) {
    char buf[512];
    glGetProgramInfoLog(p, sizeof(buf), nullptr, buf);
    LOGE("program link error: %s", buf);
    glDeleteProgram(p);
    return 0;
  }
  return p;
}

bool GlRenderer::initPrograms() {
  videoProg_ = linkProgram(kVideoVs, kVideoFs);
  osdProg_ = linkProgram(kOsdVs, kOsdFs);
  gsHudProg_ = linkProgram(kOsdVs, kGsHudFs);
  statsCardProg_ = linkProgram(kOsdVs, kStatsCardFs);
  lineProg_ = linkProgram(kLineVs, kLineFs);
  handProg_ = linkProgram(kHandVs, kHandFs);
  if (!videoProg_ || !osdProg_ || !gsHudProg_ || !statsCardProg_ || !lineProg_ || !handProg_) {
    return false;
  }

  uStMat_ = glGetUniformLocation(videoProg_, "u_stMat");
  uColortrans_ = glGetUniformLocation(videoProg_, "u_colortrans");
  uVideoTex_ = glGetUniformLocation(videoProg_, "u_tex");
  uOsdTex_ = glGetUniformLocation(osdProg_, "u_tex");
  uGsHudTex_ = glGetUniformLocation(gsHudProg_, "u_tex");
  uCardSize_ = glGetUniformLocation(statsCardProg_, "u_size");
  uLineMvp_ = glGetUniformLocation(lineProg_, "u_mvp");
  uHandViewProj_ = glGetUniformLocation(handProg_, "u_viewProj");
  uHandJoints_ = glGetUniformLocation(handProg_, "u_joints[0]");
  uHandEyePos_ = glGetUniformLocation(handProg_, "u_eyePos");
  uHandIndexTip_ = glGetUniformLocation(handProg_, "u_indexTip");
  uHandThumbTip_ = glGetUniformLocation(handProg_, "u_thumbTip");
  uHandWristPos_ = glGetUniformLocation(handProg_, "u_wristPos");
  uHandWristFwd_ = glGetUniformLocation(handProg_, "u_wristFwd");
  uHandPinch_ = glGetUniformLocation(handProg_, "u_pinch");

  glGenTextures(1, &videoOesTex_);
  glBindTexture(GL_TEXTURE_EXTERNAL_OES, videoOesTex_);
  glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

  glGenTextures(1, &osdAtlasTex_);
  glBindTexture(GL_TEXTURE_2D, osdAtlasTex_);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

  glGenTextures(1, &gsHudTex_);
  glBindTexture(GL_TEXTURE_2D, gsHudTex_);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

  glGenBuffers(1, &vbo_);
  glGenBuffers(1, &osdVbo_);
  glGenBuffers(1, &lineVbo_);
  glGenFramebuffers(1, &fboVideo_);
  glGenFramebuffers(1, &fboEye_);
  return true;
}

void GlRenderer::destroyPrograms() {
  if (dpy_ == EGL_NO_DISPLAY) return;
  releaseBurnDvrSurfaceOnEglThread();
  if (videoProg_) glDeleteProgram(videoProg_);
  if (osdProg_) glDeleteProgram(osdProg_);
  if (gsHudProg_) glDeleteProgram(gsHudProg_);
  if (statsCardProg_) glDeleteProgram(statsCardProg_);
  if (lineProg_) glDeleteProgram(lineProg_);
  if (handProg_) glDeleteProgram(handProg_);
  if (videoOesTex_) glDeleteTextures(1, &videoOesTex_);
  if (osdAtlasTex_) glDeleteTextures(1, &osdAtlasTex_);
  if (gsHudTex_) glDeleteTextures(1, &gsHudTex_);
  if (vbo_) glDeleteBuffers(1, &vbo_);
  if (osdVbo_) glDeleteBuffers(1, &osdVbo_);
  if (lineVbo_) glDeleteBuffers(1, &lineVbo_);
  for (auto& hm : handMeshes_) {
    if (hm.vbo) glDeleteBuffers(1, &hm.vbo);
    if (hm.ibo) glDeleteBuffers(1, &hm.ibo);
    hm = HandGpuMesh{};
  }
  if (eyeDepthRbo_) glDeleteRenderbuffers(1, &eyeDepthRbo_);
  if (fboVideo_) glDeleteFramebuffers(1, &fboVideo_);
  if (fboEye_) glDeleteFramebuffers(1, &fboEye_);
  videoProg_ = osdProg_ = gsHudProg_ = statsCardProg_ = lineProg_ = handProg_ = 0;
  videoOesTex_ = osdAtlasTex_ = gsHudTex_ = 0;
  gsHudTexAllocated_ = false;
  vbo_ = osdVbo_ = lineVbo_ = 0;
  eyeDepthRbo_ = 0;
  eyeDepthW_ = eyeDepthH_ = 0;
  fboVideo_ = fboEye_ = 0;
}

void GlRenderer::setVideoSize(int videoW, int videoH) {
  std::lock_guard<std::mutex> lk(videoMu_);
  if (videoW > 0 && videoH > 0) {
    videoW_ = videoW;
    videoH_ = videoH;
  }
}

void GlRenderer::setVideoFrameInfo(bool hasPicture, int videoW, int videoH, const float stMat[16]) {
  std::lock_guard<std::mutex> lk(videoMu_);
  hasPicture_ = hasPicture;
  if (videoW > 0 && videoH > 0) {
    videoW_ = videoW;
    videoH_ = videoH;
  }
  if (stMat) {
    std::memcpy(stMat_, stMat, sizeof(stMat_));
    ++videoFrameSeq_;
  }
}

void GlRenderer::resetVideo() {
  std::lock_guard<std::mutex> lk(videoMu_);
  hasPicture_ = false;
}

void GlRenderer::updateOsdGrid(int rows, int cols, const uint16_t* cells, uint64_t nowMs) {
  if (rows <= 0 || cols <= 0 || !cells) return;
  std::lock_guard<std::mutex> lk(osdMu_);
  osdRows_ = rows;
  osdCols_ = cols;
  osdLastMs_ = nowMs;
  osdCells_.assign(cells, cells + static_cast<size_t>(rows) * static_cast<size_t>(cols));
  ++osdVersion_;
}

void GlRenderer::clearOsd() {
  std::lock_guard<std::mutex> lk(osdMu_);
  osdRows_ = 0;
  osdCols_ = 0;
  osdCells_.clear();
  ++osdVersion_;
}

void GlRenderer::setOsdAtlasRgba(int width, int height, const uint8_t* rgba, size_t len) {
  if (width <= 0 || height <= 0 || !rgba || len < static_cast<size_t>(width) * height * 4) return;
  std::lock_guard<std::mutex> lk(osdMu_);
  pendingAtlasW_ = width;
  pendingAtlasH_ = height;
  pendingAtlasRgba_.assign(rgba, rgba + static_cast<size_t>(width) * height * 4);
  atlasDirty_ = true;
  ++osdVersion_;
}

bool GlRenderer::hasOsdChangedOrExpired() {
  {
    std::lock_guard<std::mutex> lk(osdMu_);
    if (atlasDirty_ || osdVersion_ != osdRenderedVersion_) return true;
    if (lastOsdVisible_ && (osdRows_ == 0 || steadyMs() - osdLastMs_ >= kOsdStaleMs)) {
      return true;
    }
  }
  {
    std::lock_guard<std::mutex> lk(gsHudMu_);
    if (linkStatsOnFpv_ != lastLinkStatsOnFpv_) return true;
    if (linkStatsOnFpv_) {
      if (gsHudVersion_ != gsHudOsdRenderedVersion_) return true;
      if (burnDvrRecActive_ && (steadyMs() - burnDvrStartMs_) / 1000 != lastBurnSecShown_) {
        return true;
      }
    }
  }
  return false;
}

bool GlRenderer::loadGsFont(const std::string& path) {
  auto font = std::make_unique<maburplay::GsFont>();
  std::string err;
  if (!font->load(path, &err)) {
    LOGE("failed to load gs font %s: %s", path.c_str(), err.c_str());
    return false;
  }
  auto bar = std::make_unique<maburplay::GsCompactBar>(*font, maburplay::RecTarget::kBoth);
  if (!bar->layout(kHudWidth, kHudHeight, &err)) {
    LOGE("failed to layout GsCompactBar: %s", err.c_str());
    return false;
  }
  std::lock_guard<std::mutex> lk(gsHudMu_);
  gsFont_ = std::move(font);
  gsBar_ = std::move(bar);
  gsHudPixels_.assign(static_cast<size_t>(kHudWidth) * kHudHeight, 0u);
  gsHudFullUpload_ = true;
  ++gsHudVersion_;
  LOGI("loaded gs_osd.gfont (%d px / rec %d px)", gsBar_->debug_atlas_px(),
       gsBar_->debug_rec_atlas_px());
  return true;
}

void GlRenderer::setLinkStatsOnFpv(bool enabled) {
  std::lock_guard<std::mutex> lk(gsHudMu_);
  if (linkStatsOnFpv_ == enabled) return;
  linkStatsOnFpv_ = enabled;
  ++gsHudVersion_;
}

void GlRenderer::setLinkStatsFloating(bool enabled) {
  std::lock_guard<std::mutex> lk(gsHudMu_);
  if (linkStatsFloating_ == enabled) return;
  linkStatsFloating_ = enabled;
  if (enabled) ++gsHudVersion_;
}

void GlRenderer::updateLinkStats(const maburplay::GsSnapshot& snap, bool stale,
                                 const maburplay::GsPlayerState& ps) {
  std::lock_guard<std::mutex> lk(gsHudMu_);
  gsSnap_ = snap;
  gsStale_ = stale;
  gsPlayer_ = ps;
  ++gsHudVersion_;
}

void GlRenderer::resetLinkStats() {
  std::lock_guard<std::mutex> lk(gsHudMu_);
  gsSnap_ = maburplay::GsSnapshot{};
  gsStale_ = true;
  gsPlayer_ = maburplay::GsPlayerState{};
  ++gsHudVersion_;
}

bool GlRenderer::hasStatsCardChanged() {
  std::lock_guard<std::mutex> lk(gsHudMu_);
  if (!gsHudTexAllocated_ && gsBar_) return true;
  if (gsHudVersion_ != gsHudStatsRenderedVersion_) return true;
  if (burnDvrRecActive_ && (steadyMs() - burnDvrStartMs_) / 1000 != lastBurnSecShown_) {
    return true;
  }
  return false;
}

void GlRenderer::setHandMesh(int handIdx, const HandMeshData& mesh) {
  if (handIdx < 0 || handIdx > 1) return;
  std::lock_guard<std::mutex> lk(handMeshMu_);
  pendingHandMeshes_[handIdx] = mesh;
  handMeshDirty_[handIdx] = true;
}

void GlRenderer::uploadPendingHandMeshes() {
  std::lock_guard<std::mutex> lk(handMeshMu_);
  for (int i = 0; i < 2; ++i) {
    if (!handMeshDirty_[i]) continue;
    handMeshDirty_[i] = false;
    const auto& src = pendingHandMeshes_[i];
    auto& dst = handMeshes_[i];
    if (dst.vbo) glDeleteBuffers(1, &dst.vbo);
    if (dst.ibo) glDeleteBuffers(1, &dst.ibo);
    dst = HandGpuMesh{};
    if (!src.valid || src.vertices.empty() || src.indices.empty()) continue;

    glGenBuffers(1, &dst.vbo);
    glBindBuffer(GL_ARRAY_BUFFER, dst.vbo);
    glBufferData(GL_ARRAY_BUFFER,
                 static_cast<GLsizeiptr>(src.vertices.size() * sizeof(HandVertex)),
                 src.vertices.data(), GL_STATIC_DRAW);
    glGenBuffers(1, &dst.ibo);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, dst.ibo);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER,
                 static_cast<GLsizeiptr>(src.indices.size() * sizeof(uint16_t)),
                 src.indices.data(), GL_STATIC_DRAW);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);

    dst.indexCount = static_cast<GLsizei>(src.indices.size());
    dst.invBindMats = src.invBindMats;
    dst.jointCount = src.jointCount;
    dst.valid = true;
  }
}

void GlRenderer::ensureFbo(GLuint& fbo, GLuint tex) {
  glBindFramebuffer(GL_FRAMEBUFFER, fbo);
  glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
}

void GlRenderer::ensureEyeFbo(GLuint tex, int width, int height) {
  glBindFramebuffer(GL_FRAMEBUFFER, fboEye_);
  glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
  if (eyeDepthRbo_ == 0 || eyeDepthW_ != width || eyeDepthH_ != height) {
    if (eyeDepthRbo_ == 0) glGenRenderbuffers(1, &eyeDepthRbo_);
    glBindRenderbuffer(GL_RENDERBUFFER, eyeDepthRbo_);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, width, height);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, eyeDepthRbo_);
    glBindRenderbuffer(GL_RENDERBUFFER, 0);
    eyeDepthW_ = width;
    eyeDepthH_ = height;
  }
}

void GlRenderer::renderVideoQuad(GLuint targetTex, int width, int height) {
  ensureFbo(fboVideo_, targetTex);
  drawVideoAndOsd(width, height);
  glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

void GlRenderer::drawVideoAndOsd(int width, int height) {
  glDisable(GL_DEPTH_TEST);
  glDisable(GL_CULL_FACE);
  glDisable(GL_BLEND);
  glViewport(0, 0, width, height);

  bool hasPic = false;
  int vw = 1280, vh = 720;
  float mat[16]{};
  {
    std::lock_guard<std::mutex> lk(videoMu_);
    hasPic = hasPicture_;
    vw = videoW_;
    vh = videoH_;
    std::memcpy(mat, stMat_, sizeof(mat));
  }

  // Standby dark slate before first picture; pure black bars when letterboxing live video.
  if (hasPic) {
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
  } else {
    glClearColor(0.055f, 0.062f, 0.095f, 1.0f);
  }
  glClear(GL_COLOR_BUFFER_BIT);

  // Letterbox video aspect into the 16:9 quad.
  const float targetAspect = static_cast<float>(width) / static_cast<float>(std::max(1, height));
  const float vidAspect = static_cast<float>(vw) / static_cast<float>(std::max(1, vh));
  float sx = 1.0f, sy = 1.0f;
  if (vidAspect > targetAspect) {
    sy = targetAspect / vidAspect;
  } else if (vidAspect < targetAspect) {
    sx = vidAspect / targetAspect;
  }

  if (hasPic) {
    const float quad[] = {
        -sx, -sy, 0.f, 1.f,
         sx, -sy, 1.f, 1.f,
        -sx,  sy, 0.f, 0.f,
         sx,  sy, 1.f, 0.f,
    };
    glUseProgram(videoProg_);
    glUniformMatrix4fv(uStMat_, 1, GL_FALSE, mat);
    glUniform1i(uColortrans_, colortrans_.load(std::memory_order_relaxed) ? 1 : 0);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, videoOesTex_);
    glUniform1i(uVideoTex_, 0);
    glBindBuffer(GL_ARRAY_BUFFER, vbo_);
    glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_DYNAMIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), nullptr);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float),
                          reinterpret_cast<const void*>(2 * sizeof(float)));
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glDisableVertexAttribArray(0);
    glDisableVertexAttribArray(1);
  }

  // Prepare SBC Link Stats HUD + REC overlay first so any overlapping MSP OSD cells can be hidden.
  NdcRect occluders[2]{};
  int occluderCount = 0;
  const bool drawGsHud = prepareGsHudOverlay(occluders, occluderCount, false);

  // MSP DisplayPort OSD overlay over the fitted picture rectangle.
  drawOsdGridLocked(sx, sy, occluders, occluderCount);

  // SBC two-row Link Stats HUD + top-right REC indicator (composited onto FPV feed & Burn-in DVR).
  if (drawGsHud) {
    drawGsHudSubRect(-1.f, -1.f, 1.f, 1.f, 0.f, 0.f, 1.f, 1.f);
  }
}

void GlRenderer::setBurnDvrWindow(ANativeWindow* win, int width, int height, bool waitForDetach) {
  {
    std::lock_guard<std::mutex> hlk(gsHudMu_);
    const bool nextRec = (win != nullptr && width > 0 && height > 0);
    if (burnDvrRecActive_ != nextRec) {
      burnDvrRecActive_ = nextRec;
      burnDvrStartMs_ = nextRec ? steadyMs() : 0;
      lastBurnSecShown_ = UINT64_MAX;
      ++gsHudVersion_;
    }
  }
  std::unique_lock<std::mutex> lk(burnMu_);
  if (pendingBurnWin_) {
    ANativeWindow_release(pendingBurnWin_);
    pendingBurnWin_ = nullptr;
  }
  if (win) ANativeWindow_acquire(win);
  pendingBurnWin_ = win;
  pendingBurnW_ = width;
  pendingBurnH_ = height;
  burnDirty_ = true;
  if (win == nullptr && waitForDetach) {
    burnCv_.wait_for(lk, std::chrono::milliseconds(150), [&] { return !burnDirty_; });
  }
}

void GlRenderer::releaseBurnDvrSurfaceOnEglThread() {
  {
    std::lock_guard<std::mutex> lk(burnMu_);
    if (pendingBurnWin_) {
      ANativeWindow_release(pendingBurnWin_);
      pendingBurnWin_ = nullptr;
    }
    burnDirty_ = false;
    burnCv_.notify_all();
  }
  if (burnSurf_ != EGL_NO_SURFACE && dpy_ != EGL_NO_DISPLAY) {
    eglMakeCurrent(dpy_, surf_, surf_, ctx_);
    eglDestroySurface(dpy_, burnSurf_);
    burnSurf_ = EGL_NO_SURFACE;
  }
  if (activeBurnWin_) {
    ANativeWindow_release(activeBurnWin_);
    activeBurnWin_ = nullptr;
  }
  burnW_ = burnH_ = 0;
  lastBurnFrameSeq_ = 0;
}

void GlRenderer::syncAndRenderBurnDvr(int64_t ptsNs, bool allowRender) {
  if (dpy_ == EGL_NO_DISPLAY || ctx_ == EGL_NO_CONTEXT) return;

  ANativeWindow* nextWin = nullptr;
  int nextW = 0, nextH = 0;
  bool dirty = false;
  {
    std::lock_guard<std::mutex> lk(burnMu_);
    if (burnDirty_) {
      nextWin = pendingBurnWin_;
      pendingBurnWin_ = nullptr;
      nextW = pendingBurnW_;
      nextH = pendingBurnH_;
      burnDirty_ = false;
      dirty = true;
    }
  }
  if (dirty) {
    if (burnSurf_ != EGL_NO_SURFACE) {
      eglMakeCurrent(dpy_, surf_, surf_, ctx_);
      eglDestroySurface(dpy_, burnSurf_);
      burnSurf_ = EGL_NO_SURFACE;
    }
    if (activeBurnWin_) {
      ANativeWindow_release(activeBurnWin_);
      activeBurnWin_ = nullptr;
    }
    activeBurnWin_ = nextWin;
    burnW_ = nextW;
    burnH_ = nextH;
    lastBurnFrameSeq_ = 0;
    if (activeBurnWin_ && burnW_ > 0 && burnH_ > 0) {
      burnSurf_ = eglCreateWindowSurface(dpy_, cfg_, activeBurnWin_, nullptr);
      if (burnSurf_ == EGL_NO_SURFACE) {
        LOGE("eglCreateWindowSurface for burn DVR failed: 0x%x", eglGetError());
        ANativeWindow_release(activeBurnWin_);
        activeBurnWin_ = nullptr;
      } else {
        LOGI("Burn DVR EGL window surface ready (%dx%d)", burnW_, burnH_);
      }
    }
    burnCv_.notify_all();
  }

  if (!allowRender || burnSurf_ == EGL_NO_SURFACE) return;

  bool hasPic = false;
  uint64_t seq = 0;
  {
    std::lock_guard<std::mutex> lk(videoMu_);
    hasPic = hasPicture_;
    seq = videoFrameSeq_;
  }
  if (!hasPic || seq == 0 || seq == lastBurnFrameSeq_) return;
  lastBurnFrameSeq_ = seq;

  if (!eglMakeCurrent(dpy_, burnSurf_, burnSurf_, ctx_)) return;
  glBindFramebuffer(GL_FRAMEBUFFER, 0);
  drawVideoAndOsd(burnW_, burnH_);
  if (pfnEglPresentationTime_) {
    pfnEglPresentationTime_(dpy_, burnSurf_, ptsNs);
  }
  eglSwapBuffers(dpy_, burnSurf_);
  eglMakeCurrent(dpy_, surf_, surf_, ctx_);
}

bool GlRenderer::renderOsdOnly(GLuint targetTex, int width, int height) {
  ensureFbo(fboVideo_, targetTex);
  glDisable(GL_DEPTH_TEST);
  glDisable(GL_CULL_FACE);
  glViewport(0, 0, width, height);
  glClearColor(0.f, 0.f, 0.f, 0.f);
  glClear(GL_COLOR_BUFFER_BIT);
  NdcRect occluders[2]{};
  int occluderCount = 0;
  const bool drawGsHud = prepareGsHudOverlay(occluders, occluderCount, true);
  drawOsdGridLocked(1.0f, 1.0f, occluders, occluderCount);
  if (drawGsHud) {
    drawGsHudSubRect(-1.f, -1.f, 1.f, 1.f, 0.f, 0.f, 1.f, 1.f);
  }
  glBindFramebuffer(GL_FRAMEBUFFER, 0);
  std::lock_guard<std::mutex> lk(osdMu_);
  return lastOsdVisible_ || drawGsHud;
}

void GlRenderer::syncGsHudLocked(maburplay::DirtyRect& outBarRect, maburplay::DirtyRect& outRecRect,
                                 bool& outRecVisible) {
  outBarRect = {0, 0, 0, 0};
  outRecRect = {0, 0, 0, 0};
  outRecVisible = false;
  if (!gsBar_ || gsHudPixels_.empty() || gsHudTex_ == 0) return;

  maburplay::GsPlayerState ps = gsPlayer_;
  if (burnDvrRecActive_) {
    const uint64_t sec = (steadyMs() - burnDvrStartMs_) / 1000;
    if (sec != lastBurnSecShown_) {
      lastBurnSecShown_ = sec;
      ++gsHudVersion_;
    }
    ps.rec.gs_target = true;
    ps.rec.kind = maburplay::RecState::Kind::kRecording;
    ps.rec.elapsed_s = static_cast<int>(sec);
  } else {
    lastBurnSecShown_ = UINT64_MAX;
  }

  outRecVisible = (ps.rec.gs_target && ps.rec.kind != maburplay::RecState::Kind::kArmed) ||
                  (ps.rec.vtx != maburplay::RecState::Vtx::kNone);

  maburplay::Surface surf{gsHudPixels_.data(), kHudWidth, kHudHeight, kHudWidth};
  std::vector<maburplay::DirtyRect> dirty;
  gsBar_->update(gsSnap_, gsStale_, ps, surf, &dirty);

  for (int i = 0; i < static_cast<int>(maburplay::GsBarField::kCount); ++i) {
    const auto f = static_cast<maburplay::GsBarField>(i);
    if (!gsBar_->debug_field_active(f)) continue;
    const maburplay::DirtyRect b = gsBar_->debug_field_box(f);
    if (f == maburplay::GsBarField::kRec) {
      outRecRect = b;
    } else if (b.w > 0 && b.h > 0) {
      if (outBarRect.w <= 0 || outBarRect.h <= 0) {
        outBarRect = b;
      } else {
        const int x0 = std::min(outBarRect.x, b.x);
        const int y0 = std::min(outBarRect.y, b.y);
        const int x1 = std::max(outBarRect.x + outBarRect.w, b.x + b.w);
        const int y1 = std::max(outBarRect.y + outBarRect.h, b.y + b.h);
        outBarRect = {x0, y0, x1 - x0, y1 - y0};
      }
    }
  }

  glBindTexture(GL_TEXTURE_2D, gsHudTex_);
  glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
  if (!gsHudTexAllocated_ || gsHudFullUpload_) {
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, kHudWidth, kHudHeight, 0, GL_RGBA, GL_UNSIGNED_BYTE,
                 gsHudPixels_.data());
    gsHudTexAllocated_ = true;
    gsHudFullUpload_ = false;
  } else if (!dirty.empty()) {
    glPixelStorei(GL_UNPACK_ROW_LENGTH, kHudWidth);
    for (const auto& r : dirty) {
      const int x0 = std::max(0, r.x);
      const int y0 = std::max(0, r.y);
      const int x1 = std::min(kHudWidth, r.x + r.w);
      const int y1 = std::min(kHudHeight, r.y + r.h);
      if (x1 <= x0 || y1 <= y0) continue;
      glTexSubImage2D(GL_TEXTURE_2D, 0, x0, y0, x1 - x0, y1 - y0, GL_RGBA, GL_UNSIGNED_BYTE,
                      gsHudPixels_.data() + static_cast<size_t>(y0) * kHudWidth + x0);
    }
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
  }
}

void GlRenderer::drawGsHudSubRect(float x0, float y0, float x1, float y1, float u0, float v0,
                                  float u1, float v1) {
  if (!gsHudProg_ || !gsHudTex_) return;
  const float verts[] = {
      x0, y1, u0, v0, x0, y0, u0, v1, x1, y0, u1, v1,
      x0, y1, u0, v0, x1, y0, u1, v1, x1, y1, u1, v0,
  };
  glEnable(GL_BLEND);
  glBlendFuncSeparate(GL_ONE, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
  glUseProgram(gsHudProg_);
  glActiveTexture(GL_TEXTURE0);
  glBindTexture(GL_TEXTURE_2D, gsHudTex_);
  glUniform1i(uGsHudTex_, 0);
  glBindBuffer(GL_ARRAY_BUFFER, osdVbo_);
  glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_DYNAMIC_DRAW);
  glEnableVertexAttribArray(0);
  glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), nullptr);
  glEnableVertexAttribArray(1);
  glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float),
                        reinterpret_cast<const void*>(2 * sizeof(float)));
  glDrawArrays(GL_TRIANGLES, 0, 6);
  glDisableVertexAttribArray(0);
  glDisableVertexAttribArray(1);
  glDisable(GL_BLEND);
}

bool GlRenderer::prepareGsHudOverlay(NdcRect outOccluders[2], int& outCount,
                                     bool trackOsdRenderState) {
  outCount = 0;
  maburplay::DirtyRect barRect{}, recRect{};
  bool recVisible = false;
  bool ready = false;
  {
    std::lock_guard<std::mutex> lk(gsHudMu_);
    const bool onFpv = linkStatsOnFpv_;
    if (trackOsdRenderState) {
      lastLinkStatsOnFpv_ = onFpv;
    }
    if (onFpv) {
      syncGsHudLocked(barRect, recRect, recVisible);
      ready = gsHudTexAllocated_;
    }
    if (trackOsdRenderState) {
      gsHudOsdRenderedVersion_ = gsHudVersion_;
    }
  }
  if (!ready) return false;

  const auto hudRectToNdc = [](const maburplay::DirtyRect& r) {
    NdcRect n{};
    n.x0 = -1.f + 2.f * (static_cast<float>(r.x) / static_cast<float>(kHudWidth));
    n.x1 = -1.f + 2.f * (static_cast<float>(r.x + r.w) / static_cast<float>(kHudWidth));
    n.y1 = 1.f - 2.f * (static_cast<float>(r.y) / static_cast<float>(kHudHeight));
    n.y0 = 1.f - 2.f * (static_cast<float>(r.y + r.h) / static_cast<float>(kHudHeight));
    return n;
  };
  if (barRect.w > 0 && barRect.h > 0) {
    outOccluders[outCount++] = hudRectToNdc(barRect);
  }
  if (recVisible && recRect.w > 0 && recRect.h > 0) {
    outOccluders[outCount++] = hudRectToNdc(recRect);
  }
  return true;
}

void GlRenderer::renderLinkStatsCard(GLuint targetTex, int width, int height) {
  ensureFbo(fboVideo_, targetTex);
  glDisable(GL_DEPTH_TEST);
  glDisable(GL_CULL_FACE);
  glViewport(0, 0, width, height);
  glClearColor(0.f, 0.f, 0.f, 0.f);
  glClear(GL_COLOR_BUFFER_BIT);

  // Dark translucent rounded card background.
  if (statsCardProg_) {
    const float cardVerts[] = {
        -1.f,  1.f, 0.f, 0.f, -1.f, -1.f, 0.f, 1.f, 1.f, -1.f, 1.f, 1.f,
        -1.f,  1.f, 0.f, 0.f,  1.f, -1.f, 1.f, 1.f, 1.f,  1.f, 1.f, 0.f,
    };
    glUseProgram(statsCardProg_);
    glUniform2f(uCardSize_, static_cast<float>(width), static_cast<float>(height));
    glBindBuffer(GL_ARRAY_BUFFER, osdVbo_);
    glBufferData(GL_ARRAY_BUFFER, sizeof(cardVerts), cardVerts, GL_DYNAMIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), nullptr);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float),
                          reinterpret_cast<const void*>(2 * sizeof(float)));
    glDrawArrays(GL_TRIANGLES, 0, 6);
    glDisableVertexAttribArray(0);
    glDisableVertexAttribArray(1);
  }

  maburplay::DirtyRect barRect{}, recRect{};
  bool recVisible = false;
  bool texReady = false;
  {
    std::lock_guard<std::mutex> lk(gsHudMu_);
    syncGsHudLocked(barRect, recRect, recVisible);
    gsHudStatsRenderedVersion_ = gsHudVersion_;
    texReady = gsHudTexAllocated_;
  }

  if (texReady && barRect.w > 0 && barRect.h > 0 && width > 64 && height > 48) {
    const float fw = static_cast<float>(width);
    const float fh = static_cast<float>(height);
    const float bw = static_cast<float>(barRect.w);
    const float bh = static_cast<float>(barRect.h);
    const float fitScale = std::min({(fw - 72.f) / bw, (fh - 46.f) / bh, 1.35f});
    const float dstW = bw * fitScale;
    const float dstH = bh * fitScale;
    const float xPx0 = (fw - dstW) * 0.5f;
    const float yPx0 = (fh - dstH) * 0.5f;
    const float nx0 = (xPx0 / fw) * 2.f - 1.f;
    const float nx1 = ((xPx0 + dstW) / fw) * 2.f - 1.f;
    const float ny1 = 1.f - (yPx0 / fh) * 2.f;
    const float ny0 = 1.f - ((yPx0 + dstH) / fh) * 2.f;
    const float u0 = static_cast<float>(barRect.x) / static_cast<float>(kHudWidth);
    const float v0 = static_cast<float>(barRect.y) / static_cast<float>(kHudHeight);
    const float u1 = static_cast<float>(barRect.x + barRect.w) / static_cast<float>(kHudWidth);
    const float v1 = static_cast<float>(barRect.y + barRect.h) / static_cast<float>(kHudHeight);
    drawGsHudSubRect(nx0, ny0, nx1, ny1, u0, v0, u1, v1);

    if (recVisible && recRect.w > 0 && recRect.h > 0) {
      const float rScale = 1.20f;
      const float rw = static_cast<float>(recRect.w) * rScale;
      const float rh = static_cast<float>(recRect.h) * rScale;
      const float rx1Px = fw - 26.f;
      const float rx0Px = rx1Px - rw;
      const float ry0Px = 14.f;
      const float ry1Px = ry0Px + rh;
      drawGsHudSubRect((rx0Px / fw) * 2.f - 1.f, 1.f - (ry1Px / fh) * 2.f,
                       (rx1Px / fw) * 2.f - 1.f, 1.f - (ry0Px / fh) * 2.f,
                       static_cast<float>(recRect.x) / static_cast<float>(kHudWidth),
                       static_cast<float>(recRect.y) / static_cast<float>(kHudHeight),
                       static_cast<float>(recRect.x + recRect.w) / static_cast<float>(kHudWidth),
                       static_cast<float>(recRect.y + recRect.h) / static_cast<float>(kHudHeight));
    }
  }

  glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

void GlRenderer::drawOsdGridLocked(float sx, float sy, const NdcRect* occluders, int occluderCount) {
  int rows = 0, cols = 0;
  std::vector<uint16_t> cells;
  bool canDrawOsd = false;
  {
    std::lock_guard<std::mutex> lk(osdMu_);
    if (atlasDirty_) {
      glBindTexture(GL_TEXTURE_2D, osdAtlasTex_);
      glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, pendingAtlasW_, pendingAtlasH_, 0, GL_RGBA,
                   GL_UNSIGNED_BYTE, pendingAtlasRgba_.data());
      atlasDirty_ = false;
      atlasLoaded_ = true;
      pendingAtlasRgba_.clear();
    }
    if (atlasLoaded_ && osdRows_ > 0 && osdCols_ > 0) {
      if (steadyMs() - osdLastMs_ < kOsdStaleMs) {
        rows = osdRows_;
        cols = osdCols_;
        cells = osdCells_;
        canDrawOsd = true;
      } else {
        osdRows_ = 0;
        osdCols_ = 0;
        osdCells_.clear();
      }
    }
    osdRenderedVersion_ = osdVersion_;
    lastOsdVisible_ = false;
  }

  if (canDrawOsd && !cells.empty()) {
    const float atlasW = static_cast<float>(kAtlasCols * kGlyphW);
    const float atlasH = static_cast<float>(kAtlasCols * kGlyphH);
    std::vector<float> verts;
    verts.reserve(static_cast<size_t>(rows) * cols * 24);
    for (int r = 0; r < rows; ++r) {
      const float y0 = sy - (2.f * sy * static_cast<float>(r) / static_cast<float>(rows));
      const float y1 = sy - (2.f * sy * static_cast<float>(r + 1) / static_cast<float>(rows));
      for (int c = 0; c < cols; ++c) {
        const uint16_t cell = cells[static_cast<size_t>(r) * cols + c];
        const uint8_t ch = cell & 0xff;
        if (ch == 0 || ch == 0x20) continue;
        const float x0 = -sx + (2.f * sx * static_cast<float>(c) / static_cast<float>(cols));
        const float x1 = -sx + (2.f * sx * static_cast<float>(c + 1) / static_cast<float>(cols));
        bool occluded = false;
        for (int oi = 0; oi < occluderCount; ++oi) {
          const NdcRect& occ = occluders[oi];
          // Cell y0 is top, y1 is bottom (y1 < y0); occ.y0 is bottom, occ.y1 is top.
          if (x0 < occ.x1 && x1 > occ.x0 && y1 < occ.y1 && y0 > occ.y0) {
            occluded = true;
            break;
          }
        }
        if (occluded) continue;
        const int gx = cell % kAtlasCols;
        const int gy = cell / kAtlasCols;
        const float u0 = (gx * kGlyphW) / atlasW;
        const float u1 = ((gx + 1) * kGlyphW) / atlasW;
        const float v0 = (gy * kGlyphH) / atlasH;
        const float v1 = ((gy + 1) * kGlyphH) / atlasH;

        const float tri[24] = {
            x0, y0, u0, v0, x0, y1, u0, v1, x1, y1, u1, v1,
            x0, y0, u0, v0, x1, y1, u1, v1, x1, y0, u1, v0,
        };
        verts.insert(verts.end(), tri, tri + 24);
      }
    }
    if (!verts.empty()) {
      glEnable(GL_BLEND);
      glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
      glUseProgram(osdProg_);
      glActiveTexture(GL_TEXTURE0);
      glBindTexture(GL_TEXTURE_2D, osdAtlasTex_);
      glUniform1i(uOsdTex_, 0);
      glBindBuffer(GL_ARRAY_BUFFER, osdVbo_);
      glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(verts.size() * sizeof(float)),
                   verts.data(), GL_DYNAMIC_DRAW);
      glEnableVertexAttribArray(0);
      glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), nullptr);
      glEnableVertexAttribArray(1);
      glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float),
                            reinterpret_cast<const void*>(2 * sizeof(float)));
      glDrawArrays(GL_TRIANGLES, 0, static_cast<GLsizei>(verts.size() / 4));
      glDisableVertexAttribArray(0);
      glDisableVertexAttribArray(1);
      glDisable(GL_BLEND);
      std::lock_guard<std::mutex> lk(osdMu_);
      lastOsdVisible_ = true;
    }
  }
}

void GlRenderer::pushRect(std::vector<LineVert>& tris, const Pose& pose, float cx, float cy, float cz,
                          float w, float h, float r, float g, float b, float a) {
  const float hw = w * 0.5f, hh = h * 0.5f;
  const Vec3 p0 = pose.pos + rotateVec(pose.rot, {cx - hw, cy - hh, cz});
  const Vec3 p1 = pose.pos + rotateVec(pose.rot, {cx + hw, cy - hh, cz});
  const Vec3 p2 = pose.pos + rotateVec(pose.rot, {cx + hw, cy + hh, cz});
  const Vec3 p3 = pose.pos + rotateVec(pose.rot, {cx - hw, cy + hh, cz});
  tris.push_back({p0.x, p0.y, p0.z, r, g, b, a});
  tris.push_back({p1.x, p1.y, p1.z, r, g, b, a});
  tris.push_back({p2.x, p2.y, p2.z, r, g, b, a});
  tris.push_back({p0.x, p0.y, p0.z, r, g, b, a});
  tris.push_back({p2.x, p2.y, p2.z, r, g, b, a});
  tris.push_back({p3.x, p3.y, p3.z, r, g, b, a});
}

void GlRenderer::pushLineSegment(std::vector<LineVert>& lines, Vec3 a, Vec3 b, float r, float g,
                                 float bl, float al) {
  lines.push_back({a.x, a.y, a.z, r, g, bl, al});
  lines.push_back({b.x, b.y, b.z, r, g, bl, al});
}

void GlRenderer::pushDot(std::vector<LineVert>& tris, Vec3 center, const Pose& faceTo, float radius,
                         float r, float g, float b, float a) {
  const Pose p{center, faceTo.rot};
  pushRect(tris, p, 0.f, 0.f, 0.f, radius * 2.f, radius * 2.f, r, g, b, a);
}

void GlRenderer::pushDisc(std::vector<LineVert>& tris, Vec3 center, const Pose& faceTo,
                          float radius, float r, float g, float b, float a, int segments) {
  constexpr float kTwoPi = 6.2831853f;
  for (int i = 0; i < segments; ++i) {
    const float a0 = kTwoPi * static_cast<float>(i) / static_cast<float>(segments);
    const float a1 = kTwoPi * static_cast<float>(i + 1) / static_cast<float>(segments);
    const Vec3 p1 = center + rotateVec(faceTo.rot, {std::cos(a0) * radius, std::sin(a0) * radius, 0.f});
    const Vec3 p2 = center + rotateVec(faceTo.rot, {std::cos(a1) * radius, std::sin(a1) * radius, 0.f});
    tris.push_back({center.x, center.y, center.z, r, g, b, a});
    tris.push_back({p1.x, p1.y, p1.z, r, g, b, a});
    tris.push_back({p2.x, p2.y, p2.z, r, g, b, a});
  }
}

void GlRenderer::pushQuarterDisc(std::vector<LineVert>& tris, Vec3 center, const Pose& faceTo,
                                 float radius, float startAngleRad, float r, float g, float b,
                                 float a, int segments) {
  constexpr float kHalfPi = 1.57079633f;
  for (int i = 0; i < segments; ++i) {
    const float a0 = startAngleRad + kHalfPi * static_cast<float>(i) / static_cast<float>(segments);
    const float a1 =
        startAngleRad + kHalfPi * static_cast<float>(i + 1) / static_cast<float>(segments);
    const Vec3 p1 =
        center + rotateVec(faceTo.rot, {std::cos(a0) * radius, std::sin(a0) * radius, 0.f});
    const Vec3 p2 =
        center + rotateVec(faceTo.rot, {std::cos(a1) * radius, std::sin(a1) * radius, 0.f});
    tris.push_back({center.x, center.y, center.z, r, g, b, a});
    tris.push_back({p1.x, p1.y, p1.z, r, g, b, a});
    tris.push_back({p2.x, p2.y, p2.z, r, g, b, a});
  }
}

void GlRenderer::pushRing(std::vector<LineVert>& tris, Vec3 center, const Pose& faceTo,
                          float innerRadius, float outerRadius, float r, float g, float b, float a,
                          int segments) {
  constexpr float kTwoPi = 6.2831853f;
  for (int i = 0; i < segments; ++i) {
    const float a0 = kTwoPi * static_cast<float>(i) / static_cast<float>(segments);
    const float a1 = kTwoPi * static_cast<float>(i + 1) / static_cast<float>(segments);
    const float c0 = std::cos(a0), s0 = std::sin(a0);
    const float c1 = std::cos(a1), s1 = std::sin(a1);
    const Vec3 i0 = center + rotateVec(faceTo.rot, {c0 * innerRadius, s0 * innerRadius, 0.f});
    const Vec3 o0 = center + rotateVec(faceTo.rot, {c0 * outerRadius, s0 * outerRadius, 0.f});
    const Vec3 i1 = center + rotateVec(faceTo.rot, {c1 * innerRadius, s1 * innerRadius, 0.f});
    const Vec3 o1 = center + rotateVec(faceTo.rot, {c1 * outerRadius, s1 * outerRadius, 0.f});
    tris.push_back({i0.x, i0.y, i0.z, r, g, b, a});
    tris.push_back({o0.x, o0.y, o0.z, r, g, b, a});
    tris.push_back({o1.x, o1.y, o1.z, r, g, b, a});
    tris.push_back({i0.x, i0.y, i0.z, r, g, b, a});
    tris.push_back({o1.x, o1.y, o1.z, r, g, b, a});
    tris.push_back({i1.x, i1.y, i1.z, r, g, b, a});
  }
}

void GlRenderer::pushPill(std::vector<LineVert>& tris, const Pose& pose, float cx, float cy, float cz,
                          float w, float h, float r, float g, float b, float a) {
  const float radius = h * 0.5f;
  const float rectW = std::max(0.f, w - h);
  if (rectW > 1e-4f) {
    pushRect(tris, pose, cx, cy, cz, rectW, h, r, g, b, a);
  }
  const Vec3 cL = pose.pos + rotateVec(pose.rot, {cx - rectW * 0.5f, cy, cz});
  const Vec3 cR = pose.pos + rotateVec(pose.rot, {cx + rectW * 0.5f, cy, cz});
  pushDisc(tris, cL, pose, radius, r, g, b, a, 12);
  pushDisc(tris, cR, pose, radius, r, g, b, a, 12);
}

void GlRenderer::pushRayRibbon(std::vector<LineVert>& tris, const RayVisual& rv, Vec3 eyePos) {
  const Vec3 p0 = rv.visualStart;
  Vec3 aim = normalize(rv.aimDir);
  if (length(aim) < 0.1f) aim = normalize(rv.end - p0);
  if (length(aim) < 0.1f) return;

  const Vec3 p2 = rv.hit ? rv.end : (p0 + aim * 0.95f);
  const float totalLen = length(p2 - p0);
  if (totalLen < 0.01f) return;

  const Vec3 p1 = p0 + aim * (rv.hit ? std::min(totalLen * 0.45f, 0.45f) : (totalLen * 0.5f));
  const float baseR = rv.pressed ? 0.78f : 0.94f;
  const float baseG = rv.pressed ? 0.76f : 0.96f;
  const float baseB = 1.00f;
  const float peakA = rv.hit ? (rv.pressed ? 0.95f : 0.78f) : 0.58f;

  constexpr int kSegs = 12;
  Vec3 prevL{}, prevR{};
  float prevA = 0.f;
  for (int s = 0; s <= kSegs; ++s) {
    const float t = static_cast<float>(s) / static_cast<float>(kSegs);
    const float u = 1.f - t;
    const Vec3 pt = p0 * (u * u) + p1 * (2.f * u * t) + p2 * (t * t);
    Vec3 tan = (p1 - p0) * (2.f * u) + (p2 - p1) * (2.f * t);
    tan = normalize(tan);
    if (length(tan) < 1e-4f) tan = aim;
    const Vec3 toEye = normalize(eyePos - pt);
    Vec3 side = normalize(cross(tan, toEye));
    if (length(side) < 1e-4f) side = {1.f, 0.f, 0.f};

    const float fadeIn = std::clamp(t / 0.18f, 0.f, 1.f);
    const float fadeOut = rv.hit ? 1.f : std::clamp((1.f - t) / 0.65f, 0.f, 1.f);
    const float alpha = peakA * fadeIn * fadeOut;
    const float halfW =
        rv.hit ? (0.0018f + 0.0006f * std::sin(t * 3.14159265f)) : (0.0016f * (1.f - 0.55f * t));
    const Vec3 curL = pt - side * halfW;
    const Vec3 curR = pt + side * halfW;
    if (s > 0) {
      tris.push_back({prevL.x, prevL.y, prevL.z, baseR, baseG, baseB, prevA});
      tris.push_back({prevR.x, prevR.y, prevR.z, baseR, baseG, baseB, prevA});
      tris.push_back({curR.x, curR.y, curR.z, baseR, baseG, baseB, alpha});
      tris.push_back({prevL.x, prevL.y, prevL.z, baseR, baseG, baseB, prevA});
      tris.push_back({curR.x, curR.y, curR.z, baseR, baseG, baseB, alpha});
      tris.push_back({curL.x, curL.y, curL.z, baseR, baseG, baseB, alpha});
    }
    prevL = curL;
    prevR = curR;
    prevA = alpha;
  }
}

void GlRenderer::renderProjectionEye(GLuint targetTex, int width, int height, const Mat4& viewProj,
                                     Vec3 eyePos, const SpatialState& spatial,
                                     const std::array<HandInput, 2>& hands, uint64_t nowMs) {
  (void)nowMs;
  ensureEyeFbo(targetTex, width, height);
  uploadPendingHandMeshes();
  glViewport(0, 0, width, height);
  glDisable(GL_DEPTH_TEST);
  glDisable(GL_CULL_FACE);

  const bool goggles = spatial.fpvGogglesMode();
  // Always clear transparent so passthrough shows behind panels in MR and controller rays composite
  // over quads in goggles mode (opaque environment blend mode gives pure black surround for free).
  glClearColor(0.f, 0.f, 0.f, 0.f);
  glDepthMask(GL_TRUE);
  glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

  // 1. Render 3D translucent Fresnel Quest hand meshes first with 2-pass depth prepass.
  if (!goggles && handProg_ != 0) {
    static_assert(sizeof(Mat4) == 16 * sizeof(float));
    glUseProgram(handProg_);
    glUniformMatrix4fv(uHandViewProj_, 1, GL_FALSE, viewProj.m);
    glUniform3f(uHandEyePos_, eyePos.x, eyePos.y, eyePos.z);

    for (int i = 0; i < 2; ++i) {
      const auto& h = hands[i];
      const auto& mesh = handMeshes_[i];
      if (!h.tracked || !mesh.valid) continue;

      std::array<Mat4, 26> skinMats{};
      const float s = std::clamp(h.handScale, 0.5f, 2.0f);
      const uint32_t jCount = std::min<uint32_t>(mesh.jointCount, 26);
      for (uint32_t j = 0; j < jCount; ++j) {
        skinMats[j] = mat4FromPose(h.jointPoses[j], {s, s, s}) * mesh.invBindMats[j];
      }
      glUniformMatrix4fv(uHandJoints_, 26, GL_FALSE, skinMats[0].m);

      const Vec3 wristPos = h.joints[XR_HAND_JOINT_WRIST_EXT];
      Vec3 wristFwd = normalize(h.joints[XR_HAND_JOINT_PALM_EXT] - wristPos);
      if (length(wristFwd) < 0.1f) wristFwd = {0.f, 0.f, -1.f};
      glUniform3f(uHandIndexTip_, h.indexTip.x, h.indexTip.y, h.indexTip.z);
      glUniform3f(uHandThumbTip_, h.thumbTip.x, h.thumbTip.y, h.thumbTip.z);
      glUniform3f(uHandWristPos_, wristPos.x, wristPos.y, wristPos.z);
      glUniform3f(uHandWristFwd_, wristFwd.x, wristFwd.y, wristFwd.z);
      glUniform1f(uHandPinch_, h.pinch ? 1.0f : h.pinchStrength);

      glBindBuffer(GL_ARRAY_BUFFER, mesh.vbo);
      glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, mesh.ibo);
      glEnableVertexAttribArray(0);
      glEnableVertexAttribArray(1);
      glEnableVertexAttribArray(2);
      glEnableVertexAttribArray(3);
      glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(HandVertex),
                            reinterpret_cast<const void*>(offsetof(HandVertex, px)));
      glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, sizeof(HandVertex),
                            reinterpret_cast<const void*>(offsetof(HandVertex, nx)));
      glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, sizeof(HandVertex),
                            reinterpret_cast<const void*>(offsetof(HandVertex, j0)));
      glVertexAttribPointer(3, 4, GL_FLOAT, GL_FALSE, sizeof(HandVertex),
                            reinterpret_cast<const void*>(offsetof(HandVertex, w0)));

      // Depth prepass prevents back-facing / occluded finger geometry from double-blending.
      glEnable(GL_DEPTH_TEST);
      glDepthFunc(GL_LEQUAL);
      glDepthMask(GL_TRUE);
      glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
      glDisable(GL_BLEND);
      glDrawElements(GL_TRIANGLES, mesh.indexCount, GL_UNSIGNED_SHORT, nullptr);

      // Forward translucent Fresnel pass.
      glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
      glDepthMask(GL_FALSE);
      glDepthFunc(GL_LEQUAL);
      glEnable(GL_BLEND);
      glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
      glDrawElements(GL_TRIANGLES, mesh.indexCount, GL_UNSIGNED_SHORT, nullptr);
    }
    glDepthMask(GL_TRUE);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_BLEND);
    glDisableVertexAttribArray(0);
    glDisableVertexAttribArray(1);
    glDisableVertexAttribArray(2);
    glDisableVertexAttribArray(3);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
  }

  std::vector<LineVert> tris;
  std::vector<LineVert> lines;

  auto drawCursor = [&](const RayVisual& rv, const Pose& fallbackPose) {
    if (!rv.hit) return;
    const Pose planePose =
        rv.hasSurfacePose ? rv.surfacePose : Pose{rv.end, billboardTowards(rv.end, eyePos)};
    const Vec3 c = rv.hasSurfacePose
                       ? (rv.end + rotateVec(planePose.rot, {0.f, 0.f, 0.003f}))
                       : rv.end;
    const Pose facePose{c, rv.hasSurfacePose ? planePose.rot : fallbackPose.rot};
    const float scale = std::clamp(length(c - eyePos), 0.55f, 3.0f);
    const float ps = std::clamp(rv.pinchStrength, 0.f, 1.f);
    const float outerR = (rv.pressed ? 0.0068f : (0.0125f - 0.0070f * ps)) * scale;
    const float innerR = std::max(0.0030f * scale, outerR - 0.0020f * scale);
    // Subtle dark outer halo guarantees cursor visibility on both light and dark UI controls.
    pushRing(tris, c, facePose, outerR, outerR + 0.0020f * scale, 0.03f, 0.04f, 0.07f, 0.48f, 24);
    const float ringR = rv.pressed ? 0.72f : (0.94f - 0.20f * ps);
    const float ringG = rv.pressed ? 0.68f : (0.96f - 0.28f * ps);
    const float ringB = 1.00f;
    pushRing(tris, c, facePose, innerR, outerR, ringR, ringG, ringB, rv.pressed ? 0.98f : 0.92f, 24);
    const float dotR = (rv.pressed ? 0.0044f : (0.0024f + 0.0018f * ps)) * scale;
    pushDisc(tris, c, facePose, dotR, 0.98f, 0.98f, 1.0f, rv.pressed ? 0.98f : 0.90f, 16);
  };

  if (!goggles) {
    // Physical 3D bezel frame around the handheld Settings tablet.
    {
      const Pose sp = spatial.activePose(WindowId::Settings);
      const float sw = spatial.activeWidthM(WindowId::Settings);
      const float sh = spatial.activeHeightM(WindowId::Settings);
      constexpr float kBezel = 0.015f;
      const bool bzGrab = spatial.tabletBezelGrabbed();
      const bool bzHover = spatial.tabletBezelHovered();

      const float br = bzGrab ? 0.18f : bzHover ? 0.13f : 0.08f;
      const float bg = bzGrab ? 0.20f : bzHover ? 0.16f : 0.10f;
      const float bb = bzGrab ? 0.34f : bzHover ? 0.23f : 0.15f;
      const float ba = bzGrab ? 0.96f : bzHover ? 0.94f : 0.90f;

      // Dark anodized bezel body & seamless 90-degree rounded corners (zero alpha overlap).
      pushRect(tris, sp, 0.f, sh * 0.5f + kBezel * 0.5f, -0.002f, sw, kBezel, br, bg, bb, ba);
      pushRect(tris, sp, 0.f, -(sh * 0.5f + kBezel * 0.5f), -0.002f, sw, kBezel, br, bg, bb, ba);
      pushRect(tris, sp, -(sw * 0.5f + kBezel * 0.5f), 0.f, -0.002f, kBezel, sh, br, bg, bb, ba);
      pushRect(tris, sp, sw * 0.5f + kBezel * 0.5f, 0.f, -0.002f, kBezel, sh, br, bg, bb, ba);
      constexpr float kPi = 3.14159265f;
      const struct {
        float sx;
        float sy;
        float startRad;
      } kCorners[4] = {
          {1.f, 1.f, 0.f},
          {-1.f, 1.f, kPi * 0.5f},
          {-1.f, -1.f, kPi},
          {1.f, -1.f, kPi * 1.5f},
      };
      for (const auto& c : kCorners) {
        const Vec3 cornerPos =
            sp.pos + rotateVec(sp.rot, {c.sx * sw * 0.5f, c.sy * sh * 0.5f, -0.002f});
        pushQuarterDisc(tris, cornerPos, sp, kBezel, c.startRad, br, bg, bb, ba, 8);
      }

      // Crisp outer rim highlight + integrated bottom grip pill.
      const float rr = bzGrab ? 0.72f : bzHover ? 0.90f : 0.42f;
      const float rg = bzGrab ? 0.68f : bzHover ? 0.94f : 0.48f;
      const float rb = bzGrab ? 1.00f : bzHover ? 1.00f : 0.58f;
      const float ra = bzGrab ? 0.98f : bzHover ? 0.90f : 0.55f;
      constexpr float kRim = 0.0026f;
      const float outW = sw + kBezel * 2.f;
      const float outH = sh + kBezel * 2.f;
      pushRect(tris, sp, 0.f, outH * 0.5f - kRim * 0.5f, -0.001f, outW - kBezel, kRim, rr, rg, rb, ra);
      pushRect(tris, sp, 0.f, -(outH * 0.5f - kRim * 0.5f), -0.001f, outW - kBezel, kRim, rr, rg, rb, ra);
      pushRect(tris, sp, -(outW * 0.5f - kRim * 0.5f), 0.f, -0.001f, kRim, outH - kBezel, rr, rg, rb, ra);
      pushRect(tris, sp, outW * 0.5f - kRim * 0.5f, 0.f, -0.001f, kRim, outH - kBezel, rr, rg, rb, ra);
      pushPill(tris, sp, 0.f, -(sh * 0.5f + kBezel * 0.5f), 0.0005f, sw * 0.42f, 0.006f, rr, rg, rb,
               bzGrab ? 0.98f : bzHover ? 0.95f : 0.72f);
    }

    // Quest-Home-style rounded pill grab bar below Video window.
    {
      const Pose wp = spatial.activePose(WindowId::Video);
      const float ww = spatial.activeWidthM(WindowId::Video);
      const float wh = spatial.activeHeightM(WindowId::Video);
      const bool active = spatial.activeGrabWindow() == WindowId::Video;
      const bool hovered = spatial.hoveredGrabWindow() == WindowId::Video;
      const float baseW = std::min(ww * 0.48f, 0.48f);
      const float barW = baseW + ((active || hovered) ? 0.04f : 0.f);
      const float barH = (active || hovered) ? 0.020f : 0.016f;
      const float barY = -(wh * 0.5f + 0.045f + 0.014f);
      const float r = active ? 0.72f : hovered ? 0.96f : 0.92f;
      const float g = active ? 0.68f : hovered ? 0.98f : 0.94f;
      const float b = active ? 1.00f : hovered ? 1.00f : 0.98f;
      const float a = active ? 0.98f : hovered ? 0.90f : 0.62f;
      pushPill(tris, wp, 0.f, barY, 0.002f, barW, barH, r, g, b, a);
    }

    // Video screen bottom-left & bottom-right rounded corner resize handles.
    const Pose vp = spatial.activePose(WindowId::Video);
    const float vw = spatial.activeWidthM(WindowId::Video);
    const float vh = spatial.activeHeightM(WindowId::Video);
    const bool rzActive = spatial.activeResizeWindow() == WindowId::Video;
    const bool rzHover = spatial.resizeHoveredWindow() == WindowId::Video;
    const float cr = rzActive || rzHover ? 0.72f : 0.92f;
    const float cg = rzActive || rzHover ? 0.68f : 0.94f;
    const float cb = rzActive || rzHover ? 1.00f : 0.98f;
    const float ca = rzActive ? 0.98f : rzHover ? 0.90f : 0.60f;
    for (float sxSign : {-1.f, 1.f}) {
      const float bx = sxSign * (vw * 0.5f + 0.015f);
      const float vx = sxSign * (vw * 0.5f + 0.030f);
      const float by = -vh * 0.5f - 0.015f;
      const float vy = -vh * 0.5f + 0.005f;
      pushRect(tris, vp, bx, by, 0.002f, 0.044f, 0.014f, cr, cg, cb, ca);
      pushRect(tris, vp, vx, vy, 0.002f, 0.014f, 0.044f, cr, cg, cb, ca);
      const Vec3 cH = vp.pos + rotateVec(vp.rot, {bx - sxSign * 0.022f, by, 0.002f});
      const Vec3 cC = vp.pos + rotateVec(vp.rot, {vx, by, 0.002f});
      const Vec3 cV = vp.pos + rotateVec(vp.rot, {vx, vy + 0.022f, 0.002f});
      pushDisc(tris, cH, vp, 0.007f, cr, cg, cb, ca, 10);
      pushDisc(tris, cC, vp, 0.007f, cr, cg, cb, ca, 10);
      pushDisc(tris, cV, vp, 0.007f, cr, cg, cb, ca, 10);
    }

    // Floating Link Stats screen pill grab bar & corner resize handles.
    if (spatial.isWindowVisible(WindowId::Stats)) {
      const Pose stp = spatial.activePose(WindowId::Stats);
      const float stw = spatial.activeWidthM(WindowId::Stats);
      const float sth = spatial.activeHeightM(WindowId::Stats);
      const bool sActive = spatial.activeGrabWindow() == WindowId::Stats;
      const bool sHover = spatial.hoveredGrabWindow() == WindowId::Stats;
      const float sBaseW = std::min(stw * 0.40f, 0.36f);
      const float sBarW = sBaseW + ((sActive || sHover) ? 0.03f : 0.f);
      const float sBarH = (sActive || sHover) ? 0.018f : 0.014f;
      const float sBarY = -(sth * 0.5f + 0.044f);
      const float sr = sActive ? 0.72f : sHover ? 0.96f : 0.92f;
      const float sg = sActive ? 0.68f : sHover ? 0.98f : 0.94f;
      const float sb = sActive ? 1.00f : sHover ? 1.00f : 0.98f;
      const float sa = sActive ? 0.98f : sHover ? 0.90f : 0.62f;
      pushPill(tris, stp, 0.f, sBarY, 0.002f, sBarW, sBarH, sr, sg, sb, sa);

      const bool sRzAct = spatial.activeResizeWindow() == WindowId::Stats;
      const bool sRzHov = spatial.resizeHoveredWindow() == WindowId::Stats;
      const float scr = sRzAct || sRzHov ? 0.72f : 0.92f;
      const float scg = sRzAct || sRzHov ? 0.68f : 0.94f;
      const float scb = sRzAct || sRzHov ? 1.00f : 0.98f;
      const float sca = sRzAct ? 0.98f : sRzHov ? 0.90f : 0.52f;
      for (float sxSign : {-1.f, 1.f}) {
        const float bx = sxSign * (stw * 0.5f + 0.012f);
        const float vx = sxSign * (stw * 0.5f + 0.024f);
        const float by = -sth * 0.5f - 0.012f;
        const float vy = -sth * 0.5f + 0.004f;
        pushRect(tris, stp, bx, by, 0.002f, 0.036f, 0.011f, scr, scg, scb, sca);
        pushRect(tris, stp, vx, vy, 0.002f, 0.011f, 0.036f, scr, scg, scb, sca);
      }
    }

    // Fallback joint discs (only if hand mesh unavailable) + poke indicator + curved Bezier rays.
    for (int i = 0; i < 2; ++i) {
      const auto& h = hands[i];
      if (h.tracked && !handMeshes_[i].valid) {
        const Pose face{h.indexTip, billboardTowards(h.indexTip, eyePos)};
        for (int j = 0; j < 26; ++j) {
          const bool isTip = (j == 10 || j == 5);
          pushDisc(tris, h.joints[j], face, isTip ? 0.006f : 0.0035f,
                   isTip ? 0.72f : 0.88f, isTip ? 0.68f : 0.90f, isTip ? 1.0f : 0.96f,
                   isTip ? 0.85f : 0.42f, 12);
        }
      }
      const auto& pf = spatial.pokeFeedback()[i];
      if (pf.active) {
        const Pose sp = spatial.activePose(WindowId::Settings);
        const float sw = spatial.activeWidthM(WindowId::Settings);
        const float sh = spatial.activeHeightM(WindowId::Settings);
        const float lx = (pf.u - 0.5f) * sw;
        const float ly = (0.5f - pf.v) * sh;
        const Vec3 pc = sp.pos + rotateVec(sp.rot, {lx, ly, 0.003f});
        const float proxT =
            1.f - std::clamp((pf.distM - 0.012f) / (0.10f - 0.012f), 0.f, 1.f);
        const float outerR = pf.touching ? 0.0072f : (0.0095f - 0.0050f * proxT);
        const float ringA = pf.touching ? 0.92f : (0.18f + 0.54f * proxT);
        pushRing(tris, pc, sp, outerR, outerR + 0.0014f, 0.03f, 0.04f, 0.07f, ringA * 0.48f, 24);
        pushRing(tris, pc, sp, std::max(0.0025f, outerR - 0.0016f), outerR,
                 pf.touching ? 0.72f : 0.94f, pf.touching ? 0.68f : 0.96f, 1.0f, ringA, 24);
        if (pf.touching) {
          pushDisc(tris, pc, sp, 0.0042f, 0.98f, 0.98f, 1.0f, 0.96f);
        }
      }
      const auto& hr = spatial.handRays()[i];
      if (hr.active) {
        pushRayRibbon(tris, hr, eyePos);
        drawCursor(hr, vp);
      }
    }
  }

  // Controller aim rays (in Passthrough: world space; in FPV Goggles: view space).
  const Pose facePose = spatial.activePose(WindowId::Settings);
  for (int i = 0; i < 2; ++i) {
    const auto& cr = spatial.controllerRays()[i];
    if (!cr.active) continue;
    pushRayRibbon(tris, cr, eyePos);
    drawCursor(cr, facePose);
  }

  if (!tris.empty() || !lines.empty()) {
    glEnable(GL_BLEND);
    glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glUseProgram(lineProg_);
    glUniformMatrix4fv(uLineMvp_, 1, GL_FALSE, viewProj.m);
    glBindBuffer(GL_ARRAY_BUFFER, lineVbo_);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    if (!tris.empty()) {
      glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(tris.size() * sizeof(LineVert)),
                   tris.data(), GL_DYNAMIC_DRAW);
      glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(LineVert), nullptr);
      glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, sizeof(LineVert),
                            reinterpret_cast<const void*>(3 * sizeof(float)));
      glDrawArrays(GL_TRIANGLES, 0, static_cast<GLsizei>(tris.size()));
    }
    if (!lines.empty()) {
      glLineWidth(2.5f);
      glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(lines.size() * sizeof(LineVert)),
                   lines.data(), GL_DYNAMIC_DRAW);
      glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(LineVert), nullptr);
      glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, sizeof(LineVert),
                            reinterpret_cast<const void*>(3 * sizeof(float)));
      glDrawArrays(GL_LINES, 0, static_cast<GLsizei>(lines.size()));
    }
    glDisableVertexAttribArray(0);
    glDisableVertexAttribArray(1);
    glDisable(GL_BLEND);
  }

  glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

}  // namespace maburquest

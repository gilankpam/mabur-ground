#pragma once

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <android/native_window.h>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#ifndef EGL_RECORDABLE_ANDROID
#define EGL_RECORDABLE_ANDROID 0x3142
#endif

#include "gs_compact.h"
#include "gs_font.h"
#include "gs_layer.h"
#include "gs_snapshot.h"
#include "math_3d.h"
#include "spatial_state.h"

namespace maburquest {

struct HandVertex {
  float px, py, pz;
  float nx, ny, nz;
  float j0, j1, j2, j3;
  float w0, w1, w2, w3;
};

struct HandMeshData {
  std::vector<HandVertex> vertices;
  std::vector<uint16_t> indices;
  std::array<Mat4, 26> invBindMats{};
  uint32_t jointCount = 0;
  bool valid = false;
};

class GlRenderer {
 public:
  GlRenderer() = default;
  ~GlRenderer();

  bool initEgl();
  void shutdownEgl();

  bool initPrograms();
  void destroyPrograms();

  EGLDisplay display() const { return dpy_; }
  EGLContext context() const { return ctx_; }
  EGLConfig config() const { return cfg_; }
  GLuint videoOesTexture() const { return videoOesTex_; }

  void setColortrans(bool enabled) { colortrans_.store(enabled, std::memory_order_relaxed); }
  void setVideoSize(int videoW, int videoH);
  void setVideoFrameInfo(bool hasPicture, int videoW, int videoH, const float stMat[16]);
  void resetVideo();

  void updateOsdGrid(int rows, int cols, const uint16_t* cells, uint64_t nowMs);
  void clearOsd();
  void setOsdAtlasRgba(int width, int height, const uint8_t* rgba, size_t len);
  void setHandMesh(int handIdx, const HandMeshData& mesh);

  bool loadGsFont(const std::string& path);
  void setLinkStatsOnFpv(bool enabled);
  void setLinkStatsFloating(bool enabled);
  void updateLinkStats(const maburplay::GsSnapshot& snap, bool stale,
                       const maburplay::GsPlayerState& ps);
  void resetLinkStats();
  bool hasStatsCardChanged();
  void renderLinkStatsCard(GLuint targetTex, int width, int height);

  void renderVideoQuad(GLuint targetTex, int width, int height);
  bool hasOsdChangedOrExpired();
  bool renderOsdOnly(GLuint targetTex, int width, int height);
  void setBurnDvrWindow(ANativeWindow* win, int width, int height, bool waitForDetach);
  void syncAndRenderBurnDvr(int64_t ptsNs, bool allowRender);
  void releaseBurnDvrSurfaceOnEglThread();
  void renderProjectionEye(GLuint targetTex, int width, int height, const Mat4& viewProj,
                           Vec3 eyePos, const SpatialState& spatial,
                           const std::array<HandInput, 2>& hands, uint64_t nowMs);

 private:
  struct HandGpuMesh {
    GLuint vbo = 0;
    GLuint ibo = 0;
    GLsizei indexCount = 0;
    std::array<Mat4, 26> invBindMats{};
    uint32_t jointCount = 0;
    bool valid = false;
  };
  struct LineVert {
    float x, y, z;
    float r, g, b, a;
  };
  struct QuadVert {
    float x, y, z;
    float u, v;
  };
  struct NdcRect {
    float x0 = 0.f;  // left
    float y0 = 0.f;  // bottom
    float x1 = 0.f;  // right
    float y1 = 0.f;  // top
  };

  GLuint compileShader(GLenum type, const char* src);
  GLuint linkProgram(const char* vs, const char* fs);
  void ensureFbo(GLuint& fbo, GLuint tex);
  void ensureEyeFbo(GLuint tex, int width, int height);
  void uploadPendingHandMeshes();
  void pushRect(std::vector<LineVert>& tris, const Pose& pose, float cx, float cy, float cz,
                float w, float h, float r, float g, float b, float a);
  void pushLineSegment(std::vector<LineVert>& lines, Vec3 a, Vec3 b, float r, float g, float bl,
                       float al);
  void pushDot(std::vector<LineVert>& tris, Vec3 center, const Pose& faceTo, float radius, float r,
               float g, float b, float a);
  void pushDisc(std::vector<LineVert>& tris, Vec3 center, const Pose& faceTo, float radius, float r,
                float g, float b, float a, int segments = 16);
  void pushQuarterDisc(std::vector<LineVert>& tris, Vec3 center, const Pose& faceTo, float radius,
                       float startAngleRad, float r, float g, float b, float a, int segments = 8);
  void pushRing(std::vector<LineVert>& tris, Vec3 center, const Pose& faceTo, float innerRadius,
                float outerRadius, float r, float g, float b, float a, int segments = 20);
  void pushPill(std::vector<LineVert>& tris, const Pose& pose, float cx, float cy, float cz,
                float w, float h, float r, float g, float b, float a);
  void pushRayRibbon(std::vector<LineVert>& tris, const RayVisual& rv, Vec3 eyePos);

  EGLDisplay dpy_ = EGL_NO_DISPLAY;
  EGLContext ctx_ = EGL_NO_CONTEXT;
  EGLSurface surf_ = EGL_NO_SURFACE;
  EGLConfig cfg_ = nullptr;

  GLuint videoProg_ = 0;
  GLuint osdProg_ = 0;
  GLuint gsHudProg_ = 0;
  GLuint statsCardProg_ = 0;
  GLuint lineProg_ = 0;
  GLuint handProg_ = 0;
  GLuint videoOesTex_ = 0;
  GLuint osdAtlasTex_ = 0;
  GLuint gsHudTex_ = 0;
  GLuint fboVideo_ = 0;
  GLuint fboEye_ = 0;
  GLuint eyeDepthRbo_ = 0;
  int eyeDepthW_ = 0;
  int eyeDepthH_ = 0;
  GLuint vbo_ = 0;
  GLuint osdVbo_ = 0;
  GLuint lineVbo_ = 0;

  GLint uStMat_ = -1;
  GLint uColortrans_ = -1;
  GLint uVideoTex_ = -1;
  GLint uOsdTex_ = -1;
  GLint uGsHudTex_ = -1;
  GLint uCardSize_ = -1;
  GLint uLineMvp_ = -1;
  GLint uHandViewProj_ = -1;
  GLint uHandJoints_ = -1;
  GLint uHandEyePos_ = -1;
  GLint uHandIndexTip_ = -1;
  GLint uHandThumbTip_ = -1;
  GLint uHandWristPos_ = -1;
  GLint uHandWristFwd_ = -1;
  GLint uHandPinch_ = -1;

  std::mutex handMeshMu_;
  std::array<HandMeshData, 2> pendingHandMeshes_{};
  std::array<bool, 2> handMeshDirty_{false, false};
  std::array<HandGpuMesh, 2> handMeshes_{};

  std::atomic<bool> colortrans_{true};

  std::mutex videoMu_;
  bool hasPicture_ = false;
  uint64_t videoFrameSeq_ = 0;
  int videoW_ = 1280;
  int videoH_ = 720;

  std::mutex burnMu_;
  std::condition_variable burnCv_;
  ANativeWindow* pendingBurnWin_ = nullptr;
  int pendingBurnW_ = 0;
  int pendingBurnH_ = 0;
  bool burnDirty_ = false;
  ANativeWindow* activeBurnWin_ = nullptr;
  EGLSurface burnSurf_ = EGL_NO_SURFACE;
  int burnW_ = 0;
  int burnH_ = 0;
  uint64_t lastBurnFrameSeq_ = 0;
  PFNEGLPRESENTATIONTIMEANDROIDPROC pfnEglPresentationTime_ = nullptr;
  float stMat_[16] = {
      1.f, 0.f, 0.f, 0.f,
      0.f, 1.f, 0.f, 0.f,
      0.f, 0.f, 1.f, 0.f,
      0.f, 0.f, 0.f, 1.f,
  };

  std::mutex osdMu_;
  int osdRows_ = 0;
  int osdCols_ = 0;
  uint64_t osdLastMs_ = 0;
  uint64_t osdVersion_ = 1;
  uint64_t osdRenderedVersion_ = 0;
  bool lastOsdVisible_ = false;
  std::vector<uint16_t> osdCells_;
  std::vector<uint8_t> pendingAtlasRgba_;
  int pendingAtlasW_ = 0;
  int pendingAtlasH_ = 0;
  bool atlasDirty_ = false;
  bool atlasLoaded_ = false;

  std::mutex gsHudMu_;
  std::unique_ptr<maburplay::GsFont> gsFont_;
  std::unique_ptr<maburplay::GsCompactBar> gsBar_;
  std::vector<uint32_t> gsHudPixels_;
  maburplay::GsSnapshot gsSnap_{};
  bool gsStale_ = true;
  maburplay::GsPlayerState gsPlayer_{};
  bool gsHudTexAllocated_ = false;
  bool gsHudFullUpload_ = false;
  uint64_t gsHudVersion_ = 1;
  uint64_t gsHudOsdRenderedVersion_ = 0;
  uint64_t gsHudStatsRenderedVersion_ = 0;
  bool linkStatsOnFpv_ = true;
  bool linkStatsFloating_ = false;
  bool lastLinkStatsOnFpv_ = false;
  bool burnDvrRecActive_ = false;
  uint64_t burnDvrStartMs_ = 0;
  uint64_t lastBurnSecShown_ = UINT64_MAX;

  void drawVideoAndOsd(int width, int height);
  void drawOsdGridLocked(float sx, float sy, const NdcRect* occluders = nullptr,
                         int occluderCount = 0);
  void syncGsHudLocked(maburplay::DirtyRect& outBarRect, maburplay::DirtyRect& outRecRect,
                       bool& outRecVisible);
  void drawGsHudSubRect(float x0, float y0, float x1, float y1, float u0, float v0, float u1,
                        float v1);
  bool prepareGsHudOverlay(NdcRect outOccluders[2], int& outCount, bool trackOsdRenderState);
};

}  // namespace maburquest

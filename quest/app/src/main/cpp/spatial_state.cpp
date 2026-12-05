#include "spatial_state.h"

#include <algorithm>
#include <cmath>

namespace maburquest {
namespace {

constexpr float kMinScreenWidthM = 0.70f;
constexpr float kMaxScreenWidthM = 3.60f;
constexpr float kMinStatsWidthM = 0.45f;
constexpr float kMaxStatsWidthM = 2.40f;
constexpr float kStatsAspect = 1600.f / 250.f;
constexpr float kMinGogglesFovDeg = 35.f;
constexpr float kMaxGogglesFovDeg = 95.f;
constexpr float kGrabBarGapM = 0.045f;
constexpr float kGrabBarHeightM = 0.060f;
constexpr float kCornerHitHalfM = 0.09f;
constexpr float kPanelPxW = 920.f;
constexpr float kPanelPxH = 1280.f;
constexpr float kRayTapDeadzonePx = 18.f;
constexpr float kPokeTapDeadzonePx = 16.f;

float clampf(float v, float lo, float hi) { return std::max(lo, std::min(hi, v)); }

float panelPixelDist(float u0, float v0, float u1, float v1) {
  return std::hypot((u1 - u0) * kPanelPxW, (v1 - v0) * kPanelPxH);
}

bool isNearTabletBezel(const Pose& setPose, float setW, float setH, Vec3 pt) {
  const Vec3 lp = worldToLocalPoint(setPose, pt);
  const float hw = setW * 0.5f;
  const float hh = setH * 0.5f;
  if (std::fabs(lp.z) >= 0.095f) return false;
  return (std::fabs(lp.x) <= hw + 0.080f && std::fabs(lp.y) <= hh + 0.070f) &&
         (std::fabs(lp.x) >= hw - 0.024f || std::fabs(lp.y) >= hh - 0.024f || lp.z < -0.012f);
}

bool handNearTabletBezel(const Pose& setPose, float setW, float setH, const HandInput& h) {
  return isNearTabletBezel(setPose, setW, setH, h.pinchMid) ||
         isNearTabletBezel(setPose, setW, setH, h.indexTip) ||
         isNearTabletBezel(setPose, setW, setH, h.thumbTip) ||
         isNearTabletBezel(setPose, setW, setH, h.joints[XR_HAND_JOINT_PALM_EXT]);
}

bool isBezelGripActive(const HandInput& h, bool wasHeld) {
  (void)wasHeld;
  return h.pinch || h.grab;
}

bool isNearTabletRegion(const Pose& setPose, float setW, float setH, Vec3 pt) {
  const Vec3 lp = worldToLocalPoint(setPose, pt);
  const float hw = setW * 0.5f;
  const float hh = setH * 0.5f;
  return std::fabs(lp.x) <= hw + 0.09f && std::fabs(lp.y) <= hh + 0.09f &&
         lp.z >= -0.10f && lp.z <= 0.16f;
}

// Strips roll from a tablet orientation so its top/bottom edges remain
// strictly horizontal (world right.y == 0) and upright (up.y > 0), while
// preserving yaw and comfortable pitch (clamped to +/-58 deg).
Quat levelTabletRotation(Quat q, Quat fallbackRot) {
  constexpr float kMaxPitchSin = 0.85f;  // ~58 deg max tilt up/down
  Vec3 fwd = rotateVec(normalize(q), {0.f, 0.f, 1.f});
  Vec3 horiz{fwd.x, 0.f, fwd.z};
  float hLen = length(horiz);
  if (hLen < 1e-4f) {
    const Vec3 fb = rotateVec(normalize(fallbackRot), {0.f, 0.f, 1.f});
    horiz = {fb.x, 0.f, fb.z};
    hLen = length(horiz);
  }
  horiz = (hLen >= 1e-4f) ? (horiz * (1.f / hLen)) : Vec3{0.f, 0.f, 1.f};
  const float fy = clampf(fwd.y, -kMaxPitchSin, kMaxPitchSin);
  const float hScale = std::sqrt(std::max(0.f, 1.f - fy * fy));
  const Vec3 leveledFwd = horiz * hScale + Vec3{0.f, fy, 0.f};
  return billboardTowards({0.f, 0.f, 0.f}, leveledFwd, true);
}

}  // namespace

SpatialState::SpatialState() {
  win_[0].widthM = 1.92f;
  win_[0].aspect = 16.f / 9.f;
  win_[1].widthM = 0.30f;
  win_[1].aspect = 920.f / 1280.f;  // handheld portrait tablet (30 cm x 42 cm)
  win_[2].widthM = 1.05f;
  win_[2].aspect = kStatsAspect;

  recenter(Pose{{0.f, 0.f, 0.f}, {0.f, 0.f, 0.f, 1.f}});
  initialized_ = false;
  updateGogglesLayout();
}

void SpatialState::setFpvGogglesMode(bool enabled) {
  if (fpvGoggles_ == enabled) return;
  fpvGoggles_ = enabled;
  activeDrag_ = DragState{};
  activeGrabWin_ = WindowId::None;
  if (fpvGoggles_) {
    updateGogglesLayout();
  }
}

void SpatialState::setScreenWidth(float widthM) {
  win_[0].widthM = clampf(widthM, kMinScreenWidthM, kMaxScreenWidthM);
  updateGogglesLayout();
}

void SpatialState::setGogglesFovDeg(float fovDeg) {
  gogglesFovDeg_ = clampf(fovDeg, kMinGogglesFovDeg, kMaxGogglesFovDeg);
  updateGogglesLayout();
}

void SpatialState::setHandTrackingEnabled(bool enabled) {
  if (handTrackingEnabled_ == enabled) return;
  handTrackingEnabled_ = enabled;
  if (!handsAllowed() && activeDrag_.active && activeDrag_.srcType == SourceType::Hand) {
    activeDrag_ = DragState{};
    activeGrabWin_ = WindowId::None;
  }
}

void SpatialState::setDisableHandsWhenArmed(bool enabled) {
  if (disableHandsWhenArmed_ == enabled) return;
  disableHandsWhenArmed_ = enabled;
  if (!handsAllowed() && activeDrag_.active && activeDrag_.srcType == SourceType::Hand) {
    activeDrag_ = DragState{};
    activeGrabWin_ = WindowId::None;
  }
}

void SpatialState::setLinkStatsFloating(bool visible) {
  if (linkStatsFloating_ == visible) return;
  linkStatsFloating_ = visible;
  if (!visible && activeDrag_.active && activeDrag_.win == WindowId::Stats) {
    activeDrag_ = DragState{};
    activeGrabWin_ = WindowId::None;
  }
}

void SpatialState::setDroneArmed(bool armed) {
  if (droneArmed_ == armed) return;
  droneArmed_ = armed;
  if (!handsAllowed() && activeDrag_.active && activeDrag_.srcType == SourceType::Hand) {
    activeDrag_ = DragState{};
    activeGrabWin_ = WindowId::None;
  }
}

void SpatialState::updateGogglesLayout() {
  // View-locked FPV screen sits at fixed distance in front of the eyes, scaled
  // so its horizontal angular span matches gogglesFovDeg_.
  const float distM = 1.50f;
  const float halfRad = (gogglesFovDeg_ * 0.5f) * (3.14159265f / 180.f);
  const float vidW = 2.f * distM * std::tan(halfRad);
  const float vidH = vidW / win_[0].aspect;
  win_[0].gogglesPose = Pose{{0.f, 0.f, -distM}, {0.f, 0.f, 0.f, 1.f}};

  // Settings sidepane (kept off-screen/hidden while FPV Focus mode is active).
  const float panelX = vidW * 0.5f + 0.34f;
  win_[1].gogglesPose = Pose{{panelX, 0.f, -distM + 0.12f}, quatFromYawPitch(-0.28f, 0.f)};

  // Floating Link Stats bar stays centered directly beneath the FPV screen in VIEW space.
  const float statsRatio = clampf(win_[2].widthM / std::max(0.5f, win_[0].widthM), 0.45f, 0.95f);
  const float statsW = vidW * statsRatio;
  const float statsH = statsW / win_[2].aspect;
  const float statsGapM = 0.045f;
  const float statsY = -(vidH * 0.5f + statsGapM + statsH * 0.5f);
  win_[2].gogglesPose = Pose{{0.f, statsY, -distM}, {0.f, 0.f, 0.f, 1.f}};
}

void SpatialState::ensureInitialized(const Pose& headPose) {
  if (initialized_) return;
  recenter(headPose);
  initialized_ = true;
}

void SpatialState::recenter(const Pose& headPose) {
  Vec3 fwd = rotateVec(headPose.rot, {0.f, 0.f, -1.f});
  fwd.y = 0.f;
  if (length(fwd) < 1e-4f) fwd = {0.f, 0.f, -1.f};
  fwd = normalize(fwd);
  const Vec3 right = normalize(cross(fwd, {0.f, 1.f, 0.f}));

  const Vec3 videoPos = headPose.pos + fwd * 1.85f + Vec3{0.f, -0.02f, 0.f};
  win_[0].worldPose = {videoPos, billboardTowards(videoPos, headPose.pos)};

  const Vec3 panelPos = headPose.pos + fwd * 0.48f + right * 0.24f + Vec3{0.f, -0.15f, 0.f};
  win_[1].worldPose = {panelPos, billboardTowards(panelPos, headPose.pos)};

  const float vidH = win_[0].heightM();
  const Vec3 statsPos = headPose.pos + fwd * 1.72f + Vec3{0.f, -(vidH * 0.5f + 0.19f), 0.f};
  win_[2].worldPose = {statsPos, billboardTowards(statsPos, headPose.pos)};
  initialized_ = true;
}

Pose SpatialState::activePose(WindowId id) const {
  const int idx = static_cast<int>(id);
  return fpvGoggles_ ? win_[idx].gogglesPose : win_[idx].worldPose;
}

float SpatialState::activeWidthM(WindowId id) const {
  if (fpvGoggles_ && id == WindowId::Video) {
    const float halfRad = (gogglesFovDeg_ * 0.5f) * (3.14159265f / 180.f);
    return 2.f * 1.50f * std::tan(halfRad);
  }
  if (fpvGoggles_ && id == WindowId::Settings) {
    return 0.42f;
  }
  if (fpvGoggles_ && id == WindowId::Stats) {
    const float vidW = activeWidthM(WindowId::Video);
    const float ratio = clampf(win_[2].widthM / std::max(0.5f, win_[0].widthM), 0.45f, 0.95f);
    return vidW * ratio;
  }
  return win_[static_cast<int>(id)].widthM;
}

float SpatialState::activeHeightM(WindowId id) const {
  return activeWidthM(id) / win_[static_cast<int>(id)].aspect;
}

bool SpatialState::isWindowVisible(WindowId id) const {
  if (id == WindowId::Video) return true;
  if (id == WindowId::Settings) return !fpvGoggles_;
  if (id == WindowId::Stats) return linkStatsFloating_;
  return false;
}

bool SpatialState::hitWindowPanel(WindowId id, const Pose& pose, float w, float h, const Ray& ray,
                                  float& outT, float& outU, float& outV) const {
  (void)id;
  const Ray lr = worldToLocalRay(pose, ray);
  if (std::fabs(lr.dir.z) < 1e-5f) return false;
  const float t = -lr.origin.z / lr.dir.z;
  if (t <= 0.05f) return false;
  const Vec3 p = lr.origin + lr.dir * t;
  const float hw = w * 0.5f;
  const float hh = h * 0.5f;
  if (p.x < -hw || p.x > hw || p.y < -hh || p.y > hh) return false;
  outT = t;
  outU = (p.x + hw) / w;
  outV = (hh - p.y) / h;
  return true;
}

bool SpatialState::projectOntoWindowPlane(const Pose& pose, float w, float h, const Ray& ray,
                                          float& outT, float& outU, float& outV) const {
  const Ray lr = worldToLocalRay(pose, ray);
  if (std::fabs(lr.dir.z) < 1e-5f) return false;
  const float t = -lr.origin.z / lr.dir.z;
  if (t <= 0.05f) return false;
  const Vec3 p = lr.origin + lr.dir * t;
  const float hw = w * 0.5f;
  const float hh = h * 0.5f;
  outT = t;
  outU = clampf((p.x + hw) / w, 0.f, 1.f);
  outV = clampf((hh - p.y) / h, 0.f, 1.f);
  return true;
}

bool SpatialState::hitGrabBar(WindowId id, const Pose& pose, float w, float h, const Ray& ray,
                              float& outT) const {
  const Ray lr = worldToLocalRay(pose, ray);
  if (std::fabs(lr.dir.z) < 1e-5f) return false;
  const float t = -lr.origin.z / lr.dir.z;
  if (t <= 0.05f) return false;
  const Vec3 p = lr.origin + lr.dir * t;
  const bool isStats = (id == WindowId::Stats);
  const float barW = isStats ? std::min(w * 0.40f, 0.36f) : std::min(w * 0.58f, 0.58f);
  const float yCenter = isStats ? -(h * 0.5f + 0.044f)
                                : -(h * 0.5f + kGrabBarGapM + kGrabBarHeightM * 0.5f);
  const float halfH = isStats ? 0.045f : (kGrabBarHeightM * 0.5f + 0.04f);
  if (std::fabs(p.x) <= barW * 0.5f + 0.04f && std::fabs(p.y - yCenter) <= halfH) {
    outT = t;
    return true;
  }
  return false;
}

bool SpatialState::hitWindowResizeCorner(const Pose& pose, float w, float h, const Ray& ray,
                                         float& outT) const {
  const Ray lr = worldToLocalRay(pose, ray);
  if (std::fabs(lr.dir.z) < 1e-5f) return false;
  const float t = -lr.origin.z / lr.dir.z;
  if (t <= 0.05f) return false;
  const Vec3 p = lr.origin + lr.dir * t;
  const float cx = w * 0.5f;
  const float cy = -h * 0.5f;
  if (std::fabs(p.x - cx) <= kCornerHitHalfM && std::fabs(p.y - cy) <= kCornerHitHalfM) {
    outT = t;
    return true;
  }
  const float lcx = -w * 0.5f;
  if (std::fabs(p.x - lcx) <= kCornerHitHalfM && std::fabs(p.y - cy) <= kCornerHitHalfM) {
    outT = t;
    return true;
  }
  return false;
}

void SpatialState::cancelAllInteractions(std::vector<UiPointerEvent>& events) {
  for (int i = 0; i < 2; ++i) {
    if (poke_[i].touching) {
      const float u = poke_[i].dragging ? poke_[i].lastU : poke_[i].downU;
      const float v = poke_[i].dragging ? poke_[i].lastV : poke_[i].downV;
      events.push_back({UiAction::Up, u, v, 0.f});
      poke_[i].touching = false;
    }
    poke_[i].dragging = false;
    poke_[i].wasHover = false;
    poke_[i].hasSmooth = false;
    pokeFeedback_[i] = PokeFeedback{};
    prevHandPinch_[i] = false;
    prevHandGrab_[i] = false;
    prevBezelGrip_[i] = false;
    if (ctrlUi_[i].down) {
      events.push_back({UiAction::Up, ctrlUi_[i].lastU, ctrlUi_[i].lastV, 0.f});
      ctrlUi_[i].down = false;
    }
    ctrlUi_[i].dragging = false;
    ctrlUi_[i].hasSmooth = false;
    if (handUi_[i].down) {
      const float u = handUi_[i].dragging ? handUi_[i].lastU : handUi_[i].downU;
      const float v = handUi_[i].dragging ? handUi_[i].lastV : handUi_[i].downV;
      events.push_back({UiAction::Up, u, v, 0.f});
      handUi_[i].down = false;
    }
    handUi_[i].dragging = false;
    handUi_[i].hasSmooth = false;
    handUi_[i].prePinchLocked = false;
    handRays_[i] = RayVisual{};
    controllerRays_[i] = RayVisual{};
  }
  activePokeHand_ = -1;
  tabletBezelHovered_ = false;
}

std::vector<UiPointerEvent> SpatialState::update(
    float dtSec, const Pose& headPose, const std::array<HandInput, 2>& hands,
    const std::array<ControllerInput, 2>& controllers) {
  std::vector<UiPointerEvent> events;
  controllerRays_ = {};
  handRays_ = {};
  renderHands_ = hands;
  pokeFeedback_ = {};
  hoveredGrabWin_ = WindowId::None;
  tabletBezelHovered_ = false;
  resizeHoveredWin_ = WindowId::None;

  if (fpvGoggles_) {
    // FPV Focus mode: settings hidden, hands and controller rays disabled.
    // Exit is triggered by pressing B on the right controller or system view recenter
    // (XrEventDataReferenceSpaceChangePending).
    cancelAllInteractions(events);
    const bool bEdgeDown = controllers[1].toggleSettingsPressed && !prevToggleBtn_[1];
    for (int i = 0; i < 2; ++i) {
      prevCtrlTrigger_[i] = controllers[i].tracked && controllers[i].triggerPressed;
      prevCtrlSqueeze_[i] = controllers[i].tracked && controllers[i].squeezePressed;
      prevToggleBtn_[i] = controllers[i].toggleSettingsPressed;
    }
    if (bEdgeDown) {
      setFpvGogglesMode(false);
      recenter(headPose);
    }
    return events;
  }

  // ---- Passthrough mode: world-anchored windows, hands + controllers ----
  ensureInitialized(headPose);

  const Pose vidPose = win_[0].worldPose;
  const float vidW = win_[0].widthM;
  const float vidH = win_[0].heightM();
  Pose setPose = win_[1].worldPose;
  const float setW = win_[1].widthM;
  const float setH = win_[1].heightM();
  const bool statsVis = isWindowVisible(WindowId::Stats);
  const Pose statsPose = win_[2].worldPose;
  const float statsW = win_[2].widthM;
  const float statsH = win_[2].heightM();

  // 1. Update active window drag or resize if already holding.
  if (activeDrag_.active) {
    bool stillHeld = false;
    Ray ptrRay{};
    float thumbX = 0.f, thumbY = 0.f;
    if (activeDrag_.srcType == SourceType::Controller) {
      const auto& c = controllers[activeDrag_.srcIdx];
      stillHeld = c.tracked && (c.triggerPressed || c.squeezePressed);
      ptrRay = c.aimRay;
      thumbX = c.thumbX;
      thumbY = c.thumbY;
      if (stillHeld) {
        controllerRays_[activeDrag_.srcIdx] = {
            true,
            ptrRay.origin,
            ptrRay.origin + ptrRay.dir * activeDrag_.grabDist,
            true,
            true,
            false,
            {},
            1.f,
            ptrRay.origin,
            ptrRay.dir,
        };
      }
    } else if (activeDrag_.srcType == SourceType::Hand) {
      const auto& h = hands[activeDrag_.srcIdx];
      const bool holdingTablet =
          activeDrag_.win == WindowId::Settings && activeDrag_.directNearGrab;
      const bool curBezelGrip = holdingTablet && h.tracked && isBezelGripActive(h, true);
      stillHeld = handsAllowed() && h.tracked && (holdingTablet ? curBezelGrip : h.pinch);
      ptrRay = h.aimValid ? h.aimRay : Ray{h.pinchMid, normalize(h.pinchMid - headPose.pos)};
      if (stillHeld && !activeDrag_.directNearGrab) {
        handRays_[activeDrag_.srcIdx] = {
            true,
            ptrRay.origin,
            ptrRay.origin + ptrRay.dir * activeDrag_.grabDist,
            true,
            true,
            false,
            {},
            h.pinchStrength,
            h.pinchMid,
            ptrRay.dir,
        };
      }
    }

    if (!stillHeld) {
      activeDrag_.active = false;
      activeGrabWin_ = WindowId::None;
    } else {
      const int idx = static_cast<int>(activeDrag_.win);
      if (activeDrag_.resize &&
          (activeDrag_.win == WindowId::Video || activeDrag_.win == WindowId::Stats)) {
        const Ray lr = worldToLocalRay(activeDrag_.startPose, ptrRay);
        if (std::fabs(lr.dir.z) > 1e-4f) {
          const float t = -lr.origin.z / lr.dir.z;
          if (t > 0.05f) {
            const Vec3 p = lr.origin + lr.dir * t;
            const float minW = (activeDrag_.win == WindowId::Stats) ? kMinStatsWidthM : kMinScreenWidthM;
            const float maxW = (activeDrag_.win == WindowId::Stats) ? kMaxStatsWidthM : kMaxScreenWidthM;
            win_[idx].widthM = clampf(std::fabs(p.x) * 2.f, minW, maxW);
          }
        }
      } else if (activeDrag_.srcType == SourceType::Hand) {
        const auto& h = hands[activeDrag_.srcIdx];
        if (activeDrag_.win == WindowId::Settings && activeDrag_.directNearGrab) {
          const Pose curHandPose{h.pinchMid, normalize(h.jointPoses[XR_HAND_JOINT_PALM_EXT].rot)};
          const Quat rawTargetRot = normalize(curHandPose.rot * activeDrag_.tabletInHand.rot);
          const Quat targetRot = levelTabletRotation(rawTargetRot, win_[1].worldPose.rot);
          const Vec3 targetPos = h.pinchMid - rotateVec(targetRot, activeDrag_.offsetFromPointer);
          const float lerpPos = clampf(dtSec * 36.f, 0.28f, 0.80f);
          const float lerpRot = clampf(dtSec * 30.f, 0.22f, 0.72f);
          win_[1].worldPose.pos =
              win_[1].worldPose.pos + (targetPos - win_[1].worldPose.pos) * lerpPos;
          win_[1].worldPose.rot =
              levelTabletRotation(nlerpQuat(win_[1].worldPose.rot, targetRot, lerpRot),
                                  win_[1].worldPose.rot);
          setPose = win_[1].worldPose;
        } else {
          Vec3 targetPos{};
          if (activeDrag_.directNearGrab) {
            targetPos = h.pinchMid + activeDrag_.offsetFromPointer;
          } else {
            const float deltaRange =
                length(h.pinchMid - headPose.pos) - length(activeDrag_.grabStartHandPos - headPose.pos);
            const float targetDist = clampf(activeDrag_.grabStartDist + deltaRange * 2.8f, 0.45f, 3.8f);
            activeDrag_.grabDist +=
                (targetDist - activeDrag_.grabDist) * clampf(dtSec * 20.f, 0.15f, 0.65f);
            const Vec3 targetAnchor = ptrRay.origin + ptrRay.dir * activeDrag_.grabDist;
            targetPos = targetAnchor + activeDrag_.offsetFromPointer;
          }
          const float lerpF = clampf(dtSec * 22.f, 0.15f, 0.65f);
          const Vec3 dampedPos =
              win_[idx].worldPose.pos + (targetPos - win_[idx].worldPose.pos) * lerpF;
          win_[idx].worldPose = {dampedPos, billboardTowards(dampedPos, headPose.pos)};
        }
      } else {
        if (std::fabs(thumbY) > 0.15f) {
          activeDrag_.grabDist = clampf(activeDrag_.grabDist + thumbY * dtSec * 1.4f, 0.45f, 4.5f);
        }
        if ((activeDrag_.win == WindowId::Video || activeDrag_.win == WindowId::Stats) &&
            std::fabs(thumbX) > 0.15f) {
          const float minW = (activeDrag_.win == WindowId::Stats) ? kMinStatsWidthM : kMinScreenWidthM;
          const float maxW = (activeDrag_.win == WindowId::Stats) ? kMaxStatsWidthM : kMaxScreenWidthM;
          win_[idx].widthM = clampf(win_[idx].widthM + thumbX * dtSec * 1.1f, minW, maxW);
        }
        const Vec3 targetAnchor = ptrRay.origin + ptrRay.dir * activeDrag_.grabDist;
        const Vec3 newPos = targetAnchor + activeDrag_.offsetFromPointer;
        win_[idx].worldPose = {newPos, billboardTowards(newPos, headPose.pos)};
        if (idx == 1) setPose = win_[1].worldPose;
      }
      activeGrabWin_ = activeDrag_.win;
    }
  }

  // 2-5. Hand interactions (physical 6-DOF tablet grab first, direct finger touch, Video ray, visual clamp).
  if (!handsAllowed()) {
    for (int i = 0; i < 2; ++i) {
      if (poke_[i].touching) {
        const float u = poke_[i].dragging ? poke_[i].lastU : poke_[i].downU;
        const float v = poke_[i].dragging ? poke_[i].lastV : poke_[i].downV;
        events.push_back({UiAction::Up, u, v, 0.f});
        poke_[i].touching = false;
      }
      poke_[i].dragging = false;
      poke_[i].wasHover = false;
      poke_[i].hasSmooth = false;
      if (handUi_[i].down) {
        const float u = handUi_[i].dragging ? handUi_[i].lastU : handUi_[i].downU;
        const float v = handUi_[i].dragging ? handUi_[i].lastV : handUi_[i].downV;
        events.push_back({UiAction::Up, u, v, 0.f});
        handUi_[i].down = false;
      }
      handUi_[i].dragging = false;
      handUi_[i].hasSmooth = false;
      handUi_[i].prePinchLocked = false;
      prevHandPinch_[i] = false;
      prevHandGrab_[i] = false;
      prevBezelGrip_[i] = false;
    }
    activePokeHand_ = -1;
  } else {
    // Track pinch, grab, and tablet bezel grip transitions with hysteresis.
    std::array<bool, 2> pinchEdgeDown{};
    std::array<bool, 2> pinchEdgeUp{};
    std::array<bool, 2> bezelGrip{};
    std::array<bool, 2> bezelGripEdgeDown{};
    for (int i = 0; i < 2; ++i) {
      const auto& h = hands[i];
      pinchEdgeDown[i] = h.tracked && h.pinch && !prevHandPinch_[i];
      pinchEdgeUp[i] = (!h.tracked || !h.pinch) && prevHandPinch_[i];
      const bool gripNow = h.tracked && isBezelGripActive(h, prevBezelGrip_[i]);
      bezelGrip[i] = gripNow;
      bezelGripEdgeDown[i] = gripNow && !prevBezelGrip_[i];
      prevHandPinch_[i] = h.tracked && h.pinch;
      prevHandGrab_[i] = h.tracked && h.grab;
      prevBezelGrip_[i] = gripNow;
    }

    // 2. Check tablet bezel hover & physical 6-DOF grab BEFORE screen touch so grabbing any edge works immediately.
    for (int i = 0; i < 2; ++i) {
      const auto& h = hands[i];
      if (!h.tracked) continue;
      if (handNearTabletBezel(setPose, setW, setH, h)) {
        tabletBezelHovered_ = true;
      }
    }

    if (!activeDrag_.active) {
      for (int i = 0; i < 2; ++i) {
        const auto& h = hands[i];
        if (!h.tracked) continue;

        if (bezelGripEdgeDown[i] && handNearTabletBezel(setPose, setW, setH, h)) {
          if (poke_[i].touching) {
            const float relU = poke_[i].dragging ? poke_[i].lastU : poke_[i].downU;
            const float relV = poke_[i].dragging ? poke_[i].lastV : poke_[i].downV;
            events.push_back({UiAction::Up, relU, relV, 0.f});
            poke_[i].touching = false;
          }
          poke_[i].dragging = false;
          poke_[i].wasHover = false;
          poke_[i].hasSmooth = false;
          if (activePokeHand_ == i) {
            pokeFeedback_[i] = PokeFeedback{};
            activePokeHand_ = -1;
          }

          const Pose handPose{h.pinchMid, normalize(h.jointPoses[XR_HAND_JOINT_PALM_EXT].rot)};
          activeDrag_ = {true,
                         false,
                         WindowId::Settings,
                         SourceType::Hand,
                         i,
                         worldToLocalPoint(setPose, h.pinchMid),
                         0.f,
                         setW,
                         0.f,
                         setPose,
                         true,
                         h.pinchMid,
                         0.f,
                         composePose(inversePose(handPose), setPose)};
          activeGrabWin_ = WindowId::Settings;
          activeHandIdx_ = i;
          activeHandInitialized_ = true;
          break;
        }

        if (!pinchEdgeDown[i] || poke_[i].touching) continue;
        // Near-field pinch on Stats corner resize / grab bar / body (when visible).
        if (statsVis) {
          const Vec3 sLocal = worldToLocalPoint(statsPose, h.pinchMid);
          if (std::fabs(sLocal.z) < 0.14f &&
              std::fabs(std::fabs(sLocal.x) - statsW * 0.5f) < 0.12f &&
              std::fabs(sLocal.y + statsH * 0.5f) < 0.12f) {
            activeDrag_ = {true, true, WindowId::Stats, SourceType::Hand, i, {}, 0.f, statsW, 0.f,
                           statsPose, false, h.pinchMid, 0.f, {}};
            activeGrabWin_ = WindowId::Stats;
            activeHandIdx_ = i;
            activeHandInitialized_ = true;
            break;
          }
          const float sBarY = -(statsH * 0.5f + 0.044f);
          const bool nearStatsBar = std::fabs(sLocal.z) < 0.14f &&
                                    std::fabs(sLocal.x) < statsW * 0.45f &&
                                    std::fabs(sLocal.y - sBarY) < 0.10f;
          const bool nearStatsBody = std::fabs(sLocal.z) < 0.14f &&
                                     std::fabs(sLocal.x) < statsW * 0.52f &&
                                     std::fabs(sLocal.y) < statsH * 0.52f;
          if (nearStatsBar || nearStatsBody) {
            activeDrag_ = {true, false, WindowId::Stats, SourceType::Hand, i,
                           statsPose.pos - h.pinchMid, 0.f, statsW, 0.f, statsPose, true,
                           h.pinchMid, 0.f, {}};
            activeGrabWin_ = WindowId::Stats;
            activeHandIdx_ = i;
            activeHandInitialized_ = true;
            break;
          }
        }
        // Near-field pinch on Video corner resize handle?
        const Vec3 vLocal = worldToLocalPoint(vidPose, h.pinchMid);
        if (std::fabs(vLocal.z) < 0.14f &&
            std::fabs(std::fabs(vLocal.x) - vidW * 0.5f) < 0.14f &&
            std::fabs(vLocal.y + vidH * 0.5f) < 0.14f) {
          activeDrag_ = {true, true, WindowId::Video, SourceType::Hand, i, {}, 0.f, vidW, 0.f,
                         vidPose, false, h.pinchMid, 0.f, {}};
          activeGrabWin_ = WindowId::Video;
          activeHandIdx_ = i;
          activeHandInitialized_ = true;
          break;
        }
        // Near-field 1:1 direct pinch on Video grab bar or video body.
        const Vec3 lp = worldToLocalPoint(vidPose, h.pinchMid);
        const float barY = -(vidH * 0.5f + kGrabBarGapM + kGrabBarHeightM * 0.5f);
        const bool nearBar = std::fabs(lp.z) < 0.14f && std::fabs(lp.x) < vidW * 0.45f &&
                             std::fabs(lp.y - barY) < 0.12f;
        const bool nearVideoBody = std::fabs(lp.z) < 0.14f && std::fabs(lp.x) < vidW * 0.52f &&
                                   std::fabs(lp.y) < vidH * 0.52f;
        if (nearBar || nearVideoBody) {
          activeDrag_ = {true, false, WindowId::Video, SourceType::Hand, i, vidPose.pos - h.pinchMid,
                         0.f, vidW, 0.f, vidPose, true, h.pinchMid, 0.f, {}};
          activeGrabWin_ = WindowId::Video;
          activeHandIdx_ = i;
          activeHandInitialized_ = true;
          break;
        }
      }
    }

    // 3. Direct finger touch strictly inside the tablet glass interior (works while other hand holds tablet).
    struct PokeCandidate {
      bool inZone = false;
      float u = 0.f;
      float v = 0.f;
      float z = 1.f;
    };
    std::array<PokeCandidate, 2> pokeCand{};
    for (int i = 0; i < 2; ++i) {
      const auto& h = hands[i];
      const bool grabbedByThisHand =
          activeDrag_.active && activeDrag_.srcType == SourceType::Hand && activeDrag_.srcIdx == i;
      if (!h.tracked || grabbedByThisHand) continue;
      if (!poke_[i].touching && bezelGrip[i]) continue;
      const Vec3 localTip = worldToLocalPoint(setPose, h.indexTip);
      const float hw = setW * 0.5f;
      const float hh = setH * 0.5f;
      const bool insideGlass = (localTip.x >= -hw + 0.005f && localTip.x <= hw - 0.005f &&
                                localTip.y >= -hh + 0.005f && localTip.y <= hh - 0.005f);
      const float z = localTip.z;
      const float zMin = (activePokeHand_ == i && poke_[i].touching) ? -0.14f : -0.055f;
      if (insideGlass && z > zMin && z < 0.14f) {
        pokeCand[i] = {true, clampf((localTip.x + hw) / setW, 0.f, 1.f),
                       clampf((hh - localTip.y) / setH, 0.f, 1.f), z};
      }
    }

    if (activePokeHand_ != -1 && !pokeCand[activePokeHand_].inZone) {
      if (poke_[activePokeHand_].touching) {
        const float relU =
            poke_[activePokeHand_].dragging ? poke_[activePokeHand_].lastU : poke_[activePokeHand_].downU;
        const float relV =
            poke_[activePokeHand_].dragging ? poke_[activePokeHand_].lastV : poke_[activePokeHand_].downV;
        events.push_back({UiAction::Up, relU, relV, 0.f});
        poke_[activePokeHand_].touching = false;
      }
      poke_[activePokeHand_].dragging = false;
      poke_[activePokeHand_].wasHover = false;
      poke_[activePokeHand_].hasSmooth = false;
      activePokeHand_ = -1;
    }

    if (activePokeHand_ == -1) {
      float bestDist = 1.f;
      for (int i = 0; i < 2; ++i) {
        if (pokeCand[i].inZone && std::fabs(pokeCand[i].z) < bestDist) {
          bestDist = std::fabs(pokeCand[i].z);
          activePokeHand_ = i;
        }
      }
    }

    for (int i = 0; i < 2; ++i) {
      if (i != activePokeHand_) {
        if (poke_[i].touching) {
          const float relU = poke_[i].dragging ? poke_[i].lastU : poke_[i].downU;
          const float relV = poke_[i].dragging ? poke_[i].lastV : poke_[i].downV;
          events.push_back({UiAction::Up, relU, relV, 0.f});
          poke_[i].touching = false;
        }
        poke_[i].dragging = false;
        poke_[i].wasHover = false;
        poke_[i].hasSmooth = false;
      }
    }

    if (activePokeHand_ != -1) {
      const int i = activePokeHand_;
      const auto& h = hands[i];
      const auto& pc = pokeCand[i];

      if (!poke_[i].hasSmooth) {
        poke_[i].smoothU = pc.u;
        poke_[i].smoothV = pc.v;
        poke_[i].hasSmooth = true;
      } else {
        const float dp = panelPixelDist(poke_[i].smoothU, poke_[i].smoothV, pc.u, pc.v);
        const float tAlpha = clampf((dp - 1.f) / 28.f, 0.f, 1.f);
        const float alpha = 0.55f + tAlpha * (0.95f - 0.55f);
        poke_[i].smoothU += (pc.u - poke_[i].smoothU) * alpha;
        poke_[i].smoothV += (pc.v - poke_[i].smoothV) * alpha;
      }
      const float su = poke_[i].smoothU;
      const float sv = poke_[i].smoothV;

      if (!poke_[i].touching && pc.z <= 0.012f) {
        poke_[i].touching = true;
        poke_[i].dragging = false;
        poke_[i].downU = su;
        poke_[i].downV = sv;
        poke_[i].lastU = su;
        poke_[i].lastV = sv;
        events.push_back({UiAction::Down, su, sv, 0.f});
      } else if (poke_[i].touching) {
        if (pc.z > 0.024f) {
          const float relU = poke_[i].dragging ? poke_[i].lastU : poke_[i].downU;
          const float relV = poke_[i].dragging ? poke_[i].lastV : poke_[i].downV;
          poke_[i].touching = false;
          poke_[i].dragging = false;
          events.push_back({UiAction::Up, relU, relV, 0.f});
        } else if (poke_[i].dragging ||
                   panelPixelDist(poke_[i].downU, poke_[i].downV, su, sv) >= kPokeTapDeadzonePx) {
          poke_[i].dragging = true;
          poke_[i].lastU = su;
          poke_[i].lastV = sv;
          events.push_back({UiAction::Move, su, sv, 0.f});
        } else {
          poke_[i].lastU = poke_[i].downU;
          poke_[i].lastV = poke_[i].downV;
        }
      } else {
        poke_[i].wasHover = true;
        events.push_back({UiAction::Hover, su, sv, 0.f});
      }
      pokeFeedback_[i] = {true, poke_[i].touching, h.indexTip, su, sv, std::max(0.f, pc.z)};
    }

    // Clamp virtual 3D rendered hand flush to tablet front glass so it doesn't penetrate visually.
    constexpr float kGlassSurfaceZ = 0.010f;
    for (int i = 0; i < 2; ++i) {
      const auto& h = hands[i];
      if (!h.tracked) continue;
      const bool grabbingTablet =
          activeDrag_.active && activeDrag_.srcType == SourceType::Hand &&
          activeDrag_.srcIdx == i && activeDrag_.win == WindowId::Settings;
      if (grabbingTablet || (bezelGrip[i] && handNearTabletBezel(setPose, setW, setH, h))) {
        continue;
      }
      const Vec3 wristLocal = worldToLocalPoint(setPose, h.joints[XR_HAND_JOINT_WRIST_EXT]);
      const Vec3 palmLocal = worldToLocalPoint(setPose, h.joints[XR_HAND_JOINT_PALM_EXT]);
      if (wristLocal.z <= -0.08f && palmLocal.z <= -0.06f) continue;

      const float hw = setW * 0.5f;
      const float hh = setH * 0.5f;
      float maxPush = 0.f;
      for (int j = 0; j < 26; ++j) {
        const Vec3 lp = worldToLocalPoint(setPose, h.joints[j]);
        if (lp.z > -0.18f && lp.z < kGlassSurfaceZ &&
            std::fabs(lp.x) <= hw + 0.025f && std::fabs(lp.y) <= hh + 0.025f) {
          const float dx = std::max(0.f, std::fabs(lp.x) - hw);
          const float dy = std::max(0.f, std::fabs(lp.y) - hh);
          const float edgeW = 1.f - clampf(std::hypot(dx, dy) / 0.025f, 0.f, 1.f);
          maxPush = std::max(maxPush, (kGlassSurfaceZ - lp.z) * edgeW);
        }
      }
      maxPush = std::min(maxPush, 0.18f);
      if (maxPush > 0.f) {
        const Vec3 worldPush = rotateVec(setPose.rot, {0.f, 0.f, maxPush});
        auto& rh = renderHands_[i];
        for (int j = 0; j < 26; ++j) {
          rh.joints[j] = rh.joints[j] + worldPush;
          rh.jointPoses[j].pos = rh.jointPoses[j].pos + worldPush;
        }
        rh.indexTip = rh.indexTip + worldPush;
        rh.thumbTip = rh.thumbTip + worldPush;
        rh.pinchMid = rh.pinchMid + worldPush;
      }
    }

    // 4. Far-field hand aim rays target Video and Stats screens (never Settings tablet).
    struct HandHitCandidate {
      bool eligible = false;
      bool anyHit = false;
      WindowId hitResizeWin = WindowId::None;
      WindowId hitBarWin = WindowId::None;
      WindowId hitPanelWin = WindowId::None;
      float bestT = 100.f;
      bool hasSurfacePose = false;
      Pose surfacePose{};
    };
    std::array<HandHitCandidate, 2> cand{};
    for (int i = 0; i < 2; ++i) {
      const auto& h = hands[i];
      if (!activeHandInitialized_ && h.tracked && h.dominant) {
        activeHandIdx_ = i;
        activeHandInitialized_ = true;
      }
      const bool nearTablet =
          h.tracked &&
          (isNearTabletRegion(setPose, setW, setH, h.pinchMid) ||
           isNearTabletRegion(setPose, setW, setH, h.indexTip));
      if (!h.tracked || !h.aimValid || pokeFeedback_[i].active || nearTablet ||
          (activeDrag_.active && activeDrag_.srcType == SourceType::Hand && activeDrag_.srcIdx == i)) {
        continue;
      }
      auto& c = cand[i];
      c.eligible = true;
      float t = 0.f, u = 0.f, v = 0.f;
      if (hitWindowResizeCorner(vidPose, vidW, vidH, h.aimRay, t) && t < c.bestT) {
        c.bestT = t;
        c.hitResizeWin = WindowId::Video;
        c.hitBarWin = WindowId::None;
        c.hitPanelWin = WindowId::None;
        c.hasSurfacePose = true;
        c.surfacePose = vidPose;
      }
      if (hitGrabBar(WindowId::Video, vidPose, vidW, vidH, h.aimRay, t) && t < c.bestT) {
        c.bestT = t;
        c.hitBarWin = WindowId::Video;
        c.hitResizeWin = WindowId::None;
        c.hitPanelWin = WindowId::None;
        c.hasSurfacePose = true;
        c.surfacePose = vidPose;
      }
      if (hitWindowPanel(WindowId::Video, vidPose, vidW, vidH, h.aimRay, t, u, v) && t < c.bestT) {
        c.bestT = t;
        c.hitPanelWin = WindowId::Video;
        c.hitBarWin = WindowId::None;
        c.hitResizeWin = WindowId::None;
        c.hasSurfacePose = true;
        c.surfacePose = vidPose;
      }
      if (statsVis) {
        if (hitWindowResizeCorner(statsPose, statsW, statsH, h.aimRay, t) && t < c.bestT) {
          c.bestT = t;
          c.hitResizeWin = WindowId::Stats;
          c.hitBarWin = WindowId::None;
          c.hitPanelWin = WindowId::None;
          c.hasSurfacePose = true;
          c.surfacePose = statsPose;
        }
        if (hitGrabBar(WindowId::Stats, statsPose, statsW, statsH, h.aimRay, t) && t < c.bestT) {
          c.bestT = t;
          c.hitBarWin = WindowId::Stats;
          c.hitResizeWin = WindowId::None;
          c.hitPanelWin = WindowId::None;
          c.hasSurfacePose = true;
          c.surfacePose = statsPose;
        }
        if (hitWindowPanel(WindowId::Stats, statsPose, statsW + 0.04f, statsH + 0.04f, h.aimRay, t,
                           u, v) &&
            t < c.bestT) {
          c.bestT = t;
          c.hitPanelWin = WindowId::Stats;
          c.hitBarWin = WindowId::None;
          c.hitResizeWin = WindowId::None;
          c.hasSurfacePose = true;
          c.surfacePose = statsPose;
        }
      }
      float tSet = 0.f;
      if (hitWindowPanel(WindowId::Settings, setPose, setW, setH, h.aimRay, tSet, u, v) &&
          tSet < c.bestT) {
        c.eligible = false;
        c.hitResizeWin = WindowId::None;
        c.hitBarWin = WindowId::None;
        c.hitPanelWin = WindowId::None;
        c.hasSurfacePose = false;
        continue;
      }
      c.anyHit = c.hitResizeWin != WindowId::None || c.hitBarWin != WindowId::None ||
                 c.hitPanelWin != WindowId::None;
    }

    for (int i = 0; i < 2; ++i) {
      if (handUi_[i].down) {
        const float relU = handUi_[i].dragging ? handUi_[i].lastU : handUi_[i].downU;
        const float relV = handUi_[i].dragging ? handUi_[i].lastV : handUi_[i].downV;
        events.push_back({UiAction::Up, relU, relV, 0.f});
        handUi_[i].down = false;
        handUi_[i].dragging = false;
        handUi_[i].prePinchLocked = false;
        handUi_[i].hasSmooth = false;
      }
    }

    for (int i = 0; i < 2; ++i) {
      const auto& h = hands[i];
      const auto& c = cand[i];
      if (!c.eligible) continue;
      if (c.hitResizeWin != WindowId::None) resizeHoveredWin_ = c.hitResizeWin;
      if (c.hitBarWin != WindowId::None) hoveredGrabWin_ = c.hitBarWin;

      bool startedWindowDrag = false;
      if (!activeDrag_.active && pinchEdgeDown[i]) {
        if (c.hitResizeWin != WindowId::None) {
          const int wIdx = static_cast<int>(c.hitResizeWin);
          const Pose& wp = win_[wIdx].worldPose;
          activeDrag_ = {true, true, c.hitResizeWin, SourceType::Hand, i, {}, c.bestT,
                         win_[wIdx].widthM, 0.f, wp, false, h.pinchMid, c.bestT, {}};
          activeGrabWin_ = c.hitResizeWin;
          activeHandIdx_ = i;
          activeHandInitialized_ = true;
          startedWindowDrag = true;
        } else if (c.hitBarWin != WindowId::None || c.hitPanelWin != WindowId::None) {
          const WindowId targetWin = c.hitBarWin != WindowId::None ? c.hitBarWin : c.hitPanelWin;
          const int wIdx = static_cast<int>(targetWin);
          const Pose& wp = win_[wIdx].worldPose;
          const Vec3 anchor = h.aimRay.origin + h.aimRay.dir * c.bestT;
          activeDrag_ = {true, false, targetWin, SourceType::Hand, i, wp.pos - anchor,
                         c.bestT, win_[wIdx].widthM, 0.f, wp, false, h.pinchMid, c.bestT, {}};
          activeGrabWin_ = targetWin;
          activeHandIdx_ = i;
          activeHandInitialized_ = true;
          startedWindowDrag = true;
        }
      }

      if (!startedWindowDrag) {
        handRays_[i] = {
            true,
            h.aimRay.origin,
            h.aimRay.origin + h.aimRay.dir * (c.anyHit ? c.bestT : 1.6f),
            c.anyHit,
            h.pinch,
            c.hasSurfacePose,
            c.surfacePose,
            h.pinchStrength,
            h.pinchMid,
            h.aimRay.dir,
        };
      }
    }
    (void)pinchEdgeUp;
  }

  // 5. Controller rays (interact with Settings panel, grab bars, resize corners, or grip-drag).
  for (int i = 0; i < 2; ++i) {
    const auto& c = controllers[i];
    const bool trigDown = c.tracked && c.triggerPressed && !prevCtrlTrigger_[i];
    const bool trigUp = (!c.tracked || !c.triggerPressed) && prevCtrlTrigger_[i];
    const bool gripDown = c.tracked && c.squeezePressed && !prevCtrlSqueeze_[i];
    prevCtrlTrigger_[i] = c.tracked && c.triggerPressed;
    prevCtrlSqueeze_[i] = c.tracked && c.squeezePressed;
    prevToggleBtn_[i] = c.toggleSettingsPressed;

    if (!c.tracked) {
      if (ctrlUi_[i].down) {
        events.push_back({UiAction::Up, ctrlUi_[i].lastU, ctrlUi_[i].lastV, 0.f});
        ctrlUi_[i].down = false;
      }
      continue;
    }
    if (activeDrag_.active && activeDrag_.srcType == SourceType::Controller &&
        activeDrag_.srcIdx == i) {
      continue;
    }

    float bestT = 100.f;
    WindowId hitResizeWin = WindowId::None;
    WindowId hitBarWin = WindowId::None;
    WindowId hitPanelWin = WindowId::None;
    float hitU = 0.f, hitV = 0.f;

    float t = 0.f, u = 0.f, v = 0.f;
    if (hitWindowResizeCorner(vidPose, vidW, vidH, c.aimRay, t) && t < bestT) {
      bestT = t;
      hitResizeWin = WindowId::Video;
    }
    if (hitGrabBar(WindowId::Settings, setPose, setW, setH, c.aimRay, t) && t < bestT) {
      bestT = t;
      hitBarWin = WindowId::Settings;
      hitResizeWin = WindowId::None;
    }
    if (hitGrabBar(WindowId::Video, vidPose, vidW, vidH, c.aimRay, t) && t < bestT) {
      bestT = t;
      hitBarWin = WindowId::Video;
      hitResizeWin = WindowId::None;
    }
    if (statsVis && hitWindowResizeCorner(statsPose, statsW, statsH, c.aimRay, t) && t < bestT) {
      bestT = t;
      hitResizeWin = WindowId::Stats;
      hitBarWin = WindowId::None;
    }
    if (statsVis && hitGrabBar(WindowId::Stats, statsPose, statsW, statsH, c.aimRay, t) &&
        t < bestT) {
      bestT = t;
      hitBarWin = WindowId::Stats;
      hitResizeWin = WindowId::None;
    }
    if (hitWindowPanel(WindowId::Settings, setPose, setW, setH, c.aimRay, t, u, v) && t < bestT) {
      bestT = t;
      hitPanelWin = WindowId::Settings;
      hitBarWin = WindowId::None;
      hitResizeWin = WindowId::None;
      hitU = u;
      hitV = v;
    }
    if (hitWindowPanel(WindowId::Video, vidPose, vidW, vidH, c.aimRay, t, u, v) && t < bestT) {
      bestT = t;
      hitPanelWin = WindowId::Video;
      hitBarWin = WindowId::None;
      hitResizeWin = WindowId::None;
    }
    if (statsVis &&
        hitWindowPanel(WindowId::Stats, statsPose, statsW + 0.04f, statsH + 0.04f, c.aimRay, t, u,
                       v) &&
        t < bestT) {
      bestT = t;
      hitPanelWin = WindowId::Stats;
      hitBarWin = WindowId::None;
      hitResizeWin = WindowId::None;
    }

    if (hitResizeWin != WindowId::None) resizeHoveredWin_ = hitResizeWin;

    const bool anyHit = hitResizeWin != WindowId::None || hitBarWin != WindowId::None ||
                        hitPanelWin != WindowId::None;
    Pose hitSurfacePose{};
    bool hasSurfacePose = false;
    if (hitResizeWin == WindowId::Video || hitBarWin == WindowId::Video ||
        hitPanelWin == WindowId::Video) {
      hasSurfacePose = true;
      hitSurfacePose = vidPose;
    } else if (hitResizeWin == WindowId::Stats || hitBarWin == WindowId::Stats ||
               hitPanelWin == WindowId::Stats) {
      hasSurfacePose = true;
      hitSurfacePose = statsPose;
    } else if (hitBarWin == WindowId::Settings || hitPanelWin == WindowId::Settings) {
      hasSurfacePose = true;
      hitSurfacePose = setPose;
    }
    controllerRays_[i] = {
        true,
        c.aimRay.origin,
        c.aimRay.origin + c.aimRay.dir * (anyHit ? bestT : 2.0f),
        anyHit,
        c.triggerPressed || c.squeezePressed,
        hasSurfacePose,
        hitSurfacePose,
        (c.triggerPressed || c.squeezePressed) ? 1.f : 0.f,
        c.aimRay.origin,
        c.aimRay.dir,
    };

    if (hitBarWin != WindowId::None) hoveredGrabWin_ = hitBarWin;

    if (!activeDrag_.active) {
      if (trigDown && hitResizeWin != WindowId::None) {
        const int wIdx = static_cast<int>(hitResizeWin);
        activeDrag_ = {true, true, hitResizeWin, SourceType::Controller, i, {}, bestT,
                       win_[wIdx].widthM, 0.f, win_[wIdx].worldPose};
        activeGrabWin_ = hitResizeWin;
        continue;
      }
      const bool startMove =
          (trigDown && (hitBarWin != WindowId::None || hitPanelWin == WindowId::Video ||
                        hitPanelWin == WindowId::Stats)) ||
          (gripDown && (hitBarWin != WindowId::None || hitPanelWin != WindowId::None));
      if (startMove) {
        const WindowId targetWin =
            hitBarWin != WindowId::None ? hitBarWin
            : (hitPanelWin != WindowId::None ? hitPanelWin : WindowId::Video);
        const Pose wp = win_[static_cast<int>(targetWin)].worldPose;
        const Vec3 anchor = c.aimRay.origin + c.aimRay.dir * bestT;
        activeDrag_ = {true, false, targetWin, SourceType::Controller, i, wp.pos - anchor, bestT,
                       win_[static_cast<int>(targetWin)].widthM, 0.f, wp};
        activeGrabWin_ = targetWin;
        continue;
      }
    }

    if (hitPanelWin == WindowId::Settings) {
      if (trigDown) {
        ctrlUi_[i].down = true;
        ctrlUi_[i].dragging = false;
        ctrlUi_[i].downU = hitU;
        ctrlUi_[i].downV = hitV;
        ctrlUi_[i].lastU = hitU;
        ctrlUi_[i].lastV = hitV;
        events.push_back({UiAction::Down, hitU, hitV, 0.f});
      } else if (ctrlUi_[i].down && c.triggerPressed) {
        if (ctrlUi_[i].dragging ||
            panelPixelDist(ctrlUi_[i].downU, ctrlUi_[i].downV, hitU, hitV) >= kRayTapDeadzonePx) {
          ctrlUi_[i].dragging = true;
          ctrlUi_[i].lastU = hitU;
          ctrlUi_[i].lastV = hitV;
          events.push_back({UiAction::Move, hitU, hitV, 0.f});
        }
      } else if (!ctrlUi_[i].down) {
        ctrlUi_[i].lastU = hitU;
        ctrlUi_[i].lastV = hitV;
        events.push_back({UiAction::Hover, hitU, hitV, 0.f});
      }
      if (std::fabs(c.thumbY) > 0.15f) {
        events.push_back({UiAction::Scroll, hitU, hitV, c.thumbY * dtSec * 6.0f});
      }
    }
    if (trigUp && ctrlUi_[i].down) {
      const float relU = ctrlUi_[i].dragging ? ctrlUi_[i].lastU : ctrlUi_[i].downU;
      const float relV = ctrlUi_[i].dragging ? ctrlUi_[i].lastV : ctrlUi_[i].downV;
      events.push_back({UiAction::Up, relU, relV, 0.f});
      ctrlUi_[i].down = false;
      ctrlUi_[i].dragging = false;
    }
  }

  return events;
}

}  // namespace maburquest

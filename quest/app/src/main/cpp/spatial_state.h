#pragma once

#include <array>
#include <cstdint>
#include <vector>

#include "math_3d.h"

namespace maburquest {

enum class WindowId { None = -1, Video = 0, Settings = 1, Stats = 2 };

enum class UiAction { Down = 0, Move = 1, Up = 2, Hover = 3, Scroll = 4 };

struct UiPointerEvent {
  UiAction action = UiAction::Move;
  float u = 0.f;  // [0, 1] left -> right
  float v = 0.f;  // [0, 1] top -> bottom
  float scrollY = 0.f;
};

struct HandInput {
  bool tracked = false;
  Vec3 indexTip{};
  Vec3 thumbTip{};
  Vec3 pinchMid{};
  Ray aimRay{};
  bool aimValid = false;
  bool pinch = false;
  bool grab = false;
  bool dominant = false;
  float pinchStrength = 0.f;
  float handScale = 1.f;
  std::array<Vec3, 26> joints{};
  std::array<Pose, 26> jointPoses{};
};

struct ControllerInput {
  bool tracked = false;
  Ray aimRay{};
  bool triggerPressed = false;
  bool squeezePressed = false;
  float thumbX = 0.f;
  float thumbY = 0.f;
  bool toggleSettingsPressed = false;  // B or Y button
  bool exitGogglesHeld = false;        // Y/B hold helper
};

struct WindowSpec {
  Pose worldPose{};
  Pose gogglesPose{};
  float widthM = 1.92f;
  float aspect = 16.f / 9.f;  // width / height
  float heightM() const { return widthM / aspect; }
};

struct RayVisual {
  bool active = false;
  Vec3 start{};
  Vec3 end{};
  bool hit = false;
  bool pressed = false;
  bool hasSurfacePose = false;
  Pose surfacePose{};
  float pinchStrength = 0.f;
  Vec3 visualStart{};
  Vec3 aimDir{0.f, 0.f, -1.f};
};

struct PokeFeedback {
  bool active = false;
  bool touching = false;
  Vec3 tipWorld{};
  float u = 0.f;
  float v = 0.f;
  float distM = 0.f;
};

class SpatialState {
 public:
  SpatialState();

  void setFpvGogglesMode(bool enabled);
  bool fpvGogglesMode() const { return fpvGoggles_; }

  void setScreenWidth(float widthM);
  float screenWidth() const { return win_[0].widthM; }

  void setGogglesFovDeg(float fovDeg);
  float gogglesFovDeg() const { return gogglesFovDeg_; }

  void setSettingsVisibleInGoggles(bool visible) { settingsVisibleInGoggles_ = visible; }
  bool settingsVisibleInGoggles() const { return settingsVisibleInGoggles_; }

  void setHandTrackingEnabled(bool enabled);
  bool handTrackingEnabled() const { return handTrackingEnabled_; }

  void setDisableHandsWhenArmed(bool enabled);
  bool disableHandsWhenArmed() const { return disableHandsWhenArmed_; }

  void setLinkStatsFloating(bool visible);
  bool linkStatsFloating() const { return linkStatsFloating_; }

  void setDroneArmed(bool armed);
  bool droneArmed() const { return droneArmed_; }

  bool handsAllowed() const {
    return !fpvGoggles_ && handTrackingEnabled_ && !(disableHandsWhenArmed_ && droneArmed_);
  }

  void recenter(const Pose& headPose);
  void ensureInitialized(const Pose& headPose);

  // Advances interactions and produces UI pointer events for the Settings panel.
  std::vector<UiPointerEvent> update(
      float dtSec, const Pose& headPose, const std::array<HandInput, 2>& hands,
      const std::array<ControllerInput, 2>& controllers);

  Pose activePose(WindowId id) const;
  float activeWidthM(WindowId id) const;
  float activeHeightM(WindowId id) const;
  bool isWindowVisible(WindowId id) const;

  const std::array<RayVisual, 2>& controllerRays() const { return controllerRays_; }
  const std::array<RayVisual, 2>& handRays() const { return handRays_; }
  const std::array<HandInput, 2>& renderHands() const { return renderHands_; }
  const std::array<PokeFeedback, 2>& pokeFeedback() const { return pokeFeedback_; }
  WindowId hoveredGrabWindow() const { return hoveredGrabWin_; }
  WindowId activeGrabWindow() const { return activeGrabWin_; }
  bool tabletBezelHovered() const { return tabletBezelHovered_; }
  bool tabletBezelGrabbed() const {
    return activeDrag_.active && activeDrag_.win == WindowId::Settings &&
           activeDrag_.directNearGrab;
  }
  WindowId resizeHoveredWindow() const { return resizeHoveredWin_; }
  WindowId activeResizeWindow() const {
    return (activeDrag_.active && activeDrag_.resize) ? activeDrag_.win : WindowId::None;
  }
  bool videoResizeHovered() const { return resizeHoveredWin_ == WindowId::Video; }
  bool videoResizeActive() const { return activeResizeWindow() == WindowId::Video; }

 private:
  enum class SourceType { None, Hand, Controller };
  struct DragState {
    bool active = false;
    bool resize = false;
    WindowId win = WindowId::None;
    SourceType srcType = SourceType::None;
    int srcIdx = -1;
    Vec3 offsetFromPointer{};
    float grabDist = 1.5f;
    float startWidthM = 1.92f;
    float startDist = 0.f;
    Pose startPose{};
    bool directNearGrab = false;
    Vec3 grabStartHandPos{};
    float grabStartDist = 1.5f;
    Pose tabletInHand{};
  };

  struct RayUiState {
    bool down = false;
    bool dragging = false;
    float downU = 0.f;
    float downV = 0.f;
    float lastU = 0.f;
    float lastV = 0.f;
    bool hasSmooth = false;
    float smoothU = 0.f;
    float smoothV = 0.f;
    bool prePinchLocked = false;
    float anchorU = 0.f;
    float anchorV = 0.f;
  };

  struct PokeState {
    bool touching = false;
    bool dragging = false;
    float downU = 0.f;
    float downV = 0.f;
    float lastU = 0.f;
    float lastV = 0.f;
    float lastY = 0.f;
    bool wasHover = false;
    bool hasSmooth = false;
    float smoothU = 0.f;
    float smoothV = 0.f;
  };

  void updateGogglesLayout();
  void cancelAllInteractions(std::vector<UiPointerEvent>& events);
  bool hitWindowPanel(WindowId id, const Pose& pose, float w, float h, const Ray& ray,
                      float& outT, float& outU, float& outV) const;
  bool projectOntoWindowPlane(const Pose& pose, float w, float h, const Ray& ray,
                              float& outT, float& outU, float& outV) const;
  bool hitGrabBar(WindowId id, const Pose& pose, float w, float h, const Ray& ray,
                  float& outT) const;
  bool hitWindowResizeCorner(const Pose& pose, float w, float h, const Ray& ray, float& outT) const;

  bool initialized_ = false;
  bool fpvGoggles_ = false;
  bool settingsVisibleInGoggles_ = true;
  bool handTrackingEnabled_ = true;
  bool disableHandsWhenArmed_ = true;
  bool linkStatsFloating_ = false;
  bool droneArmed_ = false;
  float gogglesFovDeg_ = 62.f;

  std::array<WindowSpec, 3> win_{};
  DragState activeDrag_{};

  std::array<PokeState, 2> poke_{};
  std::array<RayUiState, 2> ctrlUi_{};
  std::array<RayUiState, 2> handUi_{};
  std::array<bool, 2> prevCtrlTrigger_{};
  std::array<bool, 2> prevCtrlSqueeze_{};
  std::array<bool, 2> prevHandPinch_{};
  std::array<bool, 2> prevHandGrab_{};
  std::array<bool, 2> prevBezelGrip_{};
  std::array<bool, 2> prevToggleBtn_{};
  int activeHandIdx_ = 1;
  bool activeHandInitialized_ = false;
  int activePokeHand_ = -1;
  float gogglesExitHoldSec_ = 0.f;

  std::array<RayVisual, 2> controllerRays_{};
  std::array<RayVisual, 2> handRays_{};
  std::array<HandInput, 2> renderHands_{};
  std::array<PokeFeedback, 2> pokeFeedback_{};
  WindowId hoveredGrabWin_ = WindowId::None;
  WindowId activeGrabWin_ = WindowId::None;
  bool tabletBezelHovered_ = false;
  WindowId resizeHoveredWin_ = WindowId::None;
};

}  // namespace maburquest

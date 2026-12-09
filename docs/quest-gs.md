# MaburXR — mabur ground station for Meta Quest 2 / 3 / 3S

`quest/` builds a native Android + OpenXR APK (`com.mabur.quest`) that hosts
the shared in-process engine from `gs/src` (`gs/engine_sources.cmake`) —
`maburgs::GsEngine` in GS mode, `maburgs::Spotter` in Spotter mode — inside
Meta Horizon OS, pairing native async NDK `AMediaCodec`
HEVC decoding with the `web/ui/` Svelte settings panel.

## Modes and interaction

### Passthrough mode (default)

Opens an `XR_FB_passthrough` mixed-reality session with world-anchored
`XrCompositionLayerQuad` windows in `LOCAL` space:

1. **FPV Video Screen** (`1920×1080` swapchain): receives decoded H.265 frames
   directly from `NativeHevcDecoder` (`AMediaCodec` async callback mode using
   Qualcomm low-latency decoder tuning keys such as
   `c2.qti.hevc.decoder.low_latency`, `low-latency`, and
   `vendor.qti-ext-dec-low-latency.enable`).
   - When **Colour correction** is **off**, frames render zero-copy straight
     from the decoder into a direct `XR_KHR_android_surface_swapchain` video
     quad with the MSP DisplayPort OSD composited in a separate on-demand
     transparent quad above it.
   - When **Colour correction** is **on**, frames late-latch through a
     `SurfaceTexture` (`gl_renderer.cpp`) applying `kColorTrans3` and the
     bundled `fonts/*.png` OSD grid.
2. **Settings Sidepane** (`920×1840` `XR_KHR_android_surface_swapchain`): hosts
   the `web/ui/` Svelte app (`?quest=1`) inside a `VirtualDisplay` +
   `Presentation` `WebView` with **Stats**, **Config**, **VTX**, **Debug**,
   **Recordings**, **Connect/Disconnect**, **Record**, and the **FPV Goggles
   Mode** switch.

Both windows support **hand tracking** (`XR_EXT_hand_tracking`) and **Quest
Touch controllers**:

- **Touch / poke settings with fingers**: touching the Settings Sidepane with
  an index fingertip sends real touch down/move/up events to buttons, toggles,
  sliders, and scrollable lists (`SpatialState`, `SettingsPanelView`).
- **Move and resize windows**: pinch and drag the bottom grab bar beneath
  either window (or grab the video screen directly) with hands or controller
  trigger/grip. Pinch or trigger-drag the bottom corner handles on the video
  screen to resize it, or push/pull distance and width with the controller
  thumbstick while dragging.
- **In-DOM dropdowns**: `<select>` controls open as an in-panel touch sheet so
  selections work inside the spatial `VirtualDisplay` without OS dialogs.
- **Auto-disable hands when armed**: Enabled by default in **Config → Quest
  Spatial Display**. Reads the FC arm state from the stats line's
  `drone.armed` (requires `MSP_ENABLE = 1`) and pauses hand
  tracking automatically while armed (releasing any open pinch/poke) so holding
  a radio transmitter never triggers false pinches or pokes; hand tracking resumes
  on disarm or disconnect. A manual **Hand tracking** On/Off toggle is also
  provided.

### FPV Focus mode

Tapping **FPV Focus** in the sidepane header (or **Enter FPV Focus** in Config → Quest Spatial Display):

- Pauses `XR_FB_passthrough` and sets `XR_ENVIRONMENT_BLEND_MODE_OPAQUE` for a
  pure black (`#000000`) surround, hiding the Settings Sidepane and disabling
  hands and controller rays so stereo eye projection rendering is skipped.
- Locks the Video Screen in `VIEW` space aligned with the headset orientation
  at the configured FOV (`35°`–`95°`, default `62°`).
- Keeps Link Stats visible according to your chosen **Link stats** mode: if
  **FPV feed** is selected, the two-row HUD bar stays overlaid on the FPV quad;
  if **Separate screen** is selected, the floating stats quad stays head-locked
  directly beneath the FPV screen in `VIEW` space.
- Exits back to Passthrough mode (restoring and recentering your world-anchored
  windows) when you press **B** on the right controller or reset/recenter your
  view in Horizon OS (`XR_TYPE_EVENT_DATA_REFERENCE_SPACE_CHANGE_PENDING`).

## Radio sources

Meta Quest Browser blocks WebUSB; running natively as an APK unlocks direct USB
adapters alongside the CPE510 relay:

- **USB-C Wi-Fi dongle**: Android `UsbManager` requests permission for
  supported Realtek/TP-Link cards (`0bda:a81a`, `0bda:881a`, `0bda:8812`,
  `0bda:c812`, `2357:011e`, `2357:0120`, `2357:0122`) and passes the
  `UsbDeviceConnection` file descriptor (one `RadioFrontend` per fd: GS mode
  takes every fd plus the relay, the spotter the first fd or the relay) to
  `RadioFrontend::Cfg::usb_fd`, which
  wraps it via `libusb_wrap_sys_device` with
  `LIBUSB_OPTION_NO_DEVICE_DISCOVERY` (`gs/src/radio_frontend.cpp`). Use a
  powered USB-C OTG hub for high-draw adapters. Cards are granted one at a
  time, one permission dialog per card not yet permitted (the spotter asks
  only until it has one); a card you deny is skipped. A granted card that
  fails to open fails the session with an error naming it (`USB card N ...`).
  A card pulled mid-session stays dropped until the next Connect.
- **CPE510 relay**: connects over native UDP (`RemoteCard` +
  `open_udp_transport`, default port `8310`).

## Low-latency pipeline

- **Native async decode thread**: `NativeHevcDecoder` (`hevc_decoder.cpp`) runs
  at elevated scheduling priority (`nice -16`) with NDK asynchronous callbacks so
  decoded buffers are released to display immediately upon completion rather than
  waiting for the next access unit.
- **OpenXR timing & phase lock**: `XrApp` requests `SUSTAINED_HIGH` CPU/GPU
  clocks via `XR_EXT_performance_settings`, matches the display refresh rate via
  `XR_FB_display_refresh_rate` (preferring an integer multiple of the measured
  source FPS up to `120 Hz`), and uses `XR_KHR_convert_timespec_time` to feed
  measured scanout margins into `maburplay::PhaseDriver`
  (`gs/player/src/phase_driver.h`).
- **Decoupled DVR**: `AsyncDvr` (`quest_gs_engine.cpp`) writes local `.mp4`
  recordings (`mabur::RawDvr`) on a dedicated background thread so disk I/O
  never stalls radio ingest or decoding.

## Local DVR

Local `.mp4` recordings write through `mabur::RawDvr` to the app's external
movies directory (`Movies/mabur/` inside app storage) and appear under
**Config → Recordings**.

## Future optimizations & parity

- **Sub-frame / slice-level decode**: submitting individual HEVC slices with
  `AMEDIACODEC_BUFFER_FLAG_PARTIAL_FRAME` (`slices > 1`) can further cut
  decode latency by starting VPU macroblock reconstruction before the entire
  access unit arrives over RF, pending hardware validation on Quest `c2.qti`
  decoders.
- **SBC feature parity**: remaining gaps relative to the Radxa/OPi SBC ground
  station (`maburgs` + `maburplay`) are tracked in
  [docs/maburxr-parity.md](maburxr-parity.md).

## Build and sideload

Requires Android SDK 34, NDK `27.3.13750724`, CMake `3.22.1`, Node 22, JDK 17,
and initialized submodules (`third_party/mabur` and
`third_party/mabur/third_party/devourer`):

```sh
git submodule update --init --recursive
npm ci --prefix web/ui
cd quest
gradle assembleDebug
adb install -r app/build/outputs/apk/debug/app-debug.apk
```

A self-contained build environment is provided in [quest/Dockerfile](quest/Dockerfile):

```sh
docker build -t mabur-quest-builder -f quest/Dockerfile quest
docker run --rm -v "$PWD:/work" -w /work/quest mabur-quest-builder \
  gradle assembleDebug
```

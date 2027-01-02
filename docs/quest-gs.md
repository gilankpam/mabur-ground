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
   the `web/ui/` Svelte app, built `--mode quest` and mounted as
   `QuestApp.svelte`, inside a `VirtualDisplay` + `Presentation` `WebView` with **Stats**, **Config**, **VTX**, **Debug**,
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
  `drone.armed` (requires `MSP_ENABLE = 1`; read from the 1 s stats line, so
  it reacts within about a second of arming) and pauses hand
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
  takes every fd plus the relay when one is set, and a relay-only session is
  fine; the spotter takes the first fd, or only the relay, with no USB
  prompt, when one is set) to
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

Local `.mp4` recordings write through `mabur::RawDvr` (alongside companion
`.osd` DisplayPort and `.srt` link-telemetry sidecar files via
`mabur::RawSidecar`) to the app's external movies directory (`Movies/mabur/`
inside app storage), publish together (along with burned/screen `quest-*.mp4`
recordings) to `Download/MaburXR` via `MediaStore.Downloads` so all files stay
in one folder under Android scoped storage, and appear under
**Config → Recordings**.

**Record on arm** and **Stop after disarm** (`At once` / `5 s` / `10 s` /
`30 s`) run in the page (`lib/arm_record.mjs`), on `drone.armed` from the 1 s
stats line.

## Stats, calibration and the drone

- **Stats**: the engine builds the sideport line (`StatsExporter`) plus its own
  extras once a second; the UI flattens it through `view.js` `flatten()`, and
  the HUD shows the last 1 s snapshot.
- **Calibration**: start/abort go through `CalControl::apply`, so errors read
  in `CalControl`'s wording; `cal.log` is written by the engine.
- **Drone OTA**: the VTX tab's OTA panel updates the drone over the MAVLink
  tunnel. **Stable** is the drone release this build pairs with
  (`BuildConfig.DRONE_PAIR`, from `tools/release.py drone-pair`); a drone
  newer than the paired minor is refused. When the pairing is empty (the
  build's contract has no drone release yet) Stable is unavailable and
  **Snapshot** is the source.

## What the Quest does not do

Against the SBC ground station (`maburgs` + `maburplay`):

- **Streamed decode**: whole access units only; no row-slice submission
  (`StreamFeeder` / `FeedLoop`).
- **Frame regulator**: no capture-time pacing (`FrameRegulator`); the camera
  `PhaseLock` and immediate codec release do the smoothing.
- **Display LUT / CTM**: OpenXR has no scanout hook, so **Colour correction**
  is a GLES shader pass instead of zero-copy.
- **Live GS config**: link keys apply on the next Connect (an overlay TOML);
  there is no `:8402` live apply.
- **Live channel picker**: the channel set is chosen before Connect; no
  per-member NHM bars or `observe` lease.
- **USB hotplug recovery**: a pulled card stays dropped until Connect.
- **MSP OSD toggle and scale mode**: the OSD always scales to the video rect.
- **In-view mismatch banner**: the camera/panel-rate and MAVLink-heartbeat
  banners are not drawn over the video.
- **`dvr.autostart`**: recording starts on the button or on arm, never on
  first video; one target at a time unless `both` is chosen.
- **In-headset playback**: tapping a recording copies its location; there is
  no player.
- **MAVLink UDP endpoint**: no `:14550` bridge for a GCS app.
- **Session logs**: no debug-log session directory (`flight.jsonl`,
  `ctl/probe/fec/au/scan/lat/reg.log`) and no `:8300` stats port for
  `maburtop`.
- **Windowed stage latency**: the HUD shows windowed e2e `p50`/`p99`; the
  Debug tab's per-stage table shows a single sample.
- **Physical buttons, DRM modes, `display.refresh_sync`, `gs-upgrade`**: not
  applicable; Touch controllers and hands, OpenXR refresh-rate matching and
  an APK take their place.


## Build and install

Use the Nix shell (Android SDK 34, NDK `27.3.13750724`, CMake `3.22.1`,
Node 22, JDK 17, Gradle, `adb`):

```sh
git submodule update --init --recursive
git -C third_party/mabur fetch --tags --force origin '+refs/heads/master:refs/remotes/origin/master'
nix-shell quest/shell.nix --run 'npm ci --prefix web/ui && cd quest && gradle installDebug'
```

`installDebug` builds and installs on the attached headset (developer mode and
USB debugging on); `assembleDebug` only builds
(`quest/app/build/outputs/apk/debug/app-debug.apk`). The build needs mabur's
tags in the submodule to compute the drone pairing, hence the fetch.

[quest/Dockerfile](../quest/Dockerfile) is the alternative:

```sh
docker build -t mabur-quest-builder -f quest/Dockerfile quest
docker run --rm -v "$PWD:/work/mabur-ground" -w /work/mabur-ground/quest mabur-quest-builder \
  sh -c "git config --global --add safe.directory '*' && \
         npm ci --prefix ../web/ui && \
         git -C ../third_party/mabur fetch --tags --force origin '+refs/heads/master:refs/remotes/origin/master' && \
         gradle assembleDebug"
```

## APK sources and signing

- Both the `snapshot` pre-release and permanent `v*` releases carry a
  release-signed `mabur-ground-quest-<version>.apk`, built by `firmware.yml`
  through the reusable `quest.yml` ([releases.md](releases.md)).
- A PR run attaches a debug-signed APK as an artifact. The two signatures
  differ: switching between a PR APK and a snapshot or release APK needs an
  uninstall.

Release signing reads four repository secrets: `QUEST_KEYSTORE_B64`,
`QUEST_KEYSTORE_PASSWORD`, `QUEST_KEY_ALIAS`, `QUEST_KEY_PASSWORD`. Create the
key once:

```sh
keytool -genkeypair -v -keystore quest.jks -keyalg RSA -keysize 4096 -validity 10000 -alias mabur-quest
base64 -w0 quest.jks | gh secret set QUEST_KEYSTORE_B64
gh secret set QUEST_KEYSTORE_PASSWORD
gh secret set QUEST_KEY_ALIAS
gh secret set QUEST_KEY_PASSWORD
```

Back the key up: a lost key means every user uninstalls to update.

### SideQuest

Each `v*` release can automatically update a SideQuest listing by calling
SideQuest's `version-webhook` endpoint with the release APK's download URL and
the `versionCode` baked into the APK (`aapt2 dump badging`).

One-time setup:

1. Create the listing in SideQuest App Studio for `com.mabur.quest`
   (**MaburXR**).
2. In **Distribution**, copy the GitHub releases webhook URL
   (`https://sdq.st/release-webhook/<TOKEN>`). **Do not** add it as a
   repository-level GitHub Releases webhook: the rolling `snapshot` pre-release
   and kernel pre-releases would trigger it.
3. Save the token (or the full `sdq.st` webhook URL — `tools/release.py
   sidequest` extracts the token segment) as a repository secret:

   ```sh
   gh secret set SIDEQUEST_WEBHOOK_TOKEN
   ```

When `SIDEQUEST_WEBHOOK_TOKEN` is unset, `firmware.yml` skips the SideQuest
step without failing the release. To replay or test an update by hand:

```sh
SIDEQUEST_WEBHOOK_TOKEN=<token> python3 tools/release.py sidequest \
  --version-code <versionCode> \
  --apk-url https://github.com/<owner>/<repo>/releases/download/<tag>/mabur-ground-quest-<tag>.apk \
  --token-env SIDEQUEST_WEBHOOK_TOKEN
```

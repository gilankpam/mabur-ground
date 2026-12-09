# MaburXR feature parity with the SBC ground station

This page tracks the features present in the Linux SBC ground station
(`maburgs` + `maburplay` on Radxa Zero 3W / RK3566 and Orange Pi Zero 2W) that
are not yet implemented in **MaburXR** (`quest/`).

MaburXR hosts the shared in-process engine from `gs/src`
(`gs/engine_sources.cmake`): `maburgs::GsEngine` in GS mode and
`maburgs::Spotter` in Spotter mode, giving it parity with the SBC/web core
engine on multi-card adaptive ladder
control, software NACK, `ChannelCore` boot selection and in-flight hopping,
`AutoWalls` / `WidthReconciler`, slice salvage, `ParamHost` VTX configuration,
MSP DisplayPort OSD rendering, the SBC two-row Link Stats bar + top-right
`● REC` overlay (`GsCompactBar`, composited on the FPV screen, burned into OSD
DVR, and optionally shown on a standalone movable floating screen),
`kColorTrans3` colour correction, raw fMP4 DVR, `maburcal` RF power/capacity
calibration (`CalSession` + `CalLog`), camera-side `PhaseLock`, and `120 Hz`
OpenXR refresh rate matching.

## Summary

| Area | Missing in MaburXR | SBC implementation | Priority |
|---|---|---|---|
| **Drone OTA updates** | Implemented (`GsCore` `update_only` lane for `VERSION_MISMATCH`, `DroneIdent`, `UpdateClient`, GitHub `v0.4.x` / `snapshot` check + SHA-256 verify in `DroneOtaManager.kt`, VTX `OtaPanel`) | `DroneIdent`, `vrx.update_ctx()` update-only lane, `UpdateClient` MAVLink FTP + trial/rollback, `UpgradeFlow` | High (Done) |
| **Decode layers** | Implemented (`NativeHevcDecoder` queues and decodes both `sid == 0` base and `sid == 1` enhancement AUs once armed on a clean `sid == 0` IRAP) | `AuRouter` decodes both `sid 0` and `sid 1` once armed | High (Done) |
| **Decode safety** | Implemented (`NativeHevcDecoder` drops non-decodable `!complete && !salvaged` AUs and flushes/disarms + requests IDR if a queued base-layer AU is evicted) | `AuRouter` drops non-decodable AUs before `submit_au` (`au_decodable`) | High (Done) |
| **Latency stats** | `LatTracker`-style windowed `p50`/`p99` e2e feeds the Link Stats bar (`quest_gs_engine.cpp`); the Debug tab segment table still shows single-sample (`n = 1`) latency (`buildQuestVideoJson`) | Windowed `p50`/`p99`/`max` by e2e frame (`LatTracker`, `lat_tracker.h`) | Medium |
| **Streamed decode** | Whole-AU submission only | Row-slice streamed decode (`StreamFeeder` / `FeedLoop`, `AU ring v4`) | Medium |
| **Multi-card diversity** | GS mode: every granted USB card plus the CPE510 relay in one roster (`CardRoster`); a pulled USB card stays dropped. Spotter: one radio | Multi-card USB + `RemoteCard` RX/TX diversity, dedicated `InflightScout` | Medium |
| **Live config** | Settings edits require disconnect/reconnect for GS link keys | Live UDP apply without link reset (`GsConfigControl` + `ChannelCore` live sets) | Medium |
| **Live channel picker** | Static channel-set chips before Connect | Per-member NHM clean-air bars, HT40 pairs, `observe` measuring lease | Medium |
| **DVR robustness** | Single target at a time (`gs` or `vtx`) unless `both` selected in config; **Record on arm** + **Stop after disarm** (`0`/`5`/`10`/`30 s`) wired in Quest DVR; no `dvr.autostart` | `dvr.autostart`, `dvr.record_on_arm` + `dvr.disarm_stop_s` (`ArmRecord`), simultaneous `dvr.target = "both"`, `RawDvr` resolution rolling | Medium |
| **Burned DVR** | Hardware H.265/H.264 `BurnedDvrRecorder` burns video + MSP OSD + `GsCompactBar` link stats + `● REC` + `colortrans` to MP4, and `Passthrough record` captures headset POV | Hardware H.265 re-encode with burned OSD, `colortrans`, scaling (`BurnRecorder`) | Low |
| **MAVLink UDP** | Internal `ParamClient` only (`MavTunnel` not exposed to network) | UDP GCS bridge on `:14550` (`MavEndpoint`) | Low |
| **Explicit armed flag** | Implemented (the stats line's `drone.armed`, read through `view.js` `flatten()` as `drone_armed`, driving hand auto-disable without `drone_lp` fallback and **Record on arm**) | `mabur#151` + `mabur-ground#13` (`drone.armed` / `dvr.record_on_arm`) | Medium (Done) |
| **Session logs & top** | Logcat + `cal.log` only | `DebugSession` logs (`flight.jsonl`, `ctl/probe/fec/au/scan/lat/reg.log`) + `:8300` stats port for `maburtop.py` | Low |

---

## Detailed gap breakdown

### 1. Video decoding, latency & display

- **Enhancement-layer (`sid == 1`) decoding (Implemented)**: `NativeHevcDecoder`
  (`quest/app/src/main/cpp/hevc_decoder.cpp`) arms strictly on complete,
  non-salvaged `sid == 0` IRAPs and decodes both base (`sid == 0`) and
  enhancement (`sid == 1`) AUs, matching `AuRouter` (`gs/player/src/au_router.cpp`).
- **Truncated-AU guard & base-layer eviction safety (Implemented)**:
  `NativeHevcDecoder` rejects all `!complete && !salvaged` AUs both before and
  after arming; if the 6-AU input queue fills, enhancement (`sid == 1`) AUs are
  evicted first or dropped if full of `sid == 0` frames, and any forced base
  drop flushes pending frames, disarms until a clean `sid == 0` IRAP, and
  requests an IDR so nothing decodes against a missing reference.
- **Sub-frame / slice-level streamed decode**: `maburplay` streams individual
  NAL row slices as they finish FEC recovery via `StreamFeeder` / `FeedLoop`
  and shared-memory AU ring v4. MaburXR submits whole completed AUs; adding
  `AMEDIACODEC_BUFFER_FLAG_PARTIAL_FRAME` slice submission with `VENC_SLICES > 1`
  is pending on-device Quest `c2.qti` validation (`docs/quest-gs.md`).
- **Capture-time pacing (`FrameRegulator`)**: `maburplay` smooths jitter spikes
  with configurable capture-time scheduling (`regulate_ms`, `sched_cap_ms`,
  `vsync_lead_ms`) to eliminate repeat/skip judder near vblank. MaburXR relies
  purely on camera-side `PhaseLock` + `AMediaCodec` immediate release.
- **Zero-copy `colortrans`**: On RK3566 (`CUBIC_LUT`) and H618 (`CTM`),
  `colortrans` runs in display scanout hardware at zero GPU cost. On Quest,
  OpenXR exposes no display LUT/CTM hook, so enabling **Colour correction**
  falls back to the `SurfaceTexture` GLES3 shader pass (`gl_renderer.cpp`)
  instead of the zero-copy `XR_KHR_android_surface_swapchain` direct path.

### 2. Radio, multi-card diversity & live link control

- **Multi-card RX/TX diversity & background scouting**: `maburgs` combines
  multiple USB Wi-Fi adapters and CPE510 `RemoteCard` relays (`Aggregator`,
  `TxSelector`), keeping a dedicated non-TX `InflightScout` scanning clean
  candidates continuously with zero airtime interruption (`docs/inflight-channel-hop.md`).
  MaburXR binds one radio (`usb_fd` or one CPE510 relay) per session, so
  in-flight scanning pauses home reception briefly (~75 ms/s during channel-set
  sweeps).
- **Live GS config updates & live 20↔40 MHz width flips**: `maburgs` supports
  changing `radio.channel` (pin or `"auto"`), `link.ladder`,
  `link.static_mcs`/`bw`/`overhead`, `link.nack.enable`, `msp.enable`, and
  `debug_log.enable` live over `:8402` (`docs/gs-live-config.md`) without
  tearing down the session, including atomic card retuning when width changes.
  MaburXR writes an overlay TOML consumed only when pressing **Connect**.
- **Interactive live channel picker (`link.channel` + `observe`)**: `maburplay`'s
  `Link → Channel` menu holds an `observe` lease on `ChannelCore` while open
  and displays per-member NHM clean-air bars, age, HT40 pairs, and live pin
  relocation state (`pending` / `landed` / `failed`). MaburXR only configures
  the channel set pre-connect and shows the active channel readout.
- **USB hotplug auto-recovery**: `maburgs` monitors USB attach/loss and reopens
  lost adapters automatically; MaburXR requires stopping and re-pressing
  **Connect** if a USB-C dongle is bumped or resets.

### 3. On-screen overlays & in-flight UX

- **Compact GS Link Stats Bar & floating Link Stats screen**: Implemented using `GsCompactBar` + `GsFont` (`gs_osd.gfont`) + `GsDraw` in `GlRenderer`, switched via a mutually-exclusive **Link stats** mode selector (`Off` | `FPV feed` | `Separate screen`, defaulting to `FPV feed`) under **Config → Quest Spatial Display**:
  - **`FPV feed`**: composites the exact SBC two-row HUD bar (channel, MCS/width, airtime, RSSI, SNR, drone SoC temp, uplink %, bitrate, decoded resolution, fps, jitter, `p50`/`p99` latency, pre/post-FEC loss) and top-right `● REC mm:ss` dot directly over the FPV screen and automatically burns it into **Burn-in OSD DVR**.
  - **`Separate screen`**: places the Link Stats bar on a standalone world-anchored OpenXR spatial quad (`WindowId::Stats`) beneath the FPV screen with movable/resizable grab bar and corner handles.
- **MSP OSD toggle & scaling mode**: `maburplay` exposes independent `osd.enable`
  (`osd.fc`), `osd.gs.enable`, and `osd.scale` (`sharp` pixel-grid vs `fill`)
  controls; MaburXR always draws MSP OSD scaled to the video rect whenever loaded.
- **In-view mismatch banner & coupled alerts**: `maburplay` surfaces a top
  banner on camera/panel rate mismatch (`≠ camera`) and missing MAVLink
  heartbeat directly over the video view even when the menu is closed.
- **Explicit `armed` flag in `Telem::flags` (`mabur#151` + `mabur-ground#13`)**:
  Merged into `master` (`1671d8b`). The sideport line carries the FC arm state as `drone.armed` (in both GS and Spotter modes). `QuestGsEngine` drives hand-tracking auto-disable solely from that explicit flag while holding the last known state across brief telemetry dropouts (without using `drone_lp` / `LOWPWR_ENABLE = 1` fallback), and `ArmRecord` (`web/ui/src/lib/arm_record.mjs`) + the **Quest DVR** tablet controls (**Record on arm** + **Stop after disarm** `At once` / `5 s` / `10 s` / `30 s`) match `maburplay`'s `dvr.record_on_arm` / `dvr.disarm_stop_s` semantics.

### 4. DVR & recording

- **Burned DVR (`dvr.mode = "burned"`)**: `BurnRecorder` (`gs/player/src/burn_recorder.cpp`)
  runs a GLES + hardware H.265 encoder pipeline to bake the MSP OSD, GS bar,
  `colortrans`, and scaling (`dvr.burned.size`, `bitrate_kbps`, `every`) into
  `.mp4` files. MaburXR implements hardware-accelerated burned-OSD DVR via
  `BurnedDvrRecorder` + `GlRenderer`'s EGL surface (`Burn OSD`, enabled by default
  under Config -> `DVR burn-in OSD`, burning decoded video + MSP OSD + SBC
  Link Stats bar + `● REC` + `colortrans`), raw H.265 fMP4 capture via
  `AsyncDvr` (`Raw H.265`, with `RawDvr::set_next_sink` resolution rolling), and
  headset POV recording via **Passthrough record** (`QuestRecorderService` /
  `MediaProjection`), all saved to `Oculus/VideoShots/MaburXR` (with automatic
  fallback to `Movies/MaburXR` if Scoped Storage restricts `Oculus/`).
- **DVR autostart (`dvr.autostart`)**: On the SBC, DVR can start automatically as soon as video
  arrives; MaburXR starts DVR on button press (`Start DVR`).
- **In-headset playback, export & disk headroom warning**: `LocalDvrStore`
  exports completed `.mp4` files to `Oculus/VideoShots/MaburXR` (with `Movies/MaburXR`
  fallback, visible in Quest Gallery)
  and shows storage headroom warnings in the Recordings list, while tapping an
  item copies its location instead of opening an in-app player.

### 5. Drone & system management

- **OTA drone firmware updates (`UpdateClient` / `maburup`)**: Implemented in MaburXR via `GsCore::mavlink_tunnel()` + `vrx.update_ctx()` cross-version `update_only` lane (`T_MAV_UP`), `DroneIdent`, `UpdateClient` in [`quest_gs_engine.cpp`](../quest/app/src/main/cpp/quest_gs_engine.cpp), [`DroneOtaManager.kt`](../quest/app/src/main/java/com/mabur/quest/DroneOtaManager.kt) (fetching `gilankpam/mabur` `v0.4.x` / `snapshot` `.maburd` + `.sha256` releases over Quest Wi-Fi), and [`OtaPanel.svelte`](../web/ui/src/components/OtaPanel.svelte) at the top of the **VTX** tab (including a clickable `VERSION_MISMATCH` banner in `QuestSidepane`).
- **External MAVLink UDP endpoint (`[mavlink]` `:14550`)**: `GsCore` runs
  `MavTunnel`, `quest_gs_engine.cpp` only consumes `ParamHost` / `DroneIdent` /
  `UpdateClient` / `CalSession` internally and does not open a local UDP/LAN
  MAVLink server (`MavEndpoint`) for external GCS apps such as QGroundControl
  or Mission Planner.
- **Coupled VTX guards & one-tap rate fix**: `menu_tree.cpp` automatically
  couples `LOWPWR_ENABLE` ↔ `MSP_ENABLE` confirmations, clamps `REC_FPS` when
  switching camera FPS, and offers a one-tap `Fix: set camera to …` row when
  camera FPS mismatches the panel.

### 6. Observability, telemetry & logging

- **Windowed `p50`/`p99`/`max` latency telemetry**: `buildQuestVideoJson()` in
  `quest_gs_engine.cpp` reports single-frame snapshots (`n = 1`) for `decode`,
  `present`, and `capture→glass` instead of rolling `1 s` / `60 s` `LatTracker`
  percentiles (`gs/player/src/lat_tracker.h`).
- **Debug-log session directory (`DebugSession`)**: Writing per-flight
  `flight.jsonl`, `ctl.log`, `probe.log`, `fec.log`, `au.log`, `scan.log`,
  `lat.log`, and `reg.log` for offline analysis with `tools/flightreport.py`
  (`docs/observability.md`) is not wired into `QuestGsEngine`.
- **Stats UDP sideport (`:8300` / `maburtop`)**: MaburXR only forwards stats
  internally to the WebView UI, whereas `maburgs` emits `StatsExporter` `v: 1`
  JSON over UDP so `tools/maburtop.py` can monitor per-rung EWMA, `classes.*`,
  `rcf_slot`, `slice_salvage`, and latency breakdowns remotely.

---

## Platform differences (not parity gaps)

These SBC features map to Quest-native equivalents rather than missing ports:

- **Physical GPIO buttons (`[input.*]`)**: Replaced by Quest Touch controllers,
  hand tracking pinch/grab, direct fingertip poking on Settings, **B/Y** panel
  toggle, and long-press **Y** to exit FPV Goggles mode.
- **DRM/KMS modes & EDID (`screen_mode`)**: Replaced by spatial window width/FOV
  controls and OpenXR compositor refresh-rate matching (`72`–`120 Hz`).
- **VOP2 hardware `display.refresh_sync`**: RK3566 register nudge/follow does not
  apply to Meta Quest; MaburXR uses discrete OpenXR rate selection
  (`XR_FB_display_refresh_rate`) plus camera-side `PhaseLock`.
- **OS image updates (`gs-upgrade`)**: MaburXR ships as a standard Android APK
  rather than a dual-partition Buildroot rootfs image.

---

## Suggested implementation order

1. **OTA drone firmware updates (Implemented)**: Done — `drone_ident.cpp`,
   `update_client.cpp`, and `sha256.cpp` are linked in `mabur_quest_core`,
   `vrx.update_ctx()` handles `version_mismatch` recovery, and `DroneOtaManager.kt`
   + `OtaPanel.svelte` handle GitHub release check/download and 40 s trial/rollback UI.
2. **Decode completeness & safety (Implemented)**: Done — `NativeHevcDecoder`
   arms on clean `sid == 0` IRAPs, decodes both `sid == 0` and `sid == 1`,
   drops `!complete && !salvaged` AUs, and flushes/disarms + requests IDR if a
   base-layer AU is ever evicted under queue pressure.
3. **Full windowed Debug telemetry (`SegWindow` / `LatTracker`)**: Port per-segment `LatTracker` aggregation into `buildQuestVideoJson()` so the Debug tab segment table also shows rolling 1 s / 60 s `p50`/`p99`/`max` per pipeline stage.
4. **Explicit `armed` flag in `Telem::flags` (`mabur#151` + `mabur-ground#13`, Done)**: the stats line carries `drone.armed` (GS + Spotter), `QuestGsEngine` drives hand-tracking auto-disable solely from explicit FC `drone_armed` telemetry (no `drone_lp` fallback), and MaburXR implements SBC-matching **Record on arm** + **Stop after disarm** (`0`/`5`/`10`/`30 s`) via `ArmRecord`.
6. **DVR parity upgrades**: Wire `RawDvr::set_next_sink` resolution rolling,
   `dvr.autostart`, combined `gs + vtx` recording, free-storage headroom checks,
   and Android share/open intents for `.mp4` files.
7. **Live GS link controls & MAVLink UDP**: Expose live `ChannelCore` pin/ladder/NACK
   updates without disconnect, the NHM channel picker, and an optional `:14550`
   UDP MAVLink endpoint (`MavEndpoint`).
8. **Multi-card diversity & burned DVR**: Add multi-USB hub + CPE510 mixed
   roster support in `UsbCardHelper`/`QuestGsEngine`, and `AMediaCodec`
   surface-to-video encoder support for burned-OSD `.mp4` output.

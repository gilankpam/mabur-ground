<script>
  import { onMount } from 'svelte';
  import Header from './Header.svelte';
  import Sidebar from './Sidebar.svelte';
  import ConfigPanel from './ConfigPanel.svelte';
  import Recordings from './Recordings.svelte';
  import DisconnectedOverlay from './DisconnectedOverlay.svelte';
  import FsOverlay from './FsOverlay.svelte';
  import FloatStats from './FloatStats.svelte';
  import ConfigSide from './ConfigSide.svelte';
  import VtxPanel from './VtxPanel.svelte';
  import CalPanel from './CalPanel.svelte';
  import OtaPanel from './OtaPanel.svelte';
  import QuestSidepane from './QuestSidepane.svelte';
  import { ui, saveMode, reloadToConfig, relaySavedAtLoad } from '../lib/ui.svelte.js';
  import { isQuestHost, defaultQuestState, createQuestController, clampGogglesFov, QUEST_DEFAULT_FOV_DEG } from '../lib/quest_bridge.js';
  import {
    ArmRecord,
    ARM_ACTION,
    DEFAULT_DISARM_STOP_S,
    normalizeDisarmStopS,
    armStateFromCore,
    armStateMissingWarning,
  } from '../lib/arm_record.mjs';
  import { defaultCalState, formatCalReport } from '../lib/cal_view.mjs';
  import {
    defaultOtaState,
    defaultOtaCheck,
    defaultOtaDownload,
    otaProgressInfo,
  } from '../lib/ota_view.mjs';
  import { copyStatsPayload } from '../lib/logic.mjs';
  import { Session, WORKER_FAILED, isWindowWorkerFailure } from '../lib/session.js';
  import { VideoPipeline } from '../lib/video.js';
  import { Telemetry } from '../lib/telemetry.js';
  import { statsView, flatten, debugGroups, statusText, linkTag } from '../lib/view.js';
  import { recView, RecClock, formatClock } from '../lib/rec.js';
  import { sparkPoints } from '../lib/metrics.js';
  import { layoutMode, keyAction, isMobile, uiFrame } from '../lib/layout.js';
  import { connectBlocker, toOverlayToml, saveConfig, saveKey, parseKeyText,
    startChannel, loadRememberedChannel, saveRememberedChannel, pageWidth } from '../lib/config.js';
  import { radioBlocker, relayBlocker, relayTarget, relayFieldVisible, keyFingerprint, USB_FILTERS, isCardVendor } from '../lib/logic.mjs';
  import { connectRelay, lnaQuery, probeRelay } from '../lib/relay_connect.js';
  import { effectiveTarget, targetCovers, recFileName, localView, combinedRec, headroomWarning,
    formatBytes, listRecordings, downloadRecording, deleteRecording, opfsRoot } from '../lib/localrec.js';
  import { OsdLayer, OsdPainter } from '../lib/osd.js';
  import { loadFontList, fontFile } from '../lib/osdfonts.js';
  import { ScreenWake } from '../lib/wakelock.js';

  let canvas = $state(null);
  let glCanvas = $state(null);
  let osdCanvas = $state(null);
  let W = $state(innerWidth), H = $state(innerHeight);
  let sess = $state({ state: 'idle', mode: ui.mode, ch: null, w: null, error: null, notice: null, startedAt: null, recWish: false, localWish: false });
  let sessionCfg = $state(ui.cfg);        // the config the running session started with
  let copyMsg = $state('');
  let hiddenBanner = $state(false), hiddenShown = false;
  const recClock = new RecClock();
  const wake = new ScreenWake();

  const questMode = isQuestHost();
  function loadBoolPref(key, fallback) {
    try {
      const v = localStorage.getItem(key);
      return v === null ? fallback : v === '1';
    } catch {
      return fallback;
    }
  }
  function saveBoolPref(key, val) {
    try { localStorage.setItem(key, val ? '1' : '0'); } catch {}
  }
  function loadLinkStatsMode() {
    try {
      const v = localStorage.getItem('mabur.quest.linkStatsMode');
      if (v === 'off' || v === 'fpv' || v === 'window') return v;
    } catch {}
    return 'fpv';
  }
  function loadGogglesFovDeg() {
    try {
      const v = localStorage.getItem('mabur.quest.gogglesFovDeg');
      return v === null ? QUEST_DEFAULT_FOV_DEG : clampGogglesFov(v);
    } catch {}
    return QUEST_DEFAULT_FOV_DEG;
  }
  function loadDisarmStopS() {
    try {
      return normalizeDisarmStopS(localStorage.getItem('mabur.quest.disarmStopS'));
    } catch {}
    return DEFAULT_DISARM_STOP_S;
  }
  const initLinkStatsMode = loadLinkStatsMode();
  let quest = $state({
    ...defaultQuestState(),
    dvrBurnOsd: loadBoolPref('mabur.quest.dvrBurnOsd', true),
    recordOnArm: loadBoolPref('mabur.quest.recordOnArm', false),
    disarmStopS: loadDisarmStopS(),
    linkStatsOnFpv: initLinkStatsMode === 'fpv',
    linkStatsFloating: initLinkStatsMode === 'window',
    gogglesFovDeg: loadGogglesFovDeg(),
  });
  const armRec = new ArmRecord();
  function setGogglesFov(deg) {
    const next = clampGogglesFov(deg);
    try { localStorage.setItem('mabur.quest.gogglesFovDeg', String(next)); } catch {}
    quest = { ...quest, gogglesFovDeg: next };
    questCtl.setGogglesFov(next);
  }
  function setDvrBurnOsd(on) {
    const next = Boolean(on);
    saveBoolPref('mabur.quest.dvrBurnOsd', next);
    quest = { ...quest, dvrBurnOsd: next, burnDvrError: null };
  }
  function setRecordOnArm(on) {
    const next = Boolean(on);
    saveBoolPref('mabur.quest.recordOnArm', next);
    quest = { ...quest, recordOnArm: next };
  }
  function setDisarmStopS(sec) {
    const next = normalizeDisarmStopS(sec);
    try { localStorage.setItem('mabur.quest.disarmStopS', String(next)); } catch {}
    quest = { ...quest, disarmStopS: next };
  }
  function setLinkStatsMode(mode) {
    const next = mode === 'off' || mode === 'window' ? mode : 'fpv';
    try { localStorage.setItem('mabur.quest.linkStatsMode', next); } catch {}
    const onFpv = next === 'fpv';
    const onWin = next === 'window';
    quest = { ...quest, linkStatsOnFpv: onFpv, linkStatsFloating: onWin };
    if (onFpv) {
      questCtl.setLinkStatsOnFpv(true);
    } else if (onWin) {
      questCtl.setLinkStatsFloating(true);
    } else {
      questCtl.setLinkStatsOnFpv(false);
      questCtl.setLinkStatsFloating(false);
    }
  }
  let calState = $state(defaultCalState());
  let calCopyMsg = $state('');
  let otaState = $state(defaultOtaState());
  let otaCheckState = $state(defaultOtaCheck());
  let otaDlState = $state(defaultOtaDownload());
  let calCopyTimer = null;
  let questVideo = { page: null, seg: { w1: {}, w60: {} }, videoSize: null, colour: null,
    hitches60: 0, hitchesTotal: 0, phase: null, spark: [] };

  let recItems = $state([]), recStorage = $state(''), recWarn = $state(null), opfsOk = $state(true);
  let lrec = $state(null), lrecPrevBytes = 0, lrecPrevT = 0;
  let persistAsked = false;
  async function refreshRecordings() {
    if (questMode) { questCtl.listRecordings(); return; }
    const root = await opfsRoot();
    if (!root) { opfsOk = false; recItems = []; return; }
    try { recItems = await listRecordings(root); } catch (e) { console.error('[webgs] list recordings', e); }
    try {
      const est = await navigator.storage.estimate();
      recStorage = `${formatBytes(est.usage || 0)} used · ${formatBytes(Math.max(0, (est.quota || 0) - (est.usage || 0)))} free`;
      recWarn = headroomWarning(est);
    } catch { recStorage = ''; recWarn = null; }
  }
  async function onRecClosed(name, bytes, err) {
    if (questMode) {
      if (sess.localWish) sess = { ...sess, localWish: false };
      if (err) console.error('[webgs] local recording ended with error', err, name);
      questCtl.listRecordings();
      return;
    }
    if (bytes > 0) {
      const root = await opfsRoot();
      if (root) {
        try { await downloadRecording(root, name); }
        catch (e) { console.error('[webgs] download', name, e); }
      }
    }
    if (err) console.error('[webgs] local recording ended with error', err, name);
    refreshRecordings();
  }
  async function delRecording(name) {
    if (questMode) { questCtl.deleteRecording(name); questCtl.listRecordings(); return; }
    const root = await opfsRoot();
    if (!root) return;
    try { await deleteRecording(root, name); } catch (e) { console.error('[webgs] delete', name, e); }
    refreshRecordings();
  }
  async function dlRecording(name) {
    if (questMode) { questCtl.openRecording(name); return; }
    const root = await opfsRoot();
    if (root) try { await downloadRecording(root, name); } catch (e) { console.error('[webgs] download', name, e); }
  }

  // MSP OSD: latest DisplayPort grid, painted on
  // a second canvas over the video. The font list and atlas URLs resolve
  // against the page (works under the Pages /mabur/ base as well as at a local root).
  const osdLayer = new OsdLayer();
  // The font list (public/fonts/index.json, shipped and precached with every build) is the
  // only source of font files, Betaflight included. loadAtlas waits for it. If it fails to
  // load, the OSD stays off (the painter logs it) and the next load tries the list again.
  let fontListP = null;
  const fontList = () => (fontListP ??= loadFontList(fetch, document.baseURI).then(
    (l) => { ui.osdFonts = l; return l; },
    (e) => { fontListP = null; throw e; }));
  fontList().catch(() => {});   // start loading now; a failure surfaces through loadAtlas
  const osd = new OsdPainter({
    layer: osdLayer,
    fontId: ui.cfg.osdFont,
    loadAtlas: async (id) => {
      const r = await fetch(new URL(fontFile(await fontList(), id), document.baseURI));
      if (!r.ok) throw new Error(`HTTP ${r.status}`);
      return createImageBitmap(await r.blob());
    },
  });
  $effect(() => { osd.setFont(ui.cfg.osdFont); });
  function clearOsd() { if (osdLayer.screen) { osdLayer.clear(); osd.schedule(); } }

  // Declared before VideoPipeline: its accessors (getModule, onWantIdr, etc.)
  // close over `session`, so this must exist before they are captured by the
  // phase controller.
  const session = new Session({
    createModule: (opts) => window.createWebGs(opts),
    requestDevice: async () => {
      if (!window.crossOriginIsolated) throw new Error('Page is not cross-origin isolated (COOP/COEP headers missing) — serve it as docs/web-gs.md describes.');
      if (!navigator.usb) throw new Error('WebUSB unavailable in this browser — use Chrome or Edge.');
      let granted = [];
      try { granted = (await navigator.usb.getDevices()).filter((d) => isCardVendor(d.vendorId)); } catch { /* requestDevice is the real gate */ }
      if (!granted.length) await navigator.usb.requestDevice({ filters: USB_FILTERS });
    },
    checkIsolated: () => { if (!window.crossOriginIsolated) throw new Error('Page is not cross-origin isolated (COOP/COEP headers missing) — serve it as docs/web-gs.md describes.'); },
    prepareRelay: (addr) => connectRelay({ addr, protocol: location.protocol, query: lnaQuery, probe: probeRelay }),
    startRelay: ({ buffer, ptr, url }) => {
      const w = new Worker(new URL('../lib/relay_worker.js', import.meta.url), { type: 'module' });
      w.postMessage({ buffer, ptr, url });
      return w;
    },
    // Plain-JS state read (no Svelte on the per-frame path): a stopping or
    // failed module's straggler AUs must not rebuild the decoder close() freed.
    onAu: (...a) => { const st = session.snapshot.state; if (st === 'live' || st === 'connecting') video.onAu(...a); },
    onStats: (text, s) => { tele.onCoreStats(text, s); ui.tick++; },
    // The core's remembered channel: the next Connect starts there (startChannel).
    onChannel: (n) => saveRememberedChannel(localStorageSafe(), n),
    // Same live/connecting gate as onAu: a stopping module's straggler
    // screens must not repaint after Disconnect cleared the layer.
    onOsd: (rows, cols, cells) => {
      const st = session.snapshot.state;
      if (st !== 'live' && st !== 'connecting') return;
      osdLayer.onScreen(rows, cols, cells, performance.now());
      osd.schedule();
    },
    onRecClosed: (n, b, e) => onRecClosed(n, b, e),
    // The VTX tab's data (docs/web-gs.md "VTX tab"): the whole parameter
    // table is replaced on every push, so the panel's "accepted" fade
    // needs its own arrival stamp rather than trusting age_ms alone.
    onParams: (p) => { ui.params = p; ui.paramsAt = Date.now(); },
    reload: reloadToConfig,
  });

  const video = new VideoPipeline({ getCanvas: () => canvas, getGlCanvas: () => glCanvas, getMode: () => sess.mode,
    getColortrans: () => ui.cfg.colortrans, onWantIdr: () => session.requestIdr(),
    // Phase lock (docs/phase-lock.md "Web GS"): the live module (null
    // between/before connects) and the drone's low-power flag off the
    // latest core stats, straight through to the PhaseController.
    getModule: () => session.mod, getLowPower: () => flatten(tele.core)?.drone_lp ?? null });
  const tele = new Telemetry(video);

  const questCtl = createQuestController(typeof window !== 'undefined' ? window.MaburQuest : null, {
    onSessionState: (s) => {
      sess = { ...sess, ...s };
      if (s.state !== 'live' && s.state !== 'connecting') {
        sess = { ...sess, recWish: false, localWish: false };
        ui.params = null;
        ui.paramsAt = null;
        if (otaDlState.state === 'starting') otaDlState = defaultOtaDownload();
        questVideo = { page: null, seg: { w1: {}, w60: {} }, videoSize: null, colour: null,
          hitches60: 0, hitchesTotal: 0, phase: null, spark: [] };
      }
      if (s.state === 'live' && prevState !== 'live') { ui.tab = 'stats'; }
      if (prevState === 'stopping' && s.state === 'idle') { ui.tab = 'config'; }
      if (s.state === 'error' && prevState === 'live') { ui.tab = 'config'; }
      if (s.state === 'error' && s.errorCode === 'relay-not-found') ui.relayFieldOpen = true;
      prevState = s.state;
      refresh();
    },
    onStats: (raw, s) => {
      if (s.quest_video) {
        const qv = s.quest_video;
        questVideo.page = qv.page || null;
        questVideo.seg = qv.seg || { w1: {}, w60: {} };
        questVideo.videoSize = qv.videoSize || null;
        questVideo.colour = qv.colour || null;
        questVideo.hitches60 = qv.hitches60 ?? 0;
        questVideo.hitchesTotal = qv.hitchesTotal ?? 0;
        questVideo.phase = qv.phase || null;
        const lat = questVideo.page?.latencyMs ?? null;
        questVideo.spark.push(lat);
        if (questVideo.spark.length > 60) questVideo.spark.shift();
      }
      tele.onCoreStats(raw, s);
      ui.tick++;
      refresh();
    },
    onParams: (p) => { ui.params = p; ui.paramsAt = Date.now(); },
    onCalState: (c) => { calState = { ...defaultCalState(), ...c }; },
    onOtaState: (o) => {
      otaState = { ...defaultOtaState(), ...o };
      if (
        otaDlState.state === 'starting' &&
        (o.state === 'running' || o.state === 'done' || o.state === 'error' || o.state === 'cancelled')
      ) {
        otaDlState = defaultOtaDownload();
      }
    },
    onOtaCheck: (c) => { otaCheckState = { ...defaultOtaCheck(), ...c }; },
    onOtaDownload: (d) => { otaDlState = { ...defaultOtaDownload(), ...d }; },
    onChannel: (n) => saveRememberedChannel(localStorageSafe(), n),
    onRecClosed: (n, b, e) => onRecClosed(n, b, e),
    onQuestState: (q) => {
      quest = { ...quest, ...q };
      if (q.displayHz != null) displayHz = q.displayHz;
    },
    onRecordings: (r) => {
      opfsOk = r.available !== false;
      recItems = Array.isArray(r.items) ? r.items : [];
      recStorage = r.storage || '';
      recWarn = r.warn || null;
    },
  });

  let prevState = 'idle';
  session.subscribe((s) => {
    if (questMode) return;
    sess = s;
    // Left live (stopping/idle/error): free the hardware decoder now, and
    // drop the parameter table with it -- a stale drone's values must not
    // outlive its session on the VTX tab.
    if (s.state !== 'live' && s.state !== 'connecting') { video.close(); clearOsd(); ui.params = null; ui.paramsAt = null; }
    wake.set(s.state === 'live' || s.state === 'connecting');
    if (s.state === 'live' && prevState !== 'live') { ui.tab = 'stats'; ui.sideTab = 'vtx'; ui.cfgOpen = false; ui.statsVisible = true; }
    if (prevState === 'stopping' && s.state === 'idle') { ui.tab = 'config'; ui.sideTab = 'config'; ui.cfgOpen = true; }
    if (s.state === 'error' && prevState === 'live') { ui.tab = 'config'; ui.sideTab = 'config'; }
    if (s.state === 'error' && s.errorCode === 'relay-not-found') ui.relayFieldOpen = true;
    prevState = s.state;
  });

  // Upright phone: the UI is drawn rotated (layout.js uiFrame). LW x LH is
  // its own landscape size; everything below lays out in it, not in W x H.
  const frame = $derived(uiFrame(W, H));
  const LW = $derived(frame.lw), LH = $derived(frame.lh);
  const layout = $derived(layoutMode({ w: LW, h: LH, fs: ui.fs }));
  const live = $derived(sess.state === 'live');
  const busy = $derived(sess.state === 'connecting' || sess.state === 'stopping');
  const shownMode = $derived(live || busy ? sess.mode : ui.mode);
  const showRelayAddr = $derived(relayFieldVisible(relaySavedAtLoad, ui.relayFieldOpen));
  const blocker = $derived(connectBlocker(ui.cfg, ui.mode, ui.radio) ?? radioBlocker(ui.mode, ui.radio) ?? (ui.radio !== 'usb' ? relayBlocker(location.protocol, showRelayAddr ? ui.relayAddr : '') : null));

  // 200 ms view refresh (handoff "Telemetry refresh every 200 ms"). tele.* is
  // plain JS (not reactive), so everything the template reads from it is
  // copied into $state here -- including the core snapshot the header's link
  // tag and the record button's enable rule depend on.
  let view = $state(null), groups = $state([]), spark = $state('0,24 100,24'), status = $state('');
  let tag = $state({ label: 'Disconnected', on: false });
  let core = $state.raw(null);
  let rec = $state({ state: 'unknown', err: null }), recMs = $state(0);
  let burnRecMs = $state(0);
  let questRecMs = $state(0);
  // The display's measured refresh (GS mode, once video runs): the VTX tab
  // offers only the camera rates that match it.
  let displayHz = $state(null);
  function refresh() {
    const nowMs = performance.timeOrigin + performance.now();
    if (!questMode) {
      if (osdLayer.isStale(performance.now())) clearOsd();   // 5 s without MSP
      if (live) tele.sample(nowMs, sess.mode);
    }
    core = live ? tele.core : null;
    // Phase lock: a standing preference, not per-session state (phase.js),
    // so it's read off the form every tick rather than only on Connect.
    if (!questMode) video.phase.enabled = ui.cfg.phaseLock;
    displayHz = live && sess.mode === 'gs'
      ? (questMode ? quest.displayHz : video.phase.panelHz)
      : null;
    view = statsView({
      connected: live,
      connecting: sess.state === 'connecting',
      mode: shownMode,
      ch: sess.ch,
      w: live ? sess.w : pageWidth(ui.cfg, ui.mode),
      core,
      page: live ? (questMode ? questVideo.page : tele.page) : null,
      sessionCfg: live ? sessionCfg : ui.cfg,
      cfg: ui.cfg,
      videoSize: questMode ? questVideo.videoSize : video.videoSize,
      colour: live ? (questMode ? questVideo.colour : video.colour) : null,
    });
    const target = effectiveTarget(sessionCfg.dvr, sess.mode);
    const lv = live ? localView(core) : { state: 'unknown', err: null, bytes: 0 };
    rec = live ? combinedRec({ target, vtx: recView(core), local: lv }) : { state: 'unknown', err: null };
    if (lv.bytes !== lrecPrevBytes) {
      const dt = (nowMs - lrecPrevT) / 1000;
      lrec = { ...lv, rateBps: lrecPrevT && dt > 0 ? Math.max(0, lv.bytes - lrecPrevBytes) / dt : 0 };
      lrecPrevBytes = lv.bytes; lrecPrevT = nowMs;
    } else if (!live || lv.state !== (lrec && lrec.state)) {
      lrec = live ? { ...lv, rateBps: lrec ? lrec.rateBps : 0 } : null;
    }
    groups = debugGroups({
      connected: live,
      mode: shownMode,
      core,
      ausRate: tele.ausRate,
      hitches60: questMode ? questVideo.hitches60 : tele.hitches60(nowMs),
      hitchesTotal: questMode ? questVideo.hitchesTotal : video.hitchesTotal,
      seg: (questMode ? questVideo.seg : tele.seg) || { w1: {}, w60: {} },
      lrec,
      phase: live && sess.mode === 'gs' ? (questMode ? questVideo.phase : video.phase.snapshot()) : null,
    });
    spark = live ? sparkPoints(questMode ? questVideo.spark : tele.spark) : '0,24 100,24';
    tag = linkTag({ state: sess.state, mode: sess.mode, core });
    recClock.update(rec.state, nowMs);
    recMs = recClock.elapsedMs(nowMs);
    burnRecMs = questMode && quest.burnDvr && quest.burnDvrStartedAt
      ? Math.max(0, Date.now() - quest.burnDvrStartedAt)
      : 0;
    questRecMs = questMode && quest.questRec && quest.questRecStartedAt
      ? Math.max(0, Date.now() - quest.questRecStartedAt)
      : 0;
    status = statusText({ state: sess.state, mode: sess.mode, ch: sess.ch, w: sess.w, core,
      sinceStartMs: sess.startedAt ? Date.now() - sess.startedAt : 0, hiddenBanner,
      hasPicture: video.hasPicture });
    if (questMode) {
      const armState = armStateFromCore(flatten(core));
      const recRunning = recOn || recWaiting || sess.recWish || sess.localWish;
      const otaRunning = otaProgressInfo(otaState, otaDlState).active;
      const armEnabled =
        live && Boolean(quest.recordOnArm) && !otaRunning && (!recDisabled || recRunning);
      const armAction = armRec.step(armEnabled, quest.disarmStopS, armState, recRunning, nowMs);
      if (armAction === ARM_ACTION.START) setQuestRecording(true);
      else if (armAction === ARM_ACTION.STOP) setQuestRecording(false);
    }
  }

  async function connect() {
    if (blocker) return;
    saveMode(ui.mode, ui.radio, ui.relayAddr);
    saveConfig(localStorageSafe(), $state.snapshot(ui.cfg));
    sessionCfg = structuredClone($state.snapshot(ui.cfg));
    if (questMode) {
      if (sess.state !== 'idle' && sess.state !== 'error') return;
      sess = { ...sess, error: null, notice: null };
      tele.reset();
      questVideo = { page: null, seg: { w1: {}, w60: {} }, videoSize: null, colour: null,
        hitches60: 0, hitchesTotal: 0, phase: null, spark: [] };
      const ch = startChannel(sessionCfg, loadRememberedChannel(localStorageSafe()));
      questCtl.connect({
        mode: ui.mode,
        ch,
        w: pageWidth(sessionCfg, ui.mode),
        overlayToml: toOverlayToml(sessionCfg, ui.key, ui.mode),
        relay: ui.radio === 'relay' ? relayTarget(showRelayAddr ? ui.relayAddr : '') : '',
      });
      refresh();
      return;
    }
    // Session.connect() is a no-op unless idle/error; don't wipe a running
    // session's pipeline for a press it will ignore.
    const st = session.snapshot.state;
    if (st !== 'idle' && st !== 'error') return;
    // Phones: Connect also goes fullscreen + landscape-locked -- but only once
    // the card is already granted: fullscreen consumes the tap's activation,
    // which the first-time WebUSB chooser needs.
    if (isMobile(LW, LH) && usbGranted) goLandscape();
    video.reset(); tele.reset(); osd.resetAtlasFailure(); hiddenShown = false; hiddenBanner = false;
    const ch = startChannel(sessionCfg, loadRememberedChannel(localStorageSafe()));
    const p = session.connect({ mode: ui.mode, ch, w: pageWidth(sessionCfg, ui.mode), overlayToml: toOverlayToml(sessionCfg, ui.key, ui.mode),
      relay: ui.radio !== 'usb' ? relayTarget(showRelayAddr ? ui.relayAddr : '') : null,
      usb: ui.radio === 'both' });
    refresh();   // the connecting tag/overlay without waiting for the next tick
    await p;
    refresh();
    checkUsbGranted();
  }
  function localStorageSafe() { try { return localStorage; } catch { return null; } }
  async function onLoadKey(file) {
    try {
      const hex = parseKeyText(await file.text());
      ui.key = hex; saveKey(localStorageSafe(), hex);
      ui.applied = `Link key loaded (${keyFingerprint(hex)}) · ${new Date().toTimeString().slice(0, 8)}`;
    } catch (e) { ui.applied = `Link key not loaded: ${e.message}`; }
  }
  function onClearKey() { ui.key = null; saveKey(localStorageSafe(), null); ui.applied = 'Link key cleared (default key)'; }
  function disconnect() {
    if (questMode) { questCtl.disconnect(); refresh(); return; }
    const p = session.disconnect();
    refresh();   // the stopping tag/overlay without waiting for the next tick
    return p;
  }

  // Immersive connect/disconnect button: one control, ignored mid-transition.
  function toggleConn() {
    if (busy) return;
    if (live) disconnect(); else connect();
  }

  function onCfgChange(next, label) {
    ui.cfg = next;
    saveConfig(localStorageSafe(), $state.snapshot(next));
    ui.applied = `${label} · saved ${new Date().toTimeString().slice(0, 8)}`;
    if (questMode) {
      questCtl.setColortrans(next.colortrans);
      questCtl.setOsdFont(next.osdFont);
      questCtl.setPhaseLock(next.phaseLock);
    }
  }

  const recTarget = $derived(effectiveTarget((live || busy ? sessionCfg : ui.cfg).dvr, live || busy ? sess.mode : ui.mode));
  const recCovers = $derived(targetCovers(recTarget));
  const dvrBurnOsd = $derived(questMode && quest.dvrBurnOsd !== false);
  const burnRecOn = $derived(questMode && !!quest.burnDvr);
  const recOn = $derived(rec.state === 'recording' || burnRecOn);
  const recWaiting = $derived(rec.state === 'waiting');
  const dvrActive = $derived(recOn || recWaiting || (questMode && (sess.localWish || sess.recWish)));
  const activeRecMs = $derived(burnRecOn ? burnRecMs : recMs);
  const vtxReady = $derived(live && sess.mode === 'gs' && core?.link?.state === 'session' && !!core?.peer_acked);
  const localReady = $derived(live && opfsOk && (core?.lrec_avail !== 0 || dvrBurnOsd));
  // Local needs only a live module with OPFS; VTX-only keeps today's rule.
  // Both falls back to the VTX-only rule when there's no browser storage --
  // Record still works then, just VTX-only.
  const bothVtxFallback = $derived(recTarget === 'both' && !localReady);
  const recDisabled = $derived(recTarget === 'vtx' || bothVtxFallback ? !vtxReady : !localReady);
  const recLabel = $derived(recOn ? formatClock(activeRecMs) : recWaiting ? 'waiting for sync…'
    : rec.state === 'error' ? 'REC!' : 'Record');
  const dvrLabel = $derived(recOn ? `Rec ${formatClock(activeRecMs)}` : (recWaiting || (questMode && sess.localWish)) ? 'Sync…'
    : (rec.state === 'error' || quest.burnDvrError) ? 'Rec!' : 'Record');
  const questRecOn = $derived(!!quest.questRec);
  const questRecStarting = $derived(!!quest.questRecStarting);
  const questRecLabel = $derived(questRecOn ? formatClock(questRecMs)
    : questRecStarting ? 'Allow…' : 'Passthrough record');
  const recTitle = $derived(rec.state === 'error' ? rec.err
    : quest.burnDvrError ? quest.burnDvrError
    : bothVtxFallback && live ? 'Browser storage unavailable — recording on the VTX only'
    : recCovers.web && live && !localReady ? 'Browser storage unavailable — local recording is off'
    : { web: 'Record in this browser (R)', vtx: 'Record on the VTX (R)', both: 'Record in this browser and on the VTX (R)' }[recTarget]);
  function setQuestRecording(on) {
    if (on && recDisabled) return;
    const nextRecWish = on && recCovers.vtx && sess.mode === 'gs';
    const nextLocalWish = on && recCovers.web && localReady;
    sess = { ...sess, recWish: nextRecWish, localWish: nextLocalWish };
    if (nextRecWish) questCtl.setRec(true);
    else if (recCovers.vtx && sess.mode === 'gs') questCtl.setRec(false);
    if (recCovers.web && (!on || localReady)) {
      if (on) {
        if (dvrBurnOsd) questCtl.setBurnDvr(recFileName(new Date(), recItems.map((r) => r.name)));
        else questCtl.setLocalRec(recFileName(new Date(), recItems.map((r) => r.name)));
        setTimeout(refreshRecordings, 1500);
      } else {
        if (dvrBurnOsd) questCtl.setBurnDvr(null);
        else questCtl.setLocalRec(null);
      }
    }
  }

  // Toggle from what is shown (a drone already recording after a reconnect
  // is stopped by the press), plus our own wishes.
  function toggleRec() {
    if (recDisabled) return;
    if (questMode) {
      armRec.onManual();
      const on = !(recOn || recWaiting || sess.recWish || sess.localWish);
      setQuestRecording(on);
      refresh();
      return;
    }
    const on = !(recOn || recWaiting || sess.recWish || sess.localWish);
    if (recCovers.vtx && sess.mode === 'gs') session.setRec(on);
    if (recCovers.web && localReady) {
      if (on) {
        if (!persistAsked) { persistAsked = true; navigator.storage?.persist?.().then((p) => console.log('[webgs] storage persist', p)).catch(() => {}); }
        session.setLocalRec(recFileName(new Date(), recItems.map((r) => r.name)));
        setTimeout(refreshRecordings, 1500);   // show the new file as "recording"
      } else {
        session.setLocalRec(null);
      }
    }
  }

  function toggleFs() {
    const on = !ui.fs;
    ui.fs = on;
    try {
      if (on && !document.fullscreenElement) document.documentElement.requestFullscreen?.().catch(() => {});
      else if (!on && document.fullscreenElement) document.exitFullscreen();
    } catch { /* layout still switches */ }
  }

  // Phones: the layout is already immersive, but the browser bars stay until
  // the page asks for real fullscreen. Tracks the Fullscreen API state (not
  // ui.fs, the desktop layout flag); no button where the API is unavailable
  // (iPhone Safari), and none when launched as the installed app: the
  // manifest's display fullscreen + landscape already did it, while
  // document.fullscreenElement stays null there.
  let realFs = $state(!!document.fullscreenElement);
  const installedFs = !!window.matchMedia?.('(display-mode: fullscreen)').matches;
  const fsSupported = !!document.fullscreenEnabled && !installedFs;
  // Why the last phone fullscreen tap failed, shown briefly on the overlay
  // (Android Chrome gives no other sign; real phones were never benched).
  let fsMsg = $state('');
  let fsMsgTimer = null;
  function showFsMsg(t) { fsMsg = t; clearTimeout(fsMsgTimer); fsMsgTimer = setTimeout(() => { fsMsg = ''; }, 6000); }
  async function toggleRealFs() {
    if (document.fullscreenElement) { try { await document.exitFullscreen(); } catch { /* stay */ } return; }
    const err = await goLandscape();
    if (err) { console.warn('[webgs] fullscreen refused', err); showFsMsg(`Fullscreen refused: ${err.name || 'Error'}${err.message ? ' — ' + err.message : ''}`); return; }
    setTimeout(() => { if (!document.fullscreenElement) showFsMsg('Fullscreen exited right away'); }, 1000);
  }
  // Fullscreen + lock to 'landscape' (either side: the sensor still flips it
  // 180°, never to portrait). Android Chrome allows the lock only while
  // fullscreen; must run inside the tap, before any await.
  // Returns the refusal (an Error) or null; the orientation lock is
  // best-effort and never counts as a failure.
  async function goLandscape() {
    if (!fsSupported) return null;
    try {
      if (!document.fullscreenElement) await document.documentElement.requestFullscreen();
    } catch (e) { return e || new Error('refused'); }
    try {
      const lock = screen.orientation?.lock?.('landscape');
      if (lock) lock.catch(() => {});
    } catch { /* no lock on this device */ }
    return null;
  }
  let usbGranted = false;
  let usbCount = $state(0);
  function checkUsbGranted() {
    navigator.usb?.getDevices().then((d) => {
      usbCount = d.filter((x) => isCardVendor(x.vendorId)).length;
      usbGranted = usbCount > 0;
    }).catch(() => {});
  }
  async function addUsbCard() {
    try { await navigator.usb.requestDevice({ filters: USB_FILTERS }); }
    catch (e) { if (e?.name !== 'NotFoundError') throw e; }   // a closed chooser is not a failure
    checkUsbGranted();
  }

  let copyTimer = null;
  async function copyStats() {
    const text = questMode ? copyStatsPayload(tele.statsRing, questVideo.seg) : tele.copyPayload();
    if (questMode && questCtl.native) {
      questCtl.copyText(text);
      copyMsg = 'copied';
    } else {
      try { await navigator.clipboard.writeText(text); copyMsg = 'copied'; }
      catch (e) { console.error('[webgs] copy failed', e); copyMsg = 'copy failed (see console)'; }
    }
    clearTimeout(copyTimer);
    copyTimer = setTimeout(() => { copyMsg = ''; }, 3000);
  }

  async function copyCalReport() {
    const text = formatCalReport(calState);
    if (questMode && questCtl.native) {
      questCtl.copyText(text);
      calCopyMsg = 'copied';
    } else {
      try { await navigator.clipboard.writeText(text); calCopyMsg = 'copied'; }
      catch (e) { console.error('[webgs] copy failed', e); calCopyMsg = 'copy failed'; }
    }
    clearTimeout(calCopyTimer);
    calCopyTimer = setTimeout(() => { calCopyMsg = ''; }, 3000);
  }

  function onKey(e) {
    const a = keyAction(e);
    if (!a) return;
    if (a === 'fs') toggleFs();
    else if (a === 'rec') toggleRec();
    else if (a === 'stats') ui.statsVisible = !ui.statsVisible;
    else if (a === 'esc') ui.cfgOpen = false;
  }

  onMount(() => {
    const iv = setInterval(refresh, 200);
    if (questMode) {
      window.__maburQuest = questCtl.handlers;
      questCtl.setColortrans(ui.cfg.colortrans);
      questCtl.setOsdFont(ui.cfg.osdFont);
      questCtl.setPhaseLock(ui.cfg.phaseLock);
      setLinkStatsMode(quest.linkStatsFloating ? 'window' : (quest.linkStatsOnFpv !== false ? 'fpv' : 'off'));
      questCtl.setGogglesFov(quest.gogglesFovDeg);
      questCtl.requestState();
      refreshRecordings();
      refresh();
      return () => { clearInterval(iv); clearTimeout(copyTimer); clearTimeout(calCopyTimer); delete window.__maburQuest; };
    }
    checkUsbGranted();
    refreshRecordings();
    refresh();
    osd.attach(osdCanvas);
    const ro = new ResizeObserver(([e]) => osd.resize(e.contentRect.width, e.contentRect.height, window.devicePixelRatio || 1));
    ro.observe(osdCanvas);
    const onFsChange = () => {
      realFs = !!document.fullscreenElement;
      if (!realFs) ui.fs = false;
    };
    document.addEventListener('fullscreenchange', onFsChange);
    const onVis = () => {
      if (document.hidden) { if (sess.mode === 'gs' && live && !hiddenShown) { hiddenBanner = true; hiddenShown = true; } }
      else { hiddenBanner = false; wake.onVisible(); }
    };
    document.addEventListener('visibilitychange', onVis);
    const onWinErr = (e) => { if (isWindowWorkerFailure(e)) session.fail(WORKER_FAILED); };
    window.addEventListener('error', onWinErr);
    return () => { clearInterval(iv); ro.disconnect(); clearTimeout(copyTimer); document.removeEventListener('fullscreenchange', onFsChange);
      document.removeEventListener('visibilitychange', onVis); window.removeEventListener('error', onWinErr); wake.set(false); };
  });
</script>

<svelte:window bind:innerWidth={W} bind:innerHeight={H} onkeydown={onKey} />

{#if questMode}
  <QuestSidepane
    tab={ui.tab} onTab={(t) => (ui.tab = t)}
    {tag} chLine={view?.chLine ?? ''} {live} {busy} stopping={sess.state === 'stopping'}
    mode={ui.mode} onMode={(m) => (ui.mode = m)}
    radio={ui.radio} onRadio={(r) => (ui.radio = r)}
    relayAddr={ui.relayAddr} onRelayAddr={(a) => (ui.relayAddr = a)}
    showAddr={showRelayAddr}
    {blocker} error={sess.state === 'error' ? sess.error : null} notice={sess.notice}
    onConnect={connect} onDisconnect={disconnect}
    rec={recOn} recLabel={dvrLabel} {recDisabled} {recTitle} recErr={rec.state === 'error' ? rec.err : (quest.burnDvrError || null)} onRec={toggleRec}
    {dvrBurnOsd} {dvrActive} onDvrBurnOsd={setDvrBurnOsd}
    recordOnArm={Boolean(quest.recordOnArm)}
    disarmStopS={quest.disarmStopS ?? DEFAULT_DISARM_STOP_S}
    armStateMissing={armStateMissingWarning({ recordOnArm: quest.recordOnArm, live, core: flatten(core) })}
    onRecordOnArm={setRecordOnArm}
    onDisarmStopS={setDisarmStopS}
    {questRecOn} {questRecStarting} {questRecLabel} questRecError={quest.questRecError || null}
    onQuestRec={() => questCtl.setQuestRec(!questRecOn)}
    v={view} {spark} {groups} onCopy={copyStats} {copyMsg}
    {quest}
    onFpvGoggles={(on) => questCtl.setFpvGoggles(on)}
    onScreenWidth={(m) => questCtl.setScreenWidth(m)}
    onGogglesFov={setGogglesFov}
    onGogglesSettingsVisible={(v) => questCtl.setGogglesSettingsVisible(v)}
    onHandTracking={(on) => questCtl.setHandTracking(on)}
    onDisableHandsWhenArmed={(on) => questCtl.setDisableHandsWhenArmed(on)}
    linkStatsMode={quest.linkStatsFloating ? 'window' : (quest.linkStatsOnFpv !== false ? 'fpv' : 'off')}
    onLinkStatsMode={setLinkStatsMode}
    onRequestUsb={() => questCtl.requestUsbPermission()}
    calActive={!!calState?.active}
    otaActive={otaProgressInfo(otaState, otaDlState).active}
    otaMismatch={!!otaState?.versionMismatch}
    otaBannerText={otaState?.versionMismatch
      ? `Drone RC v${otaState.droneRcVersion ?? '?'} ≠ GS v${otaState.ourRcVersion} — Tap to update drone`
      : ''}
  >
    {#snippet config()}
      <ConfigPanel cfg={ui.cfg} onChange={onCfgChange} locked={live || busy} spotter={ui.mode === 'spotter'}
        onDisconnect={live ? disconnect : null} variant="card" applied={ui.applied} recordings={recList}
        keyFp={keyFingerprint(ui.key)} {onLoadKey} {onClearKey} fonts={ui.osdFonts} />
    {/snippet}
    {#snippet vtx()}
      <div class="qstack">
        <OtaPanel
          ota={otaState}
          check={otaCheckState}
          dl={otaDlState}
          calActive={!!calState?.active}
          onCheck={(ch, board, ver) => questCtl.otaCheck(ch, board, ver)}
          onStart={(url, shaUrl, ver) => questCtl.otaStart(url, shaUrl, ver)}
          onCancel={() => questCtl.otaCancel()}
          onRefreshIdent={() => questCtl.otaRefreshIdent()}
        />
        <VtxPanel params={ui.params} paramsAt={ui.paramsAt} {displayHz} adaptiveDisplay={true} spotter={shownMode === 'spotter'} variant="card"
          onSet={(id, text) => questCtl.paramSet(id, text)} />
      </div>
    {/snippet}
    {#snippet cal()}
      <CalPanel cal={calState}
        onStart={(tokens) => questCtl.calStart(tokens)}
        onAbort={() => questCtl.calAbort()}
        onCopy={copyCalReport}
        copyMsg={calCopyMsg} />
    {/snippet}
  </QuestSidepane>
{:else}
<div class="root" class:immersive={layout !== 'windowed'} style={frame.style}>
  {#if layout === 'windowed'}
    <Header {tag} chLine={view?.chLine ?? ''} {live} {busy} blocked={!!blocker}
      onConnect={connect} onDisconnect={disconnect} rec={recOn} {recLabel} {recDisabled} {recTitle}
      onRec={toggleRec} onFs={toggleFs} />
  {/if}
  <div class="row">
    <div class="videocol">
      <div class="videobox">
        <!-- ONE canvas for the page lifetime: never inside a layout-dependent {#if}. -->
        <div class="videoinner">
          <canvas bind:this={canvas} width="1280" height="720"></canvas>
          <!-- colortrans (WebGL): stacked on the flat canvas; VideoPipeline shows whichever drew the last frame. -->
          <canvas class="vgl" bind:this={glCanvas} width="1280" height="720" style="visibility:hidden"></canvas>
          <!-- MSP OSD: page-lifetime like the video canvas; .videoinner IS the visible area in every layout. -->
          <canvas class="osd" bind:this={osdCanvas}></canvas>
          {#if live && status}<div class="status glass">{status}</div>{/if}
          {#if !live}
            <DisconnectedOverlay mode={ui.mode} onMode={(m) => (ui.mode = m)} onConnect={connect}
              error={sess.state === 'error' ? sess.error : null} notice={sess.notice} {blocker} {busy} stopping={sess.state === 'stopping'}
              padRight={layout === 'immersive' && ui.cfgOpen} mobile={layout !== 'windowed' && LW < 1000}
              radio={ui.radio} onRadio={(r) => (ui.radio = r)} relayAddr={ui.relayAddr} onRelayAddr={(a) => (ui.relayAddr = a)}
              showAddr={showRelayAddr} {usbCount} onAddUsb={addUsbCard} />
          {/if}
        </div>
      </div>
    </div>
    {#if layout === 'windowed' && view}
      <Sidebar tab={ui.tab} onTab={(t) => (ui.tab = t)} v={view} {spark} {groups} onCopy={copyStats} {copyMsg}>
        {#snippet config()}
          <ConfigPanel cfg={ui.cfg} onChange={onCfgChange} locked={live || busy} spotter={ui.mode === 'spotter'}
            onDisconnect={live ? disconnect : null} variant="rule" applied={ui.applied} recordings={recList}
            keyFp={keyFingerprint(ui.key)} {onLoadKey} {onClearKey} fonts={ui.osdFonts} />
        {/snippet}
        {#snippet vtx()}
          <VtxPanel params={ui.params} paramsAt={ui.paramsAt} {displayHz} spotter={shownMode === 'spotter'}
            onSet={(id, text) => session.paramSet(id, text)} />
        {/snippet}
      </Sidebar>
    {/if}
  </div>
  {#if layout === 'immersive' && view}
    <FsOverlay {live} mode={sess.mode} chLine={view?.chLine ?? ''} {recOn} {recWaiting} recClock={formatClock(recMs)} recErr={rec.state === 'error' ? (rec.err || 'error') : null} {recDisabled} {recTitle}
      onConn={toggleConn} onRec={toggleRec} onStats={() => (ui.statsVisible = !ui.statsVisible)}
      onCfg={() => (ui.cfgOpen = !ui.cfgOpen)} fsButton={isMobile(LW, LH) ? (fsSupported ? { on: realFs } : null) : { on: true }}
      onFs={isMobile(LW, LH) ? toggleRealFs : toggleFs} {fsMsg} />
    {#if ui.statsVisible && !ui.cfgOpen}
      <FloatStats v={view} mobile={isMobile(LW, LH)} open={ui.floatOpen} pos={ui.fpos}
        onOpen={(o) => (ui.floatOpen = o)} onMove={(p) => (ui.fpos = p)} cw={LW} ch={LH} toLocal={frame.toLocal} />
    {/if}
    {#if ui.cfgOpen}
      <ConfigSide onClose={() => (ui.cfgOpen = false)} tab={ui.sideTab} onTab={(t) => (ui.sideTab = t)}>
        {#snippet config()}
          <ConfigPanel cfg={ui.cfg} onChange={onCfgChange} locked={live || busy} spotter={ui.mode === 'spotter'}
            onDisconnect={live ? disconnect : null} variant="card" applied={ui.applied} recordings={recList}
            keyFp={keyFingerprint(ui.key)} {onLoadKey} {onClearKey} fonts={ui.osdFonts} />
        {/snippet}
        {#snippet vtx()}
          <VtxPanel params={ui.params} paramsAt={ui.paramsAt} {displayHz} spotter={shownMode === 'spotter'} variant="card"
            onSet={(id, text) => session.paramSet(id, text)} />
        {/snippet}
      </ConfigSide>
    {/if}
  {/if}
</div>
{/if}

{#snippet recList()}
  <Recordings items={recItems} active={live && (sess.localWish || lrec?.state === 'waiting' || lrec?.state === 'recording' || quest.burnDvr) ? (quest.burnDvrName || core?.lrec_name || null) : null}
    storage={recStorage} warn={recWarn} available={opfsOk} onDownload={dlRecording} onDelete={delRecording} />
{/snippet}

<style>
  .root { position: absolute; inset: 0; display: flex; flex-direction: column; background: var(--color-bg); color: var(--color-text); font-family: var(--font-body); }
  .row { flex: 1; min-height: 0; display: flex; gap: var(--space-6); padding: 0 var(--space-6) var(--space-6); }
  .videocol { flex: 1; min-width: 0; display: flex; flex-direction: column; }
  .videobox { flex: 1; min-height: 0; display: grid; place-items: center; container-type: size; background: var(--color-bg); }
  .videoinner { position: relative; aspect-ratio: 16 / 9; width: min(100cqw, calc(100cqh * 16 / 9)); border-radius: var(--radius-sm); overflow: hidden; background: #000; }
  canvas { display: block; width: 100%; height: 100%; object-fit: contain; }
  .osd, .vgl { position: absolute; inset: 0; pointer-events: none; }
  .immersive .row { position: absolute; inset: 0; padding: 0; gap: 0; }
  /* Letterboxed, never cropped: the 16:9 box fits the viewport, black bars fill the rest. */
  .immersive .videobox { background: #000; }
  .immersive .videoinner { border-radius: 0; }
  .status { position: absolute; left: 50%; top: 50%; transform: translate(-50%, -50%); padding: 6px 12px; border-radius: 6px;
            font-size: 12px; color: var(--color-neutral-100); white-space: pre-wrap; text-align: center; pointer-events: none; }
</style>

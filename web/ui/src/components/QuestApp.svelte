<script>
  // The Quest APK's UI: the same config, stats and VTX views as the browser
  // GS, driven by the native engine over the bridge (window.MaburQuest)
  // instead of the page's WASM session, plus calibration, drone OTA, the
  // spatial display settings and record-on-arm.
  import { onMount } from 'svelte';
  import ConfigPanel from './ConfigPanel.svelte';
  import Recordings from './Recordings.svelte';
  import VtxPanel from './VtxPanel.svelte';
  import CalPanel from './CalPanel.svelte';
  import OtaPanel from './OtaPanel.svelte';
  import QuestSidepane from './QuestSidepane.svelte';
  import { ui, relaySavedAtLoad, storageSafe, saveForConnect, applyCfg, loadKeyFile, clearKey,
    osdFontList } from '../lib/ui.svelte.js';
  import { defaultQuestState, createQuestController, clampGogglesFov, QUEST_DEFAULT_FOV_DEG } from '../lib/quest_bridge.js';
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
  import { copyStatsPayload, copyText, relayTarget, relayFieldVisible, keyFingerprint } from '../lib/logic.mjs';
  import { Telemetry } from '../lib/telemetry.js';
  import { flatten, pageViews } from '../lib/view.js';
  import { RecClock, formatClock } from '../lib/rec.js';
  import { keyAction } from '../lib/layout.js';
  import { sessionBlocker, sessionArgs, saveRememberedChannel, pageWidth } from '../lib/config.js';
  import { effectiveTarget, targetCovers, recFileName, sessionRec, LocalRecRate, vtxRecReady, localRecReady,
    recGate, recTitle as recTitleText } from '../lib/localrec.js';

  let sess = $state({ state: 'idle', mode: ui.mode, ch: null, w: null, error: null, notice: null, startedAt: null, recWish: false, localWish: false });
  let sessionCfg = $state(ui.cfg);        // the config the running session started with
  let copyMsg = $state('');
  const recClock = new RecClock();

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
  // The native side's own video measurements, pushed with each stats line
  // (the page measures its own pipeline instead).
  const noVideo = () => ({ page: null, seg: { w1: {}, w60: {} }, videoSize: null, colour: null,
    hitches60: 0, hitchesTotal: 0, phase: null, spark: [] });
  let questVideo = noVideo();

  // Recordings live on the headset; the native side lists, opens and deletes them.
  let recItems = $state([]), recStorage = $state(''), recWarn = $state(null), opfsOk = $state(true);
  let lrec = $state.raw(null);
  const lrecRate = new LocalRecRate();
  function refreshRecordings() { questCtl.listRecordings(); }
  function onRecClosed(name, bytes, err) {
    if (sess.localWish) sess = { ...sess, localWish: false };
    if (err) console.error('[webgs] local recording ended with error', err, name);
    questCtl.listRecordings();
  }
  function delRecording(name) { questCtl.deleteRecording(name); questCtl.listRecordings(); }
  function dlRecording(name) { questCtl.openRecording(name); }

  osdFontList().catch(() => {});   // the config form's font choices

  // Only the core-stats half of Telemetry is used: the native side measures the video.
  const tele = new Telemetry(null);

  const questCtl = createQuestController(typeof window !== 'undefined' ? window.MaburQuest : null, {
    onSessionState: (s) => {
      sess = { ...sess, ...s };
      if (s.state !== 'live' && s.state !== 'connecting') {
        sess = { ...sess, recWish: false, localWish: false };
        ui.params = null;
        ui.paramsAt = null;
        if (otaDlState.state === 'starting') otaDlState = defaultOtaDownload();
        questVideo = noVideo();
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
    onChannel: (n) => saveRememberedChannel(storageSafe(), n),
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

  const live = $derived(sess.state === 'live');
  const busy = $derived(sess.state === 'connecting' || sess.state === 'stopping');
  const shownMode = $derived(live || busy ? sess.mode : ui.mode);
  const showRelayAddr = $derived(relayFieldVisible(relaySavedAtLoad, ui.relayFieldOpen));
  const blocker = $derived(sessionBlocker(ui.cfg, ui.mode, ui.radio, location.protocol, showRelayAddr ? ui.relayAddr : ''));

  // 200 ms view refresh, plus one on every bridge push.
  let view = $state(null), groups = $state([]), spark = $state('0,24 100,24');
  let tag = $state({ label: 'Disconnected', on: false });
  let core = $state.raw(null);
  let rec = $state({ state: 'unknown', err: null }), recMs = $state(0);
  let burnRecMs = $state(0);
  let questRecMs = $state(0);
  // The headset display's refresh (GS mode): the VTX tab offers only the
  // camera rates that match it.
  let displayHz = $state(null);
  function refresh() {
    const nowMs = performance.timeOrigin + performance.now();
    core = live ? tele.core : null;
    displayHz = live && sess.mode === 'gs' ? quest.displayHz : null;
    const sr = sessionRec(live, effectiveTarget(sessionCfg.dvr, sess.mode), core);
    rec = sr.rec;
    lrec = lrecRate.update(live, sr.local, nowMs);
    ({ view, groups, spark, tag } = pageViews({
      sess, live, mode: shownMode, core, idleW: pageWidth(ui.cfg, ui.mode), sessionCfg, cfg: ui.cfg,
      page: questVideo.page, videoSize: questVideo.videoSize, colour: questVideo.colour,
      ausRate: tele.ausRate, hitches60: questVideo.hitches60, hitchesTotal: questVideo.hitchesTotal,
      seg: questVideo.seg, lrec, phase: () => questVideo.phase, spark: questVideo.spark,
      hiddenBanner: false, hasPicture: false,
    }));
    recClock.update(rec.state, nowMs);
    recMs = recClock.elapsedMs(nowMs);
    burnRecMs = quest.burnDvr && quest.burnDvrStartedAt
      ? Math.max(0, Date.now() - quest.burnDvrStartedAt)
      : 0;
    questRecMs = quest.questRec && quest.questRecStartedAt
      ? Math.max(0, Date.now() - quest.questRecStartedAt)
      : 0;
    const armState = armStateFromCore(flatten(core));
    const recRunning = recOn || recWaiting || sess.recWish || sess.localWish;
    const otaRunning = otaProgressInfo(otaState, otaDlState).active;
    const armEnabled =
      live && Boolean(quest.recordOnArm) && !otaRunning && (!recDisabled || recRunning);
    const armAction = armRec.step(armEnabled, quest.disarmStopS, armState, recRunning, nowMs);
    if (armAction === ARM_ACTION.START) setQuestRecording(true);
    else if (armAction === ARM_ACTION.STOP) setQuestRecording(false);
  }

  function connect() {
    if (blocker) return;
    sessionCfg = saveForConnect();
    if (sess.state !== 'idle' && sess.state !== 'error') return;
    sess = { ...sess, error: null, notice: null };
    tele.reset();
    questVideo = noVideo();
    questCtl.connect({
      ...sessionArgs(sessionCfg, ui.mode, ui.key, storageSafe()),
      relay: ui.radio === 'relay' ? relayTarget(showRelayAddr ? ui.relayAddr : '') : '',
    });
    refresh();
  }
  function disconnect() { questCtl.disconnect(); refresh(); }

  function onCfgChange(next, label) {
    applyCfg(next, label);
    questCtl.setColortrans(next.colortrans);
    questCtl.setOsdFont(next.osdFont);
    questCtl.setPhaseLock(next.phaseLock);
  }

  const recTarget = $derived(effectiveTarget((live || busy ? sessionCfg : ui.cfg).dvr, live || busy ? sess.mode : ui.mode));
  const recCovers = $derived(targetCovers(recTarget));
  const dvrBurnOsd = $derived(quest.dvrBurnOsd !== false);
  const burnRecOn = $derived(!!quest.burnDvr);
  const recOn = $derived(rec.state === 'recording' || burnRecOn);
  const recWaiting = $derived(rec.state === 'waiting');
  const dvrActive = $derived(recOn || recWaiting || sess.localWish || sess.recWish);
  const activeRecMs = $derived(burnRecOn ? burnRecMs : recMs);
  const vtxReady = $derived(vtxRecReady(live, sess.mode, core));
  const localReady = $derived(localRecReady(live, opfsOk, core, dvrBurnOsd));
  const gate = $derived(recGate({ target: recTarget, vtxReady, localReady }));
  const recDisabled = $derived(gate.disabled);
  const dvrLabel = $derived(recOn ? `Rec ${formatClock(activeRecMs)}` : (recWaiting || sess.localWish) ? 'Sync…'
    : (rec.state === 'error' || quest.burnDvrError) ? 'Rec!' : 'Record');
  const questRecOn = $derived(!!quest.questRec);
  const questRecStarting = $derived(!!quest.questRecStarting);
  const questRecLabel = $derived(questRecOn ? formatClock(questRecMs)
    : questRecStarting ? 'Allow…' : 'Passthrough record');
  const recTitle = $derived(recTitleText({ rec, burnErr: quest.burnDvrError, target: recTarget, live, localReady,
    vtxFallback: gate.vtxFallback }));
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
  // is stopped by the press), plus our own wishes. A press also overrides
  // record-on-arm until the next arm.
  function toggleRec() {
    if (recDisabled) return;
    armRec.onManual();
    setQuestRecording(!(recOn || recWaiting || sess.recWish || sess.localWish));
    refresh();
  }

  let copyTimer = null;
  async function copyStats() {
    const text = copyStatsPayload(tele.statsRing, questVideo.seg);
    if (questCtl.native) {
      questCtl.copyText(text);
      copyMsg = 'copied';
    } else {
      copyMsg = await copyText(text, 'copy failed (see console)');
    }
    clearTimeout(copyTimer);
    copyTimer = setTimeout(() => { copyMsg = ''; }, 3000);
  }

  async function copyCalReport() {
    const text = formatCalReport(calState);
    if (questCtl.native) {
      questCtl.copyText(text);
      calCopyMsg = 'copied';
    } else {
      calCopyMsg = await copyText(text, 'copy failed');
    }
    clearTimeout(calCopyTimer);
    calCopyTimer = setTimeout(() => { calCopyMsg = ''; }, 3000);
  }

  // A keyboard on the headset: R records, as on the page.
  function onKey(e) { if (keyAction(e) === 'rec') toggleRec(); }

  onMount(() => {
    const iv = setInterval(refresh, 200);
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
  });
</script>

<svelte:window onkeydown={onKey} />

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
      keyFp={keyFingerprint(ui.key)} onLoadKey={loadKeyFile} onClearKey={clearKey} fonts={ui.osdFonts} />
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

{#snippet recList()}
  <Recordings items={recItems} active={live && (sess.localWish || lrec?.state === 'waiting' || lrec?.state === 'recording' || quest.burnDvr) ? (quest.burnDvrName || core?.lrec_name || null) : null}
    storage={recStorage} warn={recWarn} available={opfsOk} onDownload={dlRecording} onDelete={delRecording} />
{/snippet}

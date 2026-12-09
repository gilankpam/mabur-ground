// Native Quest APK bridge + spatial display state helpers.
// Used when running inside the Quest Android WebView (window.MaburQuest) or
// previewing the sidepane in a browser with ?quest=1.

export const QUEST_MIN_SCREEN_M = 0.7;
export const QUEST_MAX_SCREEN_M = 3.6;
export const QUEST_DEFAULT_SCREEN_M = 1.92;
export const QUEST_MIN_FOV_DEG = 35;
export const QUEST_MAX_FOV_DEG = 95;
export const QUEST_DEFAULT_FOV_DEG = 62;

export function isQuestHost(win = globalThis) {
  if (!win) return false;
  if (win.MaburQuest) return true;
  try {
    const search = win.location?.search ?? '';
    return new URLSearchParams(search).get('quest') === '1';
  } catch {
    return false;
  }
}

export function defaultQuestState() {
  return {
    fpvGoggles: false,
    passthrough: true,
    settingsVisibleInGoggles: true,
    handTrackingEnabled: true,
    disableHandsWhenArmed: true,
    droneArmed: false,
    linkStatsOnFpv: true,
    linkStatsFloating: false,
    screenWidthM: QUEST_DEFAULT_SCREEN_M,
    gogglesFovDeg: QUEST_DEFAULT_FOV_DEG,
    usbAttached: false,
    usbName: '',
    displayHz: null,
    questRec: false,
    questRecStarting: false,
    questRecStartedAt: null,
    questRecError: null,
    dvrBurnOsd: true,
    recordOnArm: false,
    disarmStopS: 5,
    burnDvr: false,
    burnDvrStartedAt: null,
    burnDvrName: '',
    burnDvrError: null,
  };
}

export function clampScreenWidth(m) {
  const n = Number(m);
  if (!Number.isFinite(n)) return QUEST_DEFAULT_SCREEN_M;
  return Math.round(Math.min(QUEST_MAX_SCREEN_M, Math.max(QUEST_MIN_SCREEN_M, n)) * 100) / 100;
}

export function clampGogglesFov(deg) {
  const n = Number(deg);
  if (!Number.isFinite(n)) return QUEST_DEFAULT_FOV_DEG;
  return Math.round(Math.min(QUEST_MAX_FOV_DEG, Math.max(QUEST_MIN_FOV_DEG, n)));
}

export function createQuestController(host, callbacks = {}) {
  const cb = {
    onSessionState: callbacks.onSessionState || (() => {}),
    onStats: callbacks.onStats || (() => {}),
    onParams: callbacks.onParams || (() => {}),
    onCalState: callbacks.onCalState || (() => {}),
    onOtaState: callbacks.onOtaState || (() => {}),
    onOtaCheck: callbacks.onOtaCheck || (() => {}),
    onOtaDownload: callbacks.onOtaDownload || (() => {}),
    onChannel: callbacks.onChannel || (() => {}),
    onRecClosed: callbacks.onRecClosed || (() => {}),
    onQuestState: callbacks.onQuestState || (() => {}),
    onRecordings: callbacks.onRecordings || (() => {}),
  };

  const call = (method, ...args) => {
    if (!host || typeof host[method] !== 'function') return undefined;
    return host[method](...args);
  };

  const parseJson = (raw) => {
    if (typeof raw !== 'string') return raw;
    try { return JSON.parse(raw); } catch { return null; }
  };

  const handlers = {
    onSessionState: (raw) => {
      const s = parseJson(raw);
      if (s) cb.onSessionState(s);
    },
    onStats: (raw) => {
      const s = parseJson(raw);
      if (s) cb.onStats(typeof raw === 'string' ? raw : JSON.stringify(raw), s);
    },
    onParams: (raw) => {
      const p = parseJson(raw);
      if (p) cb.onParams(p);
    },
    onCalState: (raw) => {
      const c = parseJson(raw);
      if (c) cb.onCalState(c);
    },
    onOtaState: (raw) => {
      const o = parseJson(raw);
      if (o) cb.onOtaState(o);
    },
    onOtaCheck: (raw) => {
      const c = parseJson(raw);
      if (c) cb.onOtaCheck(c);
    },
    onOtaDownload: (raw) => {
      const d = parseJson(raw);
      if (d) cb.onOtaDownload(d);
    },
    onChannel: (ch) => {
      const n = Number(ch);
      if (Number.isInteger(n) && n > 0) cb.onChannel(n);
    },
    onRecClosed: (name, bytes, err) => {
      cb.onRecClosed(String(name || ''), Number(bytes || 0), Number(err || 0));
    },
    onQuestState: (raw) => {
      const q = parseJson(raw);
      if (q) cb.onQuestState(q);
    },
    onRecordings: (raw) => {
      const r = parseJson(raw);
      if (r) cb.onRecordings(r);
    },
  };

  return {
    native: Boolean(host),
    handlers,
    connect: ({ mode, ch, w, overlayToml, relay }) => {
      if (!host) {
        cb.onSessionState({
          state: 'error',
          mode,
          ch,
          w,
          error: 'Native Quest host unavailable (browser preview mode).',
        });
        return;
      }
      call('connect', String(mode), Number(ch), Number(w), String(overlayToml || ''), String(relay || ''));
    },
    disconnect: () => call('disconnect'),
    setRec: (on) => call('setRec', Boolean(on)),
    setLocalRec: (name) => call('setLocalRec', name ? String(name) : ''),
    setBurnDvr: (name) => {
      const nextName = name ? String(name) : '';
      if (!host) {
        const on = nextName.length > 0;
        cb.onQuestState({
          burnDvr: on,
          burnDvrStartedAt: on ? Date.now() : null,
          burnDvrName: nextName,
          burnDvrError: null,
        });
      }
      call('setBurnDvr', nextName);
    },
    setQuestRec: (on) => {
      const next = Boolean(on);
      if (!host) {
        cb.onQuestState({
          questRec: next,
          questRecStarting: false,
          questRecStartedAt: next ? Date.now() : null,
          questRecError: null,
        });
      }
      call('setQuestRec', next);
    },
    paramSet: (id, text) => call('paramSet', String(id), String(text)),
    paramRefresh: () => call('paramRefresh'),
    calStart: (tokens = []) =>
      call('calStart', Array.isArray(tokens) ? tokens.join(',') : String(tokens || '')),
    calAbort: () => call('calAbort'),
    otaCheck: (channel, board, currentVersion = '') =>
      call('otaCheck', String(channel || 'stable'), String(board || ''), String(currentVersion || '')),
    otaStart: (binaryUrl, sha256Url, targetVersion = '') =>
      call('otaStart', String(binaryUrl || ''), String(sha256Url || ''), String(targetVersion || '')),
    otaCancel: () => call('otaCancel'),
    otaRefreshIdent: () => call('otaRefreshIdent'),
    setColortrans: (on) => call('setColortrans', Boolean(on)),
    setOsdFont: (id) => call('setOsdFont', String(id || 'btfl')),
    setPhaseLock: (on) => call('setPhaseLock', Boolean(on)),
    setFpvGoggles: (on) => {
      const next = Boolean(on);
      if (!host) cb.onQuestState({ fpvGoggles: next, passthrough: !next });
      call('setFpvGoggles', next);
    },
    recenterWindows: () => call('recenterWindows'),
    setScreenWidth: (m) => {
      const clamped = clampScreenWidth(m);
      if (!host) cb.onQuestState({ screenWidthM: clamped });
      call('setScreenWidth', clamped);
    },
    setGogglesFov: (deg) => {
      const clamped = clampGogglesFov(deg);
      if (!host) cb.onQuestState({ gogglesFovDeg: clamped });
      call('setGogglesFov', clamped);
    },
    setGogglesSettingsVisible: (visible) => {
      const v = Boolean(visible);
      if (!host) cb.onQuestState({ settingsVisibleInGoggles: v });
      call('setGogglesSettingsVisible', v);
    },
    setHandTracking: (on) => {
      const next = Boolean(on);
      if (!host) cb.onQuestState({ handTrackingEnabled: next });
      call('setHandTracking', next);
    },
    setDisableHandsWhenArmed: (on) => {
      const next = Boolean(on);
      if (!host) cb.onQuestState({ disableHandsWhenArmed: next });
      call('setDisableHandsWhenArmed', next);
    },
    setLinkStatsOnFpv: (on) => {
      const next = Boolean(on);
      if (!host) {
        cb.onQuestState(
          next ? { linkStatsOnFpv: true, linkStatsFloating: false } : { linkStatsOnFpv: false },
        );
      }
      call('setLinkStatsOnFpv', next);
    },
    setLinkStatsFloating: (on) => {
      const next = Boolean(on);
      if (!host) {
        cb.onQuestState(
          next ? { linkStatsFloating: true, linkStatsOnFpv: false } : { linkStatsFloating: false },
        );
      }
      call('setLinkStatsFloating', next);
    },
    requestUsbPermission: () => call('requestUsbPermission'),
    requestState: () => call('requestState'),
    listRecordings: () => {
      const res = call('listRecordings');
      const parsed = parseJson(res);
      if (parsed) cb.onRecordings(parsed);
      return parsed;
    },
    deleteRecording: (name) => call('deleteRecording', String(name)),
    openRecording: (name) => call('openRecording', String(name)),
    copyText: (text) => call('copyText', String(text || '')),
  };
}

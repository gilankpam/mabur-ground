// App-level UI state (handoff "State"). Svelte 5 runes module.
import { loadConfig, loadKey, saveConfig, saveKey, parseKeyText } from './config.js';
import { loadRelayCustom, keyFingerprint } from './logic.mjs';
import { loadFontList } from './osdfonts.js';

export function storageSafe() {
  try { return localStorage; } catch { return null; }
}

function initialMode() {
  const q = new URLSearchParams(location.search).get('mode');
  if (q === 'gs' || q === 'spotter') return q;
  try {
    const last = JSON.parse(localStorage.getItem('webgs.last') || 'null');
    if (last && (last.mode === 'gs' || last.mode === 'spotter')) return last.mode;
  } catch { /* storage unavailable */ }
  return 'spotter';   // safety default: never command a drone by accident
}

function initialCfg() {
  return loadConfig(storageSafe(), new URLSearchParams(location.search));
}

function resumeFlags() {
  // Set by the reload fallback (session stop timeout): land on Config.
  try {
    const v = sessionStorage.getItem('webgs.resume');
    sessionStorage.removeItem('webgs.resume');
    return v ? JSON.parse(v) : null;
  } catch { return null; }
}

const resume = resumeFlags();

function lastSaved() {
  try { return JSON.parse(localStorage.getItem('webgs.last') || 'null') || {}; } catch { return {}; }
}
const saved = lastSaved();

export const ui = $state({
  tab: resume ? 'config' : 'stats',
  fs: false,
  cfgOpen: !!resume,
  statsVisible: true,
  floatOpen: true,
  fpos: null,
  applied: '',
  mode: initialMode(),
  cfg: initialCfg(),
  key: loadKey(storageSafe()),
  radio: saved.radio === 'relay' || saved.radio === 'both' ? saved.radio : 'usb',
  relayAddr: loadRelayCustom(saved),   // typed override; '' = use RELAY_DEFAULT
  relayFieldOpen: false,               // a Connect this visit found no relay
  tick: 0,
  // Selectable OSD fonts, filled at startup from public/fonts/index.json.
  osdFonts: [],
  sideTab: 'config',                   // ConfigSide's own Config|VTX segment
  params: null,                        // the latest onParams push, null while disconnected
  paramsAt: null,                      // Date.now() when that push arrived (VtxPanel's "accepted" fade)
});

// Field visibility is decided by what was saved when the page loaded, so
// clearing the field hides it from the next visit, not mid-edit.
export const relaySavedAtLoad = ui.relayAddr !== '';

export function saveMode(mode, radio = 'usb', relayCustom = '') {
  try { localStorage.setItem('webgs.last', JSON.stringify({ mode, radio, relayCustom: String(relayCustom).trim() })); } catch { /* ignore */ }
}

export function reloadToConfig() {
  try { sessionStorage.setItem('webgs.resume', '1'); } catch { /* ignore */ }
  location.reload();
}

// Connect freezes the form: mode, radio and config are saved, and the
// session runs on a copy that later edits do not touch.
export function saveForConnect() {
  saveMode(ui.mode, ui.radio, ui.relayAddr);
  saveConfig(storageSafe(), $state.snapshot(ui.cfg));
  return structuredClone($state.snapshot(ui.cfg));
}

export function applyCfg(next, label) {
  ui.cfg = next;
  saveConfig(storageSafe(), $state.snapshot(next));
  ui.applied = `${label} · saved ${new Date().toTimeString().slice(0, 8)}`;
}

export async function loadKeyFile(file) {
  try {
    const hex = parseKeyText(await file.text());
    ui.key = hex; saveKey(storageSafe(), hex);
    ui.applied = `Link key loaded (${keyFingerprint(hex)}) · ${new Date().toTimeString().slice(0, 8)}`;
  } catch (e) { ui.applied = `Link key not loaded: ${e.message}`; }
}

export function clearKey() { ui.key = null; saveKey(storageSafe(), null); ui.applied = 'Link key cleared (default key)'; }

// The font list (public/fonts/index.json, shipped and precached with every
// build) is the only source of font files, Betaflight included, and fills
// the config form's font choices. A failed load is retried by the next call.
let fontListP = null;
export const osdFontList = () => (fontListP ??= loadFontList(fetch, document.baseURI).then(
  (l) => { ui.osdFonts = l; return l; },
  (e) => { fontListP = null; throw e; }));

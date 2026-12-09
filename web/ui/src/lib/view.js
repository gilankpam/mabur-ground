// Core stats + page metrics -> display strings for the Stats tab, the
// floating panel, the Debug tab and the live status line. Pure.
import { formatBytes } from './localrec.js';
import { sparkPoints } from './metrics.js';

const D = '–';
const has = (v) => v !== null && v !== undefined && !(typeof v === 'number' && Number.isNaN(v));
const fx = (v, d) => (has(v) ? Number(v).toFixed(d) : D);
const fmt = (v, d = 1, suf = '') => (has(v) ? Number(v).toFixed(d) + suf : D);

// The sideport line (docs/observability.md) -> the flat keys the views below
// read. Absent sections read as null/undefined, so the first line of a
// session (no drone telemetry, no rtt, no controller) renders as dashes. A
// spotter has no scan or hop: the exporter's rest values are not shown.
export function flatten(s) {
  if (!s) return s;
  const l = s.link, d = s.drone, spot = s.mode === 'spotter';
  const temp = d?.sys?.soc_temp_c;
  return {
    ...s,
    session: l?.state === 'session', key_mismatch: l?.state === 'key_mismatch',
    version_mismatch: l?.state === 'version_mismatch',
    drone_rc_version: l?.drone_rc_version, key_fp: l?.key_fp, channel: l?.channel,
    mcs: l?.op?.mcs, bw: l?.op?.bw, rung: l?.ctl ? l.ctl.rung.idx : -1, probe: l?.probe?.state,
    pre_fec_loss: l?.pre_fec_loss, residual: l?.residual_loss,
    rtt_ms: l?.rtt?.ms, rtt_min_ms: l?.rtt?.min_ms, pts_off_us: l?.rtt?.pts_off_us,
    scan_state: spot ? null : s.scan?.state, scan_rounds: s.scan?.rounds, scan_pick: s.scan?.pick,
    hop: spot ? null : s.hop,
    uplink_pct: d?.rcf?.delivery_pct ?? null, uplink: d?.rcf?.uplink ?? 'none',
    drone_state: d?.state, drone_temp_c: temp === -128 ? null : temp,
    // Old telemetry is not a reading: low_power is the drone's, last heard tlm_age_ms ago.
    drone_lp: d && d.tlm_age_ms <= 3000 ? d.low_power : null,
    drone_armed: d && d.tlm_age_ms <= 3000 ? (d.armed ?? null) : null,
    nack: l?.nack ?? null,
    aus: l?.video?.clean, trunc: l?.video?.truncated, salvaged: l?.video?.slice_salvaged,
    bodies: (s.cards || []).reduce((n, c) => n + (c.frames || 0), 0),
  };
}

export function latencyNow(snap, mode) {
  const w1 = snap?.w1 || {};
  if (mode === 'gs') {
    const e = w1['capture→glass (GS)'];
    return e && e.n > 0 ? e.p50 : null;
  }
  const parts = ['fec', 'handoff', 'decode', 'present'].map((k) => w1[k]);
  if (parts.some((e) => !e || e.n === 0)) return null;
  return parts.reduce((n, e) => n + e.p50, 0);
}

const signed = (v, d = 0) => (has(v) ? (Number(v) >= 0 ? '+' : '') + Number(v).toFixed(d) : D);

// Phase lock Debug group (docs/phase-lock.md "Web GS"): phase is
// PhaseController.snapshot(), or null when there is no live GS session to
// report on (dashes). A spotter never steers (it sends 0, "Wire" in
// docs/phase-lock.md), so its group collapses to the same single n/a row
// the NACK group uses; a disabled lock to a single `off` row, since the
// C++ state behind it is not steering anything.
function phaseGroup(phase, spot) {
  if (spot) return { title: 'Phase lock', rows: [{ k: 'state', v: 'n/a' }] };
  if (!phase) {
    return { title: 'Phase lock', rows: [
      { k: 'state', v: D }, { k: 'offset', v: D }, { k: 'rates', v: D }, { k: 'hold', v: D },
    ] };
  }
  if (!phase.enabled) return { title: 'Phase lock', rows: [{ k: 'state', v: 'off' }] };
  const mismatch = phase.mismatch ? ' · mismatch' : '';
  return {
    title: 'Phase lock',
    rows: [
      { k: 'state', v: `${phase.state} · err ${fx(phase.errMs, 1)} ms` },
      { k: 'offset', v: `${signed(phase.offset)} mfps (centre ${signed(phase.centre)})` },
      { k: 'rates', v: `panel ${fx(phase.panelHz, 3)} Hz · drone ${fx(phase.srcHz, 3)} Hz${mismatch}`,
        tone: phase.mismatch ? 'low' : '' },
      { k: 'hold', v: `held ${phase.held} · late ${phase.late} · displaced ${phase.displaced}` },
    ],
  };
}

// ch/w: the session's start channel and width; cfg: the form (the
// disconnected header line shows its link channel, or "auto"; while
// connecting it shows ch).
export function statsView({ connected, connecting = false, mode, ch, w, core: line, page, sessionCfg, cfg, videoSize, colour }) {
  const core = flatten(line);
  const on = !!connected && !!core;
  const spot = mode === 'spotter';
  const pinned = !spot && sessionCfg.staticMcs >= 0;
  const n = sessionCfg.ladder.length;
  const rung = on && !spot && !pinned && core.rung >= 0 ? core.rung : -1;
  const rssi = on ? core.rssi_dbm : null;
  const bar = (r) => (has(r) ? Math.max(5, Math.min(100, (r + 90) / 60 * 100)) : 0);
  // One row per GS card (the video class's RSSI/SNR); a down card dashes.
  // Not connected: one dashed row.
  const cards = on && core.cards?.length
    ? core.cards.map((c) => {
      const s0 = c.up ? c.classes?.s0 : null;
      return { idx: c.id, tx: !spot && core.link?.tx_card === c.id, rssi: fx(s0?.rssi, 0), snr: fx(s0?.snr, 0),
        barPct: bar(s0?.rssi) };
    })
    : [{ idx: 0, tx: !spot, rssi: D, snr: D, barPct: 0 }];
  const liveCh = on && has(core.channel) ? core.channel : ch;
  const state = !on ? '' : core.scan_state === 'scouting' ? 'scanning' : core.scan_state === 'moving' ? 'moving'
    : core.hop && core.hop.state && core.hop.state !== 'idle' ? 'hop'
    : core.follow_state && core.follow_state !== 'locked' ? core.follow_state : '';   // spotter: following | sweeping
  // Connecting, or live before the first STATS: the member --ch starts on
  // (the pin, the remembered member or the first), not the form's "auto" --
  // the core has not reported yet.
  const idle = (connecting || (connected && !core)) ? String(ch) : cfg ? (cfg.link === 'auto' ? 'auto' : String(cfg.link)) : String(ch);
  return {
    mcs: on && core.mcs >= 0 ? String(core.mcs) : D,
    bw: on && core.bw ? String(core.bw) : D,
    rungNum: rung >= 0 ? String(rung + 1) : D,
    rungCount: String(n),
    rungMode: spot ? '' : pinned ? 'Pinned' : 'Adaptive',   // spotter: no ladder, no label
    // A spotter drives no ladder: one unlit full-width line, not a rung per segment.
    segs: spot ? [false] : sessionCfg.ladder.map((_, i) => rung >= 0 && i <= rung),
    chLine: `${on ? liveCh : idle} · ${w} MHz${state ? ' · ' + state : ''}`,
    cards,
    bestRssi: fx(rssi, 0),
    // Telem.soc_temp_c, 1 Hz; the core sends null until a Telem with a
    // reading lands (-128 on the wire = the drone has no thermal source).
    droneTemp: on ? fx(core.drone_temp_c, 0) : D,
    ...uplinkCell(on && !spot ? core : null),
    preLoss: on && has(core.pre_fec_loss) ? (core.pre_fec_loss * 100).toFixed(1) : D,
    postLoss: on && has(core.residual) ? (core.residual * 100).toFixed(2) : D,
    bitrate: on && page ? fx(page.bitrateMbps, 1) : D,
    latency: on && page ? fx(page.latencyMs, 0) : D,
    fps: on && page ? fx(page.fps, 0) : D,
    jitter: on && page ? fx(page.jitterMs, 1) : D,
    codecLine: (on && videoSize ? `H.265 · ${videoSize.w}×${videoSize.h}` : 'H.265')
      + (colour === 'colortrans' ? ' · colortrans' : colour === 'unavailable' ? ' · colortrans unavailable' : ''),
    latencyCaption: spot ? 'rx→glass latency, last 12 s' : 'Latency, last 12 s',
  };
}

function segCell(e) {
  if (!e || e.n === 0) return D;
  return `p99 ${fmt(e.p99)} max ${fmt(e.max)}`;
}
function segRow(name, seg) {
  const a = (seg.w1 || {})[name], b = (seg.w60 || {})[name];
  if ((!a || a.n === 0) && (!b || b.n === 0)) return D;
  return `${segCell(a)} | ${segCell(b)}`;
}

// Uplink delivery, computed by the core (gs/src/uplink_delivery.h):
// uplink_pct is the share of our RCFs the drone accepted over ~10 s, and
// uplink the state to colour it by. Dead reads 0 whatever the window still
// holds; idle (the GS sends no RCFs) and stale (old drone Telem) dim.
// core is null when disconnected or a spotter (it sends no RCFs).
function uplinkCell(core) {
  if (!core) return { uplink: D, uplinkTone: '' };
  const pct = has(core.uplink_pct) ? String(core.uplink_pct) : D;
  switch (core.uplink) {
    case 'ok': return { uplink: pct, uplinkTone: '' };
    case 'low': return { uplink: pct, uplinkTone: 'low' };
    case 'dead': return { uplink: '0', uplinkTone: 'dead' };
    case 'idle': return { uplink: D, uplinkTone: 'dim' };
    case 'stale': return { uplink: pct, uplinkTone: 'dim' };
    default: return { uplink: D, uplinkTone: '' };
  }
}

// rateBps = bytes/s over the last stats tick (App computes it).
function lrecText(l) {
  if (!l || l.state === 'off' || l.state === 'unknown') return 'off';
  if (l.state === 'waiting') return 'waiting for sync';
  const size = formatBytes(l.bytes || 0);
  if (l.state === 'error') return `error · ${size}`;
  return `${l.state} · ${size} · ${((l.rateBps || 0) * 8 / 1e6).toFixed(1)} Mb/s`;
}

// phase: PhaseController.snapshot(), or null.
export function debugGroups({ connected, mode, core: line, ausRate, hitches60, hitchesTotal, seg, lrec, phase = null }) {
  const core = flatten(line);
  const on = !!connected && !!core;
  const spot = mode === 'spotter';
  // By the fields the line carries, not by `radio`: a USB + relay roster
  // carries both sets. The USB rows stay unless only relay fields are there.
  const hasRelay = on && core.relay_state != null;
  const usbRows = !hasRelay || core.usb_p99_us != null;
  const v = (x) => (on ? x : D);
  const rows = (pairs) => pairs.map(([k, val]) => ({ k, v: String(val) }));
  const groups = [
    { title: 'Link', rows: rows([
      ['mode', v(core?.mode)], ['session', v(core?.session ? 'yes' : 'no')],
      ['peer_acked', v(spot ? 'n/a' : core?.peer_acked ? 'yes' : 'no')],
      ['rung', v(core?.rung >= 0 ? core.rung : D)], ['mcs', v(core?.mcs >= 0 ? core.mcs : D)],
      ['width', v(core?.bw ? core.bw + ' MHz' : D)], ['probe', v(core?.probe || 'off')],
      ['key', v(core?.key_fp)], ['key_mismatch', v(core?.key_mismatch ? 'yes' : 'no')],
      ['version_mismatch', v(core?.version_mismatch ? 'yes' : 'no')],
    ]) },
    // Scan/hop state is GS-only (null in spotter); a spotter with a follower
    // shows its follow state; replay-shaped stats show just the channel.
    { title: 'Channel', rows: rows(core?.scan_state != null ? [
      ['channel', v(core.channel ?? D)],
      ['scan', v(`${core.scan_state} · ${core.scan_rounds ?? 0} rounds · pick ${core.scan_pick ?? D}`)],
      ['hop', v(core.hop ? `${core.hop.state} · ${core.hop.verdict}` : D)],
      ['hop target', v(core.hop?.target ?? D)], ['hop epoch', v(core.hop?.epoch ?? D)],
      ['hops / holds', v(core.hop ? `${core.hop.hops} / ${core.hop.holds}` : D)],
    ] : core?.follow_state != null ? [
      ['channel', v(core.channel ?? D)],
      ['follow', v(`${core.follow_state} · ${core.follows ?? 0} follows`)],
    ] : [['channel', v(core?.channel ?? D)]]) },
    { title: 'Radio', rows: rows([
      ['pre-FEC loss', v(has(core?.pre_fec_loss) ? (core.pre_fec_loss * 100).toFixed(1) + ' %' : D)],
      ['residual', v(has(core?.residual) ? (core.residual * 100).toFixed(2) + ' %' : D)],
      ['SNR', v(fmt(core?.snr_db, 1, ' dB'))], ['RSSI', v(fmt(core?.rssi_dbm, 1, ' dBm'))],
      ['RTT', v(!spot && has(core?.rtt_ms) ? `${fmt(core.rtt_ms)} ms (min ${fmt(core.rtt_min_ms)} ms)` : D)],
      ['RCF heard %', v(!spot && has(core?.uplink_pct) ? String(core.uplink_pct) : D)],
    ]) },
    // One row per GS card: the video class's RSSI/SNR, the window's loss.
    { title: 'Cards', rows: !on || !core.cards ? [{ k: 'cards', v: D }] : core.cards.map((c) => {
      const s0 = c.classes?.s0;
      return c.up
        ? { k: `card ${c.id} (${c.kind})`,
            v: `${fmt(s0?.rssi, 0, ' dBm')} · ${fmt(s0?.snr, 0, ' dB')} · ${fmt(c.loss_pct, 1, ' % loss')}` }
        : { k: `card ${c.id} (${c.kind})`, v: 'down', tone: 'low' };
    }) },
    { title: 'Drone', rows: rows([
      ['drone_state', v(core?.drone_state ?? D)], ['drone_rcf_rx', v(core?.drone_rcf_rx ?? D)],
      ['IDR req', v(spot ? 'n/a' : core?.idr_req ?? D)],
    ]) },
    { title: 'Client', rows: rows([
      ['AUs/s', v(on ? ausRate : D)], ['hitches', v(`${hitches60} last 60s (total ${hitchesTotal})`)],
      ['local rec', v(lrecText(lrec))],
    ]) },
    // The USB latency/txfail rows are meaningless over a relay radio (no
    // USB transfers, no local TX queue -- tx/fail/refused live in the Relay
    // group instead), so they're left out entirely rather than shown as D.
    { title: 'Latency (ms; 1 s | 60 s windows)', rows: rows([
      ...(!usbRows ? [] : [['usb (core, 1 s)',
        v(has(core?.usb_p99_us) ? `p99 ${fmt(core.usb_p99_us / 1000)} max ${fmt(core.usb_max_us / 1000)}` : D)]]),
      ['fec (core, first→complete)', v(segRow('fec', seg))],
      ['handoff', v(segRow('handoff', seg))], ['decode', v(segRow('decode', seg))],
      ['present', v(segRow('present', seg))],
      ['capture→glass', v(spot ? 'needs GS mode' : segRow('capture→glass (GS)', seg))],
    ]) },
    { title: 'Counters', rows: rows([
      ['bodies', v(core?.bodies ?? D)], ['aus', v(core?.aus ?? D)], ['trunc', v(core?.trunc ?? D)],
      ['trunc base', v(core?.trunc_base ?? D)],
      // Slice salvage (docs/slices.md): truncated AUs the core rebuilt into a
      // decodable picture -- a subset of trunc.
      ['salvaged', v(core?.salvaged ?? D)],
      ['sends', v(core?.sends ?? D)], ['rcf_sent', v(core?.rcf_sent ?? D)],
      ...(!usbRows ? [] : [['txfail', v(core?.txfail ?? D)]]),
      ['qdrop', v(core?.qdrop ?? D)],
    ]) },
  ];
  // Software NACK (fec-nack): the line's link.nack, absent when off or in
  // spotter mode. Cumulative counts; fill ms + /s over the last 1 s.
  const nk = core?.nack;
  const nv = (x) => (x == null ? D : x);
  groups.push({ title: 'NACK', rows: rows(!on ? [['state', D]]
    : spot ? [['state', 'n/a']]
      : !nk ? [['state', 'off']]
        : [
          ['requests', `${nk.requests} (${nk.syms_requested} syms, ${nk.tail_requests} tail)`],
          ['sent / repeats', `${core.nack_sent} / ${nk.repeats}`],
          ['filled / late / wasted', `${nk.filled} / ${nk.late_fill} / ${nk.wasted}`],
          ['dropped / suppressed / lead', `${nk.dropped_deadline} / ${nk.suppressed} / ${nk.lead_skipped}`],
          ['fill ms p50 / p90 / max', `${nv(nk.fill_ms?.p50)} / ${nv(nk.fill_ms?.p90)} / ${nv(nk.fill_ms?.max)}`
            + (nk.fill_pps == null ? '' : ` (${fmt(nk.fill_pps, 1)}/s)`)],
          ['settle', `${nk.settle_ms} ms`],
          ['drone rx / syms / refused', `${core.drone_nack_rx} / ${core.drone_retx_syms} / ${core.drone_retx_refused}`],
        ]) });
  groups.push(phaseGroup(phase, spot));
  if (hasRelay) {
    const SEC = ['HT20', 'HT40+', 'HT40-'];
    groups.push({ title: 'Relay', rows: rows([
      ['channel', core.relay_state === 1 ? 'retuning' : `${core.relay_ch} ${SEC[core.relay_sec] ?? '?'}`],
      ['owner', core.relay_you_own ? 'yes' : 'no'],
      ['tuned', core.relay_owned ? 'yes' : 'no'],
      ['frames', core.relay_frames], ['seq gaps', core.relay_gaps],
      ['ring drops rx / tx', `${core.relay_rx_drops} / ${core.relay_tx_ring_drops}`],
      ['tx / fail / refused', `${core.relay_tx} / ${core.relay_tx_fail} / ${core.relay_tx_refused}`],
      ['your drops', core.relay_your_drops],
    ]) });
  }
  return groups;
}

// Live-state message over the video. Before the first picture of a Connect
// the screen is black, so say what the page is waiting for; after it, a
// frozen gate shows nothing here: the last frame stays up while the page
// requests an IDR.
export function statusText({ state, mode, ch, core: line, sinceStartMs, w, hiddenBanner, hasPicture }) {
  if (state !== 'live') return '';
  const core = flatten(line);
  let primary = '';
  const shownCh = has(core?.channel) ? core.channel : ch;
  if (mode === 'gs' && core?.key_mismatch) {
    primary = `Drone rejects our link key (${core.key_fp ?? '?'}) — load the same mabur.key on both ends`;
  } else if (mode === 'gs' && core?.version_mismatch) {
    const d = core.drone_rc_version, g = core.rc_version;
    primary = `Drone runs RC ${d}, this ground station RC ${g} — ` +
      (d < g ? 'update the drone' : 'update the ground station');
  } else {
    const noPeer = mode === 'gs' && core?.peer_acked !== true;
    if (noPeer && core && core.peer_acked === false && sinceStartMs >= 10000) {
      primary = `No drone on ch ${shownCh} / ${w} MHz (still trying)`;
    } else if (!hasPicture) {
      primary = noPeer ? `Searching for drone on ch ${shownCh} / ${w} MHz…` : 'Waiting for video…';
    }
  }
  const banner = hiddenBanner ? 'GS mode keeps flying the link while this tab is hidden.' : '';
  return [primary, banner].filter(Boolean).join('\n');
}

export function linkTag({ state, mode, core: line }) {
  const core = flatten(line);
  if (state === 'connecting') return { label: 'Connecting…', on: false };
  if (state === 'stopping') return { label: 'Disconnecting…', on: false };
  if (state !== 'live') return { label: 'Disconnected', on: false };
  if (mode === 'spotter') return { label: 'Spotter', on: true };
  if (core?.key_mismatch) return { label: 'Key mismatch', on: false };
  if (core?.version_mismatch) return { label: 'Update needed', on: false };
  return { label: core?.session && core?.peer_acked ? 'Linked' : 'Searching', on: true };
}

// Every view the page's 200 ms refresh rebuilds, from one snapshot of the
// session and of whatever measures its video. Before Connect the Stats tab
// shows the form's config and width; `phase` is read only on a live GS.
export function pageViews({ sess, live, mode, core, idleW, sessionCfg, cfg, page, videoSize, colour,
  ausRate, hitches60, hitchesTotal, seg, lrec, phase, spark, hiddenBanner, hasPicture }) {
  return {
    view: statsView({ connected: live, connecting: sess.state === 'connecting', mode, ch: sess.ch,
      w: live ? sess.w : idleW, core, page: live ? page : null, sessionCfg: live ? sessionCfg : cfg, cfg,
      videoSize, colour: live ? colour : null }),
    groups: debugGroups({ connected: live, mode, core, ausRate, hitches60, hitchesTotal,
      seg: seg || { w1: {}, w60: {} }, lrec, phase: live && sess.mode === 'gs' ? phase() : null }),
    spark: live ? sparkPoints(spark) : '0,24 100,24',
    tag: linkTag({ state: sess.state, mode: sess.mode, core }),
    status: statusText({ state: sess.state, mode: sess.mode, ch: sess.ch, w: sess.w, core,
      sinceStartMs: sess.startedAt ? Date.now() - sess.startedAt : 0, hiddenBanner, hasPicture }),
  };
}

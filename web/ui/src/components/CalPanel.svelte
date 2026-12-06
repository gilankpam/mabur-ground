<script>
  import Icon from './Icon.svelte';
  import { canStartCal, formatEff } from '../lib/cal_view.mjs';

  let {
    cal,
    onStart = () => {},
    onAbort = () => {},
    onCopy = () => {},
    copyMsg = '',
  } = $props();

  let useDefault = $state(true);
  let selected = $state({
    power20: true,
    cap20: true,
    power40: false,
    cap40: false,
  });

  const SWEEP_ITEMS = [
    { token: 'power20', label: 'Wall 20', bw: 20 },
    { token: 'cap20', label: 'Cap 20', bw: 20 },
    { token: 'power40', label: 'Wall 40', bw: 40 },
    { token: 'cap40', label: 'Cap 40', bw: 40 },
  ];

  const STATE_LABELS = {
    idle: 'Idle',
    picking: 'Picking ch',
    await_ack: 'Await ack',
    sweep: 'Sweeping',
    await_done: 'Settling',
    analyze: 'Analyzing',
    apply: 'Applying',
    done: 'Done',
    failed: 'Failed',
  };

  const gate = $derived(canStartCal(cal));
  const effBw = $derived(Number(cal?.effectiveWidth || 20));
  const active = $derived(!!cal?.active);
  const chosenTokens = $derived(
    SWEEP_ITEMS.filter((s) => selected[s.token] && (s.bw === 20 || effBw === 40)).map((s) => s.token),
  );
  const startDisabled = $derived(active || !gate.ok || (!useDefault && chosenTokens.length === 0));

  const pct = $derived.by(() => {
    const idx = Number(cal?.cellIdx || 0);
    const total = Number(cal?.cellCount || 0);
    if (total <= 0) return 0;
    return Math.max(0, Math.min(100, Math.round((idx / total) * 100)));
  });

  const results = $derived(
    (cal?.results || []).filter(
      (w) => w && (w.haveWalls || w.haveEff || w.effUnknown || w.applyReason),
    ),
  );

  function toggleToken(tok) {
    useDefault = false;
    selected[tok] = !selected[tok];
  }

  function startRun() {
    if (startDisabled) return;
    onStart(useDefault ? [] : chosenTokens);
  }

  function tagTone(st) {
    if (active) return 'tag-accent';
    if (st === 'done') return 'tag-good';
    if (st === 'failed') return 'tag-err';
    return 'tag-neutral';
  }
</script>

<div class="qstack">
  <div class="card cardg">
    <div class="cal-hdr">
      <span class="card-kicker">RF Calibration (maburcal)</span>
      <span class="tag {tagTone(cal?.state)}">{STATE_LABELS[cal?.state] || cal?.state || 'Idle'}</span>
    </div>

    {#if gate.reason}
      <div class="cal-banner warn">
        <Icon name="info" size="15px" />
        <span>{gate.reason}</span>
      </div>
    {:else if active}
      <div class="cal-banner live">
        <Icon name="broadcast" size="15px" />
        <span>
          {cal.state === 'picking'
            ? `Selecting quietest channel (${cal.pickNote || 'measuring'})…`
            : `Sweep ${cal.sweepIdx}/${cal.sweepCount} · ${cal.kind || 'power'} ${cal.bw || effBw} MHz · CH ${cal.channel || '-'}`}
        </span>
      </div>
    {:else}
      <div class="cal-banner ok">
        <Icon name="check-circle" size="15px" />
        <span>
          Ready · max {effBw} MHz · default: {(cal?.defaultSweeps || []).join(', ') || 'power20, cap20'}
        </span>
      </div>
    {/if}

    <div class="field">
      <span class="fieldlabel">Sweeps</span>
      <div class="cal-chips">
        <button
          type="button"
          class="chip cal-chip"
          class:on={useDefault}
          disabled={active}
          onclick={() => (useDefault = true)}
        >
          Auto default
        </button>
        {#each SWEEP_ITEMS as item}
          {@const dis40 = item.bw === 40 && effBw < 40}
          <button
            type="button"
            class="chip cal-chip"
            class:on={!useDefault && selected[item.token] && !dis40}
            disabled={active || dis40}
            onclick={() => toggleToken(item.token)}
          >
            {item.label}
          </button>
        {/each}
      </div>
      <div class="hint">
        Triggers drone self-measured TX power walls (8812EU) and measures capacity efficiency over the air. Keep props off and drone bench-mounted.
      </div>
    </div>

    <div class="cal-actions">
      {#if active}
        <button type="button" class="btn btn-secondary cal-btn cal-abort" onclick={onAbort}>
          <Icon name="stop" size="17px" />Abort calibration
        </button>
      {:else}
        <button
          type="button"
          class="btn btn-primary cal-btn"
          disabled={startDisabled}
          onclick={startRun}
        >
          <Icon name="broadcast" size="17px" />Start calibration
        </button>
      {/if}
    </div>

    {#if cal?.radioSilent}
      <div class="cal-banner silent">
        <Icon name="warning" size="15px" />
        <span>GS transmitter silenced for clean sweep measurement (uplink resumes automatically after sweep).</span>
      </div>
    {/if}

    {#if active || cal?.state === 'done' || cal?.state === 'failed'}
      <div class="cal-prog-box">
        <div class="cal-prog-meta num">
          <span>
            {#if cal.sweepCount > 0}
              Sweep {cal.sweepIdx}/{cal.sweepCount} · {(cal.sweeps || []).join(' → ')}
            {:else}
              Channel pick
            {/if}
          </span>
          {#if cal.cellCount > 0}
            <span>
              {cal.kind === 'wall'
                ? `${cal.cellIdx}s / ${cal.cellCount}s (${pct}%)`
                : `${cal.cellIdx}/${cal.cellCount} (${pct}%)`}
            </span>
          {/if}
        </div>
        {#if cal.cellCount > 0}
          <div class="cal-bar"><div class="cal-bar-fill" style="width:{pct}%"></div></div>
        {/if}
        {#if cal.stampMismatch > 0}
          <div class="cal-warn-line num">stamp mismatch dropped frames: {cal.stampMismatch}</div>
        {/if}
      </div>
    {/if}

    {#if cal?.lastError}
      <div class="qmsg err">{cal.lastError}</div>
    {/if}
    {#if cal?.failReason}
      <div class="qmsg err">{cal.failReason}</div>
    {/if}
    {#if cal?.skipped?.length}
      <div class="cal-banner warn">
        <Icon name="info" size="15px" />
        <span>Skipped: {cal.skipped.map((s) => (s.reason ? `${s.token} (${s.reason})` : s.token)).join(', ')}</span>
      </div>
    {/if}
  </div>

  {#if results.length > 0}
    <div class="card cardg">
      <div class="cal-hdr">
        <span class="card-kicker">Results (margin {Number(cal?.marginDb ?? 1).toFixed(2)} dB)</span>
        <button type="button" class="btn btn-secondary cal-copy" onclick={onCopy}>
          {copyMsg || 'Copy report'}
        </button>
      </div>

      {#each results as w (w.bw)}
        <div class="cal-width-block">
          <div class="cal-width-hdr">
            <span class="cal-width-title num">{w.bw} MHz</span>
            <span class="tag {w.applied ? 'tag-good' : 'tag-neutral'}">
              {w.applied ? 'Applied to drone' : 'Not applied'}
            </span>
          </div>
          {#if w.haveWalls && w.anchor !== null && w.anchor !== undefined}
            <div class="cal-apply-note num">
              CH {w.wallChannel ?? '-'} · anchor {w.anchor} · floor {Number(w.floorEvmDb ?? 0).toFixed(1)} dB
            </div>
          {/if}
          {#if w.applyReason && w.applyReason !== 'ok'}
            <div class="cal-apply-note">{w.applyReason}</div>
          {/if}
          {#if w.effUnknown}
            <div class="cal-apply-note warn">Capacity SweepDone timed out — efficiency not written.</div>
          {:else if w.haveEff && !w.haveWalls}
            <div class="cal-apply-note">Efficiency measured at existing TXAGC walls.</div>
          {/if}

          <div class="cal-table-wrap">
            <table class="cal-table num">
              <thead>
                <tr>
                  <th>Rate</th>
                  <th>Wall</th>
                  <th>Park</th>
                  <th>Eff</th>
                  <th>Flags</th>
                </tr>
              </thead>
              <tbody>
                {#each w.rates as r (r.rate)}
                  <tr>
                    <td>MCS{r.rate}</td>
                    <td>{r.wall ?? '-'}</td>
                    <td>{r.park ?? '-'}</td>
                    <td>{formatEff(r.eff)}</td>
                    <td class="cal-flags">
                      {#if r.flags?.length}
                        {r.flags.join(', ')}
                      {:else}
                        <span class="dim4">—</span>
                      {/if}
                    </td>
                  </tr>
                {/each}
              </tbody>
            </table>
          </div>
        </div>
      {/each}
    </div>
  {/if}

  {#if cal?.logs?.length}
    <div class="card cardg">
      <div class="cal-hdr">
        <span class="card-kicker">Calibration Log</span>
        {#if cal.logPath}
          <span class="dim4 num cal-log-path">cal.log saved</span>
        {/if}
      </div>
      <div class="cal-logs num">
        {#each cal.logs as line, idx (idx)}
          <div class="cal-log-line">{line}</div>
        {/each}
      </div>
    </div>
  {/if}
</div>

<style>
  .cal-hdr { display: flex; align-items: center; justify-content: space-between; gap: 8px; flex-wrap: wrap; }
  .cal-banner {
    display: flex; align-items: flex-start; gap: 7px; padding: 6px 8px;
    border-radius: var(--radius-md); font-size: 12px; line-height: 1.3;
    background: var(--color-surface); border: 1px solid var(--color-divider);
  }
  .cal-banner.ok { color: var(--color-accent-300); }
  .cal-banner.live { color: var(--color-accent-100); border-color: var(--color-accent); }
  .cal-banner.warn { color: var(--color-status-caution); }
  .cal-banner.silent { color: var(--color-status-caution); background: color-mix(in srgb, var(--color-surface) 85%, #442a00); }
  .cal-chips { display: flex; flex-wrap: wrap; gap: 5px; }
  .cal-chip { min-height: 32px; padding: 4px 10px; font-size: 12px; }
  .cal-chip.on {
    background: var(--color-accent-800); border-color: var(--color-accent); color: var(--color-accent-100);
  }
  .cal-actions { display: flex; gap: 8px; }
  .cal-btn { width: 100%; min-height: 38px; font-size: 13px; }
  .cal-abort { border-color: var(--color-status-caution); color: var(--color-status-caution); }
  .cal-prog-box {
    display: flex; flex-direction: column; gap: 6px; padding: 8px 10px;
    border-radius: var(--radius-md); background: var(--color-surface);
    border: 1px solid var(--color-divider);
  }
  .cal-prog-meta { display: flex; justify-content: space-between; gap: 8px; font-size: 12px; flex-wrap: wrap; }
  .cal-bar { width: 100%; height: 8px; border-radius: 999px; background: rgba(255, 255, 255, 0.08); overflow: hidden; }
  .cal-bar-fill { height: 100%; background: var(--color-accent); transition: width 150ms linear; }
  .cal-warn-line { font-size: 11px; color: var(--color-status-caution); }
  .cal-copy { min-height: 30px; padding: 4px 10px; font-size: 12px; }
  .cal-width-block { display: flex; flex-direction: column; gap: 6px; padding-top: 6px; border-top: 1px solid var(--color-divider); }
  .cal-width-hdr { display: flex; align-items: center; justify-content: space-between; gap: 8px; }
  .cal-width-title { font-weight: 700; font-size: 13px; }
  .cal-apply-note { font-size: 11px; color: var(--color-neutral-300); }
  .cal-apply-note.warn { color: var(--color-status-caution); }
  .cal-table-wrap { width: 100%; overflow-x: auto; }
  .cal-table { width: 100%; border-collapse: collapse; font-size: 12px; text-align: right; }
  .cal-table th, .cal-table td { padding: 5px 6px; border-bottom: 1px solid var(--color-divider); white-space: nowrap; }
  .cal-table th:first-child, .cal-table td:first-child,
  .cal-table th:last-child, .cal-table td:last-child { text-align: left; }
  .cal-table th { color: var(--color-neutral-400); font-weight: 600; }
  .cal-flags { color: var(--color-status-caution); white-space: normal !important; min-width: 90px; }
  .v-ok { color: #7ae582; }
  .v-warn { color: var(--color-status-caution); }
  .v-err { color: #ff7a7a; }
  .tag-good { background: rgba(68, 178, 96, 0.18); border-color: rgba(122, 229, 130, 0.45); color: #9ff0a6; }
  .tag-err { background: rgba(220, 68, 68, 0.18); border-color: rgba(255, 122, 122, 0.45); color: #ffb3b3; }
  .cal-log-path { font-size: 11px; }
  .cal-logs { display: flex; flex-direction: column; gap: 4px; max-height: 180px; overflow-y: auto; font-size: 11px; color: var(--color-neutral-300); }
  .cal-log-line { word-break: break-word; }
</style>

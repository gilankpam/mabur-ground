<script>
  import Icon from './Icon.svelte';
  import {
    canCheckOta,
    compareSemver,
    formatBytesShort,
    otaProgressInfo,
  } from '../lib/ota_view.mjs';

  let {
    ota,
    check,
    dl,
    calActive = false,
    onCheck = () => {},
    onStart = () => {},
    onCancel = () => {},
    onRefreshIdent = () => {},
  } = $props();

  let channel = $state('stable');

  const gate = $derived(canCheckOta(ota));
  const prog = $derived(otaProgressInfo(ota, dl));
  const release = $derived(check?.release ?? null);
  const relCmp = $derived(
    ota?.ident?.version && release?.version ? compareSemver(ota.ident.version, release.version) : null,
  );
  const terminalTone = $derived(
    dl?.state === 'error' || ota?.state === 'error'
      ? 'err'
      : ota?.state === 'done'
        ? 'ok'
        : ota?.state === 'cancelled'
          ? 'warn'
          : null,
  );
  const terminalMsg = $derived(
    dl?.state === 'error' ? dl.message : ota?.message || '',
  );
  const statusTag = $derived.by(() => {
    if (prog.active) return { text: prog.phase, cls: 'tag-accent' };
    if (ota?.versionMismatch) return { text: 'RC mismatch', cls: 'tag-warn' };
    if (ota?.state === 'done') return { text: 'Updated', cls: 'tag-good' };
    if (ota?.state === 'error' || dl?.state === 'error') return { text: 'Failed', cls: 'tag-err' };
    if (relCmp === 'newer' || relCmp === 'different') return { text: 'Update ready', cls: 'tag-accent' };
    if (relCmp === 'same') return { text: 'Up to date', cls: 'tag-good' };
    return { text: ota?.ident?.version || 'Idle', cls: 'tag-neutral' };
  });

  function handleCheck() {
    if (!gate.ok || check?.checking || prog.active) {
      console.warn('[ota] handleCheck blocked', { ok: gate.ok, checking: check?.checking, active: prog.active });
      return;
    }
    console.log('[ota] handleCheck', channel, ota.ident?.board || '', ota.ident?.version || '');
    onCheck(channel, ota.ident?.board || '', ota.ident?.version || '');
  }

  function handleStart() {
    if (!release?.url || !gate.ok || prog.active || calActive) {
      console.warn('[ota] handleStart blocked', { hasUrl: !!release?.url, ok: gate.ok, active: prog.active, calActive });
      return;
    }
    console.log('[ota] handleStart', release.version || '', release.url);
    onStart(release.url, release.sha256Url || `${release.url}.sha256`, release.version || '');
  }
</script>

<div class="card cardg ota-card">
  <div class="ota-hdr">
    <span class="card-kicker">Drone Firmware (OTA)</span>
    <span class="tag num {statusTag.cls}">{statusTag.text}</span>
  </div>

  {#if ota?.versionMismatch}
    <div class="ota-banner warn">
      <Icon name="warning" size="15px" />
      <span>
        Drone RC v{ota.droneRcVersion ?? '?'} ≠ GS v{ota.ourRcVersion}. Update the drone firmware over this recovery lane to restore link.
      </span>
    </div>
  {/if}

  {#if ota?.ident}
    <div class="ota-ident num">
      <div class="ota-ident-meta">
        <span>{ota.ident.version}</span>
        <span class="dim4">·</span>
        <span>{ota.ident.board}</span>
        {#if ota.ident.chip}
          <span class="dim4">·</span>
          <span class="dim4">{ota.ident.chip}</span>
        {/if}
      </div>
      {#if !prog.active}
        <button type="button" class="btn btn-ghost ota-mini" onclick={onRefreshIdent}>
          Re-read
        </button>
      {/if}
    </div>
  {:else if gate.reason}
    <div class="ota-banner warn">
      <Icon name="info" size="15px" />
      <span>{gate.reason}</span>
      {#if ota?.identGaveUp && !prog.active}
        <button type="button" class="btn btn-ghost ota-mini" onclick={onRefreshIdent}>
          Retry
        </button>
      {/if}
    </div>
  {/if}

  <div class="ota-controls">
    <div class="seg" role="radiogroup" aria-label="Release channel" style="flex:1;min-width:0">
      <label class="seg-opt qseg">
        <input
          type="radio"
          name="ota-ch"
          checked={channel === 'stable'}
          disabled={prog.active || check?.checking}
          onchange={() => (channel = 'stable')}
        />
        Stable ({ota?.stableMinor ?? 'unavailable'})
      </label>
      <label class="seg-opt qseg">
        <input
          type="radio"
          name="ota-ch"
          checked={channel === 'snapshot'}
          disabled={prog.active || check?.checking}
          onchange={() => (channel = 'snapshot')}
        />
        Snapshot
      </label>
    </div>
    <button
      type="button"
      class="btn btn-secondary ota-check-btn"
      disabled={!gate.ok || !!check?.checking || prog.active}
      onclick={handleCheck}
    >
      {check?.checking ? 'Checking…' : 'Check update'}
    </button>
  </div>

  {#if check?.error}
    <div class="qmsg err">{check.error}</div>
  {/if}

  {#if release && !prog.active}
    <div class="ota-release">
      <div class="ota-rel-top num">
        <span class="ota-rel-ver">{release.version}</span>
        {#if release.size > 0}
          <span class="dim4">{formatBytesShort(release.size)}</span>
        {/if}
        <span class="tag {relCmp === 'same' ? 'tag-good' : 'tag-accent'}" style="margin-left:auto">
          {relCmp === 'same' ? 'Installed' : relCmp === 'newer' ? 'Newer' : 'Available'}
        </span>
      </div>
      {#if release.changelog?.length}
        <ul class="ota-notes">
          {#each release.changelog as line}
            <li>{line}</li>
          {/each}
        </ul>
      {/if}
      <button
        type="button"
        class="btn btn-primary ota-install-btn"
        disabled={!gate.ok || calActive}
        onclick={handleStart}
      >
        <Icon name="broadcast" size="16px" />
        {#if calActive}
          Finish calibration before updating
        {:else if relCmp === 'same'}
          Reinstall {release.version} over radio
        {:else}
          Install {release.version} over radio
        {/if}
      </button>
      <div class="hint">
        Props off · Keep drone powered on through the 40 s trial window (rolls back automatically if video fails).
      </div>
    </div>
  {/if}

  {#if prog.active}
    <div class="ota-prog-box">
      <div class="ota-prog-meta num">
        <span>{prog.label}</span>
        {#if prog.detail}
          <span>{prog.detail}</span>
        {/if}
      </div>
      <div class="ota-bar">
        <div class="ota-bar-fill" style="width:{prog.pct}%"></div>
      </div>
      {#if prog.warning}
        <div class="ota-banner warn">
          <Icon name="warning" size="14px" />
          <span>{prog.warning}</span>
        </div>
      {/if}
      {#if prog.canCancel}
        <button type="button" class="btn btn-secondary ota-cancel-btn" onclick={onCancel}>
          <Icon name="stop" size="15px" />Cancel update
        </button>
      {/if}
    </div>
  {/if}

  {#if !prog.active && terminalMsg}
    <div class="ota-banner {terminalTone}">
      <Icon name={terminalTone === 'ok' ? 'check-circle' : 'warning'} size="15px" />
      <span>{terminalMsg}</span>
    </div>
  {/if}
</div>

<style>
  .ota-hdr { display: flex; align-items: center; justify-content: space-between; gap: 8px; }
  .ota-banner {
    display: flex; align-items: flex-start; gap: 7px; padding: 6px 8px;
    border-radius: var(--radius-md); font-size: 11px; line-height: 1.3;
    background: var(--color-surface); border: 1px solid var(--color-divider);
  }
  .ota-banner.warn { color: var(--color-status-caution); }
  .ota-banner.ok { color: #9ff0a6; border-color: rgba(122, 229, 130, 0.45); background: rgba(68, 178, 96, 0.14); }
  .ota-banner.err { color: #ffb3b3; border-color: rgba(255, 122, 122, 0.45); background: rgba(220, 68, 68, 0.16); }
  .ota-ident {
    display: flex; align-items: center; justify-content: space-between; gap: 6px;
    padding: 5px 8px; border-radius: var(--radius-md); background: var(--color-surface);
    border: 1px solid var(--color-divider); font-size: 11px;
  }
  .ota-ident-meta { display: flex; align-items: center; gap: 5px; flex-wrap: wrap; min-width: 0; }
  .ota-mini { min-height: 26px !important; padding: 2px 7px; font-size: 11px; flex: none; margin-left: auto; }
  .ota-controls { display: flex; gap: 6px; align-items: stretch; }
  .ota-controls .qseg { font-size: 11px; padding: 4px 6px; }
  .ota-check-btn { flex: none; padding: 4px 10px; font-size: 12px; white-space: nowrap; }
  .ota-release {
    display: flex; flex-direction: column; gap: 6px; padding: 8px;
    border-radius: var(--radius-md); background: var(--color-surface);
    border: 1px solid var(--color-divider);
  }
  .ota-rel-top { display: flex; align-items: center; gap: 8px; font-size: 12px; }
  .ota-rel-ver { font-weight: 700; }
  .ota-notes { margin: 0; padding-left: 16px; font-size: 11px; color: var(--color-neutral-300); display: flex; flex-direction: column; gap: 2px; }
  .ota-install-btn { width: 100%; font-size: 12px; }
  .ota-prog-box {
    display: flex; flex-direction: column; gap: 6px; padding: 8px;
    border-radius: var(--radius-md); background: var(--color-surface);
    border: 1px solid var(--color-divider);
  }
  .ota-prog-meta { display: flex; justify-content: space-between; gap: 8px; font-size: 11px; flex-wrap: wrap; }
  .ota-bar { width: 100%; height: 8px; border-radius: 999px; background: rgba(255, 255, 255, 0.08); overflow: hidden; }
  .ota-bar-fill { height: 100%; background: var(--color-accent); transition: width 150ms linear; }
  .ota-cancel-btn { width: 100%; font-size: 12px; border-color: var(--color-status-caution); color: var(--color-status-caution); }
  .tag-good { background: rgba(68, 178, 96, 0.18); border-color: rgba(122, 229, 130, 0.45); color: #9ff0a6; }
  .tag-warn { background: rgba(245, 166, 35, 0.18); border-color: rgba(245, 166, 35, 0.45); color: var(--color-status-caution); }
  .tag-err { background: rgba(220, 68, 68, 0.18); border-color: rgba(255, 122, 122, 0.45); color: #ffb3b3; }
</style>

<script>
  import Icon from './Icon.svelte';
  import RecDot from './RecDot.svelte';
  import StatsGroups from './StatsGroups.svelte';
  import DebugTables from './DebugTables.svelte';
  import {
    clampScreenWidth,
    clampGogglesFov,
    QUEST_MIN_SCREEN_M,
    QUEST_MAX_SCREEN_M,
    QUEST_MIN_FOV_DEG,
    QUEST_MAX_FOV_DEG,
    QUEST_DEFAULT_FOV_DEG,
  } from '../lib/quest_bridge.js';
  import { DISARM_STOP_CHOICES } from '../lib/arm_record.mjs';

  let {
    tab, onTab,
    tag, chLine = '', live = false, busy = false, stopping = false,
    mode = 'spotter', onMode = () => {},
    radio = 'usb', onRadio = () => {},
    relayAddr = '', onRelayAddr = () => {}, showAddr = false,
    blocker = null, error = null, notice = null,
    onConnect = () => {}, onDisconnect = () => {},
    rec = false, recLabel = 'Record', recDisabled = true, recTitle = '', recErr = null, onRec = () => {},
    dvrBurnOsd = true, dvrActive = false, onDvrBurnOsd = () => {},
    recordOnArm = false, disarmStopS = 5, armStateMissing = false,
    onRecordOnArm = () => {}, onDisarmStopS = () => {},
    questRecOn = false, questRecStarting = false, questRecLabel = 'Passthrough record', questRecError = null, onQuestRec = () => {},
    v, spark, groups, onCopy = () => {}, copyMsg = '',
    quest = {},
    onFpvGoggles = () => {},
    onScreenWidth = () => {},
    onGogglesFov = () => {},
    onHandTracking = () => {},
    onDisableHandsWhenArmed = () => {},
    linkStatsMode = 'fpv',
    onLinkStatsMode = () => {},
    onRequestUsb = () => {},
    calActive = false,
    otaActive = false,
    otaMismatch = false,
    otaBannerText = '',
    config, vtx, cal,
  } = $props();

  // Android WebViews inside a VirtualDisplay/Presentation cannot open native
  // <select> OS AlertDialogs inside the headset, so intercept <select> taps and
  // render a touch/ray-friendly in-DOM sheet inside the panel instead.
  let selectSheet = $state(null);
  let rootEl = $state(null);

  function onPanelPointerDown(e) {
    const sel = e.target?.closest?.('select');
    if (!sel || sel.disabled) return;
    e.preventDefault();
    e.stopPropagation();
    const labelEl = sel.id ? rootEl?.querySelector(`label[for="${CSS.escape(sel.id)}"]`) : null;
    const title = labelEl?.textContent?.trim() || sel.getAttribute('aria-label') || 'Select option';
    const options = [...sel.options].map((o) => ({
      value: o.value,
      label: o.textContent || o.value,
      disabled: o.disabled,
      selected: o.value === sel.value,
    }));
    selectSheet = { sel, title, options };
  }

  function pickSelectOption(val) {
    const s = selectSheet;
    selectSheet = null;
    if (!s?.sel) return;
    s.sel.value = val;
    s.sel.dispatchEvent(new Event('change', { bubbles: true }));
  }

</script>

<!-- svelte-ignore a11y_no_static_element_interactions -->
<div class="qroot mono" bind:this={rootEl} onpointerdowncapture={onPanelPointerDown}>
  <header class="qhdr rule-h">
    <div class="qbrand">
      <img class="qlogo" src="./maburxr-icon.png" width="20" height="20" alt="" />
      <span class="nav-brand" style="margin:0;font-size:14px">MaburXR</span>
      <span class="tag {tag.on ? 'tag-accent' : 'tag-neutral'}" style="gap:5px;padding:2px 7px;font-size:11px">
        <span class="dot" class:on={tag.on}></span>{tag.label}
      </span>
      <span class="tag tag-neutral num" style="padding:2px 7px;font-size:11px">CH {chLine}</span>
      <button type="button" class="btn btn-secondary qfocus-btn"
        onclick={() => onFpvGoggles(true)}
        title="Hide tablet, turn off passthrough, and lock FPV screen to headset view (press B or recenter view to exit)">
        <Icon name="corners-out" size="13px" />FPV Focus
      </button>
    </div>

    {#if quest.droneArmed && quest.disableHandsWhenArmed !== false}
      <div class="qgoggles-note">
        <Icon name="info" size="13px" />
        <span>Drone armed · Hand tracking paused (controllers active).</span>
      </div>
    {:else if quest.handTrackingEnabled === false}
      <div class="qgoggles-note">
        <Icon name="info" size="13px" />
        <span>Hand tracking off (controllers active).</span>
      </div>
    {/if}

    {#if otaMismatch}
      <button type="button" class="qota-warn" onclick={() => onTab('vtx')}>
        <Icon name="warning" size="14px" />
        <span>{otaBannerText || 'Drone firmware mismatch — Tap to update →'}</span>
      </button>
    {/if}
  </header>

  <section class="qconn rule-h">
    <div class="qaction-bar">
      {#if live}
        <button class="btn btn-secondary qbig" type="button" onclick={onDisconnect}>
          <Icon name="plugs" size="16px" />Disconnect
        </button>
      {:else}
        <button class="btn btn-primary qbig" type="button" onclick={onConnect} disabled={busy || !!blocker}>
          <Icon name="plugs-connected" size="16px" />
          {busy ? (stopping ? 'Disconnecting…' : 'Connecting…') : (mode === 'spotter' ? 'Connect as spotter' : 'Connect')}
        </button>
      {/if}

      <button class="btn qrec-btn num {rec ? 'qrec-active' : 'btn-secondary'}" type="button"
        onclick={onRec} disabled={recDisabled} title={recTitle}>
        <RecDot on={rec} size={10} /><span>{recLabel}</span>
      </button>

      <button class="btn qrec-btn num {questRecOn ? 'qrec-active' : 'btn-secondary'}" type="button"
        onclick={onQuestRec} disabled={questRecStarting}
        title="Record what the Quest goggles display (MediaProjection)">
        <RecDot on={questRecOn} size={10} /><span>{questRecLabel}</span>
      </button>
    </div>

    {#if recErr}<div class="qmsg err">{recErr}</div>{/if}
    {#if questRecError}<div class="qmsg err">{questRecError}</div>{/if}

    {#if !live && !busy}
      <div class="qpre">
        <div class="seg" style="width:100%">
          <label class="seg-opt qseg"><input type="radio" name="q-mode" checked={mode === 'gs'} disabled={busy}
            onchange={() => onMode('gs')}><Icon name="broadcast" size="14px" />Ground station</label>
          <label class="seg-opt qseg"><input type="radio" name="q-mode" checked={mode === 'spotter'} disabled={busy}
            onchange={() => onMode('spotter')}><Icon name="binoculars" size="14px" />Spotter</label>
        </div>

        <div class="qpre-radio-row">
          <div class="seg" style="flex:1;min-width:0">
            <label class="seg-opt qseg"><input type="radio" name="q-radio" checked={radio === 'usb'} disabled={busy}
              onchange={() => onRadio('usb')}><Icon name="plugs" size="14px" />USB-C</label>
            <label class="seg-opt qseg"><input type="radio" name="q-radio" checked={radio === 'relay'} disabled={busy}
              onchange={() => onRadio('relay')}><Icon name="broadcast" size="14px" />CPE relay</label>
          </div>

          {#if radio === 'usb'}
            <div class="qusb">
              <span class="dim4" style="font-size:11px;flex:1;min-width:0;overflow:hidden;text-overflow:ellipsis;white-space:nowrap">
                {quest.usbAttached ? (quest.usbName || 'Realtek 88xx') : 'No USB dongle'}
              </span>
              {#if !quest.usbAttached}
                <button type="button" class="btn btn-ghost qscan-btn" onclick={onRequestUsb}>Scan USB</button>
              {/if}
            </div>
          {/if}
        </div>

        {#if radio === 'relay' && showAddr}
          <input class="input" type="text" value={relayAddr} disabled={busy} spellcheck="false"
            aria-label="CPE relay address" placeholder="10.83.11.1:8310"
            oninput={(e) => onRelayAddr(e.currentTarget.value)} />
        {/if}

        {#if error}<div class="qmsg err">{error}</div>
        {:else if notice}<div class="qmsg">{notice}</div>{/if}
        {#if blocker}<div class="qmsg warn">{blocker}</div>{/if}
      </div>
    {:else if error}
      <div class="qmsg err">{error}</div>
    {:else if notice}
      <div class="qmsg">{notice}</div>
    {/if}
  </section>

  <div class="qtabs-wrap">
    <div class="seg qtabs" style="flex:none">
      <label class="seg-opt qseg"><input type="radio" name="q-tab" checked={tab === 'stats'} onchange={() => onTab('stats')}><Icon name="chart-line-up" />Stats</label>
      <label class="seg-opt qseg"><input type="radio" name="q-tab" checked={tab === 'config'} onchange={() => onTab('config')}><Icon name="sliders-horizontal" />Config</label>
      <label class="seg-opt qseg"><input type="radio" name="q-tab" checked={tab === 'vtx'} onchange={() => onTab('vtx')}><Icon name="broadcast" />VTX{#if otaActive}<span class="dot on"></span>{/if}</label>
      <label class="seg-opt qseg"><input type="radio" name="q-tab" checked={tab === 'cal'} onchange={() => onTab('cal')}>
        <svg viewBox="0 0 24 24" width="15" height="15" fill="none" stroke="currentColor" stroke-width="1.9" aria-hidden="true">
          <circle cx="12" cy="12" r="7"/>
          <circle cx="12" cy="12" r="2.2"/>
          <path d="M12 2v3M12 19v3M2 12h3M19 12h3"/>
        </svg>
        Cal{#if calActive}<span class="dot on"></span>{/if}
      </label>
      <label class="seg-opt qseg"><input type="radio" name="q-tab" checked={tab === 'debug'} onchange={() => onTab('debug')}><Icon name="bug" />Debug</label>
    </div>
  </div>

  <div class="qbody scroll-thin">
    {#if tab === 'stats' && v}
      <div class="qstack">
        <StatsGroups {v} {spark} />
      </div>
    {:else if tab === 'config'}
      <div class="qstack">
        <div class="card cardg">
          <span class="card-kicker">Quest Spatial Display</span>

          <div class="field">
            <div class="qrange-hdr">
              <label for="q-screen-w">Screen width</label>
              <span class="num dim4">{Number(quest.screenWidthM ?? 1.92).toFixed(2)} m</span>
            </div>
            <div class="qstepper">
              <button type="button" class="btn btn-secondary qstep-btn"
                onclick={() => onScreenWidth(clampScreenWidth((quest.screenWidthM ?? 1.92) - 0.15))}>−</button>
              <input id="q-screen-w" type="range" min={QUEST_MIN_SCREEN_M} max={QUEST_MAX_SCREEN_M} step="0.05"
                value={quest.screenWidthM ?? 1.92}
                oninput={(e) => onScreenWidth(e.currentTarget.value)} />
              <button type="button" class="btn btn-secondary qstep-btn"
                onclick={() => onScreenWidth(clampScreenWidth((quest.screenWidthM ?? 1.92) + 0.15))}>+</button>
            </div>
          </div>

          <div class="field">
            <span class="fieldlabel">FPV Focus mode</span>
            <button type="button" class="btn btn-primary qfocus-enter-btn"
              onclick={() => onFpvGoggles(true)}>
              <Icon name="corners-out" size="15px" />Enter FPV Focus
            </button>
            <div class="qrange-hdr" style="margin-top:6px">
              <label for="q-focus-fov">FPV Focus FOV</label>
              <span class="num dim4">{Math.round(Number(quest.gogglesFovDeg ?? QUEST_DEFAULT_FOV_DEG))}°</span>
            </div>
            <div class="qstepper">
              <button type="button" class="btn btn-secondary qstep-btn"
                onclick={() => onGogglesFov(clampGogglesFov((quest.gogglesFovDeg ?? QUEST_DEFAULT_FOV_DEG) - 2))}>−</button>
              <input id="q-focus-fov" type="range" min={QUEST_MIN_FOV_DEG} max={QUEST_MAX_FOV_DEG} step="1"
                value={quest.gogglesFovDeg ?? QUEST_DEFAULT_FOV_DEG}
                oninput={(e) => onGogglesFov(clampGogglesFov(e.currentTarget.value))} />
              <button type="button" class="btn btn-secondary qstep-btn"
                onclick={() => onGogglesFov(clampGogglesFov((quest.gogglesFovDeg ?? QUEST_DEFAULT_FOV_DEG) + 2))}>+</button>
            </div>
            <div class="hint">
              Hides the settings tablet, turns off passthrough, and locks the FPV screen (and Link Stats if enabled) to your headset view. Press B on the right controller or reset/recenter view (hold Meta/Oculus button or hand recenter gesture) to exit.
            </div>
          </div>

          <div class="field">
            <span class="fieldlabel">Hand tracking</span>
            <div class="seg" role="radiogroup">
              <label class="seg-opt qseg"><input type="radio" name="q-ht-en" checked={quest.handTrackingEnabled !== false}
                onchange={() => onHandTracking(true)}>On</label>
              <label class="seg-opt qseg"><input type="radio" name="q-ht-en" checked={quest.handTrackingEnabled === false}
                onchange={() => onHandTracking(false)}>Off</label>
            </div>
          </div>

          <div class="field">
            <span class="fieldlabel">Auto-disable hands when armed</span>
            <div class="seg" role="radiogroup">
              <label class="seg-opt qseg"><input type="radio" name="q-ht-arm" checked={quest.disableHandsWhenArmed !== false}
                onchange={() => onDisableHandsWhenArmed(true)}>On</label>
              <label class="seg-opt qseg"><input type="radio" name="q-ht-arm" checked={quest.disableHandsWhenArmed === false}
                onchange={() => onDisableHandsWhenArmed(false)}>Off</label>
            </div>
            <div class="hint">Pauses hand tracking automatically while armed using FC arm telemetry (requires MSP_ENABLE = 1).</div>
          </div>

          <div class="field">
            <span class="fieldlabel">Link stats</span>
            <div class="seg" role="radiogroup">
              <label class="seg-opt qseg"><input type="radio" name="q-ls-mode" checked={linkStatsMode === 'off'}
                onchange={() => onLinkStatsMode('off')}>Off</label>
              <label class="seg-opt qseg"><input type="radio" name="q-ls-mode" checked={linkStatsMode === 'fpv'}
                onchange={() => onLinkStatsMode('fpv')}>FPV feed</label>
              <label class="seg-opt qseg"><input type="radio" name="q-ls-mode" checked={linkStatsMode === 'window'}
                onchange={() => onLinkStatsMode('window')}>Separate screen</label>
            </div>
            <div class="hint">
              {#if linkStatsMode === 'fpv'}
                Overlays the SBC two-row link stats bar and REC badge on the FPV screen (also burned into OSD DVR).
              {:else if linkStatsMode === 'window'}
                Shows link stats on a separate movable floating screen below the FPV video (point or pinch to move/resize).
              {:else}
                Link stats HUD overlay and floating screen are hidden.
              {/if}
            </div>
          </div>
        </div>

        <div class="card cardg">
          <span class="card-kicker">Quest DVR</span>

          <div class="field">
            <span class="fieldlabel">Record on arm</span>
            <div class="seg" role="radiogroup">
              <label class="seg-opt qseg"><input type="radio" name="q-rec-arm" checked={!recordOnArm}
                onchange={() => onRecordOnArm(false)}>Off</label>
              <label class="seg-opt qseg"><input type="radio" name="q-rec-arm" checked={recordOnArm}
                onchange={() => onRecordOnArm(true)}>On</label>
            </div>
            <div class="hint">Starts recording when the drone arms.</div>
            {#if armStateMissing}
              <div class="qmsg warn">No arm state from drone</div>
            {/if}
          </div>

          {#if recordOnArm}
            <div class="field">
              <span class="fieldlabel">Stop after disarm</span>
              <div class="seg" role="radiogroup">
                {#each DISARM_STOP_CHOICES as sec}
                  <label class="seg-opt qseg"><input type="radio" name="q-arm-stop" checked={disarmStopS === sec}
                    onchange={() => onDisarmStopS(sec)}>{sec === 0 ? 'At once' : `${sec} s`}</label>
                {/each}
              </div>
              <div class="hint">How long after disarm the recording stops. Re-arming in time keeps one file.</div>
            </div>
          {/if}

          <div class="field">
            <span class="fieldlabel">DVR burn-in OSD</span>
            <div class="seg" role="radiogroup">
              <label class="seg-opt qseg"><input type="radio" name="q-dvr-osd" checked={dvrBurnOsd} disabled={dvrActive}
                onchange={() => onDvrBurnOsd(true)}>Burn OSD</label>
              <label class="seg-opt qseg"><input type="radio" name="q-dvr-osd" checked={!dvrBurnOsd} disabled={dvrActive}
                onchange={() => onDvrBurnOsd(false)}>Raw H.265</label>
            </div>
            <div class="hint">
              {dvrBurnOsd
                ? 'Encodes decoded FPV video + MSP OSD + link stats + colour correction to MP4 in Oculus/VideoShots/MaburXR.'
                : 'Saves the untouched raw drone H.265 stream to MP4 without OSD overlays.'}
            </div>
          </div>
        </div>

        {@render config?.()}
      </div>
    {:else if tab === 'vtx'}
      {@render vtx?.()}
    {:else if tab === 'cal'}
      {@render cal?.()}
    {:else}
      <div class="qstack">
        <DebugTables {groups} {onCopy} {copyMsg} />
      </div>
    {/if}
  </div>

  {#if selectSheet}
    <!-- svelte-ignore a11y_click_events_have_key_events -->
    <div class="qsheet-backdrop" onclick={() => (selectSheet = null)}>
      <div class="qsheet glass-panel" onclick={(e) => e.stopPropagation()}>
        <div class="qsheet-hdr">
          <span class="card-kicker">{selectSheet.title}</span>
          <button type="button" class="btn btn-ghost btn-icon" aria-label="Close picker" onclick={() => (selectSheet = null)}>
            <Icon name="x" size="18px" />
          </button>
        </div>
        <div class="qsheet-list scroll-thin">
          {#each selectSheet.options as opt}
            <button type="button" class="btn qsheet-opt {opt.selected ? 'btn-primary' : 'btn-secondary'}"
              disabled={opt.disabled} onclick={() => pickSelectOption(opt.value)}>
              <span>{opt.label}</span>
              {#if opt.selected}<Icon name="check-circle" size="16px" />{/if}
            </button>
          {/each}
        </div>
      </div>
    </div>
  {/if}
</div>

<style>
  .qroot {
    position: absolute; inset: 0; display: flex; flex-direction: column;
    background: color-mix(in srgb, var(--color-bg) 96%, #000);
    color: var(--color-text); font-size: 14px;
    user-select: none; -webkit-user-select: none;
  }
  .qhdr { padding: 8px 12px 7px; display: flex; flex-direction: column; gap: 5px; flex: none; }
  .qbrand { display: flex; align-items: center; gap: 7px; flex-wrap: wrap; }
  .qfocus-btn { margin-left: auto; min-height: 26px !important; padding: 2px 8px; font-size: 11px; gap: 4px; flex: none; }
  .qfocus-enter-btn { width: 100%; font-size: 12px; gap: 6px; }
  .qlogo { width: 20px; height: 20px; border-radius: 5px; flex: none; display: block; }
  .dot { width: 7px; height: 7px; border-radius: 50%; border: 1px solid var(--color-neutral-400); }
  .dot.on { background: var(--color-accent-300); border-color: var(--color-accent-300); }
  .qgoggles-note {
    display: flex; align-items: flex-start; gap: 6px; font-size: 11px;
    color: var(--color-accent-300); line-height: 1.3;
  }
  .qota-warn {
    display: flex; align-items: center; gap: 6px; padding: 5px 8px;
    border-radius: var(--radius-md); border: 1px solid rgba(245, 166, 35, 0.45);
    background: rgba(245, 166, 35, 0.14); color: var(--color-status-caution);
    font: inherit; font-size: 11px; text-align: left; cursor: pointer;
  }
  .qconn { padding: 8px 12px; display: flex; flex-direction: column; gap: 6px; flex: none; }
  .qaction-bar { display: flex; gap: 6px; align-items: stretch; }
  .qbig { flex: 1; min-width: 0; min-height: 36px; padding: 4px 10px; font-size: 12px; white-space: nowrap; }
  .qrec-btn { flex: 0 0 auto; min-height: 36px; gap: 6px; padding: 4px 10px; font-size: 12px; white-space: nowrap; }
  .qrec-active {
    background: var(--color-accent-900);
    border-color: var(--color-accent);
    color: var(--color-accent-100);
  }
  .qpre { display: flex; flex-direction: column; gap: 6px; }
  .qpre-radio-row { display: flex; gap: 6px; align-items: stretch; }
  .qpre .qseg { min-height: 32px; padding: 4px 8px; font-size: 12px; }
  .qusb {
    flex: 1.15; min-width: 0;
    display: flex; align-items: center; gap: 6px; padding: 3px 8px;
    border-radius: var(--radius-md); background: var(--color-surface);
    border: 1px solid var(--color-divider);
  }
  .qscan-btn { min-height: 26px !important; padding: 2px 7px; font-size: 11px; flex: none; }
  .qmsg { font-size: 11px; color: var(--color-neutral-300); padding: 5px 8px; border-radius: var(--radius-md); background: var(--color-surface); line-height: 1.3; }
  .qmsg.err { color: var(--color-accent-100); background: var(--color-accent-900); }
  .qmsg.warn { color: var(--color-status-caution); }
  .qtabs-wrap { padding: 6px 12px 4px; flex: none; }
  .qtabs { width: 100%; }
  .qtabs .qseg { min-height: 34px; padding: 4px 4px; gap: 4px; font-size: 12px; }
  .qbody { flex: 1; min-height: 0; overflow-y: auto; overflow-x: hidden; padding: 6px 12px 16px; touch-action: pan-y; }
  .qstack { display: flex; flex-direction: column; gap: 8px; }
  .qrange-hdr { display: flex; justify-content: space-between; align-items: center; font-size: 12px; margin-bottom: 4px; }
  .qstepper { display: flex; align-items: center; gap: 6px; }
  .qstepper input[type="range"] { flex: 1; accent-color: var(--color-accent); height: 24px; }
  .qstep-btn { width: 36px; height: 34px; padding: 0; font-size: 16px; flex: none; }
  .qsheet-backdrop {
    position: absolute; inset: 0; z-index: 20; display: flex; align-items: flex-end; justify-content: center;
    padding: 12px; background: rgba(0, 0, 0, 0.6);
  }
  .qsheet {
    width: 100%; max-height: 72%; display: flex; flex-direction: column; gap: 8px;
    padding: 12px; background: var(--color-surface);
  }
  .qsheet-hdr { display: flex; align-items: center; justify-content: space-between; }
  .qsheet-list { display: flex; flex-direction: column; gap: 6px; overflow-y: auto; padding-right: 4px; touch-action: pan-y; }
  .qsheet-opt {
    min-height: 38px; justify-content: space-between; text-align: left; padding: 8px 10px; font-size: 12px;
  }
  .qroot :global(.btn), .qroot :global(.chip), .qroot :global(.seg-opt), .qroot :global(.input) {
    min-height: 34px;
  }
  .qroot :global(.input.sm) { min-height: 30px; }
  .qroot :global(.cardg) { padding: 10px 12px; gap: 8px; }
  .qroot :global(.group) { padding: 8px 0; gap: 6px; }
  .qroot :global(.field) { gap: 4px; }
  .qroot :global(.hint) { font-size: 11px; margin-top: 3px; line-height: 1.3; }
</style>

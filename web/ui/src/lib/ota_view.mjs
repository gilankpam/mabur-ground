// Pure helpers and state models for MaburXR over-the-air drone firmware updates.

const SEMVER_RE = /^v(\d+)\.(\d+)\.(\d+)$/;

export function defaultOtaState() {
  return {
    connected: false,
    mode: 'spotter',
    linked: false,
    versionMismatch: false,
    ourRcVersion: 20,
    droneRcVersion: null,
    ident: null,
    identGaveUp: false,
    state: 'idle',
    phase: 'idle',
    sent: 0,
    total: 0,
    trialS: 0,
    canCancel: false,
    targetVersion: '',
    message: '',
  };
}

export function defaultOtaCheck() {
  return {
    checking: false,
    channel: 'stable',
    release: null,
    error: null,
  };
}

export function defaultOtaDownload() {
  return {
    state: 'idle',
    done: 0,
    total: 0,
    targetVersion: '',
    message: '',
  };
}

export function compareSemver(cur, next) {
  if (!cur || !next) return 'different';
  if (cur === next) return 'same';
  const a = SEMVER_RE.exec(cur);
  const b = SEMVER_RE.exec(next);
  if (!a || !b) return 'different';
  for (let i = 1; i <= 3; i++) {
    const av = Number(a[i]);
    const bv = Number(b[i]);
    if (bv > av) return 'newer';
    if (bv < av) return 'older';
  }
  return 'same';
}

export function canCheckOta(ota) {
  if (!ota?.connected) {
    return { ok: false, reason: 'Connect in Ground station mode to check drone firmware.' };
  }
  if (ota.mode !== 'gs') {
    return { ok: false, reason: 'Switch to Ground station mode (Spotter cannot update drone).' };
  }
  if (!ota.linked && !ota.versionMismatch) {
    return { ok: false, reason: 'Waiting for drone session link.' };
  }
  if (!ota.ident) {
    if (ota.identGaveUp) {
      return { ok: false, reason: 'Drone did not answer identity request (pre-OTA firmware?).' };
    }
    return { ok: false, reason: 'Reading drone identity…' };
  }
  return { ok: true, reason: null };
}

export function formatBytesShort(bytes) {
  const n = Number(bytes || 0);
  if (!Number.isFinite(n) || n <= 0) return '0 B';
  if (n >= 1024 * 1024) return `${(n / (1024 * 1024)).toFixed(2)} MB`;
  if (n >= 1024) return `${Math.round(n / 1024)} KB`;
  return `${n} B`;
}

export function otaProgressInfo(ota, dl) {
  if (dl?.state === 'downloading') {
    const done = Number(dl.done || 0);
    const total = Number(dl.total || 0);
    const pct = total > 0 ? Math.max(0, Math.min(100, Math.round((done / total) * 100))) : 0;
    return {
      active: true,
      phase: 'downloading',
      label: 'Downloading package…',
      detail: total > 0 ? `${formatBytesShort(done)} / ${formatBytesShort(total)} (${pct}%)` : formatBytesShort(done),
      pct,
      canCancel: true,
      warning: null,
    };
  }
  if (dl?.state === 'verifying') {
    return {
      active: true,
      phase: 'verifying',
      label: 'Verifying SHA-256…',
      detail: '',
      pct: 100,
      canCancel: true,
      warning: null,
    };
  }
  if (ota?.state === 'running') {
    const phase = ota.phase || 'open';
    const sent = Number(ota.sent || 0);
    const total = Number(ota.total || 0);
    if (phase === 'open') {
      return {
        active: true,
        phase: 'open',
        label: 'Opening transfer on drone…',
        detail: '',
        pct: 0,
        canCancel: true,
        warning: null,
      };
    }
    if (phase === 'send') {
      const pct = total > 0 ? Math.max(0, Math.min(100, Math.round((sent / total) * 100))) : 0;
      return {
        active: true,
        phase: 'send',
        label: 'Sending firmware over radio…',
        detail: total > 0 ? `${formatBytesShort(sent)} / ${formatBytesShort(total)} (${pct}%)` : formatBytesShort(sent),
        pct,
        canCancel: !!ota.canCancel,
        warning: null,
      };
    }
    if (phase === 'install' || phase === 'start') {
      return {
        active: true,
        phase: 'install',
        label: 'Installing on drone…',
        detail: 'Waiting for trial boot',
        pct: 100,
        canCancel: false,
        warning: 'Keep power on while the drone installs and restarts.',
      };
    }
    if (phase === 'trial') {
      const trialS = Math.max(0, Number(ota.trialS || 0));
      const elapsed = Math.max(0, Math.min(40, 40 - trialS));
      const pct = Math.max(0, Math.min(100, Math.round((elapsed / 40) * 100)));
      return {
        active: true,
        phase: 'trial',
        label: `Verifying trial build (${trialS}s left)…`,
        detail: `${elapsed}s / 40s`,
        pct,
        canCancel: false,
        warning: 'Keep power on; drone commits once video links cleanly or rolls back automatically.',
      };
    }
    return {
      active: true,
      phase,
      label: 'Updating drone…',
      detail: '',
      pct: 0,
      canCancel: !!ota.canCancel,
      warning: null,
    };
  }
  if (dl?.state === 'starting') {
    return {
      active: true,
      phase: 'starting',
      label: 'Starting radio transfer…',
      detail: '',
      pct: 100,
      canCancel: true,
      warning: null,
    };
  }
  return {
    active: false,
    phase: 'idle',
    label: '',
    detail: '',
    pct: 0,
    canCancel: false,
    warning: null,
  };
}

// Main UI controller for Def Jam: Fight for NY Remastered — Switch Web Installer.
import {
  t,
  formatBytes,
  formatSpeed,
  formatEta,
  preferredLanguage,
  getLanguage,
  setLanguage,
} from './lib/i18n.js';
import { listIsoFiles, readDataTransferFiles } from './lib/iso.js';
import {
  TITLE_ID,
  REQUIRED_DIRS,
  identifyGame,
  generateEnvTxt,
  probePackAvailability,
  fetchCoreRelease,
  buildPackageEntries,
  writeEntriesToDirectory,
  writeEntriesToZipSink,
  buildUpdateZipBlob,
} from './lib/installer.js';

const $ = (id) => document.getElementById(id);

const DEFAULT_CONFIG = {
  gpuMhz: 384,
  lang: 'auto',
  af: 16,
  lodBias: '-0.25',
  fpsLog: false,
};

const state = {
  manifest: null,
  rawGameSource: null, // { kind: 'iso', file } | { kind: 'folder', name, files }
  gameInfo: null,
  packSources: new Map(), // packId -> { mode: 'local'|'remote', baseUrl }
  isBuilding: false,
  hasDownloaded: false,
  abortCtrl: null,
  swReady: false,
};

function log(msg, level = 'info') {
  const box = $('log-box');
  const line = document.createElement('div');
  line.className = `log-line ${level}`;
  const ts = new Date().toLocaleTimeString();
  line.textContent = `[${ts}] ${msg}`;
  box.appendChild(line);
  box.scrollTop = box.scrollHeight;
}

function showModal(message, title = null) {
  $('modal-title').textContent = title || t('modalTitle');
  $('modal-body').textContent = message;
  $('modal').hidden = false;
}

function getEnabledPackIds() {
  return (state.manifest?.hd_packs || [])
    .map((p) => p.id)
    .filter((id) => state.packSources.has(id));
}

function getEnvConfig() {
  return {
    ...DEFAULT_CONFIG,
    enableZarf: true,
    enabledPacks: getEnabledPackIds(),
  };
}

function applyTranslations() {
  const lang = getLanguage();
  document.documentElement.lang = lang;
  document.title = t('pageTitle');
  for (const el of document.querySelectorAll('[data-i18n]')) {
    el.textContent = t(el.dataset.i18n);
  }
  for (const el of document.querySelectorAll('[data-i18n-html]')) {
    el.innerHTML = t(el.dataset.i18nHtml);
  }
  for (const btn of document.querySelectorAll('#lang-switch button')) {
    btn.setAttribute('aria-pressed', String(btn.dataset.lang === lang));
  }
  renderGameStatus();
  updateSummaryAndButtons();
}

function renderGameStatus() {
  const chosenEl = $('game-chosen');
  const box = $('game-detected');
  const titleEl = $('detected-title');
  const stateEl = $('detected-state');
  const hashWrap = $('detected-hash-wrap');
  const hashEl = $('detected-hash');
  const pillsEl = $('dir-pills');

  if (!state.rawGameSource) {
    chosenEl.textContent = t('nothingChosen');
    box.hidden = true;
    $('chip-step-1').classList.remove('done');
    return;
  }

  if (state.rawGameSource.kind === 'iso') {
    chosenEl.textContent = t('chosenFile', {
      name: state.rawGameSource.file.name,
      size: formatBytes(state.rawGameSource.file.size),
    });
  } else {
    const total = state.rawGameSource.files.reduce((acc, f) => acc + f.size, 0);
    chosenEl.textContent = t('chosenFolder', {
      name: state.rawGameSource.name,
      count: state.rawGameSource.files.length,
      size: formatBytes(total),
    });
  }

  if (!state.gameInfo) {
    box.hidden = false;
    box.className = 'detected-box';
    titleEl.textContent = t('statusChecking');
    stateEl.textContent = '';
    hashWrap.hidden = true;
    pillsEl.innerHTML = '';
    return;
  }

  const info = state.gameInfo;
  box.hidden = false;
  pillsEl.innerHTML = '';

  if (info.error) {
    box.className = 'detected-box bad';
    titleEl.textContent = 'default.xbe';
    stateEl.textContent = info.error;
    stateEl.className = 'detected-state bad';
    hashWrap.hidden = true;
    $('chip-step-1').classList.remove('done');
    return;
  }

  const ok = Boolean(info.build && info.complete);
  box.className = `detected-box ${ok ? 'good' : 'bad'}`;
  titleEl.textContent = ok
    ? 'Def Jam: Fight for NY (USA NTSC-U)'
    : info.titleName || 'default.xbe';

  if (ok) {
    stateEl.textContent = t('statusSupported');
    stateEl.className = 'detected-state good';
    $('chip-step-1').classList.add('done');
  } else if (info.titleId !== TITLE_ID) {
    stateEl.textContent = t('statusNotGame');
    stateEl.className = 'detected-state bad';
    $('chip-step-1').classList.remove('done');
  } else if (!info.isUsaRegion) {
    stateEl.textContent = t('statusWrongRegion');
    stateEl.className = 'detected-state bad';
    $('chip-step-1').classList.remove('done');
  } else if (!info.build) {
    stateEl.textContent = t('statusWrongRelease');
    stateEl.className = 'detected-state bad';
    $('chip-step-1').classList.remove('done');
  } else {
    stateEl.textContent = t('statusExecutableOnly', { missing: info.missingDirs.join(', ') });
    stateEl.className = 'detected-state bad';
    $('chip-step-1').classList.remove('done');
  }

  hashEl.textContent = info.xbeHash;
  hashWrap.hidden = false;

  for (const d of REQUIRED_DIRS) {
    const st = info.dirStats[d] || { count: 0, bytes: 0 };
    const pill = document.createElement('span');
    pill.className = `dir-pill ${st.count > 0 ? 'ok' : 'miss'}`;
    pill.textContent = st.count > 0 ? `✓ ${d}/ (${formatBytes(st.bytes)})` : `✗ ${d}/`;
    pillsEl.appendChild(pill);
  }
}

function updateSummaryAndButtons() {
  const envText = generateEnvTxt(getEnvConfig());
  const gameBytes = state.gameInfo?.totalGameBytes || 3050000000;
  const build = state.manifest?.builds?.[0];
  const coreBytes = build ? build.nro_size + build.licenses_size + envText.length : 21900000;
  const zarfBytes = state.manifest?.es_zarf
    ? state.manifest.es_zarf.total_size + state.manifest.es_zarf.estimated_patched_game_size
    : 0;
  const enabledList = (state.manifest?.hd_packs || []).filter((p) => state.packSources.has(p.id));
  const hdBytes = enabledList.reduce((acc, p) => acc + p.total_size, 0);
  const totalBytes = gameBytes + coreBytes + zarfBytes + hdBytes;

  $('bk-game').textContent = state.gameInfo?.totalGameBytes ? formatBytes(gameBytes) : `~${formatBytes(gameBytes)}`;
  $('bk-core').textContent = formatBytes(coreBytes);
  $('bk-row-hd').hidden = enabledList.length === 0;
  $('bk-hd-label').textContent = t('bkHd', { n: enabledList.length });
  $('bk-hd').textContent = formatBytes(hdBytes);
  $('bk-total').textContent = `~${formatBytes(totalBytes)}`;

  const gameOk = Boolean(state.gameInfo && state.gameInfo.build && state.gameInfo.complete);
  const canBuild = Boolean(state.manifest && gameOk && !state.isBuilding);

  $('btn-build-zip').disabled = !canBuild;
  $('btn-build-zip').textContent = t(state.hasDownloaded ? 'btnBuildZipAgain' : 'btnBuildZip');
  $('btn-pick-iso').disabled = state.isBuilding;
  $('input-iso').disabled = state.isBuilding;
  const dropZone = $('drop-game');
  dropZone.classList.toggle('disabled', state.isBuilding);
  dropZone.setAttribute('aria-disabled', String(state.isBuilding));
  dropZone.tabIndex = state.isBuilding ? -1 : 0;
  if (state.isBuilding) dropZone.classList.remove('dragover');
}

function setProgressHud(show, pct = 0, label = '', file = '', stats = '', showCancel = true) {
  const hud = $('progress-hud');
  hud.hidden = !show;
  if (!show) return;
  const clamped = Math.max(0, Math.min(100, pct));
  $('progress-fill').style.width = `${clamped.toFixed(1)}%`;
  $('progress-pct').textContent = `${Math.floor(clamped)}%`;
  $('progress-label').textContent = label;
  $('progress-file').textContent = file;
  $('progress-stats').textContent = stats;
  const cancelBtn = $('btn-cancel');
  if (cancelBtn) cancelBtn.hidden = !showCancel;
}

async function handleGameSource(source) {
  if (state.isBuilding) return;
  state.hasDownloaded = false;
  state.rawGameSource = source;
  state.gameInfo = null;
  renderGameStatus();
  updateSummaryAndButtons();

  try {
    const files = source.kind === 'iso' ? await listIsoFiles(source.file) : source.files;
    const info = await identifyGame(files, state.manifest);
    state.gameInfo = info;
    if (info.build && info.complete) {
      log(
        t('logGameVerified', {
          count: info.gameFiles.length,
          size: formatBytes(info.totalGameBytes),
        }),
        'ok'
      );
    } else if (info.titleId !== TITLE_ID) {
      showModal(t('statusNotGame'));
      log(t('statusNotGame'), 'error');
    } else if (!info.isUsaRegion) {
      showModal(t('statusWrongRegion'));
      log(t('statusWrongRegion'), 'error');
    } else if (!info.build) {
      showModal(`${t('statusWrongRelease')} SHA-256: ${info.xbeHash.slice(0, 16)}…`);
      log(t('statusWrongRelease'), 'error');
    } else {
      const msg = t('statusExecutableOnly', { missing: info.missingDirs.join(', ') });
      showModal(msg);
      log(msg, 'error');
    }
  } catch (err) {
    const msg = err.code === 'notIso' ? t('statusBadIso') : err.code === 'noExecutable' ? t('statusNoExecutable') : err.message;
    state.gameInfo = { error: msg };
    showModal(msg);
    log(msg, 'error');
  }

  renderGameStatus();
  updateSummaryAndButtons();
}

async function runBuild(mode) {
  if (state.isBuilding || !state.manifest) return;
  state.isBuilding = true;
  state.abortCtrl = new AbortController();
  const signal = state.abortCtrl.signal;
  updateSummaryAndButtons();

  try {
    if (mode === 'update') {
      setProgressHud(true, 15, t('logDownloadingNro'));
      const blob = await buildUpdateZipBlob(state.manifest, signal);
      triggerBlobDownload(blob, 'defjamx_re_update.zip');
      setProgressHud(true, 100, t('doneUpdate'));
      log(t('doneUpdate'), 'ok');
      return;
    }

    const enabledPackIds = getEnabledPackIds();

    let dirHandle = null;
    let saveHandle = null;
    if (mode === 'dir') {
      dirHandle = await window.showDirectoryPicker({ mode: 'readwrite' });
    } else if (mode === 'zip' && typeof window.showSaveFilePicker === 'function') {
      try {
        saveHandle = await window.showSaveFilePicker({
          suggestedName: 'defjamx_re_switch.zip',
          types: [{ description: 'ZIP Archive', accept: { 'application/zip': ['.zip'] } }],
        });
      } catch (err) {
        if (err.name === 'AbortError') throw err;
        log(`Save picker unavailable (${err.message}); falling back to browser download.`, 'warn');
      }
    }

    // Fallback for Firefox/Safari: stream ZIP64 through Worker + Service Worker
    if (mode === 'zip' && !saveHandle) {
      await runZipViaServiceWorker(enabledPackIds, signal);
      return;
    }

    setProgressHud(true, 4, t('logDownloadingNro'));
    const core = await fetchCoreRelease(state.manifest, getEnvConfig(), log, signal);
    const entries = await buildPackageEntries({
      manifest: state.manifest,
      gameInfo: state.gameInfo,
      core,
      enableZarf: true,
      enabledPackIds,
      packSources: state.packSources,
      songs: [],
      log,
      signal,
      onPatchProgress: (done, total, rel) => {
        setProgressHud(true, 6 + (done / Math.max(1, total)) * 8, t('logPatchingZarf'), rel);
      },
    });

    const onProgress = ({ written, totalBytes, currentFile, speedBps, etaSec }) => {
      const pct = Math.min(99, 15 + (written / Math.max(1, totalBytes)) * 84);
      setProgressHud(
        true,
        pct,
        `${formatBytes(written)} / ${formatBytes(totalBytes)}`,
        currentFile,
        `${formatSpeed(speedBps)} · ETA ${formatEta(etaSec)}`
      );
    };

    if (mode === 'dir') {
      await writeEntriesToDirectory({ rootDirHandle: dirHandle, entries, onProgress, signal });
      setProgressHud(true, 100, t('doneDir'), '', '', false);
      log(t('doneDir'), 'ok');
    } else {
      const writable = await saveHandle.createWritable();
      const sink = {
        write: (u8) => writable.write(u8),
        close: () => {
          setProgressHud(true, 99, t('logFinalizingZip'), '', '', false);
          return writable.close();
        },
      };
      log(t('logBuildingZip'));
      await writeEntriesToZipSink({ sink, entries, onProgress, signal });
      setProgressHud(true, 100, t('doneZip'), '', '', false);
      log(t('doneZip'), 'ok');
      state.hasDownloaded = true;
    }
    $('chip-step-2').classList.add('done');
  } catch (err) {
    if (err.name === 'AbortError') {
      log(t('errCancelled'), 'warn');
      setProgressHud(false);
    } else {
      log(err.message || String(err), 'error');
      showModal(err.message || String(err));
      setProgressHud(false);
    }
  } finally {
    state.isBuilding = false;
    state.abortCtrl = null;
    updateSummaryAndButtons();
  }
}

async function runZipViaServiceWorker(enabledPackIds, signal) {
  if (!('serviceWorker' in navigator)) {
    throw new Error(t('errZipUnsupported'));
  }
  await navigator.serviceWorker.ready;
  const reg = await navigator.serviceWorker.getRegistration();
  if (!reg || !reg.active) {
    throw new Error(t('errSwInactive'));
  }

  const serializableSources = {};
  for (const pid of enabledPackIds) {
    const src = state.packSources.get(pid);
    if (src) {
      serializableSources[pid] = { mode: src.mode, baseUrl: src.baseUrl };
    }
  }

  const worker = new Worker('./installer/worker.js', { type: 'module' });
  const channel = new MessageChannel();

  let dlIframe = null;
  let activeDlId = null;
  const cleanup = (removeIframe = true) => {
    worker.terminate();
    if (dlIframe) {
      const frame = dlIframe;
      dlIframe = null;
      if (removeIframe) {
        frame.remove();
      } else {
        setTimeout(() => frame.remove(), 15000);
      }
    }
  };

  await new Promise((resolve, reject) => {
    const onAbort = () => {
      if (activeDlId && reg.active) {
        reg.active.postMessage({ type: 'cancel', id: activeDlId });
      }
      cleanup(true);
      reject(new DOMException('Aborted', 'AbortError'));
    };
    signal.addEventListener('abort', onAbort, { once: true });

    worker.onmessage = ({ data }) => {
      if (data.type === 'log') {
        log(data.text, data.level || 'info');
      } else if (data.type === 'size') {
        const dlId = `${Date.now()}-${Math.random().toString(16).slice(2)}`;
        activeDlId = dlId;
        reg.active.postMessage(
          { type: 'download', id: dlId, filename: 'defjamx_re_switch.zip', size: data.size, port: channel.port2 },
          [channel.port2]
        );
        const iframe = document.createElement('iframe');
        iframe.hidden = true;
        iframe.src = `./__download__/${dlId}`;
        document.body.appendChild(iframe);
        dlIframe = iframe;
      } else if (data.type === 'progress') {
        const pct = Math.min(99, 15 + (data.written / Math.max(1, data.totalBytes)) * 84);
        setProgressHud(
          true,
          pct,
          `${formatBytes(data.written)} / ${formatBytes(data.totalBytes)}`,
          data.currentFile,
          `${formatSpeed(data.speedBps)} · ETA ${formatEta(data.etaSec)}`
        );
      } else if (data.type === 'done') {
        signal.removeEventListener('abort', onAbort);
        cleanup(false);
        setProgressHud(true, 100, t('doneZip'), '', '', false);
        log(t('doneZip'), 'ok');
        state.hasDownloaded = true;
        $('chip-step-2').classList.add('done');
        resolve();
      } else if (data.type === 'error') {
        signal.removeEventListener('abort', onAbort);
        cleanup(true);
        reject(new Error(data.message));
      }
    };
    worker.onerror = (e) => {
      signal.removeEventListener('abort', onAbort);
      cleanup(true);
      reject(new Error(e.message || 'Worker error'));
    };

    const rawSrc = state.rawGameSource;
    const gamePayload = rawSrc.kind === 'iso'
      ? { kind: 'iso', file: rawSrc.file }
      : { kind: 'folder', entries: rawSrc.files.map((f) => ({ path: f.path, file: f.file })) };

    worker.postMessage({
      lang: getLanguage(),
      manifest: state.manifest,
      game: gamePayload,
      envConfig: getEnvConfig(),
      enableZarf: true,
      enabledPackIds,
      packSources: serializableSources,
      songs: [],
      port: channel.port1,
    }, [channel.port1]);
  });
}

function triggerBlobDownload(blob, filename) {
  const url = URL.createObjectURL(blob);
  const a = document.createElement('a');
  a.href = url;
  a.download = filename;
  document.body.appendChild(a);
  a.click();
  a.remove();
  setTimeout(() => URL.revokeObjectURL(url), 10000);
}

function wireDropzone(zone, onDrop) {
  zone.addEventListener('dragover', (e) => {
    e.preventDefault();
    if (state.isBuilding) return;
    zone.classList.add('dragover');
  });
  zone.addEventListener('dragleave', () => zone.classList.remove('dragover'));
  zone.addEventListener('drop', async (e) => {
    e.preventDefault();
    zone.classList.remove('dragover');
    if (state.isBuilding) return;
    await onDrop(e.dataTransfer);
  });
}

async function init() {
  setLanguage(preferredLanguage());
  applyTranslations();
  log(t('logReady'));

  if ('serviceWorker' in navigator && location.protocol.startsWith('http')) {
    navigator.serviceWorker.register('./sw.js').then(() => {
      state.swReady = true;
    }).catch(() => {});
  }

  // Language switcher
  for (const btn of document.querySelectorAll('#lang-switch button')) {
    btn.addEventListener('click', () => {
      setLanguage(btn.dataset.lang);
      applyTranslations();
    });
  }

  // Step 1 controls
  $('btn-pick-iso').addEventListener('click', (e) => {
    e.stopPropagation();
    if (!state.isBuilding) $('input-iso').click();
  });
  $('drop-game').addEventListener('click', () => {
    if (!state.isBuilding) $('input-iso').click();
  });
  $('input-iso').addEventListener('change', (e) => {
    const f = e.target.files?.[0];
    if (f) handleGameSource({ kind: 'iso', file: f });
    e.target.value = '';
  });
  wireDropzone($('drop-game'), async (dt) => {
    const files = await readDataTransferFiles(dt);
    if (!files.length) return;
    const iso = files.find((f) => /\.(iso|xiso)$/i.test(f.path));
    if (iso) {
      await handleGameSource({ kind: 'iso', file: iso.file });
    } else {
      showModal(t('statusBadIso'));
      log(t('statusBadIso'), 'error');
    }
  });

  // Step 2 actions
  $('btn-build-zip').addEventListener('click', () => runBuild('zip'));
  $('btn-cancel').addEventListener('click', () => {
    if (state.abortCtrl) {
      log(t('cancelRequested'), 'warn');
      state.abortCtrl.abort();
    }
  });
  $('btn-copy-log').addEventListener('click', async () => {
    try {
      await navigator.clipboard.writeText($('log-box').innerText);
      log(t('logCopied'), 'ok');
    } catch {}
  });
  $('btn-clear-log').addEventListener('click', () => {
    $('log-box').innerHTML = '';
  });

  // Modal close
  $('modal-close').addEventListener('click', () => { $('modal').hidden = true; });
  $('modal').addEventListener('click', (e) => { if (e.target === $('modal')) $('modal').hidden = true; });
  document.addEventListener('keydown', (e) => { if (e.key === 'Escape') $('modal').hidden = true; });

  // Load manifest.json & probe HD packs automatically
  try {
    const resp = await fetch('./release/manifest.json', { cache: 'no-store' });
    if (!resp.ok) throw new Error(`manifest.json HTTP ${resp.status}`);
    state.manifest = await resp.json();
    $('release-version').textContent = `v${state.manifest.version}`;
    updateSummaryAndButtons();

    const candidates = [
      state.manifest.hdpacks_local_base ? { mode: 'local', url: state.manifest.hdpacks_local_base } : null,
      state.manifest.hdpacks_remote_base ? { mode: 'remote', url: state.manifest.hdpacks_remote_base } : null,
    ].filter(Boolean);

    await Promise.all(
      (state.manifest.hd_packs || []).map(async (pack) => {
        const hit = await probePackAvailability(pack, candidates);
        if (hit) {
          state.packSources.set(pack.id, hit);
        }
      })
    );
    updateSummaryAndButtons();
    if (state.packSources.size > 0) {
      log(t('logProbedAuto', { n: state.packSources.size }), 'ok');
    }
  } catch (err) {
    log(t('errManifest', { msg: err.message }), 'error');
    showModal(t('errManifest', { msg: err.message }));
  }
}

init();

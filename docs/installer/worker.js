// Off-main-thread ZIP64 streaming worker (fallback for browsers without showSaveFilePicker).
import { listIsoFiles } from './lib/iso.js';
import {
  CHUNK_SIZE,
  identifyGame,
  fetchCoreRelease,
  buildPackageEntries,
  writeEntriesToZipSink,
} from './lib/installer.js';
import { zipSize } from './lib/zip.js';
import { setLanguage, t } from './lib/i18n.js';

function portSink(port) {
  let credits = 0;
  let cancelled = false;
  let ended = false;
  let wake = null;

  port.onmessage = ({ data }) => {
    if (data.type === 'pull') credits++;
    else if (data.type === 'cancel') cancelled = true;
    else if (data.type === 'ended') ended = true;
    if (wake) {
      const fn = wake;
      wake = null;
      fn();
    }
  };

  return {
    async write(bytes) {
      while (!credits) {
        if (cancelled) throw new Error(t('errCancelled'));
        await new Promise((resolve) => { wake = resolve; });
      }
      if (cancelled) throw new Error(t('errCancelled'));
      credits--;
      const copy = bytes.slice();
      port.postMessage({ type: 'chunk', buffer: copy.buffer }, [copy.buffer]);
    },
    async close() {
      port.postMessage({ type: 'end' });
      const deadline = Date.now() + 10000;
      while (!ended && !cancelled && Date.now() < deadline) {
        await new Promise((resolve) => {
          const wakeFn = () => { clearTimeout(timer); resolve(); };
          const timer = setTimeout(() => { if (wake === wakeFn) wake = null; resolve(); }, 200);
          wake = wakeFn;
        });
      }
    },
    fail(message) {
      port.postMessage({ type: 'error', message });
    },
  };
}

async function resolveGameFiles(game) {
  if (game.kind === 'iso') {
    return listIsoFiles(game.file);
  }
  return game.entries.map(({ path, file }) => ({
    path,
    size: file.size,
    file,
    read: async (off, len) => new Uint8Array(await file.slice(off, Math.min(file.size, off + len)).arrayBuffer()),
  }));
}

self.onmessage = async ({ data }) => {
  setLanguage(data.lang || 'en');
  const sink = portSink(data.port);
  const log = (text, level = 'info') => postMessage({ type: 'log', text, level });

  try {
    const files = await resolveGameFiles(data.game);
    const gameInfo = await identifyGame(files, data.manifest);
    if (!gameInfo.build || !gameInfo.complete) {
      throw new Error(t('statusWrongRelease'));
    }

    const packSources = new Map();
    for (const [pid, src] of Object.entries(data.packSources || {})) {
      if (src.mode === 'dropped') {
        packSources.set(pid, {
          mode: 'dropped',
          files: src.files.map((f) => ({
            relPath: f.relPath,
            size: f.size,
            chunks: async function* () {
              for (let off = 0; off < f.size; off += CHUNK_SIZE) {
                yield new Uint8Array(await f.blob.slice(off, Math.min(f.size, off + CHUNK_SIZE)).arrayBuffer());
              }
            },
          })),
        });
      } else {
        packSources.set(pid, src);
      }
    }

    const core = await fetchCoreRelease(data.manifest, data.envConfig, log);
    const entries = await buildPackageEntries({
      manifest: data.manifest,
      gameInfo,
      core,
      enableZarf: data.enableZarf,
      enabledPackIds: data.enabledPackIds,
      packSources,
      songs: data.songs,
      log,
    });

    const exactZipBytes = zipSize(entries);
    postMessage({ type: 'size', size: exactZipBytes });

    await writeEntriesToZipSink({
      sink,
      entries,
      onProgress: (p) => postMessage({ type: 'progress', ...p }),
    });
    postMessage({ type: 'done' });
  } catch (err) {
    const message = err.message || String(err);
    sink.fail(message);
    postMessage({ type: 'error', message });
  }
};

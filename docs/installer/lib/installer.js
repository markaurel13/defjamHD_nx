// Core packaging engine for Def Jam: Fight for NY Remastered (Nintendo Switch).
// Pure ES module shared between app.js and worker.js — zero external dependencies.

import { ZipWriter } from './zip.js';
import { readZipEntries } from './zip_reader.js';
import { applyLanguagePack } from './langpack.js';
import { t, formatBytes } from './i18n.js';

export const ROOT_DIR = 'switch/defjamx_re';
export const EXECUTABLE = 'default.xbe';
export const TITLE_ID = 0x45410049;
export const MAX_SONGS = 27;
export const CHUNK_SIZE = 16 * 1024 * 1024;
export const REQUIRED_DIRS = ['assets', 'audio', 'movies', 'screens', 'fonts', 'motion'];
export const REQUIRED_ROOT_FILES = ['default.xbe', 'fighter.xml', 'gamedata.xml', 'gconfig.xml', 'venue.xml'];
export const SONG_EXT_RE = /\.(mp3|flac|ogg|wav)$/i;

export async function sha256Hex(bytes) {
  const u8 = bytes instanceof Uint8Array ? bytes : new Uint8Array(bytes);
  const digest = new Uint8Array(await crypto.subtle.digest('SHA-256', u8));
  return [...digest].map((b) => b.toString(16).padStart(2, '0')).join('');
}

export function readXbeInfo(xbe) {
  if (!xbe || xbe.length < 0x120) return null;
  const sig = String.fromCharCode(xbe[0], xbe[1], xbe[2], xbe[3]);
  if (sig !== 'XBEH') return null;
  const dv = new DataView(xbe.buffer, xbe.byteOffset, xbe.byteLength);
  const base = dv.getUint32(0x104, true);
  const certVa = dv.getUint32(0x118, true);
  const certOff = certVa - base;
  if (certVa < base || certOff + 0xa4 > xbe.length) return null;
  const titleId = dv.getUint32(certOff + 8, true);
  const gameRegion = dv.getUint32(certOff + 0xa0, true);
  let titleName = '';
  if (certOff + 0x0c + 80 <= xbe.length) {
    const raw = xbe.subarray(certOff + 0x0c, certOff + 0x0c + 80);
    for (let i = 0; i + 1 < raw.length; i += 2) {
      const code = raw[i] | (raw[i + 1] << 8);
      if (code === 0) break;
      titleName += String.fromCharCode(code);
    }
  }
  return {
    titleId,
    gameRegion,
    isUsaRegion: (gameRegion & 0x00000001) !== 0,
    titleName: titleName.trim(),
  };
}

export function rootAtExecutable(files) {
  const xbe = files
    .filter((f) => /(^|\/)default\.xbe$/i.test(f.path))
    .sort((a, b) => a.path.split('/').length - b.path.split('/').length)[0];
  if (!xbe) return files;
  const prefix = xbe.path.slice(0, xbe.path.length - EXECUTABLE.length);
  if (!prefix) return files;
  return files
    .filter((f) => f.path.toLowerCase().startsWith(prefix.toLowerCase()))
    .map((f) => ({ ...f, path: f.path.slice(prefix.length) }));
}

export function isGameFile(path) {
  const parts = path.split('/');
  if (!parts[0] || parts[0].startsWith('$')) return false;
  const name = parts[parts.length - 1].toLowerCase();
  if (name === 'thumbs.db' || name === 'desktop.ini' || name === '.ds_store') return false;
  if (name === 'default_analysis.json') return false;
  return parts.length > 1 || !/\.(nfo|txt|sfv|md5|sha1|url|jpg|png|iso|xiso)$/i.test(name);
}

export async function identifyGame(files, manifest) {
  const rooted = rootAtExecutable(files);
  const xbeFile = rooted.find((f) => f.path.toLowerCase() === EXECUTABLE);
  if (!xbeFile) {
    const err = new Error(t('statusNoExecutable'));
    err.code = 'noExecutable';
    throw err;
  }
  const xbeBytes = await xbeFile.read(0, xbeFile.size);
  const xbeHash = await sha256Hex(xbeBytes);
  const xbeInfo = readXbeInfo(xbeBytes);
  const build = (manifest.builds || []).find((b) => b.xbe_sha256 === xbeHash) || null;

  const dirStats = {};
  for (const d of REQUIRED_DIRS) dirStats[d] = { count: 0, bytes: 0 };
  for (const f of rooted) {
    const low = f.path.toLowerCase();
    for (const d of REQUIRED_DIRS) {
      if (low.startsWith(`${d}/`)) {
        dirStats[d].count++;
        dirStats[d].bytes += f.size;
        break;
      }
    }
  }
  const missingDirs = REQUIRED_DIRS.filter((d) => dirStats[d].count === 0);
  const missingRoot = REQUIRED_ROOT_FILES.filter(
    (name) => !rooted.some((f) => f.path.toLowerCase() === name)
  );
  const complete = missingDirs.length === 0 && missingRoot.length === 0;

  const gameFiles = rooted
    .filter((f) => isGameFile(f.path))
    .sort((a, b) => a.path.toLowerCase().localeCompare(b.path.toLowerCase()));
  const totalGameBytes = gameFiles.reduce((acc, f) => acc + f.size, 0);

  return {
    xbeHash,
    xbeSize: xbeBytes.length,
    titleId: xbeInfo ? xbeInfo.titleId : null,
    gameRegion: xbeInfo ? xbeInfo.gameRegion : null,
    isUsaRegion: xbeInfo ? xbeInfo.isUsaRegion : false,
    titleName: xbeInfo ? xbeInfo.titleName : '',
    build,
    complete,
    dirStats,
    missingDirs,
    missingRoot,
    gameFiles,
    totalGameBytes,
  };
}

export function generateEnvTxt(config) {
  const gpuMhz = [307, 384, 460].includes(Number(config.gpuMhz)) ? Number(config.gpuMhz) : 384;
  const af = [1, 4, 8, 16].includes(Number(config.af)) ? Number(config.af) : 16;
  const lodBias = String(config.lodBias) === '0' ? '0' : '-0.25';
  const lang = ['auto', 'es', 'en'].includes(config.lang) ? config.lang : 'auto';
  const fpsLog = Boolean(config.fpsLog);
  const enabledPacks = Array.isArray(config.enabledPacks) ? config.enabledPacks : [];
  const enableZarf = Boolean(config.enableZarf);

  const lines = [
    '# Def Jam: Fight for NY Remastered — Nintendo Switch settings',
    '# Generated by the Web Installer. Sits next to defjamx.nro (sdmc:/switch/defjamx_re/).',
    '# One KEY=VALUE per line; lines starting with # are ignored.',
    '',
    '# --- Game files ---------------------------------------------------------------',
    '#DEFJAM_GAME_DIR=sdmc:/switch/defjamx_re/game',
    '',
    '# --- Clocks (official Nintendo Switch handheld profiles) ----------------------',
  ];

  if (gpuMhz === 307) {
    lines.push('#DEFJAM_GPU_MHZ=307');
  } else {
    lines.push(`DEFJAM_GPU_MHZ=${gpuMhz}`);
  }

  lines.push(
    '',
    '# --- Picture and sound --------------------------------------------------------',
    '#DEKO3D vertical render height (auto-managed: 480 handheld / 540 docked).',
    `DEFJAM_AF=${af}`,
    `DEFJAM_LOD_BIAS=${lodBias}`,
    'DEFJAM_RCAS=0',
    'DEFJAM_FXAA=0',
    ''
  );

  if (lang === 'es') {
    lines.push('# Force Spanish (ZARF mod)');
    lines.push('DEFJAM_LANG=es');
    lines.push('');
  } else if (lang === 'en') {
    lines.push('# Force English (original text)');
    lines.push('DEFJAM_LANG=en');
    lines.push('');
  }

  const CANONICAL_PACK_ORDER = [
    'hd-textures-high-v1-1-0',
    'hd-fighters-v1-1-0',
    'hd-fighter-portraits-v1-0-1',
    'menu-ui-hd-wide-v1-7-1',
    'es-zarf',
  ];
  const rank = (id) => {
    const idx = CANONICAL_PACK_ORDER.indexOf(id);
    return idx === -1 ? CANONICAL_PACK_ORDER.length : idx;
  };
  const ordered = [...enabledPacks];
  if (enableZarf && !ordered.includes('es-zarf')) {
    ordered.push('es-zarf');
  }
  ordered.sort((a, b) => rank(a) - rank(b));
  lines.push('# Deterministic HD texture pack order (last wins: es-zarf overrides English UI).');
  if (ordered.length > 0) {
    lines.push(`DEFJAM_TEXTURE_PACKS=${ordered.join(';')}`);
  } else {
    lines.push('RECOMP_TEXTURE_ENABLED=0');
  }

  lines.push(
    '',
    '# --- Troubleshooting ----------------------------------------------------------',
    fpsLog ? 'RECOMP_FPS_LOG=1' : '#RECOMP_FPS_LOG=1',
    'RECOMP_QUIET=1',
    '#DEFJAM_NO_LOG=1',
    ''
  );
  return lines.join('\n');
}

export async function probePackAvailability(pack, candidateBases) {
  for (const cand of candidateBases) {
    if (!cand || !cand.url) continue;
    const base = resolveAppUrl(cand.url.replace(/\/+$/, ''));
    const manifestUrl = `${base}/${pack.id}/manifest.ini`;
    const hdpackUrl = `${base}/${pack.id}/textures.hdpack`;
    try {
      const [r1, r2] = await Promise.all([
        fetch(manifestUrl, { method: 'HEAD', cache: 'no-store' }),
        fetch(hdpackUrl, { method: 'HEAD', cache: 'no-store' }),
      ]);
      if (r1.ok && r2.ok) {
        return {
          mode: cand.mode, // 'local' | 'remote'
          baseUrl: `${base}/${pack.id}`,
        };
      }
    } catch {
      // keep trying next candidate
    }
  }
  return null;
}

/**
 * Inspects dropped/selected files or ZIP archives to detect any of the known HD packs.
 * Returns Map<packId, { sourceLabel, files: Array<{ relPath, size, getChunks, getBlob }> }>.
 */
export async function inspectDroppedModSources(fileEntries, knownPacks) {
  const knownIds = new Set(knownPacks.map((p) => p.id.toLowerCase()));
  const found = new Map();

  const matchPackId = (pathStr) => {
    const low = pathStr.toLowerCase().replace(/\\/g, '/');
    for (const p of knownPacks) {
      if (low.includes(p.id.toLowerCase())) return p.id;
    }
    return null;
  };

  // 1. Inspect any .zip files first
  for (const fe of fileEntries) {
    const lowName = fe.path.toLowerCase();
    if (!lowName.endsWith('.zip')) continue;
    const fileObj = fe.file || fe;
    const zipEntries = await readZipEntries(fileObj);
    const hasHdpack = zipEntries.some((z) => /(^|\/)textures\.hdpack$/i.test(z.path));
    if (!hasHdpack) continue;

    // Group entries by pack ID (if inside a folder) or infer from zip filename
    const inferredId = matchPackId(fe.path);
    const byPack = new Map();
    for (const ze of zipEntries) {
      const parts = ze.path.split('/');
      let pid = parts.find((seg) => knownIds.has(seg.toLowerCase()));
      let rel = ze.path;
      if (pid) {
        const idx = parts.indexOf(pid);
        rel = parts.slice(idx + 1).join('/');
        pid = knownPacks.find((p) => p.id.toLowerCase() === pid.toLowerCase())?.id || pid;
      } else if (inferredId) {
        pid = inferredId;
        // strip common leading wrapper folder if present
        if (parts.length > 1 && zipEntries.every((z) => z.path.startsWith(parts[0] + '/'))) {
          rel = parts.slice(1).join('/');
        }
      }
      if (!pid || !rel) continue;
      if (!byPack.has(pid)) byPack.set(pid, []);
      byPack.get(pid).push({
        relPath: rel,
        size: ze.size,
        chunks: () => ze.chunks(CHUNK_SIZE),
        getBlob: () => ze.readBlob(),
      });
    }
    for (const [pid, files] of byPack.entries()) {
      if (files.some((f) => f.relPath.toLowerCase() === 'textures.hdpack')) {
        found.set(pid, { sourceLabel: fe.path.split('/').pop(), files });
      }
    }
  }

  // 2. Inspect loose folders / files (e.g. dropped mods/ or pack folder)
  const looseByPack = new Map();
  for (const fe of fileEntries) {
    const low = fe.path.toLowerCase().replace(/\\/g, '/');
    if (low.endsWith('.zip')) continue;
    const parts = fe.path.replace(/\\/g, '/').split('/');
    let pid = null;
    let rel = fe.path.replace(/\\/g, '/');
    const segHit = parts.findIndex((seg) => knownIds.has(seg.toLowerCase()));
    if (segHit >= 0) {
      const matched = knownPacks.find((p) => p.id.toLowerCase() === parts[segHit].toLowerCase());
      pid = matched ? matched.id : parts[segHit];
      rel = parts.slice(segHit + 1).join('/');
    } else if (parts.length === 1 && (low === 'textures.hdpack' || low === 'manifest.ini')) {
      continue;
    } else {
      pid = matchPackId(rel);
    }
    if (!pid || !rel) continue;
    if (!looseByPack.has(pid)) looseByPack.set(pid, []);
    const fileObj = fe.file;
    looseByPack.get(pid).push({
      relPath: rel,
      size: fe.size,
      chunks: async function* () {
        if (fileObj) {
          for (let off = 0; off < fe.size; off += CHUNK_SIZE) {
            yield new Uint8Array(await fileObj.slice(off, Math.min(fe.size, off + CHUNK_SIZE)).arrayBuffer());
          }
        } else {
          for (let off = 0; off < fe.size; off += CHUNK_SIZE) {
            yield await fe.read(off, Math.min(CHUNK_SIZE, fe.size - off));
          }
        }
      },
      getBlob: async () => fileObj || new Blob([await fe.read(0, fe.size)]),
    });
  }
  for (const [pid, files] of looseByPack.entries()) {
    if (files.some((f) => f.relPath.toLowerCase() === 'textures.hdpack')) {
      found.set(pid, { sourceLabel: `${pid}/`, files });
    }
  }

  return found;
}

// Base URL of the web installer root (works identically in main thread and inside worker.js).
const APP_BASE_URL = new URL('../../', import.meta.url).href;

export function resolveAppUrl(url) {
  if (!url || /^https?:\/\//i.test(url)) return url;
  return new URL(url, APP_BASE_URL).href;
}

async function fetchBytesChecked(url, signal) {
  const fullUrl = resolveAppUrl(url);
  const r = await fetch(fullUrl, { signal });
  if (!r.ok) {
    throw new Error(t('errDownload', { url: fullUrl, status: r.status }));
  }
  return new Uint8Array(await r.arrayBuffer());
}

async function* streamFetchUrl(url, signal) {
  const fullUrl = resolveAppUrl(url);
  const r = await fetch(fullUrl, { signal });
  if (!r.ok) {
    throw new Error(t('errDownload', { url: fullUrl, status: r.status }));
  }
  if (!r.body || !r.body.getReader) {
    yield new Uint8Array(await r.arrayBuffer());
    return;
  }
  const reader = r.body.getReader();
  while (true) {
    if (signal?.aborted) {
      await reader.cancel().catch(() => {});
      throw new DOMException('Aborted', 'AbortError');
    }
    const { done, value } = await reader.read();
    if (done) break;
    if (value && value.byteLength) yield value;
  }
}

async function* streamGameFile(gf, signal) {
  for (let off = 0; off < gf.size; off += CHUNK_SIZE) {
    if (signal?.aborted) throw new DOMException('Aborted', 'AbortError');
    yield await gf.read(off, Math.min(CHUNK_SIZE, gf.size - off));
  }
}

async function* streamBlobFile(file, signal) {
  for (let off = 0; off < file.size; off += CHUNK_SIZE) {
    if (signal?.aborted) throw new DOMException('Aborted', 'AbortError');
    yield new Uint8Array(await file.slice(off, Math.min(file.size, off + CHUNK_SIZE)).arrayBuffer());
  }
}

function throwIfAborted(signal) {
  if (signal?.aborted) {
    const err = new DOMException('Aborted', 'AbortError');
    throw err;
  }
}

/**
 * Prepares the core payload (defjamx.nro verified by SHA-256, LICENSES.txt, defjamx_env.txt).
 */
export async function fetchCoreRelease(manifest, envConfig, log, signal) {
  const build = manifest.builds[0];
  log(t('logDownloadingNro'));
  const [nro, licenses] = await Promise.all([
    fetchBytesChecked(`./release/${build.nro}?sha256=${build.nro_sha256}`, signal),
    fetchBytesChecked(`./release/${build.licenses}`, signal),
  ]);
  const actualSha = await sha256Hex(nro);
  if (actualSha !== build.nro_sha256) {
    throw new Error(t('errNroHash'));
  }
  const envBytes = new TextEncoder().encode(generateEnvTxt(envConfig));
  return { nro, licenses, envBytes, build };
}

/**
 * Builds the list of package entries to write (either to a directory or to a ZIP64 stream).
 * Each entry has: { path (under switch/defjamx_re/), size, chunks() }
 */
export async function buildPackageEntries({
  manifest,
  gameInfo,
  core,
  enableZarf,
  enabledPackIds,
  packSources, // Map<packId, { mode:'local'|'remote'|'dropped', baseUrl?, files? }>
  songs,       // Array<{ name, file }>
  log,
  signal,
  onPatchProgress,
}) {
  const entries = [];
  const prefix = ROOT_DIR;

  // 1. Core port files
  entries.push({
    path: `${prefix}/${core.build.nro}`,
    size: core.nro.length,
    chunks: async function* () { yield core.nro; },
  });
  entries.push({
    path: `${prefix}/defjamx_env.txt`,
    size: core.envBytes.length,
    chunks: async function* () { yield core.envBytes; },
  });
  entries.push({
    path: `${prefix}/${core.build.licenses}`,
    size: core.licenses.length,
    chunks: async function* () { yield core.licenses; },
  });

  // 2. Game files (from Xbox ISO or folder)
  for (const gf of gameInfo.gameFiles) {
    entries.push({
      path: `${prefix}/game/${gf.path}`,
      size: gf.size,
      chunks: () => streamGameFile(gf, signal),
    });
  }

  // 3. ZARF Spanish translation (apply 28 deltas in browser + pack metadata & textures.hdpack)
  if (enableZarf && manifest.es_zarf) {
    throwIfAborted(signal);
    const z = manifest.es_zarf;
    log(t('logPatchingZarf'));
    const iniBytes = await fetchBytesChecked(`${z.base}/language.ini`, signal);
    const iniText = new TextDecoder('utf-8').decode(iniBytes);

    const gameByLow = new Map(gameInfo.gameFiles.map((f) => [f.path.toLowerCase(), f]));
    const { files: patchedMap } = await applyLanguagePack({
      iniText,
      readPatch: (patchRel) => fetchBytesChecked(`${z.base}/${patchRel}`, signal),
      readGameFile: async (relPath) => {
        const gf = gameByLow.get(relPath.toLowerCase());
        if (!gf) throw new Error(`Missing source file for ZARF patch: ${relPath}`);
        return gf.read(0, gf.size);
      },
      onProgress: onPatchProgress,
    });
    log(t('logZarfDone', { n: patchedMap.size }), 'ok');

    for (const [relPath, bytes] of patchedMap.entries()) {
      entries.push({
        path: `${prefix}/mods/es-zarf/game/${relPath}`,
        size: bytes.length,
        chunks: async function* () { yield bytes; },
      });
    }
    for (const f of z.files) {
      const url = `${z.base}/${f.path}`;
      entries.push({
        path: `${prefix}/mods/es-zarf/${f.path}`,
        size: f.size,
        chunks: () => streamFetchUrl(url, signal),
      });
    }
  }

  // 4. HD Texture packs
  for (const pack of manifest.hd_packs || []) {
    if (!enabledPackIds.includes(pack.id)) continue;
    const src = packSources.get(pack.id);
    if (!src) {
      throw new Error(t('errMissingPack', { id: pack.id }));
    }
    log(t('logPackStreaming', { name: pack.name, size: formatBytes(pack.total_size) }));
    if (src.mode === 'dropped') {
      const allowed = new Set(pack.files.map((f) => f.path.toLowerCase()));
      for (const df of src.files) {
        if (allowed.has(df.relPath.toLowerCase())) {
          entries.push({
            path: `${prefix}/mods/${pack.id}/${df.relPath}`,
            size: df.size,
            chunks: df.chunks,
          });
        }
      }
    } else {
      for (const f of pack.files) {
        const url = `${src.baseUrl}/${f.path}`;
        entries.push({
          path: `${prefix}/mods/${pack.id}/${f.path}`,
          size: f.size,
          chunks: () => streamFetchUrl(url, signal),
        });
      }
    }
  }

  // 5. Optional custom Beatbox songs
  for (const song of (songs || []).slice(0, MAX_SONGS)) {
    entries.push({
      path: `${prefix}/songs/${song.name}`,
      size: song.file.size,
      chunks: () => streamBlobFile(song.file, signal),
    });
  }

  return entries;
}

/**
 * Streams entries directly into a user-selected directory via File System Access API.
 */
export async function writeEntriesToDirectory({ rootDirHandle, entries, onProgress, signal }) {
  const totalBytes = entries.reduce((acc, e) => acc + e.size, 0);
  let written = 0;
  const startTime = performance.now();

  // Strip leading "switch/defjamx_re/" if user already picked defjamx_re or switch
  let targetBase = rootDirHandle;
  const pickedName = rootDirHandle.name.toLowerCase();
  let stripPrefix = '';
  if (pickedName === 'defjamx_re') {
    stripPrefix = `${ROOT_DIR}/`;
  } else if (pickedName === 'switch') {
    stripPrefix = 'switch/';
  }

  const dirCache = new Map();
  async function getDir(relDir) {
    if (!relDir) return targetBase;
    if (dirCache.has(relDir)) return dirCache.get(relDir);
    let cur = targetBase;
    for (const part of relDir.split('/')) {
      cur = await cur.getDirectoryHandle(part, { create: true });
    }
    dirCache.set(relDir, cur);
    return cur;
  }

  for (const entry of entries) {
    throwIfAborted(signal);
    const outPath = stripPrefix && entry.path.startsWith(stripPrefix)
      ? entry.path.slice(stripPrefix.length)
      : entry.path;
    const slash = outPath.lastIndexOf('/');
    const dirPath = slash >= 0 ? outPath.slice(0, slash) : '';
    const fileName = slash >= 0 ? outPath.slice(slash + 1) : outPath;
    const dir = await getDir(dirPath);
    const fileHandle = await dir.getFileHandle(fileName, { create: true });
    const writable = await fileHandle.createWritable();
    try {
      for await (const chunk of entry.chunks()) {
        throwIfAborted(signal);
        await writable.write(chunk);
        written += chunk.byteLength;
        const elapsed = Math.max(0.1, (performance.now() - startTime) / 1000);
        const speedBps = written / elapsed;
        const etaSec = speedBps > 0 ? (totalBytes - written) / speedBps : 0;
        if (onProgress) {
          onProgress({ written, totalBytes, currentFile: outPath, speedBps, etaSec });
        }
      }
    } finally {
      await writable.close();
    }
  }
}

/**
 * Streams entries into a ZIP64 file via any sink { write(Uint8Array), close() }.
 */
export async function writeEntriesToZipSink({ sink, entries, onProgress, signal }) {
  const totalBytes = entries.reduce((acc, e) => acc + e.size, 0);
  let written = 0;
  const startTime = performance.now();
  const zip = new ZipWriter(sink);

  for (const entry of entries) {
    throwIfAborted(signal);
    await zip.addFile(entry.path, entry.size, entry.chunks(), (chunk) => {
      written += chunk.byteLength;
      const elapsed = Math.max(0.1, (performance.now() - startTime) / 1000);
      const speedBps = written / elapsed;
      const etaSec = speedBps > 0 ? (totalBytes - written) / speedBps : 0;
      if (onProgress) {
        onProgress({ written, totalBytes, currentFile: entry.path, speedBps, etaSec });
      }
    });
  }
  await zip.finish();
  if (sink.close) await sink.close();
}

/**
 * Builds a compact update-only ZIP (defjamx.nro + LICENSES.txt) into a Blob.
 */
export async function buildUpdateZipBlob(manifest, signal) {
  const build = manifest.builds[0];
  const [nro, licenses] = await Promise.all([
    fetchBytesChecked(`./release/${build.nro}?sha256=${build.nro_sha256}`, signal),
    fetchBytesChecked(`./release/${build.licenses}`, signal),
  ]);
  const actualSha = await sha256Hex(nro);
  if (actualSha !== build.nro_sha256) {
    throw new Error(t('errNroHash'));
  }
  const parts = [];
  const sink = {
    async write(u8) { parts.push(u8.slice()); },
    async close() {},
  };
  const zip = new ZipWriter(sink);
  await zip.addBytes(`${ROOT_DIR}/${build.nro}`, nro);
  await zip.addBytes(`${ROOT_DIR}/${build.licenses}`, licenses);
  await zip.finish();
  return new Blob(parts, { type: 'application/zip' });
}

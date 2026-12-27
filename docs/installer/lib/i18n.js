// Bilingual dictionary (Spanish / English) and formatting helpers for
// Def Jam: Fight for NY Remastered — Switch Web Installer.

export const LANGUAGES = [
  { code: 'es', label: 'ES', name: 'Español' },
  { code: 'en', label: 'EN', name: 'English' },
];

const STRINGS = {
  es: {
    pageTitle: 'Def Jam: Fight for NY Remastered — Instalador Nintendo Switch',
    heroBadge: 'NINTENDO SWITCH · REMASTERED',
    heroLead:
      'Construye tu paquete completo de <strong>Def Jam: Fight for NY Remastered</strong> (juego base, <strong>Español ZARF</strong> y <strong>texturas HD</strong>) desde tu propia copia de <strong>Xbox original</strong>. <strong>100% en tu navegador</strong>: tus archivos jamás se suben a ningún servidor.',
    pillFps: '60 FPS',
    pillHd: 'Texturas HD',
    pillWide: '16:9 True Widescreen',
    pillLang: 'Inglés / Español',
    pillTracks: 'Pistas personalizadas',

    stepper1: 'Copia Xbox',
    stepper2: 'Instalar',

    step1Title: '1. Tu copia de Xbox original',
    step1Badge: 'Requerido',
    step1Desc:
      'Arrastra tu imagen <strong>.iso / .xiso</strong> de Xbox original (USA NTSC-U, Title ID <code>0x45410049</code>).',
    dropGameTitle: 'Arrastra aquí tu .ISO o .XISO',
    btnPickIso: 'Seleccionar .ISO / .XISO',
    btnPickFolder: 'Seleccionar Carpeta del Juego',
    nothingChosen: 'Ningún archivo seleccionado aún.',
    chosenFile: 'Imagen: {name} ({size})',
    chosenFolder: 'Carpeta: {name} — {count} archivos ({size})',
    statusChecking: 'Analizando ejecutable default.xbe y carpetas…',
    statusSupported: '✓ Copia oficial USA (NTSC-U) verificada y completa',
    statusExecutableOnly: 'Faltan carpetas del disco ({missing}). Selecciona la carpeta completa o la ISO.',
    statusWrongRegion: 'Región no compatible (no es USA NTSC-U). Solo se admite la edición USA.',
    statusWrongRelease: 'Esta copia de default.xbe no coincide con la revisión soportada (USA Retail).',
    statusNotGame: 'El archivo default.xbe no corresponde a Def Jam: Fight for NY (Title ID 0x45410049).',
    statusNoExecutable: 'No se encontró default.xbe en la selección.',
    statusBadIso: 'No se detectó un sistema de archivos Xbox (XDVDFS) válido en esta imagen.',
    shaLabel: 'SHA-256:',

    step2Title: '2. Mods Remastered y Texturas HD',
    step2Badge: 'Opcional · Recomendado',
    step2Desc:
      'Elige qué mejoras incluir en <code>sdmc:/switch/defjamx_re/mods/</code>. La traducción al español <strong>ZARF</strong> se parchea aquí mismo en el navegador desde tu copia.',
    presetFull: '★ Remastered Completo',
    presetEsUi: 'Español + Menús HD',
    presetBase: 'Solo Juego Base',

    zarfBadge: 'INCLUIDO · PARCHEO EN NAVEGADOR',
    zarfDesc:
      'Menús, HUD, historia y subtítulos en español + 162 texturas 4× HD traducidas y 4 extensiones panorámicas. Se reconstruye en el navegador con 28 parches binarios (.djd).',
    zarfMeta: '162 texturas HD · 28 parches .djd · ~14 MB pack (+ ~138 MB archivos parcheados)',

    packAuto: '☁ Auto-descarga 1-clic',
    packLocal: '✓ Listo desde local',
    packDropped: '✓ Cargado manualmente',
    packManual: '⬇ Descargar / Arrastrar',
    packWideTag: '+ {n} wide',
    packTexCount: '{n} texturas',
    packGetLink: 'Descargar pack',

    manualToggle: '¿Tienes packs descargados en tu PC? Arrástralos aquí (ZIP o carpeta mods/)',
    manualDropTitle: 'Arrastra archivos .zip o carpetas de packs HD',
    manualDropSub: 'Admite carpetas con textures.hdpack, carpetas mods/ completas o archivos .zip',
    btnPickModZip: 'Seleccionar .ZIP(s)',
    btnPickModFolder: 'Seleccionar carpeta mods/',
    manualHint:
      'Al servir el instalador en local (<code>tools/serve_installer.py</code>) los 4 packs se detectan automáticamente en 1 clic. En GitHub Pages, si aún no hay espejo remoto, puedes arrastrar aquí los packs descargados.',

    songsToggle: 'Música personalizada Beatbox (opcional — hasta 27 canciones)',
    songsDropTitle: 'Arrastra canciones (.mp3, .flac, .ogg, .wav)',
    songsDropSub: 'Se guardarán en sdmc:/switch/defjamx_re/songs/ para el Beatbox',
    btnPickSongs: 'Añadir canciones',
    songsCount: '{count} / 27 canciones añadidas',
    songsClear: 'Quitar todas',
    songsLimitWarn: 'Se alcanzó el límite máximo de 27 canciones personalizadas para el Beatbox.',

    step3Title: '3. Configuración de Switch',
    step3Badge: 'defjamx_env.txt',
    step3Desc: 'Personaliza los ajustes iniciales que se guardarán junto a <code>defjamx.nro</code> (luego puedes cambiarlos desde el Mod Menu manteniendo <code>(-) 1s</code>).',
    cfgGpu: 'Perfil GPU Handheld',
    cfgGpu307: '307 MHz · Stock',
    cfgGpu384: '384 MHz · Recomendado',
    cfgGpu460: '460 MHz · Máximo',
    cfgLang: 'Idioma del Juego',
    cfgLangAuto: 'Auto Switch',
    cfgLangEs: 'Español (ZARF)',
    cfgLangEn: 'Inglés',
    cfgAf: 'Filtrado Anisotrópico',
    cfgLod: 'Mipmap LOD Bias',
    cfgLodSharp: '-0.25 · Más nítido',
    cfgLodZero: '0.0 · Neutro',
    cfgFpsLog: 'Telemetría FPS en log',
    cfgOff: 'Desactivado',
    cfgOn: 'Activado',
    envPreviewToggle: 'Ver vista previa de defjamx_env.txt',

    step2Title: '2. Generar e Instalar',
    bkGame: 'Juego base Xbox',
    bkCore: 'Port Switch (defjamx.nro + env + licencias)',
    bkZarf: 'Español ZARF (parches + HD)',
    bkHd: 'Packs de texturas HD ({n})',
    bkSongs: 'Canciones Beatbox ({n})',
    bkTotal: 'Tamaño total estimado',
    btnInstallDir: '⚡ Instalar directo a microSD / Carpeta',
    btnBuildZip: 'Descargar',
    btnBuildZipAgain: 'Descargar de nuevo',
    btnUpdateOnly: '🔄 Solo actualizar port (defjamx_re_update.zip)',
    dirApiNote: 'La escritura directa a microSD requiere Chrome, Edge o Brave en escritorio.',
    btnCancel: 'Cancelar',
    cancelRequested: 'Cancelando operación…',
    doneDir: '¡Instalación completada en switch/defjamx_re/!',
    doneZip: '¡Archivo .zip listo! Extrae la carpeta defjamx_re dentro de sdmc:/switch/.',
    doneUpdate: '¡Actualización descargada! Extrae defjamx.nro dentro de sdmc:/switch/defjamx_re/.',

    logTitle: 'Registro en vivo',
    btnCopyLog: 'Copiar log',
    btnClearLog: 'Limpiar',
    logCopied: 'Log copiado al portapapeles.',
    logReady: 'Instalador listo. Carga tu copia de Xbox para empezar.',
    logNoIsoYet: 'Esperando archivo .iso / .xiso o carpeta con default.xbe…',

    step5Title: '5. Cómo jugarlo en tu Nintendo Switch',
    guide1: 'Copia o extrae el contenido para que quede la ruta exacta <code>sdmc:/switch/defjamx_re/defjamx.nro</code> (junto a <code>game/</code>, <code>mods/</code> y <code>defjamx_env.txt</code>).',
    guide2: 'En la Switch, mantén pulsado <strong>R</strong> al abrir cualquier juego instalado para entrar al <strong>Homebrew Menu con RAM completa</strong> (no uses el Álbum).',
    guide3: 'Inicia <strong>Def Jam: Fight for NY Remastered</strong>. La primera carga prepara la caché de shaders en la SD.',
    kbdModMenu: 'Mantén (-) 1s',
    shortcutMenu: 'Abrir / cerrar Mod Menu',
    shortcutFps: 'Mostrar / ocultar FPS',
    shortcutSongs: 'Control de Beatbox',
    shortcutRestart: 'Reiniciar cambios (Unlock All / idioma)',

    modalTitle: 'Atención',
    modalClose: 'Entendido',
    footerRepo: 'Repositorio GitHub',
    footerReleases: 'Releases',
    footerCredits: 'Port Switch: <strong>markaurel13 / Boss Shifu</strong>.',
    footerLegal:
      'Este instalador NO aloja ni distribuye ROMs, ISOs ni archivos del juego original. Debes proporcionar tu propia copia legal de Def Jam: Fight for NY (Xbox NTSC-U). Todo el procesamiento ocurre localmente en tu navegador.',

    errCancelled: 'Operación cancelada por el usuario.',
    errDownload: 'Error descargando {url} (HTTP {status}).',
    errNroHash: 'La firma SHA-256 de defjamx.nro no coincide con manifest.json.',
    errMissingPack: 'El pack "{id}" está activado pero no está disponible en servidor ni cargado localmente. Arrástralo o desactívalo.',
    errModUnrecognized: 'No se reconoció ningún pack compatible en "{name}".',
    logPatchingZarf: 'Parcheando traducción al español ZARF en el navegador (28 deltas .djd)…',
    logZarfDone: 'ZARF español aplicado y verificado por SHA-256 ({n} archivos reconstruidos).',
    logDownloadingNro: 'Descargando defjamx.nro y verificando SHA-256…',
    logPackStreaming: 'Incluyendo pack HD: {name} ({size})…',
    logPackReady: 'Pack detectado para "{name}" desde "{source}" ({count} archivos).',
    logProbedAuto: 'Auto-descarga activa: {n}/4 packs HD listos en 1 clic.',
    logProbedManual: 'No se pudieron detectar los packs HD remotos. Revisa tu conexión e inténtalo de nuevo.',
    errSwInactive: 'La descarga directa no está lista todavía. Recarga la página e inténtalo de nuevo.',
    errManifest: 'Error cargando manifest.json: {msg}',
    logWritingFile: 'Escribiendo {name} ({size})…',
    logBuildingZip: 'Creando el archivo .zip…',
    logFinalizingZip: 'Finalizando y guardando el archivo .zip…',
    errZipUnsupported: 'Tu navegador no soporta descargas grandes de .zip. Usa Chrome, Edge o Brave.',
    logGameVerified: 'Juego verificado: Def Jam: Fight for NY (USA) — {count} archivos ({size}).',
  },
  en: {
    pageTitle: 'Def Jam: Fight for NY Remastered — Nintendo Switch Installer',
    heroBadge: 'NINTENDO SWITCH · REMASTERED',
    heroLead:
      'Build your complete <strong>Def Jam: Fight for NY Remastered</strong> package (base game, <strong>ZARF Spanish</strong>, and <strong>HD texture packs</strong>) from your own <strong>original Xbox</strong> copy. <strong>100% in your browser</strong>: your game files never leave your computer.',
    pillFps: '60 FPS',
    pillHd: 'HD Textures',
    pillWide: '16:9 True Widescreen',
    pillLang: 'English / Spanish',
    pillTracks: 'Custom Tracks',

    stepper1: 'Xbox Copy',
    stepper2: 'Install',

    step1Title: '1. Your original Xbox copy',
    step1Badge: 'Required',
    step1Desc:
      'Drop your original Xbox <strong>.iso / .xiso</strong> image (USA NTSC-U, Title ID <code>0x45410049</code>).',
    dropGameTitle: 'Drop your .ISO or .XISO here',
    btnPickIso: 'Select .ISO / .XISO',
    btnPickFolder: 'Select Game Folder',
    nothingChosen: 'Nothing chosen yet.',
    chosenFile: 'Image: {name} ({size})',
    chosenFolder: 'Folder: {name} — {count} files ({size})',
    statusChecking: 'Checking default.xbe and disc folders…',
    statusSupported: '✓ Official USA (NTSC-U) copy verified and complete',
    statusExecutableOnly: 'Missing disc folders ({missing}). Please select the complete folder or ISO.',
    statusWrongRegion: 'Unsupported region (not USA NTSC-U). Only the USA retail edition is supported.',
    statusWrongRelease: 'This default.xbe does not match the supported USA retail revision.',
    statusNotGame: 'default.xbe does not belong to Def Jam: Fight for NY (Title ID 0x45410049).',
    statusNoExecutable: 'default.xbe was not found in your selection.',
    statusBadIso: 'No valid Xbox (XDVDFS) file system was found in this image.',
    shaLabel: 'SHA-256:',

    step2Title: '2. Remastered Mods & HD Textures',
    step2Badge: 'Optional · Recommended',
    step2Desc:
      'Choose which enhancements to pack into <code>sdmc:/switch/defjamx_re/mods/</code>. The <strong>ZARF</strong> Spanish patch is applied right here in your browser.',
    presetFull: '★ Full Remastered',
    presetEsUi: 'Spanish + HD Menus',
    presetBase: 'Base Game Only',

    zarfBadge: 'INCLUDED · IN-BROWSER PATCH',
    zarfDesc:
      'Spanish menus, HUD, Story mode, and subtitles plus 162 4× HD translated textures and 4 widescreen extensions. Rebuilt locally from 28 binary deltas (.djd).',
    zarfMeta: '162 HD textures · 28 .djd patches · ~14 MB pack (+ ~138 MB patched files)',

    packAuto: '☁ 1-Click Auto-Download',
    packLocal: '✓ Local Pack Ready',
    packDropped: '✓ Loaded Manually',
    packManual: '⬇ Download / Drop',
    packWideTag: '+ {n} wide',
    packTexCount: '{n} textures',
    packGetLink: 'Download pack',

    manualToggle: 'Have HD packs downloaded on your PC? Drop them here (ZIP or mods/ folder)',
    manualDropTitle: 'Drop .zip packs or HD texture folders',
    manualDropSub: 'Supports folders containing textures.hdpack, full mods/ trees, or .zip archives',
    btnPickModZip: 'Select .ZIP(s)',
    btnPickModFolder: 'Select mods/ folder',
    manualHint:
      'When running locally (<code>tools/serve_installer.py</code>), all 4 HD packs auto-detect for 1-click packaging. On GitHub Pages, if no remote mirror is configured yet, drop downloaded packs here.',

    songsToggle: 'Custom Beatbox Soundtrack (optional — up to 27 tracks)',
    songsDropTitle: 'Drop songs (.mp3, .flac, .ogg, .wav)',
    songsDropSub: 'Stored inside sdmc:/switch/defjamx_re/songs/ for the Beatbox',
    btnPickSongs: 'Add songs',
    songsCount: '{count} / 27 tracks added',
    songsClear: 'Remove all',
    songsLimitWarn: 'Reached the maximum limit of 27 custom Beatbox tracks.',

    step3Title: '3. Switch Configuration',
    step3Badge: 'defjamx_env.txt',
    step3Desc: 'Customize initial settings saved next to <code>defjamx.nro</code> (you can change them later inside the Mod Menu by holding <code>(-) 1s</code>).',
    cfgGpu: 'Handheld GPU Profile',
    cfgGpu307: '307 MHz · Stock',
    cfgGpu384: '384 MHz · Recommended',
    cfgGpu460: '460 MHz · Max',
    cfgLang: 'Game Language',
    cfgLangAuto: 'Switch Auto',
    cfgLangEs: 'Spanish (ZARF)',
    cfgLangEn: 'English',
    cfgAf: 'Anisotropic Filtering',
    cfgLod: 'Mipmap LOD Bias',
    cfgLodSharp: '-0.25 · Sharper',
    cfgLodZero: '0.0 · Neutral',
    cfgFpsLog: 'FPS Telemetry Log',
    cfgOff: 'Off',
    cfgOn: 'On',
    envPreviewToggle: 'Show live defjamx_env.txt preview',

    step2Title: '2. Build & Install',
    bkGame: 'Xbox base game',
    bkCore: 'Switch port (defjamx.nro + env + licenses)',
    bkZarf: 'ZARF Spanish (patches + HD)',
    bkHd: 'HD texture packs ({n})',
    bkSongs: 'Beatbox tracks ({n})',
    bkTotal: 'Estimated total size',
    btnInstallDir: '⚡ Install directly to microSD / Folder',
    btnBuildZip: 'Download',
    btnBuildZipAgain: 'Download again',
    btnUpdateOnly: '🔄 Update port only (defjamx_re_update.zip)',
    dirApiNote: 'Direct folder writing requires Chrome, Edge, or Brave on desktop.',
    btnCancel: 'Cancel',
    cancelRequested: 'Cancelling operation…',
    doneDir: 'Installation complete in switch/defjamx_re/!',
    doneZip: '.zip file ready! Extract defjamx_re into sdmc:/switch/.',
    doneUpdate: 'Update downloaded! Extract defjamx.nro into sdmc:/switch/defjamx_re/.',

    logTitle: 'Live Activity Log',
    btnCopyLog: 'Copy log',
    btnClearLog: 'Clear',
    logCopied: 'Log copied to clipboard.',
    logReady: 'Installer ready. Load your Xbox copy to get started.',
    logNoIsoYet: 'Waiting for an .iso / .xiso image or game folder with default.xbe…',

    step5Title: '5. Playing on Nintendo Switch',
    guide1: 'Copy or extract so the exact path is <code>sdmc:/switch/defjamx_re/defjamx.nro</code> (alongside <code>game/</code>, <code>mods/</code>, and <code>defjamx_env.txt</code>).',
    guide2: 'On your Switch, hold <strong>R</strong> while launching any installed game to open the <strong>Homebrew Menu in full-RAM mode</strong> (avoid Album applet mode).',
    guide3: 'Start <strong>Def Jam: Fight for NY Remastered</strong>. First boot builds the persistent shader cache on SD.',
    kbdModMenu: 'Hold (-) 1s',
    shortcutMenu: 'Open / close Mod Menu',
    shortcutFps: 'Toggle FPS counter',
    shortcutSongs: 'Beatbox controls',
    shortcutRestart: 'Apply restart changes (Unlock All / language)',

    modalTitle: 'Notice',
    modalClose: 'Got It',
    footerRepo: 'GitHub Repository',
    footerReleases: 'Releases',
    footerCredits: 'Switch Port: <strong>markaurel13 / Boss Shifu</strong>.',
    footerLegal:
      'This installer does NOT host or distribute ROMs, ISOs, or copyrighted game assets. You must provide your own legal copy of Def Jam: Fight for NY (Xbox NTSC-U). All processing happens locally in your browser.',

    errCancelled: 'Operation cancelled by user.',
    errDownload: 'Download failed for {url} (HTTP {status}).',
    errNroHash: 'defjamx.nro SHA-256 mismatch against manifest.json.',
    errMissingPack: 'Pack "{id}" is enabled but unavailable remotely or locally. Drop it manually or toggle it off.',
    errModUnrecognized: 'No recognized HD texture pack found in "{name}".',
    logPatchingZarf: 'Applying ZARF Spanish patch in browser (28 .djd deltas)…',
    logZarfDone: 'ZARF Spanish applied & SHA-256 verified ({n} rebuilt files).',
    logDownloadingNro: 'Downloading defjamx.nro and verifying SHA-256…',
    logPackStreaming: 'Adding HD pack: {name} ({size})…',
    logPackReady: 'Detected pack "{name}" from "{source}" ({count} files).',
    logProbedAuto: '1-click auto-download active: {n}/4 HD packs ready.',
    logProbedManual: 'Could not reach the remote HD packs. Check your connection and try again.',
    errSwInactive: 'Direct download is not ready yet. Reload the page and try again.',
    errManifest: 'Failed to load manifest.json: {msg}',
    logWritingFile: 'Writing {name} ({size})…',
    logBuildingZip: 'Creating the .zip file…',
    logFinalizingZip: 'Finalizing and saving the .zip file…',
    errZipUnsupported: 'Your browser does not support large .zip downloads. Please use Chrome, Edge, or Brave.',
    logGameVerified: 'Verified: Def Jam: Fight for NY (USA) — {count} files ({size}).',
  },
};

let currentLang = 'en';

export function preferredLanguage() {
  try {
    const saved = localStorage.getItem('defjam-re.lang');
    if (saved && STRINGS[saved]) return saved;
  } catch {
    // ignore storage restrictions
  }
  return 'en';
}

export function getLanguage() {
  return currentLang;
}

export function setLanguage(lang) {
  currentLang = STRINGS[lang] ? lang : 'en';
  try {
    localStorage.setItem('defjam-re.lang', currentLang);
  } catch {
    // ignore
  }
  return currentLang;
}

export function t(key, vars = {}) {
  const dict = STRINGS[currentLang] || STRINGS.en;
  let text = dict[key] ?? STRINGS.en[key] ?? key;
  for (const [k, v] of Object.entries(vars)) {
    text = text.replaceAll(`{${k}}`, String(v));
  }
  return text;
}

export function formatBytes(bytes) {
  if (!Number.isFinite(bytes) || bytes <= 0) return '0 B';
  const units = ['B', 'KB', 'MB', 'GB', 'TB'];
  let idx = 0;
  let val = bytes;
  while (val >= 1024 && idx < units.length - 1) {
    val /= 1024;
    idx++;
  }
  return `${val.toFixed(idx === 0 ? 0 : val >= 100 ? 0 : idx === 1 ? 1 : 2)} ${units[idx]}`;
}

export function formatSpeed(bps) {
  if (!Number.isFinite(bps) || bps <= 0) return '—';
  return `${formatBytes(bps)}/s`;
}

export function formatEta(seconds) {
  if (!Number.isFinite(seconds) || seconds < 0 || seconds > 86400) return '—';
  const s = Math.ceil(seconds);
  if (s < 60) return `${s}s`;
  const m = Math.floor(s / 60);
  const rem = s % 60;
  return `${m}m ${String(rem).padStart(2, '0')}s`;
}

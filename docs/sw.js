// Service Worker for streaming ZIP64 downloads (Firefox/Safari fallback)
// and lightweight caching of the installer shell.

const SHELL_CACHE = 'defjam-re-shell-v1';
const downloads = new Map();
const activeControllers = new Map();

self.addEventListener('install', (event) => {
  event.waitUntil(self.skipWaiting());
});

self.addEventListener('activate', (event) => {
  event.waitUntil(
    caches.keys().then((keys) =>
      Promise.all(keys.filter((k) => k !== SHELL_CACHE).map((k) => caches.delete(k)))
    ).then(() => self.clients.claim())
  );
});

self.addEventListener('message', (event) => {
  const { data } = event;
  if (!data) return;
  if (data.type === 'download') {
    downloads.set(data.id, data);
  } else if (data.type === 'cancel' && data.id) {
    downloads.delete(data.id);
    const ctrl = activeControllers.get(data.id);
    if (ctrl) {
      activeControllers.delete(data.id);
      try { ctrl.error(new Error('Cancelled')); } catch {}
    }
  }
});

self.addEventListener('fetch', (event) => {
  const url = new URL(event.request.url);
  if (url.origin !== self.location.origin) return;

  const dlMatch = url.pathname.match(/\/__download__\/([^/?#]+)$/);
  if (dlMatch) {
    const dlId = dlMatch[1];
    const job = downloads.get(dlId);
    downloads.delete(dlId);
    if (job) {
      event.respondWith(serveStreamedDownload(job, dlId));
    }
    return;
  }
});

function serveStreamedDownload(job, dlId) {
  const { port } = job;
  const stream = new ReadableStream(
    {
      start(controller) {
        activeControllers.set(dlId, controller);
        port.onmessage = ({ data }) => {
          if (data.type === 'chunk') controller.enqueue(new Uint8Array(data.buffer));
          else if (data.type === 'end') {
            activeControllers.delete(dlId);
            controller.close();
            port.postMessage({ type: 'ended' });
          } else if (data.type === 'error') {
            activeControllers.delete(dlId);
            controller.error(new Error(data.message));
          }
        };
      },
      pull() {
        port.postMessage({ type: 'pull' });
      },
      cancel() {
        activeControllers.delete(dlId);
        port.postMessage({ type: 'cancel' });
      },
    },
    { highWaterMark: 4 }
  );

  return new Response(stream, {
    headers: {
      'Content-Type': 'application/zip',
      'Content-Disposition': `attachment; filename="${job.filename}"`,
      'Content-Length': String(job.size),
    },
  });
}

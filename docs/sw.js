// Service Worker for streaming ZIP64 downloads (Firefox/Safari fallback)
// and lightweight caching of the installer shell.

const SHELL_CACHE = 'defjam-re-shell-v1';
const downloads = new Map();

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
  if (data && data.type === 'download') {
    downloads.set(data.id, data);
  }
});

self.addEventListener('fetch', (event) => {
  const url = new URL(event.request.url);
  if (url.origin !== self.location.origin) return;

  const dlMatch = url.pathname.match(/\/__download__\/([^/?#]+)$/);
  if (dlMatch) {
    const job = downloads.get(dlMatch[1]);
    downloads.delete(dlMatch[1]);
    if (job) {
      event.respondWith(serveStreamedDownload(job));
    }
    return;
  }
});

function serveStreamedDownload(job) {
  const { port } = job;
  const stream = new ReadableStream(
    {
      start(controller) {
        port.onmessage = ({ data }) => {
          if (data.type === 'chunk') controller.enqueue(new Uint8Array(data.buffer));
          else if (data.type === 'end') {
            controller.close();
            port.postMessage({ type: 'ended' });
          } else if (data.type === 'error') controller.error(new Error(data.message));
        };
      },
      pull() {
        port.postMessage({ type: 'pull' });
      },
      cancel() {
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

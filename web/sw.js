// Service worker — makes the emulator installable and fully offline.
//
// ⚠️  BUMP CACHE_VERSION on ANY change to the precached shell:
//     index.html, gb.js, main.js, manifest.webmanifest, or anything in icons/.
//     The version names the cache; bumping it is what makes `activate` evict the
//     old copies, so a stale gb.js never pairs with a fresh main.js (a broken app).
const CACHE_VERSION = 'gb-pwa-v4';

// The whole app shell. `make web` embeds the WASM in gb.js (-sSINGLE_FILE=1) and
// inlines the audio worklet + CSS, so these few fixed-name, same-origin files are
// the entire thing. ROMs under roms/ are deliberately excluded (see fetch below).
const ASSETS = [
  './index.html',
  './gb.js',
  './main.js',
  './manifest.webmanifest',
  './icons/icon-192.png',
  './icons/icon-512.png',
  './icons/icon-maskable-512.png',
  './icons/apple-touch-icon-180.png',
];

// addAll is atomic: if any file 404s the SW won't activate, so users keep the last
// good cache instead of a half-updated, mismatched shell. (A fresh clone must run
// `make web` first — gb.js is gitignored — or this install 404s by design.)
self.addEventListener('install', (event) => {
  event.waitUntil(caches.open(CACHE_VERSION).then((cache) => cache.addAll(ASSETS)));
  // No skipWaiting: a new build waits and activates on the next full app restart,
  // so a live game session is never yanked out from under the player.
});

self.addEventListener('activate', (event) => {
  event.waitUntil((async () => {
    for (const key of await caches.keys()) if (key !== CACHE_VERSION) await caches.delete(key);
    await self.clients.claim();
  })());
});

self.addEventListener('fetch', (event) => {
  const { request } = event;
  if (request.method !== 'GET') return;                     // never touch writes
  const url = new URL(request.url);
  if (url.origin !== self.location.origin) return;          // only our own origin
  if (url.pathname.includes('/roms/')) return;              // network-only: never cache multi-MB
                                                            // ROMs, keep the live folder listing
  // Navigations (including the start_url with ?action=…) always get the cached
  // shell so reloads work offline; fall back to the network if it isn't cached yet.
  if (request.mode === 'navigate') {
    event.respondWith(caches.match('./index.html').then((r) => r || fetch(request)));
    return;
  }
  // Precached shell assets: cache-first, network as a fallback for anything else.
  event.respondWith(caches.match(request).then((r) => r || fetch(request)));
});

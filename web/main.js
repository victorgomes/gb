// main.js — browser shell for the WebAssembly Game Boy core.
//
// Drives one emulated frame per requestAnimationFrame (paced to 59.7275 fps),
// blits the framebuffer to a Canvas, forwards keyboard input, streams audio to
// an AudioWorklet, and persists battery SRAM + save states in IndexedDB.
//
// This is a classic (non-module) script so the page also works from file:// —
// ES-module imports are blocked there. gb.js (built with -sSINGLE_FILE) embeds
// the wasm and exposes the global GbModule factory; the worklet is loaded from
// an inline Blob URL rather than a fetched file for the same file:// reason.

// AudioWorklet source, inlined so no separate file is fetched (works on file://).
const WORKLET_SRC = `
class GBProcessor extends AudioWorkletProcessor {
  constructor() {
    super();
    this.cap = 1 << 16;            // ring capacity in floats (must be power of two)
    this.mask = this.cap - 1;
    this.buf = new Float32Array(this.cap);
    this.read = 0;
    this.write = 0;
    this.port.onmessage = (e) => {
      const s = e.data;            // a Float32Array of interleaved L,R samples
      for (let i = 0; i < s.length; i++) {
        this.buf[this.write & this.mask] = s[i];
        this.write++;
      }
      // If the producer overruns, drop the oldest audio so we never read stale.
      const avail = this.write - this.read;
      if (avail > this.cap) this.read = this.write - this.cap;
    };
  }
  process(_inputs, outputs) {
    const out = outputs[0];
    const left = out[0], right = out[1] || out[0];
    const frames = left.length;    // 128 by spec
    for (let i = 0; i < frames; i++) {
      if (this.write - this.read >= 2) {
        left[i] = this.buf[this.read++ & this.mask];
        right[i] = this.buf[this.read++ & this.mask];
      } else {
        left[i] = 0; right[i] = 0; // underrun: output silence, let the buffer refill
      }
    }
    return true;
  }
}
registerProcessor('gb-processor', GBProcessor);
`;

GbModule().then((Module) => {
  // --- exported C API ------------------------------------------------------
  const api = {
    start:      Module.cwrap('gb_start', 'number', ['string']),
    runFrame:   Module.cwrap('gb_run_frame', null, []),
    present:    Module.cwrap('gb_present', 'number', []),
    setButton:  Module.cwrap('gb_set_button', null, ['number', 'number']),
    reset:      Module.cwrap('gb_reset', null, []),
    hasBattery: Module.cwrap('gb_has_battery', 'number', []),
    saveSram:   Module.cwrap('gb_save_sram', 'number', []),     // returns char* path
    audioPtr:   Module.cwrap('gb_audio_ptr', 'number', []),
    audioTake:  Module.cwrap('gb_audio_take', 'number', []),
    sampleRate: Module.cwrap('gb_sample_rate', 'number', []),
    saveState:  Module.cwrap('gb_save_state', 'number', ['string']),
    loadState:  Module.cwrap('gb_load_state', 'number', ['string']),
    isCamera:   Module.cwrap('gb_is_camera', 'number', []),
    cameraPtr:  Module.cwrap('gb_camera_frame_ptr', 'number', []),
    cameraW:    Module.cwrap('gb_camera_width', 'number', []),
    cameraH:    Module.cwrap('gb_camera_height', 'number', []),
    cameraReady: Module.cwrap('gb_camera_set_ready', null, ['number']),
  };

  const GB_WIDTH = 160, GB_HEIGHT = 144;
  const FRAME_MS = 1000 / 59.7275; // GB frame period; pace by wall-clock, not display refresh

  // --- canvas --------------------------------------------------------------
  const canvas = document.getElementById('screen');
  const ctx = canvas.getContext('2d');
  const image = ctx.createImageData(GB_WIDTH, GB_HEIGHT);
  const image32 = new Uint32Array(image.data.buffer); // 0xAABBGGRR per pixel (LE)

  // --- DOM refs ------------------------------------------------------------
  const romInput = document.getElementById('rom');
  const importStateInput = document.getElementById('importState');
  const importSramInput = document.getElementById('importSram');
  const overlayEl = document.getElementById('overlay');
  const toastEl = document.getElementById('toast');
  const badgeEl = document.getElementById('badge');
  const screenBezel = document.getElementById('screenBezel');
  const pauseBtn = document.getElementById('btnPause');
  const menuEl = document.getElementById('menu');
  const menuBtn = document.getElementById('menuBtn');
  const romPanelEl = document.getElementById('romPanel');
  const romListEl = document.getElementById('romList');
  const aboutEl = document.getElementById('about');
  const aboutCloseBtn = document.getElementById('aboutClose');
  const menuListEl = document.getElementById('menuList');
  const menuCloseBtn = document.getElementById('menuClose');
  const romBackBtn = document.getElementById('romBack');
  const romCloseBtn = document.getElementById('romClose');
  const muteItem = menuEl.querySelector('[data-act="mute"]');
  const hapticsItem = menuEl.querySelector('[data-act="haptics"]');
  const loadKnownItem = menuEl.querySelector('[data-act="load-known"]');
  const installItem = menuEl.querySelector('[data-act="install"]');
  let romLoaded = false;
  let memPath = null;

  function draw() {
    const ptr = api.present() >> 2;                    // byte offset -> Uint32 index
    image32.set(Module.HEAPU32.subarray(ptr, ptr + GB_WIDTH * GB_HEIGHT));
    ctx.putImageData(image, 0, 0);
  }

  // --- audio ---------------------------------------------------------------
  // Preferred path is an AudioWorklet (runs off the main thread). Chrome refuses
  // to load a worklet module from a blob:/data: URL on a file:// page ("Not
  // allowed to load local resource"), so when addModule fails we fall back to a
  // (deprecated) main-thread ScriptProcessorNode, which needs no module URL.
  let audioCtx = null, audioNode = null, audioMode = null, masterGain = null;
  let ring = null, ringRead = 0, ringWrite = 0, ringMask = 0; // ScriptProcessor fallback buffer

  async function initAudio() {
    if (audioCtx) return;
    audioCtx = new AudioContext({ sampleRate: api.sampleRate() }); // 44100, hardware resamples
    // Everything routes through a master gain so Mute is an instant gain=0.
    masterGain = audioCtx.createGain();
    masterGain.gain.value = muted ? 0 : 1;
    masterGain.connect(audioCtx.destination);
    try {
      const url = 'data:application/javascript;base64,' + btoa(WORKLET_SRC);
      await audioCtx.audioWorklet.addModule(url);
      audioNode = new AudioWorkletNode(audioCtx, 'gb-processor', { outputChannelCount: [2] });
      audioNode.connect(masterGain);
      audioMode = 'worklet';
    } catch {
      const cap = 1 << 16; ringMask = cap - 1;
      ring = new Float32Array(cap); ringRead = 0; ringWrite = 0;
      const node = audioCtx.createScriptProcessor(2048, 0, 2);
      node.onaudioprocess = (e) => {
        const l = e.outputBuffer.getChannelData(0), r = e.outputBuffer.getChannelData(1);
        for (let i = 0; i < l.length; i++) {
          if (ringWrite - ringRead >= 2) {
            l[i] = ring[ringRead++ & ringMask];
            r[i] = ring[ringRead++ & ringMask];
          } else { l[i] = 0; r[i] = 0; } // underrun: silence, let it refill
        }
      };
      node.connect(masterGain);
      audioNode = node;
      audioMode = 'script';
    }
  }

  function pumpAudio() {
    const n = api.audioTake();
    if (n <= 0 || !audioNode) return;
    const ptr = api.audioPtr() >> 2;
    // The heap view is reused next frame (and invalidated by memory growth).
    const src = Module.HEAPF32.subarray(ptr, ptr + n);
    if (audioMode === 'worklet') {
      audioNode.port.postMessage(new Float32Array(src)); // copy: it's transferred cross-thread
    } else {
      for (let i = 0; i < n; i++) { ring[ringWrite & ringMask] = src[i]; ringWrite++; }
      const cap = ringMask + 1;
      if (ringWrite - ringRead > cap) ringRead = ringWrite - cap; // overrun: drop oldest
    }
  }

  // --- Game Boy Camera (webcam via getUserMedia) ---------------------------
  // Only Camera ROMs (gb_is_camera) trigger a webcam prompt. Each displayed
  // frame we downscale the live <video> to the sensor's 128x120, center-cropped
  // to its aspect ratio, convert to Rec.601 luma, and push the bytes into the
  // wasm heap — mirroring the native camera_sdl.c backend. getUserMedia needs a
  // secure context (https:// or localhost); on file:// or a denied prompt the
  // core stays on its synthetic scene (we just never flip the ready flag).
  const CAM_W = api.cameraW(), CAM_H = api.cameraH();
  let camStream = null, camVideo = null, camCtx = null, camActive = false;
  const camGray = new Uint8Array(CAM_W * CAM_H);

  async function startCamera() {
    if (camActive) return;
    if (!navigator.mediaDevices?.getUserMedia) { flash('camera needs https/localhost'); return; }
    try {
      camStream = await navigator.mediaDevices.getUserMedia({ video: true, audio: false });
    } catch { flash('camera blocked — using synthetic image'); return; }
    camVideo = document.createElement('video');
    camVideo.playsInline = true; camVideo.muted = true; camVideo.srcObject = camStream;
    await camVideo.play().catch(() => {});
    const c = document.createElement('canvas');
    c.width = CAM_W; c.height = CAM_H;
    camCtx = c.getContext('2d', { willReadFrequently: true });
    camActive = true;
  }

  function stopCamera() {
    camActive = false;
    api.cameraReady(0);
    if (camStream) { camStream.getTracks().forEach((t) => t.stop()); camStream = null; }
    camVideo = null; camCtx = null;
  }

  // Grab one video frame, center-crop to the sensor aspect, downscale to 128x120,
  // and write luma into the heap. Crop + Rec.601 math match camera_sdl.c.
  function captureCamera() {
    if (!camActive || !camVideo || camVideo.readyState < 2) return; // HAVE_CURRENT_DATA
    const sw = camVideo.videoWidth, sh = camVideo.videoHeight;
    if (!sw || !sh) return;
    let cw = sw, ch = sh;
    if (sw * CAM_H > sh * CAM_W) cw = (sh * CAM_W / CAM_H) | 0; // source wider: trim the sides
    else                         ch = (sw * CAM_H / CAM_W) | 0; // source taller: trim top/bottom
    const ox = (sw - cw) >> 1, oy = (sh - ch) >> 1;
    camCtx.drawImage(camVideo, ox, oy, cw, ch, 0, 0, CAM_W, CAM_H);
    const px = camCtx.getImageData(0, 0, CAM_W, CAM_H).data; // RGBA, row-major
    for (let i = 0, j = 0; i < camGray.length; i++, j += 4)
      camGray[i] = (px[j] * 77 + px[j + 1] * 150 + px[j + 2] * 29) >> 8;
    Module.HEAPU8.set(camGray, api.cameraPtr());
    api.cameraReady(1);
  }

  // --- input ---------------------------------------------------------------
  // BTN_* indices from gb.h: RIGHT,LEFT,UP,DOWN,A,B,SELECT,START.
  const KEYMAP = {
    ArrowRight: 0, ArrowLeft: 1, ArrowUp: 2, ArrowDown: 3,
    KeyX: 4, KeyZ: 5, Backspace: 6, Enter: 7,
  };

  const TURBO_SPEED = 4; // emulated frames per real frame while turbo is held

  // Playback state driven by hotkeys/buttons; the frame loop reads these each tick.
  let speed = 1;        // 1-9, emulated frames per real frame
  let turbo = false;    // Shift / on-screen TURBO held -> run at TURBO_SPEED
  let turboHolders = 0; // how many TURBO buttons are currently held (two-handed)
  let paused = false;

  // Persisted UI prefs (localStorage), both default on. `muted` also gates the
  // audio master gain; `hapticsEnabled` gates the vibration in buzz().
  function loadBoolPref(key, dflt) {
    try { const v = localStorage.getItem(key); return v == null ? dflt : v === '1'; }
    catch { return dflt; }
  }
  function saveBoolPref(key, v) { try { localStorage.setItem(key, v ? '1' : '0'); } catch { /* private mode */ } }
  let hapticsEnabled = loadBoolPref('gb.haptics', true);
  let muted = loadBoolPref('gb.muted', false);

  function onKeyDown(e) {
    if (uiCaptureActive()) { handleUiKey(e); return; }  // an overlay is up: drive it, not the game
    const btn = KEYMAP[e.code];
    if (btn !== undefined) {
      e.preventDefault();
      if (!e.repeat) api.setButton(btn, 1);
      return;
    }
    if (e.repeat) return;
    switch (e.code) {
      case 'ShiftLeft': case 'ShiftRight': turbo = true; updateStatus(); break;
      case 'Space': paused = !paused; updateStatus(); if (paused) releaseWakeLock(); else acquireWakeLock(); break;
      case 'KeyP': saveScreenshot(); break;
      case 'KeyS': saveState(); break; // F5 on native; F5 reloads the page in browsers
      case 'KeyL': loadState(); break; // F6 on native
      default:
        if (/^Digit[1-9]$/.test(e.code)) { speed = +e.code.slice(5); updateStatus(); }
        else return; // not a hotkey: let the browser handle it
    }
    e.preventDefault();
  }

  function onKeyUp(e) {
    const btn = KEYMAP[e.code];
    if (btn !== undefined) { e.preventDefault(); api.setButton(btn, 0); return; }
    if (e.code === 'ShiftLeft' || e.code === 'ShiftRight') {
      turbo = turboHolders > 0; updateStatus(); e.preventDefault();
    }
  }
  window.addEventListener('keydown', onKeyDown);
  window.addEventListener('keyup', onKeyUp);

  // --- on-screen touch controls (mobile) -----------------------------------
  // Pointer events so several buttons work at once (hold a direction while
  // tapping A/B) and a thumb can slide across the D-pad for 8-way movement. CSS
  // sets touch-action:none on these elements, so the page never scrolls or
  // zooms under them. Each press also nudges a suspended AudioContext back to
  // life — mobile browsers only allow that from inside a user gesture.
  function kickAudio() {
    if (audioCtx && audioCtx.state === 'suspended') audioCtx.resume();
  }

  // Short haptic tap on touch controls, where the browser supports it.
  function buzz() { if (hapticsEnabled && navigator.vibrate) navigator.vibrate(10); }

  // Pointer capture keeps a finger that slides off a control still delivering its
  // pointerup there, so the button releases cleanly. It's only a nicety, and
  // WebKit throws from setPointerCapture for a second simultaneous touch — so run
  // it only AFTER the press is registered and swallow any error, otherwise holding
  // one button (e.g. turbo) would abort the handler for a tap on another (A/B).
  function capturePointer(el, pointerId) {
    try { el.setPointerCapture?.(pointerId); } catch { /* capture unavailable */ }
  }

  // Screen Wake Lock: stop the phone dimming/locking while a game is actually
  // running and visible. The OS drops the lock whenever the tab is hidden, so it
  // must be re-requested on the way back to visible. All guarded + best-effort.
  let wakeLock = null;
  async function acquireWakeLock() {
    if (!('wakeLock' in navigator) || document.hidden || !romLoaded || paused) return;
    try { wakeLock = await navigator.wakeLock.request('screen'); }
    catch { /* refused (e.g. low battery) — harmless */ }
  }
  async function releaseWakeLock() {
    try { await wakeLock?.release(); } catch { /* already released */ }
    wakeLock = null;
  }
  function reacquireWakeLockIfRunning() { if (!wakeLock) acquireWakeLock(); }

  function bindButton(id, btn) {
    const el = document.getElementById(id);
    if (!el) return;
    const press = (e) => {
      if (e.pointerType === 'mouse' && e.button !== 0) return;
      e.preventDefault();
      el.classList.add('down');
      // With an overlay up the game is paused; repurpose A/B to drive the menu.
      if (uiCaptureActive()) {
        if (btn === 4) uiActivate();        // A confirms the selection
        else if (btn === 5) uiBack();       // B goes back / closes
        buzz();
        capturePointer(el, e.pointerId);    // so the matching pointerup clears .down
        return;
      }
      api.setButton(btn, 1);
      kickAudio();
      buzz();
      capturePointer(el, e.pointerId);
    };
    const release = (e) => {
      e.preventDefault();
      el.classList.remove('down');
      api.setButton(btn, 0);
    };
    el.addEventListener('pointerdown', press);
    el.addEventListener('pointerup', release);
    el.addEventListener('pointercancel', release);
    el.addEventListener('contextmenu', (e) => e.preventDefault());
  }
  bindButton('btnA', 4);      // BTN_A
  bindButton('btnB', 5);      // BTN_B
  bindButton('btnSelect', 6); // BTN_SELECT
  bindButton('btnStart', 7);  // BTN_START

  // Two TURBO buttons (one under each thumb). Hold to speed up, like the Shift
  // key. A holder count keeps turbo engaged while either one is pressed.
  function bindTurbo(id) {
    const el = document.getElementById(id);
    if (!el) return;
    const down = (e) => {
      if (e.pointerType === 'mouse' && e.button !== 0) return;
      e.preventDefault();
      if (el.dataset.held) return;
      el.dataset.held = '1';
      turboHolders++; turbo = true;
      el.classList.add('down');
      kickAudio(); buzz(); updateStatus();
      capturePointer(el, e.pointerId);
    };
    const up = (e) => {
      e.preventDefault();
      if (!el.dataset.held) return;
      delete el.dataset.held;
      turboHolders = Math.max(0, turboHolders - 1);
      turbo = turboHolders > 0;
      el.classList.remove('down');
      updateStatus();
    };
    el.addEventListener('pointerdown', down);
    el.addEventListener('pointerup', up);
    el.addEventListener('pointercancel', up);
    el.addEventListener('contextmenu', (e) => e.preventDefault());
  }
  bindTurbo('turboL');
  bindTurbo('turboR');

  // Pause button (in the Select/Start row) toggles the same flag as Space.
  if (pauseBtn) pauseBtn.addEventListener('click', () => { paused = !paused; buzz(); updateStatus(); if (paused) releaseWakeLock(); else acquireWakeLock(); });

  // D-pad: map the thumb's position to up to two directions, so the corners
  // give diagonals. A small centre dead zone keeps a resting thumb neutral.
  const dpad = document.getElementById('dpad');
  if (dpad) {
    const held = [0, 0, 0, 0];                 // RIGHT,LEFT,UP,DOWN — indices match BTN_*
    const cls  = ['right', 'left', 'up', 'down'];
    let dpadId = null;

    const apply = (want) => {
      for (let i = 0; i < 4; i++) {
        if (want[i] !== held[i]) { api.setButton(i, want[i]); held[i] = want[i]; }
        dpad.classList.toggle(cls[i], !!want[i]);
      }
    };
    const evalAt = (e) => {
      const r = dpad.getBoundingClientRect();
      const x = (e.clientX - r.left) / r.width  - 0.5;   // -0.5 .. 0.5
      const y = (e.clientY - r.top)  / r.height - 0.5;
      const dead = 0.16;
      apply([x > dead ? 1 : 0, x < -dead ? 1 : 0, y < -dead ? 1 : 0, y > dead ? 1 : 0]);
    };
    const release = (e) => {
      if (e.pointerId !== dpadId) return;
      e.preventDefault();
      dpadId = null;
      apply([0, 0, 0, 0]);
    };
    dpad.addEventListener('pointerdown', (e) => {
      if (e.pointerType === 'mouse' && e.button !== 0) return;
      e.preventDefault();
      // Overlay up: the D-pad's up/down navigate the menu (or scroll About).
      if (uiCaptureActive()) {
        const r = dpad.getBoundingClientRect();
        const y = (e.clientY - r.top) / r.height - 0.5;
        if (y < -0.16) uiMove(-1);
        else if (y > 0.16) uiMove(1);
        buzz();
        return;
      }
      dpadId = e.pointerId;
      evalAt(e);
      kickAudio();
      buzz();
      capturePointer(dpad, e.pointerId);
    });
    dpad.addEventListener('pointermove', (e) => {
      if (e.pointerId === dpadId) { e.preventDefault(); evalAt(e); }
    });
    dpad.addEventListener('pointerup', release);
    dpad.addEventListener('pointercancel', release);
    dpad.addEventListener('contextmenu', (e) => e.preventDefault());
  }

  // Download the current screen as a PNG (mirrors the native 'P' screenshot hotkey).
  function saveScreenshot() {
    canvas.toBlob((blob) => {
      if (!blob) return;
      const a = document.createElement('a');
      a.href = URL.createObjectURL(blob);
      a.download = stem(romName) + '.png';
      a.click();
      URL.revokeObjectURL(a.href);
    });
  }

  // --- persistence (IndexedDB) ---------------------------------------------
  // Chrome disables IndexedDB on file:// (opaque origin), so every access is
  // best-effort: failures degrade to "not persisted" rather than throwing.
  const DB_NAME = 'gb-saves', STORE = 'sram';

  function openDB() {
    return new Promise((resolve, reject) => {
      if (!self.indexedDB) { reject(new Error('no indexedDB')); return; }
      const req = indexedDB.open(DB_NAME, 1);
      req.onupgradeneeded = () => req.result.createObjectStore(STORE);
      req.onsuccess = () => resolve(req.result);
      req.onerror = () => reject(req.error);
    });
  }

  async function idbGet(key) {
    try {
      const db = await openDB();
      return await new Promise((resolve, reject) => {
        const r = db.transaction(STORE, 'readonly').objectStore(STORE).get(key);
        r.onsuccess = () => resolve(r.result || null);
        r.onerror = () => reject(r.error);
      });
    } catch { return null; }
  }

  async function idbPut(key, value) {
    try {
      const db = await openDB();
      await new Promise((resolve, reject) => {
        const tx = db.transaction(STORE, 'readwrite');
        tx.objectStore(STORE).put(value, key);
        tx.oncomplete = () => resolve();
        tx.onerror = () => reject(tx.error);
      });
      return true;
    } catch { return false; }
  }

  // Mirror cartridge.c's rom_asset_base: drop a trailing ".zip" (case-insensitive)
  // so a zipped ROM shares its save with the unzipped one.
  function assetBase(name) {
    return name.replace(/\.zip$/i, '');
  }

  // --- ROM loading + main loop ---------------------------------------------
  let rafId = 0;
  let saveKey = null, savePath = null, statePath = null, resumePath = null, romName = null;
  let flashTimer = 0;

  // Reflect playback state on the Pause glyph and a small on-screen badge.
  function updateStatus() {
    if (pauseBtn) pauseBtn.textContent = paused ? '▶' : '❚❚';
    let label = '';
    if (paused) label = '❚❚ PAUSED';
    else if (turbo) label = '▶▶ TURBO';
    else if (speed !== 1) label = 'x' + speed;
    badgeEl.textContent = label;
    badgeEl.hidden = !label;
  }

  // Briefly show a transient message (e.g. "state saved") over the screen.
  function flash(msg) {
    toastEl.textContent = msg;
    toastEl.hidden = false;
    clearTimeout(flashTimer);
    flashTimer = setTimeout(() => { toastEl.hidden = true; }, 1300);
  }

  // --- save states (single slot per ROM, persisted in IndexedDB) -----------
  async function saveState() {
    if (!statePath) return;
    if (!api.saveState(statePath)) { flash('save state failed'); return; }
    flash((await idbPut('state:' + saveKey, Module.FS.readFile(statePath)))
      ? 'state saved' : 'state saved (not persisted)');
  }

  async function loadState() {
    if (!statePath) return;
    // On a fresh page the MEMFS file is gone; pull the slot back from IndexedDB.
    try { Module.FS.stat(statePath); }
    catch {
      const blob = await idbGet('state:' + saveKey);
      if (!blob) { flash('no save state'); return; }
      Module.FS.writeFile(statePath, blob);
    }
    if (api.loadState(statePath)) { draw(); flash('state loaded'); }
    else flash('state load failed (wrong ROM?)');
  }

  async function persistSram() {
    if (!saveKey || !api.hasBattery()) return;
    const path = Module.UTF8ToString(api.saveSram());
    try {
      await idbPut(saveKey, Module.FS.readFile(path)); // Uint8Array
    } catch { /* no save file produced */ }
  }

  // Auto-resume snapshot: a full machine state captured to its OWN MEMFS path and
  // IndexedDB key ('resume:…'), kept strictly separate from the user's manual Save
  // State (statePath / 'state:…') so the autosave can never clobber that slot.
  async function persistResume() {
    if (!romLoaded || !resumePath || !saveKey) return;
    try {
      if (!api.saveState(resumePath)) return;
      await idbPut('resume:' + saveKey, Module.FS.readFile(resumePath));
    } catch { /* best-effort; a failed autosave just means a slightly older resume */ }
  }

  async function loadROM(file) {
    if (rafId) cancelAnimationFrame(rafId);
    try {
      await initAudio();
      if (audioCtx.state === 'suspended') await audioCtx.resume();
    } catch { /* audio unavailable (e.g. file:// worklet block); run silently */ }

    memPath = '/' + file.name;
    savePath = assetBase(memPath) + '.sav';
    statePath = assetBase(memPath) + '.state';
    resumePath = assetBase(memPath) + '.resume';   // auto-resume snapshot, separate from .state
    saveKey = assetBase(file.name);
    romName = file.name;

    const data = new Uint8Array(await file.arrayBuffer());
    Module.FS.writeFile(memPath, data);

    // Restore a prior battery save into MEMFS before cart_load reads it.
    const prior = await idbGet(saveKey);
    if (prior) Module.FS.writeFile(savePath, prior);

    if (!api.start(memPath)) {
      flash(`Failed to load ${file.name}`);
      return;
    }
    paused = false; turbo = false; turboHolders = 0;
    romLoaded = true;
    // Remember this cart so a reload can auto-resume it (fire-and-forget: don't add
    // load latency). Stored under its own 'lastRom' key alongside the saves.
    idbPut('lastRom', { name: file.name, bytes: data });
    overlayEl.hidden = true;
    screenBezel.classList.toggle('battery', !!api.hasBattery()); // red LED only with a battery cart
    refreshMenu();
    updateStatus();
    flash(`Loaded ${file.name}` + (api.hasBattery() ? ' · battery on' : ''));

    // A Game Boy Camera cart drives the real webcam; any other ROM tears down a
    // stream a previous camera ROM may have left running.
    if (api.isCamera()) startCamera(); else stopCamera();

    // Pace emulation by elapsed real time so it runs at the GB's 59.7275 fps no
    // matter the display refresh rate (a 120 Hz screen would otherwise run 2x fast).
    // `speed`/turbo run that many emulated frames per period; paused runs none.
    let last = performance.now(), acc = 0;
    const frame = (now) => {
      const dt = now - last;
      last = now;
      if (!paused) {
        if (camActive) captureCamera();    // keep the sensor buffer current for any shot this tick
        acc += dt;
        if (acc > 250) acc = 250;          // after a tab stall, don't spiral to catch up
        const step = turbo ? TURBO_SPEED : speed;
        let ran = false;
        while (acc >= FRAME_MS) {
          for (let i = 0; i < step; i++) api.runFrame();
          acc -= FRAME_MS;
          ran = true;
        }
        if (ran) { draw(); pumpAudio(); }
      }
      rafId = requestAnimationFrame(frame);
    };
    rafId = requestAnimationFrame(frame);
    acquireWakeLock();   // keep the screen awake now that a game is running
  }

  romInput.addEventListener('change', (e) => {
    const file = e.target.files[0];
    if (file) loadROM(file);
    e.target.value = ''; // let the same file be picked again later
  });

  // The idle screen doubles as a big "LOAD ROM" button.
  overlayEl.addEventListener('click', () => romInput.click());

  // --- on-screen overlays: Menu, ROM picker, About ------------------------
  // All three live over the LCD and only one shows at a time. Opening any of
  // them pauses a running game; closing the last one resumes it — unless the
  // player had already paused manually. showOverlay() is the single choke point
  // that keeps Menu/ROM/About mutually exclusive and the pause state in sync.
  let overlayPausing = false, resumeAfterOverlay = false;
  function anyOverlayOpen() { return !menuEl.hidden || !romPanelEl.hidden || !aboutEl.hidden; }
  function syncOverlayPause() {
    const open = anyOverlayOpen();
    if (open && !overlayPausing) {
      overlayPausing = true;
      resumeAfterOverlay = romLoaded && !paused;   // resume on close only if it was running
      if (resumeAfterOverlay) { paused = true; updateStatus(); releaseWakeLock(); }
    } else if (!open && overlayPausing) {
      overlayPausing = false;
      if (resumeAfterOverlay) { paused = false; updateStatus(); acquireWakeLock(); }
      resumeAfterOverlay = false;
    }
  }
  // Show exactly one overlay ('menu' | 'rom' | 'about') or none (null). Doing the
  // swap in one place means moving between panels never momentarily resumes.
  function showOverlay(which) {
    menuEl.hidden = which !== 'menu';
    romPanelEl.hidden = which !== 'rom';
    aboutEl.hidden = which !== 'about';
    menuBtn.setAttribute('aria-expanded', which === 'menu' ? 'true' : 'false');
    if (which === 'menu') { refreshMenu(); selectFirst(menuListEl); } else clearSel(menuListEl);
    if (which !== 'rom') clearSel(romPanelEl);
    if (which === 'about') { const bd = aboutEl.querySelector('.about-body'); if (bd) bd.scrollTop = 0; }
    if (which) document.activeElement?.blur?.();   // a focused button must not double-fire on Space/Enter
    syncOverlayPause();
  }
  // Thin wrappers kept for the existing call sites (menuAction, loadKnownRom).
  function openAbout(open) { showOverlay(open ? 'about' : null); }
  function closeRomPanel() { if (!romPanelEl.hidden) showOverlay(null); }
  // Global items (load a ROM, fullscreen, the prefs toggles) are always live;
  // the battery items also need a battery-backed cart; the rest need a ROM.
  const ALWAYS_ON = new Set(['load', 'load-known', 'fullscreen', 'mute', 'haptics', 'about', 'install']);
  function refreshMenu() {
    const battery = romLoaded && !!api.hasBattery();
    menuEl.querySelectorAll('.mi').forEach((b) => {
      const act = b.dataset.act;
      if (ALWAYS_ON.has(act)) b.disabled = false;
      else if (act === 'export-sram' || act === 'import-sram') b.disabled = !battery;
      else b.disabled = !romLoaded;
    });
  }
  // The Mute / Haptics labels show their current state, e.g. "Sound: Off".
  function refreshToggleLabels() {
    if (muteItem) muteItem.textContent = 'Sound: ' + (muted ? 'Off' : 'On');
    if (hapticsItem) hapticsItem.textContent = 'Haptics: ' + (hapticsEnabled ? 'On' : 'Off');
  }
  function setMuted(m) {
    muted = m; saveBoolPref('gb.muted', m);
    if (masterGain) masterGain.gain.value = m ? 0 : 1;
    refreshToggleLabels();
    flash(m ? 'sound off' : 'sound on');
  }
  function setHaptics(h) {
    hapticsEnabled = h; saveBoolPref('gb.haptics', h);
    refreshToggleLabels();
    if (h) buzz();                    // a confirming tap when turning it back on
    flash(h ? 'haptics on' : 'haptics off');
  }
  // --- keyboard / on-screen navigation of the overlays ---------------------
  // While an overlay is up the game is paused, so the same inputs (arrow keys +
  // A/B, or the on-screen D-pad + A/B) drive the menu instead: Up/Down move the
  // selection, A confirms, B goes back/closes. About/Help has no list — there
  // Up/Down scroll the text. Disabled items are skipped while navigating.
  function uiCaptureActive() { return anyOverlayOpen(); }
  function activeList() {
    if (!menuEl.hidden) return menuListEl;
    if (!romPanelEl.hidden) return romListEl;
    return null;                        // About has no selectable list
  }
  function panelItems(container) {
    // Navigable = a real menu button that's both enabled and shown. `hidden`
    // items (Install App with no prompt, Load Known ROM with no server) must be
    // skipped so the selection never lands on something the user can't see.
    return container ? [...container.querySelectorAll('button.mi')].filter((b) => !b.disabled && !b.hidden) : [];
  }
  function clearSel(container) {
    container?.querySelectorAll('.mi.sel').forEach((b) => b.classList.remove('sel'));
  }
  function selectFirst(container) {
    clearSel(container);
    const items = panelItems(container);
    if (items.length) { items[0].classList.add('sel'); items[0].scrollIntoView({ block: 'nearest' }); }
  }
  function scrollAbout(dir) {
    const bd = aboutEl.querySelector('.about-body');
    if (bd) bd.scrollTop += dir * 48;
  }
  function uiMove(delta) {
    if (!aboutEl.hidden) { scrollAbout(delta); return; }   // scroll the text, no selection
    const list = activeList();
    const items = panelItems(list);
    if (!items.length) return;
    let i = items.findIndex((b) => b.classList.contains('sel'));
    i = i < 0 ? (delta > 0 ? 0 : items.length - 1)
              : Math.max(0, Math.min(items.length - 1, i + delta));
    clearSel(list);
    items[i].classList.add('sel');
    items[i].scrollIntoView({ block: 'nearest' });
  }
  function uiActivate() {
    if (!aboutEl.hidden) { showOverlay(null); return; }     // A on About just closes it
    const sel = activeList()?.querySelector('.mi.sel');
    if (sel && !sel.disabled) sel.click();                  // routes via the list's click handler
  }
  function uiBack() {
    if (!romPanelEl.hidden) showOverlay('menu');            // ROM picker -> back to the menu
    else showOverlay(null);                                 // menu / About -> close
  }
  function handleUiKey(e) {
    switch (e.code) {
      case 'ArrowUp':   uiMove(-1); break;
      case 'ArrowDown': uiMove(1); break;
      case 'PageUp':    uiMove(-4); break;
      case 'PageDown':  uiMove(4); break;
      case 'Enter': case 'KeyX':      uiActivate(); break;
      case 'KeyZ':  case 'Backspace': uiBack(); break;
      case 'ArrowLeft': if (!romPanelEl.hidden) showOverlay('menu'); break;
      case 'Escape':    showOverlay(null); break;
      case 'Space':     break;          // swallow: don't toggle the (already paused) game
      default: return;                  // anything else: let the browser have it
    }
    e.preventDefault();
  }

  // Overlay open/close wiring. There is deliberately no document-level click-away:
  // the overlay covers the LCD and is dismissed with its ✕, Escape, or the B
  // button, so a tap on the on-screen A/B can never close the menu under the player.
  aboutCloseBtn.addEventListener('click', (e) => { e.stopPropagation(); showOverlay(null); });
  menuCloseBtn.addEventListener('click', (e) => { e.stopPropagation(); showOverlay(null); });
  menuBtn.addEventListener('click', (e) => { e.stopPropagation(); showOverlay(menuEl.hidden ? 'menu' : null); });
  menuEl.addEventListener('click', (e) => {
    const b = e.target.closest('.mi');
    if (!b || b.disabled) return;
    e.stopPropagation();
    const act = b.dataset.act;
    const keepOpen = act === 'mute' || act === 'haptics';     // toggles refresh in place
    const swaps    = act === 'load-known' || act === 'about';  // these open another overlay
    if (!keepOpen && !swaps) showOverlay(null);
    menuAction(act);
  });

  function menuAction(act) {
    switch (act) {
      case 'load':         romInput.click(); break;
      case 'load-known':   openRomPanel(); break;
      case 'save':         saveState(); break;
      case 'loadstate':    loadState(); break;
      case 'export-state': exportState(); break;
      case 'export-sram':  exportSram(); break;
      case 'import-state': importStateInput.click(); break;
      case 'import-sram':  importSramInput.click(); break;
      case 'screenshot':   saveScreenshot(); break;
      case 'fullscreen':   toggleFullscreen(); break;
      case 'mute':         setMuted(!muted); break;
      case 'haptics':      setHaptics(!hapticsEnabled); break;
      case 'reset':        api.reset(); flash('reset'); break;
      case 'about':        openAbout(true); break;
      case 'install':      promptInstall(); break;
    }
  }

  // --- "Load Known ROM" picker (only when served by a web server) ----------
  // With a real HTTP server the roms/ folder is browsable; parse its directory
  // listing and offer the .gb/.gbc/.zip files it contains. On file:// there is
  // no listing, so the menu item stays hidden.
  let knownRomsBase = null;
  function parseDirListing(html, base) {
    const doc = new DOMParser().parseFromString(html, 'text/html');
    const seen = new Set(), out = [];
    doc.querySelectorAll('a[href]').forEach((a) => {
      const href = a.getAttribute('href') || '';
      const path = href.split(/[?#]/)[0];
      if (!/\.(gbc?|zip)$/i.test(path)) return;     // only ROM files
      let url; try { url = new URL(href, base); } catch { return; }
      if (seen.has(url.href)) return; seen.add(url.href);
      out.push({ name: decodeURIComponent(path.split('/').pop()), url: url.href });
    });
    out.sort((a, b) => a.name.localeCompare(b.name));
    return out;
  }
  async function fetchRomList(base) {
    const res = await fetch(base.href);
    if (!res.ok) throw new Error('no listing');
    return parseDirListing(await res.text(), base);
  }
  async function probeKnownRoms() {
    if (location.protocol === 'file:') return;      // need a server for a listing
    for (const rel of ['../roms/', 'roms/']) {       // repo-root serve, then web/-relative
      try {
        const base = new URL(rel, location.href);
        if ((await fetchRomList(base)).length) { knownRomsBase = base; loadKnownItem.hidden = false; return; }
      } catch { /* try the next candidate */ }
    }
  }
  async function openRomPanel() {
    showOverlay('rom');                 // swap menu -> ROM picker in one step (no resume flicker)
    romListEl.textContent = 'loading…';
    let list = [];
    try { list = await fetchRomList(knownRomsBase); } catch { /* show empty */ }
    if (romPanelEl.hidden) return;      // user backed out while the listing was fetching
    romListEl.textContent = '';
    if (!list.length) {
      const empty = document.createElement('div');
      empty.className = 'mi'; empty.style.opacity = '.5'; empty.textContent = '(no ROMs found)';
      romListEl.appendChild(empty);
      return;
    }
    for (const r of list) {
      const b = document.createElement('button');
      b.type = 'button'; b.className = 'mi'; b.textContent = r.name; b.title = r.name;
      b.addEventListener('click', () => loadKnownRom(r.url, r.name));
      romListEl.appendChild(b);
    }
    selectFirst(romListEl);             // pre-select the first ROM so arrow keys work at once
  }
  async function loadKnownRom(url, name) {
    closeRomPanel();
    flash('loading ' + name + '…');
    try {
      const res = await fetch(url);
      if (!res.ok) throw new Error('http ' + res.status);
      await loadROM(new File([await res.arrayBuffer()], name));
    } catch { flash('failed to load ' + name); }
  }
  romBackBtn.addEventListener('click', (e) => { e.stopPropagation(); showOverlay('menu'); });
  romCloseBtn.addEventListener('click', (e) => { e.stopPropagation(); showOverlay(null); });

  // --- file export / import ------------------------------------------------
  function download(bytes, name) {
    const a = document.createElement('a');
    a.href = URL.createObjectURL(new Blob([bytes], { type: 'application/octet-stream' }));
    a.download = name;
    a.click();
    URL.revokeObjectURL(a.href);
  }
  // Drop the ROM extension so downloads read e.g. "pokemon.sav", not "pokemon.gb.sav".
  function stem(name) { return (name || 'gb').replace(/\.(gbc|gb|zip)$/i, ''); }

  // Full machine snapshot -> a .state file on the user's device.
  function exportState() {
    if (!statePath || !api.saveState(statePath)) { flash('export failed'); return; }
    download(Module.FS.readFile(statePath), stem(romName) + '.state');
    flash('save state exported');
  }
  // Cartridge battery SRAM (+ RTC footer) -> a .sav file (mGBA/BGB compatible).
  function exportSram() {
    if (!api.hasBattery()) { flash('no battery save'); return; }
    try {
      const path = Module.UTF8ToString(api.saveSram());
      download(Module.FS.readFile(path), stem(romName) + '.sav');
      flash('battery save exported');
    } catch { flash('no battery save'); }
  }

  importStateInput.addEventListener('change', async (e) => {
    const file = e.target.files[0]; e.target.value = '';
    if (!file || !statePath) return;
    Module.FS.writeFile(statePath, new Uint8Array(await file.arrayBuffer()));
    if (api.loadState(statePath)) { draw(); flash('save state imported'); }
    else flash('import failed (wrong ROM?)');
  });
  importSramInput.addEventListener('change', async (e) => {
    const file = e.target.files[0]; e.target.value = '';
    if (!file || !savePath || !memPath) return;
    const bytes = new Uint8Array(await file.arrayBuffer());
    Module.FS.writeFile(savePath, bytes);   // cart_load reads this on restart
    await idbPut(saveKey, bytes);
    if (api.start(memPath)) { draw(); flash('battery save imported'); }
    else flash('import failed');
  });

  // Fullscreen the page body (not .gb): the body is a centring flex column, so
  // the device keeps its size and sits centred on black — no upscaling/stretch.
  function toggleFullscreen() {
    if (!document.fullscreenElement) document.body.requestFullscreen?.().catch(() => {});
    else document.exitFullscreen?.();
  }

  // Reflect saved prefs in the menu labels, and detect a browsable roms/ folder.
  refreshToggleLabels();
  probeKnownRoms();

  // --- PWA: persistent storage, in-app install, offline service worker -----
  // All of this is inert on file:// (a non-secure context): no service worker,
  // no install event, storage APIs absent — the app runs exactly as it did before.

  // Ask the browser to keep our IndexedDB saves from being evicted under storage
  // pressure. Best-effort: silent if unsupported or declined.
  if (navigator.storage?.persist) {
    navigator.storage.persisted()
      .then((p) => { if (!p) navigator.storage.persist(); })
      .catch(() => { /* not granted — saves are still kept best-effort */ });
  }

  // In-app install. Chromium fires `beforeinstallprompt` when the app is
  // installable; stash it, reveal the menu item, and replay it on demand. iOS
  // never fires this (install is Share -> Add to Home Screen, supported by the
  // apple-* head metas), so the item just stays hidden there — expected, not a bug.
  let deferredPrompt = null;
  function promptInstall() {
    if (!deferredPrompt) return;
    deferredPrompt.prompt();
    deferredPrompt = null;
    installItem.hidden = true;
  }
  window.addEventListener('beforeinstallprompt', (e) => {
    e.preventDefault();                 // suppress the mini-infobar; use our menu item
    deferredPrompt = e;
    installItem.hidden = false;
    if (!menuEl.hidden) refreshMenu();
  });
  window.addEventListener('appinstalled', () => {
    deferredPrompt = null;
    installItem.hidden = true;
    flash('app installed');
  });

  // Register the offline service worker, but only in a secure context (https or
  // localhost) — on file:// registration throws, so skip it and stay online-only.
  // Register straight away: this whole block runs inside the post-WASM init
  // callback, which resolves *after* the window `load` event, so deferring to a
  // `load` listener here would silently never fire.
  if ('serviceWorker' in navigator && window.isSecureContext) {
    navigator.serviceWorker.register('./sw.js').catch(() => { /* offline mode unavailable */ });
  }

  // --- auto-resume ---------------------------------------------------------
  // Honour ?action= from the manifest's start_url / shortcuts, and otherwise
  // bring the last cart back with its exact snapshot so a reload drops you right
  // back into the game. The snapshot has its own key, disjoint from the manual
  // Save State, so resuming never disturbs that slot.
  async function autoResume() {
    const action = new URLSearchParams(location.search).get('action');
    if (action) history.replaceState(null, '', location.pathname + location.hash); // don't re-fire on a later reload
    if (action === 'load') { romInput.click(); return; }    // "Load a ROM" shortcut
    if (romLoaded) return;

    let last;
    try { last = await idbGet('lastRom'); } catch { return; }
    if (!last?.bytes) return;                                // nothing to resume

    await loadROM(new File([last.bytes], last.name));        // starts the cart (restores SRAM internally)
    if (!romLoaded) return;                                  // load failed — stay on the idle screen

    // Lay the exact snapshot over the freshly-started cart. On any failure (an
    // older/incompatible snapshot) keep the SRAM-correct cart — never blank it.
    try {
      const snap = await idbGet('resume:' + saveKey);
      if (snap) {
        Module.FS.writeFile(resumePath, snap);
        if (api.loadState(resumePath)) draw();
      }
    } catch { /* keep the freshly-loaded cart as-is */ }
  }
  autoResume();

  // Persist SRAM + the auto-resume snapshot on a timer and at every hide/close,
  // and keep the wake lock in step with tab visibility.
  setInterval(() => { persistSram(); persistResume(); }, 4000);
  document.addEventListener('visibilitychange', () => {
    if (document.hidden) { persistSram(); persistResume(); releaseWakeLock(); }
    else reacquireWakeLockIfRunning();
  });
  window.addEventListener('beforeunload', () => { persistSram(); persistResume(); });
});

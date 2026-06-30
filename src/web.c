// web.c — WebAssembly frontend (Emscripten). The browser shell (web/main.js)
// drives one frame per requestAnimationFrame, reads the framebuffer for the canvas,
// drains audio for an AudioWorklet, and feeds key events in.
//
// Replaces main.c on the web build: owns the two-core globals, implements the
// platform audio sink, and exports a small C API. Split play is native-only, so the
// web build always runs core 0 (link_enabled stays false). ROM bytes and battery
// saves move through the Emscripten filesystem (MEMFS): JS writes the file and we
// hand the path to cart_load; JS reads the .sav back for IndexedDB.
#include "gb.h"
#include <emscripten.h>
#include <string.h>

GB   gb_cores[2];
GB  *gb = &gb_cores[0];
bool link_enabled = false; // split-screen link cable is native-only

// --- platform audio sink ---------------------------------------------------
// apu.c pushes interleaved-stereo f32 here within a frame; JS drains the whole batch
// after each gb_run_frame and forwards it to the AudioWorklet. Generously sized (a
// frame is ~1470 floats at 44.1 kHz / 59.7 fps); on overflow we drop, not corrupt.
#define AUDIO_CAP 16384
static float audio_buf[AUDIO_CAP];
static int   audio_count;

bool plat_audio_init(void) { return true; }

void plat_audio_push(const float *samples, int count) {
  for (int i = 0; i < count && audio_count < AUDIO_CAP; i++) audio_buf[audio_count++] = samples[i];
}

// --- Game Boy Camera source (browser webcam) -------------------------------
// camera.c pulls one CAM_W x SENSOR_H (128x120) grayscale frame per shot. With
// webcam access granted, main.js downscales the live <video> to that size, writes
// luma into cam_frame (via gb_camera_frame_ptr), and flips cam_ready; otherwise
// capture returns false and camera.c uses its synthetic scene — the same lazy,
// never-block contract as the native SDL backend. getUserMedia needs a secure
// context (https:// or localhost), so file:// pages get the synthetic scene.
#define CAM_FRAME_W 128
#define CAM_FRAME_H 120
static uint8_t cam_frame[CAM_FRAME_W * CAM_FRAME_H];
static bool    cam_ready;

bool plat_camera_capture(uint8_t *gray, int width, int height) {
  if (!cam_ready || width != CAM_FRAME_W || height != CAM_FRAME_H) return false;
  memcpy(gray, cam_frame, sizeof cam_frame);
  return true;
}

// The printer has no file sink in the web frontend yet, so prints are dropped.
void plat_printer_output(const uint32_t *pixels, int width, int height) {
  (void)pixels;
  (void)width;
  (void)height;
}

EMSCRIPTEN_KEEPALIVE float *gb_audio_ptr(void) { return audio_buf; }

// Number of floats buffered since the last call; resets the buffer.
EMSCRIPTEN_KEEPALIVE int gb_audio_take(void) {
  int n = audio_count;
  audio_count = 0;
  return n;
}

EMSCRIPTEN_KEEPALIVE int gb_sample_rate(void) { return 44100; }

// --- Game Boy Camera bridge (main.js fills cam_frame each displayed frame) --
// gb_camera_frame_ptr hands JS the sensor buffer's heap address, *_width/_height
// its dimensions, and gb_camera_set_ready toggles the synthetic fallback as the
// webcam stream starts/stops.
EMSCRIPTEN_KEEPALIVE uint8_t *gb_camera_frame_ptr(void) { return cam_frame; }
EMSCRIPTEN_KEEPALIVE int      gb_camera_width(void) { return CAM_FRAME_W; }
EMSCRIPTEN_KEEPALIVE int      gb_camera_height(void) { return CAM_FRAME_H; }
EMSCRIPTEN_KEEPALIVE void     gb_camera_set_ready(int ready) { cam_ready = ready != 0; }

// True for a Game Boy Camera cart (header type 0xFC): main.js only prompts for
// webcam access on these, never for an ordinary game.
EMSCRIPTEN_KEEPALIVE int gb_is_camera(void) { return gb_cores[0].cart.type == 0xFC; }

// --- lifecycle -------------------------------------------------------------

// (Re)load a ROM that JS has already written to `path` in MEMFS, plus any
// `<path>.sav` it restored from IndexedDB. Returns 1 on success. Power-on state
// (no boot ROM): jump straight to 0x0100.
EMSCRIPTEN_KEEPALIVE int gb_start(const char *path) {
  gb = &gb_cores[0];
  cart_free(); // release a previously loaded ROM, if any
  memset(gb, 0, sizeof *gb);
  // Load the cart first so the CGB flag (header 0x0143) is known, then set the model
  // before seeding post-boot state: gb_is_cgb() gates the color render path, banked
  // VRAM/WRAM, and the CGB register handoff (A=0x11), so cpu_init_postboot() must run
  // with the model already set. No host model preference on web, so it's a straight
  // auto-detect (CGB when bit 7 is set).
  if (!cart_load(path, "")) return 0;
  gb->model = (gb->cart.cgb_flag & 0x80) ? MODEL_CGB : MODEL_DMG;
  gb_resolve_render();
  cpu_init_postboot();
  gb->running = true;
  apu_init();
  return 1;
}

// Run the active core until the PPU finishes a frame (or a stall-guard cap so a
// disabled LCD can't spin forever). Mirrors the single-player path in main.c.
EMSCRIPTEN_KEEPALIVE void gb_run_frame(void) {
  gb = &gb_cores[0];
  gb->ppu.frame_ready = false;
  for (int cycles = 0; cycles < 80000 && !gb->ppu.frame_ready;) cycles += cpu_run_one();
}

// Convert the core's 0x00RRGGBB framebuffer into the byte order a Canvas
// ImageData expects. On the (little-endian) browser, a Uint32 view of the
// ImageData stores bytes R,G,B,A, i.e. value 0xAABBGGRR — so swap R and B and
// force alpha opaque. Returns a stable pointer JS reads via HEAPU32 each frame.
EMSCRIPTEN_KEEPALIVE uint32_t *gb_present(void) {
  static uint32_t rgba[GB_WIDTH * GB_HEIGHT];
  const uint32_t *fb = (const uint32_t *)gb_cores[0].ppu.framebuffer;
  for (int i = 0; i < GB_WIDTH * GB_HEIGHT; i++) {
    uint32_t p = fb[i];
    rgba[i] = 0xFF000000u | ((p & 0xFFu) << 16) | (p & 0xFF00u) | ((p >> 16) & 0xFFu);
  }
  return rgba;
}

// btn is a BTN_* index; JS owns the key map. Re-evaluate the joypad lines so a
// press can raise its interrupt immediately.
EMSCRIPTEN_KEEPALIVE void gb_set_button(int btn, int down) {
  if (btn < 0 || btn >= BTN_COUNT) return;
  gb = &gb_cores[0];
  gb->joypad.buttons[btn] = down != 0;
  joypad_refresh();
}

EMSCRIPTEN_KEEPALIVE void gb_reset(void) {
  gb = &gb_cores[0];
  uint8_t *rom = gb->cart.rom, *eram = gb->cart.eram;
  uint32_t rom_size = gb->cart.rom_size, eram_size = gb->cart.eram_size;
  uint8_t  cart_type = gb->cart.type, cgb_flag = gb->cart.cgb_flag;
  bool     has_battery = gb->cart.has_battery;
  char     save_path[sizeof gb->cart.save_path];
  memcpy(save_path, gb->cart.save_path, sizeof save_path);

  memset(gb, 0, sizeof *gb);
  gb->cart.rom = rom;
  gb->cart.eram = eram;
  gb->cart.rom_size = rom_size;
  gb->cart.eram_size = eram_size;
  gb->cart.type = cart_type;
  gb->cart.cgb_flag = cgb_flag;
  gb->cart.has_battery = has_battery;
  memcpy(gb->cart.save_path, save_path, sizeof gb->cart.save_path);

  // Re-derive the model from the preserved CGB flag, mirroring gb_start, so a reset
  // keeps a Color cart in CGB mode rather than silently dropping to DMG.
  gb->model = (gb->cart.cgb_flag & 0x80) ? MODEL_CGB : MODEL_DMG;
  gb_resolve_render();

  cart_reset();
  cpu_init_postboot();
  gb->running = true;
}

// True if the cart has battery-backed SRAM worth persisting.
EMSCRIPTEN_KEEPALIVE int gb_has_battery(void) { return gb_cores[0].cart.has_battery ? 1 : 0; }

// Write SRAM (+ RTC footer) to gb->cart.save_path in MEMFS; JS reads that file back
// and stores it in IndexedDB. Returns the save path so JS knows where to look.
EMSCRIPTEN_KEEPALIVE const char *gb_save_sram(void) {
  gb = &gb_cores[0];
  cart_save_sram();
  return gb->cart.save_path;
}

// Full-machine save states. JS owns the MEMFS path (and persists the file to
// IndexedDB); these just serialize/restore the active core there. gb_load_state
// returns 0 if the file is missing or was captured under a different ROM.
EMSCRIPTEN_KEEPALIVE int gb_save_state(const char *path) {
  gb = &gb_cores[0];
  return state_save(path) ? 1 : 0;
}

EMSCRIPTEN_KEEPALIVE int gb_load_state(const char *path) {
  gb = &gb_cores[0];
  return state_load(path) ? 1 : 0;
}

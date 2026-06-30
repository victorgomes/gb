// main.c — SDL3 host: window, texture, input, and the synchronization loop.
//
// The loop emulates until the PPU signals a finished frame (or a cycle cap, so
// input stays responsive while the LCD is off), then uploads gb->ppu.framebuffer to
// the texture and presents it.
#include "gb.h"
#include <SDL3/SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

GB            gb_cores[2];       // the two emulator cores
GB           *gb = &gb_cores[0]; // points at the active core
bool          link_enabled;      // true once --split wires the two cores together
static Config cfg;               // host config (gb.conf)

// ANSI styling, emitted only when stdout is a terminal so piped/captured output
// (e.g. grepping a test ROM's serial result) stays clean.
#define C_RST "\x1b[0m"
#define C_DIM "\x1b[2m"
#define C_B   "\x1b[1m"
#define C_RED "\x1b[31m"
#define C_GRN "\x1b[32m"
#define C_YEL "\x1b[33m"
#define C_CYN "\x1b[36m"
static bool        g_color = false;
static const char *col(const char *code) { return g_color ? code : ""; }

// apu.c generates samples and pushes them here; we keep the SDL device and the
// latency cap local to the host so the core stays SDL-free.
#define MAX_QUEUED_BYTES (8 * 1024 * (int)sizeof(float))
static SDL_AudioStream *audio_stream;
static bool             muted; // host-side mute: drop samples at the sink, leaving the APU running

bool plat_audio_init(void) {
  if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) return false;
  // SDL3's audio stream resamples and rebuffers internally, so we only declare
  // our source format (no buffer size, no negotiated "have" spec).
  SDL_AudioSpec spec = {.freq = 44100, .format = SDL_AUDIO_F32, .channels = 2};
  audio_stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, NULL, NULL);
  if (!audio_stream) return false;
  SDL_ResumeAudioStreamDevice(audio_stream);
  return true;
}

void plat_audio_push(const float *samples, int count) {
  if (muted) return;
  if (audio_stream && SDL_GetAudioStreamQueued(audio_stream) < MAX_QUEUED_BYTES)
    SDL_PutAudioStreamData(audio_stream, samples, count * (int)sizeof(float));
}

// The base name (ROM path minus any .zip) for naming print jobs; set in main()
// when --printer is given. Each job lands at "<base>.print-NNN.bmp".
static char g_printer_base[1024];

void plat_printer_output(const uint32_t *pixels, int width, int height) {
  static int job = 0;
  char       path[1100];
  snprintf(path, sizeof path, "%s.print-%03d.bmp", g_printer_base, job++);
  SDL_Surface *s = SDL_CreateSurfaceFrom(width, height, SDL_PIXELFORMAT_ARGB8888, (void *)pixels,
                                         width * (int)sizeof(uint32_t));
  if (!s) return;
  if (SDL_SaveBMP(s, path))
    printf("%sprinted%s %s%s%s\n", col(C_GRN), col(C_RST), col(C_DIM), path, col(C_RST));
  else
    fprintf(stderr, "%serror:%s could not write print '%s'\n", col(C_RED), col(C_RST), path);
  SDL_DestroySurface(s);
}

// plat_camera_capture lives in camera_sdl.c (the portable SDL3 webcam backend),
// shared by all native platforms; the web build supplies its own stub in web.c.

static const char *mapper_name(uint8_t type) {
  switch (type) {
    case 0x00: return "ROM only";
    case 0x01: return "MBC1";
    case 0x02: return "MBC1+RAM";
    case 0x03: return "MBC1+RAM+battery";
    case 0x05:
    case 0x06: return "MBC2";
    case 0x0B:
    case 0x0C:
    case 0x0D: return "MMM01";
    case 0x0F:
    case 0x10:
    case 0x11:
    case 0x12:
    case 0x13: return "MBC3";
    case 0x19:
    case 0x1A:
    case 0x1B:
    case 0x1C:
    case 0x1D:
    case 0x1E: return "MBC5";
    case 0xFC: return "Pocket Camera";
    case 0xFD: return "BANDAI TAMA5";
    case 0xFE: return "HuC3";
    case 0xFF: return "HuC1";
    default: return "unknown";
  }
}

static void print_help(FILE *out) {
  fprintf(out, "%s%sgb%s %s· a Game Boy (DMG) emulator%s\n\n", col(C_B), col(C_CYN), col(C_RST),
          col(C_DIM), col(C_RST));
  fprintf(out, "%sUsage:%s gb <rom.gb> [options]\n\n", col(C_B), col(C_RST));
  fprintf(out, "%sOptions:%s\n", col(C_B), col(C_RST));
  fprintf(out, "  --config <file>      config file to load (default: ./gb.conf if present)\n");
  fprintf(out, "  --boot <file>        boot through a DMG (256 B) or CGB (2304 B) boot ROM\n");
  fprintf(out, "  --dmg|--dmg0|--mgb|--sgb|--sgb2|--cgb|--cgb0|--agb  force the hardware model "
               "(default: auto)\n");
  fprintf(out, "  --serial             echo serial output to stdout (for test ROMs)\n");
  fprintf(out, "  --mooneye            headless: stop on the Mooneye LD B,B breakpoint, report\n");
  fprintf(out, "  --split [rom2]       two-player split screen via the link cable; rom2\n");
  fprintf(out, "                       optional (defaults to the same ROM for both players)\n");
  fprintf(out, "  --screenshot <file>  run headless, save a BMP after --frames, then exit\n");
  fprintf(out, "  --frames <N>         frames to run before the screenshot\n");
  fprintf(out, "  --printer            attach a Game Boy Printer; saves each print as a BMP\n");
  fprintf(out, "  -h, --help           show this help and exit\n\n");
  fprintf(out, "%sConfig file%s (flat `key = value`, '#' comments; values below are defaults):\n",
          col(C_B), col(C_RST));
  fprintf(out, "  %-17s = Up\n", "button_up");
  fprintf(out, "  %-17s = Down\n", "button_down");
  fprintf(out, "  %-17s = Left\n", "button_left");
  fprintf(out, "  %-17s = Right\n", "button_right");
  fprintf(out, "  %-17s = X\n", "button_a");
  fprintf(out, "  %-17s = Z\n", "button_b");
  fprintf(out, "  %-17s = Return\n", "button_start");
  fprintf(out, "  %-17s = Backspace\n", "button_select");
  fprintf(out, "  %-17s = Cmd+Q  %s(quits the emulator; needs the Cmd/Super modifier)%s\n", "quit",
          col(C_DIM), col(C_RST));
  fprintf(out, "  %-17s = F      %s(toggles the on-screen FPS counter)%s\n", "fps", col(C_DIM),
          col(C_RST));
  fprintf(out, "  %-17s = Tab    %s(hold to fast-forward to turbo_speed)%s\n", "turbo", col(C_DIM),
          col(C_RST));
  fprintf(out, "  %-17s = 4      %s(emulation speed while turbo is held, 1-16)%s\n", "turbo_speed",
          col(C_DIM), col(C_RST));
  fprintf(out, "  %-17s = F5     %s(write a full save state)%s\n", "save_state", col(C_DIM),
          col(C_RST));
  fprintf(out, "  %-17s = F6     %s(restore the last save state)%s\n", "load_state", col(C_DIM),
          col(C_RST));
  fprintf(out, "  %-17s = F7     %s(restore the autosave, written on reset/quit)%s\n",
          "load_autosave", col(C_DIM), col(C_RST));
  fprintf(out, "  %-17s = P      %s(save the current screen to a BMP)%s\n", "screenshot",
          col(C_DIM), col(C_RST));
  fprintf(out, "  %-17s = R      %s(reset the machine; keeps battery SRAM)%s\n", "reset",
          col(C_DIM), col(C_RST));
  fprintf(out, "  %-17s = Escape %s(toggle fullscreen; centered, black borders)%s\n", "fullscreen",
          col(C_DIM), col(C_RST));
  fprintf(out, "  %-17s = M      %s(toggle audio mute; shows a MUTE overlay)%s\n", "mute",
          col(C_DIM), col(C_RST));
  fprintf(out, "  %-17s = Space  %s(pause/resume; dims the screen, shows PAUSE)%s\n", "pause",
          col(C_DIM), col(C_RST));
  fprintf(out, "  %-17s = %s(empty; path to a DMG boot ROM)%s\n", "boot", col(C_DIM), col(C_RST));
  fprintf(out, "  %-17s = %s(empty; folder for .sav files, default: beside the ROM)%s\n",
          "battery_folder", col(C_DIM), col(C_RST));
  fprintf(out, "  %-17s = %s(empty; folder for save states, default: beside the ROM)%s\n",
          "save_folder", col(C_DIM), col(C_RST));
  fprintf(out, "  %-17s = %s(empty; folder for screenshots, default: beside the ROM)%s\n",
          "screenshot_folder", col(C_DIM), col(C_RST));
  fprintf(out, "  %-17s = 4 %s(window scale, 1-8)%s\n", "scale", col(C_DIM), col(C_RST));
  fprintf(out, "  %sbutton_* values are SDL key names: e.g. X, Z, Space, Return, Left Shift%s\n",
          col(C_DIM), col(C_RST));
  fprintf(out, "  %sin --split each player has its own keymap: prefix button_* with p1_/p2_%s\n",
          col(C_DIM), col(C_RST));
  fprintf(out, "  %snumber keys 1-9 set the emulation speed (x1-x9)%s\n", col(C_DIM), col(C_RST));
}

// Load a boot ROM into the overlay (optional, via --boot). Accepts a 256-byte
// DMG/MGB boot or a 2304-byte (0x900) CGB boot; the size is recorded so the MMU
// overlay matches. A CGB boot ROM implies CGB hardware, so it overrides the model.
static bool load_boot_rom(const char *path) {
  FILE *f = fopen(path, "rb");
  if (!f) return false;
  size_t n = fread(gb->boot.rom, 1, sizeof gb->boot.rom, f);
  fclose(f);
  if (n != 0x100 && n != 0x900) return false; // not a recognised DMG or CGB boot ROM
  gb->boot.size = (uint16_t)n;
  if (n == 0x900) { // CGB boot ROM -> run as CGB hardware
    gb->model = MODEL_CGB;
    gb_resolve_render();
  }
  return true;
}

// Build a save-state file path: `<folder>/<rom><ext>` if a folder is set, else
// `<rom><ext>` beside the ROM. `ext` distinguishes the manual slot (".gbst")
// from the autosave slot (".auto.gbst"). Does not create the folder.
static void state_path(char *out, size_t n, const char *rom, const char *folder, const char *ext) {
  if (folder && folder[0]) {
    const char *base = strrchr(rom, '/');
    base = base ? base + 1 : rom;
    snprintf(out, n, "%s/%s%s", folder, base, ext);
  } else {
    snprintf(out, n, "%s%s", rom, ext);
  }
}

// Build a timestamped screenshot path: `<folder>/<rom>-YYYYMMDD-HHMMSS.bmp` if a
// folder is set, else `<rom>-...bmp` beside the ROM. Does not create the folder.
static void screenshot_path(char *out, size_t n, const char *rom, const char *folder) {
  char   ts[24];
  time_t t = time(NULL);
  strftime(ts, sizeof ts, "%Y%m%d-%H%M%S", localtime(&t));
  if (folder && folder[0]) {
    const char *base = strrchr(rom, '/');
    base = base ? base + 1 : rom;
    snprintf(out, n, "%s/%s-%s.bmp", folder, base, ts);
  } else {
    snprintf(out, n, "%s-%s.bmp", rom, ts);
  }
}

// Save the current framebuffer to a BMP. Used by --screenshot and the hotkey.
// In split mode the two screens are composed side by side (320x144), matching
// the on-screen window.
static bool save_screenshot(const char *path) {
  if (link_enabled) {
    static uint32_t combo[GB_HEIGHT][GB_WIDTH * 2];
    for (int y = 0; y < GB_HEIGHT; y++) {
      memcpy(&combo[y][0], gb_cores[0].ppu.framebuffer[y], GB_WIDTH * sizeof(uint32_t));
      memcpy(&combo[y][GB_WIDTH], gb_cores[1].ppu.framebuffer[y], GB_WIDTH * sizeof(uint32_t));
    }
    SDL_Surface *s = SDL_CreateSurfaceFrom(GB_WIDTH * 2, GB_HEIGHT, SDL_PIXELFORMAT_ARGB8888, combo,
                                           GB_WIDTH * 2 * (int)sizeof(uint32_t));
    if (!s) return false;
    bool ok = SDL_SaveBMP(s, path);
    SDL_DestroySurface(s);
    return ok;
  }
  SDL_Surface *s = SDL_CreateSurfaceFrom(GB_WIDTH, GB_HEIGHT, SDL_PIXELFORMAT_ARGB8888,
                                         gb->ppu.framebuffer, GB_WIDTH * (int)sizeof(uint32_t));
  if (!s) return false;
  bool ok = SDL_SaveBMP(s, path);
  SDL_DestroySurface(s);
  return ok;
}

// 3x5 pixel font for the on-screen overlays: digits 0-9, 'x', then the uppercase
// letters the labels need — M U T E spell MUTE, and P A S round out PAUSE (which
// reuses U and E). Each row is 3 bits (bit 2 = leftmost pixel).
static const uint8_t FONT[18][5] = {
    {7, 5, 5, 5, 7}, {2, 6, 2, 2, 7}, {7, 1, 7, 4, 7}, {7, 1, 7, 1, 7}, {5, 5, 7, 1, 1},
    {7, 4, 7, 1, 7}, {7, 4, 7, 5, 7}, {7, 1, 2, 2, 2}, {7, 5, 7, 5, 7}, {7, 5, 7, 1, 7},
    {5, 5, 2, 5, 5}, {5, 7, 7, 5, 5}, {5, 5, 5, 5, 7}, {7, 2, 2, 2, 2}, {7, 4, 7, 4, 7},
    {7, 5, 7, 4, 4}, {7, 5, 7, 5, 5}, {7, 4, 7, 1, 7},
};
#define OVL_FG 0xFFE0F8D0u // light: text
#define OVL_BG 0xFF081820u // dark: backing box

static int glyph_index(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  switch (c) {
    case 'x': return 10;
    case 'M': return 11;
    case 'U': return 12;
    case 'T': return 13;
    case 'E': return 14;
    case 'P': return 15;
    case 'A': return 16;
    case 'S': return 17;
    default: return -1;
  }
}

static void put_px(int x, int y, uint32_t c) {
  if (x >= 0 && x < GB_WIDTH && y >= 0 && y < GB_HEIGHT) gb->ppu.framebuffer[y][x] = c;
}

// Draw a short string into the framebuffer over a dark box (4px per glyph).
static void overlay_text(int x, int y, const char *s) {
  int n = (int)strlen(s);
  for (int by = y - 1; by <= y + 5; by++)
    for (int bx = x - 1; bx <= x + n * 4; bx++) put_px(bx, by, OVL_BG);
  for (int i = 0; i < n; i++) {
    int gi = glyph_index(s[i]);
    if (gi < 0) continue;
    for (int r = 0; r < 5; r++)
      for (int col = 0; col < 3; col++)
        if (FONT[gi][r] & (4 >> col)) put_px(x + i * 4 + col, y + r, OVL_FG);
  }
}

// Pause screen for the active core: darken the whole framebuffer toward black (a
// semi-transparent overlay) and stamp a centered PAUSE label. The main loop
// snapshots and restores the framebuffer around this so resuming shows the live
// frame untouched (the core isn't running, so it never redraws it itself).
static void pause_overlay(void) {
  for (int y = 0; y < GB_HEIGHT; y++)
    for (int x = 0; x < GB_WIDTH; x++) {
      uint32_t p = gb->ppu.framebuffer[y][x];
      uint32_t r = ((p >> 16) & 0xFF) * 3 / 8, g = ((p >> 8) & 0xFF) * 3 / 8,
               b = (p & 0xFF) * 3 / 8;
      gb->ppu.framebuffer[y][x] = 0xFF000000u | (r << 16) | (g << 8) | b;
    }
  static const char label[] = "PAUSE";
  int               w = (int)(sizeof label - 1) * 4 - 1; // 4px per glyph, minus the trailing gap
  overlay_text((GB_WIDTH - w) / 2, (GB_HEIGHT - 5) / 2, label);
}

// Blargg's later test ROMs report results to cart RAM rather than serial: a
// signature (0xDE 0xB0 0x61) at $A001-$A003 marks a valid block, $A000 holds the
// status (0x80 = still running), and a zero-terminated message starts at $A004.
// Returns true once the test has finished, filling *status and the text buffer.
static bool blargg_result(uint8_t *status, char *text, size_t n) {
  if (gb->cart.eram_size < 0x2000) return false;
  if (gb->cart.eram[1] != 0xDE || gb->cart.eram[2] != 0xB0 || gb->cart.eram[3] != 0x61)
    return false;
  if (gb->cart.eram[0] == 0x80) return false; // still running
  *status = gb->cart.eram[0];
  size_t i = 0;
  for (; i + 1 < n && gb->cart.eram[4 + i]; i++) text[i] = (char)gb->cart.eram[4 + i];
  text[i] = '\0';
  return true;
}

static void set_button(SDL_Keycode key, bool down) {
  if (link_enabled) { // route to each player's core by their own keymap
    for (int b = 0; b < BTN_COUNT; b++) {
      if (key == cfg.keymap_p1[b]) gb_cores[0].joypad.buttons[b] = down;
      if (key == cfg.keymap_p2[b]) gb_cores[1].joypad.buttons[b] = down;
    }
    return;
  }
  for (int b = 0; b < BTN_COUNT; b++)
    if (key == cfg.keymap[b]) {
      gb->joypad.buttons[b] = down;
      return;
    }
}

// Raise the joypad IRQ on every active core (the active-core global drives
// joypad_refresh, so visit each in split mode).
static void joypad_refresh_all(void) {
  if (!link_enabled) {
    joypad_refresh();
    return;
  }
  GB *save = gb;
  for (int i = 0; i < 2; i++) {
    gb = &gb_cores[i];
    joypad_refresh();
  }
  gb = save;
}

// Resolve the hardware model from the cart's CGB flag (header 0x0143) and the host
// preference. Auto picks CGB when the cart advertises CGB support (bit 7).
static GBModel resolve_model(uint8_t cgb_flag) {
  switch (cfg.model_pref) {
    case MODEL_PREF_DMG: return MODEL_DMG;
    case MODEL_PREF_DMG0: return MODEL_DMG0;
    case MODEL_PREF_MGB: return MODEL_MGB;
    case MODEL_PREF_SGB: return MODEL_SGB;
    case MODEL_PREF_SGB2: return MODEL_SGB2;
    case MODEL_PREF_CGB: return MODEL_CGB;
    case MODEL_PREF_CGB0: return MODEL_CGB0;
    case MODEL_PREF_AGB: return MODEL_AGB;
    default: return (cgb_flag & 0x80) ? MODEL_CGB : MODEL_DMG;
  }
}

// Power-cycle the machine: clear all volatile state but keep the loaded ROM,
// boot-ROM image, and battery SRAM (a real reset doesn't wipe cartridge RAM).
// `use_boot` re-enters through the boot ROM; otherwise jump straight to 0x0100.
static void machine_reset(bool use_boot) {
  uint8_t *rom = gb->cart.rom, *eram = gb->cart.eram;
  uint32_t rom_size = gb->cart.rom_size, eram_size = gb->cart.eram_size;
  uint8_t  cart_type = gb->cart.type, cgb_flag = gb->cart.cgb_flag;
  bool     has_battery = gb->cart.has_battery, serial_log = gb->serial_log;
  char     save_path[sizeof gb->cart.save_path];
  uint8_t  boot_rom[sizeof gb->boot.rom];
  uint16_t boot_size = gb->boot.size;
  memcpy(save_path, gb->cart.save_path, sizeof save_path);
  memcpy(boot_rom, gb->boot.rom, sizeof boot_rom);

  memset(gb, 0, sizeof *gb);

  gb->cart.rom = rom;
  gb->cart.eram = eram;
  gb->cart.rom_size = rom_size;
  gb->cart.eram_size = eram_size;
  gb->cart.type = cart_type;
  gb->cart.cgb_flag = cgb_flag;
  gb->cart.has_battery = has_battery;
  gb->serial_log = serial_log;
  memcpy(gb->cart.save_path, save_path, sizeof gb->cart.save_path);
  memcpy(gb->boot.rom, boot_rom, sizeof gb->boot.rom);
  gb->boot.size = boot_size;

  // A CGB boot ROM (0x900) forces CGB hardware; otherwise derive from the cart flag.
  // (Keeps a CGB-boot run of a DMG cart in CGB mode across reset.)
  gb->model = boot_size == 0x900 ? MODEL_CGB : resolve_model(gb->cart.cgb_flag);
  gb_resolve_render();

  cart_reset();
  if (use_boot) {
    gb->boot.active = true;
    gb->cart.rom_bank = 1;
  } else {
    cpu_init_postboot();
  }
  gb->running = true;
}

// Write the autosave slot (on reset and quit), creating the save folder if one
// is configured. Kept separate from the F5 slot so the two never clobber.
static void autosave(const char *path) {
  if (cfg.save_folder[0]) make_dirs(cfg.save_folder);
  if (state_save(path))
    printf("%sautosaved%s state %s%s%s\n", col(C_GRN), col(C_RST), col(C_DIM), path, col(C_RST));
  else
    fprintf(stderr, "%serror:%s could not write autosave '%s'\n", col(C_RED), col(C_RST), path);
}

// Insert a "-pN" tag before the trailing ".sav" of a battery save path so the
// two cores (commonly the same ROM) don't clobber each other's SRAM in split mode.
static void suffix_sav(char *path, size_t cap, const char *tag) {
  size_t     len = strlen(path);
  const char ext[] = ".sav";
  size_t     elen = sizeof ext - 1;
  if (len >= elen && !strcmp(path + len - elen, ext))
    snprintf(path + len - elen, cap - (len - elen), "%s%s", tag, ext);
}

// Advance the active core by whole instructions until it reaches `budget`
// T-cycles or finishes a frame. Returns the cycles actually run. The split loop
// alternates this between the two cores in small slices so neither drifts more
// than one slice (well under a serial byte's ~4096 T-cycles) past the other.
static int run_core_slice(int budget) {
  int cycles = 0;
  while (cycles < budget && !gb->ppu.frame_ready) cycles += cpu_run_one();
  return cycles;
}

// A real frame ends when the PPU enters VBlank (~70224 T-cycles, signaled by
// frame_ready). The cap is only a stall guard for when the LCD is off — then no
// VBlank is produced — so it sits above one frame to never pre-empt a real one
// (which would double-present and halve playback speed).
#define FRAME_CYCLE_CAP 80000

// Parsed command line. CLI flags override gb.conf; --screenshot/--frames/--blargg/
// --mooneye are headless test-harness options with no config equivalent.
typedef struct {
  const char *rom, *rom2, *shot, *boot, *config;
  bool        serial, blargg, mooneye;
  int         max_frames;
  int         model_pref; // MODEL_PREF_* (-1 = unset: use config / auto-detect)
} Options;

// Parse argv into *o (and the link_enabled/printer_enabled globals). Returns a
// process exit code to return immediately (0 after --help, 1 on a bad flag), or
// -1 to continue.
static int parse_args(int argc, char **argv, Options *o) {
  *o = (Options){0};
  o->model_pref = -1; // unset unless a --dmg/--cgb/--agb flag is given
  for (int i = 1; i < argc; i++) {
    if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
      print_help(stdout);
      return 0;
    } else if (!strcmp(argv[i], "--split")) {
      // Local two-player split screen. An optional next non-flag token is P2's
      // ROM; otherwise P2 reuses P1's ROM (the common same-game case).
      link_enabled = true;
      if (i + 1 < argc && argv[i + 1][0] != '-') o->rom2 = argv[++i];
    } else if (!strcmp(argv[i], "--serial")) {
      o->serial = true;
    } else if (!strcmp(argv[i], "--blargg")) {
      o->blargg = true; // headless: poll the Blargg cart-RAM result protocol
    } else if (!strcmp(argv[i], "--mooneye")) {
      o->mooneye = true; // headless: stop on the LD B,B breakpoint, check the signature
    } else if (!strcmp(argv[i], "--config") && i + 1 < argc) {
      o->config = argv[++i];
    } else if (!strcmp(argv[i], "--screenshot") && i + 1 < argc) {
      o->shot = argv[++i];
    } else if (!strcmp(argv[i], "--frames") && i + 1 < argc) {
      o->max_frames = atoi(argv[++i]);
    } else if (!strcmp(argv[i], "--printer")) {
      printer_enabled = true;
    } else if (!strcmp(argv[i], "--boot") && i + 1 < argc) {
      o->boot = argv[++i];
    } else if (!strcmp(argv[i], "--dmg")) {
      o->model_pref = MODEL_PREF_DMG;
    } else if (!strcmp(argv[i], "--dmg0")) {
      o->model_pref = MODEL_PREF_DMG0;
    } else if (!strcmp(argv[i], "--mgb")) {
      o->model_pref = MODEL_PREF_MGB;
    } else if (!strcmp(argv[i], "--sgb")) {
      o->model_pref = MODEL_PREF_SGB;
    } else if (!strcmp(argv[i], "--sgb2")) {
      o->model_pref = MODEL_PREF_SGB2;
    } else if (!strcmp(argv[i], "--cgb")) {
      o->model_pref = MODEL_PREF_CGB;
    } else if (!strcmp(argv[i], "--cgb0")) {
      o->model_pref = MODEL_PREF_CGB0;
    } else if (!strcmp(argv[i], "--agb")) {
      o->model_pref = MODEL_PREF_AGB;
    } else if (argv[i][0] != '-') {
      o->rom = argv[i];
    } else {
      fprintf(stderr, "%serror:%s unknown option '%s'\n\n", col(C_RED), col(C_RST), argv[i]);
      print_help(stderr);
      return 1;
    }
  }
  return -1;
}

// Load the core(s) and print the cart banner. In split mode core 0 is player 1,
// core 1 is player 2 (independent machines); the per-core "-pN" .sav suffix keeps
// their saves apart. Returns false on any load failure.
static bool load_cores(const char *rom[2], char asset[2][1024], int ncores, bool serial_flag) {
  for (int i = 0; i < ncores; i++) {
    gb = &gb_cores[i];
    gb->serial_log = serial_flag; // serial echo is a transient test toggle, CLI-only

    // Load the cart first so the CGB flag (header 0x0143) is known before we resolve
    // the model and seed the post-boot register state (CGB hands off with A=0x11).
    if (!cart_load(rom[i], cfg.battery_folder)) {
      fprintf(stderr, "%serror:%s could not load ROM '%s'\n", col(C_RED), col(C_RST), rom[i]);
      return false;
    }
    gb->model = resolve_model(gb->cart.cgb_flag);
    gb_resolve_render();

    // With a boot ROM the bottom 256 bytes are overlaid and execution starts at
    // 0x0000; the boot ROM sets up state itself, so skip the post-boot shortcut.
    if (cfg.boot_path[0]) {
      if (!load_boot_rom(cfg.boot_path)) {
        fprintf(stderr, "%serror:%s could not load boot ROM '%s'\n", col(C_RED), col(C_RST),
                cfg.boot_path);
        return false;
      }
      gb->boot.active = true;
      gb->cart.rom_bank = 1;
    } else {
      cpu_init_postboot();
    }
    if (link_enabled)
      suffix_sav(gb->cart.save_path, sizeof gb->cart.save_path, i == 0 ? "-p1" : "-p2");

    if (link_enabled)
      printf("  %sp%d%s    %s\n", col(C_DIM), i + 1, col(C_RST), rom[i]);
    else
      printf("  %srom%s    %s\n", col(C_DIM), col(C_RST), rom[i]);
    printf("  %scart%s   %s %s(0x%02X)%s, %u KiB, %u bank%s\n", col(C_DIM), col(C_RST),
           mapper_name(gb->cart.type), col(C_DIM), gb->cart.type, col(C_RST),
           gb->cart.rom_size / 1024, gb->cart.rom_size / 0x4000,
           gb->cart.rom_size / 0x4000 == 1 ? "" : "s");
    printf("  %smodel%s  %s%s\n", col(C_DIM), col(C_RST),
           gb_is_cgb() ? (gb->model == MODEL_AGB ? "AGB" : "CGB") : "DMG",
           (gb_is_cgb() && !gb->cgb_mode) ? " (DMG-compat)" : "");
    if (!cart_type_supported(gb->cart.type))
      fprintf(stderr,
              "%s%swarning:%s unsupported mapper (0x%02X) — falling back to flat "
              "banking; bank switching is disabled, so only the first 32 KiB runs "
              "and the game will likely misbehave\n",
              col(C_B), col(C_RED), col(C_RST), gb->cart.type);
    if (gb->cart.eram_size)
      printf("  %sram%s    %u KiB%s\n", col(C_DIM), col(C_RST), gb->cart.eram_size / 1024,
             gb->cart.has_battery ? ", battery-backed" : "");
  }
  gb = &gb_cores[0];
  return true;
}

// Create the SDL window/renderer/texture (software-renderer fallback covers the
// dummy video driver / headless runs). Returns false on failure.
static bool sdl_setup(int tex_w, SDL_Window **win, SDL_Renderer **ren, SDL_Texture **tex) {
  if (!SDL_Init(SDL_INIT_VIDEO)) {
    fprintf(stderr, "%serror:%s SDL_Init: %s\n", col(C_RED), col(C_RST), SDL_GetError());
    return false;
  }
  *win = SDL_CreateWindow("GB", tex_w * cfg.scale, GB_HEIGHT * cfg.scale,
                          SDL_WINDOW_HIGH_PIXEL_DENSITY | SDL_WINDOW_RESIZABLE);
  // SDL3 picks the best driver itself; ask for vsync after creation. Fall back to
  // the software renderer (dummy video driver / headless) when none is available.
  *ren = SDL_CreateRenderer(*win, NULL);
  if (!*ren) *ren = SDL_CreateRenderer(*win, SDL_SOFTWARE_RENDERER);
  if (*ren) SDL_SetRenderVSync(*ren, 1);
  *tex = (*win && *ren) ? SDL_CreateTexture(*ren, SDL_PIXELFORMAT_ARGB8888,
                                            SDL_TEXTUREACCESS_STREAMING, tex_w, GB_HEIGHT)
                        : NULL;
  if (!*win || !*ren || !*tex) {
    fprintf(stderr, "%serror:%s SDL setup failed: %s\n", col(C_RED), col(C_RST), SDL_GetError());
    return false;
  }
  return true;
}

// Snapshot / restore every core's save-state slot (hotkeys act on both in split).
static void states_save(char files[2][1024], int ncores) {
  if (cfg.save_folder[0]) make_dirs(cfg.save_folder);
  for (int i = 0; i < ncores; i++) {
    gb = &gb_cores[i];
    if (state_save(files[i]))
      printf("%ssaved%s state %s%s%s\n", col(C_GRN), col(C_RST), col(C_DIM), files[i], col(C_RST));
    else
      fprintf(stderr, "%serror:%s could not write state '%s'\n", col(C_RED), col(C_RST), files[i]);
  }
  gb = &gb_cores[0];
}
static void states_load(char files[2][1024], int ncores, const char *noun) {
  for (int i = 0; i < ncores; i++) {
    gb = &gb_cores[i];
    if (state_load(files[i]))
      printf("%sloaded%s %s %s%s%s\n", col(C_GRN), col(C_RST), noun, col(C_DIM), files[i],
             col(C_RST));
    else
      fprintf(stderr, "%serror:%s no usable %s at '%s'\n", col(C_RED), col(C_RST), noun, files[i]);
  }
  gb = &gb_cores[0];
}

// Handle one key-down event: host hotkeys, then fall through to the joypad. The
// persistent speed / turbo / FPS-overlay toggles are updated through pointers.
static void handle_keydown(SDL_Keycode k, SDL_Keymod mod, SDL_Window *win, char state_file[2][1024],
                           char auto_file[2][1024], char asset[2][1024], int ncores, int *speed,
                           bool *turbo, bool *show_fps, bool *paused) {
  if (k == cfg.quit && (mod & SDL_KMOD_GUI))
    gb->running = false;
  else if (k == cfg.fps_key)
    *show_fps = !*show_fps;
  else if (k == cfg.turbo_key)
    *turbo = true;
  else if (k == cfg.save_key)
    states_save(state_file, ncores);
  else if (k == cfg.load_key)
    states_load(state_file, ncores, "state");
  else if (k == cfg.autoload_key)
    states_load(auto_file, ncores, "autosave");
  else if (k == cfg.screenshot_key) {
    if (cfg.screenshot_folder[0]) make_dirs(cfg.screenshot_folder);
    char shot[1024];
    screenshot_path(shot, sizeof shot, asset[0], cfg.screenshot_folder);
    if (save_screenshot(shot))
      printf("%ssaved%s screenshot %s%s%s\n", col(C_GRN), col(C_RST), col(C_DIM), shot, col(C_RST));
    else
      fprintf(stderr, "%serror:%s could not write screenshot '%s'\n", col(C_RED), col(C_RST), shot);
  } else if (k == cfg.reset_key) {
    for (int i = 0; i < ncores; i++) {
      gb = &gb_cores[i];
      autosave(auto_file[i]); // capture where we were before power-cycling
      machine_reset(cfg.boot_path[0] != '\0');
    }
    gb = &gb_cores[0];
    printf("%sreset%s\n", col(C_GRN), col(C_RST));
  } else if (k == cfg.fullscreen_key) {
    // Query the live flag so we stay in sync with the OS fullscreen control.
    bool fs = SDL_GetWindowFlags(win) & SDL_WINDOW_FULLSCREEN;
    SDL_SetWindowFullscreen(win, !fs);
  } else if (k == cfg.mute_key) {
    muted = !muted;
    if (muted && audio_stream) SDL_ClearAudioStream(audio_stream); // stop the queued tail at once
  } else if (k == cfg.pause_key) {
    *paused = !*paused;
    if (*paused && audio_stream)
      SDL_ClearAudioStream(audio_stream); // silence the held note at once
  } else if (k >= SDLK_1 && k <= SDLK_9)
    *speed = (int)(k - SDLK_0); // 1-9 set x1-x9
  else
    set_button(k, true);
}

// Emulate until the core(s) finish one frame. In --split the two cores interleave
// in small slices so neither drifts more than ~one serial bit past the other,
// then core 1 is drained to its own VBlank; mooneye_flag stops the single core on
// its LD B,B breakpoint and reports the register signature.
static void emulate_frame(bool mooneye_flag) {
  if (link_enabled) {
    const int SLICE = 512; // T-cycles per slice ~ one serial bit time
    gb_cores[0].ppu.frame_ready = false;
    gb_cores[1].ppu.frame_ready = false;
    for (int cyc = 0; cyc < FRAME_CYCLE_CAP && !gb_cores[0].ppu.frame_ready; cyc += SLICE) {
      gb = &gb_cores[0];
      run_core_slice(SLICE);
      gb = &gb_cores[1];
      run_core_slice(SLICE);
    }
    gb = &gb_cores[1];
    for (int cyc = 0; cyc < FRAME_CYCLE_CAP && !gb->ppu.frame_ready; cyc += SLICE)
      run_core_slice(SLICE);
    gb = &gb_cores[0];
    apu_mix_flush(); // combine both cores into one stereo stream
    return;
  }
  gb->ppu.frame_ready = false;
  for (int cycles = 0; cycles < FRAME_CYCLE_CAP && !gb->ppu.frame_ready;) {
    if (mooneye_flag && mmu_read(gb->cpu.pc) == 0x40) {
      bool ok = gb->cpu.regs.b == 3 && gb->cpu.regs.c == 5 && gb->cpu.regs.d == 8 &&
                gb->cpu.regs.e == 13 && gb->cpu.regs.h == 21 && gb->cpu.regs.l == 34;
      printf("%s  B=%02X C=%02X D=%02X E=%02X H=%02X L=%02X\n", ok ? "Passed" : "Failed",
             gb->cpu.regs.b, gb->cpu.regs.c, gb->cpu.regs.d, gb->cpu.regs.e, gb->cpu.regs.h,
             gb->cpu.regs.l);
      gb->running = false;
      break;
    }
    cycles += cpu_run_one();
  }
}

// Upload the framebuffer(s) to the texture and present, scaled and centered with
// black borders (so fullscreen keeps the windowed size rather than stretching).
static void render(SDL_Window *win, SDL_Renderer *ren, SDL_Texture *tex, int tex_w) {
  if (link_enabled) { // two 160-wide screens side by side
    SDL_Rect lhs = {0, 0, GB_WIDTH, GB_HEIGHT}, rhs = {GB_WIDTH, 0, GB_WIDTH, GB_HEIGHT};
    SDL_UpdateTexture(tex, &lhs, gb_cores[0].ppu.framebuffer, GB_WIDTH * (int)sizeof(uint32_t));
    SDL_UpdateTexture(tex, &rhs, gb_cores[1].ppu.framebuffer, GB_WIDTH * (int)sizeof(uint32_t));
  } else {
    SDL_UpdateTexture(tex, NULL, gb->ppu.framebuffer, GB_WIDTH * (int)sizeof(uint32_t));
  }
  SDL_SetRenderDrawColor(ren, 0, 0, 0, 0xFF);
  SDL_RenderClear(ren);
  // The DPI ratio converts the point-based scale to the renderer's pixel space;
  // windowed, the rect comes out exactly the window size.
  int ow = 0, oh = 0, ww = 0, wh = 0;
  SDL_GetRenderOutputSize(ren, &ow, &oh);
  SDL_GetWindowSize(win, &ww, &wh);
  double dpi = ww ? (double)ow / ww : 1.0;
  int    dw = (int)(tex_w * cfg.scale * dpi), dh = (int)(GB_HEIGHT * cfg.scale * dpi);
  if (dw > ow || dh > oh) { // display smaller than the scaled screen: fit, keep aspect
    double fit = (double)ow / dw < (double)oh / dh ? (double)ow / dw : (double)oh / dh;
    dw = (int)(dw * fit);
    dh = (int)(dh * fit);
  }
  SDL_FRect dst = {(float)((ow - dw) / 2), (float)((oh - dh) / 2), (float)dw, (float)dh};
  SDL_RenderTexture(ren, tex, NULL, &dst);
  SDL_RenderPresent(ren);
}

int main(int argc, char **argv) {
  setvbuf(stdout, NULL, _IOLBF, 0); // prompt logging (and serial output)
  g_color = isatty(fileno(stdout));

  Options opt;
  int     rc = parse_args(argc, argv, &opt);
  if (rc >= 0) return rc;

  // Defaults, then overlay gb.conf (the cwd default is optional; an explicit
  // --config that can't be read is an error), then let CLI flags win.
  config_defaults(&cfg);
  const char *cfg_path = opt.config ? opt.config : "gb.conf";
  bool        cfg_loaded = config_load(&cfg, cfg_path);
  if (opt.config && !cfg_loaded) {
    fprintf(stderr, "%serror:%s could not read config '%s'\n", col(C_RED), col(C_RST), opt.config);
    return 1;
  }
  if (opt.boot) snprintf(cfg.boot_path, sizeof cfg.boot_path, "%s", opt.boot);
  if (opt.model_pref >= 0) cfg.model_pref = opt.model_pref;

  if (!opt.rom) {
    fprintf(stderr, "%serror:%s no ROM given\n\n", col(C_RED), col(C_RST));
    print_help(stderr);
    return 1;
  }

  printf("%s%sgb%s %s· Game Boy emulator%s\n", col(C_B), col(C_CYN), col(C_RST), col(C_DIM),
         col(C_RST));

  // One ROM means both players run it; a token after --split gives P2 a separate ROM.
  const char *rom[2] = {opt.rom, opt.rom2 ? opt.rom2 : opt.rom};
  int         ncores = link_enabled ? 2 : 1;
  // ROM paths with any ".zip" stripped, used to name .sav/.gbst/.bmp files so a
  // zipped ROM shares its assets with the unzipped one.
  char        asset[2][1024];
  for (int i = 0; i < 2; i++) rom_asset_base(asset[i], sizeof asset[i], rom[i]);
  if (printer_enabled) {
    snprintf(g_printer_base, sizeof g_printer_base, "%s", asset[0]);
    printer_reset();
  }
  if (!load_cores(rom, asset, ncores, opt.serial)) return 1;
  if (cfg_loaded) printf("  %sconfig%s %s\n", col(C_DIM), col(C_RST), cfg_path);
  if (cfg.boot_path[0]) printf("  %sboot%s   %s\n", col(C_DIM), col(C_RST), cfg.boot_path);
  if (gb->serial_log) printf("  %sserial%s logging to stdout\n", col(C_DIM), col(C_RST));

  // In split mode the two 160-wide screens sit side by side in one window.
  const int     tex_w = link_enabled ? GB_WIDTH * 2 : GB_WIDTH;
  SDL_Window   *win;
  SDL_Renderer *ren;
  SDL_Texture  *tex;
  if (!sdl_setup(tex_w, &win, &ren, &tex)) return 1;

  if (!apu_init())
    fprintf(stderr, "%swarning:%s audio unavailable, continuing without sound\n", col(C_YEL),
            col(C_RST));

  const double frame_ms = 1000.0 / GB_FPS;

  // Save-state slots, one per core; the "-pN" tag keeps p1/p2 files apart in split.
  char state_file[2][1024], auto_file[2][1024];
  for (int i = 0; i < ncores; i++) {
    char gext[24], aext[24];
    if (link_enabled) {
      snprintf(gext, sizeof gext, "-p%d.gbst", i + 1);
      snprintf(aext, sizeof aext, "-p%d.auto.gbst", i + 1);
    } else {
      snprintf(gext, sizeof gext, ".gbst");
      snprintf(aext, sizeof aext, ".auto.gbst");
    }
    state_path(state_file[i], sizeof state_file[i], asset[i], cfg.save_folder, gext);
    state_path(auto_file[i], sizeof auto_file[i], asset[i], cfg.save_folder, aext);
  }

  for (int i = 0; i < ncores; i++) gb_cores[i].running = true;
  gb = &gb_cores[0];
  long            frames = 0;
  bool            blargg_running = false; // --blargg: ROM has signalled "running" once
  int             speed = 1;              // persistent speed from number keys 1-9
  bool            turbo = false;          // turbo key held -> run at cfg.turbo_speed
  bool            show_fps = false;       // FPS overlay toggle
  bool            paused = false;         // pause key: freeze emulation, show the PAUSE overlay
  int             fps_value = 0, fps_accum = 0;
  Uint64          fps_clock = SDL_GetTicks();
  // Saved frame(s) while paused: the dim+PAUSE overlay is drawn over a copy so the
  // core's live framebuffer survives intact for when emulation resumes.
  static uint32_t pause_fb[2][GB_HEIGHT][GB_WIDTH];
  while (gb->running) {
    Uint64 start = SDL_GetTicks();

    SDL_Event e;
    while (SDL_PollEvent(&e)) {
      if (e.type == SDL_EVENT_QUIT)
        gb->running = false;
      else if (e.type == SDL_EVENT_KEY_DOWN)
        handle_keydown(e.key.key, e.key.mod, win, state_file, auto_file, asset, ncores, &speed,
                       &turbo, &show_fps, &paused);
      else if (e.type == SDL_EVENT_KEY_UP) {
        if (e.key.key == cfg.turbo_key)
          turbo = false;
        else
          set_button(e.key.key, false);
      }
    }
    joypad_refresh_all(); // raise INT_JOYPAD if a button was just pressed (each core)

    // Emulate `eff` frames per presented frame (fast-forward), unless paused.
    int eff = turbo ? cfg.turbo_speed : speed;
    if (!paused)
      for (int s = 0; s < eff; s++) {
        emulate_frame(opt.mooneye);
        fps_accum++;
      }

    Uint64 now = SDL_GetTicks();
    if (now - fps_clock >= 500) { // refresh the FPS reading twice a second
      fps_value = (int)(fps_accum * 1000 / (now - fps_clock));
      fps_accum = 0;
      fps_clock = now;
    }
    // Paused: snapshot each core's frozen frame, draw the dim+PAUSE overlay on the
    // copy, then restore after presenting (below) so resuming is seamless.
    if (paused) {
      for (int i = 0; i < ncores; i++) {
        memcpy(pause_fb[i], gb_cores[i].ppu.framebuffer, sizeof pause_fb[i]);
        gb = &gb_cores[i];
        pause_overlay();
      }
      gb = &gb_cores[0];
    }
    if (show_fps) {
      char b[8];
      snprintf(b, sizeof b, "%d", fps_value);
      overlay_text(2, 2, b);
    }
    if (eff > 1 && !paused) {
      char b[8];
      snprintf(b, sizeof b, "x%d", eff);
      overlay_text(GB_WIDTH - (int)strlen(b) * 4 - 1, 2, b);
    }
    if (muted) overlay_text(2, GB_HEIGHT - 6, "MUTE"); // bottom-left

    render(win, ren, tex, tex_w);
    if (paused) // undo the in-place overlay so the live frame is intact on resume
      for (int i = 0; i < ncores; i++)
        memcpy(gb_cores[i].ppu.framebuffer, pause_fb[i], sizeof pause_fb[i]);

    frames++;
    if (opt.blargg) {
      uint8_t status = 0;
      char    text[256];
      // Wait until the ROM has signalled "running" (0x80) at least once, so a
      // stale battery-RAM result from a previous run isn't mistaken for this one.
      if (gb->cart.eram_size >= 0x2000 && gb->cart.eram[0] == 0x80) blargg_running = true;
      if (blargg_running && blargg_result(&status, text, sizeof text)) {
        printf("%s\n%s (status %u)\n", text, status == 0 ? "Passed" : "Failed", status);
        gb->running = false;
        continue;
      }
      if (opt.max_frames && frames >= opt.max_frames) {
        printf("%stimed out%s after %ld frames (still running)\n", col(C_YEL), col(C_RST), frames);
        gb->running = false;
        continue;
      }
    }
    if (opt.shot && frames >= opt.max_frames) {
      save_screenshot(opt.shot);
      printf("%swrote%s %s %safter %ld frames%s\n", col(C_GRN), col(C_RST), opt.shot, col(C_DIM),
             frames, col(C_RST));
      gb->running = false;
      continue;
    }

    Uint64 elapsed = SDL_GetTicks() - start;
    if (!opt.shot && !opt.blargg && !opt.mooneye && elapsed < frame_ms)
      SDL_Delay((Uint32)(frame_ms - elapsed));
  }

  for (int i = 0; i < ncores; i++) {
    gb = &gb_cores[i];
    if (!opt.shot && !opt.blargg && !opt.mooneye)
      autosave(auto_file[i]); // capture state on quit (not headless test runs)
    // Headless test runs must not persist the ROM's result RAM: a stale .sav would
    // be read back as a (wrong) result on the next run before the test even starts.
    if (gb->cart.has_battery && !opt.shot && !opt.blargg && !opt.mooneye) cart_save_sram();
    cart_free();
  }
  gb = &gb_cores[0];
  SDL_DestroyTexture(tex);
  SDL_DestroyRenderer(ren);
  SDL_DestroyWindow(win);
  SDL_Quit();
  return 0;
}

// ppu.c — picture processing unit, modeled as a dot-driven pixel FIFO.
//
// Each visible line cycles mode 2 (OAM scan, dots 0-79) -> 3 (pixel transfer) ->
// 0 (HBlank); lines 144-153 are mode 1 (VBlank). Mode 3 runs a background/window
// fetcher that fills an 8-pixel FIFO, mixes sprites fetched on demand, and shifts
// one pixel per dot to the framebuffer. The fetcher stalls for the SCX fine-scroll
// discard, the window restart, and each sprite, so mode-3 length varies per line
// (172-dot minimum plus those penalties) — what the Mooneye PPU timing tests measure.
// LY/LYC drive the coincidence flag; the STAT interrupt fires only on a rising edge
// of the combined STAT condition.
#include "gb.h"
#include <stdlib.h>
#include <string.h>

// Classic DMG green palette, 0xAARRGGBB. Index 0 = lightest, 3 = darkest.
// Non-static: shared with the printer (declared in gb.h) so prints match.
const uint32_t DMG_PALETTE[4] = {0xFFE0F8D0, 0xFF88C070, 0xFF346856, 0xFF081820};

// CGB VRAM read: bank 0 lives in gb->memory, bank 1 in gb->vram1 — this must agree
// with the MMU's banking. On DMG (bank always 0) it is just gb->memory[addr].
static inline uint8_t vram_bank(int bank, uint16_t addr) {
  return (gb_is_cgb() && bank) ? gb->vram1[addr - 0x8000] : gb->memory[addr];
}

// CGB 15-bit BGR555 -> 0xAARRGGBB. Raw 5->8 bit scale; an accurate LCD colour
// correction curve is a later option (M12.2 keeps cgb-acid2's expected raw colours).
static inline uint32_t cgb_rgb(uint16_t c) {
  uint32_t r = c & 0x1F, g = (c >> 5) & 0x1F, b = (c >> 10) & 0x1F;
  r = (r << 3) | (r >> 2);
  g = (g << 3) | (g >> 2);
  b = (b << 3) | (b >> 2);
  return 0xFF000000u | (r << 16) | (g << 8) | b;
}

// The mode bits read back from STAT lag the internal mode (which drives IRQs) by
// a few dots on real hardware. Mooneye's intr_2_mode0/mode3 read-timing tests pin
// the threshold to a dot-5..8 window; intr_2_mode0_timing_sprites further needs the
// low end, where a sprite line's mode-0 edge is observed one M-cycle earlier.
#define STAT_MODE_LAG 5

// The OAM/VRAM bus lock is slightly asymmetric relative to the STAT mode bits: it
// asserts one dot before the mode read updates and releases at the mode-read dot.
// Modelled as a union over a [LO, HI] lag window, so the lock turns on at the earlier
// edge and off at the later one (Mooneye lcdon_timing test_oam_access/test_vram_access
// pin both edges of the first line; intr_2_oam_ok_timing pins the release).
#define BLOCK_LAG_LO 4
#define BLOCK_LAG_HI STAT_MODE_LAG // 5

// OAM is bus-locked while the PPU is scanning (mode 2) or drawing (mode 3): CPU
// reads return 0xFF.
bool ppu_oam_blocked(void) {
  if (!gb->ppu.lcd_on) return false;
  unsigned pos = gb->ppu.mode_hist_pos;
  uint8_t  a = gb->ppu.mode_hist[(pos - 1 - BLOCK_LAG_LO) & 15];
  uint8_t  b = gb->ppu.mode_hist[(pos - 1 - BLOCK_LAG_HI) & 15];
  return a == 2 || a == 3 || b == 2 || b == 3;
}

// VRAM is bus-locked to the CPU only while drawing (mode 3); reads return 0xFF and
// writes are dropped. Same asymmetric lock window as OAM.
bool ppu_vram_blocked(void) {
  if (!gb->ppu.lcd_on) return false;
  unsigned pos = gb->ppu.mode_hist_pos;
  uint8_t  a = gb->ppu.mode_hist[(pos - 1 - BLOCK_LAG_LO) & 15];
  uint8_t  b = gb->ppu.mode_hist[(pos - 1 - BLOCK_LAG_HI) & 15];
  return a == 3 || b == 3;
}

// Write-side block. A dropped write is gated by the mode at the later edge of the
// lock window (lag HI), one dot tighter than the read lock's [LO,HI] union — the
// lcdon_write_timing engine pins the write edges a dot inside the read edges.
// Exception ("blip"): OAM accepts a single write on the LAST mode-2 dot, i.e. the
// 2->3 transition (lagged mode is 2 with mode 3 one dot more recent). That lone
// accepted write at the boundary, flanked by blocked samples, is exactly what the
// OAM_write subtest expects; VRAM has no such blip (clean mode-3-only windows).
#define BLOCK_WLAG BLOCK_LAG_HI // 5
bool ppu_oam_write_blocked(void) {
  if (!gb->ppu.lcd_on) return false;
  unsigned pos = gb->ppu.mode_hist_pos;
  uint8_t  m = gb->ppu.mode_hist[(pos - 1 - BLOCK_WLAG) & 15];
  uint8_t  next = gb->ppu.mode_hist[(pos - BLOCK_WLAG) & 15]; // one dot more recent
  if (m == 2 && next == 3) return false;                      // blip: 2->3 boundary
  return m == 2 || m == 3;
}
bool ppu_vram_write_blocked(void) {
  if (!gb->ppu.lcd_on) return false;
  unsigned pos = gb->ppu.mode_hist_pos;
  return gb->ppu.mode_hist[(pos - 1 - BLOCK_WLAG) & 15] == 3;
}

#define DOTS_PER_LINE     456
#define MODE2_DOTS        80 // OAM scan: dots 0-79
#define VBLANK_LINE       144
#define FRAME_LINES       154
#define MODE3_WARMUP      12 // dots from mode-3 start to the first shifted pixel (172 min)
// Output-stage register lag: the mode/STAT machine and the fetcher run at hardware dot
// timing (Mooneye-pinned), but our pixel commit (FIFO pop) lands ~8 dots before the CPU
// write that hardware would still capture — so mid-mode-3 writes to the OUTPUT-stage
// registers (BGP/OBP/CGB palettes) read at compose appeared ~8 px too far right (measured
// exactly +8 on m3_bgp_change). Holding the compose this many dots fixes the phase without
// touching geometry or the mode machine. Override with GB_OUT to sweep.
#define OUTPUT_DELAY      8
// LCDC bit 0 (BG/master enable) is the exception: its mid-mode-3 write lands 2 dots earlier
// than BGP, so it composes at delay 6 — a sharp joint minimum of m3_lcdc_bg_en_change and
// _change2 (988+360 -> 130+146). GB_BGEN overrides for sweeps.
#define BGEN_DELAY        6
// OBJ-enable (LCDC bit 1) compose-gate delay, counted back from the compose dot — same form
// as BGEN_DELAY. Pinned to 2 by m3_lcdc_obj_en_change/_variant (a sharp V-min: -1/0/1/2/3 =
// 196/116/58/0/40). Note it equals OUTPUT_DELAY - BGEN_DELAY: bit 1's mid-mode-3 write lands
// 2 dots before BGP, exactly like bit 0. GB_OBJEN overrides (negative disables the gate).
#define OBJEN_DELAY       2
// v2 only: warm-up (do-nothing) dots before the pixel loop. This sets the absolute
// phase of the whole pipeline; with the 8-px junk prefill it also fixes mode-3 length.
// An (S, K) sweep against the mealybug oracle found K=12 best across the BG tests
// (e.g. m3_bgp_change 5308->21, m3_scx_high ~19) — but no single K is globally optimal
// because BGP is sampled at POP while SCX/SCY/tile# are sampled at the fetch stage S,
// so render and fetch want different relative phases. Override with GB_K to recalibrate.
#define MODE3_V2_PROLOGUE 12

// The very first line after the LCD is switched on is short: real hardware spends
// less time before mode 3 starts. FL_SHORT trims the whole line by two M-cycles
// (8 dots, a whole-M-cycle shift the intr_2_* cluster tolerates); FL_MODE2_SHORT
// trims the mode-2 window by 6 dots so mode 3 is already readable by dot 80.
// Mooneye lcdon_timing pins both.
#define FL_SHORT       8
#define FL_MODE2_SHORT 6

// The readable LYC=LY coincidence bit is sampled from a LAGGED LY (COINC_LAG dots
// behind the IRQ-driving value) and reads 0 for a COINC_FZ-dot window right after
// that lagged LY steps — over the line boundary the comparator matches neither the
// old nor the new line. So a reader sees the old line, then 0, then the new line.
#define COINC_LAG 1
#define COINC_FZ  4

// --- mode 2: OAM scan -----------------------------------------------------

// Select up to 10 sprites covering this line, kept in OAM order (lower index =
// higher priority on a tie).
static void oam_scan(uint8_t lcdc, int ly) {
  int height = (lcdc & 0x04) ? 16 : 8;
  gb->ppu.scan_count = 0;
  for (int i = 0; i < 40 && gb->ppu.scan_count < 10; i++) {
    uint8_t oy = gb->memory[0xFE00 + i * 4];
    int     top = oy - 16;
    if (ly >= top && ly < top + height) {
      int n = gb->ppu.scan_count++;
      gb->ppu.scan[n].y = oy;
      gb->ppu.scan[n].x = gb->memory[0xFE00 + i * 4 + 1];
      gb->ppu.scan[n].tile = gb->memory[0xFE00 + i * 4 + 2];
      gb->ppu.scan[n].attr = gb->memory[0xFE00 + i * 4 + 3];
    }
  }
}

// --- mode 3: fetcher + FIFOs ----------------------------------------------

// Window tile-number sample sub-cycle: the dot within the 6-dot fetch at which the window
// samples its map-select (LCDC bit 6) + tile index. Pinned to 4 (vs the BG step's 5) by
// sweeping the m3_lcdc_win_map_change/_change2 staircase — 4 is their joint minimum. The
// residual is the sub-tile first-window-tile glitch our 6-dot fetcher can't model. GB_WTN
// overrides for sweeps.
static int win_tn_step(void) {
  static int s = -1;
  if (s < 0) {
    const char *e = getenv("GB_WTN");
    s = e ? atoi(e) : 4;
  }
  return s;
}

// When false (default), the SCX&7 fine-scroll drop count is latched at the first shift
// dot (the render-prologue phase) rather than at mode-3 start, which fixes
// m3_scx_low_3_bits (an SCX&7 write right at the line boundary). GB_SCXEARLY=1
// restores the legacy at-mode-3-start read for A/B comparison.
static bool scx_discard_early(void) {
  static int v = -1;
  if (v < 0) v = getenv("GB_SCXEARLY") ? 1 : 0;
  return v;
}

// 1-dot tile_sel-glitch window: armed by an LCDC bit-4 1->0 write (mmu.c), held active for
// the pulse dots after the commit. The glitch-gated fetcher reads it at the HIGH data read.
static bool s_tile_sel_glitch;
void        ppu_set_tile_sel_glitch(bool v) { s_tile_sel_glitch = v; }

// tile_sel-glitch model toggle (GB_GLITCH, default off): splits v1's data fetch into a
// LOWER/HIGH pair so the bit-4 1->0 mid-fetch glitch can be modelled (m3_lcdc_tile_sel_*).
static int glitch_on(void) {
  static int v = -1;
  if (v < 0) {
    const char *e = getenv("GB_GLITCH");
    v = e ? atoi(e) : 0;
  }
  return v;
}

// Advance the background/window fetcher one dot. The fetch takes 6 dots; then it
// pushes 8 pixels into the FIFO, but only once the FIFO has drained (the shifter
// and fetcher thus stay in lockstep at 8 dots/tile after the warm-up).
static void bg_fetch_tick(uint8_t lcdc, uint8_t ly) {
  // The fetch is split as on hardware: the tile NUMBER (BG-map read, addressed by
  // SCX/SCY and the map-select bits) is latched at the tile-number fetch stage, while
  // the tile-DATA select (LCDC bit 4) is sampled later when the data is fetched. So a
  // mid-line scroll/map write takes effect at the next tile boundary, but a mid-line
  // tile-data-select write takes effect a few dots later — matching the mealybug m3
  // timing tests. (VRAM itself is CPU-locked during mode 3, so the data BYTES can be
  // read at the push without error; only bit 4's sample time is observable.)
  enum {
    TN_STEP = 5
  }; // BG tile-number sample sub-cycle (pinned by the mealybug m3_scx/scy/map tests)
  // LCDC bit 5 (window-enable) is sampled live at the BG step so the revert-to-BG decision
  // lands at a deterministic tile boundary, independent of the window's own sample dot. fetch_x
  // keeps counting one step per tile through the window run (window tiles use window_tile_x),
  // so it still names the right BG column on resume — no recompute.
  if (gb->ppu.fetch_step == TN_STEP && gb->ppu.win_active && !(lcdc & 0x20))
    gb->ppu.win_active = false;
  // The window samples its tile number (incl. the live map-select bit 6) at win_tn_step();
  // the BG samples at TN_STEP. They only differ when bit 6 changes mid-line (win_map_change).
  if (gb->ppu.fetch_step == (gb->ppu.win_active ? win_tn_step() : TN_STEP)) {
    bool     win = gb->ppu.win_active;
    uint16_t map = win ? ((lcdc & 0x40) ? 0x9C00 : 0x9800) : ((lcdc & 0x08) ? 0x9C00 : 0x9800);
    int      py, col;
    if (win) {
      py = gb->ppu.window_line;
      col = gb->ppu.window_tile_x & 31;
    } else {
      uint8_t scx = gb->memory[ADDR_SCX], scy = gb->memory[ADDR_SCY];
      py = (ly + scy) & 0xFF;
      col = ((scx / 8) + gb->ppu.fetch_x) & 31;
    }
    uint16_t mapaddr = map + ((py / 8) & 31) * 32 + col;
    gb->ppu.fetch_idx = gb->memory[mapaddr];
    // CGB: the tile's attribute byte sits at the same map address in VRAM bank 1.
    gb->ppu.fetch_attr = gb_is_cgb() ? gb->vram1[mapaddr - 0x8000] : 0;
    gb->ppu.fetch_py = py;
  }

  uint8_t idx = gb->ppu.fetch_idx, attr = gb->ppu.fetch_attr;
  int     py = gb->ppu.fetch_py;
  int     prow = (attr & 0x40) ? (7 - (py & 7)) : (py & 7); // CGB Y-flip
  int     tbank = (attr >> 3) & 1;                          // CGB tile-data VRAM bank

  // tile_sel glitch (GB_GLITCH, default off): split the data fetch into LOWER (step 6) and
  // HIGH (step 7) so bit 4 (TILE_SEL) is sampled at each — the 1-dot window v1's one-shot
  // push can't resolve. last_tileset is bit 4 at LOWER; if it was set but bit 4 is 0 by HIGH
  // (a mid-fetch 1->0 write) the tile INDEX is driven as the HIGH data byte (a non-CGB-D
  // hardware quirk), unless the index has bit 7 set. Non-glitch lines read
  // the same bytes at both steps, so output is identical and the gate is unaffected.
  static uint8_t s_lo_byte, s_lo_tilesel;
  if (glitch_on()) {
    if (gb->ppu.fetch_step < 6) {
      gb->ppu.fetch_step++;
      return;
    }
    if (gb->ppu.fetch_step == 6) { // LOWER: sample bit 4, read the low byte
      s_lo_tilesel = (lcdc & 0x10) != 0;
      uint16_t t = s_lo_tilesel ? 0x8000 + idx * 16 : (uint16_t)(0x9000 + (int8_t)idx * 16);
      s_lo_byte = vram_bank(tbank, (uint16_t)(t + prow * 2));
      gb->ppu.fetch_step = 7;
      return;
    }
    if (gb->ppu.bg_len != 0) return; // HIGH+push: hold until the FIFO drains
    uint16_t t = (lcdc & 0x10) ? 0x8000 + idx * 16 : (uint16_t)(0x9000 + (int8_t)idx * 16);
    uint8_t  lo = s_lo_byte;
    // Glitch the HIGH byte to the tile index when bit 4 was set at LOWER (s_lo_tilesel) AND
    // the LCDC 1->0 write's glitch pulse is live on THIS dot (s_tile_sel_glitch) — the dot-
    // exact window, vs the old whole-line bit-4 compare that over-fired.
    uint8_t  hi = (s_lo_tilesel && s_tile_sel_glitch && !(idx & 0x80))
                      ? idx
                      : vram_bank(tbank, (uint16_t)(t + prow * 2 + 1));
    for (int i = 0; i < 8; i++) {
      int bit = (attr & 0x20) ? i : 7 - i;
      gb->ppu.bg_fifo[i] = (uint8_t)((((hi >> bit) & 1) << 1) | ((lo >> bit) & 1));
      gb->ppu.bg_attr[i] = attr;
    }
    gb->ppu.bg_len = 8;
    gb->ppu.fetch_x++;
    if (gb->ppu.win_active) gb->ppu.window_tile_x++;
    gb->ppu.fetch_step = 0;
    return;
  }

  if (gb->ppu.fetch_step < 6) {
    gb->ppu.fetch_step++;
    return;
  }
  if (gb->ppu.bg_len != 0) return; // FIFO still draining: hold the push

  bool     unsigned_tiles = lcdc & 0x10; // tile-data select, sampled at push
  uint16_t tile = unsigned_tiles ? 0x8000 + idx * 16 : (uint16_t)(0x9000 + (int8_t)idx * 16);
  uint8_t  lo = vram_bank(tbank, (uint16_t)(tile + prow * 2));
  uint8_t  hi = vram_bank(tbank, (uint16_t)(tile + prow * 2 + 1));
  for (int i = 0; i < 8; i++) {
    int bit = (attr & 0x20) ? i : 7 - i; // CGB X-flip
    gb->ppu.bg_fifo[i] = (uint8_t)((((hi >> bit) & 1) << 1) | ((lo >> bit) & 1));
    gb->ppu.bg_attr[i] = attr;
  }
  gb->ppu.bg_len = 8;
  gb->ppu.fetch_x++;                               // BG column advances every tile...
  if (gb->ppu.win_active) gb->ppu.window_tile_x++; // ...the window keeps its own column too
  gb->ppu.fetch_step = 0;
}

// Merge the sprite currently being fetched into the sprite FIFO, aligned to the
// FIFO front. A FIFO slot keeps the first (highest-priority) opaque pixel written.
static void merge_sprite(uint8_t lcdc, uint8_t ly) {
  int     i = gb->ppu.obj_idx;
  int     height = (lcdc & 0x04) ? 16 : 8;
  uint8_t attr = gb->ppu.scan[i].attr;
  // Mask the row to the (live) sprite height BEFORE the Y-flip XOR, so a mid-line OBJ_SIZE
  // toggle that makes the fetch height (8) disagree with the scan height (16) still yields an
  // in-range tile row (it wraps), not a negative/oob one (m3_lcdc_obj_size_change).
  // mask = 0xF for 8x16, 7 for 8x8.
  int     mask = height - 1;
  int     row = (ly - (gb->ppu.scan[i].y - 16)) & mask;
  if (attr & 0x40) row ^= mask; // Y flip
  uint8_t  tile = height == 16 ? (gb->ppu.scan[i].tile & 0xFE) : gb->ppu.scan[i].tile;
  uint16_t addr = (uint16_t)(0x8000 + tile * 16 + row * 2); // sprite tile (low VRAM)
  // The CGB sprite VRAM-bank (attr bit 3) and 8-palette select (bits 0-2) only apply
  // in true color mode; in DMG and DMG-compat the sprite uses bank 0 and OBP0/OBP1.
  bool     cgbc = gb->cgb_mode; // cgb_mode already implies gb_is_cgb()
  int      sbank = cgbc ? ((attr >> 3) & 1) : 0;
  uint8_t  lo = vram_bank(sbank, addr), hi = vram_bank(sbank, (uint16_t)(addr + 1));
  uint8_t  pal = cgbc ? (attr & 0x07) : ((attr & 0x10) ? 1 : 0);
  uint8_t  pri = (attr & 0x80) ? 1 : 0;
  for (int c = 0; c < 8; c++) {
    int     bit = (attr & 0x20) ? c : 7 - c; // X flip
    uint8_t color = (uint8_t)((((hi >> bit) & 1) << 1) | ((lo >> bit) & 1));
    int     slot = (int)gb->ppu.scan[i].x - 8 + c - gb->ppu.lx;
    if (slot < 0 || slot >= 8 || color == 0) continue;
    // OBJ-to-OBJ priority. An empty slot is always filled; a slot already owned by
    // another sprite is overwritten only if this one outranks the owner:
    //   - CGB with OPRI=1 (boot default): lower OAM index wins. scan[] is in OAM
    //     order, so the scan index i is the OAM rank — lower i wins.
    //   - DMG (and CGB OPRI=0): smaller X wins, ties broken by lower OAM index.
    // On DMG this keeps the old "first writer wins": sprites fetch in X-then-OAM
    // order, so the slot owner already outranks any later sprite (never overwritten).
    uint8_t owner = gb->ppu.obj_src[slot];
    if (owner != 0xFF) {
      bool win;
      if (gb_is_cgb() && gb->ppu.opri)
        win = i < owner;
      else {
        int nx = gb->ppu.scan[i].x, ox = gb->ppu.scan[owner].x;
        win = nx < ox || (nx == ox && i < owner);
      }
      if (!win) continue;
    }
    gb->ppu.obj_col[slot] = color;
    gb->ppu.obj_pal[slot] = pal;
    gb->ppu.obj_pri[slot] = pri;
    gb->ppu.obj_src[slot] = (uint8_t)i;
  }
}

static void start_mode3(uint8_t lcdc, uint8_t ly) {
  gb->ppu.mode = 3;
  oam_scan(lcdc, ly);
  gb->ppu.lx = 0;
  gb->ppu.warmup = MODE3_WARMUP;
  gb->ppu.fetch_step = 0;
  gb->ppu.fetch_x = 0;
  gb->ppu.bg_len = 0;
  gb->ppu.cq_head = gb->ppu.cq_count = 0; // compose-delay queue empty at line start
  // Fine-scroll (SCX&7) discard count. Default: defer the read to the first shift dot
  // (sentinel -1, resolved in ppu_mode3_dot, per scx_discard_early) so a write landing in
  // the mode-2->3 region is still seen — matters only when SCX&7 changes right at line
  // start (m3_scx_low_3_bits). The drop COUNT is unchanged, so mode-3 length / Mooneye are
  // untouched. GB_SCXEARLY restores the legacy at-mode-3-start read.
  gb->ppu.discard = scx_discard_early() ? (gb->memory[ADDR_SCX] & 7) : -1;
  gb->ppu.win_active = false;
  gb->ppu.win_triggered = false;
  gb->ppu.window_tile_x = 0;
  gb->ppu.obj_fetch = 0;
  gb->ppu.obj_done = 0;
  gb->ppu.last_obj_x = -1;
  memset(gb->ppu.obj_col, 0, sizeof gb->ppu.obj_col);
  memset(gb->ppu.obj_pal, 0, sizeof gb->ppu.obj_pal);
  memset(gb->ppu.obj_pri, 0, sizeof gb->ppu.obj_pri);
  memset(gb->ppu.obj_src, 0xFF, sizeof gb->ppu.obj_src);
}

// Final pixel colour on monochrome (DMG/MGB/SGB) hardware: mix one BG and one OBJ
// pixel through BGP/OBP into the classic 4-shade DMG palette. LCDC bit 0 clear
// blanks the BG/window to colour 0 (white); an object shows over a non-zero BG only
// when its priority bit is clear.
static inline uint32_t compose_dmg(uint8_t lcdc, uint8_t bg, uint8_t obj, uint8_t obj_pal,
                                   uint8_t obj_pri) {
  uint32_t color;
  bool     bg_on = lcdc & 0x01;
  uint8_t  bg_id = bg_on ? bg : 0;
  if (obj != 0 && !(obj_pri && bg_id != 0)) {
    uint8_t pal = gb->memory[obj_pal ? ADDR_OBP1 : ADDR_OBP0];
    color = DMG_PALETTE[(pal >> (obj * 2)) & 3];
  } else if (!bg_on) {
    color = DMG_PALETTE[0];
  } else {
    uint8_t bgp = gb->memory[ADDR_BGP];
    color = DMG_PALETTE[(bgp >> (bg_id * 2)) & 3];
  }
  return color;
}

// Final pixel colour for a DMG game on CGB hardware (DMG-compat): the BG attribute
// is always 0, so route the DMG BGP/OBP *shade* through the compatibility palettes
// (BG palette 0, OBJ palettes 0/1 loaded at boot) — the game draws in colour via the
// CGB path.
static inline uint32_t compose_cgb_compat(uint8_t lcdc, uint8_t bg, uint8_t obj, uint8_t obj_pal,
                                          uint8_t obj_pri) {
  uint32_t color;
  bool     bg_on = lcdc & 0x01;
  uint8_t  bg_id = bg_on ? bg : 0;
  if (obj != 0 && !(obj_pri && bg_id != 0)) {
    uint8_t        op = gb->memory[obj_pal ? ADDR_OBP1 : ADDR_OBP0];
    uint8_t        sh = (op >> (obj * 2)) & 3;
    const uint8_t *p = &gb->ppu.obj_pal_ram[(obj_pal ? 1 : 0) * 8 + sh * 2];
    color = cgb_rgb((uint16_t)(p[0] | (p[1] << 8)));
  } else {
    uint8_t        bgp = gb->memory[ADDR_BGP];
    uint8_t        sh = (bgp >> (bg_id * 2)) & 3;
    const uint8_t *p = &gb->ppu.bg_pal[sh * 2];
    color = cgb_rgb((uint16_t)(p[0] | (p[1] << 8)));
  }
  return color;
}

// Final pixel colour in full CGB colour. LCDC bit 0 is a BG/OBJ master-priority
// enable (not a BG-disable): an object shows unless the master bit is set AND either
// the BG tile attr (bit 7) or the OBJ attr requests "behind" AND the BG pixel is
// non-zero. Colours come from the 8 BG / 8 OBJ palettes (4 colours x BGR555).
static inline uint32_t compose_cgb_color(uint8_t lcdc, uint8_t bg, uint8_t bg_at, uint8_t obj,
                                         uint8_t obj_pal, uint8_t obj_pri) {
  uint32_t color;
  bool     master = lcdc & 0x01;
  bool     behind = (bg_at & 0x80) || obj_pri;
  if (obj != 0 && !(master && behind && bg != 0)) {
    const uint8_t *p = &gb->ppu.obj_pal_ram[(obj_pal & 7) * 8 + obj * 2];
    color = cgb_rgb((uint16_t)(p[0] | (p[1] << 8)));
  } else {
    const uint8_t *p = &gb->ppu.bg_pal[(bg_at & 7) * 8 + bg * 2];
    color = cgb_rgb((uint16_t)(p[0] | (p[1] << 8)));
  }
  return color;
}

// Output-stage compose lag in dots (default OUTPUT_DELAY; GB_OUT overrides, for sweeps).
static int output_delay(void) {
  static int d = -1;
  if (d < 0) {
    const char *e = getenv("GB_OUT");
    d = e ? atoi(e) : OUTPUT_DELAY;
  }
  return d;
}

// Compose lag for LCDC bit 0 (BG/master enable) specifically. The mid-mode-3 bit-0 write
// lands one dot earlier than BGP/palettes, so it composes at delay 7 vs their 8. Defaults
// to OUTPUT_DELAY (no split); GB_BGEN overrides for sweeps. Pinned by m3_lcdc_bg_en_change.
static int bgen_delay(void) {
  static int d = -1;
  if (d < 0) {
    const char *e = getenv("GB_BGEN");
    d = e ? atoi(e) : BGEN_DELAY;
  }
  return d;
}

// Queue one shifted-out pixel's raw operands for delayed compose. lx is fixed here
// (geometry); the BGP/OBP/LCDC-bit0/palette lookup happens later in compose_drain.
static void emit_pixel(int lx, uint8_t bg, uint8_t bg_at, uint8_t obj, uint8_t obj_pal,
                       uint8_t obj_pri) {
  int t = (gb->ppu.cq_head + gb->ppu.cq_count) & 15;
  // ttl is output_delay()+1: it is also decremented on this same emit dot (compose_drain
  // runs after the fetcher each tick), so +1 makes the pixel commit exactly output_delay()
  // dots later — matching the old queue-depth delay in the no-stall case.
  gb->ppu.cq[t] = (typeof(gb->ppu.cq[0])){.lx = lx,
                                          .ttl = output_delay() + 1,
                                          .bg = bg,
                                          .bg_at = bg_at,
                                          .obj = obj,
                                          .obj_pal = obj_pal,
                                          .obj_pri = obj_pri};
  gb->ppu.cq_count++;
}

// Commit (compose + write) at most one queued pixel per dot, once it has waited
// output_delay() dots — i.e. while the queue is over-full during mode 3, or draining
// the tail afterwards. Reads the OUTPUT-stage registers *now*, so a mid-mode-3 write to
// them lands on the right column. Called every dot; a no-op when GB_OUT/OUTPUT_DELAY=0.
static void compose_drain(uint8_t ly) {
  // Keep a short history of recent LCDC so the enable bits can each be composed at their own
  // delay (bit 0 / BG-enable and bit 1 / OBJ-enable both a couple dots earlier than BGP). 16
  // deep so every delay is read without aliasing. Updated every dot, before the early-out.
  static uint8_t  lcdc_hist[16];
  static unsigned lh_pos;
  uint8_t         lcdc_now = gb->memory[ADDR_LCDC];
  lcdc_hist[lh_pos & 15] = lcdc_now;
  lh_pos++;

  // Age every in-flight pixel one dot. The delay is counted in DOTS, not queue depth, so a
  // sprite-fetch stall (which freezes pixel output) does not stretch the compose phase of the
  // pixels already queued — each commits exactly output_delay() dots after it was emitted,
  // which keeps the BGP/OBP phase correct on sprite lines (m3_bgp_change_sprites).
  for (int n = 0; n < gb->ppu.cq_count; n++) gb->ppu.cq[(gb->ppu.cq_head + n) & 15].ttl--;

  // The hardware reads LCDC bit 1 (OBJ_EN) when it pops/draws the pixel, not when the sprite
  // is fetched. We DRAW the object via obj_col (decided at the fetch stall), so to honour a
  // mid-mode-3 OBJ_EN toggle we re-gate the OBJ pixel at compose: drop it when bit 1 was clear
  // OBJEN_DELAY dots back (which reproduces the left-edge sprite staircase pixel-for-pixel).
  // A constant-OBJ_EN line reads the same bit at any delay, so this is a no-op except on a
  // mid-line toggle (only the test ROMs do that) — games and every other test are
  // byte-identical. GB_OBJEN overrides; <0 disables the gate.
  static int s_objen = -2;
  if (s_objen == -2) {
    const char *e = getenv("GB_OBJEN");
    s_objen = e ? atoi(e) : OBJEN_DELAY;
  }

  int back = output_delay() - bgen_delay(); // read bit 0 this many dots older than the rest
  while (gb->ppu.cq_count > 0 && gb->ppu.cq[gb->ppu.cq_head].ttl <= 0) {
    int     h = gb->ppu.cq_head;
    uint8_t lcdc = lcdc_now;
    if (back > 0)
      lcdc = (uint8_t)((lcdc & ~1u) | (lcdc_hist[(lh_pos - 1 - (unsigned)back) & 15] & 1u));
    uint8_t bg = gb->ppu.cq[h].bg, bg_at = gb->ppu.cq[h].bg_at, obj = gb->ppu.cq[h].obj;
    if (s_objen >= 0 && !(lcdc_hist[(lh_pos - 1 - (unsigned)s_objen) & 15] & 0x02)) obj = 0;
    uint8_t  obj_pal = gb->ppu.cq[h].obj_pal, obj_pri = gb->ppu.cq[h].obj_pri;
    uint32_t color;
    switch (gb->render_mode) {
      case RENDER_CGB_COLOR:
        color = compose_cgb_color(lcdc, bg, bg_at, obj, obj_pal, obj_pri);
        break;
      case RENDER_CGB_COMPAT: color = compose_cgb_compat(lcdc, bg, obj, obj_pal, obj_pri); break;
      default: color = compose_dmg(lcdc, bg, obj, obj_pal, obj_pri); break;
    }
    gb->ppu.framebuffer[ly][gb->ppu.cq[h].lx] = color;
    gb->ppu.cq_head = (h + 1) & 15;
    gb->ppu.cq_count--;
  }
}

// One dot of mode 3: run a sprite fetch, the background fetcher, the window
// trigger, or shift one pixel out. Sets mode 0 once all 160 pixels are emitted.
static void ppu_mode3_dot(uint8_t lcdc, uint8_t ly) {
  // A sprite fetch in progress stalls everything for its duration.
  if (gb->ppu.obj_fetch > 0) {
    if (--gb->ppu.obj_fetch == 0) merge_sprite(lcdc, ly);
    return;
  }

  bg_fetch_tick(lcdc, ly);

  if (gb->ppu.warmup > 0) { // fill the FIFO before the first pixel shifts out
    gb->ppu.warmup--;
    return;
  }

  // Window trigger: when output reaches WX-7, restart the fetcher in window mode.
  if (!gb->ppu.win_active && (lcdc & 0x20) && ly >= gb->memory[ADDR_WY]) {
    uint8_t wx = gb->memory[ADDR_WX];
    int     trig = wx >= 7 ? wx - 7 : 0;
    if (gb->ppu.lx == trig && wx <= 166) {
      gb->ppu.win_active = true;
      gb->ppu.win_triggered = true;
      gb->ppu.window_line++;     // window line counter advances on activation
      gb->ppu.window_tile_x = 0; // window restarts its own column; fetch_x stays the BG column
      gb->ppu.bg_len = 0;
      gb->ppu.fetch_step = 0;
      gb->ppu.discard = 0;
      return;
    }
  }

  if (gb->ppu.bg_len == 0) return; // nothing to shift yet

  // Latch the fine-scroll (SCX&7) drop count on the first dot a pixel is ready to shift
  // (the render-prologue phase), not at mode-3 start — SCX is sampled here, so a
  // write landing just before this dot is still seen (m3_scx_low_3_bits). For a constant-
  // SCX line this is the same value, so geometry/length are unchanged.
  if (gb->ppu.discard < 0) gb->ppu.discard = gb->memory[ADDR_SCX] & 7;

  // Start a sprite fetch when output reaches a not-yet-fetched sprite. Checked
  // only once a background pixel is ready (bg_len > 0) and just before the shift,
  // so the stall lands on this exact column — otherwise the sprite would fetch a
  // dot late and lose its leftmost pixel.
  if (lcdc & 0x02) {
    for (int i = 0; i < gb->ppu.scan_count; i++) {
      if (!(gb->ppu.obj_done & (1u << i)) && (int)gb->ppu.scan[i].x - 8 <= gb->ppu.lx) {
        gb->ppu.obj_done |= 1u << i;
        gb->ppu.obj_idx = i;
        // Each sprite stalls mode 3 for a 6-dot fetch. The first sprite at a given X
        // position also waits for the BG fetch in progress to finish — up to 5 extra
        // dots set by the fine alignment (x+SCX)&7 — while further sprites stacked on
        // that same X skip the wait (Mooneye intr_2_mode0_timing_sprites). The trigger
        // dot itself is one of the stall dots, so obj_fetch holds the penalty minus 1.
        int x = gb->ppu.scan[i].x;
        int extra = 0;
        if (x != gb->ppu.last_obj_x) {
          int off = (x + (gb->memory[ADDR_SCX] & 7)) & 7;
          extra = 5 - (off < 5 ? off : 5);
        }
        gb->ppu.last_obj_x = x;
        gb->ppu.obj_fetch = 5 + extra;
        return;
      }
    }
  }

  uint8_t bg = gb->ppu.bg_fifo[0];
  uint8_t bg_at = gb->ppu.bg_attr[0];
  for (int k = 0; k < 7; k++) {
    gb->ppu.bg_fifo[k] = gb->ppu.bg_fifo[k + 1];
    gb->ppu.bg_attr[k] = gb->ppu.bg_attr[k + 1];
  }
  gb->ppu.bg_len--;

  uint8_t obj = gb->ppu.obj_col[0], obj_pal = gb->ppu.obj_pal[0], obj_pri = gb->ppu.obj_pri[0];
  for (int k = 0; k < 7; k++) {
    gb->ppu.obj_col[k] = gb->ppu.obj_col[k + 1];
    gb->ppu.obj_pal[k] = gb->ppu.obj_pal[k + 1];
    gb->ppu.obj_pri[k] = gb->ppu.obj_pri[k + 1];
    gb->ppu.obj_src[k] = gb->ppu.obj_src[k + 1];
  }
  gb->ppu.obj_col[7] = gb->ppu.obj_pal[7] = gb->ppu.obj_pri[7] = 0;
  gb->ppu.obj_src[7] = 0xFF;

  if (gb->ppu.discard > 0) { // SCX&7 fine-scroll: drop without output
    gb->ppu.discard--;
    return;
  }

  // Queue the pixel's raw operands; the BG/OBJ mix + palette lookup (the only step that
  // forks by render mode, and the only one that reads OUTPUT-stage registers) is held
  // output_delay() dots in compose_drain so a mid-mode-3 BGP/OBP/bg-en write lands right.
  emit_pixel(gb->ppu.lx, bg, bg_at, obj, obj_pal, obj_pri);

  // The line's last pixel still belongs to mode 3; the tick loop sees lx==160 on
  // the next dot and switches to mode 0 then (so HBlank starts at the right dot).
  ++gb->ppu.lx; // window_line now advances at window activation, not at line end
}

// --- PPU v2 (experimental; GB_PPU_V2=1) -----------------------------------
// An alternative mode-3: an explicit 2-dot-per-stage fetcher (registers sampled at
// the stage that uses them) feeding a FIFO that the shifter drains independently.
// This first increment is BACKGROUND-ONLY (no sprites/window/glitches yet) and is
// OFF by default, so it never touches main's proven path — it exists to be graded
// against the mealybug --struct oracle on the pure-BG tests while it's built up.
// Reuses the v1 mode-3 fields (the flag selects exactly one path): fetch_step is the
// fetcher sub-stage (0..6), bg_fifo/bg_len the FIFO, fetch_idx/attr/py + fetch_lo/hi
// the latched tile, lx the output column, discard the fine-scroll latch (-1 = unset).
static int ppu_v2(void) {
  static int v = -1;
  if (v < 0) v = getenv("GB_PPU_V2") ? 1 : 0;
  return v;
}

// NOTE: v2 repurposes the `discard` field as a signed position-in-line counter
// (starts at -16; the render-time scroll prologue keys off it), and `warmup` as the
// do-nothing transition-dot countdown. `fetch_x` is the per-tile column counter (as in
// v1). These overloads are fine: the flag picks exactly one path, so v1 and v2 never
// share a line.
static void start_mode3_v2(uint8_t lcdc, uint8_t ly) {
  gb->ppu.mode = 3;
  oam_scan(lcdc, ly);
  gb->ppu.lx = 0;
  gb->ppu.fetch_step = 0; // GET_TILE_T1
  gb->ppu.fetch_x = 0;
  // Prefill the BG FIFO with 8 "junk" pixels: they are dropped during the scroll
  // prologue, but they let the shifter pop from dot 1 so the fetcher/renderer phase is
  // set by position_in_line, not by a fill race.
  memset(gb->ppu.bg_fifo, 0, sizeof gb->ppu.bg_fifo);
  memset(gb->ppu.bg_attr, 0, sizeof gb->ppu.bg_attr);
  gb->ppu.bg_len = 8;
  gb->ppu.discard = -16; // position_in_line
  {
    const char *e = getenv("GB_K");
    gb->ppu.warmup = e ? atoi(e) : MODE3_V2_PROLOGUE;
  }
  gb->ppu.win_active = false;
  gb->ppu.win_triggered = false;
}

// One fetcher dot per call (6 sub-stages then PUSH). The tile NUMBER + SCX/SCY/map are
// sampled at sub-stage S (default 5, v1's tuned point); the tile-data bytes + LCDC bit 4
// (tile-data select) are sampled at the push. Mirrors v1's bg_fetch_tick exactly — the
// only v2 difference is the render-time fine scroll in ppu_mode3_dot_v2.
static void bg_fetch_v2(uint8_t lcdc, uint8_t ly) {
  static int S = -1;
  if (S < 0) {
    const char *e = getenv("GB_S");
    S = e ? atoi(e) : 5;
  }

  // Sample tile NUMBER + SCX/SCY/map-select at sub-stage S (v1 pins this at 5; the
  // mealybug m3_scx/scy/map tests are sensitive to the exact dot). Column comes from a
  // simple per-tile counter (fetch_x), decoupled from the render-time fine scroll.
  if (gb->ppu.fetch_step == S) {
    uint8_t  scx = gb->memory[ADDR_SCX], scy = gb->memory[ADDR_SCY];
    uint16_t map = (lcdc & 0x08) ? 0x9C00 : 0x9800;
    int      py = (ly + scy) & 0xFF;
    int      col = ((scx / 8) + gb->ppu.fetch_x) & 31;
    uint16_t mapaddr = map + ((py / 8) & 31) * 32 + col;
    gb->ppu.fetch_idx = gb->memory[mapaddr];
    gb->ppu.fetch_attr = gb_is_cgb() ? gb->vram1[mapaddr - 0x8000] : 0;
    gb->ppu.fetch_py = py;
  }

  if (gb->ppu.fetch_step < 6) {
    gb->ppu.fetch_step++;
    return;
  }
  if (gb->ppu.bg_len != 0) return; // FIFO still draining: hold the push

  // Read the tile-data bytes and push (LCDC bit 4 / tile-data select is sampled here).
  uint8_t  idx = gb->ppu.fetch_idx, attr = gb->ppu.fetch_attr;
  int      py = gb->ppu.fetch_py;
  int      prow = (attr & 0x40) ? 7 - (py & 7) : (py & 7);
  uint16_t tile = (lcdc & 0x10) ? 0x8000 + idx * 16 : (uint16_t)(0x9000 + (int8_t)idx * 16);
  int      tbank = (attr >> 3) & 1;
  uint8_t  lo = vram_bank(tbank, (uint16_t)(tile + prow * 2));
  uint8_t  hi = vram_bank(tbank, (uint16_t)(tile + prow * 2 + 1));
  for (int i = 0; i < 8; i++) {
    int bit = (attr & 0x20) ? i : 7 - i;
    gb->ppu.bg_fifo[i] = (uint8_t)((((hi >> bit) & 1) << 1) | ((lo >> bit) & 1));
    gb->ppu.bg_attr[i] = attr;
  }
  gb->ppu.bg_len = 8;
  gb->ppu.fetch_x++;
  gb->ppu.fetch_step = 0;
}

// One dot of v2 mode 3: drain one pixel from the FIFO (BG-only) then advance the
// fetcher. Mode 3 ends when 160 pixels have been output (the tick loop sees lx==160).
static void ppu_mode3_dot_v2(uint8_t lcdc, uint8_t ly) {
  if (gb->ppu.warmup > 0) { // transition dots: mode 3 has begun but the loop hasn't
    gb->ppu.warmup--;
    return;
  }

  if (gb->ppu.bg_len > 0) {        // render a pixel: needs one in the FIFO
    int     pos = gb->ppu.discard; // position_in_line (signed)
    uint8_t scx = gb->memory[ADDR_SCX];
    uint8_t bg = gb->ppu.bg_fifo[0], bg_at = gb->ppu.bg_attr[0];
    for (int k = 0; k < 7; k++) {
      gb->ppu.bg_fifo[k] = gb->ppu.bg_fifo[k + 1];
      gb->ppu.bg_attr[k] = gb->ppu.bg_attr[k + 1];
    }
    gb->ppu.bg_len--;

    // Scroll prologue: drop pixels until (position & 7) == (SCX & 7), then jump to -8.
    // This render-time fine scroll handles a mid-line SCX&7 change for free (the
    // discard-at-start model could not), which is what m3_scx_low_3_bits needs.
    if ((uint8_t)(pos + 16) < 8 && (pos & 7) == (scx & 7)) pos = -8;

    if ((uint8_t)pos < 160) { // inside the visible window: emit (negatives wrap to >=160)
      uint32_t color;         // BG-only for now: no object pixel
      switch (gb->render_mode) {
        case RENDER_CGB_COLOR: color = compose_cgb_color(lcdc, bg, bg_at, 0, 0, 0); break;
        case RENDER_CGB_COMPAT: color = compose_cgb_compat(lcdc, bg, 0, 0, 0); break;
        default: color = compose_dmg(lcdc, bg, 0, 0, 0); break;
      }
      if (gb->ppu.lx < GB_WIDTH) gb->ppu.framebuffer[ly][gb->ppu.lx++] = color;
    }
    gb->ppu.discard = pos + 1; // position advances on every pop (drawn or dropped)
  }
  bg_fetch_v2(lcdc, ly); // fetcher advances every dot, after the render
}

// --- mode machine ---------------------------------------------------------

static void blank_screen(void) {
  for (int y = 0; y < GB_HEIGHT; y++)
    for (int x = 0; x < GB_WIDTH; x++) gb->ppu.framebuffer[y][x] = DMG_PALETTE[0];
}

// Combined STAT interrupt line: 1 when any *enabled* STAT source is asserting.
// LYC=LY uses bit 6; modes 2/1/0 use bits 5/4/3 (mode 3 has no STAT source). The
// CPU sees an interrupt only on a rising edge of this line — while it stays high,
// further sources are "blocked" from re-triggering.
static bool stat_line_level(uint8_t stat, uint8_t mode, bool eq) {
  return ((stat & 0x40) && eq) || ((stat & 0x20) && mode == 2) || ((stat & 0x10) && mode == 1) ||
         ((stat & 0x08) && mode == 0);
}

// --- PPU v3 (experimental; GB_PPU_V3=1) — re-phased mode-3 ------------------
// WIP: a from-scratch re-phased mode-3 (explicit 2-dot fetcher stages with per-stage
// register sampling + a position_in_line render-time scroll), the model the v1 phase
// cannot host (v1's tile sample is pinned at fetch_step 5, leaving no room to stage the
// data fetch the tile_sel/scy glitches need). BG-only in this first cut and flag-gated, so
// v1 stays the default at 10177 px. The loop renders then fetches each dot, ending when
// position_in_line reaches 160. Reuses v1 fields (see gb.h ppu.v3 comment).
static int ppu_v3(void) {
  static int v = -1;
  if (v < 0) v = getenv("GB_PPU_V3") ? 1 : 0;
  return v;
}

// v3 calibration knobs (env overrides for sweeping; defaults bake the session's findings).
// GB_V3WARMUP: uniform pre-stall (dots) before mode-3 render/fetch begins — shifts the WHOLE
// pipeline later. CALIBRATED to 12: with the 8-junk FIFO prefill it lands the first real pixel
// at dot 20, matching v1's compose phase, so the OUTPUT-stage registers read at the right dot
// (m3_bgp_change 8188->21, m3_obp0_change ->432 — both = v1). This resolves the "junk-pixel /
// FIFO / lcd_x" phase crux. A sharp V-minimum (warmup 11/12/13 = 22/21/884).
#define V3_WARMUP 12
static int v3_warmup(void) {
  static int v = -1;
  if (v < 0) {
    const char *e = getenv("GB_V3WARMUP");
    v = e ? atoi(e) : V3_WARMUP;
  }
  return v;
}
// GB_V3CACHEY: 1 = cache fetcher_y (ly+SCY) at GET_TILE_T1 and reuse it for the data-fetch row
// (CGB-D); 0 = re-read SCY at LOWER/HIGH_T1 (CGB-C). Default 0 — caching at the early sample
// REGRESSED scy_change (2906->10053); neither matches v1's 649 (see GB_V3TADDR note).
static int v3_cachey(void) {
  static int v = -1;
  if (v < 0) {
    const char *e = getenv("GB_V3CACHEY");
    v = e ? atoi(e) : 0;
  }
  return v;
}
// GB_V3TADDR: BG tile-address sample step (FETCH phase). 0 = early sample at GET_TILE_T1 with
// the staged 2-dot data fetch (needed for the tile_sel glitch). >0 = a path
// that waits A dots, samples map/SCX/SCY LATE (≈v1's step-5 phase), and COLLAPSES the data
// reads. FINDING: A=1 fixes m3_lcdc_bg_map_change (2514->714, v1 586) and m3_scx_high (277->19,
// v1 0) — but it DROPS the staged data fetch the tile_sel glitch needs, and m3_scy_change stays
// ~2681 (v1 649) regardless of A/cachey. So within a single-tile 8-dot fetch budget, V3 can have
// a good fetch phase OR glitch-capable staging, NOT both: the documented feasibility wall. A
// pipelined cross-tile fetcher (tile N's staged data overlapping tile N+1's late sample) is
// the only way to get both — a large rewrite. Default 0 keeps the staged structure.
static int v3_taddr(void) {
  static int v = -1;
  if (v < 0) {
    const char *e = getenv("GB_V3TADDR");
    v = e ? atoi(e) : 0;
  }
  return v;
}

// VRAM read by 14-bit offset (0..0x3FFF); bit 0x2000 selects CGB bank 1.
static inline uint8_t v3_vram(uint16_t off) {
  return (gb_is_cgb() && (off & 0x2000)) ? gb->vram1[off & 0x1FFF]
                                         : gb->memory[0x8000 + (off & 0x1FFF)];
}

static void start_mode3_v3(uint8_t lcdc, uint8_t ly) {
  gb->ppu.mode = 3;
  oam_scan(lcdc, ly);
  gb->ppu.lx = 0;               // lcd_x
  gb->ppu.warmup = v3_warmup(); // EXPERIMENTAL uniform pre-stall (GB_V3WARMUP)
  gb->ppu.v3.position_in_line = -16;
  gb->ppu.v3.frac_scroll = false;
  gb->ppu.fetch_step = 0; // GET_TILE_T1
  // Prefill the BG FIFO with 8 junk px (dropped during the prologue).
  memset(gb->ppu.bg_fifo, 0, sizeof gb->ppu.bg_fifo);
  memset(gb->ppu.bg_attr, 0, sizeof gb->ppu.bg_attr);
  gb->ppu.bg_len = 8;
  gb->ppu.win_active = false;
}

// Compute the tile-index map address from map-select / SCX / SCY / position (GET_TILE_T1).
static uint16_t v3_tile_index_addr(uint8_t lcdc, uint8_t ly, uint8_t *out_y) {
  uint16_t map = (lcdc & 0x08) ? 0x1C00 : 0x1800;
  uint8_t  y = (uint8_t)(ly + gb->memory[ADDR_SCY]);
  int      pos = gb->ppu.v3.position_in_line;
  uint8_t  scx = gb->memory[ADDR_SCX];
  uint8_t  x = ((uint8_t)(pos + 16) < 8)
                   ? (uint8_t)(scx >> 3)
                   : (uint8_t)(((scx + pos + 8 - (gb_is_cgb() ? 1 : 0)) / 8) & 0x1F);
  if (out_y) *out_y = y;
  return map + x + (y / 8) * 32;
}
// Compute the tile-data address from the latched index/attr + row (LOWER/HIGH_T1).
static uint16_t v3_tile_data_addr(uint8_t lcdc, uint8_t y, bool high) {
  gb->ppu.v3.last_tileset = lcdc & 0x10;
  uint16_t addr = gb->ppu.v3.last_tileset ? gb->ppu.fetch_idx * 0x10
                                          : (uint16_t)((int8_t)gb->ppu.fetch_idx * 0x10 + 0x1000);
  if (gb->ppu.fetch_attr & 0x08) addr += 0x2000; // CGB tile-data bank
  uint8_t yflip = (gb->ppu.fetch_attr & 0x40) ? 7 : 0;
  return addr + ((y & 7) ^ yflip) * 2 + (high ? 1 : 0);
}
static void v3_push_row(void) {
  for (int i = 0; i < 8; i++) {
    int bit = (gb->ppu.fetch_attr & 0x20) ? i : 7 - i; // X-flip
    gb->ppu.bg_fifo[i] =
        (uint8_t)((((gb->ppu.fetch_hi >> bit) & 1) << 1) | ((gb->ppu.fetch_lo >> bit) & 1));
    gb->ppu.bg_attr[i] = gb->ppu.fetch_attr;
  }
  gb->ppu.bg_len = 8;
}

// The fetcher state machine (BG only). Stages GET_TILE_T1/T2, LOWER_T1/T2, HIGH_T1/T2,
// PUSH: SCX/SCY/map sampled at T1, the tile index read at T2, LCDC bit 4 + row at LOWER/
// HIGH_T1, the data bytes at LOWER/HIGH_T2 (where the tile_sel glitch will hook in later).
static void bg_fetch_v3(uint8_t lcdc, uint8_t ly) {
  int A = v3_taddr();
  if (A > 0) { // TEST: late-sample collapsed fetch — wait A, then addr, idx, data, push
    int s = gb->ppu.fetch_step;
    if (s < A) {
      gb->ppu.fetch_step++;
      return;
    } // pre-wait
    if (s == A) {
      uint8_t y;
      gb->ppu.v3.tile_index_addr = v3_tile_index_addr(lcdc, ly, &y);
      gb->ppu.fetch_py = y;
      gb->ppu.fetch_step++;
      return;
    }
    if (s == A + 1) {
      gb->ppu.fetch_idx = v3_vram(gb->ppu.v3.tile_index_addr);
      gb->ppu.fetch_attr = gb_is_cgb() ? v3_vram(gb->ppu.v3.tile_index_addr + 0x2000) : 0;
      gb->ppu.fetch_step++;
      return;
    }
    if (s == A + 2) {
      uint8_t y = v3_cachey() ? (uint8_t)gb->ppu.fetch_py : (uint8_t)(ly + gb->memory[ADDR_SCY]);
      gb->ppu.fetch_lo = v3_vram(v3_tile_data_addr(lcdc, y, false));
      gb->ppu.fetch_hi = v3_vram(v3_tile_data_addr(lcdc, y, true));
      gb->ppu.fetch_step++;
      return;
    }
    if (gb->ppu.bg_len > 0) return; // PUSH (FIFO drained)
    v3_push_row();
    gb->ppu.fetch_step = 0;
    return;
  }
  switch (gb->ppu.fetch_step) {
    case 0: { // GET_TILE_T1
      uint16_t map = (lcdc & 0x08) ? 0x1C00 : 0x1800;
      uint8_t  y = (uint8_t)(ly + gb->memory[ADDR_SCY]);
      int      pos = gb->ppu.v3.position_in_line;
      uint8_t  scx = gb->memory[ADDR_SCX];
      uint8_t  x = ((uint8_t)(pos + 16) < 8)
                       ? (uint8_t)(scx >> 3)
                       : (uint8_t)(((scx + pos + 8 - (gb_is_cgb() ? 1 : 0)) / 8) & 0x1F);
      gb->ppu.v3.tile_index_addr = map + x + (y / 8) * 32;
      gb->ppu.fetch_py = y; // cache fetcher_y for the data fetch (GB_V3CACHEY)
      gb->ppu.fetch_step = 1;
      break;
    }
    case 1: // GET_TILE_T2
      gb->ppu.fetch_idx = v3_vram(gb->ppu.v3.tile_index_addr);
      gb->ppu.fetch_attr = gb_is_cgb() ? v3_vram(gb->ppu.v3.tile_index_addr + 0x2000) : 0;
      gb->ppu.fetch_step = 2;
      break;
    case 2:
    case 4: { // GET_TILE_DATA_LOWER_T1 / HIGH_T1
      uint8_t y = v3_cachey() ? (uint8_t)gb->ppu.fetch_py : (uint8_t)(ly + gb->memory[ADDR_SCY]);
      gb->ppu.v3.last_tileset = lcdc & 0x10;
      uint16_t addr = gb->ppu.v3.last_tileset
                          ? gb->ppu.fetch_idx * 0x10
                          : (uint16_t)((int8_t)gb->ppu.fetch_idx * 0x10 + 0x1000);
      if (gb->ppu.fetch_attr & 0x08) addr += 0x2000; // CGB tile-data bank
      uint8_t yflip = (gb->ppu.fetch_attr & 0x40) ? 7 : 0;
      gb->ppu.v3.tile_data_addr = addr + ((y & 7) ^ yflip) * 2 + (gb->ppu.fetch_step == 4 ? 1 : 0);
      gb->ppu.fetch_step++;
      break;
    }
    case 3: // LOWER_T2
      // tile_sel glitch (non-CGB-D hardware): if the LCDC bit-4 1->0 write committed on THIS
      // exact dot (s_tile_sel_glitch, set by the MMU write-conflict path) AND bit 4 was still
      // set when the data address was computed at LOWER_T1 (last_tileset), the tile INDEX is
      // driven onto the data bus instead of the byte (used unless the index has bit 7 set).
      // Fires only when GB_WCONF lands the write sub-M-cycle.
      if (s_tile_sel_glitch && gb->ppu.v3.last_tileset && !(gb->ppu.fetch_idx & 0x80))
        gb->ppu.fetch_lo = gb->ppu.fetch_idx;
      else
        gb->ppu.fetch_lo = v3_vram(gb->ppu.v3.tile_data_addr);
      gb->ppu.fetch_step = 4;
      break;
    case 5: // HIGH_T2
      if (s_tile_sel_glitch && gb->ppu.v3.last_tileset && !(gb->ppu.fetch_idx & 0x80))
        gb->ppu.fetch_hi = gb->ppu.fetch_idx;
      else
        gb->ppu.fetch_hi = v3_vram(gb->ppu.v3.tile_data_addr);
      gb->ppu.fetch_step = 6;
      break;
    default: // PUSH (only when the FIFO has drained)
      if (gb->ppu.bg_len > 0) break;
      for (int i = 0; i < 8; i++) {
        int bit = (gb->ppu.fetch_attr & 0x20) ? i : 7 - i; // X-flip
        gb->ppu.bg_fifo[i] =
            (uint8_t)((((gb->ppu.fetch_hi >> bit) & 1) << 1) | ((gb->ppu.fetch_lo >> bit) & 1));
        gb->ppu.bg_attr[i] = gb->ppu.fetch_attr;
      }
      gb->ppu.bg_len = 8;
      gb->ppu.fetch_step = 0;
      break;
  }
}

// Render one pixel (BG only) + the position_in_line scroll prologue. (Prologue pops
// the 8 junk px and resolves the SCX&7 fine scroll; pixels with position 0..159 render.)
static void render_pixel_v3(uint8_t lcdc, uint8_t ly) {
  if (gb->ppu.bg_len == 0) return; // FIFO empty: nothing to pop
  uint8_t pixel = gb->ppu.bg_fifo[0], attr = gb->ppu.bg_attr[0];
  for (int k = 0; k < 7; k++) {
    gb->ppu.bg_fifo[k] = gb->ppu.bg_fifo[k + 1];
    gb->ppu.bg_attr[k] = gb->ppu.bg_attr[k + 1];
  }
  gb->ppu.bg_len--;

  int     pos = gb->ppu.v3.position_in_line;
  uint8_t scx = gb->memory[ADDR_SCX];
  if ((uint8_t)(pos + 16) < 8) { // prologue: position in [-16,-9]
    if ((pos & 7) == (scx & 7))
      pos = -8; // fine-scroll aligned
    else if ((uint8_t)pos == (uint8_t)-9) {
      gb->ppu.v3.position_in_line = -16;
      return;
    } else
      gb->ppu.v3.frac_scroll = true;
  }
  if (pos >= 0 && pos < 160) { // visible: render (negatives = prologue drops)
    uint32_t color;
    switch (gb->render_mode) {
      case RENDER_CGB_COLOR: color = compose_cgb_color(lcdc, pixel, attr, 0, 0, 0); break;
      case RENDER_CGB_COMPAT: color = compose_cgb_compat(lcdc, pixel, 0, 0, 0); break;
      default: color = compose_dmg(lcdc, pixel, 0, 0, 0); break;
    }
    gb->ppu.framebuffer[ly][gb->ppu.lx] = color;
    gb->ppu.lx++;
  }
  gb->ppu.v3.position_in_line = pos + 1;
}

// One dot of v3 mode 3: render, then advance the fetcher; mode 3 ends at position==160
// (set lx=160 so the mode machine switches to mode 0 on the next dot, as in v1).
static void ppu_mode3_dot_v3(uint8_t lcdc, uint8_t ly) {
  if (gb->ppu.warmup > 0) {
    gb->ppu.warmup--;
    return;
  } // EXPERIMENTAL uniform pre-stall
  render_pixel_v3(lcdc, ly);
  bg_fetch_v3(lcdc, ly);
  if (gb->ppu.v3.position_in_line >= 160) gb->ppu.lx = GB_WIDTH;
}

// Advance one dot: update LY/mode, run the active mode's work, raise VBlank/STAT.
static void ppu_tick(void) {
  uint8_t lcdc = gb->memory[ADDR_LCDC];
  uint8_t prev_mode = gb->ppu.mode;

  // Snapshot LY before any increment this dot: a CPU read landing on the line
  // boundary latches the old value (the increment is seen one dot later).
  gb->ppu.ly_visible = gb->memory[ADDR_LY];

  bool first_line = gb->ppu.frame_discard && gb->memory[ADDR_LY] == 0;
  int  line_len = DOTS_PER_LINE - (first_line ? FL_SHORT : 0);
  if (++gb->ppu.dots >= line_len) {
    gb->ppu.dots = 0;
    uint8_t ly = (uint8_t)(gb->memory[ADDR_LY] + 1);
    if (ly >= FRAME_LINES) {
      ly = 0;
      gb->ppu.window_line = -1; // -1 so the first window activation this frame yields row 0
    }
    gb->memory[ADDR_LY] = ly;
  }
  uint8_t ly = gb->memory[ADDR_LY];

  if (ly >= VBLANK_LINE) {
    gb->ppu.mode = 1;
  } else if (gb->ppu.dots < MODE2_DOTS - (first_line ? FL_MODE2_SHORT : 0)) {
    gb->ppu.mode = 2;
  } else {
    if (prev_mode == 2) // 2->3 edge: set up the fetcher (v3 / v2 / v1)
      (ppu_v3() ? start_mode3_v3 : ppu_v2() ? start_mode3_v2 : start_mode3)(lcdc, ly);
    if (gb->ppu.lx < GB_WIDTH) // until 160 px out
      (ppu_v3() ? ppu_mode3_dot_v3 : ppu_v2() ? ppu_mode3_dot_v2 : ppu_mode3_dot)(lcdc, ly);
    else
      gb->ppu.mode = 0; // then HBlank
  }
  uint8_t mode = gb->ppu.mode;

  // Commit one delayed pixel per dot (mode 3 over-fill, then the tail in early HBlank).
  // v2/v3 render directly (no compose queue), so the drain is v1-only.
  if (!ppu_v2() && !ppu_v3()) compose_drain(ly);

  // CGB H-blank HDMA: one 16-byte block at each mode 3->0 edge on a visible line.
  if (gb_is_cgb() && prev_mode == 3 && mode == 0) hdma_hblank();

  if (mode != prev_mode && mode == 1) { // entered VBlank
    cpu_request_interrupt(INT_VBLANK);
    if (gb->ppu.frame_discard) { // first frame after LCD-enable is not shown
      blank_screen();
      gb->ppu.frame_discard = false;
    }
    gb->ppu.frame_ready = true;
  }

  // LCD-enable quirk: on line 0 of the first frame after the LCD is switched on,
  // the OAM-scan period is reported as mode 0 instead of mode 2. STAT reads 0,
  // OAM/VRAM stay CPU-accessible, and no mode-2 STAT interrupt fires (the internal
  // mode stays 2 so the scan/fetcher still runs). Mooneye lcdon_* / stat_lyc_onoff.
  uint8_t report = (gb->ppu.frame_discard && ly == 0 && mode == 2) ? 0 : mode;

  // CPU reads of the mode bits see a slightly delayed value; the IRQ line below
  // uses the current (reported) mode.
  unsigned p = gb->ppu.mode_hist_pos;
  gb->ppu.mode_hist[p & 15] = report;
  gb->ppu.ly_hist[p & 15] = ly;
  gb->ppu.mode_hist_pos = p + 1;
  uint8_t read_mode = gb->ppu.mode_hist[(p - (unsigned)STAT_MODE_LAG) & 15];
  // The readable coincidence bit compares a LAGGED LY against LYC, and additionally
  // reads 0 for a short window right after that lagged value steps: as LY ticks over
  // the comparator briefly matches NEITHER the old nor the new line. So it shows the
  // old line, then 0 for a few dots, then the new line.
  uint8_t coinc_ly = gb->ppu.ly_hist[(p - COINC_LAG) & 15];
  bool    coinc_settled = coinc_ly == gb->ppu.ly_hist[(p - (COINC_LAG + COINC_FZ)) & 15];

  bool    eq = ly == gb->memory[ADDR_LYC]; // drives the STAT IRQ line
  bool    eq_read = (coinc_ly == gb->memory[ADDR_LYC]) && coinc_settled;
  uint8_t stat = (uint8_t)((gb->memory[ADDR_STAT] & ~0x07) | read_mode | (eq_read ? 0x04 : 0));
  gb->memory[ADDR_STAT] = stat;

  bool stat_line = stat_line_level(stat, report, eq);
  // The OAM (mode 2) STAT source also pulses once as VBlank begins, so a program
  // enabling only the mode-2 interrupt still gets one. On DMG this lands on the
  // first dot of line 144; on CGB the pulse fires 4 dots earlier (mooneye
  // vblank_stat_intr-C vs -GS — the VBlank IRQ itself stays at line 144 dot 0).
  bool vbl_mode2_pulse = gb_is_cgb() ? (ly == VBLANK_LINE - 1 && gb->ppu.dots == DOTS_PER_LINE - 4)
                                     : (ly == VBLANK_LINE && gb->ppu.dots == 0);
  if ((stat & 0x20) && vbl_mode2_pulse) stat_line = true;
  if (stat_line && !gb->ppu.stat_line_prev) cpu_request_interrupt(INT_LCD);
  gb->ppu.stat_line_prev = stat_line;
}

// MMU hook for STAT (0xFF41) writes. Bits 0-2 are PPU-owned (read-only); only the
// enable bits 3-6 are writable. On the DMG the write also glitches the IRQ line:
// for one cycle the hardware acts as if *every* STAT source were enabled, so if a
// condition currently holds (LYC=LY, or any mode but 3) and the line was low, that
// transient rising edge fires a spurious STAT interrupt — whatever value is
// written. Some commercial games (e.g. Road Rash) depend on this quirk.
void ppu_write_stat(uint8_t val) {
  uint8_t mode = gb->ppu.mode;
  bool    eq = gb->memory[ADDR_LY] == gb->memory[ADDR_LYC];
  if (stat_line_level(0xFF, mode, eq) && !gb->ppu.stat_line_prev) cpu_request_interrupt(INT_LCD);
  gb->memory[ADDR_STAT] = (uint8_t)((gb->memory[ADDR_STAT] & 0x07) | (val & 0x78));
  gb->ppu.stat_line_prev = stat_line_level(gb->memory[ADDR_STAT], mode, eq);
}

// MMU hook: LCDC bit 7 just went 0->1 (LCD switched on). Enabling forces LY to 0
// and runs the LY=LYC comparison immediately. The first line reports as mode 0 (the
// LCD-enable quirk), so evaluate the STAT line with that and fire on a rising edge.
// The PPU's own first lit dot would do the same a few dots later, but that lands one
// instruction too late to be sampled before a following `di` (Mooneye stat_lyc_onoff
// round 4); doing it here makes the IRQ pending at the enabling instruction's bound.
void ppu_lcd_enable_check(void) {
  bool eq = gb->memory[ADDR_LY] == gb->memory[ADDR_LYC]; // LY held at 0 while off
  bool stat_line = stat_line_level(gb->memory[ADDR_STAT], 0, eq);
  if (stat_line && !gb->ppu.stat_line_prev) cpu_request_interrupt(INT_LCD);
  gb->ppu.stat_line_prev = stat_line;
}

void ppu_step(int cycles) {
  if (!(gb->memory[ADDR_LCDC] & 0x80)) { // LCD off: blank, hold LY=0, no interrupts
    if (gb->ppu.lcd_on) {
      gb->ppu.lcd_on = false;
      gb->ppu.dots = 0;
      gb->ppu.window_line = -1; // -1 so the first window activation this frame yields row 0
      gb->ppu.mode = 0;
      gb->ppu.lx = 0;
      gb->memory[ADDR_LY] = 0;
      gb->ppu.ly_visible = 0;
      // Mode bits read 0 while off, but the LY=LYC coincidence bit (2) freezes at
      // its last value — it does not re-evaluate against LY=0 or to later LYC writes
      // until the PPU is switched back on. The STAT-interrupt comparator (stat_line_prev)
      // likewise freezes, so toggling the PPU never fabricates a rising edge that the
      // held-true case wouldn't have (Mooneye stat_lyc_onoff).
      gb->memory[ADDR_STAT] = (uint8_t)(gb->memory[ADDR_STAT] & ~0x03);
      blank_screen();
      gb->ppu.frame_ready = true; // push the blank frame to the host
    }
    return;
  }
  if (!gb->ppu.lcd_on) { // LCD just turned on: restart at the top of a frame
    gb->ppu.lcd_on = true;
    gb->ppu.dots = 0;
    gb->ppu.window_line = -1; // -1 so the first window activation this frame yields row 0
    gb->ppu.mode = 2;
    gb->memory[ADDR_LY] = 0;
    gb->ppu.frame_discard = true;
    // Clear the reported-mode and LY history so reads right after enable don't see
    // stale values from before the LCD was switched off (reported mode 0, LY 0).
    memset(gb->ppu.mode_hist, 0, sizeof gb->ppu.mode_hist);
    memset(gb->ppu.ly_hist, 0, sizeof gb->ppu.ly_hist);
  }

  for (int i = 0; i < cycles; i++) ppu_tick();
}

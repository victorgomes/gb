// mmu.c — system bus. Every CPU memory access goes through here so that
// banking and hardware-register side effects live in exactly one place.
//
//   0x0000-0x7FFF  cartridge ROM (banked)        -> cart_read / cart_write
//   0x8000-0x9FFF  VRAM                           -> gb->memory
//   0xA000-0xBFFF  cartridge RAM (banked)         -> cart_read / cart_write
//   0xC000-0xDFFF  WRAM                           -> gb->memory
//   0xE000-0xFDFF  echo of 0xC000-0xDDFF          -> gb->memory (mirrored)
//   0xFE00-0xFE9F  OAM                            -> gb->memory
//   0xFF00-0xFF7F  I/O registers                  -> gb->memory (+ side effects)
//   0xFF80-0xFFFE  HRAM                           -> gb->memory
//   0xFFFF         IE                             -> gb->memory
#include "gb.h"
#include <stdio.h>
#include <stdlib.h> // getenv/atoi for the experimental GB_WCONF write-conflict knobs

// Recompute render mode from the model and the cart's CGB flag. Call after both are
// set (cart load, reset, save-state restore). cgb_mode = CGB colour vs DMG-compat;
// render_mode is the 3-way the PPU pixel-compose switches on. Invariant: a non-DMG
// render mode implies gb_is_cgb().
void gb_resolve_render(void) {
  gb->cgb_mode = gb_is_cgb() && (gb->cart.cgb_flag & 0x80);
  gb->render_mode = !gb_is_cgb() ? RENDER_DMG : gb->cgb_mode ? RENDER_CGB_COLOR : RENDER_CGB_COMPAT;
}

// Two access groups for the CGB I/O registers (per-register breakdown at the read
// switch below). cgb_hw_reg(): the register exists on CGB/AGB hardware, even running a
// DMG cart in DMG-compat (the boot ROM leaves colorization state in these).
// cgb_color_reg(): locked out in DMG-compat, live only in true CGB colour. Named
// spellings of gb_is_cgb() / gb->cgb_mode — same boolean, clearer intent.
static inline bool cgb_hw_reg(void) { return gb_is_cgb(); }
static inline bool cgb_color_reg(void) { return gb->cgb_mode; }

// JOYP returns a button matrix: bit 4/5 select the direction/action row, and a
// 0 in the low nibble means pressed. Unused bits 6-7 read as 1.
static uint8_t read_joyp(void) {
  uint8_t sel = gb->memory[ADDR_JOYP];
  uint8_t low = 0x0F;
  if (!(sel & 0x10)) { // P14=0: direction keys
    if (gb->joypad.buttons[BTN_RIGHT]) low &= ~0x01u;
    if (gb->joypad.buttons[BTN_LEFT]) low &= ~0x02u;
    if (gb->joypad.buttons[BTN_UP]) low &= ~0x04u;
    if (gb->joypad.buttons[BTN_DOWN]) low &= ~0x08u;
  }
  if (!(sel & 0x20)) { // P15=0: action buttons
    if (gb->joypad.buttons[BTN_A]) low &= ~0x01u;
    if (gb->joypad.buttons[BTN_B]) low &= ~0x02u;
    if (gb->joypad.buttons[BTN_SELECT]) low &= ~0x04u;
    if (gb->joypad.buttons[BTN_START]) low &= ~0x08u;
  }
  return (uint8_t)(0xC0 | (sel & 0x30) | low);
}

// Raise INT_JOYPAD when a selected button line falls from high (released) to
// low (pressed). Called whenever the buttons or the row selection change.
void joypad_refresh(void) {
  uint8_t cur = read_joyp() & 0x0F;
  if (gb->joypad.prev & ~cur & 0x0F) cpu_request_interrupt(INT_JOYPAD);
  gb->joypad.prev = cur;
}

// Sound-register read masks (0xFF10-0xFF3F): bits that always read as 1 because
// they are write-only or unused. NR52 is handled separately (live status bits).
static const uint8_t SOUND_READ_MASK[0x30] = {
    0x80, 0x3F, 0x00, 0xFF, 0xBF,                                              // NR10-NR14
    0xFF,                                                                      // FF15 unused
    0x3F, 0x00, 0xFF, 0xBF,                                                    // NR21-NR24
    0x7F, 0xFF, 0x9F, 0xFF, 0xBF,                                              // NR30-NR34
    0xFF,                                                                      // FF1F unused
    0xFF, 0x00, 0x00, 0xBF,                                                    // NR41-NR44
    0x00, 0x00, 0x70,                                                          // NR50, NR51, NR52
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,                      // FF27-FF2F unused
    0,    0,    0,    0,    0,    0,    0,    0,    0,    0, 0, 0, 0, 0, 0, 0, // FF30-FF3F wave RAM
};

// OAM is inaccessible to the CPU while a transfer is actively copying.
static bool dma_locks_oam(void) { return gb->dma.active; }

// Forward-declared: the FF55 GDMA handler in mmu_write needs it before its
// definition further down.
static void hdma_copy_byte(void);

// Unused register bits and unmapped I/O addresses read back as 1. Registers with
// their own handler above (JOYP, STAT, LY, IF, NR52, and the 0xFF10-0xFF3F sound
// block) never reach this; it covers the rest of 0xFF00-0xFF7F. Mask verified
// against the bits/unused_hwio-GS acceptance test.
static uint8_t io_read_or_mask(uint16_t addr) {
  switch (addr) {
    case ADDR_SC: return 0x7E;  // DMG implements only bit 7 (start) and bit 0 (clock)
    case ADDR_TAC: return 0xF8; // only the low 3 bits are implemented
  }
  // Gaps between mapped registers (0xFF03, 0xFF08-0xFF0E) and the entire
  // 0xFF4C-0xFF7F block are unmapped on DMG and read as 0xFF.
  if (addr == 0xFF03 || (addr >= 0xFF08 && addr <= 0xFF0E) || (addr >= 0xFF4C && addr <= 0xFF7F))
    return 0xFF;
  return 0x00;
}

uint8_t mmu_read(uint16_t addr) {
  if (gb->boot.active) {
    if (addr < 0x100) return gb->boot.rom[addr];
    // The CGB boot ROM also covers 0x0200-0x08FF; 0x0100-0x01FF shows the cart
    // header (so the boot ROM can read the title). The DMG boot is 0x0000-0x00FF only.
    if (gb->boot.size > 0x100 && addr >= 0x200 && addr < gb->boot.size) return gb->boot.rom[addr];
  }
  if (addr < 0x8000) return cart_read(addr);
  if (addr >= 0xA000 && addr < 0xC000) return cart_read(addr);
  if (addr >= 0x8000 && addr < 0xA000) {
    if (ppu_vram_blocked()) return 0xFF; // busy (mode 3)
    return (cgb_hw_reg() && gb->vbk) ? gb->vram1[addr - 0x8000] : gb->memory[addr];
  }
  if (addr >= 0xE000 && addr < 0xFE00) { // echo of WRAM
    uint16_t w = (uint16_t)(addr - 0x2000);
    return (cgb_hw_reg() && w >= 0xD000) ? gb->wram[gb->svbk ? gb->svbk : 1][w - 0xD000]
                                         : gb->memory[w];
  }
  if (addr >= 0xFE00 && addr < 0xFEA0 && (dma_locks_oam() || ppu_oam_blocked()))
    return 0xFF; // OAM busy

  // 0xFEA0-0xFEFF "Not Usable" region. Returns 0xFF while OAM is blocked;
  // otherwise it is NOT RAM: CGB (rev E / AGB) reads the low address byte's high
  // nibble in both nibbles (0xFEAx -> 0xAA, 0xFEBx -> 0xBB, ...), DMG reads 0x00.
  // cgb-acid-hell writes 0x55 here and requires the read-back to differ from 0x55.
  if (addr >= 0xFEA0 && addr < 0xFF00) {
    if (dma_locks_oam() || ppu_oam_blocked()) return 0xFF;
    return cgb_hw_reg() ? (uint8_t)(((addr >> 4) & 0x0F) * 0x11) : 0x00;
  }

  switch (addr) {
    case ADDR_JOYP: return read_joyp();
    case ADDR_STAT: return (uint8_t)(gb->memory[ADDR_STAT] | 0x80); // bit 7 reads 1
    case ADDR_LY: return gb->ppu.ly_visible;                    // increment is visible one dot late
    case ADDR_IF: return (uint8_t)(gb->memory[ADDR_IF] | 0xE0); // bits 5-7 read 1
    case ADDR_NR52: // power bit + live channel-on status (bits 4-6 read 1)
      return (uint8_t)(0x70 | (gb->memory[ADDR_NR52] & 0x80) | (gb->apu.ch1.enabled ? 0x01 : 0) |
                       (gb->apu.ch2.enabled ? 0x02 : 0) | (gb->apu.ch3.enabled ? 0x04 : 0) |
                       (gb->apu.ch4.enabled ? 0x08 : 0));
    case ADDR_KEY1:
      // Double-speed is a CGB-mode-only feature; in DMG-compat mode (a DMG cart on
      // CGB) KEY1 is locked out and reads all 1s (mooneye unused_hwio-C / boot_hwio-C).
      if (cgb_color_reg())
        return (uint8_t)(0x7E | (gb->double_speed ? 0x80 : 0) | (gb->speed_switch ? 0x01 : 0));
      break;
    // CGB I/O register groups, gated by the predicate noted at each (semantics above):
    //   cgb_hw_reg()    — VBK, BCPS, OCPS, FF72/73/75, PCM12/34 (and, outside this
    //                     switch, banked VRAM/WRAM + the 0xFEA0-FF echo).
    //   cgb_color_reg() — KEY1, SVBK, BCPD, OCPD, OPRI, HDMA1-5, RP, FF74.
    // All read 0xFF on DMG. Pinned by mooneye unused_hwio-C / boot_hwio-C.
    case ADDR_VBK:
      if (cgb_hw_reg()) return (uint8_t)(0xFE | gb->vbk);
      break;
    case ADDR_SVBK:
      if (cgb_color_reg()) return (uint8_t)(0xF8 | gb->svbk);
      break;
    case ADDR_BCPS:
      if (cgb_hw_reg()) return (uint8_t)(gb->ppu.bcps | 0x40);
      break; // bit 6 unused, reads 1
    case ADDR_BCPD:
      if (cgb_color_reg()) return gb->ppu.bg_pal[gb->ppu.bcps & 0x3F];
      break;
    case ADDR_OCPS:
      if (cgb_hw_reg()) return (uint8_t)(gb->ppu.ocps | 0x40);
      break; // bit 6 unused, reads 1
    case ADDR_OCPD:
      if (cgb_color_reg()) return gb->ppu.obj_pal_ram[gb->ppu.ocps & 0x3F];
      break;
    case ADDR_OPRI:
      if (cgb_color_reg()) return (uint8_t)(0xFE | gb->ppu.opri);
      break;
    case ADDR_HDMA5:
      if (cgb_color_reg()) return gb->hdma.active ? gb->hdma.length : 0xFF;
      break;
    // RP (IR port): stubbed — always report "no light received" (bit 1 = 1).
    case ADDR_RP:
      if (cgb_color_reg()) return (uint8_t)((gb->memory[ADDR_RP] & 0xC1) | 0x3E);
      break;
    // Undocumented CGB scratch registers. FF72/73 read back what was written (in both
    // CGB and DMG-compat); FF74 is locked in DMG-compat; FF75 keeps only bits 4-6
    // (the rest read 1). They read 0xFF on DMG.
    case 0xFF72:
      if (cgb_hw_reg()) return gb->memory[0xFF72];
      break;
    case 0xFF73:
      if (cgb_hw_reg()) return gb->memory[0xFF73];
      break;
    case 0xFF74:
      if (cgb_color_reg()) return gb->memory[0xFF74];
      break;
    case 0xFF75:
      if (cgb_hw_reg()) return (uint8_t)(gb->memory[0xFF75] | 0x8F);
      break;
    // PCM12/PCM34 (read-only): live channel output monitors — CH1|CH2 and CH3|CH4
    // current amplitudes (low nibble first). Approximated from each channel's
    // envelope volume / wave sample (good enough for the audio visualizers that read them).
    case ADDR_PCM12:
      if (cgb_hw_reg())
        return (uint8_t)((gb->apu.ch1.enabled ? gb->apu.ch1.volume : 0) |
                         ((gb->apu.ch2.enabled ? gb->apu.ch2.volume : 0) << 4));
      break;
    case ADDR_PCM34:
      if (cgb_hw_reg())
        return (uint8_t)((gb->apu.ch3.enabled ? (gb->apu.ch3.sample & 0x0F) : 0) |
                         ((gb->apu.ch4.enabled ? gb->apu.ch4.volume : 0) << 4));
      break;
  }
  if (addr >= 0xFF30 && addr <= 0xFF3F) return apu_wave_read(addr); // DMG access window
  if (addr >= 0xFF10 && addr <= 0xFF3F)
    return (uint8_t)(gb->memory[addr] | SOUND_READ_MASK[addr - 0xFF10]);
  if (addr >= 0xFF00 && addr <= 0xFF7F) return (uint8_t)(gb->memory[addr] | io_read_or_mask(addr));
  if (cgb_hw_reg() && addr >= 0xD000 && addr < 0xE000)
    return gb->wram[gb->svbk ? gb->svbk : 1][addr - 0xD000]; // banked WRAM
  return gb->memory[addr];
}

void mmu_write(uint16_t addr, uint8_t val) {
  if (addr < 0x8000) {
    cart_write(addr, val);
    return;
  }
  if (addr >= 0xA000 && addr < 0xC000) {
    cart_write(addr, val);
    return;
  }
  if (addr >= 0x8000 && addr < 0xA000) {
    if (ppu_vram_write_blocked()) return; // busy (mode 3)
    if (cgb_hw_reg() && gb->vbk)
      gb->vram1[addr - 0x8000] = val;
    else
      gb->memory[addr] = val;
    return;
  }
  if (addr >= 0xE000 && addr < 0xFE00) { // echo of WRAM
    uint16_t w = (uint16_t)(addr - 0x2000);
    if (cgb_hw_reg() && w >= 0xD000)
      gb->wram[gb->svbk ? gb->svbk : 1][w - 0xD000] = val;
    else
      gb->memory[w] = val;
    return;
  }
  // OAM writes are dropped while a DMA is copying, or while the PPU owns the bus
  // (modes 2-3, on the write-side lock window). The DMA copy itself bypasses this
  // by writing gb.memory directly.
  if (addr >= 0xFE00 && addr < 0xFEA0 && (dma_locks_oam() || ppu_oam_write_blocked())) return;
  if (addr >= 0xFEA0 && addr < 0xFF00) return; // 0xFEA0-0xFEFF not usable: writes ignored

  // Serial: a write to SC with bit 7 set starts a transfer. Bit 0 selects the
  // clock source (1 = internal = this side is master and drives the 8 bits). The
  // actual byte exchange and completion interrupt happen in serial_step. With
  // --serial we still echo SB to stdout immediately (how Blargg test ROMs report
  // results); games push link traffic here too, so the echo is off by default.
  if (addr == ADDR_SC) {
    gb->memory[ADDR_SC] = val;
    if (val & 0x80) {
      if (gb->serial_log) {
        putchar(gb->memory[ADDR_SB]);
        fflush(stdout);
      }
      gb->serial.active = true;
      if (val & 0x01) {
        // Master: the byte shifts out on eight falling edges of the serial clock,
        // which is div_counter bit 8 (8192 Hz). Latch its current level so the
        // first edge is timed from the divider's phase at the write, not the write
        // itself — that phase alignment is what boot_sclk_align verifies.
        gb->serial.bits_left = 8;
        gb->serial.clk_prev = ((gb->timer.div_counter + 4) >> 8) & 1;
      }
    }
    return;
  }
  // Timer registers: DIV and TAC writes can glitch the edge detector, and a
  // TIMA write during the post-overflow window cancels the pending TMA reload.
  if (addr == ADDR_DIV) {
    timer_write_div();
    return;
  }
  if (addr == ADDR_TAC) {
    timer_write_tac(val);
    return;
  }
  if (addr == ADDR_TIMA) {
    timer_write_tima(val);
    return;
  }
  if (addr == ADDR_TMA) {
    timer_write_tma(val);
    return;
  }
  // LCDC bit 7 switches the LCD on. On a 0->1 transition the PPU restarts at LY=0
  // and performs the LY=LYC comparison right away; if an enabled STAT source goes
  // high the interrupt must be pending on this M-cycle so the CPU samples it at the
  // correct instruction boundary (Mooneye stat_lyc_onoff round 4).
  if (addr == ADDR_LCDC) {
    bool turning_on = !(gb->memory[ADDR_LCDC] & 0x80) && (val & 0x80);
    gb->memory[ADDR_LCDC] = val;
    if (turning_on) ppu_lcd_enable_check();
    return;
  }
  // STAT bits 0-2 are PPU-owned (read-only); only the enable bits 3-6 are writable.
  // The write also carries the DMG STAT-IRQ glitch, handled in ppu_write_stat.
  if (addr == ADDR_STAT) {
    ppu_write_stat(val);
    return;
  }
  if (addr == ADDR_JOYP) { // only the row-select bits 4-5 are writable
    gb->memory[ADDR_JOYP] = (uint8_t)((gb->memory[ADDR_JOYP] & 0xCF) | (val & 0x30));
    joypad_refresh();
    return;
  }
  if (addr == ADDR_LY) return; // LY is read-only
  // OAM DMA: a write to FF46 latches the source high byte and *requests* a
  // transfer. The copy does not start this M-cycle — dma_tick promotes the
  // request through the startup pipeline over the next couple of M-cycles, then
  // copies one byte per M-cycle. Writing again mid-transfer restarts it.
  if (addr == ADDR_DMA) {
    gb->memory[ADDR_DMA] = val;
    gb->dma.req_src = (uint16_t)val << 8;
    gb->dma.requested = true;
    return;
  }
  if (addr == ADDR_BOOT) { // any write unmaps the boot ROM
    if (val) gb->boot.active = false;
    gb->memory[ADDR_BOOT] = val;
    return;
  }
  if (addr >= 0xFF10 && addr <= 0xFF26) { // sound registers (side effects in the APU)
    apu_write(addr, val);
    return;
  }
  if (addr >= 0xFF30 && addr <= 0xFF3F) { // wave RAM (DMG access window while on)
    apu_wave_write(addr, val);
    return;
  }
  // CGB bank-select registers. Stored in dedicated fields (not gb->memory) since
  // the read path computes their value; on DMG they fall through and read as 0xFF.
  if (cgb_color_reg() && addr == ADDR_KEY1) {
    gb->speed_switch = val & 1;
    return;
  }
  // HDMA / palette-data / bank-select / OPRI are CGB-mode-only: in DMG-compat a DMG
  // cart's writes here are ignored (and an FF55 write must NOT kick off a GDMA).
  if (cgb_color_reg() && addr == ADDR_HDMA1) {
    gb->hdma.src = (gb->hdma.src & 0x00FF) | ((uint16_t)val << 8);
    return;
  }
  if (cgb_color_reg() && addr == ADDR_HDMA2) {
    gb->hdma.src = (gb->hdma.src & 0xFF00) | (val & 0xF0);
    return;
  }
  if (cgb_color_reg() && addr == ADDR_HDMA3) {
    gb->hdma.dst = (gb->hdma.dst & 0x00FF) | ((uint16_t)(val & 0x1F) << 8);
    return;
  }
  if (cgb_color_reg() && addr == ADDR_HDMA4) {
    gb->hdma.dst = (gb->hdma.dst & 0xFF00) | (val & 0xF0);
    return;
  }
  if (cgb_color_reg() && addr == ADDR_HDMA5) {
    uint8_t len = val & 0x7F;
    if (gb->hdma.active && !(val & 0x80)) {
      gb->hdma.active = false; // bit7=0 while active: cancel the H-blank transfer
    } else if (val & 0x80) {
      gb->hdma.length = len; // H-blank mode: 16 bytes per HBlank
      gb->hdma.active = true;
    } else { // general DMA: copy (len+1) blocks at once
      for (int b = 0; b <= len; b++)
        for (int i = 0; i < 16; i++) hdma_copy_byte();
      gb->hdma.active = false;
    }
    return;
  }
  if (cgb_hw_reg() && addr == ADDR_VBK) {
    gb->vbk = val & 1;
    return;
  }
  if (cgb_color_reg() && addr == ADDR_SVBK) {
    gb->svbk = val & 7;
    return;
  }
  if (cgb_hw_reg() && addr == ADDR_BCPS) {
    gb->ppu.bcps = val;
    return;
  }
  if (cgb_color_reg() && addr == ADDR_BCPD) {
    gb->ppu.bg_pal[gb->ppu.bcps & 0x3F] = val;
    if (gb->ppu.bcps & 0x80) gb->ppu.bcps = (uint8_t)(0x80 | ((gb->ppu.bcps + 1) & 0x3F));
    return;
  }
  if (cgb_hw_reg() && addr == ADDR_OCPS) {
    gb->ppu.ocps = val;
    return;
  }
  if (cgb_color_reg() && addr == ADDR_OCPD) {
    gb->ppu.obj_pal_ram[gb->ppu.ocps & 0x3F] = val;
    if (gb->ppu.ocps & 0x80) gb->ppu.ocps = (uint8_t)(0x80 | ((gb->ppu.ocps + 1) & 0x3F));
    return;
  }
  if (cgb_color_reg() && addr == ADDR_OPRI) {
    gb->ppu.opri = val & 1;
    return;
  }
  if (cgb_hw_reg() && addr >= 0xD000 && addr < 0xE000) { // banked WRAM
    gb->wram[gb->svbk ? gb->svbk : 1][addr - 0xD000] = val;
    return;
  }

  gb->memory[addr] = val;
}

// Advance the OAM DMA by one M-cycle: copy a byte if a transfer is active, then
// step the startup pipeline (requested -> starting -> active). The pipeline is
// what gives the FF46-write -> first-byte delay; promoting 'starting' to active
// overrides any running transfer, so a mid-transfer write restarts cleanly.
static void dma_tick(void) {
  if (gb->dma.active) {
    // DMG source decoding: $E000-$FFFF mirrors WRAM ($C000-$DFFF), so a source
    // of $FExx/$FFxx reads WRAM rather than OAM/IO (Mooneye oam_dma/sources-GS).
    uint16_t a = (uint16_t)(gb->dma.src + gb->dma.offset);
    if (a >= 0xE000) a -= 0x2000;
    gb->memory[0xFE00 + gb->dma.offset] = mmu_read(a);
    if (++gb->dma.offset >= 0xA0) gb->dma.active = false;
  }
  if (gb->dma.starting) {
    gb->dma.src = gb->dma.start_src;
    gb->dma.offset = 0;
    gb->dma.active = true;
    gb->dma.starting = false;
  }
  if (gb->dma.requested) {
    gb->dma.start_src = gb->dma.req_src;
    gb->dma.starting = true;
    gb->dma.requested = false;
  }
}

// sys_step only ever advances in whole M-cycles (multiples of 4 T), so process
// one byte per 4 T-cycles.
void dma_step(int cycles) {
  for (int t = 0; t < cycles; t += 4) dma_tick();
}

// CGB HDMA / GDMA (0xFF51-55).
// Copy one byte source -> VRAM(dest), honoring the active VRAM bank, and advance
// both pointers (dest wraps inside VRAM). The source read uses the normal bus
// (ROM/SRAM/WRAM banking); the VRAM write bypasses the mode-3 lock, as a DMA does.
static void hdma_copy_byte(void) {
  uint8_t  v = mmu_read(gb->hdma.src);
  uint16_t d = (uint16_t)(0x8000 | (gb->hdma.dst & 0x1FFF));
  if (gb->vbk)
    gb->vram1[d - 0x8000] = v;
  else
    gb->memory[d] = v;
  gb->hdma.src++;
  gb->hdma.dst++;
}

// One H-blank's 16-byte block of an active HDMA; clears `active` after the last
// block. Called by the PPU at each mode 3->0 edge (CGB only).
void hdma_hblank(void) {
  if (!gb->hdma.active) return;
  for (int i = 0; i < 16; i++) hdma_copy_byte();
  if (gb->hdma.length == 0)
    gb->hdma.active = false;
  else
    gb->hdma.length--;
}

// M-cycle clock. The CPU is the clock, but it advances the rest of the machine
// *between* its memory accesses, not all at once at instruction end. Each
// cpu_read / cpu_write is one bus M-cycle: tick every subsystem 4 T-cycles, then
// do the (raw, untimed) access, so a register read/write lands on the correct
// sub-instruction cycle. A running tally lets the main loop top up the
// instruction's remaining internal cycles afterward.

static int sync_acc; // T-cycles ticked via cpu_read/cpu_write since last drain

// Per-T-cycle history of the pending interrupt lines (IE & IF & 0x1F), recorded
// after every T-cycle the bus advances. gb->master_t counts T-cycles since
// power-on. The CPU looks back into this ring (mmu_irq_pending_back) to decide
// HALT-wake and interrupt dispatch at a precise sub-M-cycle T-offset instead of
// only at the M-cycle boundary. The ring + counter live in the GB struct (one per
// --split core, and saved in state); this mask must match sizeof gb->pend_ring.
#define PEND_RING_MASK 127u

static uint8_t irq_lines(void) {
  return (uint8_t)(gb->memory[ADDR_IE] & gb->memory[ADDR_IF] & 0x1F);
}

// timer and PPU are independent sub-M-cycle interrupt sources, so sys_step_core ticks
// them one T at a time — IRQ raises land on the exact T and feed the pend ring. They
// touch disjoint state and IF bits, so per-T interleaving is identical to a 4-T block.
// DMA/APU/serial/camera assume 4-T alignment and stay batched once per M-cycle
// (splitting them would double-count). Split out so the write-conflict path can commit
// a register write between two dots (the PPU sees the new value mid-M-cycle).
// s_glitch_arm: tile_sel-glitch pulse armed by an LCDC bit-4 1->0 write (commit stays at
// M-cycle-end, so lcdon/intr_2 are unaffected); active for the next s_glitch_arm dots,
// read by the glitch-gated fetcher. Zero effect unless armed (GB_GLITCH off ->
// byte-identical default path).
static int s_glitch_arm;

static void sys_step_core(int cycles, int *dots) {
  for (int t = 0; t < cycles; t++) {
    timer_tick();
    bool g = s_glitch_arm > 0;
    if (g) {
      ppu_set_tile_sel_glitch(true);
      s_glitch_arm--;
    }
    if (!gb->double_speed || (gb->dot_phase ^= 1)) {
      ppu_step(1);
      (*dots)++;
    }
    if (g) ppu_set_tile_sel_glitch(false);
    gb->pend_ring[gb->master_t & PEND_RING_MASK] = irq_lines();
    gb->master_t++;
  }
}

static void sys_step(int cycles) {
  timer_mcycle_begin();
  int dots = 0; // PPU/APU wall-clock dots advanced this call (== cycles at 1x speed)
  sys_step_core(cycles, &dots);
  dma_step(cycles);
  apu_step(dots); // wall-clock dots, not CPU-T, so pitch/sample-rate hold at 2x speed
  serial_step(cycles);
  camera_step(cycles);
  // Serial (and any other whole-M-cycle source) raises its IRQ here, after the
  // per-T ring was already written, so fold its effect into the last T-cycle slot
  // — the end of the M-cycle is where these sources land (matching the old
  // live-IF read). Without this the serial IRQ is recorded a full M-cycle late.
  if (cycles > 0) gb->pend_ring[(gb->master_t - 1u) & PEND_RING_MASK] = irq_lines();
}

uint8_t mmu_irq_pending_back(int back) {
  return gb->pend_ring[(gb->master_t - 1u - (uint64_t)back) & PEND_RING_MASK];
}

uint8_t cpu_read(uint16_t addr) {
  // The CPU latches the data bus at the *end* of the M-cycle, so advance the rest
  // of the machine through the four T-cycles first, then sample memory. This is
  // what makes the access land on the correct sub-instruction cycle (Mooneye's
  // OAM-DMA-gated timing tests measure exactly this boundary).
  sync_acc += 4;
  sys_step(4);
  return mmu_read(addr);
}

// EXPERIMENTAL (GB_WCONF, default OFF): sub-M-cycle write-commit for LCDC. Instead of
// advancing the PPU a whole M-cycle then writing, advance to dot GB_WCONFDOT, commit, open a
// 1-dot tile_sel-glitch window (only on a bit-4 1->0 write), then advance the rest. Lets the
// v3 fetcher catch the glitch on the exact dot, and tests the "faithful writes remove the
// +8/step-5 compensations" unification hypothesis. Gated so the default v1 path / 89-2 gate
// is byte-identical; sweep with WCONF=1.
static int wconf(void) {
  static int v = -1;
  if (v < 0) {
    const char *e = getenv("GB_WCONF");
    v = e ? atoi(e) : 0;
  }
  return v;
}
static int wconf_dot(void) {
  static int v = -1;
  if (v < 0) {
    const char *e = getenv("GB_WCONFDOT");
    v = e ? atoi(e) : 3;
  }
  return v;
}
// tile_sel-glitch pulse width in dots, armed after an LCDC bit-4 1->0 write. 0 = off; if
// GB_GLITCH is on it defaults to 1 (the faithful 1-dot pulse). GB_GPULSE overrides for sweeps.
static int glitch_pulse(void) {
  static int v = -1;
  if (v < 0) {
    const char *e = getenv("GB_GPULSE");
    v = e ? atoi(e) : (getenv("GB_GLITCH") ? 1 : 0);
  }
  return v;
}
// The registers the mealybug mid-mode-3 tests write — their commit phase is observable in
// the rendered line, so a faithful sub-M-cycle commit (vs the M-cycle-late default) is what
// would remove the +8/step-5 compensations. STAT and IRQ regs are NOT here (the Mooneye
// intr_2/lcdon cluster pins them to the current timing).
static bool wconf_reg(uint16_t a) {
  return a == ADDR_LCDC || a == ADDR_SCX || a == ADDR_SCY || a == ADDR_BGP || a == ADDR_OBP0 ||
         a == ADDR_OBP1;
}

void cpu_write(uint16_t addr, uint8_t val) {
  sync_acc += 4;
  if (wconf() && wconf_reg(addr)) {
    // Commit the write at sub-M-cycle dot wd; the PPU advances per-T around it (DMA/serial
    // stay batched at one whole M-cycle via sys_step_core + a single subsystem call).
    bool tsg = addr == ADDR_LCDC && ((~val & gb->memory[ADDR_LCDC]) & 0x10); // bit 4 1->0
    int  wd = wconf_dot();
    if (wd < 0) wd = 0;
    if (wd > 3) wd = 3;
    timer_mcycle_begin();
    int dots = 0;
    sys_step_core(wd, &dots); // advance to the write's sub-M-cycle dot
    mmu_write(addr, val);     // commit (new value now visible to the PPU)
    if (tsg) ppu_set_tile_sel_glitch(true);
    sys_step_core(1, &dots); // PPU runs 1 dot seeing the new value (+glitch on LCDC)
    if (tsg) ppu_set_tile_sel_glitch(false);
    sys_step_core(3 - wd, &dots); // remainder of the M-cycle
    dma_step(4);
    apu_step(dots);
    serial_step(4);
    camera_step(4);
    gb->pend_ring[(gb->master_t - 1u) & PEND_RING_MASK] = irq_lines();
    return;
  }
  uint8_t old_lcdc = (addr == ADDR_LCDC) ? gb->memory[ADDR_LCDC] : 0;
  sys_step(4);
  mmu_write(addr, val);
  // tile_sel glitch: an LCDC bit-4 1->0 write arms a short glitch pulse on the FOLLOWING
  // dot(s) — the commit stays here at M-cycle-end (lcdon/intr_2 unaffected): write, then
  // advance one dot with the glitch set.
  if (addr == ADDR_LCDC && ((~val & old_lcdc) & 0x10)) s_glitch_arm = glitch_pulse();
  // The write commits at the end of this M-cycle, so any interrupt line it
  // changes (an IF/IE store, or a side-effect IRQ from a STAT/LCDC/DIV/TAC/JOYP
  // write) is visible to the CPU's sample for the very same M-cycle. Re-record
  // the most recent T-cycle slot to fold that in (a read can't move the lines).
  // Only the back-0 slot is updated, so VBlank — which dispatch samples at back-1
  // (one T older) — intentionally does NOT see a write landing in this final T;
  // it reflects the line as it stood a dot earlier, which is the whole point of
  // the per-source VBlank offset (see cpu_handle_interrupts).
  gb->pend_ring[(gb->master_t - 1u) & PEND_RING_MASK] = irq_lines();
}

void cpu_idle(int cycles) {
  sync_acc += cycles;
  sys_step(cycles);
}

int mmu_take_cycles(void) {
  int v = sync_acc;
  sync_acc = 0;
  return v;
}

void mmu_sync(int cycles) { sys_step(cycles); }

// One CPU instruction step, reconciled to an exact machine advance. cpu_step and
// cpu_handle_interrupts tick most subsystems in-line on each bus access (M-cycle
// accuracy); this tops up the small remainder so the per-instruction total still
// advances exactly. Returns the T-cycles run. Shared by all the frame loops.
int cpu_run_one(void) {
  int c = cpu_step();
  if (c <= 0) c = 4; // guard against a zero-cycle step stalling the caller's loop
  c += cpu_handle_interrupts();
  int rem = c - mmu_take_cycles();
  if (rem > 0) mmu_sync(rem);
  return c;
}

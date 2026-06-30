// Leiksveinn GameBoy
#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#define GB_WIDTH  160
#define GB_HEIGHT 144
#define GB_CPU_HZ 4194304 // T-cycles per second
#define GB_FPS    59.7275 // DMG refresh rate
extern const uint32_t DMG_PALETTE[4];

// Interrupt bit positions (shared by IE 0xFFFF and IF 0xFF0F)
enum {
  INT_VBLANK = 0,
  INT_LCD = 1, // LCD STAT
  INT_TIMER = 2,
  INT_SERIAL = 3,
  INT_JOYPAD = 4,
};

// Hardware register addresses
#define ADDR_JOYP 0xFF00 // joypad: row select (out) + button matrix (in)
#define ADDR_SB   0xFF01 // serial transfer data
#define ADDR_SC   0xFF02 // serial transfer control
#define ADDR_DIV  0xFF04 // divider: high byte of the free-running 16-bit counter
#define ADDR_TIMA 0xFF05 // timer counter (increments at the TAC-selected rate)
#define ADDR_TMA  0xFF06 // timer modulo: value TIMA reloads to on overflow
#define ADDR_TAC  0xFF07 // timer control: enable bit + input-clock select
#define ADDR_IF   0xFF0F // interrupt flags (pending requests; see INT_*)
#define ADDR_LCDC 0xFF40 // LCD control: enable, tile/map select, sprite size, window
#define ADDR_STAT 0xFF41 // LCD status: mode (0-3), LYC=LY flag, STAT IRQ selects
#define ADDR_SCY  0xFF42 // background scroll Y
#define ADDR_SCX  0xFF43 // background scroll X
#define ADDR_LY   0xFF44 // current scanline (0-153; 144-153 are VBlank), read-only
#define ADDR_LYC  0xFF45 // LY compare: raises the coincidence flag/IRQ when LY==LYC
#define ADDR_DMA  0xFF46 // OAM DMA start: source page (value<<8); copies 160 bytes
#define ADDR_BGP  0xFF47 // background palette: 4 shades packed 2 bits each
#define ADDR_OBP0 0xFF48 // sprite palette 0 (color 0 is transparent)
#define ADDR_OBP1 0xFF49 // sprite palette 1
#define ADDR_WY   0xFF4A // window top-left Y
#define ADDR_WX   0xFF4B // window top-left X (minus 7)
#define ADDR_BOOT 0xFF50 // boot ROM disable (write any value to unmap it)

// CGB-only registers.
#define ADDR_KEY1  0xFF4D // double-speed: bit 7 current speed, bit 0 switch armed
#define ADDR_VBK   0xFF4F // VRAM bank select (bit 0)
#define ADDR_HDMA1 0xFF51 // HDMA source high
#define ADDR_HDMA2 0xFF52 // HDMA source low
#define ADDR_HDMA3 0xFF53 // HDMA dest high
#define ADDR_HDMA4 0xFF54 // HDMA dest low
#define ADDR_HDMA5 0xFF55 // HDMA length / mode / start
#define ADDR_RP    0xFF56 // infrared port
#define ADDR_BCPS  0xFF68 // BG palette index + auto-increment
#define ADDR_BCPD  0xFF69 // BG palette data
#define ADDR_OCPS  0xFF6A // OBJ palette index + auto-increment
#define ADDR_OCPD  0xFF6B // OBJ palette data
#define ADDR_OPRI  0xFF6C // object priority mode (0 = X-coord, 1 = OAM index)
#define ADDR_SVBK  0xFF70 // WRAM bank select (bits 0-2)
#define ADDR_PCM12 0xFF76 // CH1/CH2 PCM amplitudes (read-only)
#define ADDR_PCM34 0xFF77 // CH3/CH4 PCM amplitudes (read-only)
#define ADDR_IE    0xFFFF // interrupt enable (per-source mask; see INT_*)

// Sound registers (APU).
#define ADDR_NR10 0xFF10 // ch1 sweep
#define ADDR_NR11 0xFF11 // ch1 length / duty
#define ADDR_NR12 0xFF12 // ch1 volume / envelope
#define ADDR_NR13 0xFF13 // ch1 frequency low
#define ADDR_NR14 0xFF14 // ch1 frequency high / control
#define ADDR_NR21 0xFF16 // ch2 length / duty
#define ADDR_NR22 0xFF17 // ch2 volume / envelope
#define ADDR_NR23 0xFF18 // ch2 frequency low
#define ADDR_NR24 0xFF19 // ch2 frequency high / control
#define ADDR_NR30 0xFF1A // ch3 DAC power
#define ADDR_NR31 0xFF1B // ch3 length
#define ADDR_NR32 0xFF1C // ch3 output level
#define ADDR_NR33 0xFF1D // ch3 frequency low
#define ADDR_NR34 0xFF1E // ch3 frequency high / control
#define ADDR_NR41 0xFF20 // ch4 length
#define ADDR_NR42 0xFF21 // ch4 volume / envelope
#define ADDR_NR43 0xFF22 // ch4 polynomial (noise) counter
#define ADDR_NR44 0xFF23 // ch4 control
#define ADDR_NR50 0xFF24 // master volume
#define ADDR_NR51 0xFF25 // panning
#define ADDR_NR52 0xFF26 // power / status
#define ADDR_WAVE 0xFF30 // ch3 wave RAM (0xFF30-0xFF3F)

// Logical buttons, used to index gb.buttons[] (true = pressed)
enum { BTN_RIGHT, BTN_LEFT, BTN_UP, BTN_DOWN, BTN_A, BTN_B, BTN_SELECT, BTN_START, BTN_COUNT };

// Channel 1 and 2.
typedef struct {
  bool     enabled;    // produces sound (cleared by length expiry / DAC off)
  bool     dac_on;     // NRx2 upper 5 bits nonzero
  int      freq_timer; // T-cycles until the next duty step
  uint8_t  duty_pos;   // position 0-7 in the duty pattern
  int      length;     // length counter; disables the channel at 0
  uint8_t  volume;     // current envelope volume, 0-15
  int      env_timer;  // frame-seq ticks until the next envelope step
  bool     sweep_on;   // channel 1: sweep unit active
  int      sweep_timer;
  uint16_t sweep_freq;     // channel 1: shadow frequency
  bool     sweep_neg_used; // ch1: a calc ran in negate mode since the last trigger
} SquareChannel;

// Channel 3.
typedef struct {
  bool     enabled;
  bool     dac_on; // NR30 bit 7
  int      freq_timer;
  uint8_t  position; // 0-31 sample index
  int      length;
  uint8_t  sample; // current 4-bit sample
  // DMG wave-RAM CPU-access window history: for each T the channel runs, the byte
  // index it exposes (position>>1) or 0xFF when closed. apu_wave_read/write and the
  // trigger-corruption quirk sample this at the access's true sub-M-cycle phase.
  uint8_t  acc_ring[32];
  uint64_t acc_t;    // T-cycles the channel has run (ring write index)
  int      acc_open; // T-cycles the access window stays open after a fetch
} WaveChannel;

// Channel 4: noise from a 15-bit LFSR.
typedef struct {
  bool     enabled;
  bool     dac_on;
  int      freq_timer;
  int      length;
  uint8_t  volume;
  int      env_timer;
  uint16_t lfsr;
} NoiseChannel;

// Hardware model, fixed at power-on. CGB/AGB have the color hardware (VRAM/WRAM
// banking, palettes, double-speed, HDMA); AGB differs only in a few quirks (post-boot
// B=0x01, OBJ/PCM). DMG/MGB/SGB are monochrome. This is the machine identity; render
// mode and KEY1 speed are separate runtime fields below. "AGB" = a Game Boy Advance in
// GB/GBC-compatible mode (this is a GB/GBC emulator, not a native ARM7 GBA emulator).
typedef enum {
  MODEL_DMG = 0, // original Game Boy (DMG-01), revisions A-C
  MODEL_DMG0,    // earliest DMG revision (distinct post-boot register state)
  MODEL_MGB,     // Game Boy Pocket
  MODEL_SGB,     // Super Game Boy
  MODEL_SGB2,    // Super Game Boy 2
  MODEL_CGB,     // Game Boy Color (revisions A-E)
  MODEL_AGB,     // Game Boy Advance (GB/GBC-compatible mode)
  MODEL_CGB0,    // earliest CGB revision (distinct post-boot divider only)
} GBModel;

typedef enum {
  RENDER_DMG = 0,    // monochrome DMG/MGB/SGB hardware (DMG palette)
  RENDER_CGB_COMPAT, // DMG cart on CGB hardware (BGP/OBP shade via compat palette RAM)
  RENDER_CGB_COLOR,  // CGB-enhanced cart on CGB hardware (8 BG / 8 OBJ palettes)
} RenderMode;

typedef struct {
  // CPU (SM83)
  struct {
    struct {
      uint8_t a, f, b, c, d, e, h, l;
    } regs;
    uint16_t pc, sp;
    bool     ime;       // Interrupt Master Enable
    uint8_t  ime_delay; // EI takes effect after the following instruction
    bool     halted;
    bool     halt_bug; // HALT with IME=0 and a pending IRQ: next fetch reads PC twice
  } cpu;

  uint8_t memory[0x10000];

  // CGB banked memory (only live when gb_is_cgb()). Bank 0 of VRAM and WRAM stays in
  // `memory` above so the DMG path is untouched; these hold the extra banks. The PPU
  // reads VRAM directly, so it and the MMU both go through vram_bank() to agree.
  uint8_t vram1[0x2000];   // VRAM bank 1 (mapped at 0x8000-0x9FFF when VBK=1)
  uint8_t wram[8][0x1000]; // WRAM banks; 0xD000-0xDFFF selects 1..7 (0 -> 1), bank 0 = memory
  uint8_t vbk;             // VBK  (0xFF4F) bit 0: active VRAM bank
  uint8_t svbk;            // SVBK (0xFF70) bits 0-2: active WRAM bank (0 reads as 1)

  // Cartridge.
  struct {
    uint8_t *rom;
    uint32_t rom_size;
    uint8_t *eram;
    uint32_t eram_size;
    uint8_t  type;        // header byte 0x0147
    uint8_t  cgb_flag;    // header byte 0x0143 (0x80 = CGB-enhanced, 0xC0 = CGB-only)
    bool     has_battery; // SRAM/RTC is battery-backed (persisted to <rom>.sav)
    bool     is_mmm01;    // detected MMM01 metamapper (from the last-bank header)
    bool     multicart;   // detected MBC1M wiring: BANK1 is 4 bits, BANK2 picks 1 of 4 games
    char     save_path[1024];

    // Active banking, shared by every mapper.
    uint16_t rom_bank;  // active bank at 0x4000-0x7FFF (u16 for MBC5's 9-bit bank)
    uint16_t rom_bank0; // bank at 0x0000-0x3FFF (0 except MBC1 mode 1 on big ROMs)
    uint8_t  ram_bank;  // active external-RAM bank
    bool     ram_enabled;

    union {
      struct {
        uint8_t mode;    // 0 = ROM banking mode, 1 = RAM banking mode
        uint8_t bank_lo; // 0x2000-0x3FFF register: low 5 ROM-bank bits (raw)
        uint8_t bank_hi; // 0x4000-0x5FFF register: 2 bits — ROM hi / RAM bank
      } mbc1;
      struct {
        uint8_t map;            // 0x4000-0x5FFF reg: 0x00-0x03 RAM bank, 0x08-0x0C RTC reg
        uint8_t rtc[5];         // live RTC: secs, mins, hours, day-lo, day-hi(+halt/carry)
        uint8_t rtc_latched[5]; // snapshot copied on the 0->1 latch write; what reads return
        uint8_t rtc_latch;      // last value written to 0x6000-0x7FFF (for 0->1 edge detect)
        int64_t rtc_base;       // wall-clock unix seconds the live RTC last advanced from
      } mbc3;
      struct {
        uint16_t bank;   // raw 9-bit ROM bank (lo 8 bits + 1 hi bit), pre-mask
        bool     rumble; // rumble motor (bit 3 of the RAM-bank reg; stored, not actuated)
      } mbc5;
      // MMM01 metamapper: boots "unmapped" running a menu from the last 32 KiB, then
      // the menu sets these game-select latches and flips `mapped` to emulate an MBC1
      // over the chosen game's slice of the ROM.
      struct {
        bool    mapped;    // false = unmapped (menu), true = a game is mapped in
        uint8_t romb_lo;   // ROM bank, low 5 bits (the MBC1-equivalent register)
        uint8_t romb_mid;  // ROM bank bits 6-5 (game select; unmapped-only)
        uint8_t romb_hi;   // ROM bank bits 8-7 (game select; unmapped-only)
        uint8_t romb_mask; // write-lock mask over romb_lo (bit 0 always 0)
        uint8_t ramb_lo;   // RAM bank, low 2 bits (MBC1-equivalent)
        uint8_t ramb_hi;   // RAM bank high 2 bits (game select; unmapped-only)
        uint8_t ramb_mask; // write-lock mask over ramb_lo
        uint8_t mode;      // MBC1 mode-select bit
        bool    mode_lock; // when set, mode-select writes are ignored
        bool    mux;       // multiplex: swap romb_mid <-> ramb_lo for big ROMs
      } mmm01;
      // HuC3 (Hudson): MBC3-like banking plus an RTC/IR microcontroller behind a
      // register mux at 0xA000, selected by the low nybble written to 0x0000-0x1FFF
      // ($0/$A=RAM, $B=RTC command, $C=RTC read, $D=status, $E=IR). The RTC is a flat
      // register file addressed a nybble at a time by access_index; each $B write is
      // one command. Minutes live at index 0-2, days at 3-6 (little-endian nybbles),
      // the event/alarm time at 0x58-0x5E, its enable at 0x5F.
      struct {
        uint8_t  mode;          // which 0xA000 function is selected
        uint8_t  access_index;  // pointer into the RTC register file
        uint8_t  access_flags;  // last $6 command's flags (2 => $C read returns 1, a poll)
        uint8_t  read;          // latched nybble from the last $1 read command
        uint16_t minutes;       // minute-of-day counter (0..1439)
        uint16_t days;          // day counter
        uint16_t alarm_minutes; // event/alarm time, battery-backed and game-managed
        uint16_t alarm_days;
        bool     alarm_enabled;
        int64_t  base; // wall-clock unix second the minute counter last advanced from
      } huc3;
      // HuC1 (type 0xFF): MBC1-like, but 0x0000-0x1FFF selects IR mode ($0E) which
      // maps the 0xA000 window to the infrared port instead of cart RAM (RAM is
      // always accessible otherwise).
      struct {
        bool ir_mode;
      } huc1;
      // TAMA5 (Bandai): a register-select mailbox at 0xA000 (data nybble) / 0xA001
      // (register number) fronting a 4-bit MCU (TAMA6) and a TC8521 RTC. Two nybble
      // registers form the ROM bank; 32 bytes of SRAM and the BCD calendar RTC are
      // reached by loading address/data registers and pulsing register 7.
      struct {
        uint8_t reg;        // register selected by the last 0xA001 write
        uint8_t regs[8];    // the eight nybble registers (BANK_LO..ADDR_LO)
        bool    disabled;   // RTC clock halted (timer disabled)
        uint8_t rtc[4][16]; // RTC MCU pages 0=timer 1=alarm 2=free0 3=free1 (BCD nybbles)
        int64_t base;       // wall-clock unix seconds the RTC was last latched from
      } tama5;
      // Game Boy Camera (MAC-GBD): MBC3-like banking plus the M64282FP image sensor.
      // The 0xA000 window shows either cart RAM or the camera register file, chosen
      // by bit 4 of the 0x4000-0x5FFF write. A capture runs for clocks_left T-cycles,
      // during which A000 bit 0 reads 1 (busy) and RAM reads return 0.
      struct {
        bool    selected;    // 0xA000 window exposes the camera registers, not RAM
        uint8_t reg[0x36];   // A000 trigger + A001-A005 config + A006-A035 dither matrix
        bool    capturing;   // a capture is in progress
        int     clocks_left; // T-cycles until the capture finishes
      } camera;
    };
  } cart;

  // Timer (DIV / TIMA / TMA / TAC)
  struct {
    uint16_t div_counter;  // internal divider; DIV (0xFF04) is its high 8 bits
    bool     prev_bit;     // previous edge-detector input (selected DIV bit & TAC enable)
    int      reload_delay; // T-cycles until TIMA reloads from TMA after overflow (0 = idle)
  } timer;

  // PPU — dot-driven pixel FIFO. Mode 2 scans OAM; mode 3 runs the BG/window fetcher
  // into an 8-pixel FIFO, mixes sprites, and shifts one pixel/dot to the framebuffer,
  // so mode-3 length varies with SCX, sprites, and the window.
  struct {
    int      dots;                             // dots elapsed in the current scanline
    uint8_t  mode;                             // 0=HBlank 1=VBlank 2=OAM 3=PixelTransfer
    uint32_t framebuffer[GB_HEIGHT][GB_WIDTH]; // 0x00RRGGBB
    bool     frame_ready;                      // a frame finished rasterizing
    int      window_line;    // window's internal line counter (advances only when drawn)
    bool     stat_line_prev; // previous STAT IRQ line level (for rising-edge detection)
    bool     lcd_on;         // tracks LCDC bit 7 to detect on/off transitions
    bool     frame_discard;  // the first frame after LCD-enable is fetched but not shown

    // The mode bits read back from STAT lag the internal mode (used for IRQs) by a
    // few dots on hardware. mode_hist is a per-dot ring of recent internal modes;
    // CPU reads see the entry from STAT_MODE_LAG dots ago.
    uint8_t  mode_hist[16];
    unsigned mode_hist_pos;

    // CPU reads of LY also lag: a read whose M-cycle ends exactly on the line
    // boundary still sees the pre-increment line. ly_visible captures LY at the
    // start of each dot, so the increment becomes visible one dot later. The
    // internal LY (gb->memory[ADDR_LY]) keeps the true edge for LYC=LY and IRQs.
    uint8_t ly_visible;

    // The LY=LYC coincidence flag (and its STAT IRQ) update a few dots after LY
    // itself changes, so the readable LY can already show the new line while the
    // coincidence bit still reflects the previous one. ly_hist is a per-dot ring of
    // recent LY values; the comparison uses the entry from COINC_LAG dots ago.
    uint8_t ly_hist[16];

    // Mode 2: the up-to-10 sprites covering this line, in OAM order.
    struct {
      uint8_t y, x, tile, attr;
    } scan[10];
    int scan_count;

    // Mode 3: pixel-transfer / fetcher state, all reset at the mode 2->3 edge.
    int     lx;                    // next screen X to output (mode 3 ends at 160)
    int     warmup;                // initial fetch delay before the first pixel shifts out
    int     fetch_step;            // 0..7 background-fetcher sub-cycle (2 dots per stage)
    int     fetch_x;               // tile-column counter along the line
    uint8_t fetch_lo, fetch_hi;    // tile-data bytes latched mid-fetch
    uint8_t fetch_idx, fetch_attr; // tile number + CGB attr, latched at the tile-number fetch stage
    int     fetch_py;      // (so a mid-line SCX/SCY/map write takes effect at the next tile)
    int     discard;       // SCX&7 background pixels still to drop (fine scroll)
    bool    win_active;    // currently fetching from the window map
    bool    win_triggered; // the window has fired on this line (advances window_line)
    int     window_tile_x; // window's own tile-column counter (0 at each window trigger)
    uint8_t bg_fifo[8];    // background FIFO: color ids 0..3, [0] = next out
    int     bg_len;        // background FIFO fill (0..8)
    uint8_t obj_col[8];    // sprite FIFO color ids (0 = transparent), aligned to bg_fifo[0]
    uint8_t obj_pal[8];    // sprite FIFO palette select (DMG: OBP0/1; CGB: palette 0-7)
    uint8_t obj_pri[8];    // sprite FIFO priority (1 = behind non-zero BG)
    uint8_t obj_src[8];    // scan[] index owning each slot (0xFF = empty); for OBJ-OBJ priority
    int     obj_fetch;     // dots left in the in-progress sprite fetch (0 = none)
    int     obj_idx;       // scan[] index of the sprite currently being fetched
    uint16_t obj_done;     // bitmask of scan[] sprites already fetched
    int      last_obj_x;   // OAM x of the last sprite fetched (-1 = none yet this line)

    // CGB color (used only when gb->cgb_mode). Palette RAM is raw bytes (LE BGR555),
    // matching the BCPD/OCPD data ports; bg_attr parallels bg_fifo, carrying each BG
    // pixel's palette (bits 0-2) and master-priority bit (bit 7) from the tile attr.
    uint8_t bg_pal[64];      // 8 BG palettes x 4 colors x 2 bytes
    uint8_t obj_pal_ram[64]; // 8 OBJ palettes (obj_pal[] above is the per-slot FIFO)
    uint8_t bcps, ocps;      // BCPS/OCPS: palette index + auto-increment (bit 7)
    uint8_t opri;            // OPRI (0xFF6C): 0 = X-coord priority, 1 = OAM-index
    uint8_t bg_attr[8];      // per-pixel BG tile attribute, parallels bg_fifo

    // Compose-delay queue: the shifter/fetcher/mode machine run at hardware dot
    // timing, but the final BG/OBJ mix + palette lookup (which reads the OUTPUT-stage
    // registers BGP/OBP/LCDC-bit0/CGB-palettes) is held OUTPUT_DELAY dots, so a mid-mode-3
    // write to those lands on the correct pixel (mealybug m3_bgp/bg_en). Each popped
    // pixel's raw operands are queued here and composed when it falls due. lx is the
    // screen column; only color/palette is delayed, never geometry.
    struct {
      int     lx, ttl;
      uint8_t bg, bg_at, obj, obj_pal, obj_pri;
    } cq[16];
    int cq_head, cq_count; // ring head + fill

    // PPU v3 (GB_PPU_V3): a re-phased mode-3 — a 2-dot-per-stage fetcher with per-stage
    // register sampling + position_in_line render-time scroll, the re-phasing the v1 path
    // cannot host. WIP, flag-gated (v1 stays the default). Reuses lx (lcd x), fetch_step
    // (fetcher state), fetch_idx/attr (current tile), fetch_lo/hi (tile data), and
    // bg_fifo/bg_len/bg_attr (BG FIFO) from above.
    struct {
      int      position_in_line; // signed scroll counter, starts -16
      uint16_t tile_index_addr;  // tile-index map address (latched at GET_TILE_T1)
      uint16_t tile_data_addr;   // tile-data address (latched at LOWER_T1/HIGH_T1)
      bool     last_tileset;     // LCDC bit 4 sampled at the data-fetch stage (for the glitch)
      bool     frac_scroll;      // line has fractional (SCX&7) scrolling
    } v3;
  } ppu;

  // OAM DMA — cycle-exact: one byte is copied to OAM per M-cycle (160 total),
  // behind a short startup pipeline so a write to FF46 takes effect a couple of
  // M-cycles later and a write mid-transfer cleanly restarts the copy. OAM is
  // locked to the CPU (reads 0xFF, writes dropped) while a transfer is in flight.
  struct {
    uint16_t src;       // active transfer's source base (high byte << 8)
    int      offset;    // next OAM byte to copy, 0..160 (160 = complete/idle)
    bool     active;    // a transfer is copying this M-cycle (OAM locked)
    uint16_t start_src; // source queued in the 'starting' pipeline stage
    bool     starting;  // promotes to active next M-cycle (also locks OAM)
    uint16_t req_src;   // source latched by the most recent FF46 write
    bool     requested; // an FF46 write awaiting promotion to 'starting'
  } dma;

  // CGB HDMA / GDMA (0xFF51-55): VRAM block copy. src/dst are the running pointers
  // (dst held as a 0x0000-0x1FFF VRAM offset), length is the remaining 16-byte
  // blocks minus one (the FF55 form), active flags an in-progress H-blank transfer.
  struct {
    uint16_t src, dst;
    uint8_t  length;
    bool     active;
  } hdma;

  // Serial link
  struct {
    bool active;    // SC bit 7 latched: a transfer is in progress
    int  bits_left; // serial-clock edges left to finish the byte (master only)
    bool clk_prev;  // last sampled div_counter bit 8, for falling-edge detection
  } serial;

  // Boot ROM (optional; loaded with --boot). The DMG/MGB boot is 256 bytes; the CGB
  // boot is 2304 (0x900) and overlays 0x0000-0x00FF plus 0x0200-0x08FF, leaving the
  // cart header at 0x0100-0x01FF visible (that is how it reads the title to pick a
  // DMG-compat palette). `size` records which was loaded so the MMU overlay matches.
  struct {
    bool     active;
    uint16_t size; // bytes loaded: 0x100 (DMG) or 0x900 (CGB)
    uint8_t  rom[0x900];
  } boot;

  // Joypad
  struct {
    bool    buttons[BTN_COUNT];
    uint8_t prev; // previous selected-line nibble, for joypad-IRQ edge detection
  } joypad;

  // APU
  struct {
    double        sample_accum;       // fractional CPU→44.1kHz resample accumulator
    int           frame_seq_step;     // 0..7 frame-sequencer phase
    bool          frame_seq_div_prev; // last DIV bit-12 level (FS clocks on its fall)
    SquareChannel ch1, ch2;           // ch1 has frequency sweep
    WaveChannel   ch3;
    NoiseChannel  ch4;
    float         buffer[4096]; // interleaved-stereo samples awaiting the host sink
    int           len;
  } apu;

  // Per-T interrupt-line history: IE & IF & 0x1F sampled after every T-cycle the
  // bus advances (mmu.c). The CPU reads it back at each interrupt source's true
  // sub-M-cycle dot. Lives in the struct (not a file-static) so the two --split
  // cores keep separate histories and a save state restores it bit-exactly.
  uint8_t  pend_ring[128]; // indexed by master_t & 127 (see PEND_RING_MASK in mmu.c)
  uint64_t master_t;       // T-cycles the bus has advanced since power-on

  GBModel    model;
  bool       cgb_mode;     // rendering in CGB color (false = DMG-compat on CGB hardware)
  RenderMode render_mode;  // pixel-compose mode, derived from model + cart flag (gb_resolve_render)
  bool       double_speed; // KEY1 bit 7: CPU / timer / serial / DMA run at 2x
  bool       speed_switch; // KEY1 bit 0: a speed switch is armed (performed by the next STOP)
  bool       dot_phase;    // double-speed PPU/APU dot decimator (one dot per two CPU T-cycles)

  bool running;
  bool serial_log; // host option: echo link-port serial output to stdout (--serial)
} GB;

extern GB   gb_cores[2];  // the two emulator cores (only [0] used in single-player)
extern GB  *gb;           // points at the active core
extern bool link_enabled; // true in --split mode: the two cores' serial ports are wired together

// Hardware-model preference (a launch option; resolved against the cart's CGB flag
// at load time into GB.model). AUTO picks CGB when the cart advertises CGB support.
enum {
  MODEL_PREF_AUTO = 0,
  MODEL_PREF_DMG,
  MODEL_PREF_DMG0,
  MODEL_PREF_MGB,
  MODEL_PREF_SGB,
  MODEL_PREF_SGB2,
  MODEL_PREF_CGB,
  MODEL_PREF_CGB0,
  MODEL_PREF_AGB,
};

// Host configuration loaded from gb.conf (see config.c). Kept separate from the
// machine state: these are launch options, not hardware.
typedef struct {
  uint32_t keymap[BTN_COUNT];       // SDL_Keycode bound to each logical button (single-player)
  uint32_t keymap_p1[BTN_COUNT];    // --split: player 1 (left screen)
  uint32_t keymap_p2[BTN_COUNT];    // --split: player 2 (right screen)
  uint32_t quit;                    // SDL_Keycode that quits the emulator
  uint32_t fps_key;                 // toggles the on-screen FPS counter
  uint32_t turbo_key;               // hold to fast-forward to turbo_speed
  uint32_t save_key;                // write a full save state
  uint32_t load_key;                // restore the last save state
  uint32_t autoload_key;            // restore the autosave (written on reset/quit)
  uint32_t screenshot_key;          // save the current screen to a BMP
  uint32_t reset_key;               // reset the machine (power-on, keeps battery SRAM)
  uint32_t fullscreen_key;          // toggle fullscreen (centered at scale, black borders)
  uint32_t mute_key;                // toggle audio mute (shows a MUTE overlay)
  uint32_t pause_key;               // pause/resume emulation (dims the screen, shows PAUSE)
  int      turbo_speed;             // emulation multiplier while turbo is held
  int      scale;                   // window scale factor
  int      model_pref;              // hardware preference: MODEL_PREF_* (auto/dmg/cgb/agb)
  char     boot_path[1024];         // DMG boot ROM path ("" = none)
  char     battery_folder[1024];    // folder for .sav files ("" = next to the ROM)
  char     save_folder[1024];       // folder for save-state files ("" = next to the ROM)
  char     screenshot_folder[1024]; // folder for screenshots ("" = next to the ROM)
} Config;

// 16-bit register-pair access (F's low nibble is always zero)
static inline uint16_t gb_af(void) {
  return ((uint16_t)gb->cpu.regs.a << 8) | (gb->cpu.regs.f & 0xF0);
}
static inline uint16_t gb_bc(void) { return ((uint16_t)gb->cpu.regs.b << 8) | gb->cpu.regs.c; }
static inline uint16_t gb_de(void) { return ((uint16_t)gb->cpu.regs.d << 8) | gb->cpu.regs.e; }
static inline uint16_t gb_hl(void) { return ((uint16_t)gb->cpu.regs.h << 8) | gb->cpu.regs.l; }
static inline void     gb_set_af(uint16_t v) {
  gb->cpu.regs.a = v >> 8;
  gb->cpu.regs.f = v & 0xF0;
}
static inline void gb_set_bc(uint16_t v) {
  gb->cpu.regs.b = v >> 8;
  gb->cpu.regs.c = v & 0xFF;
}
static inline void gb_set_de(uint16_t v) {
  gb->cpu.regs.d = v >> 8;
  gb->cpu.regs.e = v & 0xFF;
}
static inline void gb_set_hl(uint16_t v) {
  gb->cpu.regs.h = v >> 8;
  gb->cpu.regs.l = v & 0xFF;
}

// True when the active machine has CGB color hardware (CGB or AGB). The hot paths
// (MMU banking, I/O register dispatch, PPU) gate on this; it is false on DMG/MGB/SGB
// so those paths stay byte-identical to the DMG build.
static inline bool gb_is_cgb(void) {
  return gb->model == MODEL_CGB || gb->model == MODEL_AGB || gb->model == MODEL_CGB0;
}

// Module interface

// cpu.c
void cpu_init_postboot(void); // set registers to their post-boot state
int  cpu_step(void);          // execute one instruction; return T-cycles spent
void cpu_request_interrupt(int bit);
int  cpu_handle_interrupts(void); // service a pending IRQ; return T-cycles or 0

// mmu.c — raw system-bus access (no timing side-effects). Used for internal
// peeks (interrupt IE/IF checks, OAM-DMA copy) and by components themselves.
uint8_t mmu_read(uint16_t addr);
void    mmu_write(uint16_t addr, uint8_t val);
// mmu.c — recompute cgb_mode and render_mode from gb->model and the cart's CGB
// flag. Call after the model and cart.cgb_flag are set (load, reset, state restore).
void    gb_resolve_render(void);

// mmu.c — the CPU's timed bus accesses. Each is one M-cycle: it advances the
// timer/PPU/DMA/APU by 4 T-cycles (so memory lands on the correct sub-
// instruction cycle — M-cycle accuracy) and then performs the raw access.
uint8_t cpu_read(uint16_t addr);
void    cpu_write(uint16_t addr, uint8_t val);
// mmu.c — T-cycles synced via cpu_read/cpu_write since the last call (resets the
// running tally). The main loop applies any leftover internal cycles with mmu_sync.
int     mmu_take_cycles(void);
void    mmu_sync(int cycles); // advance the subsystems by `cycles` (no tally)
// mmu.c — interrupts (IE & IF & 0x1F) that were pending `back` T-cycles ago, from
// a per-T history the bus records as it advances (back=0 is the most recent
// T-cycle). Lets interrupt dispatch sample the pending lines at a precise point
// inside an instruction rather than only at the M-cycle boundary.
uint8_t mmu_irq_pending_back(int back);
// mmu.c — an internal CPU delay M-cycle (no bus access). The CPU calls this to
// place a processing cycle that falls *before* a later memory access (e.g. the
// idle cycle of PUSH/CALL/RST before the stack writes), so that write lands on
// the right T-cycle. Counts toward the running tally like a real access would.
void    cpu_idle(int cycles);
// mmu.c — run one CPU instruction plus any interrupt dispatch, advancing the rest
// of the machine by exactly the cycles it took; returns those T-cycles. The
// frontends' frame loops call this (it ties cpu_step + interrupt servicing +
// leftover-cycle sync together so none of them drift).
int     cpu_run_one(void);

// cartridge.c
bool    cart_load(const char *path, const char *battery_folder); // folder "" = beside ROM
void    rom_asset_base(char *out, size_t n, const char *path);   // strips a trailing ".zip"
void    cart_reset(void); // MBC registers back to power-on (keeps ROM/SRAM buffers)
void    cart_free(void);
uint8_t cart_read(uint16_t addr); // 0x0000-0x7FFF and 0xA000-0xBFFF
void    cart_write(uint16_t addr, uint8_t val);
void    cart_save_sram(void);
bool    cart_type_supported(uint8_t type); // false => flat fallback, only bank 0/1 work
void    make_dirs(const char *path);       // mkdir -p (shared by cart_load and the host)

// camera.c — Game Boy Camera (MAC-GBD) M64282FP sensor
void camera_capture(void);    // run the sensor pipeline into cart RAM bank 0 @ 0x100
void camera_step(int cycles); // tick down the capture-busy window

// printer.c — Game Boy Printer attached to the link port (single-player only)
void        printer_reset(void);
uint8_t     printer_exchange(uint8_t out); // feed one serial byte, return the reply
extern bool printer_enabled;               // host option: emulate a printer (--printer)

// timer.c
void timer_mcycle_begin(void);      // clear the per-M-cycle TIMA-reload mark
void timer_tick(void);              // advance the divider by one T-cycle
void timer_write_div(void);         // MMU hook: a write to DIV resets the divider
void timer_write_tac(uint8_t val);  // MMU hook: a write to TAC can glitch the timer
void timer_write_tima(uint8_t val); // MMU hook: a write on the reload cycle is ignored
void timer_write_tma(uint8_t val);  // MMU hook: a write on the reload cycle feeds TIMA

// ppu.c
void ppu_step(int cycles);
void ppu_write_stat(uint8_t val);     // MMU hook: STAT write (carries the DMG IRQ glitch)
bool ppu_oam_blocked(void);           // MMU hook: OAM reads return 0xFF during modes 2-3
bool ppu_vram_blocked(void);          // MMU hook: VRAM reads return 0xFF during mode 3
bool ppu_oam_write_blocked(void);     // MMU hook: OAM writes drop on live mode 2-3 (at commit dot)
bool ppu_vram_write_blocked(void);    // MMU hook: VRAM writes drop on live mode 3 (at commit dot)
void ppu_lcd_enable_check(void);      // MMU hook: LCD 0->1 enable may fire a STAT IRQ
void ppu_set_tile_sel_glitch(bool v); // MMU hook: 1-dot tile_sel-glitch window (v3)

// mmu.c — OAM DMA progress (counts down the transfer's busy window)
void dma_step(int cycles);
// mmu.c — CGB H-blank HDMA: copy one 16-byte block, called by the PPU at each
// mode 3->0 edge while a transfer is active (no-op on DMG / when inactive).
void hdma_hblank(void);
// serial.c — advance an in-progress serial transfer; the master core clocks the
// byte and exchanges it with the peer core (or 0xFF if no cable is connected)
void serial_step(int cycles);
// mmu.c — re-evaluate the joypad lines and raise INT_JOYPAD on a press edge
void joypad_refresh(void);

// apu.c
bool    apu_init(void);
void    apu_step(int cycles);
void    apu_write(uint16_t addr, uint8_t val);      // MMU hook for sound-register side effects
void    apu_frame_seq_clock(void);                  // timer hook: one 512 Hz frame-seq step
uint8_t apu_wave_read(uint16_t addr);               // MMU hook: wave-RAM read (DMG access window)
void    apu_wave_write(uint16_t addr, uint8_t val); // MMU hook: wave-RAM write
void    apu_mix_flush(void); // --split: mix both cores (P1->left, P2->right) and queue once

// Platform audio sink. The core (apu.c) generates samples and hands them to the
// active frontend through these; each frontend (SDL native, web) implements them.
// plat_audio_init returns false when no audio is available (the core then stays
// silent); count is a number of interleaved-stereo floats.
bool plat_audio_init(void);
void plat_audio_push(const float *samples, int count);

// Platform camera source for the Game Boy Camera. The core asks the frontend to
// fill a width*height row-major 8-bit grayscale buffer (the M64282FP sensor image).
// Returning false means no camera is available; the core then synthesizes a frame.
bool plat_camera_capture(uint8_t *gray, int width, int height);
// Platform sink for a finished Game Boy Printer job: a w*h framebuffer of 0x00RRGGBB
// pixels. The native frontend writes a BMP; the web frontend offers a download.
void plat_printer_output(const uint32_t *pixels, int width, int height);

// config.c
void config_defaults(Config *c);               // populate with built-in defaults
bool config_load(Config *c, const char *path); // overlay a gb.conf; false if absent

// state.c — full-machine save/restore (serializes the entire GB to a file)
bool state_save(const char *path); // false on write error
bool state_load(const char *path); // false if absent or not a state for this ROM

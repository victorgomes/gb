// cartridge.c — ROM loading, header parsing, and MBC bank switching.
//
// Each cartridge family is a Mapper: a vtable of read/write (and optional
// reset/save/load) installed by select_mapper() at load time; cart_read /
// cart_write dispatch through it instead of re-checking the type per access. A
// shared base layer (rom_read / eram_read / eram_write + bank-mask helpers) keeps
// each mapper small; only the exotic carts (MMM01, HuC1/3, TAMA5, Camera) carry
// their own banking logic.
#include "gb.h"
#include "puff.h" // vendored zlib DEFLATE decoder, for zipped ROMs
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

// Cartridge external-RAM size in bytes, indexed by the header byte at 0x0149:
//   code 0 = none, 1 = unused, 2 = 8 KB, 3 = 32 KB, 4 = 128 KB, 5 = 64 KB.
static const uint32_t RAM_SIZES[] = {0, 0, 8u * 1024, 32u * 1024, 128u * 1024, 64u * 1024};

static bool cart_is_mbc1(uint8_t type) { return type >= 0x01 && type <= 0x03; }
static bool cart_is_mbc2(uint8_t type) { return type == 0x05 || type == 0x06; }
static bool cart_is_mbc3(uint8_t type) { return type >= 0x0F && type <= 0x13; }
static bool cart_is_mbc5(uint8_t type) { return type >= 0x19 && type <= 0x1E; }
// MBC5 rumble variants: bit 3 of the RAM-bank register drives the motor, so only
// bits 0-2 select the RAM bank (vs. all 4 bits on a plain MBC5).
static bool cart_is_mbc5_rumble(uint8_t type) { return type >= 0x1C && type <= 0x1E; }
static bool cart_is_mmm01(uint8_t type) { return type >= 0x0B && type <= 0x0D; }
static bool cart_is_huc3(uint8_t type) { return type == 0xFE; }
static bool cart_is_huc1(uint8_t type) { return type == 0xFF; }
static bool cart_is_tama5(uint8_t type) { return type == 0xFD; }
static bool cart_is_camera(uint8_t type) { return type == 0xFC; } // Game Boy Camera (MAC-GBD)

// Type 0x00 is a plain ROM (no MBC), which the flat-banking path handles. A type
// matching none of the mappers above (e.g. MBC6 0x20, MBC7 0x22) falls back to
// that same flat path: bank switching is inert, so only the first 32 KiB works.
bool cart_type_supported(uint8_t type) {
  return type == 0x00 || cart_is_mbc1(type) || cart_is_mbc2(type) || cart_is_mbc3(type) ||
         cart_is_mbc5(type) || cart_is_mmm01(type) || cart_is_huc1(type) || cart_is_huc3(type) ||
         cart_is_tama5(type) || cart_is_camera(type);
}

// A cartridge family's behavior. read/write cover 0x0000-0x7FFF and
// 0xA000-0xBFFF; the optional hooks run at power-on (reset) and around the
// battery file (save/load write/read a footer after the SRAM image).
typedef struct {
  uint8_t (*read)(uint16_t addr);
  void (*write)(uint16_t addr, uint8_t val);
  void (*reset)(void);   // optional: mapper-specific power-on register state
  void (*save)(FILE *f); // optional: append a battery footer after the SRAM
  void (*load)(FILE *f); // optional: read that footer back
} Mapper;

static const Mapper *mapper;                      // active family (set in cart_load)
static const Mapper *select_mapper(uint8_t type); // defined after the mappers below

// MBC2 has 512 half-bytes of built-in RAM (only the low nibble of each is used).
// The header's RAM-size byte reads 0, so cart_load forces this size for MBC2.
#define MBC2_RAM_SIZE 512

// TAMA5 carts have 32 bytes of SRAM that the header's RAM-size byte reports as 0,
// so cart_load forces this size (like MBC2's built-in RAM).
#define TAMA5_RAM_SIZE 0x20

// Advance the live MBC3 RTC by however many real seconds have elapsed since it
// was last touched, carrying through minutes/hours/days. The day counter is 9
// bits (rtc[3] + bit 0 of rtc[4]); overflow past 511 latches the carry bit
// (rtc[4] bit 7). Bit 6 of rtc[4] halts the clock.
static void mbc3_rtc_sync(void) {
  time_t  now = time(NULL);
  int64_t elapsed = (int64_t)now - gb->cart.mbc3.rtc_base;
  gb->cart.mbc3.rtc_base = (int64_t)now;
  if ((gb->cart.mbc3.rtc[4] & 0x40) || elapsed <= 0) return; // halted, or clock went backwards

  int64_t s = gb->cart.mbc3.rtc[0] + elapsed;
  gb->cart.mbc3.rtc[0] = (uint8_t)(s % 60);
  int64_t m = gb->cart.mbc3.rtc[1] + s / 60;
  gb->cart.mbc3.rtc[1] = (uint8_t)(m % 60);
  int64_t h = gb->cart.mbc3.rtc[2] + m / 60;
  gb->cart.mbc3.rtc[2] = (uint8_t)(h % 24);
  int64_t d = (((gb->cart.mbc3.rtc[4] & 1) << 8) | gb->cart.mbc3.rtc[3]) + h / 24;
  gb->cart.mbc3.rtc[3] = (uint8_t)(d & 0xFF);
  gb->cart.mbc3.rtc[4] = (uint8_t)((gb->cart.mbc3.rtc[4] & 0xC0) | ((d >> 8) & 1));
  if (d > 0x1FF) gb->cart.mbc3.rtc[4] |= 0x80; // day-counter carry
}

// MBC3 cartridge types that carry a battery-backed RTC (0x0F has no SRAM).
static bool cart_has_rtc(uint8_t type) { return type == 0x0F || type == 0x10; }

// MBC3 RTC save footer, appended after the SRAM image in the de-facto standard
// layout: ten little-endian 32-bit values (the five live registers then the five
// latched copies) followed by a 64-bit unix timestamp of the last save.
// On load that timestamp seeds rtc_base, so the next latch advances the clock by
// however long the emulator was closed.
#define RTC_FOOTER_BYTES (10 * 4 + 8)

static void put_le32(FILE *f, uint32_t v) {
  uint8_t b[4] = {(uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24)};
  fwrite(b, 1, sizeof b, f);
}
static void put_le64(FILE *f, uint64_t v) {
  uint8_t b[8];
  for (int i = 0; i < 8; i++) b[i] = (uint8_t)(v >> (8 * i));
  fwrite(b, 1, sizeof b, f);
}
static uint16_t get_le16(const uint8_t *b) { return (uint16_t)(b[0] | b[1] << 8); }
static uint32_t get_le32(const uint8_t *b) {
  return (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
}
static uint64_t get_le64(const uint8_t *b) {
  uint64_t v = 0;
  for (int i = 0; i < 8; i++) v |= (uint64_t)b[i] << (8 * i);
  return v;
}

static void cart_save_rtc(FILE *f) {
  mbc3_rtc_sync(); // bring the live registers current and stamp rtc_base = now
  for (int i = 0; i < 5; i++) put_le32(f, gb->cart.mbc3.rtc[i]);
  for (int i = 0; i < 5; i++) put_le32(f, gb->cart.mbc3.rtc_latched[i]);
  put_le64(f, (uint64_t)gb->cart.mbc3.rtc_base);
}

// Read the footer that follows the SRAM. A missing/short footer (an old save
// written before RTC persistence) is tolerated: the power-on RTC from
// cart_reset stands.
static void cart_load_rtc(FILE *f) {
  uint8_t buf[RTC_FOOTER_BYTES];
  if (fread(buf, 1, sizeof buf, f) != sizeof buf) return;
  for (int i = 0; i < 5; i++) gb->cart.mbc3.rtc[i] = (uint8_t)get_le32(buf + i * 4);
  for (int i = 0; i < 5; i++) gb->cart.mbc3.rtc_latched[i] = (uint8_t)get_le32(buf + 20 + i * 4);
  gb->cart.mbc3.rtc_base = (int64_t)get_le64(buf + 40);
}

// HuC3 RTC save footer, appended after the cart-RAM image: a 64-bit unix
// timestamp of the last save (seeds huc3_base so the clock advances over the
// powered-off gap) followed by the persistent clock/alarm registers as 32-bit
// little-endian values and the 1-byte alarm-enable flag, so the meaningful clock
// state survives a power cycle.
#define HUC3_FOOTER_BYTES (8 + 4 * 4 + 1)

static void cart_save_huc3(FILE *f) {
  put_le64(f, (uint64_t)gb->cart.huc3.base);
  put_le32(f, gb->cart.huc3.minutes);
  put_le32(f, gb->cart.huc3.days);
  put_le32(f, gb->cart.huc3.alarm_minutes);
  put_le32(f, gb->cart.huc3.alarm_days);
  uint8_t en = gb->cart.huc3.alarm_enabled ? 1 : 0;
  fwrite(&en, 1, 1, f);
}

static void cart_load_huc3(FILE *f) {
  uint8_t buf[HUC3_FOOTER_BYTES];
  if (fread(buf, 1, sizeof buf, f) != sizeof buf) return;
  gb->cart.huc3.base = (int64_t)get_le64(buf);
  gb->cart.huc3.minutes = (uint16_t)get_le32(buf + 8);
  gb->cart.huc3.days = (uint16_t)get_le32(buf + 12);
  gb->cart.huc3.alarm_minutes = (uint16_t)get_le32(buf + 16);
  gb->cart.huc3.alarm_days = (uint16_t)get_le32(buf + 20);
  gb->cart.huc3.alarm_enabled = buf[24] & 1;
}

// TAMA5 RTC save footer, appended after the 32-byte SRAM image in the de-facto
// standard layout: the four RTC MCU pages (timer/alarm/free0/free1), each 16 nybbles
// packed two-per-byte into 8 bytes, then a 64-bit unix timestamp of the last latch.
// On load that timestamp seeds tama5_base so the clock advances over the off gap.
#define TAMA5_FOOTER_BYTES (4 * 8 + 8)

static void cart_save_tama5(FILE *f) {
  for (int p = 0; p < 4; p++)
    for (int i = 0; i < 8; i++)
      fputc((gb->cart.tama5.rtc[p][i * 2] & 0xF) | (gb->cart.tama5.rtc[p][i * 2 + 1] << 4), f);
  put_le64(f, (uint64_t)gb->cart.tama5.base);
}

static void cart_load_tama5(FILE *f) {
  uint8_t buf[TAMA5_FOOTER_BYTES];
  if (fread(buf, 1, sizeof buf, f) != sizeof buf) {
    gb->cart.tama5.disabled = false;
    return;
  }
  for (int p = 0; p < 4; p++)
    for (int i = 0; i < 8; i++) {
      gb->cart.tama5.rtc[p][i * 2] = buf[p * 8 + i] & 0xF;
      gb->cart.tama5.rtc[p][i * 2 + 1] = buf[p * 8 + i] >> 4;
    }
  gb->cart.tama5.base = (int64_t)get_le64(buf + 32);

  // The timer page's bit 3 is the run flag; the low PAGE nybble re-identifies the
  // four pages (1/2/3 for alarm/free0/free1), the way cart_reset seeds them.
  gb->cart.tama5.disabled = !(gb->cart.tama5.rtc[0][0xD] & 0x8);
  gb->cart.tama5.rtc[0][0xD] &= 0xC;
  gb->cart.tama5.rtc[1][0xD] = (gb->cart.tama5.rtc[1][0xD] & 0xC) | 1;
  gb->cart.tama5.rtc[2][0xD] = (gb->cart.tama5.rtc[2][0xD] & 0xC) | 2;
  gb->cart.tama5.rtc[3][0xD] = (gb->cart.tama5.rtc[3][0xD] & 0xC) | 3;
}

// Create `path` and any missing parent directories (best-effort, like mkdir -p).
void make_dirs(const char *path) {
  char tmp[1024];
  snprintf(tmp, sizeof tmp, "%s", path);
  for (char *p = tmp + 1; *p; p++)
    if (*p == '/') {
      *p = '\0';
      mkdir(tmp, 0755);
      *p = '/';
    }
  mkdir(tmp, 0755);
}

// Recompute the active banks from the MBC1 registers. The switchable bank is
// (hi<<5 | lo) with lo's 0->1 quirk, masked to the ROM's bank count — so banks
// 0x00/0x20/0x40/0x60 are never selectable there. In mode 1 the high register
// also banks the fixed 0x0000-0x3FFF region (big ROMs) and the external RAM.
//
// On an MBC1M multicart the BANK1 register's bit 4 is not wired, so only its low
// 4 bits feed the bank number and BANK2 shifts in at bit 4 instead of bit 5:
// (hi<<4 | lo&0xF). BANK2 thus selects one of four 256 KB embedded games, and
// in mode 1 it banks the lower region to that game's first bank.
static void mbc1_update_banks(void) {
  uint32_t rom_banks = gb->cart.rom_size / 0x4000;
  uint8_t  lo = gb->cart.mbc1.bank_lo & 0x1F;
  if (lo == 0) lo = 1;
  uint8_t  hi_shift = gb->cart.multicart ? 4 : 5;
  uint8_t  lo_bits = gb->cart.multicart ? (lo & 0x0F) : lo;
  uint16_t bank = (uint16_t)((gb->cart.mbc1.bank_hi << hi_shift) | lo_bits);
  uint16_t bank0 = gb->cart.mbc1.mode ? (uint16_t)(gb->cart.mbc1.bank_hi << hi_shift) : 0;
  if (rom_banks) {
    bank &= (uint16_t)(rom_banks - 1);
    bank0 &= (uint16_t)(rom_banks - 1);
  }
  gb->cart.rom_bank = bank;
  gb->cart.rom_bank0 = bank0;

  uint32_t ram_banks = gb->cart.eram_size / 0x2000;
  uint8_t  rb = gb->cart.mbc1.mode ? gb->cart.mbc1.bank_hi : 0;
  gb->cart.ram_bank = ram_banks ? (uint8_t)(rb & (ram_banks - 1)) : 0;
}

// The 48-byte Nintendo logo every cartridge stores at header offset 0x104. On a
// multicart each embedded game keeps its own copy at the start of its 256 KB
// slot, which is how we tell a multicart apart from an ordinary 1 MB MBC1 ROM.
static const uint8_t NINTENDO_LOGO[48] = {
    0xCE, 0xED, 0x66, 0x66, 0xCC, 0x0D, 0x00, 0x0B, 0x03, 0x73, 0x00, 0x83, 0x00, 0x0C, 0x00, 0x0D,
    0x00, 0x08, 0x11, 0x1F, 0x88, 0x89, 0x00, 0x0E, 0xDC, 0xCC, 0x6E, 0xE6, 0xDD, 0xDD, 0xD9, 0x99,
    0xBB, 0xBB, 0x67, 0x63, 0x6E, 0x0E, 0xEC, 0xCC, 0xDD, 0xDC, 0x99, 0x9F, 0xBB, 0xB9, 0x33, 0x3E};

// No header flag distinguishes an MBC1M multicart, so detect it heuristically:
// it is an exactly-1 MB MBC1 ROM whose four 256 KB slots (offsets 0, 0x40000,
// 0x80000, 0xC0000) carry a Nintendo logo in at least two places. An ordinary
// 1 MB game has the logo only at offset 0, so a count >= 2 means a multicart.
static bool cart_detect_multicart(uint8_t type) {
  if (!cart_is_mbc1(type) || gb->cart.rom_size != 0x100000) return false;
  int count = 0;
  for (int i = 0; i < 4; i++)
    if (memcmp(gb->cart.rom + (size_t)i * 0x40000 + 0x104, NINTENDO_LOGO, sizeof NINTENDO_LOGO) ==
        0)
      count++;
  return count >= 2;
}

static bool cart_has_battery(uint8_t type) {
  switch (type) {
    case 0x03:
    case 0x06:
    case 0x09:
    case 0x0D:
    case 0x0F:
    case 0x10:
    case 0x13:
    case 0x1B:
    case 0x1E:
    case 0x22:
    case 0xFC:              // Game Boy Camera saves its photo album in battery RAM
    case 0xFD:              // TAMA5 keeps its SRAM + RTC battery-backed
    case 0xFE:              // HuC3 keeps its RAM + RTC battery-backed
    case 0xFF: return true; // HuC1+RAM+BATTERY
    default: return false;
  }
}

// Return the shared MBC registers to their power-on state, then let the active
// mapper reset its own. Leaves the ROM and external-RAM buffers alone, so a
// machine reset keeps battery SRAM intact. `mapper` lives here (not in GB), so
// it survives the frontends' memset-then-cart_reset power-cycle.
void cart_reset(void) {
  gb->cart.rom_bank = 1;
  gb->cart.rom_bank0 = 0;
  gb->cart.ram_bank = 0;
  gb->cart.ram_enabled = false;
  if (mapper && mapper->reset) mapper->reset();
}

// --- Zip archive support ---------------------------------------------------
// ROMs are often distributed inside a .zip. We read the first .gb/.gbc entry
// without a compression library: the archive structure is parsed by hand and
// DEFLATE data is inflated with the vendored puff() (src/puff.c). Only the two
// methods seen in practice are handled — 0 (stored) and 8 (deflate).
//
// We locate entries via the central directory (found from the End Of Central
// Directory record at the tail) rather than scanning local headers: an entry
// written with a streaming data descriptor (general-purpose flag bit 3) zeroes
// the size fields in its local header, but the central directory always carries
// the real sizes.
#define ZIP_EOCD_SIG 0x06054b50u
#define ZIP_CD_SIG   0x02014b50u
#define ZIP_LFH_SIG  0x04034b50u
#define ZIP_EOCD_MIN 22 // EOCD record size with an empty comment

// True if the `len`-byte (not NUL-terminated) name ends in `ext`, ignoring case.
static bool name_has_ext(const uint8_t *name, uint16_t len, const char *ext) {
  size_t e = strlen(ext);
  if (len < e) return false;
  const uint8_t *p = name + (len - e);
  for (size_t i = 0; i < e; i++)
    if (tolower(p[i]) != tolower((unsigned char)ext[i])) return false;
  return true;
}

// Extract the first .gb/.gbc entry from an in-memory zip into a fresh malloc'd
// buffer (*out / *out_size). Returns false (with a diagnostic) on any problem.
static bool zip_extract_rom(const uint8_t *zip, size_t zip_size, uint8_t **out,
                            uint32_t *out_size) {
  if (zip_size < ZIP_EOCD_MIN) return false;

  // The EOCD signature can be followed by a comment up to 65535 bytes, so scan
  // backward across at most that window.
  size_t         window = zip_size < 0xFFFF + ZIP_EOCD_MIN ? zip_size : 0xFFFF + ZIP_EOCD_MIN;
  const uint8_t *eocd = NULL;
  for (size_t i = ZIP_EOCD_MIN; i <= window; i++) {
    const uint8_t *p = zip + zip_size - i;
    if (get_le32(p) == ZIP_EOCD_SIG) {
      eocd = p;
      break;
    }
  }
  if (!eocd) {
    fprintf(stderr, "zip: no end-of-central-directory record\n");
    return false;
  }

  uint16_t       n_entries = get_le16(eocd + 10);
  uint32_t       cd_off = get_le32(eocd + 16);
  const uint8_t *cd_end = eocd; // the central directory ends where the EOCD begins
  if (cd_off >= zip_size) return false;
  const uint8_t *cd = zip + cd_off;

  for (uint16_t i = 0; i < n_entries; i++) {
    if (cd + 46 > cd_end || get_le32(cd) != ZIP_CD_SIG) break;
    uint16_t       method = get_le16(cd + 10);
    uint32_t       comp = get_le32(cd + 20);
    uint32_t       uncomp = get_le32(cd + 24);
    uint16_t       namelen = get_le16(cd + 28);
    uint16_t       extralen = get_le16(cd + 30);
    uint16_t       cmtlen = get_le16(cd + 32);
    uint32_t       lho = get_le32(cd + 42); // local-header offset
    const uint8_t *name = cd + 46;
    if (name + namelen > cd_end) break;

    if (name_has_ext(name, namelen, ".gb") || name_has_ext(name, namelen, ".gbc")) {
      // The local header repeats the name/extra fields, and their lengths can
      // differ from the central record, so read them here to find the data.
      if ((size_t)lho + 30 > zip_size || get_le32(zip + lho) != ZIP_LFH_SIG) {
        fprintf(stderr, "zip: bad local file header\n");
        return false;
      }
      uint16_t l_namelen = get_le16(zip + lho + 26);
      uint16_t l_extralen = get_le16(zip + lho + 28);
      size_t   data_off = (size_t)lho + 30 + l_namelen + l_extralen;
      if (data_off + comp > zip_size) {
        fprintf(stderr, "zip: entry data out of range\n");
        return false;
      }

      uint8_t *rom = malloc(uncomp ? uncomp : 1);
      if (!rom) return false;
      const uint8_t *src = zip + data_off;
      if (method == 0) { // stored
        if (comp != uncomp) {
          free(rom);
          return false;
        }
        memcpy(rom, src, uncomp);
      } else if (method == 8) { // deflate
        unsigned long destlen = uncomp, srclen = comp;
        if (puff(rom, &destlen, src, &srclen) != 0 || destlen != uncomp) {
          fprintf(stderr, "zip: inflate failed\n");
          free(rom);
          return false;
        }
      } else {
        fprintf(stderr, "zip: unsupported compression method %u\n", method);
        free(rom);
        return false;
      }
      *out = rom;
      *out_size = uncomp;
      return true;
    }
    cd = name + namelen + extralen + cmtlen;
  }

  fprintf(stderr, "zip: no .gb/.gbc entry found among %u entries\n", n_entries);
  return false;
}

// Copy `path` minus a trailing ".zip" (case-insensitive) into `out`. ROMs loaded
// from an archive should keep their saves/states/screenshots beside them as
// `<rom>.sav` etc., not `<rom>.zip.sav`.
void rom_asset_base(char *out, size_t n, const char *path) {
  snprintf(out, n, "%s", path);
  size_t len = strlen(out);
  if (len >= 4 && out[len - 4] == '.' && tolower(out[len - 3]) == 'z' &&
      tolower(out[len - 2]) == 'i' && tolower(out[len - 1]) == 'p')
    out[len - 4] = '\0';
}

bool cart_load(const char *path, const char *battery_folder) {
  FILE *f = fopen(path, "rb");
  if (!f) return false;
  fseek(f, 0, SEEK_END);
  long size = ftell(f);
  fseek(f, 0, SEEK_SET);
  if (size <= 0) {
    fclose(f);
    return false;
  }

  uint8_t *filebuf = malloc((size_t)size);
  if (!filebuf) {
    fclose(f);
    return false;
  }
  if (fread(filebuf, 1, (size_t)size, f) != (size_t)size) {
    fclose(f);
    free(filebuf);
    return false;
  }
  fclose(f);

  // A zip archive starts with a local file header signature, "PK\x03\x04".
  // Extract the first ROM entry from it; otherwise the file is a raw ROM image.
  if (size >= 4 && get_le32(filebuf) == ZIP_LFH_SIG) {
    uint8_t *rom = NULL;
    uint32_t rom_size = 0;
    bool     ok = zip_extract_rom(filebuf, (size_t)size, &rom, &rom_size);
    free(filebuf);
    if (!ok) return false;
    gb->cart.rom = rom;
    gb->cart.rom_size = rom_size;
  } else {
    gb->cart.rom = filebuf; // reuse the buffer directly as the ROM image
    gb->cart.rom_size = (uint32_t)size;
  }

  if (gb->cart.rom_size < 0x150) { // smaller than the cartridge header
    free(gb->cart.rom);
    gb->cart.rom = NULL;
    return false;
  }

  // An MMM01 boots mapped to the last 32 KiB, so its real cartridge header lives
  // there, not at 0x0100 (which holds the first embedded game's header). Detect it
  // by an MMM01 type byte plus the Nintendo logo at the last-bank header offset,
  // and parse the cartridge fields from that header.
  uint32_t hdr = 0;
  gb->cart.is_mmm01 = false;
  if (gb->cart.rom_size >= 0x8000) {
    uint32_t last = gb->cart.rom_size - 0x8000;
    if (cart_is_mmm01(gb->cart.rom[last + 0x0147]) &&
        memcmp(gb->cart.rom + last + 0x0104, NINTENDO_LOGO, sizeof NINTENDO_LOGO) == 0) {
      gb->cart.is_mmm01 = true;
      hdr = last;
    }
  }

  gb->cart.type = gb->cart.rom[hdr + 0x0147];
  gb->cart.cgb_flag = gb->cart.rom[hdr + 0x0143];
  uint8_t ram_code = gb->cart.rom[hdr + 0x0149];
  gb->cart.eram_size =
      (ram_code < sizeof RAM_SIZES / sizeof RAM_SIZES[0]) ? RAM_SIZES[ram_code] : 0;
  if (cart_is_mbc2(gb->cart.type)) gb->cart.eram_size = MBC2_RAM_SIZE;   // built-in, header says 0
  if (cart_is_tama5(gb->cart.type)) gb->cart.eram_size = TAMA5_RAM_SIZE; // built-in, header says 0
  gb->cart.eram = gb->cart.eram_size ? calloc(1, gb->cart.eram_size) : NULL;
  gb->cart.has_battery = cart_has_battery(gb->cart.type);
  gb->cart.multicart = cart_detect_multicart(gb->cart.type);

  mapper = select_mapper(gb->cart.type);
  cart_reset();

  // A save file exists if the cart has battery-backed SRAM and/or a mapper that
  // persists a footer (its RTC) — a non-NULL mapper->load flags the latter.
  bool has_save = gb->cart.has_battery && (gb->cart.eram || mapper->load != NULL);

  // Save file: by default `<rom>.sav` beside the ROM. If a battery folder is
  // configured, store `<folder>/<rom basename>.sav` there (creating the folder).
  char asset[sizeof gb->cart.save_path];
  rom_asset_base(asset, sizeof asset, path);
  if (battery_folder && battery_folder[0]) {
    const char *base = strrchr(asset, '/');
    base = base ? base + 1 : asset;
    if (has_save) make_dirs(battery_folder);
    snprintf(gb->cart.save_path, sizeof gb->cart.save_path, "%s/%s.sav", battery_folder, base);
  } else {
    snprintf(gb->cart.save_path, sizeof gb->cart.save_path, "%s.sav", asset);
  }
  if (has_save) {
    FILE *sf = fopen(gb->cart.save_path, "rb");
    if (sf) {
      if (gb->cart.eram && fread(gb->cart.eram, 1, gb->cart.eram_size, sf) != gb->cart.eram_size) {
      } // partial: tolerate
      if (mapper->load) mapper->load(sf); // footer follows the SRAM image
      fclose(sf);
    }
  }
  return true;
}

void cart_free(void) {
  free(gb->cart.rom);
  gb->cart.rom = NULL;
  free(gb->cart.eram);
  gb->cart.eram = NULL;
}

// --- MMM01 banking ---------------------------------------------------------
// The MMM01 builds a 9-bit ROM bank from three fields — ROM Bank High (bits
// 8-7), a "mid" field (bits 6-5), ROM Bank Low (bits 4-0) — and a RAM bank from
// RAM Bank High (bits 3-2) plus a low field (bits 1-0). The menu programs the
// high/mid game-select bits and the write-lock masks while unmapped; the game
// then drives the low bits like an MBC1. In multiplex mode ROMB-Mid and RAMB-Low
// swap roles so a game can bank a >512 KiB ROM (no commercial cart uses this).

// Switchable window 0x4000-0x7FFF: ROMB Low is used whole, with the MBC1 0->1
// quirk applied when its unmasked bits are zero.
static uint16_t mmm01_bank_high(void) {
  uint8_t mask = gb->cart.mmm01.romb_mask;
  uint8_t lo = gb->cart.mmm01.romb_lo & 0x1F;
  if ((lo & ~mask & 0x1F) == 0) lo |= 1;
  uint8_t mid =
      gb->cart.mmm01.mux ? (gb->cart.mmm01.ramb_lo & 0x03) : (gb->cart.mmm01.romb_mid & 0x03);
  uint8_t hi = gb->cart.mmm01.romb_hi & 0x03;
  return (uint16_t)((hi << 7) | (mid << 5) | lo);
}

// Fixed window 0x0000-0x3FFF: ROMB Low is masked down to its game-select bits
// (no 0->1 quirk). In multiplex mode the mid field is RAMB Low — masked in mode
// 0, whole in mode 1 (mode 1 exposes game banks 0x20/0x40/0x60 here).
static uint16_t mmm01_bank_low(void) {
  uint8_t lo = gb->cart.mmm01.romb_lo & gb->cart.mmm01.romb_mask & 0x1F;
  uint8_t hi = gb->cart.mmm01.romb_hi & 0x03;
  uint8_t mid;
  if (gb->cart.mmm01.mux)
    mid = gb->cart.mmm01.mode ? (gb->cart.mmm01.ramb_lo & 0x03)
                              : (gb->cart.mmm01.ramb_lo & gb->cart.mmm01.ramb_mask & 0x03);
  else
    mid = gb->cart.mmm01.romb_mid & 0x03;
  return (uint16_t)((hi << 7) | (mid << 5) | lo);
}

// RAM bank: RAMB High plus a low field. Non-multiplex uses RAMB Low (masked in
// mode 0, whole in mode 1); multiplex uses ROMB Mid for the low field.
static uint8_t mmm01_ram_bank(void) {
  uint8_t hi = gb->cart.mmm01.ramb_hi & 0x03;
  uint8_t lo;
  if (gb->cart.mmm01.mux)
    lo = gb->cart.mmm01.romb_mid & 0x03;
  else
    lo = gb->cart.mmm01.mode ? (gb->cart.mmm01.ramb_lo & 0x03)
                             : (gb->cart.mmm01.ramb_lo & gb->cart.mmm01.ramb_mask & 0x03);
  return (uint8_t)((hi << 2) | lo);
}

// --- HuC3 RTC microcontroller -------------------------------------------------
//
// Behind the $B/$C/$D register window sits a small RTC with a flat nybble-wide
// register file. The game addresses it with huc3_access_index and drives it one
// command per write to the $B register (the high nybble is the opcode):
//   $1x  read the register at the index into huc3_read, then index++
//   $2x  write x to the register at the index (no auto-increment)
//   $3x  write x to the register at the index, then index++
//   $4x  set the index's low nybble to x
//   $5x  set the index's high nybble to x
//   $6x  set the access flags to x (flag 2 turns the $C read into a status poll)
// Minutes occupy indices 0-2 (rolls over at 1440), days indices 3-6, the
// event/alarm time 0x58-0x5E, and its enable flag 0x5F. The clock is live: the
// game reads it straight from indices 0-6 with no latch step.

// Advance the minute/day counters by however many real minutes have elapsed.
// Leftover seconds are folded back into huc3_base so they aren't lost.
static void huc3_sync_clock(void) {
  time_t  now = time(NULL);
  int64_t elapsed = (int64_t)now - gb->cart.huc3.base;
  if (elapsed <= 0) {
    if (elapsed < 0) gb->cart.huc3.base = (int64_t)now; // clock went backwards: re-anchor
    return;
  }
  int64_t mins = elapsed / 60;
  gb->cart.huc3.base += mins * 60;
  if (mins == 0) return;
  uint64_t total = (uint64_t)gb->cart.huc3.minutes + (uint64_t)mins;
  gb->cart.huc3.days = (uint16_t)(gb->cart.huc3.days + (uint16_t)(total / 1440));
  gb->cart.huc3.minutes = (uint16_t)(total % 1440);
}

// Read (op $1) or write (ops $2/$3) the nybble register at the access index.
static uint8_t huc3_reg_read(uint8_t index) {
  if (index < 3) return (gb->cart.huc3.minutes >> (index * 4)) & 0xF;
  if (index < 7) return (gb->cart.huc3.days >> ((index - 3) * 4)) & 0xF;
  return 0;
}
static void huc3_reg_write(uint8_t index, uint8_t nyb) {
  nyb &= 0xF;
  if (index < 3) {
    gb->cart.huc3.minutes =
        (uint16_t)((gb->cart.huc3.minutes & ~(0xF << (index * 4))) | (nyb << (index * 4)));
  } else if (index < 7) {
    uint8_t sh = (index - 3) * 4;
    gb->cart.huc3.days = (uint16_t)((gb->cart.huc3.days & ~(0xF << sh)) | (nyb << sh));
  } else if (index >= 0x58 && index <= 0x5A) {
    uint8_t sh = (index - 0x58) * 4;
    gb->cart.huc3.alarm_minutes =
        (uint16_t)((gb->cart.huc3.alarm_minutes & ~(0xF << sh)) | (nyb << sh));
  } else if (index >= 0x5B && index <= 0x5E) {
    uint8_t sh = (index - 0x5B) * 4;
    gb->cart.huc3.alarm_days = (uint16_t)((gb->cart.huc3.alarm_days & ~(0xF << sh)) | (nyb << sh));
  } else if (index == 0x5F) {
    gb->cart.huc3.alarm_enabled = nyb & 1;
  }
}

static uint8_t huc3_read(uint16_t addr) {
  switch (gb->cart.huc3.mode) {
    case 0x0:   // fallthrough
    case 0xA: { // cart RAM (read-only / read-write)
      if (!gb->cart.eram) return 0xFF;
      uint32_t off = (uint32_t)gb->cart.ram_bank * 0x2000 + (addr - 0xA000);
      return (off < gb->cart.eram_size) ? gb->cart.eram[off] : 0xFF;
    }
    case 0xC: // RTC read: a status poll (flag 2) reads 1, otherwise the latched nybble
      return gb->cart.huc3.access_flags == 0x2 ? 1 : gb->cart.huc3.read;
    case 0xD: // RTC status: always ready
      return 1;
    case 0xE: // IR: no light seen
      return 0xC0;
    default: return 1;
  }
}

static void huc3_write(uint16_t addr, uint8_t val) {
  switch (gb->cart.huc3.mode) {
    case 0xA: { // cart RAM (only writeable in mode $A)
      if (!gb->cart.eram) return;
      uint32_t off = (uint32_t)gb->cart.ram_bank * 0x2000 + (addr - 0xA000);
      if (off < gb->cart.eram_size) gb->cart.eram[off] = val;
      break;
    }
    case 0xB: // RTC command: one opcode per write, decoded from the high nybble
      switch (val >> 4) {
        case 1: // read register at the index, then advance
          huc3_sync_clock();
          gb->cart.huc3.read = huc3_reg_read(gb->cart.huc3.access_index);
          gb->cart.huc3.access_index++;
          break;
        case 2: // write register at the index (no advance)
        case 3: // write register at the index, then advance
          huc3_reg_write(gb->cart.huc3.access_index, val & 0xF);
          if (gb->cart.huc3.access_index < 7)
            gb->cart.huc3.base = (int64_t)time(NULL); // re-anchor clock
          if ((val >> 4) == 3) gb->cart.huc3.access_index++;
          break;
        case 4:
          gb->cart.huc3.access_index = (uint8_t)((gb->cart.huc3.access_index & 0xF0) | (val & 0xF));
          break;
        case 5:
          gb->cart.huc3.access_index =
              (uint8_t)((gb->cart.huc3.access_index & 0x0F) | (val & 0xF) << 4);
          break;
        case 6: gb->cart.huc3.access_flags = val & 0xF; break;
        default: break;
      }
      break;
    default: break; // $0 RAM-ro, $C/$D status, $E IR: nothing to write here
  }
}

// --- BANDAI TAMA5 ------------------------------------------------------------
//
// The TAMA5 is a register-select mailbox at 0xA000 (data nybble) / 0xA001
// (register number) fronting a 4-bit MCU (the TAMA6) and a TC8521 RTC. Software
// loads the eight nybble registers below, then pulses ADDR_LO to fire whatever
// the ADDR_HI/ADDR_LO selector decodes: ROM banking, a 32-byte SRAM, RTC clock
// commands, or direct access to the four 16-nybble RTC pages. Reads come back on
// a 4-bit bus (high nibble always 1s); a full byte is fetched as two nybbles via
// the READ_LO / READ_HI registers.
enum {
  TAMA5_BANK_LO = 0x0,
  TAMA5_BANK_HI = 0x1,
  TAMA5_WRITE_LO = 0x4,
  TAMA5_WRITE_HI = 0x5,
  TAMA5_ADDR_HI = 0x6,
  TAMA5_ADDR_LO = 0x7,
  TAMA5_MAX = 0x8, // registers at/above this index don't exist
  TAMA5_ACTIVE = 0xA,
  TAMA5_READ_LO = 0xC,
  TAMA5_READ_HI = 0xD,
};

// RTC register indices within a 16-nybble page (TAMA6). The timer page (0) holds
// the live BCD calendar; the alarm page (1) reuses some slots for the 24-hour and
// leap-year flags. The PAGE register (0xD) carries the run/alarm status bits.
enum {
  T6_SEC_1 = 0x0,
  T6_SEC_10 = 0x1,
  T6_MIN_1 = 0x2,
  T6_MIN_10 = 0x3,
  T6_HOUR_1 = 0x4,
  T6_HOUR_10 = 0x5,
  T6_WEEK = 0x6,
  T6_DAY_1 = 0x7,
  T6_DAY_10 = 0x8,
  T6_MONTH_1 = 0x9,
  T6_MONTH_10 = 0xA,
  T6_YEAR_1 = 0xB,
  T6_YEAR_10 = 0xC,
  T6_PAGE = 0xD,
  T6_PA1_24HOUR = 0xA, // alarm-page alias
  T6_PA1_LEAP = 0xB,   // alarm-page alias
};

// Clock commands, decoded from the 5-bit SRAM-style address when the ADDR_HI
// selector is 0x2.
enum {
  T6_CMD_DISABLE_TIMER = 0x0,
  T6_CMD_ENABLE_TIMER = 0x1,
  T6_CMD_MINUTE_WRITE = 0x4,
  T6_CMD_HOUR_WRITE = 0x5,
  T6_CMD_MINUTE_READ = 0x6,
  T6_CMD_HOUR_READ = 0x7,
  T6_CMD_DISABLE_ALARM = 0x10,
  T6_CMD_ENABLE_ALARM = 0x11,
};

// Per-nybble write mask for the RTC pages (timer = indices 0x00-0x0F, alarm =
// 0x10-0x1F). Unused/reserved nybbles mask to 0; the BCD tens digits cap at their
// real range (e.g. seconds-10 is 0..5 -> 0x7, month-10 is 0..1 -> 0x1).
static const uint8_t TAMA5_RTC_MASK[32] = {
    0xF, 0x7, 0xF, 0x7, 0xF, 0x3, 0x7, 0xF, 0x3, 0xF, 0x1, 0xF, 0xF, 0x0, 0x0, 0x0,
    0x0, 0x0, 0xF, 0x7, 0xF, 0x3, 0x7, 0xF, 0x3, 0x0, 0x1, 0x3, 0x0, 0x0, 0x0, 0x0,
};

// Days elapsed in a (non-leap) year before the 1-based month begins.
static const int TAMA5_DAYS_TO_MONTH[13] = {0,   0,   31,  59,  90,  120, 151,
                                            181, 212, 243, 273, 304, 334};

static int tama5_dmy_to_doy(int day, int month, int year) {
  if (month < 1 || month > 12) return -1;
  day += TAMA5_DAYS_TO_MONTH[month];
  if (month > 2 && (year & 3) == 0) ++day; // leap day already passed
  return day;
}

static int tama5_doy_to_month(int day, int year) {
  for (int month = 1; month < 12; ++month) {
    if (day <= TAMA5_DAYS_TO_MONTH[month + 1]) return month;
    if (month == 2 && (year & 3) == 0) {
      if (day == 60) return 2;
      --day;
    }
  }
  return 12;
}

static int tama5_doy_to_dom(int day, int year) {
  for (int month = 1; month < 12; ++month) {
    if (day <= TAMA5_DAYS_TO_MONTH[month + 1]) return day - TAMA5_DAYS_TO_MONTH[month];
    if (month == 2 && (year & 3) == 0) {
      if (day == 60) return 29;
      --day;
    }
  }
  return day - TAMA5_DAYS_TO_MONTH[12];
}

// Advance the BCD calendar on the timer page by however many real seconds have
// elapsed since the last latch, carrying through minutes/hours/days/months/years
// (and the day-of-week and leap-year counters). Wall-clock time stands in for the
// RTC source.
static void tama5_latch_rtc(void) {
  int64_t now = (int64_t)time(NULL);
  int64_t t = now - gb->cart.tama5.base;
  gb->cart.tama5.base = now;
  if (!t || gb->cart.tama5.disabled) return;

  uint8_t *timer = gb->cart.tama5.rtc[0];
  uint8_t *alarm = gb->cart.tama5.rtc[1];
  bool     is24hour = alarm[T6_PA1_24HOUR];
  int64_t  diff;

  diff = timer[T6_SEC_1] + timer[T6_SEC_10] * 10 + t % 60;
  if (diff < 0) {
    diff += 60;
    t -= 60;
  }
  timer[T6_SEC_1] = diff % 10;
  timer[T6_SEC_10] = (diff % 60) / 10;
  t /= 60;
  t += diff / 60;

  diff = timer[T6_MIN_1] + timer[T6_MIN_10] * 10 + t % 60;
  if (diff < 0) {
    diff += 60;
    t -= 60;
  }
  timer[T6_MIN_1] = diff % 10;
  timer[T6_MIN_10] = (diff % 60) / 10;
  t /= 60;
  t += diff / 60;

  diff = timer[T6_HOUR_1];
  if (is24hour) {
    diff += timer[T6_HOUR_10] * 10;
  } else {
    int hour10 = timer[T6_HOUR_10];
    diff += (hour10 & 1) * 10;
    diff += (hour10 & 2) * 12; // bit 1 of the tens nybble is the PM flag
  }
  diff += t % 24;
  if (diff < 0) {
    diff += 24;
    t -= 24;
  }
  if (is24hour) {
    timer[T6_HOUR_1] = (diff % 24) % 10;
    timer[T6_HOUR_10] = (diff % 24) / 10;
  } else {
    timer[T6_HOUR_1] = (diff % 12) % 10;
    timer[T6_HOUR_10] = (diff % 12) / 10 + (diff / 12) * 2;
  }
  t /= 24;
  t += diff / 24;

  int     day = timer[T6_DAY_1] + timer[T6_DAY_10] * 10;
  int     month = timer[T6_MONTH_1] + timer[T6_MONTH_10] * 10;
  int     year = timer[T6_YEAR_1] + timer[T6_YEAR_10] * 10;
  int     leapYear = alarm[T6_PA1_LEAP];
  int     dayOfWeek = timer[T6_WEEK];
  int64_t dayInYear = tama5_dmy_to_doy(day, month, leapYear);
  diff = dayInYear + t;
  while (diff <= 0) {
    diff += (leapYear & 3) ? 365 : 366;
    --year;
    --leapYear;
  }
  while (diff > ((leapYear & 3) ? 365 : 366)) {
    diff -= (year % 4) ? 365 : 366;
    ++year;
    ++leapYear;
  }
  dayOfWeek = (int)((dayOfWeek + diff) % 7);
  year %= 100;
  leapYear &= 3;

  day = tama5_doy_to_dom((int)diff, leapYear);
  month = tama5_doy_to_month((int)diff, leapYear);

  timer[T6_WEEK] = dayOfWeek;
  alarm[T6_PA1_LEAP] = leapYear;
  timer[T6_DAY_1] = day % 10;
  timer[T6_DAY_10] = day / 10;
  timer[T6_MONTH_1] = month % 10;
  timer[T6_MONTH_10] = month / 10;
  timer[T6_YEAR_1] = year % 10;
  timer[T6_YEAR_10] = year / 10;
}

// Execute a clock command (ADDR_HI selector 0x2). `out` is the assembled write
// byte; the enable/disable commands flip the run/alarm flags mirrored across all
// four pages' PAGE registers.
static void tama5_command(uint8_t address, uint8_t out) {
  uint8_t *t = gb->cart.tama5.rtc[0], *a = gb->cart.tama5.rtc[1];
  uint8_t *f0 = gb->cart.tama5.rtc[2], *f1 = gb->cart.tama5.rtc[3];
  switch (address) {
    case T6_CMD_DISABLE_TIMER:
      gb->cart.tama5.disabled = true;
      t[T6_PAGE] &= 0x7;
      a[T6_PAGE] &= 0x7;
      f0[T6_PAGE] &= 0x7;
      f1[T6_PAGE] &= 0x7;
      break;
    case T6_CMD_ENABLE_TIMER:
      gb->cart.tama5.disabled = false;
      t[T6_SEC_1] = 0;
      t[T6_SEC_10] = 0;
      t[T6_PAGE] |= 0x8;
      a[T6_PAGE] |= 0x8;
      f0[T6_PAGE] |= 0x8;
      f1[T6_PAGE] |= 0x8;
      break;
    case T6_CMD_MINUTE_WRITE:
      t[T6_MIN_1] = out & 0xF;
      t[T6_MIN_10] = out >> 4;
      break;
    case T6_CMD_HOUR_WRITE:
      t[T6_HOUR_1] = out & 0xF;
      t[T6_HOUR_10] = out >> 4;
      break;
    case T6_CMD_DISABLE_ALARM:
      t[T6_PAGE] &= 0xB;
      a[T6_PAGE] &= 0xB;
      f0[T6_PAGE] &= 0xB;
      f1[T6_PAGE] &= 0xB;
      break;
    case T6_CMD_ENABLE_ALARM:
      t[T6_PAGE] |= 0x4;
      a[T6_PAGE] |= 0x4;
      f0[T6_PAGE] |= 0x4;
      f1[T6_PAGE] |= 0x4;
      break;
  }
}

// A write to 0xA001 selects a register; a write to 0xA000 stores a data nybble
// into it. Storing into ADDR_LO (or a BANK register) is the trigger that performs
// the selected operation.
static void tama5_write(uint16_t addr, uint8_t val) {
  if (addr & 1) { // 0xA001: register select
    gb->cart.tama5.reg = val;
    return;
  }
  val &= 0x0F;
  if (gb->cart.tama5.reg >= TAMA5_MAX) return;
  gb->cart.tama5.regs[gb->cart.tama5.reg] = val;

  // The 5-bit SRAM/command address and the 8-bit write byte assembled from the
  // address/data nybble registers.
  uint8_t address = (uint8_t)(((gb->cart.tama5.regs[TAMA5_ADDR_HI] << 4) & 0x10) |
                              gb->cart.tama5.regs[TAMA5_ADDR_LO]);
  uint8_t out =
      (uint8_t)((gb->cart.tama5.regs[TAMA5_WRITE_HI] << 4) | gb->cart.tama5.regs[TAMA5_WRITE_LO]);

  switch (gb->cart.tama5.reg) {
    case TAMA5_BANK_LO:
    case TAMA5_BANK_HI: {
      uint16_t bank = (uint16_t)(gb->cart.tama5.regs[TAMA5_BANK_LO] |
                                 (gb->cart.tama5.regs[TAMA5_BANK_HI] << 4));
      uint32_t rom_banks = gb->cart.rom_size / 0x4000;
      gb->cart.rom_bank = rom_banks ? (uint16_t)(bank & (rom_banks - 1)) : bank;
      break;
    }
    case TAMA5_ADDR_LO:
      switch (gb->cart.tama5.regs[TAMA5_ADDR_HI] >> 1) {
        case 0x0: // SRAM write
          if (gb->cart.eram && address < gb->cart.eram_size) gb->cart.eram[address] = out;
          break;
        case 0x1: break; // SRAM read selector: nothing to do on a write
        case 0x2:        // clock command
          tama5_command(address, out);
          break;
        case 0x4: { // RTC page write: WRITE_LO picks the nybble, ADDR_LO the page
          uint8_t reg = gb->cart.tama5.regs[TAMA5_WRITE_LO];
          if (reg >= T6_PAGE) break;
          uint8_t v = gb->cart.tama5.regs[TAMA5_WRITE_HI];
          switch (gb->cart.tama5.regs[TAMA5_ADDR_LO]) {
            case 0: gb->cart.tama5.rtc[0][reg] = v & TAMA5_RTC_MASK[reg]; break;
            case 2: gb->cart.tama5.rtc[1][reg] = v & TAMA5_RTC_MASK[reg | 0x10]; break;
            case 4: gb->cart.tama5.rtc[2][reg] = v; break;
            case 6: gb->cart.tama5.rtc[3][reg] = v; break;
          }
          break;
        }
      }
      break;
  }
}

// Read back from the mailbox at 0xA000. ACTIVE returns a fixed presence code; the
// READ_LO/READ_HI registers return the low/high nybble of whatever the ADDR_HI
// selector points at (SRAM, the minute/hour shortcut, or an RTC page nybble).
static uint8_t tama5_read(uint16_t addr) {
  if (addr & 1) return 0xFF; // 0xA001 is write-only
  uint8_t value = 0xF0;
  uint8_t address = (uint8_t)(((gb->cart.tama5.regs[TAMA5_ADDR_HI] << 4) & 0x10) |
                              gb->cart.tama5.regs[TAMA5_ADDR_LO]);
  switch (gb->cart.tama5.reg) {
    case TAMA5_ACTIVE: return 0xF1; // chip-present handshake
    case TAMA5_READ_LO:
    case TAMA5_READ_HI:
      switch (gb->cart.tama5.regs[TAMA5_ADDR_HI] >> 1) {
        case 0x1: // SRAM read
          value = (gb->cart.eram && address < gb->cart.eram_size) ? gb->cart.eram[address] : 0xFF;
          break;
        case 0x2: // minute/hour shortcut read
          tama5_latch_rtc();
          if (address == T6_CMD_MINUTE_READ)
            value = (uint8_t)((gb->cart.tama5.rtc[0][T6_MIN_10] << 4) |
                              gb->cart.tama5.rtc[0][T6_MIN_1]);
          else if (address == T6_CMD_HOUR_READ)
            value = (uint8_t)((gb->cart.tama5.rtc[0][T6_HOUR_10] << 4) |
                              gb->cart.tama5.rtc[0][T6_HOUR_1]);
          else
            value = address;
          break;
        case 0x4: { // RTC page read (only meaningful via READ_LO)
          if (gb->cart.tama5.reg == TAMA5_READ_HI) break;
          tama5_latch_rtc();
          uint8_t reg = gb->cart.tama5.regs[TAMA5_WRITE_LO];
          if (reg > T6_PAGE) {
            value = 0;
            break;
          }
          uint8_t page = (gb->cart.tama5.regs[TAMA5_ADDR_LO] >> 1) & 3; // 1/3/5/7 -> 0/1/2/3
          value = gb->cart.tama5.rtc[page][reg];
          break;
        }
      }
      if (gb->cart.tama5.reg == TAMA5_READ_HI) value >>= 4;
      return value | 0xF0; // the data bus is 4-bit; the high nybble reads as 1s
    default: return 0xF1;
  }
}

// --- shared base layer -----------------------------------------------------
// Most mappers keep bank 0 at 0x0000-0x3FFF and a switchable bank at
// 0x4000-0x7FFF, plus an 8 KiB external-RAM window at 0xA000 gated by a
// RAM-enable latch. These helpers express that once; the per-mapper code below
// adds only its register decode and quirks.

// Mask a raw bank index to the cart's real bank count. ROM/RAM sizes are powers
// of two, so AND with count-1 wraps; a zero count means no banking.
static uint16_t rom_bank_mask(uint32_t bank) {
  uint32_t n = gb->cart.rom_size / 0x4000;
  return n ? (uint16_t)(bank & (n - 1)) : (uint16_t)bank;
}
static uint8_t ram_bank_mask(uint32_t bank) {
  uint32_t n = gb->cart.eram_size / 0x2000;
  return n ? (uint8_t)(bank & (n - 1)) : 0;
}

// Standard ROM read: fixed bank0 below 0x4000, switchable bank above.
static uint8_t rom_read(uint16_t addr) {
  uint32_t off = addr < 0x4000 ? (uint32_t)gb->cart.rom_bank0 * 0x4000 + addr
                               : (uint32_t)gb->cart.rom_bank * 0x4000 + (addr - 0x4000);
  return off < gb->cart.rom_size ? gb->cart.rom[off] : 0xFF;
}

// Standard external-RAM access through the active bank, gated by ram_enabled.
static uint8_t eram_read(uint16_t addr) {
  if (!gb->cart.ram_enabled || !gb->cart.eram) return 0xFF;
  uint32_t off = (uint32_t)gb->cart.ram_bank * 0x2000 + (addr - 0xA000);
  return off < gb->cart.eram_size ? gb->cart.eram[off] : 0xFF;
}
static void eram_write(uint16_t addr, uint8_t val) {
  if (!gb->cart.ram_enabled || !gb->cart.eram) return;
  uint32_t off = (uint32_t)gb->cart.ram_bank * 0x2000 + (addr - 0xA000);
  if (off < gb->cart.eram_size) gb->cart.eram[off] = val;
}

// The ROM+RAM reader shared by ROM-only, MBC1, and MBC5 — only their writes
// differ. Also the read path for the unsupported-mapper flat fallback.
static uint8_t flat_read(uint16_t addr) {
  if (addr < 0x8000) return rom_read(addr);
  if (addr >= 0xA000 && addr < 0xC000) return eram_read(addr);
  return 0xFF;
}

// --- ROM only / unsupported fallback ---------------------------------------
// No banking: register-region writes are inert; the RAM window obeys the
// (never-set) enable latch, so a flat cart with no MBC exposes no cart RAM.
static void none_write(uint16_t addr, uint8_t val) {
  if (addr >= 0xA000 && addr < 0xC000) eram_write(addr, val);
}
static const Mapper MBC_NONE = {flat_read, none_write, NULL, NULL, NULL};

// --- MBC1 ------------------------------------------------------------------
static void mbc1_reset(void) {
  gb->cart.mbc1.mode = 0;
  gb->cart.mbc1.bank_lo = 1;
  gb->cart.mbc1.bank_hi = 0;
}
static void mbc1_write(uint16_t addr, uint8_t val) {
  if (addr < 0x2000) { // RAM enable
    gb->cart.ram_enabled = (val & 0x0F) == 0x0A;
  } else if (addr < 0x4000) { // ROM bank, low 5 bits
    gb->cart.mbc1.bank_lo = val & 0x1F;
    mbc1_update_banks();
  } else if (addr < 0x6000) { // ROM bank high bits / RAM bank
    gb->cart.mbc1.bank_hi = val & 0x03;
    mbc1_update_banks();
  } else if (addr < 0x8000) { // banking mode select
    gb->cart.mbc1.mode = val & 0x01;
    mbc1_update_banks();
  } else if (addr >= 0xA000 && addr < 0xC000) {
    eram_write(addr, val);
  }
}
static const Mapper MBC_MBC1 = {flat_read, mbc1_write, mbc1_reset, NULL, NULL};

// --- MBC2 (512 x 4-bit built-in RAM) ---------------------------------------
static uint8_t mbc2_read(uint16_t addr) {
  if (addr < 0x8000) return rom_read(addr);
  if (addr >= 0xA000 && addr < 0xC000) {
    if (!gb->cart.ram_enabled || !gb->cart.eram) return 0xFF;
    // 512 half-bytes echoed across the region; the high nibble reads as 1s.
    return 0xF0 | (gb->cart.eram[(addr - 0xA000) & 0x1FF] & 0x0F);
  }
  return 0xFF;
}
static void mbc2_write(uint16_t addr, uint8_t val) {
  if (addr < 0x4000) {
    // Address bit 8 picks the function: clear = RAM enable, set = ROM bank.
    if (addr & 0x0100) {
      uint8_t bank = val & 0x0F;
      if (bank == 0) bank = 1;
      gb->cart.rom_bank = rom_bank_mask(bank);
    } else {
      gb->cart.ram_enabled = (val & 0x0F) == 0x0A;
    }
  } else if (addr >= 0xA000 && addr < 0xC000) { // built-in RAM, low nibble only
    if (gb->cart.ram_enabled && gb->cart.eram) gb->cart.eram[(addr - 0xA000) & 0x1FF] = val & 0x0F;
  }
}
static const Mapper MBC_MBC2 = {mbc2_read, mbc2_write, NULL, NULL, NULL};

// --- MBC3 (+ optional battery RTC) -----------------------------------------
static void mbc3_reset(void) {
  gb->cart.mbc3.map = 0;
  memset(gb->cart.mbc3.rtc, 0, sizeof gb->cart.mbc3.rtc);
  memset(gb->cart.mbc3.rtc_latched, 0, sizeof gb->cart.mbc3.rtc_latched);
  gb->cart.mbc3.rtc_latch = 0xFF;
  gb->cart.mbc3.rtc_base = (int64_t)time(NULL);
}
static uint8_t mbc3_read(uint16_t addr) {
  if (addr < 0x8000) return rom_read(addr);
  if (addr >= 0xA000 && addr < 0xC000) {
    if (!gb->cart.ram_enabled) return 0xFF;
    if (gb->cart.mbc3.map >= 0x08 && gb->cart.mbc3.map <= 0x0C)
      return gb->cart.mbc3
          .rtc_latched[gb->cart.mbc3.map - 0x08]; // reads return the latched snapshot
    return eram_read(addr);
  }
  return 0xFF;
}
static void mbc3_write(uint16_t addr, uint8_t val) {
  if (addr < 0x2000) { // RAM + RTC enable
    gb->cart.ram_enabled = (val & 0x0F) == 0x0A;
  } else if (addr < 0x4000) { // ROM bank (7 bits, 0->1 quirk)
    uint8_t bank = val & 0x7F;
    if (bank == 0) bank = 1;
    gb->cart.rom_bank = rom_bank_mask(bank);
  } else if (addr < 0x6000) { // RAM bank (0x00-0x07) or RTC register (0x08-0x0C)
    gb->cart.mbc3.map = val;
    // MBC30 (e.g. Pokemon Crystal JP) carries 64 KiB SRAM = 8 banks, so accept a
    // 3-bit bank (0x00-0x07). ram_bank_mask clamps to the cart's real size, so a
    // plain 32 KiB MBC3 (4 banks) is unaffected.
    if (val <= 0x07) gb->cart.ram_bank = ram_bank_mask(val);
  } else if (addr < 0x8000) { // latch clock data: a 0x00 then 0x01 write snapshots the RTC
    if (gb->cart.mbc3.rtc_latch == 0x00 && val == 0x01) {
      mbc3_rtc_sync();
      memcpy(gb->cart.mbc3.rtc_latched, gb->cart.mbc3.rtc, sizeof gb->cart.mbc3.rtc);
    }
    gb->cart.mbc3.rtc_latch = val;
  } else if (addr >= 0xA000 && addr < 0xC000) { // external RAM, or a live RTC register
    if (!gb->cart.ram_enabled) return;
    if (gb->cart.mbc3.map >= 0x08 && gb->cart.mbc3.map <= 0x0C) {
      mbc3_rtc_sync();
      gb->cart.mbc3.rtc[gb->cart.mbc3.map - 0x08] = val;
      return;
    }
    eram_write(addr, val);
  }
}
// Only the RTC variants (0x0F/0x10) persist a footer after the SRAM image.
static void mbc3_save(FILE *f) {
  if (cart_has_rtc(gb->cart.type)) cart_save_rtc(f);
}
static void mbc3_load(FILE *f) {
  if (cart_has_rtc(gb->cart.type)) cart_load_rtc(f);
}
static const Mapper MBC_MBC3 = {mbc3_read, mbc3_write, mbc3_reset, mbc3_save, mbc3_load};

// --- MBC5 ------------------------------------------------------------------
static void mbc5_reset(void) {
  gb->cart.mbc5.bank = 1;
  gb->cart.mbc5.rumble = false;
}
static void mbc5_write(uint16_t addr, uint8_t val) {
  if (addr < 0x2000) { // RAM enable
    gb->cart.ram_enabled = (val & 0x0F) == 0x0A;
    return;
  }
  if (addr < 0x3000) { // ROM bank, low 8 bits
    gb->cart.mbc5.bank = (uint16_t)((gb->cart.mbc5.bank & 0x100) | val);
  } else if (addr < 0x4000) { // ROM bank, 9th bit
    gb->cart.mbc5.bank = (uint16_t)((gb->cart.mbc5.bank & 0xFF) | ((val & 1) << 8));
  } else if (addr < 0x6000) { // RAM bank (rumble carts: bit 3 = motor, bits 0-2 = bank)
    if (cart_is_mbc5_rumble(gb->cart.type)) {
      gb->cart.mbc5.rumble = (val >> 3) & 1; // motor on/off (stored; not actuated)
      val &= 0x07;
    } else {
      val &= 0x0F;
    }
    gb->cart.ram_bank = ram_bank_mask(val);
    return;
  }
  if (addr < 0x4000) { // recompute the active ROM bank after a bank-register write
    gb->cart.rom_bank = rom_bank_mask(gb->cart.mbc5.bank);
    return;
  }
  if (addr >= 0xA000 && addr < 0xC000) eram_write(addr, val);
}
static const Mapper MBC_MBC5 = {flat_read, mbc5_write, mbc5_reset, NULL, NULL};

// --- MMM01 (metamapper; banking helpers mmm01_bank_* are above) ------------
static void mmm01_reset(void) {
  gb->cart.mmm01.mapped = false; // powers up unmapped, running its menu, latches at 0
  gb->cart.mmm01.romb_lo = 0;
  gb->cart.mmm01.romb_mid = 0;
  gb->cart.mmm01.romb_hi = 0;
  gb->cart.mmm01.romb_mask = 0;
  gb->cart.mmm01.ramb_lo = 0;
  gb->cart.mmm01.ramb_hi = 0;
  gb->cart.mmm01.ramb_mask = 0;
  gb->cart.mmm01.mode = 0;
  gb->cart.mmm01.mode_lock = false;
  gb->cart.mmm01.mux = false;
}
static uint8_t mmm01_read(uint16_t addr) {
  if (addr < 0x8000) {
    uint32_t off;
    if (!gb->cart.mmm01.mapped)
      off = (gb->cart.rom_size - 0x8000) + addr; // unmapped: linear last 32 KiB (the menu)
    else if (addr < 0x4000)
      off = (uint32_t)mmm01_bank_low() * 0x4000 + addr;
    else
      off = (uint32_t)mmm01_bank_high() * 0x4000 + (addr - 0x4000);
    return gb->cart.rom[off & (gb->cart.rom_size - 1)]; // ROM size is a power of two
  }
  if (addr >= 0xA000 && addr < 0xC000) {
    if (!gb->cart.ram_enabled || !gb->cart.eram) return 0xFF;
    uint32_t off = (uint32_t)mmm01_ram_bank() * 0x2000 + (addr - 0xA000);
    return gb->cart.eram[off & (gb->cart.eram_size - 1)];
  }
  return 0xFF;
}
static void mmm01_write(uint16_t addr, uint8_t val) {
  bool unmapped = !gb->cart.mmm01.mapped;
  if (addr < 0x2000) { // RAM enable + (unmapped) RAM bank mask & mapping enable
    gb->cart.ram_enabled = (val & 0x0F) == 0x0A;
    if (unmapped) {
      gb->cart.mmm01.ramb_mask = (val >> 4) & 0x03;
      if (val & 0x40) gb->cart.mmm01.mapped = true; // enter mapped mode, boot the game
    }
  } else if (addr < 0x4000) { // ROM bank low (masked bits locked) + (unmapped) ROM bank mid
    uint8_t mask = gb->cart.mmm01.romb_mask;
    gb->cart.mmm01.romb_lo = (uint8_t)((gb->cart.mmm01.romb_lo & mask) | (val & 0x1F & ~mask));
    if (unmapped) gb->cart.mmm01.romb_mid = (val >> 5) & 0x03;
  } else if (addr < 0x6000) { // RAM bank low (masked bits locked) + (unmapped) hi bits & lock
    uint8_t mask = gb->cart.mmm01.ramb_mask;
    gb->cart.mmm01.ramb_lo = (uint8_t)((gb->cart.mmm01.ramb_lo & mask) | (val & 0x03 & ~mask));
    if (unmapped) {
      gb->cart.mmm01.ramb_hi = (val >> 2) & 0x03;
      gb->cart.mmm01.romb_hi = (val >> 4) & 0x03;
      gb->cart.mmm01.mode_lock = (val >> 6) & 1;
    }
  } else if (addr < 0x8000) { // MBC1 mode + (unmapped) ROM bank mask & multiplex enable
    if (!gb->cart.mmm01.mode_lock) gb->cart.mmm01.mode = val & 1;
    if (unmapped) {
      gb->cart.mmm01.romb_mask = (val >> 1) & 0x1E; // the mask's lowest bit is always 0
      gb->cart.mmm01.mux = (val >> 6) & 1;
    }
  } else if (addr >= 0xA000 && addr < 0xC000) { // external RAM
    if (gb->cart.ram_enabled && gb->cart.eram) {
      uint32_t off = (uint32_t)mmm01_ram_bank() * 0x2000 + (addr - 0xA000);
      gb->cart.eram[off & (gb->cart.eram_size - 1)] = val;
    }
  }
}
static const Mapper MBC_MMM01 = {mmm01_read, mmm01_write, mmm01_reset, NULL, NULL};

// --- HuC1 ------------------------------------------------------------------
static void    huc1_reset(void) { gb->cart.huc1.ir_mode = false; } // 0xA000 window maps to RAM
static uint8_t huc1_read(uint16_t addr) {
  if (addr < 0x4000) return addr < gb->cart.rom_size ? gb->cart.rom[addr] : 0xFF; // fixed bank 0
  if (addr < 0x8000) return rom_read(addr);
  if (addr >= 0xA000 && addr < 0xC000) {
    if (gb->cart.huc1.ir_mode) return 0xC0; // IR receiver: no light seen
    if (!gb->cart.eram) return 0xFF;        // RAM is always enabled on HuC1
    uint32_t off = (uint32_t)gb->cart.ram_bank * 0x2000 + (addr - 0xA000);
    return off < gb->cart.eram_size ? gb->cart.eram[off] : 0xFF;
  }
  return 0xFF;
}
static void huc1_write(uint16_t addr, uint8_t val) {
  if (addr < 0x2000) { // IR mode select ($0E) instead of RAM-enable
    gb->cart.huc1.ir_mode = (val & 0x0F) == 0x0E;
  } else if (addr < 0x4000) { // ROM bank (6 bits)
    gb->cart.rom_bank = rom_bank_mask(val & 0x3F);
  } else if (addr < 0x6000) { // RAM bank (3 bits)
    gb->cart.ram_bank = ram_bank_mask(val & 0x07);
  } else if (addr >= 0xA000 && addr < 0xC000 && !gb->cart.huc1.ir_mode && gb->cart.eram) {
    uint32_t off = (uint32_t)gb->cart.ram_bank * 0x2000 + (addr - 0xA000);
    if (off < gb->cart.eram_size) gb->cart.eram[off] = val;
  }
}
static const Mapper MBC_HUC1 = {huc1_read, huc1_write, huc1_reset, NULL, NULL};

// --- HuC3 (banking; RTC microcontroller huc3_read/huc3_write are above) -----
static void huc3_reset(void) {
  gb->cart.huc3.mode = 0; // RAM window selected, RTC registers clear
  gb->cart.huc3.access_index = 0;
  gb->cart.huc3.access_flags = 0;
  gb->cart.huc3.read = 0;
  gb->cart.huc3.minutes = 0;
  gb->cart.huc3.days = 0;
  gb->cart.huc3.alarm_minutes = 0;
  gb->cart.huc3.alarm_days = 0;
  gb->cart.huc3.alarm_enabled = false;
  gb->cart.huc3.base = (int64_t)time(NULL);
}
static uint8_t huc3_cart_read(uint16_t addr) {
  if (addr < 0x8000) return rom_read(addr);
  if (addr >= 0xA000 && addr < 0xC000) return huc3_read(addr);
  return 0xFF;
}
static void huc3_cart_write(uint16_t addr, uint8_t val) {
  if (addr < 0x2000) {
    gb->cart.huc3.mode = val & 0x0F;
    gb->cart.ram_enabled = (gb->cart.huc3.mode == 0x0A); // only mode $A allows RAM writes
  } else if (addr < 0x4000) {                            // 7-bit ROM bank
    gb->cart.rom_bank = rom_bank_mask(val & 0x7F);
  } else if (addr < 0x6000) { // RAM bank
    gb->cart.ram_bank = ram_bank_mask(val & 0x0F);
  } else if (addr >= 0xA000 && addr < 0xC000) {
    huc3_write(addr, val);
  }
}
static const Mapper MBC_HUC3 = {huc3_cart_read, huc3_cart_write, huc3_reset, cart_save_huc3,
                                cart_load_huc3};

// --- BANDAI TAMA5 (mailbox tama5_read/tama5_write are above) ----------------
static void tama5_reset(void) {
  gb->cart.tama5.reg = 0;
  memset(gb->cart.tama5.regs, 0, sizeof gb->cart.tama5.regs);
  memset(gb->cart.tama5.rtc, 0, sizeof gb->cart.tama5.rtc);
  gb->cart.tama5.disabled = false;
  // The low PAGE nybble (0xD) self-identifies each RTC page (a footer overwrites it).
  gb->cart.tama5.rtc[1][0xD] = 1;
  gb->cart.tama5.rtc[2][0xD] = 2;
  gb->cart.tama5.rtc[3][0xD] = 3;
  gb->cart.tama5.base = (int64_t)time(NULL);
}
static uint8_t tama5_cart_read(uint16_t addr) {
  if (addr < 0x8000) return rom_read(addr);
  if (addr >= 0xA000 && addr < 0xC000) return tama5_read(addr);
  return 0xFF;
}
static void tama5_cart_write(uint16_t addr, uint8_t val) {
  // All banking and I/O go through the mailbox; the MBC register region is inert.
  if (addr >= 0xA000 && addr < 0xC000) tama5_write(addr, val);
}
static const Mapper MBC_TAMA5 = {tama5_cart_read, tama5_cart_write, tama5_reset, cart_save_tama5,
                                 cart_load_tama5};

// --- Game Boy Camera (MAC-GBD; sensor pipeline lives in camera.c) -----------
static void camera_reset(void) {
  gb->cart.camera.selected = false; // RAM bank 0 mapped, not the registers
  memset(gb->cart.camera.reg, 0, sizeof gb->cart.camera.reg);
  gb->cart.camera.capturing = false;
  gb->cart.camera.clocks_left = 0;
}
static uint8_t camera_cart_read(uint16_t addr) {
  if (addr < 0x8000) return rom_read(addr);
  if (addr >= 0xA000 && addr < 0xC000) {
    if (gb->cart.camera.selected) { // register file, mirrored every 0x80
      uint16_t reg = (uint16_t)((addr - 0xA000) & 0x7F);
      if (reg == 0)
        return (uint8_t)((gb->cart.camera.reg[0] & 0x06) | (gb->cart.camera.capturing ? 1 : 0));
      return 0x00; // all other registers are write-only
    }
    if (gb->cart.camera.capturing || !gb->cart.eram)
      return 0x00; // sensor owns the RAM bus mid-capture
    uint32_t off = (uint32_t)gb->cart.ram_bank * 0x2000 + (addr - 0xA000);
    return off < gb->cart.eram_size ? gb->cart.eram[off] : 0xFF;
  }
  return 0xFF;
}
static void camera_cart_write(uint16_t addr, uint8_t val) {
  if (addr < 0x2000) { // RAM write enable
    gb->cart.ram_enabled = (val & 0x0F) == 0x0A;
  } else if (addr < 0x4000) { // ROM bank (6 bits)
    gb->cart.rom_bank = rom_bank_mask(val & 0x3F);
  } else if (addr < 0x6000) { // RAM bank, or select the camera registers (bit 4)
    if (val & 0x10) {
      gb->cart.camera.selected = true;
    } else {
      gb->cart.camera.selected = false;
      gb->cart.ram_bank = ram_bank_mask(val & 0x0F);
    }
  } else if (addr >= 0xA000 && addr < 0xC000) {
    if (gb->cart.camera.selected) {
      uint16_t reg = (uint16_t)((addr - 0xA000) & 0x7F);
      if (reg < 0x36) {
        gb->cart.camera.reg[reg] = val;
        if (reg == 0) {
          if (val & 0x01)
            camera_capture();
          else
            gb->cart.camera.capturing = false; // a 0 to bit 0 aborts an in-progress capture
        }
      }
      return;
    }
    if (!gb->cart.ram_enabled || gb->cart.camera.capturing || !gb->cart.eram) return;
    uint32_t off = (uint32_t)gb->cart.ram_bank * 0x2000 + (addr - 0xA000);
    if (off < gb->cart.eram_size) gb->cart.eram[off] = val;
  }
}
static const Mapper MBC_CAMERA = {camera_cart_read, camera_cart_write, camera_reset, NULL, NULL};

// Install the family for this cartridge. MMM01 is recognized by header detection
// (gb->cart.is_mmm01), not the raw type; everything unrecognized — ROM-only (0x00) and
// unsupported types alike — falls back to flat banking.
static const Mapper *select_mapper(uint8_t type) {
  if (gb->cart.is_mmm01) return &MBC_MMM01;
  if (cart_is_mbc1(type)) return &MBC_MBC1;
  if (cart_is_mbc2(type)) return &MBC_MBC2;
  if (cart_is_mbc3(type)) return &MBC_MBC3;
  if (cart_is_mbc5(type)) return &MBC_MBC5;
  if (cart_is_huc1(type)) return &MBC_HUC1;
  if (cart_is_huc3(type)) return &MBC_HUC3;
  if (cart_is_tama5(type)) return &MBC_TAMA5;
  if (cart_is_camera(type)) return &MBC_CAMERA;
  return &MBC_NONE;
}

uint8_t cart_read(uint16_t addr) {
  if (!gb->cart.rom) return 0xFF;
  return mapper->read(addr);
}

void cart_write(uint16_t addr, uint8_t val) {
  if (!gb->cart.rom) return;
  mapper->write(addr, val);
}

void cart_save_sram(void) {
  if (!gb->cart.has_battery) return;
  if (!gb->cart.eram && !mapper->save) return; // no SRAM and no footer to persist
  FILE *f = fopen(gb->cart.save_path, "wb");
  if (!f) return;
  if (gb->cart.eram) fwrite(gb->cart.eram, 1, gb->cart.eram_size, f);
  if (mapper->save) mapper->save(f); // footer (RTC) follows the SRAM image
  fclose(f);
}

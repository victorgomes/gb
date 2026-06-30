// printer.c — Game Boy Printer emulation, attached to the link port.
//
// The printer is a serial slave: the game (master) clocks bytes out and the
// printer answers one byte per exchange. Communication is packet-framed:
//
//   0x88 0x33  command  compression  len_lo len_hi  <payload>  chk_lo chk_hi
//
// then two trailer exchanges where the printer reports liveness (0x81) and a
// status byte. serial.c drives a byte-at-a-time state machine: with no link peer
// and --printer set, the slave reply routes through printer_exchange() instead of
// the open-bus 0xFF.
//
// Image data is Game Boy 2bpp tiles (160 px = 20 tiles wide, two tile rows per DATA
// packet). Decompressed tiles accumulate in a band buffer; on PRINT they map through
// the requested palette to DMG shades and the bitmap goes to the frontend
// (plat_printer_output → a BMP file).
#include "gb.h"
#include <string.h>

bool printer_enabled = false;

// DMG_PALETTE (the green shades a print is mapped through) is shared from ppu.c
// via gb.h, so a printed photo matches the on-screen image.

#define PRINTER_WIDTH     160  // fixed: 20 tiles across
#define PRINTER_MAX_TILES 1280 // up to 64 tile rows (512 px) of image
#define PRINTER_BUF_BYTES (PRINTER_MAX_TILES * 16)

// Status byte bits the game polls.
#define ST_CHECKSUM_ERR 0x01
#define ST_PRINTING     0x02
#define ST_READY        0x04 // image data received, ready to print

// Receiver phases, in packet order.
enum {
  PH_MAGIC1,
  PH_MAGIC2,
  PH_CMD,
  PH_COMPRESSION,
  PH_LEN_LO,
  PH_LEN_HI,
  PH_DATA,
  PH_CHK_LO,
  PH_CHK_HI,
  PH_ALIVE,
  PH_STATUS,
};

static struct {
  int      phase;
  uint8_t  cmd;
  bool     compressed;
  uint16_t len;      // declared payload length
  uint16_t got;      // payload bytes received so far
  uint16_t chk_recv; // checksum read from the packet
  uint16_t chk_calc; // checksum we accumulate over the packet
  uint8_t  payload[0x280];

  // RLE decompression state, used while consuming a compressed payload.
  bool    rle_run;  // current chunk is a repeated byte
  int     rle_left; // bytes remaining in the current literal/run chunk
  uint8_t rle_byte; // the byte to repeat, for a run chunk

  uint8_t img[PRINTER_BUF_BYTES]; // accumulated decompressed tile bytes
  int     img_len;                // bytes used in img[]

  uint8_t status;     // status reported on the next STATUS exchange
  int     print_busy; // STATUS reads remaining before "printing" clears
} printer;

void printer_reset(void) {
  memset(&printer, 0, sizeof printer);
  printer.phase = PH_MAGIC1;
}

// Push one fully-decompressed payload byte into the image band buffer.
static void img_push(uint8_t b) {
  if (printer.img_len < (int)sizeof printer.img) printer.img[printer.img_len++] = b;
}

// Feed a raw payload byte through the (optional) RLE codec into the band buffer.
// Format: a control byte whose top bit selects run vs. literal; run = repeat the
// next byte (ctrl & 0x7F)+2 times, literal = copy the next (ctrl)+1 bytes.
static void payload_byte(uint8_t b) {
  if (!printer.compressed) {
    img_push(b);
    return;
  }
  if (printer.rle_left == 0) {
    if (b & 0x80) {
      printer.rle_run = true;
      printer.rle_left = (b & 0x7F) + 2;
      // The repeated byte arrives next; mark that we still need it.
      printer.rle_byte = 0;
      printer.rle_left = -printer.rle_left; // negative = awaiting the run's data byte
    } else {
      printer.rle_run = false;
      printer.rle_left = b + 1;
    }
    return;
  }
  if (printer.rle_run) {
    if (printer.rle_left < 0) { // this byte is the run's value
      printer.rle_byte = b;
      int n = -printer.rle_left;
      for (int i = 0; i < n; i++) img_push(printer.rle_byte);
      printer.rle_left = 0;
    }
  } else {
    img_push(b);
    printer.rle_left--;
  }
}

// Render the accumulated band buffer through the print palette and emit it.
static void do_print(void) {
  if (printer.img_len < 16) return;     // nothing to print
  uint8_t palette = printer.payload[2]; // PRINT payload: sheets, margins, palette, exposure

  int tiles = printer.img_len / 16;
  int tiles_per_row = PRINTER_WIDTH / 8; // 20
  int tile_rows = tiles / tiles_per_row;
  if (tile_rows == 0) return;
  int height = tile_rows * 8;

  static uint32_t pixels[PRINTER_WIDTH * (PRINTER_MAX_TILES / (PRINTER_WIDTH / 8)) * 8];
  for (int py = 0; py < height; py++)
    for (int px = 0; px < PRINTER_WIDTH; px++) {
      int      tile = (py / 8) * tiles_per_row + (px / 8);
      uint8_t *t = &printer.img[tile * 16 + (py & 7) * 2];
      int      bit = 7 - (px & 7);
      int      value = ((t[0] >> bit) & 1) | (((t[1] >> bit) & 1) << 1);
      int      shade = (palette >> (value * 2)) & 3;
      pixels[py * PRINTER_WIDTH + px] = DMG_PALETTE[shade];
    }

  plat_printer_output(pixels, PRINTER_WIDTH, height);
  printer.img_len = 0; // consume the band buffer
}

// Act on a fully-received packet and compute the status to report back.
static void run_command(void) {
  if (printer.chk_recv != printer.chk_calc) {
    printer.status = ST_CHECKSUM_ERR;
    return;
  }
  switch (printer.cmd) {
    case 0x01: // INIT
      printer.img_len = 0;
      printer.print_busy = 0;
      printer.status = 0;
      break;
    case 0x02: // PRINT
      do_print();
      printer.print_busy = 2; // report "printing" for a couple of status polls
      printer.status = ST_PRINTING;
      break;
    case 0x04: // DATA — an empty packet marks end-of-data
      printer.status = printer.img_len > 0 ? ST_READY : 0;
      break;
    case 0x08: // BREAK / abort
      printer.img_len = 0;
      printer.print_busy = 0;
      printer.status = 0;
      break;
    case 0x0F: // NUL — status request only
    default: printer.status = printer.print_busy > 0 ? ST_PRINTING : 0; break;
  }
}

uint8_t printer_exchange(uint8_t out) {
  switch (printer.phase) {
    case PH_MAGIC1: printer.phase = (out == 0x88) ? PH_MAGIC2 : PH_MAGIC1; return 0x00;
    case PH_MAGIC2:
      if (out == 0x33) {
        printer.phase = PH_CMD;
      } else {
        printer.phase = (out == 0x88) ? PH_MAGIC2 : PH_MAGIC1;
      }
      return 0x00;
    case PH_CMD:
      printer.cmd = out;
      printer.chk_calc = out;
      printer.phase = PH_COMPRESSION;
      return 0x00;
    case PH_COMPRESSION:
      printer.compressed = (out & 1) != 0;
      printer.chk_calc += out;
      printer.phase = PH_LEN_LO;
      return 0x00;
    case PH_LEN_LO:
      printer.len = out;
      printer.chk_calc += out;
      printer.phase = PH_LEN_HI;
      return 0x00;
    case PH_LEN_HI:
      printer.len |= (uint16_t)out << 8;
      printer.chk_calc += out;
      printer.got = 0;
      printer.rle_left = 0;
      printer.phase = printer.len ? PH_DATA : PH_CHK_LO;
      return 0x00;
    case PH_DATA:
      if (printer.got < sizeof printer.payload) printer.payload[printer.got] = out;
      printer.chk_calc += out;
      payload_byte(out);
      if (++printer.got >= printer.len) printer.phase = PH_CHK_LO;
      return 0x00;
    case PH_CHK_LO:
      printer.chk_recv = out;
      printer.phase = PH_CHK_HI;
      return 0x00;
    case PH_CHK_HI:
      printer.chk_recv |= (uint16_t)out << 8;
      run_command();
      printer.phase = PH_ALIVE;
      return 0x00;
    case PH_ALIVE: printer.phase = PH_STATUS; return 0x81; // printer device ID / "alive"
    case PH_STATUS:
    default: {
      uint8_t s = printer.status;
      if (printer.print_busy > 0 && --printer.print_busy == 0) printer.status = 0;
      printer.phase = PH_MAGIC1;
      return s;
    }
  }
}

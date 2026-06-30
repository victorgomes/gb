// camera.c — Game Boy Camera M64282FP "retina" sensor. MAC-GBD banking lives in
// cartridge.c; this file is only the sensor. On a write of A000 bit 0, cartridge.c
// calls camera_capture(): pull a grayscale frame from the frontend (webcam, or a
// synthetic pattern when none is available), run the M64282FP pipeline (exposure,
// edge enhancement, 4x4 dither/threshold matrix), pack into Game Boy 2bpp tiles, and
// drop it into cart RAM bank 0 at 0x0100 where the camera ROM expects the picture.
//
// Pipeline follows Antonio Niño Díaz's GB Camera reverse-engineering. Gain/level control
// are skipped: a webcam already auto-exposes and emulating them wrecks the image.
#include "gb.h"
#include <string.h>

#define CAM_W            128 // final Game Boy picture width
#define CAM_H            112 // final Game Boy picture height
#define SENSOR_EXTRA     8   // the sensor's top+bottom rows are noisy; the cart drops them
#define SENSOR_H         (CAM_H + SENSOR_EXTRA)
#define CAM_IMAGE_OFFSET 0x0100 // where the picture lands in cart RAM bank 0
#define CAM_IMAGE_BYTES  (14 * 16 * 16)

static int clampi(int lo, int v, int hi) { return v < lo ? lo : (v > hi ? hi : v); }
static int mini(int a, int b) { return a < b ? a : b; }
static int maxi(int a, int b) { return a > b ? a : b; }

// Stand-in scene when the frontend has no camera: a corner-to-corner gradient with
// a bright disc and dark bars, so a photo of it exercises the exposure/dither path.
static void synth_frame(uint8_t *gray, int w, int h) {
  for (int y = 0; y < h; y++)
    for (int x = 0; x < w; x++) {
      int v = (x + y) * 255 / (w + h); // diagonal gradient
      int dx = x - w / 2, dy = y - h / 2;
      if (dx * dx + dy * dy < 30 * 30) v = 230;     // a bright disc in the middle
      if (((x >> 3) + (y >> 3)) & 1) v = v * 7 / 8; // gentle checker texture
      if (x % 32 < 3) v = 32;                       // dark vertical bars
      gray[y * w + x] = (uint8_t)clampi(0, v, 255);
    }
}

// Quantize one processed pixel to a 2-bit Game Boy shade via the cartridge's 4x4
// contrast/dither matrix (registers A006-A035, three thresholds per cell).
static uint8_t matrix_process(int value, int x, int y) {
  int base = 6 + ((y & 3) * 4 + (x & 3)) * 3;
  int r0 = gb->cart.camera.reg[base + 0], r1 = gb->cart.camera.reg[base + 1],
      r2 = gb->cart.camera.reg[base + 2];
  if (value < r0) return 0x00;
  if (value < r1) return 0x40;
  if (value < r2) return 0x80;
  return 0xC0;
}

void camera_capture(void) {
  static uint8_t gray[CAM_W * SENSOR_H];
  if (!plat_camera_capture(gray, CAM_W, SENSOR_H)) synth_frame(gray, CAM_W, SENSOR_H);

  // --- Read the sensor configuration registers (A000-A005) ---
  int P_bits = 0, M_bits = 0;
  switch ((gb->cart.camera.reg[0] >> 1) & 3) { // 1-D filter taps, chosen by A000 bits 1-2
    case 0:
      P_bits = 0x00;
      M_bits = 0x01;
      break;
    case 1:
      P_bits = 0x01;
      M_bits = 0x00;
      break;
    default:
      P_bits = 0x01;
      M_bits = 0x02;
      break;
  }
  int   N_bit = (gb->cart.camera.reg[1] & 0x80) >> 7;
  int   VH_bits = (gb->cart.camera.reg[1] & 0x60) >> 5;
  int   exposure = gb->cart.camera.reg[3] | (gb->cart.camera.reg[2] << 8);
  float edge_lut[8] = {0.50f, 0.75f, 1.00f, 1.25f, 2.00f, 3.00f, 4.00f, 5.00f};
  float edge_alpha = edge_lut[(gb->cart.camera.reg[4] & 0x70) >> 4];
  int   E3_bit = (gb->cart.camera.reg[4] & 0x80) >> 7;
  int   I_bit = (gb->cart.camera.reg[4] & 0x08) >> 3;

  // The capture-busy window the camera ROM polls A000 for (in Game Boy T-cycles).
  gb->cart.camera.clocks_left = 4 * (32446 + (N_bit ? 0 : 512) + 16 * exposure);
  gb->cart.camera.capturing = true;

  // --- Sensor handling (work in a signed [-128,127] retina buffer) ---
  static int buf[CAM_W][SENSOR_H], tmp[CAM_W][SENSOR_H];
  for (int i = 0; i < CAM_W; i++)
    for (int j = 0; j < SENSOR_H; j++) {
      int v = gray[j * CAM_W + i];
      v = (v * exposure) / 0x0300;     // apply exposure time
      v = 128 + (((v - 128) * 1) / 8); // compress toward mid-grey ("3.1V of 5.0V")
      if (I_bit) v = 255 - v;          // optional image inversion
      buf[i][j] = clampi(0, v, 255) - 128;
    }

  int mode = (N_bit << 3) | (VH_bits << 1) | E3_bit;
  switch (mode) {
    case 0x0: // 1-D filtering, no edge enhancement
      for (int i = 0; i < CAM_W; i++)
        for (int j = 0; j < SENSOR_H; j++) {
          int ms = buf[i][mini(j + 1, SENSOR_H - 1)], px = buf[i][j], v = 0;
          if (P_bits & 1) v += px;
          if (P_bits & 2) v += ms;
          if (M_bits & 1) v -= px;
          if (M_bits & 2) v -= ms;
          tmp[i][j] = clampi(-128, v, 127);
        }
      memcpy(buf, tmp, sizeof buf);
      break;
    case 0x2: // 1-D filtering + horizontal enhancement: P + {2P-(MW+ME)} * alpha
      for (int i = 0; i < CAM_W; i++)
        for (int j = 0; j < SENSOR_H; j++) {
          int mw = buf[maxi(0, i - 1)][j], me = buf[mini(i + 1, CAM_W - 1)][j], px = buf[i][j];
          tmp[i][j] = clampi(0, px + (int)((2 * px - mw - me) * edge_alpha), 255);
        }
      for (int i = 0; i < CAM_W; i++)
        for (int j = 0; j < SENSOR_H; j++) {
          int ms = tmp[i][mini(j + 1, SENSOR_H - 1)], px = tmp[i][j], v = 0;
          if (P_bits & 1) v += px;
          if (P_bits & 2) v += ms;
          if (M_bits & 1) v -= px;
          if (M_bits & 2) v -= ms;
          buf[i][j] = clampi(-128, v, 127);
        }
      break;
    case 0xE: // 2-D enhancement: P + {4P-(MN+MS+ME+MW)} * alpha
      for (int i = 0; i < CAM_W; i++)
        for (int j = 0; j < SENSOR_H; j++) {
          int ms = buf[i][mini(j + 1, SENSOR_H - 1)], mn = buf[i][maxi(0, j - 1)];
          int mw = buf[maxi(0, i - 1)][j], me = buf[mini(i + 1, CAM_W - 1)][j], px = buf[i][j];
          tmp[i][j] = clampi(-128, px + (int)((4 * px - mw - me - mn - ms) * edge_alpha), 127);
        }
      memcpy(buf, tmp, sizeof buf);
      break;
    case 0x1: // undocumented; the real cartridge outputs a flat colour here
      for (int i = 0; i < CAM_W; i++)
        for (int j = 0; j < SENSOR_H; j++) buf[i][j] = 0;
      break;
    default: break; // any other mode: pass the image through unfiltered
  }

  for (int i = 0; i < CAM_W; i++)
    for (int j = 0; j < SENSOR_H; j++) buf[i][j] += 128; // back to unsigned

  // --- Pack the dithered image into Game Boy 2bpp tiles (14 rows x 16 cols) ---
  uint8_t tiles[14][16][16];
  memset(tiles, 0, sizeof tiles);
  for (int i = 0; i < CAM_W; i++)
    for (int j = 0; j < CAM_H; j++) {
      uint8_t  shade = matrix_process(buf[i][j + SENSOR_EXTRA / 2], i, j);
      uint8_t  color = (uint8_t)(3 - (shade >> 6));
      uint8_t *row = &tiles[j >> 3][i >> 3][(j & 7) * 2];
      if (color & 1) row[0] |= (uint8_t)(1 << (7 - (i & 7)));
      if (color & 2) row[1] |= (uint8_t)(1 << (7 - (i & 7)));
    }

  if (gb->cart.eram && gb->cart.eram_size >= CAM_IMAGE_OFFSET + CAM_IMAGE_BYTES)
    memcpy(gb->cart.eram + CAM_IMAGE_OFFSET, tiles, sizeof tiles);
}

void camera_step(int cycles) {
  if (!gb->cart.camera.capturing) return;
  gb->cart.camera.clocks_left -= cycles;
  if (gb->cart.camera.clocks_left <= 0) {
    gb->cart.camera.clocks_left = 0;
    gb->cart.camera.capturing = false;
  }
}

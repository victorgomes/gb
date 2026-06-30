// state.c — full-machine save states. Serializes the entire GB struct (CPU,
// memory, PPU, APU, timer, MBC registers, framebuffer) to a flat binary file so
// a restore reproduces the exact same instant.
//
// The cartridge ROM is not written (it comes from the .gb file on load); the
// external-RAM *contents* live on the heap, so they are appended separately.
// On restore the heap pointers and host-only fields (input, serial flag) are
// kept from the running instance rather than overwritten with stale values.
#include "gb.h"
#include <stdio.h>
#include <string.h>

static const uint8_t  STATE_MAGIC[4] = {'G', 'B', 'S', 'T'};
static const uint32_t STATE_VERSION = 13; // bumped: ppu.v3 sub-struct (WIP mode-3 port)

bool state_save(const char *path) {
  FILE *f = fopen(path, "wb");
  if (!f) return false;

  // Header: magic + version, then the cart identity so a restore can reject a
  // state captured under a different ROM.
  bool ok = fwrite(STATE_MAGIC, 1, 4, f) == 4 &&
            fwrite(&STATE_VERSION, sizeof STATE_VERSION, 1, f) == 1 &&
            fwrite(&gb->cart.rom_size, sizeof gb->cart.rom_size, 1, f) == 1 &&
            fwrite(&gb->cart.eram_size, sizeof gb->cart.eram_size, 1, f) == 1 &&
            fwrite(&gb->cart.type, 1, 1, f) == 1 && fwrite(gb, sizeof *gb, 1, f) == 1;
  if (ok && gb->cart.eram_size && gb->cart.eram)
    ok = fwrite(gb->cart.eram, 1, gb->cart.eram_size, f) == gb->cart.eram_size;

  fclose(f);
  return ok;
}

bool state_load(const char *path) {
  FILE *f = fopen(path, "rb");
  if (!f) return false;

  uint8_t  magic[4];
  uint32_t version, rom_size, eram_size;
  uint8_t  cart_type;
  bool     ok = fread(magic, 1, 4, f) == 4 && !memcmp(magic, STATE_MAGIC, 4) &&
                fread(&version, sizeof version, 1, f) == 1 && version == STATE_VERSION &&
                fread(&rom_size, sizeof rom_size, 1, f) == 1 &&
                fread(&eram_size, sizeof eram_size, 1, f) == 1 && fread(&cart_type, 1, 1, f) == 1;
  // Reject a state that does not belong to the currently loaded cartridge.
  if (!ok || rom_size != gb->cart.rom_size || eram_size != gb->cart.eram_size ||
      cart_type != gb->cart.type) {
    fclose(f);
    return false;
  }

  // Preserve heap pointers and host-owned fields across the bulk overwrite.
  uint8_t *rom = gb->cart.rom, *eram = gb->cart.eram;
  char     save_path[sizeof gb->cart.save_path];
  memcpy(save_path, gb->cart.save_path, sizeof save_path);
  bool    running = gb->running, serial_log = gb->serial_log;
  bool    buttons[BTN_COUNT];
  uint8_t joyp_prev = gb->joypad.prev;
  memcpy(buttons, gb->joypad.buttons, sizeof buttons);

  GB tmp;
  if (fread(&tmp, sizeof tmp, 1, f) != 1) {
    fclose(f);
    return false;
  }
  if (eram_size && eram && fread(eram, 1, eram_size, f) != eram_size) {
    fclose(f);
    return false;
  }
  fclose(f);

  *gb = tmp;
  gb->cart.rom = rom;
  gb->cart.eram = eram;
  memcpy(gb->cart.save_path, save_path, sizeof gb->cart.save_path);
  gb->running = running;
  gb->serial_log = serial_log;
  gb->joypad.prev = joyp_prev;
  memcpy(gb->joypad.buttons, buttons, sizeof gb->joypad.buttons);
  // render_mode is derived from model + cart.cgb_flag (both restored above); recompute
  // it rather than trusting the serialized value, so an older/forward state stays sane.
  gb_resolve_render();
  return true;
}

// serial.c — Game Boy serial link (the link-cable port).
//
// A transfer is a synchronous full-duplex shift exchange: the master (internal
// clock, SC bit 0 = 1) clocks 8 bits out of its SB while 8 bits shift in, so
// both ends finish holding the other's byte. We model it at byte granularity:
// the master's shift clock is div_counter bit 8 (8192 Hz), so eight of its
// falling edges complete the byte; we then exchange it with the peer core and
// raise the serial interrupt on both sides. Clocking off the divider rather than
// a fixed countdown keeps the transfer phase-locked to it, as hardware does.
//
// In single-player (no peer) the master reads back 0xFF — what real hardware
// sees with no cable attached (the data line is pulled high).
#include "gb.h"
#include <stddef.h>

// The peer of the active core, or NULL when no cable is connected.
static GB *serial_peer(void) {
  if (!link_enabled) return NULL;
  return (gb == &gb_cores[0]) ? &gb_cores[1] : &gb_cores[0];
}

static void serial_complete(void) {
  GB     *peer = serial_peer();
  uint8_t mine = gb->memory[ADDR_SB];
  // No cable: a Game Boy Printer answers each byte when --printer is set;
  // otherwise the line floats high (0xFF).
  uint8_t theirs = peer ? peer->memory[ADDR_SB] : (printer_enabled ? printer_exchange(mine) : 0xFF);

  gb->memory[ADDR_SB] = theirs;
  gb->memory[ADDR_SC] &= (uint8_t)~0x80u;
  gb->serial.active = false;
  cpu_request_interrupt(INT_SERIAL);

  // Deliver to the peer only if it had its own transfer pending (SC bit 7 set):
  // a slave that never armed a transfer still gets clocked on real hardware, but
  // it raises no interrupt and games do not rely on that edge.
  if (peer && (peer->memory[ADDR_SC] & 0x80)) {
    peer->memory[ADDR_SB] = mine;
    peer->memory[ADDR_SC] &= (uint8_t)~0x80u;
    peer->serial.active = false;
    peer->memory[ADDR_IF] |= (uint8_t)(1u << INT_SERIAL);
  }
}

void serial_step(int cycles) {
  (void)cycles; // the bus ticks one M-cycle (4 T) per call, so we sample once
  if (!gb->serial.active) return;
  if (!(gb->memory[ADDR_SC] & 0x01)) return; // slave: waits for the master's clock
  // Detect a falling edge of div_counter bit 8; eight of them finish the byte.
  // Sample bit 8 of (div_counter + 4): the bus advances the divider a full M-cycle
  // before the access it serves, so looking 4 T ahead lands the finishing edge on
  // the right instruction boundary — the same leading-tick correction as
  // cpu_init_postboot's post-boot DIV and boot_sclk_align.
  bool now = ((gb->timer.div_counter + 4) >> 8) & 1;
  if (gb->serial.clk_prev && !now && --gb->serial.bits_left <= 0) serial_complete();
  gb->serial.clk_prev = now;
}

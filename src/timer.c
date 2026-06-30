// timer.c — DIV / TIMA / TMA / TAC.
//
// DIV (0xFF04) is the high byte of a free-running 16-bit counter that ticks
// every T-cycle. TIMA (0xFF05) is paced off that same counter through a
// falling-edge detector: TIMA increments whenever the bit selected by TAC,
// ANDed with TAC's enable bit, falls from 1 to 0. Driving TIMA from the
// divider (rather than a separate accumulator) is what makes DIV/TAC writes
// glitch the timer the way real hardware does, and lets the obscure timing
// test ROMs pass.
#include "gb.h"

// T-cycles the TAC-write glitch samples the divider ahead of div_counter; see
// timer_write_tac (a tick-before bus phase correction, like serial's +4).
#define TAC_GLITCH_LEAD 8

// True only between a TIMA reload latching (TMA -> TIMA) and the CPU access that
// shares that same M-cycle. The bus ticks the timer for the whole M-cycle before
// committing the CPU's write, so on a collision the ordering is backwards; this
// lets the TIMA/TMA write handlers restore the hardware "write happens first"
// result. Set and consumed within one cpu_write, so a file-static is safe even
// for the two-core --split link cable.
static bool reloaded_this_mcycle;

// TAC bits 1-0 select which bit of div_counter feeds the edge detector.
// 00 -> 4096 Hz, 01 -> 262144 Hz, 10 -> 65536 Hz, 11 -> 16384 Hz.
static int timer_bit(uint8_t tac) {
  switch (tac & 0x03) {
    case 0: return 9;
    case 1: return 3;
    case 2: return 5;
    default: return 7;
  }
}

// The edge-detector input: the selected divider bit gated by TAC's enable bit.
static bool timer_input(void) {
  uint8_t tac = gb->memory[ADDR_TAC];
  bool    enabled = tac & 0x04;
  bool    bit = (gb->timer.div_counter >> timer_bit(tac)) & 1;
  return enabled && bit;
}

// Increment TIMA. On overflow it reads 0 for one M-cycle, then reloads TMA and
// raises the timer interrupt (modeled by timer_reload_delay).
static void tima_increment(void) {
  uint8_t t = gb->memory[ADDR_TIMA];
  if (t == 0xFF) {
    gb->memory[ADDR_TIMA] = 0x00;
    gb->timer.reload_delay = 4;
  } else {
    gb->memory[ADDR_TIMA] = (uint8_t)(t + 1);
  }
}

// Re-run the edge detector after div_counter, TAC, or the enable bit changed.
static void timer_update_edge(void) {
  bool now = timer_input();
  if (gb->timer.prev_bit && !now) tima_increment();
  gb->timer.prev_bit = now;
}

// The APU's 512 Hz frame sequencer is clocked by the falling edge of div_counter
// bit 12, off the same divider as TIMA. Re-checked whenever div_counter changes
// (including a DIV-reset write), so a DIV write shifts the frame-sequencer phase
// exactly as on hardware — which is how the Blargg sound ROMs synchronize.
static void frame_seq_update_edge(void) {
  // Bit 12 at normal speed; in CGB double-speed the divider advances twice as fast
  // per CPU T-cycle, so bit 13 keeps the sequencer at 512 Hz wall-clock.
  int  b = gb->double_speed ? 13 : 12;
  bool now = (gb->timer.div_counter >> b) & 1;
  if (gb->apu.frame_seq_div_prev && !now) apu_frame_seq_clock();
  gb->apu.frame_seq_div_prev = now;
}

// Clear the per-M-cycle reload mark at the start of each bus advance, before its
// T-cycle ticks (the TIMA/TMA write sharing the M-cycle consumes it afterward).
void timer_mcycle_begin(void) { reloaded_this_mcycle = false; }

// Advance the divider one T-cycle.
void timer_tick(void) {
  // Service a pending TIMA reload before advancing the divider.
  if (gb->timer.reload_delay > 0 && --gb->timer.reload_delay == 0) {
    gb->memory[ADDR_TIMA] = gb->memory[ADDR_TMA];
    cpu_request_interrupt(INT_TIMER);
    reloaded_this_mcycle = true;
  }
  gb->timer.div_counter++;
  gb->memory[ADDR_DIV] = (uint8_t)(gb->timer.div_counter >> 8);
  timer_update_edge();
  frame_seq_update_edge();
}

void timer_write_div(void) {
  // Resetting the divider can drop the selected bit 1->0: a falling edge that
  // bumps TIMA (the documented DIV-write glitch).
  gb->timer.div_counter = 0;
  gb->memory[ADDR_DIV] = 0;
  timer_update_edge();
  frame_seq_update_edge();
}

void timer_write_tac(uint8_t val) {
  // Changing the selected bit or clearing enable can drop the timer input 1->0,
  // which glitches a TIMA increment. Compare the input before vs after the write
  // (each against its own selected bit, since the frequency can change too).
  //
  // The divider phase the glitch samples is NOT div_counter as it stands now: the
  // tick-before bus advanced the divider through this write's whole M-cycle before
  // the value committed, so the edge the hardware sees leads our counter. Sample
  // TAC_GLITCH_LEAD T-cycles ahead to land it on the right phase — the same kind of
  // tick-before phase correction as the serial clock's +4 and the boot divider's
  // -4. Calibrated on timer/rapid_toggle and cross-checked against the whole timer
  // suite (tim00-11, the div-trigger and reload variants) and instr_timing.
  uint8_t old = gb->memory[ADDR_TAC];
  gb->memory[ADDR_TAC] = (uint8_t)(val | 0xF8); // bits 7-3 read back as 1
  uint16_t d = (uint16_t)(gb->timer.div_counter + TAC_GLITCH_LEAD);
  bool     old_in = (old & 0x04) && ((d >> timer_bit(old)) & 1);
  bool     new_in = (val & 0x04) && ((d >> timer_bit(val)) & 1);
  if (old_in && !new_in) tima_increment();
  gb->timer.prev_bit = timer_input(); // live value, for the following per-T edges
}

void timer_write_tima(uint8_t val) {
  // On the exact M-cycle TIMA reloads from TMA, the CPU's write is ignored —
  // the reload wins (tima_write_reloading). Writing during the earlier
  // overflow-pending window instead cancels the reload and keeps the new value.
  if (reloaded_this_mcycle) return;
  gb->timer.reload_delay = 0;
  gb->memory[ADDR_TIMA] = val;
}

void timer_write_tma(uint8_t val) {
  gb->memory[ADDR_TMA] = val;
  // A TMA write on the reload M-cycle is seen before the latch reads it, so the
  // freshly written value is what lands in TIMA (tma_write_reloading).
  if (reloaded_this_mcycle) gb->memory[ADDR_TIMA] = val;
}

// apu.c — audio processing unit.
//
// Four channels: two squares (ch1 with a frequency sweep), the wave-table
// channel, and the LFSR noise channel, mixed through NR50/51/52. A 512 Hz frame
// sequencer clocks the length counters (steps 0/2/4/6), the sweep (2/6), and the
// volume envelopes (7). Each channel's DAC maps its 0-15 level to -1..+1; a
// DC-blocking high-pass (as on real hardware) stops the asymmetric swing from
// leaving an offset that clicks on note on/off.
//
// The CPU clock is resampled to 44.1 kHz with a fractional accumulator; stereo
// samples go to the active frontend via plat_audio_push.
#include "gb.h"
#include <stdio.h>
#include <stdlib.h>

#define SAMPLE_RATE 44100
#define HP_CHARGE   0.999958f // DC high-pass coefficient at 44.1 kHz
#define BUF_FLOATS  (int)(sizeof gb->apu.buffer / sizeof gb->apu.buffer[0])

// Duty patterns: one bit per eighth of the period (1 = high). 12.5/25/50/75%.
static const uint8_t DUTY[4] = {0x01, 0x81, 0x87, 0x7E};
// Wave output level shifts for NR32 bits 6-5: mute / 100% / 50% / 25%.
static const int     WAVE_SHIFT[4] = {4, 0, 1, 2};
// Noise period divisors for NR43 bits 2-0.
static const int     NOISE_DIV[8] = {8, 16, 32, 48, 64, 80, 96, 112};

static const double CYCLES_PER_SAMPLE = (double)GB_CPU_HZ / SAMPLE_RATE;
static bool         audio_on;   // true once the frontend's audio sink is ready
static float        hp_l, hp_r; // high-pass state per side
static FILE        *dump;       // optional raw f32 capture (GB_AUDIO_DUMP)

bool apu_init(void) {
  audio_on = plat_audio_init();

  const char *path = getenv("GB_AUDIO_DUMP"); // headless verification aid
  if (path) dump = fopen(path, "wb");
  return audio_on;
}

static void clock_env(uint8_t *vol, int *timer, uint8_t nrx2) {
  int period = nrx2 & 0x07;
  if (period == 0) return;
  if (--*timer <= 0) {
    *timer = period;
    if (nrx2 & 0x08) {
      if (*vol < 15) (*vol)++;
    } else {
      if (*vol > 0) (*vol)--;
    }
  }
}

static void clock_len(bool *enabled, int *length, bool len_enable) {
  if (len_enable && *length > 0)
    if (--*length == 0) *enabled = false;
}

static int square_period(uint16_t nr3, uint16_t nr4) {
  int freq = ((gb->memory[nr4] & 7) << 8) | gb->memory[nr3];
  return (2048 - freq) * 4;
}

static int square_out(SquareChannel *c, uint16_t nr1) {
  if (!c->enabled) return 0;
  int duty_bit = (DUTY[gb->memory[nr1] >> 6] >> c->duty_pos) & 1;
  return duty_bit ? c->volume : 0;
}

// NRx4 length-counter quirks, applied on every NRx4 write before the channel
// trigger. Enabling the length counter (bit 6 0->1) during a frame-seq phase
// whose next step won't clock length decrements it once immediately; a trigger
// reloading a zeroed counter to max takes the same extra clock. Returns true
// when the trigger bit is set.
static bool nrx4_length(bool *enabled, int *length, int max, uint8_t old, uint8_t val) {
  bool next_clocks_len = (gb->apu.frame_seq_step & 1) == 0;
  bool prev_en = old & 0x40, new_en = val & 0x40, trig = val & 0x80;
  if (!next_clocks_len && new_en && !prev_en && *length > 0)
    if (--*length == 0 && !trig) *enabled = false;
  if (trig && *length == 0) {
    *length = max;
    if (!next_clocks_len && new_en) (*length)--;
  }
  return trig;
}

static void trigger_square(SquareChannel *c, uint16_t nr2, uint16_t nr3, uint16_t nr4) {
  c->dac_on = (gb->memory[nr2] & 0xF8) != 0;
  c->enabled = c->dac_on;
  c->freq_timer = square_period(nr3, nr4);
  c->volume = gb->memory[nr2] >> 4;
  c->env_timer = gb->memory[nr2] & 0x07;
}

// Channel 1's next sweep frequency; an overflow past 2047 disables the channel.
// A calc in negate mode latches sweep_neg_used: clearing NR10's negate bit
// afterwards (before the next trigger) immediately disables the channel.
static int sweep_calc(void) {
  uint8_t nr10 = gb->memory[ADDR_NR10];
  int     delta = gb->apu.ch1.sweep_freq >> (nr10 & 7);
  int     nf;
  if (nr10 & 0x08) {
    nf = gb->apu.ch1.sweep_freq - delta;
    gb->apu.ch1.sweep_neg_used = true;
  } else {
    nf = gb->apu.ch1.sweep_freq + delta;
  }
  if (nf > 2047) gb->apu.ch1.enabled = false;
  return nf;
}

static void trigger_ch1(void) {
  trigger_square(&gb->apu.ch1, ADDR_NR12, ADDR_NR13, ADDR_NR14);
  uint8_t nr10 = gb->memory[ADDR_NR10];
  int     period = (nr10 >> 4) & 7, shift = nr10 & 7;
  gb->apu.ch1.sweep_freq = ((gb->memory[ADDR_NR14] & 7) << 8) | gb->memory[ADDR_NR13];
  gb->apu.ch1.sweep_timer = period ? period : 8;
  gb->apu.ch1.sweep_on = period != 0 || shift != 0;
  gb->apu.ch1.sweep_neg_used = false;
  if (shift != 0) sweep_calc(); // immediate overflow check
}

static void clock_sweep(void) {
  if (!gb->apu.ch1.sweep_on || --gb->apu.ch1.sweep_timer > 0) return;
  uint8_t nr10 = gb->memory[ADDR_NR10];
  int     period = (nr10 >> 4) & 7;
  gb->apu.ch1.sweep_timer = period ? period : 8;
  if (period == 0) return;

  int nf = sweep_calc();
  if (nf <= 2047 && (nr10 & 7) != 0) {
    gb->apu.ch1.sweep_freq = (uint16_t)nf;
    gb->memory[ADDR_NR13] = nf & 0xFF;
    gb->memory[ADDR_NR14] = (uint8_t)((gb->memory[ADDR_NR14] & 0xF8) | ((nf >> 8) & 7));
    sweep_calc(); // second overflow check after writeback
  }
}

static int wave_period(void) {
  int freq = ((gb->memory[ADDR_NR34] & 7) << 8) | gb->memory[ADDR_NR33];
  return (2048 - freq) * 2;
}

static void wave_step(void) {
  gb->apu.ch3.position = (gb->apu.ch3.position + 1) & 31;
  uint8_t byte = gb->memory[ADDR_WAVE + gb->apu.ch3.position / 2];
  gb->apu.ch3.sample = (gb->apu.ch3.position & 1) ? (byte & 0x0F) : (byte >> 4);
}

static int wave_out(void) {
  if (!gb->apu.ch3.enabled) return 0;
  return gb->apu.ch3.sample >> WAVE_SHIFT[(gb->memory[ADDR_NR32] >> 5) & 3];
}

// DMG wave-RAM CPU-access timing. apu_step ticks per T and records which byte the
// channel exposes each T (see wave_access_tick); the CPU samples it back a few T
// because the tick-before bus advances the APU a whole M-cycle before the access
// commits. A read/write samples at WAVE_ACCESS_LEAD; a trigger's corruption window
// is 2 T earlier (it interrupts the byte the channel reads on the next cycle).
#define WAVE_RING_MASK    31u
#define WAVE_WINDOW       1                // T-cycles the access window stays open per fetch
#define WAVE_ACCESS_LEAD  6                // T back a read/write samples the window
#define WAVE_CORRUPT_LEAD 4                // T back a trigger samples it
static uint8_t wave_acc_slot_at(int lead); // per-T wave access window (defined below)

static void trigger_wave(void) {
  // DMG wave-RAM corruption: triggering CH3 while it is enabled and inside its
  // wave-read window scrambles the start of wave RAM with the block being read.
  // The CGB does not have this bug (10-wave trigger while on / 12-wave).
  if (!gb_is_cgb() && gb->apu.ch3.enabled) {
    uint8_t b = wave_acc_slot_at(WAVE_CORRUPT_LEAD); // byte index, or 0xFF if closed
    if (b < 16) {
      if (b < 4) {
        gb->memory[ADDR_WAVE] = gb->memory[ADDR_WAVE + b];
      } else {
        uint8_t base = b & (uint8_t)~3u;
        for (int j = 0; j < 4; j++) gb->memory[ADDR_WAVE + j] = gb->memory[ADDR_WAVE + base + j];
      }
    }
  }
  gb->apu.ch3.dac_on = gb->memory[ADDR_NR30] & 0x80;
  gb->apu.ch3.enabled = gb->apu.ch3.dac_on;
  gb->apu.ch3.freq_timer = wave_period();
  gb->apu.ch3.position = 0;
}

// While CH3 plays, the CPU may only touch wave RAM on the cycle the channel itself
// fetches a byte; otherwise a read sees 0xFF and a write is dropped. The byte
// exposed is the one the channel is reading (position>>1), independent of the
// address. Record per T which byte index is exposed (0xFF = window closed); the
// access reads it back (see the lead constants above).
static void wave_access_tick(bool fetched) {
  WaveChannel *c = &gb->apu.ch3;
  if (fetched) c->acc_open = WAVE_WINDOW;
  uint8_t slot = 0xFF;
  // CGB: wave RAM is readable on *every* cycle the channel is on (no 1-T window),
  // always exposing the byte at the current play position. DMG only exposes it
  // during the access window right after a fetch. Both sample through this per-T
  // ring so the access lands at the correct sub-M-cycle phase (WAVE_ACCESS_LEAD).
  if (c->enabled && (gb_is_cgb() || c->acc_open > 0)) slot = (uint8_t)(c->position >> 1);
  if (c->acc_open > 0) c->acc_open--;
  c->acc_ring[c->acc_t & WAVE_RING_MASK] = slot;
  c->acc_t++;
}

static uint8_t wave_acc_slot_at(int lead) {
  WaveChannel *c = &gb->apu.ch3;
  return c->acc_ring[(c->acc_t - 1u - (uint64_t)lead) & WAVE_RING_MASK];
}

uint8_t apu_wave_read(uint16_t addr) {
  if (!gb->apu.ch3.enabled) return gb->memory[addr];
  // Exposed byte sampled from the per-T ring (correct sub-M-cycle phase). CGB: ring
  // open every cycle while on (always a valid slot); DMG: open only in the access
  // window, else 0xFF.
  uint8_t slot = wave_acc_slot_at(WAVE_ACCESS_LEAD);
  return slot < 16 ? gb->memory[ADDR_WAVE + slot] : 0xFF;
}

void apu_wave_write(uint16_t addr, uint8_t val) {
  if (!gb->apu.ch3.enabled) {
    gb->memory[addr] = val;
    return;
  }
  uint8_t slot = wave_acc_slot_at(WAVE_ACCESS_LEAD);
  if (slot < 16) gb->memory[ADDR_WAVE + slot] = val;
}

static int noise_period(void) {
  uint8_t nr43 = gb->memory[ADDR_NR43];
  return NOISE_DIV[nr43 & 7] << (nr43 >> 4);
}

static void noise_step(void) {
  int x = (gb->apu.ch4.lfsr & 1) ^ ((gb->apu.ch4.lfsr >> 1) & 1);
  gb->apu.ch4.lfsr = (uint16_t)((gb->apu.ch4.lfsr >> 1) | (x << 14));
  if (gb->memory[ADDR_NR43] & 0x08) // 7-bit width: also feed bit 6
    gb->apu.ch4.lfsr = (uint16_t)((gb->apu.ch4.lfsr & ~0x40) | (x << 6));
}

static int noise_out(void) {
  if (!gb->apu.ch4.enabled) return 0;
  return (~gb->apu.ch4.lfsr & 1) ? gb->apu.ch4.volume : 0;
}

static void trigger_noise(void) {
  gb->apu.ch4.dac_on = (gb->memory[ADDR_NR42] & 0xF8) != 0;
  gb->apu.ch4.enabled = gb->apu.ch4.dac_on;
  gb->apu.ch4.freq_timer = noise_period();
  gb->apu.ch4.volume = gb->memory[ADDR_NR42] >> 4;
  gb->apu.ch4.env_timer = gb->memory[ADDR_NR42] & 0x07;
  gb->apu.ch4.lfsr = 0x7FFF;
}

void apu_write(uint16_t addr, uint8_t val) {
  bool power = gb->memory[ADDR_NR52] & 0x80;
  if (!power && addr != ADDR_NR52) {
    // DMG quirk: while the APU is off the length counters are still writable (the
    // length-load registers), but every other write is ignored. On the CGB the
    // length registers are NOT writable while off — every write is ignored
    // (11-regs after power).
    if (!gb_is_cgb()) {
      switch (addr) {
        case ADDR_NR11: gb->apu.ch1.length = 64 - (val & 0x3F); break;
        case ADDR_NR21: gb->apu.ch2.length = 64 - (val & 0x3F); break;
        case ADDR_NR31: gb->apu.ch3.length = 256 - val; break;
        case ADDR_NR41: gb->apu.ch4.length = 64 - (val & 0x3F); break;
      }
    }
    return;
  }

  if (addr == ADDR_NR52) {
    if (val & 0x80) {
      if (!power) { // power on: reset the frame sequencer and channel phases
        gb->apu.frame_seq_step = 0;
        gb->apu.ch1.duty_pos = gb->apu.ch2.duty_pos = 0;
        gb->apu.ch3.position = 0;
      }
      gb->memory[ADDR_NR52] = (uint8_t)(0x80 | (gb->memory[ADDR_NR52] & 0x0F));
    } else { // power off: clear every sound register and silence the channels
      for (uint16_t a = 0xFF10; a <= 0xFF25; a++) gb->memory[a] = 0;
      gb->memory[ADDR_NR52] = 0x00;
      gb->apu.ch1.enabled = gb->apu.ch2.enabled = gb->apu.ch3.enabled = gb->apu.ch4.enabled = false;
      // On the DMG the length counters keep their value through power-off; on the
      // CGB they are cleared too (08-len ctr during power / 11-regs after power).
      if (gb_is_cgb()) {
        gb->apu.ch1.length = gb->apu.ch2.length = 0;
        gb->apu.ch3.length = gb->apu.ch4.length = 0;
      }
    }
    return;
  }

  uint8_t old = gb->memory[addr];
  gb->memory[addr] = val;
  switch (addr) {
    case ADDR_NR10:
      // Clearing negate after a negate-mode calc disables the channel at once.
      if (gb->apu.ch1.sweep_neg_used && !(val & 0x08)) gb->apu.ch1.enabled = false;
      break;
    case ADDR_NR11: gb->apu.ch1.length = 64 - (val & 0x3F); break;
    case ADDR_NR12:
      gb->apu.ch1.dac_on = (val & 0xF8) != 0;
      if (!gb->apu.ch1.dac_on) gb->apu.ch1.enabled = false;
      break;
    case ADDR_NR14:
      if (nrx4_length(&gb->apu.ch1.enabled, &gb->apu.ch1.length, 64, old, val)) trigger_ch1();
      break;
    case ADDR_NR21: gb->apu.ch2.length = 64 - (val & 0x3F); break;
    case ADDR_NR22:
      gb->apu.ch2.dac_on = (val & 0xF8) != 0;
      if (!gb->apu.ch2.dac_on) gb->apu.ch2.enabled = false;
      break;
    case ADDR_NR24:
      if (nrx4_length(&gb->apu.ch2.enabled, &gb->apu.ch2.length, 64, old, val))
        trigger_square(&gb->apu.ch2, ADDR_NR22, ADDR_NR23, ADDR_NR24);
      break;
    case ADDR_NR30:
      gb->apu.ch3.dac_on = val & 0x80;
      if (!gb->apu.ch3.dac_on) gb->apu.ch3.enabled = false;
      break;
    case ADDR_NR31: gb->apu.ch3.length = 256 - val; break;
    case ADDR_NR34:
      if (nrx4_length(&gb->apu.ch3.enabled, &gb->apu.ch3.length, 256, old, val)) trigger_wave();
      break;
    case ADDR_NR41: gb->apu.ch4.length = 64 - (val & 0x3F); break;
    case ADDR_NR42:
      gb->apu.ch4.dac_on = (val & 0xF8) != 0;
      if (!gb->apu.ch4.dac_on) gb->apu.ch4.enabled = false;
      break;
    case ADDR_NR44:
      if (nrx4_length(&gb->apu.ch4.enabled, &gb->apu.ch4.length, 64, old, val)) trigger_noise();
      break;
  }
}

// 512 Hz: length on even steps, sweep on 2/6, envelope on 7.
static void clock_frame_seq(void) {
  int s = gb->apu.frame_seq_step;
  if ((s & 1) == 0) {
    clock_len(&gb->apu.ch1.enabled, &gb->apu.ch1.length, gb->memory[ADDR_NR14] & 0x40);
    clock_len(&gb->apu.ch2.enabled, &gb->apu.ch2.length, gb->memory[ADDR_NR24] & 0x40);
    clock_len(&gb->apu.ch3.enabled, &gb->apu.ch3.length, gb->memory[ADDR_NR34] & 0x40);
    clock_len(&gb->apu.ch4.enabled, &gb->apu.ch4.length, gb->memory[ADDR_NR44] & 0x40);
  }
  if (s == 2 || s == 6) clock_sweep();
  if (s == 7) {
    clock_env(&gb->apu.ch1.volume, &gb->apu.ch1.env_timer, gb->memory[ADDR_NR12]);
    clock_env(&gb->apu.ch2.volume, &gb->apu.ch2.env_timer, gb->memory[ADDR_NR22]);
    clock_env(&gb->apu.ch4.volume, &gb->apu.ch4.env_timer, gb->memory[ADDR_NR42]);
  }
  gb->apu.frame_seq_step = (s + 1) & 7;
}

// Advance the frame sequencer one step. Called by the timer on each falling edge
// of DIV bit 12 (512 Hz), but only takes effect while the APU is powered.
void apu_frame_seq_clock(void) {
  if (gb->memory[ADDR_NR52] & 0x80) clock_frame_seq();
}

static float dac(int digital, bool on) { return on ? (digital / 7.5f - 1.0f) : 0.0f; }

static float highpass(float *cap, float in) {
  float out = in - *cap;
  *cap = in - out * HP_CHARGE;
  return out;
}

static float clampf(float x) { return x < -1.0f ? -1.0f : x > 1.0f ? 1.0f : x; }

static void flush_audio(void) {
  if (dump) fwrite(gb->apu.buffer, sizeof(float), (size_t)gb->apu.len, dump);
  if (audio_on) plat_audio_push(gb->apu.buffer, gb->apu.len);
  gb->apu.len = 0;
}

// --split: both cores produce their own interleaved stereo buffers; combine them
// into one output (player 1 -> left, player 2 -> right) and queue it once. Called
// from the main loop after both cores have advanced a frame, so the per-core
// auto-flush in emit_sample is suppressed while linked (the buffers stay short of
// BUF_FLOATS within a frame). The two cores run identical cycle counts, so their
// sample counts match; min() guards the rare fractional off-by-one.
void apu_mix_flush(void) {
  GB *p1 = &gb_cores[0], *p2 = &gb_cores[1];
  int n = p1->apu.len < p2->apu.len ? p1->apu.len : p2->apu.len;
  if (n >= 2) {
    static float mix[BUF_FLOATS];
    for (int i = 0; i + 1 < n; i += 2) {
      mix[i] = p1->apu.buffer[i];
      mix[i + 1] = p2->apu.buffer[i + 1];
    }
    if (dump) fwrite(mix, sizeof(float), (size_t)(n & ~1), dump);
    if (audio_on) plat_audio_push(mix, n & ~1);
  }
  p1->apu.len = 0;
  p2->apu.len = 0;
}

static void emit_sample(void) {
  int  digital[4] = {square_out(&gb->apu.ch1, ADDR_NR11), square_out(&gb->apu.ch2, ADDR_NR21),
                     wave_out(), noise_out()};
  bool dac_on[4] = {gb->apu.ch1.dac_on, gb->apu.ch2.dac_on, gb->apu.ch3.dac_on, gb->apu.ch4.dac_on};

  uint8_t nr51 = gb->memory[ADDR_NR51];
  float   left = 0, right = 0;
  for (int i = 0; i < 4; i++) {
    float d = dac(digital[i], dac_on[i]);
    if (nr51 & (0x10 << i)) left += d;
    if (nr51 & (0x01 << i)) right += d;
  }

  uint8_t nr50 = gb->memory[ADDR_NR50];
  left *= (float)(((nr50 >> 4) & 7) + 1) / 32.0f; // 4 channels * 8 volume steps
  right *= (float)((nr50 & 7) + 1) / 32.0f;

  gb->apu.buffer[gb->apu.len++] = clampf(highpass(&hp_l, left));
  gb->apu.buffer[gb->apu.len++] = clampf(highpass(&hp_r, right));
  // While linked the main loop drives the combined flush (apu_mix_flush); just
  // cap the buffer so a stall can't overrun it.
  if (gb->apu.len >= BUF_FLOATS) {
    if (link_enabled)
      gb->apu.len = 0;
    else
      flush_audio();
  }
}

void apu_step(int cycles) {
  bool power = gb->memory[ADDR_NR52] & 0x80;
  bool emit = audio_on || dump;

  for (int i = 0; i < cycles; i++) {
    bool wave_fetch = false;
    if (power) {
      if (--gb->apu.ch1.freq_timer <= 0) {
        gb->apu.ch1.freq_timer = square_period(ADDR_NR13, ADDR_NR14);
        gb->apu.ch1.duty_pos = (gb->apu.ch1.duty_pos + 1) & 7;
      }
      if (--gb->apu.ch2.freq_timer <= 0) {
        gb->apu.ch2.freq_timer = square_period(ADDR_NR23, ADDR_NR24);
        gb->apu.ch2.duty_pos = (gb->apu.ch2.duty_pos + 1) & 7;
      }
      if (--gb->apu.ch3.freq_timer <= 0) {
        gb->apu.ch3.freq_timer = wave_period();
        wave_step();
        wave_fetch = true;
      }
      if (--gb->apu.ch4.freq_timer <= 0) {
        gb->apu.ch4.freq_timer = noise_period();
        noise_step();
      }
    }
    wave_access_tick(wave_fetch);
    if (emit) {
      gb->apu.sample_accum += 1.0;
      if (gb->apu.sample_accum >= CYCLES_PER_SAMPLE) {
        gb->apu.sample_accum -= CYCLES_PER_SAMPLE;
        emit_sample();
      }
    }
  }
}

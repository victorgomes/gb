// cpu.c — Sharp SM83 core: full fetch/decode/execute + interrupt servicing.
//
// Opcodes are decoded algorithmically from their bit layout rather than via a
// 512-case switch. Each byte splits into:  x = bits 7-6, y = bits 5-3,
// z = bits 2-0, and within y:  p = bits 5-4, q = bit 3. The regular operand
// grids (LD r,r' / ALU A,r / the whole 0xCB block) fall straight out of this;
// only the irregular opcodes need explicit handling. See the canonical table at
// https://gb-archive.github.io/salvage/decoding_gbz80_opcodes/Decoding%20Gamboy%20Z80%20Opcodes.html
#include "gb.h"
#include <stdlib.h> // getenv (GB_NOSEEDVRAM escape hatch in cpu_init_postboot)
#include <string.h>

// F register flag bits.
#define FLAG_Z 0x80
#define FLAG_N 0x40
#define FLAG_H 0x20
#define FLAG_C 0x10

static inline void set_flags(bool z, bool n, bool h, bool c) {
  gb->cpu.regs.f =
      (uint8_t)((z ? FLAG_Z : 0) | (n ? FLAG_N : 0) | (h ? FLAG_H : 0) | (c ? FLAG_C : 0));
}

// Bus + fetch + stack helpers. Every CPU access is a timed M-cycle (cpu_read /
// cpu_write), so the rest of the machine catches up between sub-instruction
// accesses rather than all at once after the instruction.
static inline uint8_t  rb(uint16_t a) { return cpu_read(a); }
static inline void     wb(uint16_t a, uint8_t v) { cpu_write(a, v); }
static inline uint8_t  fetch8(void) { return cpu_read(gb->cpu.pc++); }
static inline uint16_t fetch16(void) {
  uint8_t lo = fetch8(), hi = fetch8();
  return (uint16_t)(lo | (hi << 8));
}
static inline void push16(uint16_t v) {
  wb(--gb->cpu.sp, (uint8_t)(v >> 8));
  wb(--gb->cpu.sp, (uint8_t)(v & 0xFF));
}
static inline uint16_t pop16(void) {
  uint8_t lo = rb(gb->cpu.sp++), hi = rb(gb->cpu.sp++);
  return (uint16_t)(lo | (hi << 8));
}

// r[]:  0=B 1=C 2=D 3=E 4=H 5=L 6=(HL) 7=A
static uint8_t get_r(int i) {
  switch (i) {
    case 0: return gb->cpu.regs.b;
    case 1: return gb->cpu.regs.c;
    case 2: return gb->cpu.regs.d;
    case 3: return gb->cpu.regs.e;
    case 4: return gb->cpu.regs.h;
    case 5: return gb->cpu.regs.l;
    case 6: return rb(gb_hl());
    default: return gb->cpu.regs.a;
  }
}
static void set_r(int i, uint8_t v) {
  switch (i) {
    case 0: gb->cpu.regs.b = v; break;
    case 1: gb->cpu.regs.c = v; break;
    case 2: gb->cpu.regs.d = v; break;
    case 3: gb->cpu.regs.e = v; break;
    case 4: gb->cpu.regs.h = v; break;
    case 5: gb->cpu.regs.l = v; break;
    case 6: wb(gb_hl(), v); break;
    default: gb->cpu.regs.a = v; break;
  }
}

// rp[]: 0=BC 1=DE 2=HL 3=SP    rp2[]: 0=BC 1=DE 2=HL 3=AF
static uint16_t get_rp(int i) {
  switch (i) {
    case 0: return gb_bc();
    case 1: return gb_de();
    case 2: return gb_hl();
    default: return gb->cpu.sp;
  }
}
static void set_rp(int i, uint16_t v) {
  switch (i) {
    case 0: gb_set_bc(v); break;
    case 1: gb_set_de(v); break;
    case 2: gb_set_hl(v); break;
    default: gb->cpu.sp = v; break;
  }
}
static uint16_t get_rp2(int i) {
  switch (i) {
    case 0: return gb_bc();
    case 1: return gb_de();
    case 2: return gb_hl();
    default: return gb_af();
  }
}
static void set_rp2(int i, uint16_t v) {
  switch (i) {
    case 0: gb_set_bc(v); break;
    case 1: gb_set_de(v); break;
    case 2: gb_set_hl(v); break;
    default: gb_set_af(v); break;
  }
}

// cc[]: 0=NZ 1=Z 2=NC 3=C
static bool cond(int i) {
  switch (i) {
    case 0: return !(gb->cpu.regs.f & FLAG_Z);
    case 1: return (gb->cpu.regs.f & FLAG_Z);
    case 2: return !(gb->cpu.regs.f & FLAG_C);
    default: return (gb->cpu.regs.f & FLAG_C);
  }
}

// alu[]: 0=ADD 1=ADC 2=SUB 3=SBC 4=AND 5=XOR 6=OR 7=CP
static void alu_op(int op, uint8_t v) {
  uint8_t a = gb->cpu.regs.a;
  uint8_t carry = (gb->cpu.regs.f & FLAG_C) ? 1 : 0;
  switch (op) {
    case 0: {
      unsigned r = a + v;
      set_flags((uint8_t)r == 0, false, (a & 0xF) + (v & 0xF) > 0xF, r > 0xFF);
      gb->cpu.regs.a = (uint8_t)r;
    } break;
    case 1: {
      unsigned r = a + v + carry;
      set_flags((uint8_t)r == 0, false, (a & 0xF) + (v & 0xF) + carry > 0xF, r > 0xFF);
      gb->cpu.regs.a = (uint8_t)r;
    } break;
    case 2: {
      unsigned r = a - v;
      set_flags((uint8_t)r == 0, true, (a & 0xF) < (v & 0xF), a < v);
      gb->cpu.regs.a = (uint8_t)r;
    } break;
    case 3: {
      unsigned r = a - v - carry;
      set_flags((uint8_t)r == 0, true, (a & 0xF) < (v & 0xF) + carry, a < (unsigned)v + carry);
      gb->cpu.regs.a = (uint8_t)r;
    } break;
    case 4:
      gb->cpu.regs.a = a & v;
      set_flags(gb->cpu.regs.a == 0, false, true, false);
      break;
    case 5:
      gb->cpu.regs.a = a ^ v;
      set_flags(gb->cpu.regs.a == 0, false, false, false);
      break;
    case 6:
      gb->cpu.regs.a = a | v;
      set_flags(gb->cpu.regs.a == 0, false, false, false);
      break;
    case 7: {
      uint8_t r = a - v; // CP: like SUB but discard the result
      set_flags(r == 0, true, (a & 0xF) < (v & 0xF), a < v);
    } break;
  }
}

static uint8_t inc8(uint8_t v) {
  uint8_t r = v + 1;
  set_flags(r == 0, false, (v & 0xF) == 0xF, gb->cpu.regs.f & FLAG_C); // C preserved
  return r;
}
static uint8_t dec8(uint8_t v) {
  uint8_t r = v - 1;
  set_flags(r == 0, true, (v & 0xF) == 0, gb->cpu.regs.f & FLAG_C); // C preserved
  return r;
}
static void add_hl(uint16_t v) {
  uint16_t hl = gb_hl();
  unsigned r = hl + v;
  set_flags(gb->cpu.regs.f & FLAG_Z, false, // Z preserved
            (hl & 0x0FFF) + (v & 0x0FFF) > 0x0FFF, r > 0xFFFF);
  gb_set_hl((uint16_t)r);
}
// Shared by ADD SP,e and LD HL,SP+e. H/C come from the unsigned low-byte add.
static uint16_t add_sp_e(int8_t e) {
  uint16_t sp = gb->cpu.sp;
  uint8_t  lo = sp & 0xFF, ue = (uint8_t)e;
  set_flags(false, false, (lo & 0xF) + (ue & 0xF) > 0xF, (unsigned)lo + ue > 0xFF);
  return (uint16_t)(sp + e);
}

static void daa(void) {
  uint8_t a = gb->cpu.regs.a;
  bool    n = gb->cpu.regs.f & FLAG_N, h = gb->cpu.regs.f & FLAG_H, c = gb->cpu.regs.f & FLAG_C;
  uint8_t adj = 0;
  bool    newc = c;
  if (n) { // after a subtraction
    if (h) adj |= 0x06;
    if (c) adj |= 0x60;
    a -= adj;
  } else { // after an addition
    if (h || (a & 0x0F) > 0x09) adj |= 0x06;
    if (c || a > 0x99) {
      adj |= 0x60;
      newc = true;
    }
    a += adj;
  }
  gb->cpu.regs.a = a;
  gb->cpu.regs.f = (uint8_t)((a == 0 ? FLAG_Z : 0) | (n ? FLAG_N : 0) | (newc ? FLAG_C : 0));
}

// rot[]: 0=RLC 1=RRC 2=RL 3=RR 4=SLA 5=SRA 6=SWAP 7=SRL. Sets all flags.
static uint8_t rot_op(int op, uint8_t v) {
  uint8_t c = (gb->cpu.regs.f & FLAG_C) ? 1 : 0, r = 0;
  bool    carry = false;
  switch (op) {
    case 0:
      carry = v & 0x80;
      r = (uint8_t)((v << 1) | (carry ? 1 : 0));
      break;
    case 1:
      carry = v & 0x01;
      r = (uint8_t)((v >> 1) | (carry ? 0x80 : 0));
      break;
    case 2:
      carry = v & 0x80;
      r = (uint8_t)((v << 1) | c);
      break;
    case 3:
      carry = v & 0x01;
      r = (uint8_t)((v >> 1) | (c << 7));
      break;
    case 4:
      carry = v & 0x80;
      r = (uint8_t)(v << 1);
      break;
    case 5:
      carry = v & 0x01;
      r = (uint8_t)((v >> 1) | (v & 0x80));
      break;
    case 6:
      r = (uint8_t)((v >> 4) | (v << 4));
      carry = false;
      break;
    case 7:
      carry = v & 0x01;
      r = (uint8_t)(v >> 1);
      break;
  }
  set_flags(r == 0, false, false, carry);
  return r;
}

// Base T-cycle counts; conditional ops list the NOT-TAKEN cost and add the
// taken delta in-line. 0xCB is a placeholder (exec_cb computes its own cost).
// clang-format off
static const uint8_t cycles_base[256] = {
//  0   1   2   3   4   5   6   7   8   9   A   B   C   D   E   F
     4, 12,  8,  8,  4,  4,  8,  4, 20,  8,  8,  8,  4,  4,  8,  4, // 0x
     4, 12,  8,  8,  4,  4,  8,  4, 12,  8,  8,  8,  4,  4,  8,  4, // 1x
     8, 12,  8,  8,  4,  4,  8,  4,  8,  8,  8,  8,  4,  4,  8,  4, // 2x
     8, 12,  8,  8, 12, 12, 12,  4,  8,  8,  8,  8,  4,  4,  8,  4, // 3x
     4,  4,  4,  4,  4,  4,  8,  4,  4,  4,  4,  4,  4,  4,  8,  4, // 4x
     4,  4,  4,  4,  4,  4,  8,  4,  4,  4,  4,  4,  4,  4,  8,  4, // 5x
     4,  4,  4,  4,  4,  4,  8,  4,  4,  4,  4,  4,  4,  4,  8,  4, // 6x
     8,  8,  8,  8,  8,  8,  4,  8,  4,  4,  4,  4,  4,  4,  8,  4, // 7x
     4,  4,  4,  4,  4,  4,  8,  4,  4,  4,  4,  4,  4,  4,  8,  4, // 8x
     4,  4,  4,  4,  4,  4,  8,  4,  4,  4,  4,  4,  4,  4,  8,  4, // 9x
     4,  4,  4,  4,  4,  4,  8,  4,  4,  4,  4,  4,  4,  4,  8,  4, // Ax
     4,  4,  4,  4,  4,  4,  8,  4,  4,  4,  4,  4,  4,  4,  8,  4, // Bx
     8, 12, 12, 16, 12, 16,  8, 16,  8, 16, 12,  4, 12, 24,  8, 16, // Cx
     8, 12, 12,  4, 12, 16,  8, 16,  8, 16, 12,  4, 12,  4,  8, 16, // Dx
    12, 12,  8,  4,  4, 16,  8, 16, 16,  4, 16,  4,  4,  4,  8, 16, // Ex
    12, 12,  8,  4,  4, 16,  8, 16, 12,  8, 16,  4,  4,  4,  8, 16, // Fx
};
// clang-format on

static int exec_cb(void) {
  uint8_t op = fetch8();
  int     x = op >> 6, y = (op >> 3) & 7, z = op & 7;
  switch (x) {
    case 0: set_r(z, rot_op(y, get_r(z))); break; // rotate / shift
    case 1: {
      uint8_t v = get_r(z); // BIT y,r
      set_flags(!(v & (1 << y)), false, true, gb->cpu.regs.f & FLAG_C);
    } break;
    case 2: set_r(z, (uint8_t)(get_r(z) & ~(1 << y))); break; // RES y,r
    case 3: set_r(z, (uint8_t)(get_r(z) | (1 << y))); break;  // SET y,r
  }
  if (z == 6) return x == 1 ? 12 : 16; // (HL) operand
  return 8;
}

// x==0 quadrant: NOP/STOP, relative jumps, 16-bit loads, INC/DEC, LD r,n, and
// the accumulator ops (rotates, DAA, CPL, SCF, CCF). *cyc gets the taken-branch
// penalty for JR cc.
static void exec_x0(int y, int z, int *cyc) {
  int p = y >> 1, q = y & 1;
  switch (z) {
    case 0:
      switch (y) {
        case 0: break; // NOP
        case 1: {
          uint16_t a = fetch16(); // LD (nn),SP
          wb(a, (uint8_t)(gb->cpu.sp & 0xFF));
          wb((uint16_t)(a + 1), (uint8_t)(gb->cpu.sp >> 8));
        } break;
        case 2: // STOP
          // CGB: if a speed switch was armed via KEY1, STOP performs it and the CPU
          // stalls ~2050 M-cycles. On DMG it stays a no-op. The 2-byte form's pad
          // 0x00 is left to run as a NOP (matching the prior 1-byte handling).
          if (gb_is_cgb() && gb->speed_switch) {
            gb->double_speed = !gb->double_speed;
            gb->speed_switch = false;
            gb->dot_phase = false;
            *cyc += 2050 * 4; // speed-switch stall, ticked by cpu_run_one's mmu_sync
          }
          break;
        case 3: {
          int8_t e = (int8_t)fetch8();
          gb->cpu.pc = (uint16_t)(gb->cpu.pc + e);
        } break; // JR e
        default: {
          int8_t e = (int8_t)fetch8(); // JR cc,e
          if (cond(y - 4)) {
            gb->cpu.pc = (uint16_t)(gb->cpu.pc + e);
            *cyc += 4;
          }
        } break;
      }
      break;
    case 1:
      if (q == 0)
        set_rp(p, fetch16()); // LD rp,nn
      else
        add_hl(get_rp(p)); // ADD HL,rp
      break;
    case 2:
      if (q == 0) switch (p) {
          case 0: wb(gb_bc(), gb->cpu.regs.a); break; // LD (BC),A
          case 1: wb(gb_de(), gb->cpu.regs.a); break; // LD (DE),A
          case 2: {
            uint16_t hl = gb_hl();
            wb(hl, gb->cpu.regs.a);
            gb_set_hl((uint16_t)(hl + 1));
          } break; // LD (HL+),A
          case 3: {
            uint16_t hl = gb_hl();
            wb(hl, gb->cpu.regs.a);
            gb_set_hl((uint16_t)(hl - 1));
          } break; // LD (HL-),A
        }
      else
        switch (p) {
          case 0: gb->cpu.regs.a = rb(gb_bc()); break; // LD A,(BC)
          case 1: gb->cpu.regs.a = rb(gb_de()); break; // LD A,(DE)
          case 2: {
            uint16_t hl = gb_hl();
            gb->cpu.regs.a = rb(hl);
            gb_set_hl((uint16_t)(hl + 1));
          } break; // LD A,(HL+)
          case 3: {
            uint16_t hl = gb_hl();
            gb->cpu.regs.a = rb(hl);
            gb_set_hl((uint16_t)(hl - 1));
          } break; // LD A,(HL-)
        }
      break;
    case 3:
      set_rp(p, (uint16_t)(get_rp(p) + (q == 0 ? 1 : -1))); // INC/DEC rp (no flags)
      break;
    case 4: set_r(y, inc8(get_r(y))); break; // INC r
    case 5: set_r(y, dec8(get_r(y))); break; // DEC r
    case 6: set_r(y, fetch8()); break;       // LD r,n
    case 7:
      switch (y) {
        case 0:
          gb->cpu.regs.a = rot_op(0, gb->cpu.regs.a);
          gb->cpu.regs.f &= (uint8_t)~FLAG_Z;
          break; // RLCA
        case 1:
          gb->cpu.regs.a = rot_op(1, gb->cpu.regs.a);
          gb->cpu.regs.f &= (uint8_t)~FLAG_Z;
          break; // RRCA
        case 2:
          gb->cpu.regs.a = rot_op(2, gb->cpu.regs.a);
          gb->cpu.regs.f &= (uint8_t)~FLAG_Z;
          break; // RLA
        case 3:
          gb->cpu.regs.a = rot_op(3, gb->cpu.regs.a);
          gb->cpu.regs.f &= (uint8_t)~FLAG_Z;
          break;              // RRA
        case 4: daa(); break; // DAA
        case 5:
          gb->cpu.regs.a = (uint8_t)~gb->cpu.regs.a;
          gb->cpu.regs.f |= FLAG_N | FLAG_H;
          break;                                                               // CPL
        case 6: set_flags(gb->cpu.regs.f & FLAG_Z, false, false, true); break; // SCF
        case 7:
          set_flags(gb->cpu.regs.f & FLAG_Z, false, false, !(gb->cpu.regs.f & FLAG_C));
          break; // CCF
      }
      break;
  }
}

// x==3 quadrant: conditional RET/JP/CALL, stack push/pop, absolute & indirect
// jumps, the 0xCB prefix, interrupt enable/disable, and RST. *cyc gets taken-
// branch penalties (and is fully replaced for CB); *ime_scheduled is cleared by DI.
static void exec_x3(int y, int z, int *cyc, bool *ime_scheduled) {
  int p = y >> 1, q = y & 1;
  switch (z) {
    case 0:
      switch (y) {
        case 0:
        case 1:
        case 2:
        case 3:        // RET cc
          cpu_idle(4); // the condition-evaluation M-cycle (taken or not)
          if (cond(y)) {
            gb->cpu.pc = pop16();
            *cyc += 12;
          }
          break;
        case 4: wb((uint16_t)(0xFF00 + fetch8()), gb->cpu.regs.a); break;  // LDH (n),A
        case 5: gb->cpu.sp = add_sp_e((int8_t)fetch8()); break;            // ADD SP,e
        case 6: gb->cpu.regs.a = rb((uint16_t)(0xFF00 + fetch8())); break; // LDH A,(n)
        case 7: gb_set_hl(add_sp_e((int8_t)fetch8())); break;              // LD HL,SP+e
      }
      break;
    case 1:
      if (q == 0)
        set_rp2(p, pop16()); // POP rp2
      else
        switch (p) {
          case 0: gb->cpu.pc = pop16(); break; // RET
          case 1:
            gb->cpu.pc = pop16();
            gb->cpu.ime = true;
            break;                             // RETI
          case 2: gb->cpu.pc = gb_hl(); break; // JP HL
          case 3: gb->cpu.sp = gb_hl(); break; // LD SP,HL
        }
      break;
    case 2:
      switch (y) {
        case 0:
        case 1:
        case 2:
        case 3: {
          uint16_t a = fetch16(); // JP cc,nn
          if (cond(y)) {
            gb->cpu.pc = a;
            *cyc += 4;
          }
        } break;
        case 4: wb((uint16_t)(0xFF00 + gb->cpu.regs.c), gb->cpu.regs.a); break;  // LDH (C),A
        case 5: wb(fetch16(), gb->cpu.regs.a); break;                            // LD (nn),A
        case 6: gb->cpu.regs.a = rb((uint16_t)(0xFF00 + gb->cpu.regs.c)); break; // LDH A,(C)
        case 7: gb->cpu.regs.a = rb(fetch16()); break;                           // LD A,(nn)
      }
      break;
    case 3:
      switch (y) {
        case 0: gb->cpu.pc = fetch16(); break; // JP nn
        case 1: *cyc = exec_cb(); break;       // 0xCB prefix
        case 6:
          gb->cpu.ime = false;
          *ime_scheduled = false;
          break;                              // DI
        case 7: gb->cpu.ime_delay = 1; break; // EI
        default: break;                       // illegal: D3 DB E3 EB
      }
      break;
    case 4: {
      uint16_t a = fetch16(); // CALL cc,nn
      if (cond(y)) {
        cpu_idle(4); // internal M-cycle between reading nn and pushing
        push16(gb->cpu.pc);
        gb->cpu.pc = a;
        *cyc += 12;
      }
    } break;
    case 5:
      if (q == 0) {
        cpu_idle(4);        // internal M-cycle before the stack writes
        push16(get_rp2(p)); // PUSH rp2
      } else if (p == 0) {
        uint16_t a = fetch16();
        cpu_idle(4); // internal M-cycle between reading nn and pushing
        push16(gb->cpu.pc);
        gb->cpu.pc = a;
      } // CALL nn
      break;                            // p=1,2,3 illegal
    case 6: alu_op(y, fetch8()); break; // ALU A,n
    case 7:
      cpu_idle(4); // internal M-cycle before the stack writes
      push16(gb->cpu.pc);
      gb->cpu.pc = (uint16_t)(y * 8);
      break; // RST
  }
}

int cpu_step(void) {
  if (gb->cpu.halted) {
    // Idle M-cycle. Tick it *first* (tick-then-sample, like every bus access), so
    // cpu_handle_interrupts then reads the interrupt line from the per-T ring at
    // the moment inside this M-cycle when the CPU actually latches it.
    cpu_idle(4);
    return 4;
  }

  // A previous EI enables IME after the instruction that follows it.
  bool ime_scheduled = (gb->cpu.ime_delay != 0);
  gb->cpu.ime_delay = 0;

  uint8_t op;
  if (gb->cpu.halt_bug) {
    op = cpu_read(gb->cpu.pc); // HALT bug: read the next opcode without advancing PC
    gb->cpu.halt_bug = false;
  } else {
    op = fetch8();
  }
  int x = op >> 6, y = (op >> 3) & 7, z = op & 7;
  int cyc = cycles_base[op];

  switch (x) {
    case 0: exec_x0(y, z, &cyc); break;
    case 1:
      if (y == 6 && z == 6) {
        // HALT (0x76). If IME is off but an interrupt is already pending, the
        // CPU doesn't halt — instead the next byte is fetched twice (HALT bug).
        if (!gb->cpu.ime && (mmu_read(ADDR_IE) & mmu_read(ADDR_IF) & 0x1F))
          gb->cpu.halt_bug = true;
        else
          gb->cpu.halted = true;
      } else {
        set_r(y, get_r(z)); // LD r,r'
      }
      break;
    case 2:
      alu_op(y, get_r(z)); // ALU A,r
      break;
    case 3: exec_x3(y, z, &cyc, &ime_scheduled); break;
  }

  if (ime_scheduled) gb->cpu.ime = true;
  return cyc;
}

// Per-model register state as that model's boot ROM hands off at 0x0100. These are
// what Mooneye's boot_regs-<model> tests check (AF BC DE HL SP). The high byte of AF
// is the model "signature" games read: DMG/SGB A=0x01, MGB/SGB2 A=0xFF, CGB A=0x11,
// AGB A=0x11 with B bit 0 set. Indexed by GBModel.
// div is the internal 16-bit divider counter at handoff, in this emulator's bus
// frame (4 T behind the raw hardware handoff value, matching the -4 phase note
// below). Each model's boot ROM runs a different number of T-cycles, leaving the
// divider at a different phase; Mooneye's boot_div-<model> tests sample DIV at a
// model-specific cadence and check the resulting sequence. The values are solved
// from the one we pass (DMG/MGB 0xABC8) using the boot_div ROMs' own leading-NOP
// calibration: boot_div[m] = 0xABC8 - 4*(leading_nops[m] - 6).
// joyp/ch1 are the JOYP (FF00) and CH1-keyed (NR52 bit 0) state at handoff, which
// Mooneye's boot_hwio-<model> tests check: the SGB boot ROM leaves no input line
// selected (JOYP 0xFF, vs DMG 0xCF) and no channel keyed (NR52 0xF0, vs the DMG
// chime's 0xF1). The other boot_hwio deltas are DIV (FF04, follows .div) and the
// PPU position (STAT/LY), handled separately.
// ppu_adv advances the PPU by that many dots at handoff, to seed the scanline
// phase the boot ROM left it in (which boot_hwio checks via STAT mode + LY). DMG
// and DMG0 leave the PPU at very different phases despite both being DMGs; only the
// ones a model test pins are non-zero (the default 0 keeps the common path inert).
typedef struct {
  uint16_t af, bc, de, hl, sp, div;
  uint8_t  joyp;
  bool     ch1;
  uint32_t ppu_adv;
} PostBootRegs;
static const PostBootRegs POSTBOOT[] = {
    [MODEL_DMG] = {0x01B0, 0x0013, 0x00D8, 0x014D, 0xFFFE, 0xABC8, 0xCF, true, 0},
    [MODEL_DMG0] = {0x0100, 0xFF13, 0x00C1, 0x8403, 0xFFFE, 0x182C, 0xCF, true,
                    66286}, // earliest DMG: distinct regs + PPU phase
    [MODEL_MGB] = {0xFFB0, 0x0013, 0x00D8, 0x014D, 0xFFFE, 0xABC8, 0xCF, true, 0}, // MGB: A=0xFF
    [MODEL_SGB] = {0x0100, 0x0014, 0x0000, 0xC060, 0xFFFE, 0xD85C, 0xFF, false,
                   0}, // SGB: A=0x01, JOYP 0xFF, no chime
    [MODEL_SGB2] = {0xFF00, 0x0014, 0x0000, 0xC060, 0xFFFE, 0xD85C, 0xFF, false, 0}, // SGB2: A=0xFF
    [MODEL_CGB] = {0x1180, 0x0000, 0x0008, 0x007C, 0xFFFE, 0x2674, 0xFF, true,
                   0}, // CGB-A..E (JOYP 0xFF)
    [MODEL_AGB] = {0x1100, 0x0100, 0x0008, 0x007C, 0xFFFE, 0x2678, 0xFF, true,
                   0}, // AGB: B bit 0 set
    [MODEL_CGB0] = {0x1180, 0x0000, 0x0008, 0x007C, 0xFFFE, 0x2880, 0xFF, true,
                    0}, // CGB-0: like CGB, earlier divider
};

// Tile data the CGB boot ROM leaves in VRAM bank 0 at hand-off: tiles 0x01-0x18 are
// the decompressed cartridge Nintendo logo, tile 0x19 is the fixed "(R)" trademark
// glyph. (Captured from a real CGB-boot run; identical for any cart carrying the
// standard logo, which the boot ROM requires to run at all.) Each tile is 16 bytes
// (low/high plane interleaved); every high-plane byte is 0, so the logo uses colour
// indices 0/1 only. Bytes for tiles 0x01..0x19 start at VRAM offset 0x010.
static const uint8_t CGB_BOOT_LOGO[0x19 * 16] = {
    0xf0, 0x00, 0xf0, 0x00, 0xfc, 0x00, 0xfc, 0x00, 0xfc, 0x00, 0xfc, 0x00, 0xf3, 0x00, 0xf3, 0x00,
    0x3c, 0x00, 0x3c, 0x00, 0x3c, 0x00, 0x3c, 0x00, 0x3c, 0x00, 0x3c, 0x00, 0x3c, 0x00, 0x3c, 0x00,
    0xf0, 0x00, 0xf0, 0x00, 0xf0, 0x00, 0xf0, 0x00, 0x00, 0x00, 0x00, 0x00, 0xf3, 0x00, 0xf3, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xcf, 0x00, 0xcf, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x0f, 0x00, 0x0f, 0x00, 0x3f, 0x00, 0x3f, 0x00, 0x0f, 0x00, 0x0f, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xc0, 0x00, 0xc0, 0x00, 0x0f, 0x00, 0x0f, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xf0, 0x00, 0xf0, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xf3, 0x00, 0xf3, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xc0, 0x00, 0xc0, 0x00,
    0x03, 0x00, 0x03, 0x00, 0x03, 0x00, 0x03, 0x00, 0x03, 0x00, 0x03, 0x00, 0xff, 0x00, 0xff, 0x00,
    0xc0, 0x00, 0xc0, 0x00, 0xc0, 0x00, 0xc0, 0x00, 0xc0, 0x00, 0xc0, 0x00, 0xc3, 0x00, 0xc3, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xfc, 0x00, 0xfc, 0x00,
    0xf3, 0x00, 0xf3, 0x00, 0xf0, 0x00, 0xf0, 0x00, 0xf0, 0x00, 0xf0, 0x00, 0xf0, 0x00, 0xf0, 0x00,
    0x3c, 0x00, 0x3c, 0x00, 0xfc, 0x00, 0xfc, 0x00, 0xfc, 0x00, 0xfc, 0x00, 0x3c, 0x00, 0x3c, 0x00,
    0xf3, 0x00, 0xf3, 0x00, 0xf3, 0x00, 0xf3, 0x00, 0xf3, 0x00, 0xf3, 0x00, 0xf3, 0x00, 0xf3, 0x00,
    0xf3, 0x00, 0xf3, 0x00, 0xc3, 0x00, 0xc3, 0x00, 0xc3, 0x00, 0xc3, 0x00, 0xc3, 0x00, 0xc3, 0x00,
    0xcf, 0x00, 0xcf, 0x00, 0xcf, 0x00, 0xcf, 0x00, 0xcf, 0x00, 0xcf, 0x00, 0xcf, 0x00, 0xcf, 0x00,
    0x3c, 0x00, 0x3c, 0x00, 0x3f, 0x00, 0x3f, 0x00, 0x3c, 0x00, 0x3c, 0x00, 0x0f, 0x00, 0x0f, 0x00,
    0x3c, 0x00, 0x3c, 0x00, 0xfc, 0x00, 0xfc, 0x00, 0x00, 0x00, 0x00, 0x00, 0xfc, 0x00, 0xfc, 0x00,
    0xfc, 0x00, 0xfc, 0x00, 0xf0, 0x00, 0xf0, 0x00, 0xf0, 0x00, 0xf0, 0x00, 0xf0, 0x00, 0xf0, 0x00,
    0xf3, 0x00, 0xf3, 0x00, 0xf3, 0x00, 0xf3, 0x00, 0xf3, 0x00, 0xf3, 0x00, 0xf0, 0x00, 0xf0, 0x00,
    0xc3, 0x00, 0xc3, 0x00, 0xc3, 0x00, 0xc3, 0x00, 0xc3, 0x00, 0xc3, 0x00, 0xff, 0x00, 0xff, 0x00,
    0xcf, 0x00, 0xcf, 0x00, 0xcf, 0x00, 0xcf, 0x00, 0xcf, 0x00, 0xcf, 0x00, 0xc3, 0x00, 0xc3, 0x00,
    0x0f, 0x00, 0x0f, 0x00, 0x0f, 0x00, 0x0f, 0x00, 0x0f, 0x00, 0x0f, 0x00, 0xfc, 0x00, 0xfc, 0x00,
    0x3c, 0x00, 0x42, 0x00, 0xb9, 0x00, 0xa5, 0x00, 0xb9, 0x00, 0xa5, 0x00, 0x42, 0x00, 0x3c, 0x00,
};

void cpu_init_postboot(void) {
  const PostBootRegs *r = &POSTBOOT[gb->model];
  gb_set_af(r->af);
  gb_set_bc(r->bc);
  gb_set_de(r->de);
  gb_set_hl(r->hl);
  gb->cpu.sp = r->sp;
  gb->cpu.pc = 0x0100;
  gb->cpu.ime = false;
  gb->cpu.ime_delay = 0;
  gb->cpu.halted = false;

  // The boot ROM leaves the internal 16-bit divider mid-count; on DMG/MGB it
  // reads 0xABCC at handoff (DIV == 0xAB). Tests like boot_div sample DIV right
  // at 0x0100, so the divider must start mid-count rather than at zero. The DMG
  // value 0xABC8 (= 0xABCC - 4) is offset because the bus model advances the
  // divider one 4-cycle M-cycle before the first opcode fetch, landing it on the
  // hardware value at that first fetch; the other models follow the same -4 frame
  // (see POSTBOOT[].div).
  gb->timer.div_counter = r->div;

  // Post-boot I/O register defaults (written directly to bypass MMU side
  // effects during init).
  gb->memory[ADDR_TIMA] = 0x00;
  gb->memory[ADDR_TMA] = 0x00;
  gb->memory[ADDR_TAC] = 0x00;
  gb->memory[ADDR_LCDC] = 0x91;
  gb->memory[ADDR_STAT] = 0x85;
  gb->memory[ADDR_BGP] = 0xFC;
  gb->memory[ADDR_OBP0] = 0xFF;
  gb->memory[ADDR_OBP1] = 0xFF;
  gb->memory[ADDR_IF] = 0xE1;
  gb->memory[ADDR_IE] = 0x00;
  gb->memory[ADDR_JOYP] = r->joyp;

  // Post-boot APU state: the boot ROM's startup chime leaves these registers set.
  // Only the readable bits need seeding here (the rest read back as 1 through the
  // sound read-masks). NR52 is computed live, so the power bit plus CH1 still being
  // keyed at handoff (its length counter has not expired) give the 0xF1 read-back.
  gb->memory[ADDR_NR11] = 0x80; // duty 2
  gb->memory[ADDR_NR12] = 0xF3; // envelope: initial volume 15, decreasing
  gb->memory[ADDR_NR50] = 0x77; // both terminals at max volume
  gb->memory[ADDR_NR51] = 0xF3; // boot-ROM channel panning
  gb->memory[ADDR_NR52] = 0x80; // APU powered on
  gb->apu.ch1.enabled = r->ch1; // CH1 keyed by the boot chime (not on SGB)

  if (gb_is_cgb()) {
    // The CGB boot ROM also leaves its decompressed logo + "(R)" glyph in VRAM bank 0
    // (tiles 0x01-0x19). Some mealybug PPU tests clear only the tile map and reuse this
    // left-over tile 0x19, so a faithful hand-off must seed it (we HLE the boot, which
    // would otherwise leave VRAM zeroed). Games overwrite VRAM before drawing, so this
    // only matters for the first frame / for ROMs that lean on the boot state.
    if (!getenv("GB_NOSEEDVRAM"))
      memcpy(gb->memory + 0x8000 + 0x10, CGB_BOOT_LOGO, sizeof CGB_BOOT_LOGO);
    // The CGB boot ROM leaves both palette memories filled (BG palette 0 white), so
    // a screen with no palette writes yet is white, not black. OPRI defaults to OAM
    // priority (the CGB default).
    for (int i = 0; i < 64; i++) {
      gb->ppu.bg_pal[i] = 0xFF;
      gb->ppu.obj_pal_ram[i] = 0xFF;
    }
    gb->ppu.opri = 1;
    // The boot ROM fills the palettes through the auto-incrementing data ports, so it
    // hands off with the indices part-way (BCPS=0x88, OCPS=0x90 — auto-inc set). These
    // read back even in DMG-compat (boot_hwio-C checks them); the data ports do not.
    gb->ppu.bcps = 0x88;
    gb->ppu.ocps = 0x90;
    if (!gb->cgb_mode) {
      // DMG game on CGB: load a default compatibility palette into BG palette 0 and
      // OBJ palettes 0/1; the PPU indexes them by the DMG BGP/OBP shade. A neutral
      // grayscale here (the per-title Nintendo palette table is a future refinement).
      static const uint16_t gray[4] = {0x7FFF, 0x56B5, 0x294A, 0x0000};
      for (int i = 0; i < 4; i++) {
        gb->ppu.bg_pal[i * 2] = gray[i] & 0xFF;
        gb->ppu.bg_pal[i * 2 + 1] = gray[i] >> 8;
        gb->ppu.obj_pal_ram[i * 2] = gray[i] & 0xFF;
        gb->ppu.obj_pal_ram[i * 2 + 1] = gray[i] >> 8;
        gb->ppu.obj_pal_ram[8 + i * 2] = gray[i] & 0xFF;
        gb->ppu.obj_pal_ram[8 + i * 2 + 1] = gray[i] >> 8;
      }
    }
  }

  gb->ppu.mode = 2;
  gb->cart.rom_bank = 1;
  if (r->ppu_adv)
    ppu_step((int)r->ppu_adv); // seed the boot scanline phase (see POSTBOOT[].ppu_adv)
}

void cpu_request_interrupt(int bit) { gb->memory[ADDR_IF] |= (uint8_t)(1u << bit); }

// Sub-M-cycle interrupt sample points, in T-cycles back from the current bus
// position (the bus is T-cycle granular, so these pin the exact dot the SM83
// latches the IF/IE lines).
//
// HALT wakes on the line as seen at the *start* of its idle M-cycle: cpu_step
// just ticked that cycle's four dots, so look back past them (4 T). This matches
// the intr_2_* HALT-sync timing and the serial/PPU halts.
//
// A normal dispatch reads the line right after the instruction's final bus cycle
// (0 T back) — except VBlank, which we sample one T FURTHER back (back-1), so its
// pending state is recognised one T LATER than the other sources. VBlank is raised
// at the line-144 boundary, a dot earlier (relative to the M-cycle grid) than
// where the CPU latches it, compared with the mid-line STAT edges and the timer
// edges; sampling VBlank a T behind cancels that lead. di_timing-GS /
// halt_ime1_timing2-GS pin this, while STAT (intr_2_*, intr_1_2) and timer
// (intr_timing) want the plain 0-T read.
#define HALT_WAKE_BACK   4
#define VBLANK_DISP_BACK 1

static uint8_t dispatch_pending(void) {
  uint8_t p = 0;
  p |= mmu_irq_pending_back(VBLANK_DISP_BACK) & 0x01; // VBlank: a T behind the others
  p |= mmu_irq_pending_back(0) & 0x1E;                // STAT / timer / serial / joypad
  return p;
}

int cpu_handle_interrupts(void) {
  uint8_t pending = gb->cpu.halted ? mmu_irq_pending_back(HALT_WAKE_BACK) : dispatch_pending();
  if (!pending) return 0;

  gb->cpu.halted = false; // a pending interrupt always wakes HALT, even if IME=0
  if (!gb->cpu.ime) return 0;

  gb->cpu.ime = false;
  cpu_idle(8); // two internal M-cycles precede the PC push in the IRQ sequence

  // Push PC high byte first. If SP is at 0x0000 this lands on 0xFFFF and so
  // overwrites IE mid-dispatch — the "ie_push" quirk. The serviced vector is
  // therefore decided *after* this push, by re-reading IE&IF: a higher-priority
  // bit can be revealed/cancelled. If nothing is pending now, the dispatch is
  // cancelled and execution falls to 0x0000 with no IF bit acknowledged.
  cpu_write(--gb->cpu.sp, (uint8_t)(gb->cpu.pc >> 8));
  uint8_t now = (uint8_t)(mmu_read(ADDR_IE) & mmu_read(ADDR_IF) & 0x1F);
  cpu_write(--gb->cpu.sp, (uint8_t)(gb->cpu.pc & 0xFF));

  if (now) {
    int bit = __builtin_ctz(now); // lowest set bit = highest priority
    mmu_write(ADDR_IF, (uint8_t)(mmu_read(ADDR_IF) & ~(1u << bit)));
    gb->cpu.pc = (uint16_t)(0x40 + bit * 8);
  } else {
    gb->cpu.pc = 0x0000;
  }
  return 20;
}

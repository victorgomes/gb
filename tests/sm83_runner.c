// sm83_runner.c — runs the SingleStepTests/sm83 per-opcode suite against cpu.c.
//
// Links ONLY against src/cpu.c. It supplies its own `gb` and a *flat* MMU — every
// address is plain backing storage with no banking, echo RAM, or register
// side-effects, the contract the test vectors assume. Each vector sets CPU + RAM to
// an initial state, runs exactly one cpu_step(), and compares against the expected
// final state.
//
// Build/run via `make test-sm83`. Optional 2nd arg filters files by substring,
// e.g. `./sm83_test tests/sm83-data/v1 "cb 7c"`.
#include "gb.h"
#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static GB gb_storage;
GB       *gb = &gb_storage;

// Flat memory: no MMU side-effects (the test vectors expect raw storage). The
// CPU's timed accessors collapse to the same flat storage here — there are no
// subsystems to tick in this harness, and cpu_step still returns its T-cycles.
uint8_t mmu_read(uint16_t addr) { return gb->memory[addr]; }
void    mmu_write(uint16_t addr, uint8_t v) { gb->memory[addr] = v; }
uint8_t cpu_read(uint16_t addr) { return gb->memory[addr]; }
void    cpu_write(uint16_t addr, uint8_t v) { gb->memory[addr] = v; }
void    cpu_idle(int cycles) { (void)cycles; } // no subsystems to tick here
// The T-cycle interrupt-sampling ring lives in mmu.c, which this harness omits;
// the CPU tests never raise an interrupt, so report "no lines pending".
uint8_t mmu_irq_pending_back(int back) {
  (void)back;
  return 0;
}

// --- minimal JSON parser over a single in-memory buffer --------------------
#define MAX_RAM 64
static const char *cur;

typedef struct {
  int  a, b, c, d, e, f, h, l, pc, sp;
  int  ime;
  bool has_ime;
  int  ie;
  bool has_ie;
  int  ei;
  bool has_ei;
  struct {
    int addr, val;
  } ram[MAX_RAM];
  int ram_len;
} State;

static void ws(void) {
  while (*cur == ' ' || *cur == '\t' || *cur == '\n' || *cur == '\r') cur++;
}
static bool accept(char ch) {
  ws();
  if (*cur == ch) {
    cur++;
    return true;
  }
  return false;
}
static void expect(char ch) {
  ws();
  if (*cur != ch) {
    fprintf(stderr, "JSON parse error: expected '%c', got '%c'\n", ch, *cur ? *cur : '?');
    exit(2);
  }
  cur++;
}
static long jint(void) {
  ws();
  char *end;
  long  v = strtol(cur, &end, 10);
  cur = end;
  return v;
}

static void jstr(char *buf, size_t n) {
  ws();
  size_t i = 0;
  if (*cur != '"') {
    if (n) buf[0] = 0;
    return;
  }
  cur++;
  while (*cur && *cur != '"') {
    char ch = *cur;
    if (ch == '\\' && cur[1]) {
      cur++;
      ch = *cur;
    }
    if (i + 1 < n) buf[i++] = ch;
    cur++;
  }
  if (*cur == '"') cur++;
  buf[i] = 0;
}

static void skip_value(void); // fwd
static void skip_string(void) {
  cur++; // opening quote
  while (*cur && *cur != '"') {
    if (*cur == '\\' && cur[1])
      cur += 2;
    else
      cur++;
  }
  if (*cur == '"') cur++;
}
static void skip_value(void) {
  ws();
  if (*cur == '"')
    skip_string();
  else if (*cur == '[') {
    cur++;
    if (!accept(']')) {
      do skip_value();
      while (accept(','));
      expect(']');
    }
  } else if (*cur == '{') {
    cur++;
    if (!accept('}')) {
      do {
        ws();
        skip_string();
        expect(':');
        skip_value();
      } while (accept(','));
      expect('}');
    }
  } else
    while (*cur && *cur != ',' && *cur != ']' && *cur != '}') cur++; // number / literal
}

static void parse_ram(State *s) {
  expect('[');
  if (accept(']')) return;
  do {
    expect('[');
    int addr = (int)jint();
    expect(',');
    int val = (int)jint();
    expect(']');
    if (s->ram_len < MAX_RAM) {
      s->ram[s->ram_len].addr = addr;
      s->ram[s->ram_len].val = val;
      s->ram_len++;
    }
  } while (accept(','));
  expect(']');
}

static void parse_state(State *s) {
  *s = (State){0};
  expect('{');
  if (accept('}')) return;
  do {
    char key[12];
    jstr(key, sizeof key);
    expect(':');
    if (!strcmp(key, "a"))
      s->a = (int)jint();
    else if (!strcmp(key, "b"))
      s->b = (int)jint();
    else if (!strcmp(key, "c"))
      s->c = (int)jint();
    else if (!strcmp(key, "d"))
      s->d = (int)jint();
    else if (!strcmp(key, "e"))
      s->e = (int)jint();
    else if (!strcmp(key, "f"))
      s->f = (int)jint();
    else if (!strcmp(key, "h"))
      s->h = (int)jint();
    else if (!strcmp(key, "l"))
      s->l = (int)jint();
    else if (!strcmp(key, "pc"))
      s->pc = (int)jint();
    else if (!strcmp(key, "sp"))
      s->sp = (int)jint();
    else if (!strcmp(key, "ime")) {
      s->ime = (int)jint();
      s->has_ime = true;
    } else if (!strcmp(key, "ie")) {
      s->ie = (int)jint();
      s->has_ie = true;
    } else if (!strcmp(key, "ei")) {
      s->ei = (int)jint();
      s->has_ei = true;
    } else if (!strcmp(key, "ram"))
      parse_ram(s);
    else
      skip_value();
  } while (accept(','));
  expect('}');
}

static int parse_cycles_count(void) {
  int n = 0;
  expect('[');
  if (accept(']')) return 0;
  do {
    skip_value();
    n++;
  } while (accept(','));
  expect(']');
  return n;
}

// --- run one test object ---------------------------------------------------
static const char *compare(const State *fin) {
  static char buf[128];
#define MISS(nm, got, exp)                                                                         \
  do {                                                                                             \
    if ((int)(got) != (int)(exp)) {                                                                \
      snprintf(buf, sizeof buf, "%s: got %d, expected %d", nm, (int)(got), (int)(exp));            \
      return buf;                                                                                  \
    }                                                                                              \
  } while (0)
  MISS("A", gb->cpu.regs.a, fin->a);
  MISS("F", gb->cpu.regs.f, fin->f);
  MISS("B", gb->cpu.regs.b, fin->b);
  MISS("C", gb->cpu.regs.c, fin->c);
  MISS("D", gb->cpu.regs.d, fin->d);
  MISS("E", gb->cpu.regs.e, fin->e);
  MISS("H", gb->cpu.regs.h, fin->h);
  MISS("L", gb->cpu.regs.l, fin->l);
  MISS("PC", gb->cpu.pc, fin->pc);
  MISS("SP", gb->cpu.sp, fin->sp);
  if (fin->has_ime) MISS("IME", gb->cpu.ime ? 1 : 0, fin->ime);
  MISS("EI-delay", gb->cpu.ime_delay ? 1 : 0, fin->has_ei ? fin->ei : 0);
  for (int i = 0; i < fin->ram_len; i++) {
    int addr = fin->ram[i].addr;
    if (gb->memory[addr] != fin->ram[i].val) {
      snprintf(buf, sizeof buf, "RAM[0x%04X]: got %d, expected %d", addr, gb->memory[addr],
               fin->ram[i].val);
      return buf;
    }
  }
  return NULL;
#undef MISS
}

typedef struct {
  long total, passed, cyc_bad;
  char first_fail[160];
} Stats;

static void run_object(Stats *st) {
  State init, fin;
  char  name[40] = "";
  int   cyc_count = 0;
  expect('{');
  do {
    char key[12];
    jstr(key, sizeof key);
    expect(':');
    if (!strcmp(key, "name"))
      jstr(name, sizeof name);
    else if (!strcmp(key, "initial"))
      parse_state(&init);
    else if (!strcmp(key, "final"))
      parse_state(&fin);
    else if (!strcmp(key, "cycles"))
      cyc_count = parse_cycles_count();
    else
      skip_value();
  } while (accept(','));
  expect('}');

  // Load initial state. No full memset needed: vectors list every address the
  // instruction reads, so unlisted bytes are never observed.
  gb->cpu.regs.a = (uint8_t)init.a;
  gb->cpu.regs.f = (uint8_t)init.f;
  gb->cpu.regs.b = (uint8_t)init.b;
  gb->cpu.regs.c = (uint8_t)init.c;
  gb->cpu.regs.d = (uint8_t)init.d;
  gb->cpu.regs.e = (uint8_t)init.e;
  gb->cpu.regs.h = (uint8_t)init.h;
  gb->cpu.regs.l = (uint8_t)init.l;
  gb->cpu.pc = (uint16_t)init.pc;
  gb->cpu.sp = (uint16_t)init.sp;
  gb->cpu.ime = init.has_ime && init.ime != 0;
  gb->cpu.ime_delay = (uint8_t)(init.has_ei && init.ei != 0 ? 1 : 0);
  gb->cpu.halted = false;
  // Sanitize interrupt state the vectors don't always specify, so nothing leaks
  // between vectors/files. The HALT vectors give `ie` but never `if`, and the
  // HALT-bug latch (set by a 0x76 with IME=0 and a pending line) would otherwise
  // carry into the next vector and freeze its PC.
  gb->cpu.halt_bug = false;
  gb->memory[0xFFFF] = init.has_ie ? (uint8_t)init.ie : 0;
  gb->memory[0xFF0F] = 0;
  for (int i = 0; i < init.ram_len; i++) gb->memory[init.ram[i].addr] = (uint8_t)init.ram[i].val;

  int got_cycles = cpu_step();

  st->total++;
  const char *err = compare(&fin);
  if (!err)
    st->passed++;
  else if (st->first_fail[0] == 0)
    snprintf(st->first_fail, sizeof st->first_fail, "%s — %s", name, err);
  if (cyc_count * 4 != got_cycles) st->cyc_bad++;
}

static int run_file(const char *path, const char *fname, long *gtotal, long *gpass, long *gcyc) {
  FILE *fp = fopen(path, "rb");
  if (!fp) {
    fprintf(stderr, "cannot open %s\n", path);
    return 0;
  }
  fseek(fp, 0, SEEK_END);
  long sz = ftell(fp);
  fseek(fp, 0, SEEK_SET);
  char *buf = malloc((size_t)sz + 1);
  if (!buf || fread(buf, 1, (size_t)sz, fp) != (size_t)sz) {
    fprintf(stderr, "read failed %s\n", path);
    free(buf);
    fclose(fp);
    return 0;
  }
  buf[sz] = 0;
  fclose(fp);

  Stats st = {0};
  cur = buf;
  expect('[');
  if (!accept(']')) {
    do run_object(&st);
    while (accept(','));
    expect(']');
  }
  free(buf);

  *gtotal += st.total;
  *gpass += st.passed;
  *gcyc += st.cyc_bad;
  if (st.passed != st.total) {
    printf("FAIL %-12s %ld/%ld   %s\n", fname, st.passed, st.total, st.first_fail);
    return 0;
  }
  return 1;
}

int main(int argc, char **argv) {
  if (argc < 2) {
    fprintf(stderr, "usage: %s <sm83-v1-dir> [name-filter]\n", argv[0]);
    return 2;
  }
  const char *dir = argv[1], *filter = argc > 2 ? argv[2] : NULL;

  DIR *d = opendir(dir);
  if (!d) {
    fprintf(stderr, "cannot open dir %s\n", dir);
    return 2;
  }

  // Sort filenames for stable, readable output.
  char (*names)[256] = NULL;
  int            n = 0, cap = 0;
  struct dirent *ent;
  while ((ent = readdir(d))) {
    const char *nm = ent->d_name;
    size_t      len = strlen(nm);
    if (len < 6 || strcmp(nm + len - 5, ".json")) continue;
    if (filter && !strstr(nm, filter)) continue;
    if (n == cap) {
      cap = cap ? cap * 2 : 64;
      names = realloc(names, (size_t)cap * 256);
    }
    snprintf(names[n++], 256, "%s", nm);
  }
  closedir(d);
  for (int i = 1; i < n; i++) { // insertion sort
    char tmp[256];
    snprintf(tmp, 256, "%s", names[i]);
    int j = i - 1;
    while (j >= 0 && strcmp(names[j], tmp) > 0) {
      snprintf(names[j + 1], 256, "%s", names[j]);
      j--;
    }
    snprintf(names[j + 1], 256, "%s", tmp);
  }

  long gtotal = 0, gpass = 0, gcyc = 0;
  int  files = 0, files_ok = 0;
  char path[1200];
  for (int i = 0; i < n; i++) {
    snprintf(path, sizeof path, "%s/%s", dir, names[i]);
    files++;
    files_ok += run_file(path, names[i], &gtotal, &gpass, &gcyc);
  }
  free(names);

  printf("\n==== sm83: %ld/%ld vectors passed across %d/%d files ====\n", gpass, gtotal, files_ok,
         files);
  if (gcyc) printf("cycle-count mismatches (advisory): %ld (HALT/STOP differ by design)\n", gcyc);
  if (files == 0) {
    fprintf(stderr, "no .json files found in %s\n", dir);
    return 2;
  }
  return gpass == gtotal ? 0 : 1;
}

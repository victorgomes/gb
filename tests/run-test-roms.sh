#!/usr/bin/env bash
# run-test-roms.sh — run the c-sp/game-boy-test-roms aggregator against ./gb and
# print a per-suite pass/fail summary, ending with the full list of failures.
#
# Get the ROMs (gitignored, never committed):
#   curl -L -o /tmp/gbtr.zip \
#     https://github.com/c-sp/game-boy-test-roms/releases/download/v7.0/game-boy-test-roms-v7.0.zip
#   mkdir -p roms/game-boy-test-roms && unzip -q /tmp/gbtr.zip -d roms/game-boy-test-roms
#
# Usage:  tests/run-test-roms.sh [roms-dir]   (default: roms/game-boy-test-roms)
#
# Detection per suite:
#   mooneye  — runs with --mooneye; the ROM prints "Passed"/"Failed" (LD B,B + regs).
#              Multi-model boot ROMs are run with the matching --<model> flag.
#   blargg   — serial ROMs via --serial (print to stdout); cart-RAM ROMs via --blargg.
#   acid     — screenshot diff vs the bundled reference PNG (exact match required).
#
# Screenshot-comparison suites that need many per-ROM references (mealybug, gbmicrotest,
# same-suite, age) are listed as NOT-AUTOMATED at the end rather than guessed.
set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
GB="$ROOT/gb"
ROMS="${1:-$ROOT/roms/game-boy-test-roms}"
DIFF="$ROOT/tests/png-bmp-diff.py"
export SDL_VIDEODRIVER=dummy SDL_AUDIODRIVER=dummy

[ -x "$GB" ] || { echo "error: $GB not built (run make)"; exit 1; }
[ -d "$ROMS" ] || { echo "error: ROM dir $ROMS not found (see header for download)"; exit 1; }

pass=0; fail=0; skip=0
declare -a FAILS

ok()   { pass=$((pass+1)); }
no()   { fail=$((fail+1)); FAILS+=("$1"); }

# Hard per-ROM watchdog: --mooneye has no internal frame cap (it only stops on the
# LD B,B breakpoint), so a ROM that never reaches it would hang the whole run. Cap
# every invocation at TIMEOUT seconds via perl's alarm (no `timeout` on this box).
# Headless emulation runs ~100-150 frames/s, so a 4000-frame Blargg ROM legitimately
# takes ~35s; the cap must sit well above that (real ROMs that pass exit early).
TIMEOUT="${TIMEOUT:-150}"
run_gb() { perl -e 'alarm shift @ARGV; exec @ARGV or exit 127' "$TIMEOUT" "$GB" "$@"; }

# --- model flag for a Mooneye boot ROM filename (suffix -> --flag) -------------
model_flag() {
  case "$1" in
    *-dmg0.gb)        echo "--dmg0" ;;
    *-mgb.gb)         echo "--mgb"  ;;
    *-S.gb|*-sgb.gb)  echo "--sgb"  ;;
    *-sgb2.gb)        echo "--sgb2" ;;
    *-A.gb)           echo "--agb"  ;;
    *-cgb0.gb)        echo "--cgb0" ;;
    *-C.gb|*-cgb*.gb) echo "--cgb"  ;;
    *)                echo ""       ;;
  esac
}

# --- Mooneye (acceptance + misc) ----------------------------------------------
run_mooneye() {
  echo "## Mooneye"
  local r flag out
  while IFS= read -r r; do
    flag="$(model_flag "$r")"
    out="$(run_gb "$r" $flag --mooneye 2>/dev/null | grep -oE 'Passed|Failed' | tail -1)"
    if [ "$out" = "Passed" ]; then ok; else no "mooneye: ${r#$ROMS/}${flag:+ ($flag)}"; fi
  done < <(find "$ROMS/mooneye-test-suite" \( -path '*/acceptance/*' -o -path '*/misc/*' \) -name '*.gb' 2>/dev/null | sort)
}

# --- Blargg --------------------------------------------------------------------
# Two reporting conventions: cpu_instrs / instr_timing / mem_timing* / oam_bug /
# halt_bug print their result over the serial port (--serial echoes it; the run
# uses the full frame budget then we grep the text). The sound suites use the
# cart-RAM result protocol (--blargg), which exits as soon as the result lands.
# DMG suites are forced to --dmg (they auto-detect as CGB otherwise).
run_blargg_serial() {
  local r flag fr out spec
  for spec in "$@"; do
    r="$ROMS/blargg/${spec%%:*}"; flag="$(echo "$spec" | cut -d: -f2)"; fr="$(echo "$spec" | cut -d: -f3)"
    [ -f "$r" ] || { skip=$((skip+1)); continue; }
    out="$(run_gb "$r" $flag --serial --frames "$fr" 2>/dev/null | tr -cd '[:print:]\n')"
    if echo "$out" | grep -q 'Passed'; then ok
    elif echo "$out" | grep -q 'Failed'; then no "blargg: ${spec%%:*}${flag:+ ($flag)}"
    else no "blargg: ${spec%%:*}${flag:+ ($flag)} (no result in $fr frames)"; fi
  done
}
run_blargg_cartram() {
  local r flag fr out spec
  for spec in "$@"; do
    r="$ROMS/blargg/${spec%%:*}"; flag="$(echo "$spec" | cut -d: -f2)"; fr="$(echo "$spec" | cut -d: -f3)"
    [ -f "$r" ] || { skip=$((skip+1)); continue; }
    out="$(run_gb "$r" $flag --blargg --frames "$fr" 2>/dev/null)"
    if echo "$out" | grep -q 'Passed'; then ok; else no "blargg: ${spec%%:*}${flag:+ ($flag)}"; fi
  done
}
run_blargg() {
  echo "## Blargg"
  run_blargg_serial \
    "cpu_instrs/cpu_instrs.gb:--dmg:7000" \
    "instr_timing/instr_timing.gb:--dmg:1500" \
    "mem_timing/mem_timing.gb:--dmg:1500" \
    "mem_timing-2/mem_timing-2.gb:--dmg:2500"
  # NOTE: oam_bug and halt_bug report visually (they ship -dmg/-cgb reference PNGs,
  # no serial/cart-RAM result), so they are screenshot tests — see run_screenshot below.
  run_blargg_cartram \
    "dmg_sound/dmg_sound.gb:--dmg:4000" \
    "cgb_sound/cgb_sound.gb:--cgb:4000"
}

# --- Screenshot tests ----------------------------------------------------------
# Run a ROM for N frames, screenshot, and diff vs a reference PNG: exact RGB, or
# palette-invariant (--struct) when the spec's 5th field is "struct". dmg-acid2 uses
# struct because our classic-green DMG palette differs from the c-sp grayscale ref
# (same layout) and the v7 bundle ships it as dmg-acid2-dmg.png (not dmg-acid2.png).
# Covers the acid2 family plus the visual halt_bug / oam_bug (which ship reference
# images and report no serial/cart-RAM result). spec = rom:ref:flag:frames.
run_screenshot() {
  echo "## Screenshot (diff vs reference)"
  [ -f "$DIFF" ] || { echo "  (png-bmp-diff.py missing, skipping)"; skip=$((skip+6)); return; }
  local spec rom ref flag fr mode dargs bmp d
  # Only the acid2 family is pixel-exact against its reference. blargg's halt_bug and
  # oam_bug render a textual "Passed/Failed #n" screen whose exact RGB does not match
  # the c-sp reference palette, so they can't be byte-diffed — they are reported as
  # MANUAL below (current status: halt_bug passes, oam_bug fails sub-test #2 — the OAM
  # corruption quirk is not emulated).
  for spec in \
    "dmg-acid2/dmg-acid2.gb:dmg-acid2/dmg-acid2-dmg.png::120:struct" \
    "cgb-acid2/cgb-acid2.gbc:cgb-acid2/cgb-acid2.png:--cgb:120:" \
    "cgb-acid-hell/cgb-acid-hell.gbc:cgb-acid-hell/cgb-acid-hell.png:--cgb:120:"; do
    rom="$ROMS/$(echo "$spec" | cut -d: -f1)"
    ref="$ROMS/$(echo "$spec" | cut -d: -f2)"
    flag="$(echo "$spec" | cut -d: -f3)"
    fr="$(echo "$spec" | cut -d: -f4)"
    mode="$(echo "$spec" | cut -d: -f5)"
    dargs=""; [ "$mode" = "struct" ] && dargs="--struct"
    [ -f "$rom" ] && [ -f "$ref" ] || { skip=$((skip+1)); continue; }
    bmp="/tmp/shot_$$.bmp"
    run_gb "$rom" $flag --screenshot "$bmp" --frames "$fr" >/dev/null 2>&1
    d="$(python3 "$DIFF" $dargs "$ref" "$bmp" 2>/dev/null)"
    if [ "$d" = "0" ]; then ok; else no "screenshot: $(basename "$rom")${mode:+ ($mode)} (${d:-error} px differ)"; fi
    rm -f "$bmp"
  done
}

# --- Mealybug PPU (structural oracle) -----------------------------------------
# The mealybug-tearoom ppu/ tests exercise mid-mode-3 register writes (SCX/SCY/WX/
# LCDC tile-sel/win/obj-enable, etc.) — the hardest PPU timing behaviours, and the
# ones cgb-acid-hell aggregates. Their CGB references are coloured by the real CGB
# DMG-compat palette (e.g. green) which differs from ours (grey), so an exact-RGB
# diff is meaningless here; we use the palette-invariant --struct diff instead.
# 0 => structurally exact (our PPU matches hardware, palette aside). These are an
# in-progress accuracy oracle, NOT a suite gate, so they are reported with their
# struct-diff counts and a subtotal but are kept out of the pass/fail tally/exit.
run_mealybug_oracle() {
  echo "## Mealybug PPU (structural oracle; --struct px, 0 = structurally exact — NOT gated)"
  local dir="$ROMS/mealybug-tearoom-tests/ppu" rom base bmp ref rev d best mp=0 mt=0
  [ -d "$dir" ] || { echo "  (mealybug-tearoom-tests not present, skipping)"; return; }
  [ -f "$DIFF" ] || { echo "  (png-bmp-diff.py missing, skipping)"; return; }
  while IFS= read -r rom; do
    base="$(basename "$rom" .gb)"
    [ -f "$dir/${base}_cgb_c.png" ] || [ -f "$dir/${base}_cgb_d.png" ] || continue
    mt=$((mt+1))
    bmp="/tmp/mb_$$.bmp"
    run_gb "$rom" --cgb --screenshot "$bmp" --frames 30 >/dev/null 2>&1
    best=""
    for rev in c d; do
      ref="$dir/${base}_cgb_${rev}.png"
      [ -f "$ref" ] || continue
      d="$(python3 "$DIFF" --struct "$ref" "$bmp" 2>/dev/null)"
      case "$d" in ''|*[!0-9]*) continue ;; esac
      { [ -z "$best" ] || [ "$d" -lt "$best" ]; } && best="$d"
    done
    rm -f "$bmp"
    if [ "$best" = "0" ]; then mp=$((mp+1)); printf "  %-42s ok\n" "$base"
    else printf "  %-42s %s\n" "$base" "${best:-error}"; fi
  done < <(find "$dir" -name '*.gb' 2>/dev/null | sort)
  echo "  -- mealybug structural: $mp/$mt exact --"
}

echo "=== game-boy-test-roms against $GB ==="
run_mooneye
run_blargg
run_screenshot
run_mealybug_oracle

echo
echo "=== SUMMARY: $pass passed, $fail failed, $skip skipped ==="
if [ "$fail" -gt 0 ]; then
  echo "--- failing ---"
  printf '  %s\n' "${FAILS[@]}"
fi
echo
echo "MANUAL (textual Passed/Failed screen; palette differs from reference, eyeball it):"
echo "  blargg/halt_bug   — PASSES ('Passed')"
echo "  blargg/oam_bug    — FAILS  ('Failed #2'; OAM-corruption quirk not emulated)"
echo "    view: ./gb <rom> --dmg --screenshot out.bmp --frames 6000"
echo
echo "NOT AUTOMATED (need per-ROM reference images / bespoke harness):"
echo "  gbmicrotest, same-suite, age-test-roms,"
echo "  gambatte, little-things-gb, scribbltests, turtle-tests, rtc3test, mbc3-tester"
echo "  (mealybug-tearoom ppu/ now reported above as a structural oracle)"

exit $(( fail > 0 ? 1 : 0 ))

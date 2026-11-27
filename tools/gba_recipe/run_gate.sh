#!/bin/bash
# E1 gate for the Emerald recipe (docs/gba-emerald.md): regenerate the recipe,
# re-run the scripted headless traces, then check EVERY trace in
# tools/gba_recipe/out/traces (scripted + any you recorded with
# trace/play_traced.sh) against it. Exit 0 = PASS.
#
# usage: run_gate.sh [--no-run]   (--no-run: only regenerate + check)
#
# Needs: the ROM in the repo root, GBA/ref/pokeemerald/pokeemerald.elf linked
# with --emit-relocs (docs/gba-emerald.md section 6), and
# trace/build_tracer.sh run once.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../.." && pwd)"
ROM="$ROOT/Pokemon - Emerald Version.gba"
ELF="$ROOT/GBA/ref/pokeemerald/pokeemerald.elf"
OUT="$HERE/out"
RECIPE="$ROOT/cores/gba/emerald_usa.recipe"   # the shipped recipe (committed; the firmware embeds it)
TRACES="$OUT/traces"
mkdir -p "$TRACES"

python3 -I "$HERE/gen_recipe.py" --rom "$ROM" --elf "$ELF" --out "$OUT" --recipe "$RECIPE"

if [ "${1:-}" != "--no-run" ]; then
  rm -f "$TRACES"/scripted-*.bin
  cd "$ROOT"   # the scripts write screenshots relative to the repo root
  for script in "$HERE"/trace/*.script; do
    name="$(basename "$script" .script)"
    dir="$(mktemp -d)"
    PP_TRACE_OUT="$dir" "$OUT/pp_trace_run" "$ROM" "$script" > /dev/null
    mv "$dir"/trace-*.bin "$TRACES/scripted-$name.bin"
    rmdir "$dir"
  done
fi

python3 -I "$HERE/check_trace.py" --rom "$ROM" --recipe "$RECIPE" --elf "$ELF" "$TRACES"/*.bin

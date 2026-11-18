#!/bin/sh
# Build tools/gba_host (the Emerald GBA runtime + recompiler, natively, headless).
#   tools/gba_host/build.sh [out_binary]          (default: tools/gba_host/gba_host)
#   GBA_HOST_SANITIZE=1 tools/gba_host/build.sh   with ASan + UBSan
# Needs Homebrew's unicorn (test-only: runs the recompiler's Cortex-M33 output).
set -e
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
SAN=""
[ "${GBA_HOST_SANITIZE:-0}" = "1" ] && SAN="-g -fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer"
OUT="${1:-$ROOT/tools/gba_host/gba_host}"
UC="${UNICORN_PREFIX:-/opt/homebrew}"
cc -O2 -std=gnu11 -DGBA_HOST -Wall -Wextra -Wno-unused-parameter $SAN \
   -I"$UC/include" \
   -o "$OUT" \
   "$ROOT/tools/gba_host/gba_host.c" "$ROOT/tools/gba_host/gba_rec_uc.c" \
   "$ROOT/cores/gba/gba_cpu.c" "$ROOT/cores/gba/gba_mem.c" "$ROOT/cores/gba/gba_io.c" \
   "$ROOT/cores/gba/gba_bios.c" "$ROOT/cores/gba/gba_ppu.c" "$ROOT/cores/gba/gba_cart.c" \
   "$ROOT/cores/gba/gba_recipe.c" "$ROOT/cores/gba/gba_rec.c" "$ROOT/cores/gba/gba_state.c" "$ROOT/cores/gba/gba_apu.c" \
   -L"$UC/lib" -lunicorn -Wl,-rpath,"$UC/lib" -lm
echo "built $OUT"

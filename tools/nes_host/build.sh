#!/bin/sh
# Build tools/nes_host (the NES core, natively, headless). Usage:
#   tools/nes_host/build.sh [out_binary]      (default: tools/nes_host/nes_host)
set -e
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
OUT="${1:-$ROOT/tools/nes_host/nes_host}"
cc -O2 -std=gnu11 -DNES_HOST -Wall -Wextra -Wno-unused-parameter \
   -I"$ROOT/cores/nes" \
   -o "$OUT" \
   "$ROOT/tools/nes_host/nes_host.c" \
   "$ROOT/cores/nes/nes_system.c" "$ROOT/cores/nes/nes_cpu.c" "$ROOT/cores/nes/nes_ppu.c" \
   "$ROOT/cores/nes/nes_mapper.c" "$ROOT/cores/nes/nes_apu.c"
echo "built $OUT"

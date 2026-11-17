#!/bin/sh
# Build tools/gba_host (the Emerald GBA runtime, natively, headless). Usage:
#   tools/gba_host/build.sh [out_binary]          (default: tools/gba_host/gba_host)
#   GBA_HOST_SANITIZE=1 tools/gba_host/build.sh   with ASan + UBSan
set -e
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
SAN=""
[ "${GBA_HOST_SANITIZE:-0}" = "1" ] && SAN="-g -fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer"
OUT="${1:-$ROOT/tools/gba_host/gba_host}"
cc -O2 -std=gnu11 -DGBA_HOST -Wall -Wextra -Wno-unused-parameter $SAN \
   -o "$OUT" \
   "$ROOT/tools/gba_host/gba_host.c" \
   "$ROOT/cores/gba/gba_cpu.c" "$ROOT/cores/gba/gba_mem.c" "$ROOT/cores/gba/gba_io.c" \
   "$ROOT/cores/gba/gba_bios.c" "$ROOT/cores/gba/gba_ppu.c" "$ROOT/cores/gba/gba_cart.c" \
   -lm
echo "built $OUT"

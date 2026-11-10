#!/bin/sh
# Build tools/gg_host (the Game Gear core, natively, headless). Usage:
#   tools/gg_host/build.sh [out_binary]      (default: tools/gg_host/gg_host)
set -e
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
OUT="${1:-$ROOT/tools/gg_host/gg_host}"
cc -O2 -std=gnu11 -DGG_HOST -Wall -Wno-unused-variable -Wno-pointer-sign \
   -o "$OUT" \
   "$ROOT/tools/gg_host/gg_host.c" \
   "$ROOT/cores/gg/gg_system.c" "$ROOT/cores/gg/gg_psg.c" \
   "$ROOT/ext/smsplus/sms.c" "$ROOT/ext/smsplus/vdp.c" \
   "$ROOT/ext/smsplus/render.c" "$ROOT/ext/smsplus/loadrom.c" \
   "$ROOT/ext/z80/z80.c"
echo "built $OUT"

#!/bin/sh
# Build tools/gg_host (the Game Gear core, natively, headless). Usage:
#   tools/gg_host/build.sh [out_binary]      (default: tools/gg_host/gg_host)
#   tools/gg_host/build.sh z80_test [out]    the bare-CPU test harness
#   GG_HOST_SANITIZE=1 tools/gg_host/build.sh ...   with ASan + UBSan
set -e
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
SAN=""
[ "${GG_HOST_SANITIZE:-0}" = "1" ] && SAN="-g -fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer"
if [ "${1:-}" = "z80_test" ]; then
	OUT="${2:-$ROOT/tools/gg_host/z80_test}"
	cc -O2 -std=gnu11 -DGG_HOST -Wall $SAN -o "$OUT" \
	   "$ROOT/tools/gg_host/z80_test.c" "$ROOT/ext/z80/z80.c"
	echo "built $OUT"
	exit 0
fi
OUT="${1:-$ROOT/tools/gg_host/gg_host}"
cc -O2 -std=gnu11 -DGG_HOST -Wall -Wno-unused-variable -Wno-pointer-sign \
   -Wno-unknown-pragmas -Wno-void-pointer-to-int-cast $SAN \
   -o "$OUT" \
   "$ROOT/tools/gg_host/gg_host.c" \
   "$ROOT/cores/gg/gg_system.c" "$ROOT/cores/gg/gg_psg.c" \
   "$ROOT/ext/smsplus/sms.c" "$ROOT/ext/smsplus/vdp.c" \
   "$ROOT/ext/smsplus/render.c" "$ROOT/ext/smsplus/loadrom.c" \
   "$ROOT/ext/z80/z80.c"
echo "built $OUT"

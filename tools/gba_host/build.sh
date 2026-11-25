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
# the device helpers (cores/gba/gba_rt_m33.S), assembled into a blob that --rt
# runs in Unicorn: needs arm-none-eabi-gcc (the Pico SDK's, or ARM_GCC=...)
ARM_GCC="${ARM_GCC:-$(ls "$HOME"/.pico-sdk/toolchain/*/bin/arm-none-eabi-gcc 2> /dev/null | tail -1)}"
[ -x "$ARM_GCC" ] || { echo "arm-none-eabi-gcc not found (set ARM_GCC)"; exit 1; }
BLOB="$ROOT/tools/gba_host/out"
mkdir -p "$BLOB"
"$ARM_GCC" -mcpu=cortex-m33 -mthumb -c "$ROOT/cores/gba/gba_rt_m33.S" -o "$BLOB/gba_rt_m33.o"
"${ARM_GCC%gcc}objcopy" -O binary -j .text.gba_rt "$BLOB/gba_rt_m33.o" "$BLOB/gba_rt_blob.bin"
(cd "$BLOB" && xxd -i gba_rt_blob.bin > gba_rt_blob.h)
cc -O2 -std=gnu11 -DGBA_HOST -Wall -Wextra -Wno-unused-parameter $SAN \
   -I"$UC/include" \
   -o "$OUT" \
   "$ROOT/tools/gba_host/gba_host.c" "$ROOT/tools/gba_host/gba_rec_uc.c" \
   "$ROOT/cores/gba/gba_cpu.c" "$ROOT/cores/gba/gba_mem.c" "$ROOT/cores/gba/gba_io.c" \
   "$ROOT/cores/gba/gba_bios.c" "$ROOT/cores/gba/gba_ppu.c" "$ROOT/cores/gba/gba_cart.c" \
   "$ROOT/cores/gba/gba_recipe.c" "$ROOT/cores/gba/gba_rec.c" "$ROOT/cores/gba/gba_rt.c" "$ROOT/cores/gba/gba_pp.c" "$ROOT/cores/gba/gba_state.c" "$ROOT/cores/gba/gba_apu.c" "$ROOT/cores/gba/gba_mix.c" \
   -L"$UC/lib" -lunicorn -Wl,-rpath,"$UC/lib" -lm
echo "built $OUT"

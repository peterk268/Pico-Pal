#!/bin/bash
# M33 cost model for the GBA PPU: builds cores/gba/gba_ppu.c for the
# Cortex-M33 (-O3, as the firmware) and counts the instructions one frame
# takes on each snapshot, per function. Host timings mislead for the M33 (a
# wide out-of-order core hides what a 1-IPC in-order core pays); this
# doesn't. Full newlib (not nano): its memset is the firmware's (word stores).
# Snapshots are gba_host `dump FILE` outputs.
#   tools/gba_host/ppu_m33/run.sh SNAP...
set -e
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(git -C "$HERE" rev-parse --show-toplevel)"
OUT="$ROOT/tools/gba_host/out/ppu_m33"
mkdir -p "$OUT"
ARM_GCC="${ARM_GCC:-$(ls "$HOME"/.pico-sdk/toolchain/*/bin/arm-none-eabi-gcc 2> /dev/null | tail -1)}"
UC="${UNICORN_PREFIX:-/opt/homebrew}"
"$ARM_GCC" -mcpu=cortex-m33 -mthumb -O3 -fno-strict-aliasing -ffunction-sections -fdata-sections \
	-nostartfiles -T "$HERE/link.ld" -Wl,--gc-sections -Wl,--no-warn-rwx-segments \
	-Wl,-u,harness_setup -Wl,-u,harness_frame -Wl,-u,harness_fb -I"$ROOT/cores/gba" \
	-o "$OUT/harness.elf" "$HERE/harness.c" "$ROOT/cores/gba/gba_ppu.c"
"${ARM_GCC%gcc}objcopy" -O binary "$OUT/harness.elf" "$OUT/harness.bin"
"${ARM_GCC%gcc}nm" -S "$OUT/harness.elf" > "$OUT/syms.txt"
addr() { awk -v n="$1" '$NF == n { print $1 }' "$OUT/syms.txt"; }
cc -O2 -I"$UC/include" -o "$OUT/runner" "$HERE/runner.c" -L"$UC/lib" -lunicorn -Wl,-rpath,"$UC/lib"
"$OUT/runner" "$OUT/harness.bin" "$OUT/syms.txt" "$(addr harness_setup)" "$(addr harness_frame)" "$(addr harness_fb)" "$@"

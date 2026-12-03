#!/bin/bash
# M33 cost model on CAPTURED frames: core1's real per-row path (the line
# captures' own registers, tall rows included, RGB565) -- harness_cap.c.
# Captures: gba_host ROM SCRIPT --ppu-defer [--tall] with
# GBA_HOST_CAPDUMP_EVERY=N:PREFIX (writes PREFIX_<frame>.cap every N frames).
# A device state: tools/gba_host/state_conv, then "load" it in the script.
#   tools/gba_host/ppu_m33/run_cap.sh FILE.cap...
# (docs/gba-emerald.md §23)
set -e
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(git -C "$HERE" rev-parse --show-toplevel)"
OUT="$ROOT/tools/gba_host/out/ppu_m33_cap"
mkdir -p "$OUT"
ARM_GCC="${ARM_GCC:-$(ls "$HOME"/.pico-sdk/toolchain/*/bin/arm-none-eabi-gcc 2> /dev/null | tail -1)}"
UC="${UNICORN_PREFIX:-/opt/homebrew}"
"$ARM_GCC" -mcpu=cortex-m33 -mthumb -O3 -fno-strict-aliasing -ffunction-sections -fdata-sections \
	-nostartfiles -T "$HERE/link.ld" -Wl,--gc-sections -Wl,--no-warn-rwx-segments \
	-Wl,-u,harness_setup -Wl,-u,harness_frame -Wl,-u,harness_fb -Wl,-u,harness_yields -Wl,-u,harness_rows -I"$ROOT/cores/gba" \
	-o "$OUT/harness.elf" "$HERE/harness_cap.c" "$ROOT/cores/gba/gba_ppu.c"
"${ARM_GCC%gcc}objcopy" -O binary "$OUT/harness.elf" "$OUT/harness.bin"
"${ARM_GCC%gcc}nm" -S "$OUT/harness.elf" > "$OUT/syms.txt"
addr() { awk -v n="$1" '$NF == n { print $1 }' "$OUT/syms.txt"; }
cc -O2 -I"$UC/include" -o "$OUT/runner" "$HERE/runner.c" -L"$UC/lib" -lunicorn -Wl,-rpath,"$UC/lib"
HARNESS_YIELDS="$(addr harness_yields)" HARNESS_ROWS="$(addr harness_rows)" "$OUT/runner" "$OUT/harness.bin" "$OUT/syms.txt" \
	"$(addr harness_setup)" "$(addr harness_frame)" "$(addr harness_fb)" "$@"

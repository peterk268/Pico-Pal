#!/bin/sh
# Convert a device GBA save state (the .sta file from the card: the shell's
# 16-byte header + gba_state) into one gba_host's "load" command takes.
#   sh tools/gba_host/state_conv/run.sh DEVICE.sta OUT.state
set -e
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../../.." && pwd)"
OUT_DIR="$ROOT/tools/gba_host/out/state_conv"
mkdir -p "$OUT_DIR"
ARM_GCC="${ARM_GCC:-$(ls "$HOME"/.pico-sdk/toolchain/*/bin/arm-none-eabi-gcc 2> /dev/null | tail -1)}"
"$ARM_GCC" -mcpu=cortex-m33 -mthumb -O0 -I"$ROOT" -DLAYOUT_SECTION='".rodata.layout"' -c "$HERE/layout.c" -o "$OUT_DIR/layout_arm.o"
"${ARM_GCC%gcc}objcopy" -O binary -j .rodata.layout "$OUT_DIR/layout_arm.o" "$OUT_DIR/layout_arm.bin"
cc -O0 -DGBA_HOST -I"$ROOT" -DLAYOUT_SECTION='"__DATA,__layout"' -c "$HERE/layout.c" -o "$OUT_DIR/layout_host.o"
cc -O0 "$HERE/dump.c" "$OUT_DIR/layout_host.o" -o "$OUT_DIR/dump"
"$OUT_DIR/dump" > "$OUT_DIR/layout_host.bin"
python3 -I "$HERE/convert.py" "$OUT_DIR/layout_arm.bin" "$OUT_DIR/layout_host.bin" "$1" "$2"

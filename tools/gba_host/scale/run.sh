#!/bin/bash
# The GBA picture's 4:3 scale (cores/gba/gba_scale.h): run after any change to
# it. Needs the ROM in the repo root, arm-none-eabi-gcc (the Pico SDK's, or
# ARM_GCC=...) and Homebrew's unicorn.
#   tools/gba_host/scale/run.sh
#  1. scale_test on frames made with gba_host (frames.script): every mode
#     against its reference, flat colours, and the shimmer numbers;
#  2. the M33 cost model: instructions per panel refresh in each mode (213
#     lines; the panel shows each GBA frame twice) and for the row conversion
#     (once per drawn frame), against run 12's scanout;
#  3. the M33 build's picture against the host build's, bit for bit;
#  4. the same two for the wash-out / night warmth conversion (TINTS below =
#     scale_test.c's TINTS[], as gba_scale_tint_word words).
# Pictures to look at: tools/gba_host/out/scale/<frame>_<mode>.ppm
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../../.." && pwd)"
ROM="$ROOT/Pokemon - Emerald Version.gba"
OUT="$ROOT/tools/gba_host/out/scale"
M33="$ROOT/tools/gba_host/ppu_m33"
ARM_GCC="${ARM_GCC:-$(ls "$HOME"/.pico-sdk/toolchain/*/bin/arm-none-eabi-gcc 2> /dev/null | tail -1)}"
UC="${UNICORN_PREFIX:-/opt/homebrew}"
mkdir -p "$OUT"
cd "$ROOT"   # the script writes its shots relative to the repo root

[ -x "$ROOT/tools/gba_host/gba_host" ] || sh "$ROOT/tools/gba_host/build.sh" > /dev/null
"$ROOT/tools/gba_host/gba_host" "$ROM" "$HERE/frames.script" > /dev/null 2>&1
FRAMES=("$OUT"/bike_1400.ppm "$OUT"/bike_1401.ppm "$OUT"/bike_1402.ppm "$OUT"/bike_1403.ppm "$OUT"/title.ppm "$OUT"/menu.ppm)

cc -O2 -std=gnu11 -Wall -Wextra -I"$ROOT/cores/gba" -o "$OUT/scale_test" "$HERE/scale_test.c" -lm
fail=0
"$OUT/scale_test" --out "$OUT" "${FRAMES[@]}" || fail=1

# the M33: one harness build per MODE (m33_harness.c)
cc -O2 -I"$UC/include" -o "$OUT/runner" "$M33/runner.c" -L"$UC/lib" -lunicorn -Wl,-rpath,"$UC/lib"
names=([9]="run 12 (nearest, converting as it reads)" [0]="nearest" [1]="area-x" [2]="area")
sym() { awk -v n="$1" '$NF == n { print $1 }' "$OUT/m33_$2.syms"; }   # NAME KEY -> address
instr() { # MODE [TINT] -> average instructions per frame given (one refresh, or the conversion)
	local k="$1_t${2:-0}"
	local elf="$OUT/m33_$k.elf"
	"$ARM_GCC" -mcpu=cortex-m33 -mthumb -O3 -fno-strict-aliasing -ffunction-sections -fdata-sections \
		-nostartfiles -T "$M33/link.ld" -Wl,--gc-sections -Wl,--no-warn-rwx-segments \
		-Wl,-u,harness_setup -Wl,-u,harness_frame -Wl,-u,harness_fb -I"$ROOT/cores/gba" -DMODE="$1" \
		-DTINT="${2:-0}" -o "$elf" "$HERE/m33_harness.c"
	"${ARM_GCC%gcc}objcopy" -O binary "$elf" "$OUT/m33_$k.bin"
	"${ARM_GCC%gcc}nm" -S "$elf" > "$OUT/m33_$k.syms"
	PPU_M33_FB=1 PPU_M33_FB_BYTES=$((320 * 213 * 2)) "$OUT/runner" "$OUT/m33_$k.bin" "$OUT/m33_$k.syms" \
		"$(sym harness_setup "$k")" "$(sym harness_frame "$k")" "$(sym harness_fb "$k")" "${FRAMES[@]}" \
		| awk '/M instructions/ { s += $2; n++ } END { printf "%.0f", s / n * 1e6 }'
}
conv=$(instr -1)
base=$(instr 9)
printf "M33 cost (Unicorn, instructions; ms at 340 MHz if 1 per cycle):\n"
printf "  row conversion, once per drawn frame: %7d  (%.2f ms)\n" "$conv" "$(echo "$conv / 340000" | bc -l)"
printf "  per refresh, %-41s %7d  (%.2f ms; %.2f ms a GBA frame = 2 refreshes)\n" "${names[9]}:" "$base" \
	"$(echo "$base / 340000" | bc -l)" "$(echo "2 * $base / 340000" | bc -l)"
for m in 0 1 2; do
	n=$(instr $m)
	frame=$((2 * n + conv))
	printf "  per refresh, %-41s %7d  (%.2f ms; a GBA frame with the conversion %.2f ms, %+.2f vs run 12)\n" \
		"${names[$m]}:" "$n" "$(echo "$n / 340000" | bc -l)" "$(echo "$frame / 340000" | bc -l)" \
		"$(echo "($frame - 2 * $base) / 340000" | bc -l)"
	mode_name=("nearest" "area-x" "area")
	for f in "${FRAMES[@]}"; do   # the device's picture == the host's
		if ! cmp -s "$f.m33.raw" "$OUT/$(basename "${f%.ppm}")_${mode_name[$m]}.565"; then
			echo "FAIL m33 ${mode_name[$m]}: $(basename "$f") differs from the host build"; fail=1
		fi
	done
done
[ $fail = 0 ] && echo "PASS m33: the M33 build's picture is bit-identical to the host's in every mode"

# wash-out / night warmth: warmth 96 alone (the fast path), wash 128 + warmth 96
TINTS=(196608 196651)
tint_name=([196608]="warmth only" [196651]="wash-out + warmth")
tfail=0
for t in "${TINTS[@]}"; do
	n=$(instr -1 "$t")
	printf "  row conversion with %-17s %7d  (%.2f ms, %+.2f vs plain)\n" "${tint_name[$t]}:" "$n" \
		"$(echo "$n / 340000" | bc -l)" "$(echo "($n - $conv) / 340000" | bc -l)"
	instr 2 "$t" > /dev/null
	for f in "${FRAMES[@]}"; do
		if ! cmp -s "$f.m33.raw" "$OUT/$(basename "${f%.ppm}")_tint$t.565"; then
			echo "FAIL m33 tint $t: $(basename "$f") differs from the host build"; tfail=1
		fi
	done
done
[ $tfail = 0 ] && echo "PASS m33 tint: the M33 build's tinted picture is bit-identical to the host's"
fail=$((fail | tfail))
exit $fail

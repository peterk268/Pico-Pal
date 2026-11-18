#!/bin/bash
# Test gate for cores/gba (runtime + recompiler). Run after ANY change to
# cores/gba or tools/gba_host. Needs the ROM in the repo root, the recipe
# (tools/gba_recipe/run_gate.sh --no-run makes it) and Homebrew's unicorn.
#
#  1. bit-exactness: the recompiled Thumb-2 (Unicorn Cortex-M33) and the
#     interpreter in checkpoint mode must print identical state hashes on the
#     boot script (every frame) and the 17.6k-frame new-game script (every 60)
#  2. reference: the plain interpreter must stay pixel-identical to mGBA at the
#     frames that matched when E2 started (needs tools/gba_recipe/out/ng_*.ppm
#     from tools/gba_recipe/run_gate.sh; skipped if missing)
set -uo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../.." && pwd)"
ROM="$ROOT/Pokemon - Emerald Version.gba"
RECIPE="$ROOT/tools/gba_recipe/out/emerald_usa.recipe"
BIN="$HERE/gba_host"
TMP="$(mktemp -d)"
fail=0

sh "$HERE/build.sh" > /dev/null || { echo "BUILD FAILED"; exit 1; }
cd "$ROOT"   # scripts write screenshots relative to the repo root
mkdir -p "$HERE/out"

check() { # name script hash_every
	"$BIN" "$ROM" "$2" --ckpt "$RECIPE" --hash "$3" 2> /dev/null | grep '^frame .* hash' > "$TMP/$1.ref"
	"$BIN" "$ROM" "$2" --rec "$RECIPE" --hash "$3" 2> /dev/null | grep '^frame .* hash' > "$TMP/$1.rec"
	local n
	n=$(wc -l < "$TMP/$1.ref" | tr -d ' ')
	if [ "$n" -gt 0 ] && cmp -s "$TMP/$1.ref" "$TMP/$1.rec"; then
		echo "PASS $1: $n state hashes identical (interpreter vs recompiled)"
	else
		echo "FAIL $1: first difference:"
		diff "$TMP/$1.ref" "$TMP/$1.rec" | head -4
		fail=1
	fi
}
check boot "$HERE/boot.script" 1
check newgame "$HERE/newgame.script" 60

REF="$ROOT/tools/gba_recipe/out"
if [ -f "$REF/ng_12.ppm" ]; then
	"$BIN" "$ROM" "$HERE/newgame.script" > /dev/null 2>&1
	out=$(python3 -I "$HERE/compare_ppm.py" \
		"$HERE/out/ng_06_saved.ppm" "$REF/ng_06_saved.ppm" \
		"$HERE/out/ng_11.ppm" "$REF/ng_11.ppm" \
		"$HERE/out/ng_12.ppm" "$REF/ng_12.ppm")
	if echo "$out" | grep -q '^worst: 0.00%'; then
		echo "PASS mGBA: save screen + two overworld frames pixel-identical"
	else
		echo "FAIL mGBA:"; echo "$out"; fail=1
	fi
else
	echo "SKIP mGBA comparison (run tools/gba_recipe/run_gate.sh first)"
fi
rm -rf "$TMP"
[ $fail -eq 0 ] && echo "ALL PASS" || echo "FAILURES"
exit $fail

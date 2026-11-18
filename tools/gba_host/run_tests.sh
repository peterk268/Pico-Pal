#!/bin/bash
# Test gate for cores/gba (runtime + recompiler). Run after ANY change to
# cores/gba or tools/gba_host. Needs the ROM in the repo root, the recipe
# (tools/gba_recipe/run_gate.sh --no-run makes it) and Homebrew's unicorn.
#
#  1. bit-exactness: the recompiled Thumb-2 (Unicorn Cortex-M33; --rec with
#     hooked helpers, --pp: the device's .pp image with its assembly helpers +
#     the C runtime) and
#     the interpreter in checkpoint mode must print identical state hashes on
#     the boot script (every frame), the 17.6k-frame new-game script (every 60)
#     and the battle script (every 30)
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

# the device image (.pp): built twice it must be byte-identical (the future
# on-device translator is checked against it the same way), then the "pp"
# runs below execute that saved image with no recipe and no translator
PP="$HERE/out/emerald.pp"
"$BIN" "$ROM" "$HERE/boot.script" --rt "$RECIPE" --pp-out "$PP" > /dev/null 2>&1
"$BIN" "$ROM" "$HERE/boot.script" --rt "$RECIPE" --pp-out "$TMP/again.pp" > /dev/null 2>&1
if [ -s "$PP" ] && cmp -s "$PP" "$TMP/again.pp"; then
	echo "PASS image: $(($(wc -c < "$PP") / 1024)) KB .pp, deterministic"
else
	echo "FAIL image: .pp missing or not deterministic"; fail=1
fi

check() { # name script hash_every [extra args]
	local extra=("${@:4}")   # bash 3.2 + set -u: expand an empty array with ${a[@]+...}
	"$BIN" "$ROM" "$2" --ckpt "$RECIPE" --hash "$3" ${extra[@]+"${extra[@]}"} 2> /dev/null | grep '^frame .* hash' > "$TMP/$1.ref"
	local n mode
	n=$(wc -l < "$TMP/$1.ref" | tr -d ' ')
	for mode in rec pp; do
		local src="$RECIPE"
		[ $mode = pp ] && src="$PP"
		"$BIN" "$ROM" "$2" --$mode "$src" --hash "$3" ${extra[@]+"${extra[@]}"} 2> /dev/null | grep '^frame .* hash' > "$TMP/$1.$mode"
		if [ "$n" -gt 0 ] && cmp -s "$TMP/$1.ref" "$TMP/$1.$mode"; then
			echo "PASS $1 ($mode): $n state hashes identical to the interpreter"
		else
			echo "FAIL $1 ($mode): first difference:"
			diff "$TMP/$1.ref" "$TMP/$1.$mode" | head -4
			fail=1
		fi
	done
}
check boot "$HERE/boot.script" 1
check newgame "$HERE/newgame.script" 60
SAV="$ROOT/Pokemon - Emerald Version.sav"
if [ -f "$SAV" ] && [ "$(od -An -tx1 -N1 -j 4084 "$SAV" | tr -d ' ')" != "ff" ]; then
	check battle "$HERE/battle.script" 30 --sav "$SAV"   # continue a save, grass, wild battle
else
	echo "SKIP battle (needs a real save in the repo root: 'Pokemon - Emerald Version.sav')"
fi

# save states: save, play, load, replay must be bit-identical (picture, RAM, sound)
for mode in "" "--rec $RECIPE" "--pp $PP"; do
	out=$("$BIN" "$ROM" "$HERE/state.script" $mode 2> /dev/null | grep '^statetest')
	label=${mode%% *}; label=${label#--}; label=${label:-interpreter}
	if [ -n "$out" ] && ! echo "$out" | grep -q FAIL; then
		echo "PASS states ($label): $(echo "$out" | grep -c PASS) round trips bit-identical"
	else
		echo "FAIL states ($label):"; echo "$out"; fail=1
	fi
done

# sound: no clipping, and the same shape as mGBA's audio over the intro
if [ -x "$ROOT/tools/gba_recipe/out/pp_trace_run" ]; then
	"$BIN" "$ROM" "$HERE/title.script" --wav "$TMP/ours.wav" 2> /dev/null | grep '^audio' > "$TMP/audio.txt"
	PP_WAV="$TMP/ref.wav" "$ROOT/tools/gba_recipe/out/pp_trace_run" "$ROM" "$HERE/title.script" > /dev/null 2>&1
	c=$(python3 -I "$HERE/compare_wav.py" "$TMP/ours.wav" "$TMP/ref.wav" | head -1 | awk '{print $3}')
	clip=$(sed -n 's/.* \([0-9]*\) clipped.*/\1/p' "$TMP/audio.txt")
	if [ "${clip:-1}" = "0" ] && awk "BEGIN{exit !($c >= 0.95)}"; then
		echo "PASS sound: 0 clipped, envelope correlation with mGBA $c"
	else
		echo "FAIL sound: clipped=$clip correlation=$c"; fail=1
	fi
else
	echo "SKIP sound comparison (build tools/gba_recipe/trace first)"
fi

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

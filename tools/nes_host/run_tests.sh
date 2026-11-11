#!/bin/sh
# NES core test gate. RP2350-GBC, GPLv3.
#
#   tools/nes_host/run_tests.sh            run everything, exit 1 on a failure
#   tools/nes_host/run_tests.sh --update   re-record the screen hashes
#
# Needs the test ROMs in NES/tests (git-ignored, not ours): the .nes files and
# other/nestest.log of github.com/christopherpow/nes-test-roms at their own
# paths, and holy-mapperel-bin-0.02's testroms/*.nes in NES/tests/holy-mapperel
# (github.com/pinobatch/holy-mapperel releases). Games for the state check in
# NES/*.nes. Builds tools/nes_host first.
#
#  1. nestest: the CPU instruction by instruction against Nintendulator's log.
#  2. tests_pass.txt: blargg protocol tests that must print PASS.
#  3. tests_known_fail.txt: reported, not gated.
#  4. tests_screens.txt: screen-only tests (old blargg, sprite hit, MMC3 IRQ,
#     Holy Mapperel, MMC5): the final picture's hash must not change. A
#     change is not necessarily wrong -- look at the picture (the .ppm is
#     left in $OUT) and re-record with --update.
#  5. Every NES/*.nes: save, play 300 frames, load, replay -- identical.
set -u
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
T="$ROOT/NES/tests"
OUT="${TMPDIR:-/tmp}/nes_tests.$$"
NH="$OUT/nes_host"
mkdir -p "$OUT"
sh "$ROOT/tools/nes_host/build.sh" "$NH" >/dev/null || { echo "build failed"; exit 1; }
[ -d "$T" ] || { echo "no $T (test ROMs not fetched)"; exit 1; }

hash() { if command -v md5 >/dev/null 2>&1; then md5 -q "$1"; else md5sum "$1" | cut -d' ' -f1; fi; }
fail=0

printf '== nestest\n'
"$NH" "$T/other/nestest.nes" --nestest "$T/other/nestest.log" || fail=1

printf '== protocol tests (gated)\n'
n=0; bad=0
while read -r f; do
	case "$f" in ''|\#*) continue ;; esac
	n=$((n + 1))
	r=$("$NH" "$T/$f" --test 3600 | head -1)
	case "$r" in PASS*) ;; *) bad=$((bad + 1)); echo "  FAIL $f: $(echo "$r" | cut -c1-160)" ;; esac
done < "$ROOT/tools/nes_host/tests_pass.txt"
echo "  $((n - bad))/$n pass"
[ $bad -eq 0 ] || fail=1

printf '== known failures (not gated)\n'
while read -r f; do
	case "$f" in ''|\#*) continue ;; esac
	r=$("$NH" "$T/$f" --test 3600 | head -1)
	case "$r" in PASS*) echo "  NOW PASSES: $f (move it to tests_pass.txt)" ;; esac
done < "$ROOT/tools/nes_host/tests_known_fail.txt"

printf '== screen tests\n'
SCR="$ROOT/tools/nes_host/tests_screens.txt"
if [ "${1:-}" = "--update" ]; then
	tmp="$OUT/screens.new"
	grep '^#' "$SCR" > "$tmp" 2>/dev/null || true
	grep -v '^#' "$SCR" | while read -r h frames f; do
		[ -n "$f" ] || continue
		"$NH" "$T/$f" --test "$frames" "$OUT/shot.ppm" >/dev/null
		echo "$(hash "$OUT/shot.ppm") $frames $f" >> "$tmp"
	done
	mv "$tmp" "$SCR"
	echo "  re-recorded $SCR"
else
	n=0; bad=0
	grep -v '^#' "$SCR" | { while read -r h frames f; do
		[ -n "$f" ] || continue
		n=$((n + 1))
		shot="$OUT/$(echo "$f" | tr '/' '_').ppm"
		"$NH" "$T/$f" --test "$frames" "$shot" >/dev/null
		[ "$(hash "$shot")" = "$h" ] || { bad=$((bad + 1)); echo "  CHANGED $f (picture: $shot)"; }
	done; echo "  $((n - bad))/$n unchanged"; [ $bad -eq 0 ]; } || fail=1
fi

printf '== save states (NES/*.nes)\n'
for rom in "$ROOT"/NES/*.nes; do
	[ -f "$rom" ] || continue
	r=$("$NH" "$rom" --state-test "$OUT" | tail -1)
	case "$r" in *IDENTICAL*) ;; *) fail=1; echo "  DIFFERENT: $(basename "$rom")" ;; esac
done

[ $fail -eq 0 ] && echo "ALL GATES PASS" || echo "GATE FAILED"
exit $fail

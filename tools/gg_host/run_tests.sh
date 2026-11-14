#!/bin/sh
# Game Gear / Master System core test gate. RP2350-GBC, GPLv3.
# The GG/SMS twin of tools/nes_host/run_tests.sh.
#
#   tools/gg_host/run_tests.sh            run everything, exit 1 on a failure
#   tools/gg_host/run_tests.sh --update   re-record the screen hashes
#   tools/gg_host/run_tests.sh --quick    skip the long CPU exercisers (~1 min)
#
# Needs the test files in GG/tests (git-ignored, not ours; see
# tools/gg_host/tests/README.md for where each comes from):
#   GG/tests/cpm/   prelim.com zexdoc.cim zexall.cim   (Frank Cringle's exercisers)
#   GG/tests/fuse/  tests.in tests.expected            (Fuse's per-instruction suite)
#   GG/tests/sms/   SMS test ROMs (VDPTEST, zexdoc/zexall.sms, port / V counter /
#                   paging tests, SMS Test Suite, sound / palette tests)
# Games for the game checks: *.gg / *.sms in the repo root, GG/ and SMS/.
#
#  1. Z80 alone (z80_test): prelim, Fuse (known differences in fuse_known.txt),
#     ZEXDOC + ZEXALL under CP/M.
#  2. ZEXDOC + ZEXALL as SMS ROMs, through the whole console (VDP, interrupts).
#  3. tests_screens.txt: screen-only test ROMs -- the final picture's hash must
#     not change. A change is not necessarily wrong: look at the picture (the
#     .ppm is left in $OUT) and re-record with --update. Known failures on
#     those screens and why: tests_known_fail.txt.
#  4. Every game: save/play/load/replay identical; drawn vs frame-skipped runs
#     identical (whole machine + audio); no hang (sweep), also across the
#     device's 32-bit cycle-counter wrap (GG_HOST_CYC_WRAP_IN).
#  5. Stress, sanitized build (ASan + UBSan): every game and test ROM under
#     random input with random save / load / reset / turbo / frame skip, and
#     random-byte ROMs (the CPU runs garbage: every opcode, mapper write and
#     port) in both Game Gear and Master System mode.
set -u
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
T="$ROOT/GG/tests"
H="$ROOT/tools/gg_host"
OUT="${TMPDIR:-/tmp}/gg_tests.$$"
mkdir -p "$OUT"
QUICK=0; UPDATE=0
for a in "$@"; do
	case "$a" in --quick) QUICK=1 ;; --update) UPDATE=1 ;; esac
done
[ -d "$T" ] || { echo "no $T (test files not fetched; see tools/gg_host/tests/README.md)"; exit 1; }

GH="$OUT/gg_host"; GS="$OUT/gg_host_san"; ZT="$OUT/z80_test"
sh "$H/build.sh" "$GH" >/dev/null || { echo "build failed"; exit 1; }
sh "$H/build.sh" z80_test "$ZT" >/dev/null || { echo "z80_test build failed"; exit 1; }
GG_HOST_SANITIZE=1 sh "$H/build.sh" "$GS" >/dev/null 2>&1 || { echo "sanitized build failed"; exit 1; }

hash() { if command -v md5 >/dev/null 2>&1; then md5 -q "$1"; else md5sum "$1" | cut -d' ' -f1; fi; }
fail=0

# The long CPU runs go in the background while the rest runs.
if [ $QUICK -eq 0 ]; then
	"$ZT" --cpm "$T/cpm/zexdoc.cim" > "$OUT/zexdoc.cim.txt" 2>&1 &
	"$ZT" --cpm "$T/cpm/zexall.cim" > "$OUT/zexall.cim.txt" 2>&1 &
	"$GH" "$T/sms/zexdoc.sms" --test 1200000 > "$OUT/zexdoc.sms.txt" 2>&1 &
	"$GH" "$T/sms/zexall.sms" --test 1200000 > "$OUT/zexall.sms.txt" 2>&1 &
fi

printf '== Z80: prelim + Fuse\n'
r=$("$ZT" --cpm "$T/cpm/prelim.com" | tail -1)
case "$r" in *PASS*) echo "  prelim PASS" ;; *) fail=1; echo "  prelim FAIL: $r" ;; esac
"$ZT" --fuse "$T/fuse/tests.in" "$T/fuse/tests.expected" -k "$H/fuse_known.txt" | sed 's/^/  /'
[ "$("$ZT" --fuse "$T/fuse/tests.in" "$T/fuse/tests.expected" -k "$H/fuse_known.txt" >/dev/null; echo $?)" = 0 ] || fail=1

printf '== screen tests\n'
SCR="$H/tests_screens.txt"
if [ $UPDATE -eq 1 ]; then
	tmp="$OUT/screens.new"
	grep '^#' "$SCR" > "$tmp" 2>/dev/null || true
	grep -v '^#' "$SCR" | while read -r h frames f script; do
		[ -n "$f" ] || continue
		"$GH" "$T/sms/$f" --test "$frames" "$OUT/shot.ppm" ${script:+"$H/tests/$script"} >/dev/null
		echo "$(hash "$OUT/shot.ppm") $frames $f${script:+ $script}" >> "$tmp"
	done
	mv "$tmp" "$SCR"
	echo "  re-recorded $SCR"
else
	grep -v '^#' "$SCR" | { n=0; bad=0; while read -r h frames f script; do
		[ -n "$f" ] || continue
		n=$((n + 1))
		shot="$OUT/$(echo "$f-$frames" | tr '/()' '___').ppm"
		"$GH" "$T/sms/$f" --test "$frames" "$shot" ${script:+"$H/tests/$script"} >/dev/null
		[ "$(hash "$shot")" = "$h" ] || { bad=$((bad + 1)); echo "  CHANGED $f @$frames (picture: $shot)"; }
	done; echo "  $((n - bad))/$n unchanged"; [ $bad -eq 0 ]; } || fail=1
fi

printf '== games: state replay, drawn vs skipped, hang sweep\n'
games=""
for g in "$ROOT"/*.gg "$ROOT"/*.sms "$ROOT"/GG/*.gg "$ROOT"/SMS/*.sms; do [ -f "$g" ] && games="$games
$g"; done
echo "$games" | { while IFS= read -r g; do
	[ -n "$g" ] || continue
	b=$(basename "$g")
	r=$("$GH" "$g" --state-test "$OUT" | tail -1)
	case "$r" in *IDENTICAL*) ;; *) echo "  STATE DIFFERENT: $b"; exit 1 ;; esac
	r=$("$GH" "$g" --skip-test 3000 | tail -1)
	case "$r" in *IDENTICAL*) ;; *) echo "  SKIP DIFFERENT: $b: $r"; exit 1 ;; esac
	r=$("$GH" "$g" --sweep 4000 | tail -1)
	case "$r" in *STUCK*) echo "  STUCK: $b: $r"; exit 1 ;; esac
	# The device's 32-bit cycle counter wraps after ~20 min of play: start
	# 1 s short of it, so every game crosses the wrap at frame ~60.
	w=$(GG_HOST_CYC_WRAP_IN=3579545 "$GH" "$g" --sweep 1000 | tail -1)
	case "$w" in *STUCK*) echo "  STUCK AT CYCLE WRAP: $b: $w"; exit 1 ;; esac
	echo "  ok $b ($r)"
done; } || fail=1

printf '== stress (ASan + UBSan)\n'
JUNK="$OUT/junk"; mkdir -p "$JUNK"
python3 - "$JUNK" <<'EOF'
import random, sys
for seed, size in [(1, 8192), (2, 32768), (3, 40000), (4, 49152), (5, 131072), (6, 262144), (7, 524288), (8, 1048576)]:
    r = random.Random(seed)
    b = bytes(r.getrandbits(8) for _ in range(size))
    for ext in ('gg', 'sms'):
        open('%s/junk%d.%s' % (sys.argv[1], seed, ext), 'wb').write(b)
EOF
{ echo "$games"; ls "$T"/sms/*.sms "$T"/sms/*.SMS "$JUNK"/* 2>/dev/null; } | {
	n=0; bad=0
	while IFS= read -r g; do
		[ -n "$g" ] || continue
		for seed in 1 2; do
			n=$((n + 1))
			# Hang watch (no frame interrupt for 300 frames / HALT with DI) for
			# games only: test ROMs run with interrupts off, garbage hangs.
			case "$g" in "$T"/*|"$JUNK"/*) hw=0 ;; *) hw=1 ;; esac
			r=$(GG_HOST_HANG_WATCH=$hw "$GS" "$g" --fuzz $seed 4000 2>&1)
			case "$(echo "$r" | tail -1)" in *"-> OK"*) ;; *) bad=$((bad + 1)); echo "  FAIL $(basename "$g") seed $seed:"; echo "$r" | tail -5 | sed 's/^/    /' ;; esac
		done
	done
	echo "  $((n - bad))/$n runs clean"; [ $bad -eq 0 ]; } || fail=1

if [ $QUICK -eq 0 ]; then
	printf '== long CPU runs\n'
	wait
	for t in zexdoc.cim zexall.cim zexdoc.sms zexall.sms; do
		r=$(tail -1 "$OUT/$t.txt")
		case "$r" in PASS*|*"-> PASS") echo "  $t PASS" ;; *) fail=1; echo "  $t FAIL: $(grep -i error "$OUT/$t.txt" | head -5) $r" ;; esac
	done
fi

[ $fail -eq 0 ] && echo "ALL GATES PASS" || echo "GATE FAILED (output in $OUT)"
exit $fail

#!/bin/sh
# AAC decoder test gate (ext/faad2 behind inc/aac_shim.h, driven by inc/m4a.h).
# RP2350-GBC, GPLv3.
#
#   tools/aac_host/run_tests.sh      run everything, exit 1 on a failure
#
# Run it after ANY change to ext/faad2, inc/aac_shim.h or inc/m4a.h.
# macOS only: the test audio is encoded, and the reference decoded, with
# afconvert (Apple's AAC codec). Needs python3 + numpy.
#
#  1. Build the real inc/m4a.h + FAAD2 + its shim for the host, over a stdio
#     stand-in for FatFs (stub/), with ASan + UBSan (any report fails).
#  2. Every test file: whole-file decode, then seeks into the middle of
#     packets, each exact against the whole-file decode.
#  3. Ours vs Apple's decode of the same file (AAC-LC files; the HE-AAC file
#     plays as its LC core, which Apple doesn't output): SNR >= 95 dB.
#  4. Out of memory: each of FAAD2's allocations failing in turn: no crash, no
#     leak, and the largest single allocation printed.
#
# ext/faad2 itself is made by vendor/vendor_faad2.py (see ext/faad2/README.md).
set -u
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
H="$ROOT/tools/aac_host"
OUT="${TMPDIR:-/tmp}/aac_tests.$$"
mkdir -p "$OUT"
FAIL=0
fail() { echo "FAIL $*"; FAIL=1; }

echo "== build ($OUT)"
FAAD="$ROOT/ext/faad2/aac_shim_faad.c $(ls "$ROOT"/ext/faad2/libfaad/*.c)"
FAAD_FLAGS="-DHAVE_CONFIG_H -I$ROOT/ext/faad2/include -I$ROOT/ext/faad2/libfaad"
SAN="-fsanitize=address,undefined -fno-sanitize-recover=all -g -O1 -fno-omit-frame-pointer"
INC="-I$H/stub -I$ROOT/inc"

clang $SAN $INC -Wall -Wno-unused-function -Wno-unused-variable $FAAD_FLAGS \
	"$H/test_m4a.c" "$H/alac_stub.c" $FAAD -o "$OUT/t_faad" || fail "build"
mkdir -p "$OUT/oom"
( cd "$OUT/oom" && clang $SAN $INC -w -include "$H/oom.h" $FAAD_FLAGS -c $FAAD ) || fail "build (oom)"
clang $SAN $INC -w "$H/test_oom.c" "$H/alac_stub.c" "$OUT"/oom/*.o -o "$OUT/t_oom" || fail "build out-of-memory test"
[ $FAIL = 0 ] || { echo "build failed"; exit 1; }

echo "== test audio"
python3 "$H/gen_clips.py" "$OUT" || { echo "FAIL gen_clips.py"; exit 1; }

echo "== decode + seek, vs Apple's decode"
for c in st44_128 st44_256 mono48_96 st22_96 he44_64; do
	ch=2; [ $c = mono48_96 ] && ch=1
	echo "-- $c.m4a"
	"$OUT/t_faad" "$OUT/$c.m4a" "$OUT/faad_$c.pcm" > "$OUT/faad_$c.log" 2>&1 || fail "decode $c"
	sed 's/^/  /' "$OUT/faad_$c.log"
	if [ -f "$OUT/${c}_ref.wav" ]; then
		python3 "$H/compare.py" "$OUT/${c}_ref.wav" "$OUT/faad_$c.pcm" $ch 95 || fail "vs Apple $c"
	fi
done

echo "== out of memory"
"$OUT/t_oom" "$OUT/st44_128.m4a" > "$OUT/oom.log" 2>&1 || fail "out-of-memory test"
grep -E "^no failure|out-of-memory test" "$OUT/oom.log"

if [ $FAIL = 0 ]; then echo "ALL PASS"; rm -rf "$OUT"; else echo "FAILURES (output kept in $OUT)"; fi
exit $FAIL

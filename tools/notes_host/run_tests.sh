#!/bin/sh
# Notes app test gate (docs/notes-app.md §8). RP2350-GBC.
#
#   tools/notes_host/run_tests.sh
#
# Builds notes_model.h + notes_fs.h against the firmware's own FatFs (with the
# project ffconf.h and the vendored creation-date delta) on a 16 MB RAM disk,
# with AddressSanitizer + UndefinedBehaviorSanitizer, and runs every check.
# Exit 1 on any failure. Run it after ANY change to notes_model.h / notes_fs.h.
set -u
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
FF="$ROOT/ext/FatFs_SPI/ff15/source"
OUT="${TMPDIR:-/tmp}/notes_tests.$$"
mkdir -p "$OUT"
CC="${CC:-cc}"
SAN="-fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=undefined"

# FatFs is third-party code: built without -Werror, and without UBSan's alignment
# check, which its packed on-disk structure reads trip by design on the host.
"$CC" -std=c11 -O1 -g $SAN -fno-sanitize=alignment -w -I"$FF" -c "$FF/ff.c" -o "$OUT/ff.o" &&
"$CC" -std=c11 -O1 -g $SAN -w -I"$FF" -c "$FF/ffunicode.c" -o "$OUT/ffunicode.o" &&
"$CC" -std=c11 -O1 -g $SAN -w -I"$FF" -c "$FF/ffsystem.c" -o "$OUT/ffsystem.o" &&
"$CC" -std=c11 -O1 -g $SAN -Wall -Wextra -Werror -I"$FF" -c "$ROOT/tools/notes_host/ram_disk.c" -o "$OUT/ram_disk.o" &&
"$CC" -std=c11 -O1 -g $SAN -Wall -Wextra -Werror -Wno-unused-function -I"$FF" -I"$ROOT" \
	-c "$ROOT/tools/notes_host/notes_test.c" -o "$OUT/notes_test.o" &&
"$CC" $SAN "$OUT"/*.o -o "$OUT/notes_test" || { echo "build failed"; rm -rf "$OUT"; exit 1; }

"$OUT/notes_test"
rc=$?
rm -rf "$OUT"
[ $rc -eq 0 ] && echo "notes: PASS" || echo "notes: FAIL"
exit $rc

#!/bin/sh
# Physical-keyboard parser test gate (kb_hid.h). RP2350-GBC.
#
#   tools/kb_host/run_tests.sh
#
# Builds kb_hid.h's checks with AddressSanitizer + UndefinedBehaviorSanitizer
# and runs them. Exit 1 on any failure. Run it after ANY change to kb_hid.h.
set -u
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
OUT="${TMPDIR:-/tmp}/kb_tests.$$"
mkdir -p "$OUT"
CC="${CC:-cc}"
SAN="-fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=undefined"

"$CC" -std=c11 -O1 -g $SAN -Wall -Wextra -Werror -Wno-unused-function -I"$ROOT" \
	"$ROOT/tools/kb_host/kb_test.c" -o "$OUT/kb_test" || { echo "build failed"; rm -rf "$OUT"; exit 1; }

"$OUT/kb_test"
rc=$?
rm -rf "$OUT"
[ $rc -eq 0 ] && echo "kb: PASS" || echo "kb: FAIL"
exit $rc

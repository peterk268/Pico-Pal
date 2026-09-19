#!/bin/sh
# Prove the console's de-patch engine still agrees with the Python reference.
#
#   tools/test_depatch.sh DUMP.gbc [DUMP2.gb ...]
#
# For each ROM: extracts the repro_* engine verbatim from sd.h, compiles it,
# runs it, and checks that applying its patches yields BYTE-IDENTICAL output to
# `tools/repro_analyze.py --depatch`. Also asserts a second pass is a no-op.
#
# Run this after touching either implementation. The Python side is where the
# rules were measured; the C side is what the hardware writes to the card. They
# must not drift.
set -e

ROOT=$(cd "$(dirname "$0")/.." && pwd)
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT

# Extract between the engine's first line and the card-writing section that
# follows it (that part needs FatFs and is not part of the pure engine).
START=$(grep -n '^#define REPRO_BANK' "$ROOT/sd.h" | head -1 | cut -d: -f1)
END=$(grep -n '^// De-patching a ROM ON THE CARD' "$ROOT/sd.h" | head -1 | cut -d: -f1)
if [ -z "$START" ] || [ -z "$END" ]; then
    echo "FAIL: could not find the engine markers in sd.h" >&2
    exit 1
fi
# Back off the separator comment line that opens the next section.
END=$((END - 2))
sed -n "${START},${END}p" "$ROOT/sd.h" > "$WORK/extracted.inc"

cc -O1 -Wall -Wextra -Wno-unused-function \
   -I"$WORK" -o "$WORK/harness" "$ROOT/tools/test_depatch.c"

status=0
for rom in "$@"; do
    printf '%-34s ' "$(basename "$rom")"
    "$WORK/harness" "$rom" > "$WORK/c.txt"
    n=$(head -1 "$WORK/c.txt" | cut -d' ' -f2)
    second=$(grep '^second-pass' "$WORK/c.txt" | cut -d' ' -f2)

    if [ "$second" != "0" ]; then
        echo "FAIL: second pass found $second more patches (not idempotent)"
        status=1
        continue
    fi

    if [ "$n" = "0" ]; then
        # Must also be a refusal / no-op on the Python side.
        if python3 "$ROOT/tools/repro_analyze.py" "$rom" --depatch "$WORK/py.bin" \
             2>/dev/null | grep -qE 'REFUSED|nothing to do'; then
            echo "OK (no patches, both agree)"
        else
            echo "FAIL: C found nothing but Python wanted to patch"
            status=1
        fi
        continue
    fi

    python3 "$ROOT/tools/repro_analyze.py" "$rom" --depatch "$WORK/py.bin" >/dev/null 2>&1
    python3 - "$rom" "$WORK/c.txt" "$WORK/py.bin" <<'PY' || status=1
import sys
rom, ctxt, pybin = sys.argv[1], sys.argv[2], sys.argv[3]
img = bytearray(open(rom, 'rb').read())
n = 0
for line in open(ctxt).read().splitlines()[1:]:
    if line.startswith('second-pass'):
        break
    off, ln, was, now = line.split()
    off, ln = int(off, 16), int(ln)
    if bytes(img[off:off + ln]) != bytes.fromhex(was):
        print("FAIL: C reported stale original bytes at 0x%06X" % off)
        sys.exit(1)
    img[off:off + ln] = bytes.fromhex(now)
    n += 1
if bytes(img) != open(pybin, 'rb').read():
    print("FAIL: C output differs from repro_analyze.py --depatch")
    sys.exit(1)
print("OK (%d patches, byte-identical to repro_analyze.py)" % n)
PY
done

exit $status

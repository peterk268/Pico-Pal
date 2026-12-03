#!/usr/bin/env python3
"""Build the P1 (different-content write) pair from a verified save dump.

_ORIG is byte-identical to the source and is the put-it-back copy; it must live
somewhere the restore harness never writes, because the harness re-dumps the
cart over Saves/<N>_BAK before EVERY restore.

_MUT carries planted flips spread across all four 8 KB SRAM banks. XOR rather
than a constant so each planted byte differs from BOTH its neighbours and its
original, and never lands on 0x00/0xFF -- those are what a dead bus reads, and a
mutation that happens to equal one is a mutation that cannot be distinguished
from a failure.
"""
import hashlib
import os
import shutil
import sys
import zlib

SRC = sys.argv[1]
OUT = sys.argv[2]

BANK = 0x2000
BANKS = 4
KEY = 0x5A
ALT_KEY = 0x3C          # used when KEY would produce 0x00 or 0xFF

# Per bank: just past the boundary (proves the bank switch landed), two interior
# bytes, and the bank's LAST byte (catches a write truncated at the far end).
# Offset 0 of the file is deliberately skipped.
PICKS = [0x0001, 0x0ABC, 0x1000, 0x1FFF]

data = bytearray(open(SRC, 'rb').read())
if len(data) != BANK * BANKS:
    sys.exit("expected %d bytes, got %d" % (BANK * BANKS, len(data)))

orig = bytes(data)
plan = []
for b in range(BANKS):
    for p in PICKS:
        off = b * BANK + p
        old = data[off]
        key = KEY
        new = old ^ key
        if new in (0x00, 0xFF):
            key = ALT_KEY
            new = old ^ key
        assert new not in (0x00, 0xFF) and new != old
        data[off] = new
        plan.append((b, off, old, new, key))

for name, blob in (("POKEMON_RED_ORIG", orig), ("POKEMON_RED_MUT", bytes(data))):
    d = os.path.join(OUT, name)
    os.makedirs(d, exist_ok=True)
    with open(os.path.join(d, "save.sav"), "wb") as f:
        f.write(blob)

lines = []
lines.append("P1 mutation manifest -- docs/cart-saves-rtc.md")
lines.append("")
lines.append("source      : %s" % SRC)
lines.append("source sha256: %s" % hashlib.sha256(orig).hexdigest())
lines.append("ORIG  crc32 : %08X  (%d bytes, byte-identical to source)"
             % (zlib.crc32(orig) & 0xffffffff, len(orig)))
lines.append("MUT   crc32 : %08X  (%d bytes, %d planted flips)"
             % (zlib.crc32(bytes(data)) & 0xffffffff, len(data), len(plan)))
lines.append("")
lines.append("bank  offset   old  new  key   (offset is into the 32 KB file)")
for b, off, old, new, key in plan:
    lines.append("  %d   0x%04X   %02X   %02X   %02X%s"
                 % (b, off, old, new, key, "   <- alt key" if key != KEY else ""))
lines.append("")
lines.append("Read-back check: diff Saves/POKEMON_RED_VFY/save.sav against")
lines.append("POKEMON_RED_ORIG/save.sav -- it must show exactly these %d offsets"
             % len(plan))
lines.append("and nothing else.")
text = "\n".join(lines) + "\n"
open(os.path.join(OUT, "MUTATIONS.txt"), "w").write(text)
print(text)

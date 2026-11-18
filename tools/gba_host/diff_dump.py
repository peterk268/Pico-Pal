#!/usr/bin/env python3
"""Diff two gba_host 'dump' files (--ckpt vs --rec): print differing ranges
with their GBA addresses. usage: diff_dump.py A B [max_ranges]"""
import struct
import sys

REGIONS = [("EWRAM", 0x02000000, 0x40000), ("IWRAM", 0x03000000, 0x8000), ("IO", 0x04000000, 0x400),
           ("PAL", 0x05000000, 0x400), ("VRAM", 0x06000000, 0x18000), ("OAM", 0x07000000, 0x400),
           ("REGS", 0, 18 * 4)]


def main():
    a = open(sys.argv[1], "rb").read()
    b = open(sys.argv[2], "rb").read()
    limit = int(sys.argv[3]) if len(sys.argv) > 3 else 40
    off = 0
    shown = 0
    for name, base, size in REGIONS:
        ra, rb = a[off:off + size], b[off:off + size]
        off += size
        if name == "REGS":
            names = [f"r{i}" for i in range(16)] + ["cpsr", "next_pc"]
            for i, n in enumerate(names):
                if n == "r15":
                    continue  # the interpreter's PC+4/+8 scratch, not state
                x, y = struct.unpack_from("<I", ra, 4 * i)[0], struct.unpack_from("<I", rb, 4 * i)[0]
                if x != y:
                    print(f"REGS {n}: {x:08x} vs {y:08x}")
            continue
        i = 0
        while i < size:
            if ra[i] != rb[i]:
                j = i
                while j < size and (ra[j] != rb[j] or (j + 1 < size and ra[j + 1] != rb[j + 1])):
                    j += 1
                if shown < limit:
                    print(f"{name} {base + i:08x}..{base + j:08x}: {ra[i:min(j, i + 16)].hex()} vs {rb[i:min(j, i + 16)].hex()}")
                shown += 1
                i = j
            i += 1
    print(f"{shown} differing ranges")


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""Pixel-compare screenshot pairs from tools/gba_host and the mGBA reference.

usage: compare_ppm.py OURS.ppm REF.ppm [OURS.ppm REF.ppm ...] [--diff DIR]

Per pair: % of pixels that differ by more than TOL (8, which absorbs the two
emulators' different 5-to-8-bit colour expansion) and the worst channel error.
With --diff, writes DIR/<name>_diff.ppm: ours | reference | differing pixels
in red. Standard library only.
"""
import os
import sys

TOL = 8


def read_ppm(path):
    d = open(path, "rb").read()
    parts = d.split(b"\n", 3)
    w, h = map(int, parts[1].split())
    return w, h, parts[3][: w * h * 3]


def main():
    args = sys.argv[1:]
    diff_dir = None
    if "--diff" in args:
        i = args.index("--diff")
        diff_dir = args[i + 1]
        del args[i:i + 2]
        os.makedirs(diff_dir, exist_ok=True)
    if not args or len(args) % 2:
        sys.exit(__doc__)
    worst_pct = 0.0
    for ours, ref in zip(args[0::2], args[1::2]):
        w, h, a = read_ppm(ours)
        w2, h2, b = read_ppm(ref)
        if (w, h) != (w2, h2):
            print(f"{os.path.basename(ours)}: size {w}x{h} vs {w2}x{h2}")
            continue
        bad = 0
        maxd = 0
        mask = bytearray(w * h)
        for p in range(w * h):
            d = max(abs(a[3 * p + k] - b[3 * p + k]) for k in range(3))
            maxd = max(maxd, d)
            if d > TOL:
                bad += 1
                mask[p] = 1
        pct = 100.0 * bad / (w * h)
        worst_pct = max(worst_pct, pct)
        print(f"{os.path.basename(ours):28} {pct:6.2f}% differ  (max channel diff {maxd})")
        if diff_dir:
            out = bytearray()
            for y in range(h):
                row_a = a[y * w * 3:(y + 1) * w * 3]
                row_b = b[y * w * 3:(y + 1) * w * 3]
                row_d = bytearray()
                for x in range(w):
                    row_d += b"\xff\x00\x00" if mask[y * w + x] else bytes(c // 3 for c in row_b[3 * x:3 * x + 3])
                out += row_a + row_b + row_d
            name = os.path.splitext(os.path.basename(ours))[0]
            with open(os.path.join(diff_dir, name + "_diff.ppm"), "wb") as f:
                f.write(b"P6\n%d %d\n255\n" % (w * 3, h) + bytes(out))
    print(f"worst: {worst_pct:.2f}%")


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""Stitch a host harness's screenshots into one PNG contact sheet
(docs/adding-a-core.md). No dependencies beyond the standard library.

    tools/core_dev/ppm_sheet.py <dir with frame*.ppm> <out.png> [cols] [scale]
"""
import glob
import os
import struct
import sys
import zlib


def read_ppm(path):
    data = open(path, 'rb').read()
    magic, dims, maxval, pixels = data.split(b'\n', 3)
    w, h = map(int, dims.split())
    return w, h, pixels


def main():
    if len(sys.argv) < 3:
        print(__doc__)
        return 2
    src, out = sys.argv[1], sys.argv[2]
    cols = int(sys.argv[3]) if len(sys.argv) > 3 else 5
    scale = int(sys.argv[4]) if len(sys.argv) > 4 else 2
    files = sorted(glob.glob(os.path.join(src, 'frame*.ppm')))
    if not files:
        print('no frame*.ppm in', src)
        return 1
    imgs = [read_ppm(f) for f in files]
    w, h = imgs[0][0], imgs[0][1]
    rows = (len(imgs) + cols - 1) // cols
    W, H = cols * w * scale + (cols + 1) * 4, rows * h * scale + (rows + 1) * 4
    canvas = bytearray([40] * (W * H * 3))
    for i, (_, _, px) in enumerate(imgs):
        ox = 4 + (i % cols) * (w * scale + 4)
        oy = 4 + (i // cols) * (h * scale + 4)
        for y in range(h * scale):
            src_row = (y // scale) * w * 3
            row = bytearray()
            for x in range(w):
                row += px[src_row + x * 3: src_row + x * 3 + 3] * scale
            o = ((oy + y) * W + ox) * 3
            canvas[o:o + len(row)] = row
    raw = b''.join(b'\x00' + bytes(canvas[y * W * 3:(y + 1) * W * 3]) for y in range(H))

    def chunk(tag, body):
        return struct.pack('>I', len(body)) + tag + body + struct.pack('>I', zlib.crc32(tag + body) & 0xffffffff)

    png = (b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', W, H, 8, 2, 0, 0, 0)) +
           chunk(b'IDAT', zlib.compress(raw, 6)) + chunk(b'IEND', b''))
    open(out, 'wb').write(png)
    print(out, f'{W}x{H}', [os.path.basename(f) for f in files])
    return 0


if __name__ == '__main__':
    sys.exit(main())

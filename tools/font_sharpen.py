#!/usr/bin/env python3
"""Sharpen a generated lv_font .c for the 2x-scaled panel.

The UI framebuffer is 160x144: hardware 2x horizontally (scanvideo xscale=2)
and software line-doubling vertically, so EVERY glyph pixel -- including the
antialiased grey edges -- lands on glass as a 2x2 block. At 10px only ~3% of
Nunito's ink pixels are fully opaque; the rest are partial greys that bloom
into soft 2x2 halos. That is what reads as blurry.

This rewrites the 4-bit alpha ramp in glyph_bitmap[] through a contrast curve,
pushing mid-greys toward solid-or-nothing. Geometry, advance widths, metrics
and line_height are untouched -- only the coverage values change, so nothing
in the UI layout moves.

The curve pivots BELOW 0.5 (PIVOT) so mid-greys round up to ink more eagerly
than they round down to background: it sharpens without thinning the face,
which matters because anything lighter stops showing on this panel.

Re-run this after regenerating the font; it is a post-process, like the
.fallback edits. Idempotent enough to re-run, but always run it on a freshly
generated file rather than on its own output.

    python3 tools/font_sharpen.py <in.c> <out.c> <new_font_symbol> [strength]
"""
import re
import sys

PIVOT = 0.42      # <0.5 biases the curve toward ink, so text never thins
STRENGTH = 1.9    # >1 sharpens; 1.0 is a no-op


def curve(v, strength, pivot):
    """Map a 0..15 alpha through an S-curve pivoted at `pivot`."""
    x = v / 15.0
    if x <= pivot:
        y = pivot * (x / pivot) ** strength if pivot else 0.0
    else:
        y = 1.0 - (1.0 - pivot) * ((1.0 - x) / (1.0 - pivot)) ** strength
    return max(0, min(15, round(y * 15)))


def main():
    src, dst, symbol = sys.argv[1], sys.argv[2], sys.argv[3]
    strength = float(sys.argv[4]) if len(sys.argv) > 4 else STRENGTH

    lut = [curve(v, strength, PIVOT) for v in range(16)]
    lut[0], lut[15] = 0, 15          # never invent ink, never lose a solid pixel

    text = open(src).read()
    block = re.search(r'(glyph_bitmap\[\] = \{)(.*?)(\n\};)', text, re.S)
    body = block.group(2)

    stats = {"before": [0] * 16, "after": [0] * 16}

    def remap(m):
        b = int(m.group(1), 16)
        hi, lo = b >> 4, b & 0xF
        stats["before"][hi] += 1
        stats["before"][lo] += 1
        hi, lo = lut[hi], lut[lo]
        stats["after"][hi] += 1
        stats["after"][lo] += 1
        return "0x%x" % ((hi << 4) | lo)

    body = re.sub(r'0x([0-9a-fA-F]{1,2})', remap, body)
    text = text[:block.start(2)] + body + text[block.end(2):]

    # rename the font symbol and its compile guard so both can coexist
    old = re.search(r'const lv_font_t (lv_font_\w+) = \{', text).group(1)
    text = text.replace(old, symbol)
    text = text.replace(old.upper(), symbol.upper())
    open(dst, "w").write(text)

    ink_b = sum(stats["before"][1:])
    ink_a = sum(stats["after"][1:])
    print("%s -> %s  (strength %.2f, pivot %.2f)" % (src, dst, strength, PIVOT))
    print("  solid(15) : %5.1f%% -> %5.1f%%"
          % (100 * stats["before"][15] / ink_b, 100 * stats["after"][15] / ink_a))
    print("  mid-greys : %5.1f%% -> %5.1f%%"
          % (100 * sum(stats["before"][4:12]) / ink_b,
             100 * sum(stats["after"][4:12]) / ink_a))
    print("  total ink : %5.1f%% of before"
          % (100 * sum(i * n for i, n in enumerate(stats["after"]))
             / sum(i * n for i, n in enumerate(stats["before"]))))


if __name__ == "__main__":
    main()

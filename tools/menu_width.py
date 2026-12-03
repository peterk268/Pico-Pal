#!/usr/bin/env python3
"""Measure menu row widths exactly as LVGL does, offline.

draw_options_list() renders every row as ONE label, "%s  %s" (label, value),
so the value column is positioned purely by the trailing spaces baked into the
label string. Those are hand-tuned per font. This reproduces LVGL's arithmetic
so a font swap can be re-tuned from measurements instead of by eye.

LVGL v8 (lv_font_fmt_txt.c / lv_txt_get_width), letter_space 0:
    kv    = (kern_value * kern_scale) >> 4
    adv_w = (glyph.adv_w + kv + 8) >> 4      # per glyph, integer px
    width = sum(adv_w)
Kerning is the CLASS path:
    kern_class_values[(left_class-1) * right_class_cnt + (right_class-1)]

    python3 tools/menu_width.py <font.c> ["text" ...]
with no text arguments it self-tests against a few known strings.
"""
import re
import sys


class Font:
    def __init__(self, path):
        s = open(path).read()
        blk = re.search(r'glyph_dsc\[\] = \{(.*?)\n\};', s, re.S).group(1)
        self.adv = [int(m.group(1)) for m in
                    re.finditer(r'\{\.bitmap_index = \d+, \.adv_w = (\d+),', blk)]
        self.kern_scale = int(re.search(r'\.kern_scale = (\d+)', s).group(1))
        self.rcnt = int(re.search(r'\.right_class_cnt\s*= (\d+)', s).group(1))
        self.lmap = self._arr(s, 'kern_left_class_mapping')
        self.rmap = self._arr(s, 'kern_right_class_mapping')
        self.kvals = self._arr(s, 'kern_class_values', signed=True)

    @staticmethod
    def _arr(s, name, signed=False):
        m = re.search(name + r'\[\] =\s*\{(.*?)\n\};', s, re.S)
        return [int(x) for x in re.findall(r'-?\d+', m.group(1))]

    def gid(self, ch):
        cp = ord(ch)
        if 0x20 <= cp <= 0x7F:
            return cp - 0x20 + 1
        raise KeyError("non-ASCII %r: extend gid() via the cmaps" % ch)

    def kern(self, a, b):
        la = self.lmap[self.gid(a)] if self.gid(a) < len(self.lmap) else 0
        rb = self.rmap[self.gid(b)] if self.gid(b) < len(self.rmap) else 0
        if not la or not rb:
            return 0
        i = (la - 1) * self.rcnt + (rb - 1)
        return self.kvals[i] if i < len(self.kvals) else 0

    def width(self, text):
        total = 0
        for i, ch in enumerate(text):
            kv = 0
            if i + 1 < len(text):
                kv = (self.kern(ch, text[i + 1]) * self.kern_scale) >> 4
            total += (self.adv[self.gid(ch)] + kv + 8) >> 4
        return total


def main():
    f = Font(sys.argv[1])
    texts = sys.argv[2:] or ["Display      ", "[||||||....] L10/16", "Buttons     "]
    for t in texts:
        print("%4dpx  %r" % (f.width(t), t))


if __name__ == "__main__":
    main()

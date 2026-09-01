#!/usr/bin/env python3
"""Generates images/transfer.png -- the home-screen icon for the File Transfer app.

Matches the other launcher icons: 64x64 RGBA, full-bleed background (the
launcher rounds the corners into the alpha itself at load time, see sd.h), one
bold white glyph. The blue is the app's fallback_col (0x0288D1), so a build
where the PNG is missing degrades to the same colour instead of a different one.

The glyph is Wi-Fi arcs rising out of an upward arrow: the arrow is the
emitter, which reads as "sending files out" rather than merely "there is a
radio in here".

Everything is drawn at 8x and box-filtered down. PIL has no antialiased
drawing, and at 64 px an aliased arc looks broken.
"""
import os
from PIL import Image, ImageDraw

S = 8                 # supersample factor
N = 64                # final icon size
W = N * S

TOP = (0x51, 0xCB, 0xF8)      # gradient top    (lighter sky)
BOT = (0x01, 0x63, 0xAE)      # gradient bottom (deeper than fallback_col)
OUT = os.path.join(os.path.dirname(__file__), "..", "images", "transfer.png")


def px(v):
    return int(round(v * S))


img = Image.new("RGBA", (W, W), (0, 0, 0, 255))
d = ImageDraw.Draw(img)

# --- background: vertical gradient, drawn one supersampled row at a time ---
for y in range(W):
    t = y / (W - 1)
    d.line([(0, y), (W, y)],
           fill=tuple(int(round(TOP[i] + (BOT[i] - TOP[i]) * t)) for i in range(3)) + (255,))

# A soft light off the top-left, the same cheap gloss the other icons carry.
gloss = Image.new("RGBA", (W, W), (0, 0, 0, 0))
ImageDraw.Draw(gloss).ellipse([px(-24), px(-40), px(56), px(26)], fill=(255, 255, 255, 34))
img = Image.alpha_composite(img, gloss)
d = ImageDraw.Draw(img)

# --- glyph ---------------------------------------------------------------
# Arc centre. Sits low: the arcs fan up from the arrow, so the whole mark
# lands vertically centred once the stem is included.
CX, CY = 32.0, 41.0
ARC_W = 5.8                    # stroke width
ARCS = (25.5, 17.8)            # radii, outer first
A0, A1 = 208, 332              # degrees; PIL measures clockwise from 3 o'clock

# Arrow: apex, the y its head meets the stem, half-width of the head, stem width.
AP_Y, HEAD_Y, HEAD_HW, STEM_W, STEM_Y = 28.5, 38.5, 9.8, 6.6, 49.5


def draw_glyph(dr, colour, dy=0.0):
    for r in ARCS:
        dr.arc([px(CX - r), px(CY - r + dy), px(CX + r), px(CY + r + dy)],
               A0, A1, fill=colour, width=px(ARC_W))
    dr.polygon([(px(CX), px(AP_Y + dy)),
                (px(CX + HEAD_HW), px(HEAD_Y + dy)),
                (px(CX - HEAD_HW), px(HEAD_Y + dy))], fill=colour)
    dr.rounded_rectangle([px(CX - STEM_W / 2), px(HEAD_Y - 1 + dy),
                          px(CX + STEM_W / 2), px(STEM_Y + dy)],
                         radius=px(STEM_W / 2), fill=colour)


# Shadow first, one pixel down, so the white lifts off the blue the way the
# other icons' glyphs do.
shadow = Image.new("RGBA", (W, W), (0, 0, 0, 0))
draw_glyph(ImageDraw.Draw(shadow), (0, 0, 0, 70), dy=1.4)
img = Image.alpha_composite(img, shadow)

draw_glyph(ImageDraw.Draw(img), (255, 255, 255, 255))

img.resize((N, N), Image.LANCZOS).save(OUT, optimize=True)
print("wrote", os.path.normpath(OUT))

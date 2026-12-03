#!/usr/bin/env python3
"""Generate images/cart.png — the home-screen icon for the Cart app.

The other launcher icons are hand-authored art; this one is generated so the
64x64 RGBA file can be rebuilt (or recoloured) without a drawing tool. Run it
from the repo root:

    python3 tools/gen_cart_icon.py

embed_pngs.cmake picks the result up automatically at configure time, and a
MISSING cart.png is not an error — the launcher falls back to the flat colour in
sd.h's fallback_col[APP_CART].

Drawn at 4x and downsampled, because the launcher scales this art up and down
with lv_img zoom and a hard-edged 64px source shimmers when it does. The square
is deliberately full-bleed: launcher_round_icon_corners() rounds the corners into
the alpha at load time, at a radius derived from the art's own size, so rounding
them here would round them twice.
"""

from PIL import Image, ImageDraw

S = 64          # final size, matching every other launcher icon
K = 8           # supersample factor
W = S * K

BG_TOP    = (0xC9, 0x93, 0x63)   # warm cartridge-plastic amber
BG_BOTTOM = (0x76, 0x4C, 0x2F)
SHELL     = (0x44, 0x46, 0x4B)   # the cart body — DARK, so the silhouette reads
SHELL_DK  = (0x33, 0x35, 0x39)   # its moulded grip ridges
LABEL     = (0xF4, 0xEF, 0xE3)   # the paper label
LABEL_DK  = (0x8C, 0x86, 0x79)   # the printed rules on it
PINS      = (0xE8, 0xBE, 0x5C)   # the edge connector's gold fingers


def rounded(draw, box, r, fill):
    draw.rounded_rectangle(box, radius=r, fill=fill)


def main():
    bg = Image.new("RGBA", (W, W), (0, 0, 0, 0))
    bgd = ImageDraw.Draw(bg)

    # --- background: a vertical gradient, painted a row at a time ---
    for y in range(W):
        t = y / (W - 1)
        c = tuple(int(BG_TOP[i] + (BG_BOTTOM[i] - BG_TOP[i]) * t) for i in range(3))
        bgd.line([(0, y), (W, y)], fill=c + (255,))

    # The cartridge is drawn on its OWN transparent layer and composited. It has
    # to be: ImageDraw REPLACES pixels rather than blending them, so cutting the
    # chamfer with a transparent polygon on the shared image punched a hole
    # straight through the gradient behind it — which rendered as a folded-page
    # corner and was the thing making this read as a document.
    img = Image.new("RGBA", (W, W), (0, 0, 0, 0))
    d = ImageDraw.Draw(img)

    # --- the cartridge body ---
    # Classic DMG outline: a rounded rectangle whose TOP-RIGHT corner is cut off
    # at 45 degrees. That chamfer is the single feature that reads as "Game Boy
    # cartridge" rather than "floppy disk" at 24px on the carousel.
    x0, y0, x1, y1 = 15 * K, 11 * K, 49 * K, 53 * K
    cut = 13 * K
    rounded(d, (x0, y0, x1, y1), 3 * K, SHELL)
    d.polygon([(x1 - cut, y0 - K), (x1 + K, y0 - K), (x1 + K, y0 + cut)],
              fill=(0, 0, 0, 0))
    d.polygon([(x1 - cut, y0), (x1, y0 + cut), (x1, y1 - 3 * K), (x0, y1 - 3 * K),
               (x0, y0)], fill=SHELL)

    # --- the label ---
    # Deliberately the largest shape in the icon. A small label with fine detail
    # around it turned the whole thing into a document at carousel size; one big
    # pale rectangle inside a dark chamfered shell does not.
    rounded(d, (19 * K, 16 * K, 45 * K, 35 * K), 2 * K, LABEL)
    rounded(d, (23 * K, 21 * K, 41 * K, int(23.5 * K)), K, LABEL_DK)
    rounded(d, (23 * K, 27 * K, 35 * K, int(29.5 * K)), K, LABEL_DK)

    # --- the edge connector ---
    # Gold fingers at the bottom edge. Not what you see looking at a real
    # cartridge front-on (the shell hides them), but it is the one detail that
    # says "cartridge" instantly at 24px, which is the job here.
    rounded(d, (20 * K, 41 * K, 44 * K, 49 * K), K, PINS)
    for i in range(5):
        sx = (23 + i * 4) * K
        d.rectangle((sx, 41 * K, sx + int(1.4 * K), 49 * K), fill=SHELL_DK)

    out = Image.alpha_composite(bg, img)
    out.resize((S, S), Image.LANCZOS).save("images/cart.png")
    print("wrote images/cart.png")


if __name__ == "__main__":
    main()

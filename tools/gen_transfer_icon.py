#!/usr/bin/env python3
"""Generates images/transfer.png -- the home-screen icon for the File Transfer app.

Matches the other launcher icons: 64x64 RGBA, full-bleed background (the
launcher rounds the corners into the alpha itself at load time, see sd.h), one
bold light-on-colour glyph. The blue gradient brackets the app's fallback_col
(0x0288D1), so a build where the PNG is missing degrades to roughly the same
colour instead of a different one.

The glyph is a folder with an arrow knocked out of its front panel. Two earlier
attempts were pure line glyphs -- a Wi-Fi fan over an arrow, then a pair of
arrows chasing each other round an oval -- and both were wrong for the same
reason: every other icon in the launcher is a solid OBJECT with a bit of depth
(the photo card, the wrench, the shoe), so a thin two-arrow outline read as a
loading spinner sitting in the row rather than as an app.

Two things carry that depth, and both matter at 64 px:

  * The folder is TWO panels, not one silhouette. A dimmer back panel plus tab
    sits behind a bright front panel, so the top edge of the front reads as a
    real seam. One rounded rect with a nub on top just looks like a rounded rect
    with a nub on top.
  * The arrow is KNOCKED THROUGH to the background rather than drawn in a second
    colour. It costs no extra palette entry, and it stays crisp when the whole
    icon is scaled down to 32 px in the launcher's small row.

Everything is drawn at 8x and box-filtered down. PIL has no antialiased drawing,
and at 64 px an aliased curve looks broken. Note that thick arcs, if this ever
grows any, must be filled annulus POLYGONS -- PIL's wide `line` scallops its
outer edge badly at this scale.
"""
import os
from PIL import Image, ImageChops, ImageDraw, ImageFilter

S = 8                 # supersample factor
N = 64                # final icon size
W = N * S
OUT = os.path.join(os.path.dirname(__file__), "..", "images", "transfer.png")

# --- palette --------------------------------------------------------------
BG_TOP = (0x35, 0xB4, 0xEE)   # gradient top    (lighter sky)
BG_BOT = (0x02, 0x4E, 0x94)   # gradient bottom (deeper than fallback_col)
SHEEN = 40                    # top-left highlight strength, 0 disables

FRONT = ((255, 255, 255), (216, 233, 246))   # front panel, top -> bottom
BACK = ((198, 220, 237), (154, 186, 212))    # back panel + tab, ~20% dimmer

# --- geometry (all in 64 px space) ---------------------------------------
X0, X1 = 7.5, 56.5            # folder left/right; the margin is what keeps it
                              # from crowding the rounded corners the launcher
                              # punches into the alpha
TAB_X1 = 28.0                 # tab spans the left ~40% of the width
BACK_Y0, BACK_Y1 = 14.0, 50.5
FRONT_Y0, FRONT_Y1 = 25.0, 51.5   # front sits 1 px proud at the bottom
CORNER = 4.5

A_CX = 32.0                   # arrow: tip, head base, shaft end
A_TIP, A_HEAD, A_BOT = 28.5, 40.5, 47.8
A_HW, A_SW = 13.5, 10.0       # head half-width, shaft width


def px(v):
    return v * S


def vgrad(top, bot):
    """Vertical two-stop gradient over the whole canvas."""
    g = Image.new("RGBA", (W, W))
    d = ImageDraw.Draw(g)
    for y in range(W):
        t = y / (W - 1)
        d.line([(0, y), (W, y)],
               fill=tuple(int(round(top[i] + (bot[i] - top[i]) * t)) for i in range(3)) + (255,))
    return g


def background():
    bg = vgrad(BG_TOP, BG_BOT)
    if SHEEN:
        # A blurred ellipse bleeding off the top-left corner. Subtle on purpose:
        # push it much past this and it washes out the back panel, which is the
        # one tone the folder's depth depends on.
        sh = Image.new("L", (W, W), 0)
        ImageDraw.Draw(sh).ellipse([px(-30), px(-44), px(44), px(16)], fill=SHEEN)
        sh = sh.filter(ImageFilter.GaussianBlur(px(7)))
        bg = Image.composite(Image.new("RGBA", (W, W), (255, 255, 255, 255)), bg, sh)
    return bg


def back_mask():
    m = Image.new("L", (W, W), 0)
    d = ImageDraw.Draw(m)
    d.rounded_rectangle([px(X0), px(BACK_Y0), px(TAB_X1), px(BACK_Y0 + 16)],
                        radius=px(3.2), fill=255)                       # tab
    d.rounded_rectangle([px(X0), px(BACK_Y0 + 5), px(X1), px(BACK_Y1)],
                        radius=px(CORNER), fill=255)                    # panel
    return m


def front_mask():
    m = Image.new("L", (W, W), 0)
    ImageDraw.Draw(m).rounded_rectangle([px(X0), px(FRONT_Y0), px(X1), px(FRONT_Y1)],
                                        radius=px(CORNER), fill=255)
    return m


def arrow_mask():
    m = Image.new("L", (W, W), 0)
    d = ImageDraw.Draw(m)
    d.polygon([(px(A_CX), px(A_TIP)),
               (px(A_CX + A_HW), px(A_HEAD)),
               (px(A_CX - A_HW), px(A_HEAD))], fill=255)
    # Overlap the shaft 3 px up into the head so the join never hairlines open
    # after the downsample.
    d.rounded_rectangle([px(A_CX - A_SW / 2), px(A_HEAD - 3),
                         px(A_CX + A_SW / 2), px(A_BOT)], radius=px(1.9), fill=255)
    return m


bg = background()
back, front, arrow = back_mask(), front_mask(), arrow_mask()

# Drop shadow off the folder's combined silhouette -- the same lift the other
# icons' glyphs carry. Blurred rather than a hard offset copy; at 64 px a hard
# shadow just reads as a second, dirty outline.
img = bg
sil = ImageChops.lighter(back, front)
sh = sil.filter(ImageFilter.GaussianBlur(px(1.8))).point(lambda v: v * 120 // 255)
off = Image.new("L", (W, W), 0)
off.paste(sh, (0, int(px(2.4))))
img = Image.composite(Image.new("RGBA", (W, W), (2, 38, 70, 255)), img, off)

img = Image.composite(vgrad(*BACK), img, back)
img = Image.composite(vgrad(*FRONT), img, front)
img = Image.composite(bg, img, arrow)   # knock the arrow through to the background

img.resize((N, N), Image.LANCZOS).save(OUT, optimize=True)
print("wrote", os.path.normpath(OUT))

# Optional big render for eyeballing the geometry -- the 64 px result is too
# small to judge a seam or an arrowhead by. TRANSFER_ICON_PREVIEW=<path> to use it.
preview = os.environ.get("TRANSFER_ICON_PREVIEW")
if preview:
    img.resize((N * 6, N * 6), Image.LANCZOS).save(preview)
    print("preview", preview)

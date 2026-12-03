#!/usr/bin/env python3
"""Generates images/notes.png -- the home-screen icon for the Notes app.

A yellow legal pad: a dark glued binding across the top, pale yellow paper
with blue rules, and a couple of page edges showing under the bottom so it
reads as a PAD and not a single sheet. (A red margin line was tried and
dropped 2026-12-01 -- Peter didn't like it.)

It follows the launcher's house style (see gen_transfer_icon.py for the long
version): 64x64 RGBA, a full-bleed gradient in the app's own hue with one solid,
lighter object on top. The gradient is a warm gold so the pad's paler yellow
paper still separates from it, the way the white cards do on the Photos icon.
The gradient brackets fallback_col[APP_NOTES] in sd.h, so a build without the
PNG degrades to roughly the same colour.

Do NOT round the corners here: launcher_round_icon_corners() rounds them into
the alpha at load time, and doing it here too would round them twice.

Everything is drawn at 8x and box-filtered down -- PIL has no antialiased
drawing, and at 64 px an aliased edge looks broken. Run from the repo root:

    python3 tools/gen_notes_icon.py
"""
import os

from PIL import Image, ImageDraw, ImageFilter

S = 8                 # supersample factor
N = 64                # final icon size
W = N * S
OUT = os.path.join(os.path.dirname(__file__), "..", "images", "notes.png")

# --- palette --------------------------------------------------------------
BG_TOP = (0xFF, 0xCB, 0x3D)    # gradient top: warm gold
BG_BOT = (0xE3, 0x8B, 0x0B)    # gradient bottom: amber
SHEEN = 36                     # top-left highlight strength, 0 disables

PAPER = ((0xFF, 0xF8, 0xC4), (0xFC, 0xEC, 0x93))   # pale legal yellow, top -> bottom
EDGE = (0xE2, 0xCC, 0x6A)      # the page edges peeking out under the pad
BIND = ((0x8E, 0x3B, 0x2A), (0x6A, 0x2A, 0x1E))    # glued binding, top -> bottom
RULE = (0x8F, 0xB4, 0xD8)      # ruled lines
SHADOW_A = 70                  # drop-shadow alpha under the pad

# --- geometry (64 px space) -----------------------------------------------
X0, X1 = 14.0, 50.0            # pad left / right
Y0, Y1 = 11.0, 51.0            # pad top / bottom (the sheet itself); 40 tall
BIND_H = 8.0                   # binding strip height
R = 3.0                        # corner radius
LINES = 5                      # ruled lines: 6 px of paper above and below


def s(v):
    return int(round(v * S))


def vgrad(size, top, bot):
    w, h = size
    g = Image.new("RGBA", size)
    d = ImageDraw.Draw(g)
    for y in range(h):
        t = y / max(h - 1, 1)
        d.line([(0, y), (w, y)], fill=tuple(int(top[i] + (bot[i] - top[i]) * t) for i in range(3)) + (255,))
    return g


def mask_rrect(box, r):
    m = Image.new("L", (W, W), 0)
    ImageDraw.Draw(m).rounded_rectangle(box, radius=r, fill=255)
    return m


def main():
    img = vgrad((W, W), BG_TOP, BG_BOT)

    if SHEEN:   # soft top-left highlight, same trick as the transfer icon
        sh = Image.new("L", (W, W), 0)
        ImageDraw.Draw(sh).ellipse((-W // 2, -W // 2, W // 2, W // 2), fill=SHEEN)
        sh = sh.filter(ImageFilter.GaussianBlur(W // 6))
        img = Image.composite(Image.new("RGBA", (W, W), (255, 255, 255, 255)), img, sh)

    pad_box = (s(X0), s(Y0), s(X1), s(Y1))

    # Drop shadow: the whole pad silhouette (incl. page edges), offset + blurred.
    shadow = mask_rrect((s(X0), s(Y0 + 1.5), s(X1 + 0.5), s(Y1 + 3.5)), s(R))
    shadow = shadow.filter(ImageFilter.GaussianBlur(s(1.6)))
    shadow = shadow.point(lambda v: v * SHADOW_A // 255)
    img = Image.composite(Image.new("RGBA", (W, W), (0x5A, 0x32, 0x00, 255)), img, shadow)

    # Page edges: two slivers under the bottom of the top sheet.
    for k, dy in enumerate((2.6, 1.3)):
        edge = mask_rrect((s(X0 + 0.6 * (2 - k)), s(Y0), s(X1 - 0.6 * (2 - k)), s(Y1 + dy)), s(R))
        shade = tuple(int(c * (0.93 if k == 0 else 1.0)) for c in EDGE) + (255,)
        img = Image.composite(Image.new("RGBA", (W, W), shade), img, edge)

    # The top sheet.
    paper = vgrad((W, W), PAPER[0], PAPER[1])
    img = Image.composite(paper, img, mask_rrect(pad_box, s(R)))

    d = ImageDraw.Draw(img)
    # Ruled lines.
    top = Y0 + BIND_H + 6.0
    step = 5.0                     # whole px, so every gap is identical
    # Each rule is snapped to ONE whole pixel row: a line straddling a pixel
    # boundary downsamples to a blurry two-tone band.
    for i in range(LINES):
        y = float(round(top + i * step))
        d.rectangle((s(X0 + 3.0), s(y), s(X1 - 3.0), s(y + 1.0) - 1), fill=RULE + (255,))

    # Binding: rounded top corners, square bottom edge, with a darker lip.
    bind_mask = mask_rrect((s(X0), s(Y0), s(X1), s(Y0 + BIND_H + R)), s(R))
    ImageDraw.Draw(bind_mask).rectangle((0, s(Y0 + BIND_H), W, W), fill=0)
    img = Image.composite(vgrad((W, W), BIND[0], BIND[1]), img, bind_mask)
    d = ImageDraw.Draw(img)
    d.rectangle((s(X0), s(Y0 + BIND_H - 1.0), s(X1), s(Y0 + BIND_H)),
                fill=tuple(int(c * 0.75) for c in BIND[1]) + (255,))

    img.resize((N, N), Image.BOX).save(OUT)
    print("wrote", os.path.normpath(OUT))


if __name__ == "__main__":
    main()

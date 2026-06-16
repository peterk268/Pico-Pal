#!/usr/bin/env python3
# Dev aid: composes the full Now Playing screen (blue vinyl + real-ish metadata
# text + tonearm) at the device's 160x144 logical layout, rendering the tonearm
# at BOTH candidate heights so the placement can be chosen visually. Writes
# images/vinyl_np_mockup.png. Does not touch firmware or vinyl_disc_img.h.

import os
import numpy as np
from PIL import Image, ImageDraw, ImageFont

import gen_vinyl_image as gv

W, H = 160, 144            # logical screen
SCALE = 6                  # render scale for legible text
CD_DIAM = 100              # matches CD_DIAMETER in mp3.h

ACCENT = (0, 148, 225)     # 0x0094E1 title
DARK   = (32, 32, 32)      # 0x202020 metadata
GREY   = (136, 136, 136)   # 0x888888 time


def load_font(px):
    for p in ("/System/Library/Fonts/Supplemental/Arial.ttf",
              "/System/Library/Fonts/Helvetica.ttc",
              "/Library/Fonts/Arial.ttf"):
        if os.path.exists(p):
            try:
                return ImageFont.truetype(p, px)
            except Exception:
                pass
    return ImageFont.load_default()


def draw_tonearm(d, pivot, tip):
    """Draw a turntable tonearm entering from the right: pivot hub -> tube ->
    headshell + stylus resting on the disc. Coordinates in scaled pixels."""
    s = SCALE
    px, py = pivot
    tx, ty = tip
    tube = (int(70 * 1), int(75 * 1), int(85 * 1))
    # tube
    d.line([(px, py), (tx, ty)], fill=(74, 80, 92), width=int(2.4 * s))
    d.line([(px, py), (tx, ty)], fill=(120, 128, 142), width=max(1, int(0.8 * s)))  # highlight
    # pivot hub + counterweight
    r = int(4.5 * s)
    d.ellipse([px - r, py - r, px + r, py + r], fill=(96, 102, 114),
              outline=(60, 64, 72), width=max(1, int(0.5 * s)))
    d.ellipse([px - int(1.6 * s), py - int(1.6 * s), px + int(1.6 * s), py + int(1.6 * s)],
              fill=(150, 156, 168))
    # headshell at the stylus end (small angled block)
    hw, hh = int(5.5 * s), int(3.2 * s)
    d.rectangle([tx - hw // 2, ty - hh // 2, tx + hw // 2, ty + hh // 2],
                fill=(44, 48, 58))
    # stylus tip touching the disc
    d.line([(tx, ty + hh // 2), (tx, ty + hh // 2 + int(1.6 * s))],
           fill=(30, 32, 38), width=max(1, int(0.6 * s)))


def compose(needle_label, pivot, tip):
    s = SCALE
    canvas = Image.new("RGB", (W * s, H * s), (255, 255, 255))
    d = ImageDraw.Draw(canvas)

    # vinyl disc (frame 0), centered
    disc = gv.render(CD_DIAM, rot=0.0)
    disc_img = Image.fromarray(disc, "RGB").resize((CD_DIAM * s, CD_DIAM * s), Image.NEAREST)
    cx, cy = (W * s) // 2, (H * s) // 2
    canvas.paste(disc_img, (cx - CD_DIAM * s // 2, cy - CD_DIAM * s // 2))

    # faint translucent status bars (top/bottom) like the device
    bar = Image.new("RGBA", (W * s, 9 * s), (40, 40, 40, 90))
    canvas.paste(Image.alpha_composite(
        canvas.crop((0, 0, W * s, 9 * s)).convert("RGBA"), bar).convert("RGB"), (0, 0))
    canvas.paste(Image.alpha_composite(
        canvas.crop((0, (H - 8) * s, W * s, H * s)).convert("RGBA"),
        Image.new("RGBA", (W * s, 8 * s), (40, 40, 40, 90))).convert("RGB"), (0, (H - 8) * s))

    f_title = load_font(int(11 * s))
    f_body  = load_font(int(9.5 * s))

    # metadata text, matching draw_now_playing() layout (left x=13, stacked)
    x = 13 * s
    d.text((x, 13 * s), "Blue Monday", font=f_title, fill=ACCENT)
    d.text((x, 30 * s), "3 / 25", font=f_body, fill=DARK)
    d.text((x, 45 * s), "Artist: New Order", font=f_body, fill=DARK)
    d.text((x, 60 * s), "Album: Power, Corruption & Lies", font=f_body, fill=DARK)
    # time (right aligned) + progress bar
    d.text((x, 90 * s), "1:24 / 7:29", font=f_body, fill=GREY)
    bx0, by0, bx1, by1 = 13 * s, 106 * s, (W - 13) * s, 110 * s
    d.rounded_rectangle([bx0, by0, bx1, by1], radius=2 * s, fill=(208, 208, 208))
    d.rounded_rectangle([bx0, by0, bx0 + int((bx1 - bx0) * 0.19), by1],
                        radius=2 * s, fill=ACCENT)

    draw_tonearm(d, (pivot[0] * s, pivot[1] * s), (tip[0] * s, tip[1] * s))

    # caption
    d.text((6 * s, (H - 7) * s), needle_label, font=load_font(int(7 * s)), fill=(255, 255, 255))
    return canvas


def main():
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    # A: needle between title and track-number (upper); pivot upper-right
    a = compose("A: arm high (title / track #)", pivot=(152, 22), tip=(99, 31))
    # B: needle between album and time (lower); pivot mid-right
    b = compose("B: arm low (album / time)", pivot=(153, 80), tip=(99, 88))

    pad = 16
    combo = Image.new("RGB", (a.width * 2 + pad, a.height), (255, 255, 255))
    combo.paste(a, (0, 0))
    combo.paste(b, (a.width + pad, 0))
    path = os.path.join(root, "images", "vinyl_np_mockup.png")
    combo.save(path)
    print("wrote %s  (left = A arm high, right = B arm low)" % path)


if __name__ == "__main__":
    main()

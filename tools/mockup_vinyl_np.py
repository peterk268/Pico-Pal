#!/usr/bin/env python3
# Dev aid: composes the full Now Playing screen (blue vinyl + real-ish metadata
# text + tonearm) at the device's 160x144 logical layout. The tonearm is the
# ACTUAL generated sweep frame for a given playback progress, placed exactly
# where the firmware places it (VINYL_ARM_DX/DY), so this previews how the arm
# tracks inward across the track. Renders progress 0 / 0.5 / 1 as a 3-up. Writes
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

# The generated tonearm sweep + its placement (same as the firmware uses).
ARM_FRAMES, ARM_W, ARM_H, ARM_DX, ARM_DY = gv.build_tonearm_frames()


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


def paste_arm(canvas, progress):
    """Composite the generated arm frame for `progress` at the firmware position."""
    s = SCALE
    idx = int(round(progress * (len(ARM_FRAMES) - 1)))
    rgb, a = ARM_FRAMES[idx]
    arm = Image.fromarray(np.dstack([rgb, a]), "RGBA").resize(
        (ARM_W * s, ARM_H * s), Image.NEAREST)
    # screen top-left = center + offset - half size
    ox = int(round((ARM_DX + W / 2.0 - ARM_W / 2.0) * s))
    oy = int(round((ARM_DY + H / 2.0 - ARM_H / 2.0) * s))
    canvas.alpha_composite(arm, (ox, oy))


def compose(progress, label):
    s = SCALE
    canvas = Image.new("RGBA", (W * s, H * s), (255, 255, 255, 255))
    d = ImageDraw.Draw(canvas)

    # vinyl disc (frame 0), centered
    disc = gv.render(CD_DIAM, rot=0.0)
    disc_img = Image.fromarray(disc, "RGB").resize((CD_DIAM * s, CD_DIAM * s), Image.NEAREST)
    cx, cy = (W * s) // 2, (H * s) // 2
    canvas.paste(disc_img, (cx - CD_DIAM * s // 2, cy - CD_DIAM * s // 2))

    # arm sits on the disc, behind the text (composite before drawing text)
    paste_arm(canvas, progress)

    f_title = load_font(int(11 * s))
    f_body  = load_font(int(9.5 * s))

    # metadata text, matching draw_now_playing() layout (left x=13, stacked)
    x = 13 * s
    d.text((x, 13 * s), "Blue Monday", font=f_title, fill=ACCENT)
    d.text((x, 30 * s), "3 / 25", font=f_body, fill=DARK)
    d.text((x, 45 * s), "Artist: New Order", font=f_body, fill=DARK)
    d.text((x, 60 * s), "Album: Power, Corruption & Lies", font=f_body, fill=DARK)
    d.text((x, 90 * s), "%d:%02d / 7:29" % (int(progress * 7), int(progress * 59) % 60),
           font=f_body, fill=GREY)
    bx0, by0, bx1, by1 = 13 * s, 106 * s, (W - 13) * s, 110 * s
    d.rounded_rectangle([bx0, by0, bx1, by1], radius=2 * s, fill=(208, 208, 208))
    fill_w = int((bx1 - bx0) * max(0.04, progress))
    d.rounded_rectangle([bx0, by0, bx0 + fill_w, by1], radius=2 * s, fill=ACCENT)

    d.text((6 * s, (H - 7) * s), label, font=load_font(int(7 * s)), fill=(60, 60, 60))
    return canvas.convert("RGB")


def main():
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    panels = [compose(0.0, "progress 0% (outer)"),
              compose(0.5, "progress 50%"),
              compose(1.0, "progress 100% (inner)")]
    pad = 16
    combo = Image.new("RGB", (panels[0].width * 3 + pad * 2, panels[0].height), (255, 255, 255))
    for i, p in enumerate(panels):
        combo.paste(p, (i * (panels[0].width + pad), 0))
    path = os.path.join(root, "images", "vinyl_np_mockup.png")
    combo.save(path)
    print("wrote %s  (arm at 0%% / 50%% / 100%% progress)" % path)


if __name__ == "__main__":
    main()

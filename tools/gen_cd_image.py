#!/usr/bin/env python3
# Renders the Now Playing spinning-CD artwork (photoreal silver disc with
# pastel iridescent rainbow fans) and emits it as an embedded LVGL image:
#
#   cd_disc_img.h         RGB565 (LV_IMG_CF_TRUE_COLOR, LV_COLOR_16_SWAP=0)
#   images/cd_disc_preview.png   1x and 4x previews for eyeballing
#
# The art is baked onto white because the Now Playing screen background is
# white (the center hole reads as a real hole, and the square corners vanish
# when the image is rotated). Run from the repo root:
#
#   python3 tools/gen_cd_image.py
#
# Usage: python3 tools/gen_cd_image.py [--size 112]

import argparse
import os
import numpy as np
from PIL import Image

# ---------------- geometry (fractions of disc radius) ----------------
R_HOLE      = 0.155   # center hole (white = screen bg)
R_HUB_IN    = 0.205   # inner white ring around the hole
R_HUB_OUT   = 0.340   # silver hub/label ring
R_CLAMP     = 0.430   # clear clamp ring before the data area
R_DATA_OUT  = 0.972   # data area outer edge
                      # 0.972..1.0 = outer rim ring

# ---------------- look tuning ----------------
BASE_GREY      = 227.0   # data-area silver
SHEEN2_GAIN    = 16.0    # two-fold bright sweep (real discs sheen symmetrically)
SHEEN2_ANGLE   = 100.0   # degrees
SHEEN1_GAIN    = 7.0     # broad top-left light
SHEEN1_ANGLE   = 130.0
STREAK_GAIN    = 3.0     # brushed radial streak jitter
RAINBOW_SAT    = 0.42    # peak saturation of the rainbow fans
RAINBOW_HUE0   = 0.85    # hue at the fan's leading edge (magenta)
RAINBOW_HUESPAN = 0.70   # hue distance swept across the fan (-> pastel rainbow)
# (center deg, half-width deg, strength) — two pastel fans like the reference
FANS           = [(25.0, 48.0, 1.0), (205.0, 58.0, 0.85)]

SS = 4  # supersampling factor (box-filter downsample = anti-aliasing)


def hsv_to_rgb(h, s, v):
    """Vectorized HSV->RGB, all arrays in [0,1]."""
    i = np.floor(h * 6.0).astype(int) % 6
    f = h * 6.0 - np.floor(h * 6.0)
    p = v * (1.0 - s)
    q = v * (1.0 - f * s)
    t = v * (1.0 - (1.0 - f) * s)
    r = np.choose(i, [v, q, p, p, t, v])
    g = np.choose(i, [t, v, v, q, p, p])
    b = np.choose(i, [p, p, t, v, v, q])
    return r, g, b


def render(size):
    n = size * SS
    rad = n / 2.0
    yy, xx = np.mgrid[0:n, 0:n]
    x = (xx + 0.5) - rad
    y = (yy + 0.5) - rad
    r = np.sqrt(x * x + y * y) / rad          # 0..1 of disc radius
    theta = np.degrees(np.arctan2(y, x))      # -180..180

    # --- data-area silver with sheen + brushed streaks ---
    th = np.radians(theta)
    lum = np.full_like(r, BASE_GREY)
    lum += SHEEN2_GAIN * np.maximum(0.0, np.cos(2.0 * np.radians(theta - SHEEN2_ANGLE))) ** 5
    lum += SHEEN1_GAIN * np.maximum(0.0, np.cos(np.radians(theta - SHEEN1_ANGLE))) ** 2
    lum += STREAK_GAIN * (0.9 * np.sin(9 * th + 1.7)
                          + 0.7 * np.sin(23 * th + 0.4)
                          + 0.5 * np.sin(47 * th + 2.9))

    rgb = np.stack([lum, lum, lum], axis=-1)

    # --- iridescent rainbow fans (pastel, hue swept across each fan) ---
    radial_win = np.clip((r - R_CLAMP) / 0.10, 0.0, 1.0) * \
                 np.clip((R_DATA_OUT - r) / 0.06, 0.0, 1.0)
    for c, w, strength in FANS:
        d = (theta - c + 180.0) % 360.0 - 180.0   # signed angle to fan center
        t = d / w
        weight = np.exp(-2.0 * t * t) * (np.abs(t) < 1.6) * strength
        # sweep most of the hue circle across the fan: magenta..red..yellow..green..cyan
        hue = np.mod(RAINBOW_HUE0 + RAINBOW_HUESPAN * (t * 0.5 + 0.5), 1.0)
        sat = RAINBOW_SAT * weight * radial_win
        fr, fg, fb = hsv_to_rgb(hue, np.clip(sat, 0, 1), np.ones_like(hue))
        tint = np.stack([fr, fg, fb], axis=-1) * (lum + 12.0)[..., None]
        mix = (weight * radial_win)[..., None]
        rgb = rgb * (1.0 - mix) + tint * mix

    # --- center: hole / white ring / silver hub ring / clear clamp ring ---
    grad = np.clip((y / rad + 1.0) / 2.0, 0.0, 1.0)  # vertical 0..1 for subtle shading
    hub_silver = (208.0 + 26.0 * (1.0 - grad))       # lit from the top
    clamp_grey = 224.0

    out = np.full_like(rgb, 255.0)                   # white page
    m = r < 1.0
    out[m] = rgb[m]
    band = (r >= R_DATA_OUT) & (r < 1.0)             # outer rim ring
    out[band] = 198.0
    band = r < R_CLAMP                               # clear clamp ring
    out[band] = clamp_grey
    band = r < R_HUB_OUT                             # silver hub ring
    out[band] = np.stack([hub_silver] * 3, axis=-1)[band]
    band = r < R_HUB_IN                              # inner white ring
    out[band] = 246.0
    band = r < R_HOLE                                # hole = screen background
    out[band] = 255.0

    # thin darker delimiters at the ring boundaries (≈1 final px wide)
    px = SS / rad
    for edge, dim in ((R_HOLE, 0.86), (R_HUB_IN, 0.90), (R_HUB_OUT, 0.88),
                      (R_CLAMP, 0.93), (R_DATA_OUT, 0.90)):
        band = np.abs(r - edge) < (0.5 * px)
        out[band] *= dim

    out = np.clip(out, 0.0, 255.0)

    # box-filter downsample SS x SS -> size x size
    out = out.reshape(size, SS, size, SS, 3).mean(axis=(1, 3))
    return np.round(out).astype(np.uint8)


def to_rgb565_bytes(img):
    r = (img[..., 0].astype(np.uint16) >> 3) << 11
    g = (img[..., 1].astype(np.uint16) >> 2) << 5
    b = img[..., 2].astype(np.uint16) >> 3
    px = (r | g | b).flatten()
    data = np.empty(px.size * 2, dtype=np.uint8)
    data[0::2] = px & 0xFF          # LV_COLOR_16_SWAP == 0: little-endian
    data[1::2] = px >> 8
    return data


def write_header(path, data, size):
    lines = []
    lines.append("// Auto-generated by tools/gen_cd_image.py. Do not edit.")
    lines.append("// Now Playing spinning-CD artwork: %dx%d RGB565 (LV_IMG_CF_TRUE_COLOR)," % (size, size))
    lines.append("// baked onto white = the Now Playing screen background.")
    lines.append("#pragma once")
    lines.append("")
    lines.append("static const uint8_t cd_disc_map[%d] = {" % data.size)
    for i in range(0, data.size, 24):
        chunk = ",".join("0x%02x" % b for b in data[i:i + 24])
        lines.append("    " + chunk + ",")
    lines.append("};")
    lines.append("")
    lines.append("static const lv_img_dsc_t cd_disc_img = {")
    lines.append("    .header.cf = LV_IMG_CF_TRUE_COLOR,")
    lines.append("    .header.always_zero = 0,")
    lines.append("    .header.w = %d," % size)
    lines.append("    .header.h = %d," % size)
    lines.append("    .data_size = %du," % data.size)
    lines.append("    .data = cd_disc_map,")
    lines.append("};")
    lines.append("")
    with open(path, "w") as f:
        f.write("\n".join(lines))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--size", type=int, default=112, help="disc diameter in px (CD_DIAMETER)")
    args = ap.parse_args()

    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    img = render(args.size)

    pil = Image.fromarray(img, "RGB")
    preview = os.path.join(root, "images", "cd_disc_preview.png")
    pil.resize((args.size * 4, args.size * 4), Image.NEAREST).save(preview)

    header = os.path.join(root, "cd_disc_img.h")
    write_header(header, to_rgb565_bytes(img), args.size)
    print("wrote %s (%d bytes pixel data) and %s" %
          (header, args.size * args.size * 2, preview))


if __name__ == "__main__":
    main()

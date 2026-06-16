#!/usr/bin/env python3
# Renders the Now Playing spinning-VINYL artwork (blue colored-vinyl record with
# concentric grooves, a white center label, and a glossy sheen) as PRE-ROTATED
# frames and emits them as embedded LVGL images:
#
#   vinyl_disc_img.h             N x RGB565 frames (LV_IMG_CF_TRUE_COLOR, swap=0)
#   images/vinyl_disc_preview.png   4x preview of frame 0
#   images/vinyl_disc_spin.gif      animated preview of the spin
#
# Same engine as the CD (gen_cd_image.py): frame-swapping (lv_img_set_src) keeps
# the per-tick cost to a plain blit — no runtime rotation math — so the MP3
# decode/DMA timing margin is safe. The rotating feature (a 2-lobe groove sheen)
# is exactly 180-degree symmetric, so N frames over 180 degrees read as a full
# revolution. Baked onto white (the Now Playing screen bg) like the CD.
#
# Vinyl is normally black, but the Now Playing metadata text is dark and overlays
# the disc, so this is a deliberately LIGHT "blue colored-vinyl" pressing: light
# enough (luminance ~190) that the existing 0x202020 text stays readable with no
# text-color change, while grooves + white label + tonearm still read as a record.
#
# The tonearm is NOT part of these frames (it doesn't spin) — see gen_vinyl_tonearm.
#
# Usage: python3 tools/gen_vinyl_image.py [--size 100] [--frames 15]

import argparse
import os
import numpy as np
from PIL import Image, ImageDraw

# ---------------- geometry (fractions of disc radius) ----------------
R_HOLE      = 0.045   # center spindle hole (white = screen bg)
R_LABEL     = 0.34    # white center label
R_LABEL_RNG = 0.355   # thin accent ring around the label
R_GROOVE_IN = 0.40    # grooved area inner edge (just outside the label)
R_GROOVE_OUT = 0.965  # grooved area outer edge
                      # 0.965..1.0 = smooth outer rim

# ---------------- look tuning ----------------
VINYL_RGB   = (180, 196, 224)   # base blue vinyl (light: dark text stays readable)
RIM_RGB     = (150, 166, 198)   # slightly deeper blue at the outer rim
GROOVE_DEPTH = 14.0             # peak-to-trough groove shading (keep modest = readable)
GROOVE_FREQ = 130.0             # concentric groove count across the radius
LABEL_RGB   = (249, 248, 251)   # near-white center label ("white center")
LABEL_RING_RGB = (0, 148, 225)  # accent ring (ACCENT_COLOR 0x0094E1)
SHEEN_GAIN  = 30.0              # rotating 2-lobe specular highlight (the spin cue)
SHEEN_POW   = 6.0               # tighter = more defined sheen lobes
GLOSS_GAIN  = 18.0              # static top-left gloss (lighting, doesn't rotate)
GLOSS_ANGLE = 125.0

SS = 4  # supersampling factor (box-filter downsample = anti-aliasing)

# ---------------- tonearm (static overlay, does NOT spin) ----------------
# Placement is "B" (low): the arm enters from the right between the album and
# time lines, stylus resting on the lower-right of the disc. Coordinates below
# are in the device's 160x144 logical screen; the emitted image is just the
# arm's bounding box, and VINYL_ARM_DX/DY (emitted) center it on screen so the
# firmware can align it CENTER like the disc (robust to the parent's origin).
SCREEN_W, SCREEN_H = 160, 144
ARM_PIVOT = (153, 80)        # pivot hub (right edge) in screen coords
ARM_TIP   = (99, 88)         # stylus / headshell resting on the disc
ARM_X0, ARM_Y0 = 94, 73      # top-left of the arm image on screen
ARM_W,  ARM_H  = 64, 20      # arm image size


def render(size, rot=0.0):
    """Render one frame with the rotating sheen advanced by `rot` degrees.

    The grooves and label are static; the 2-lobe specular sheen rotates (it's
    180-degree symmetric, so N frames over 180 degrees loop seamlessly). The
    broad top gloss is fixed lighting and does not rotate.
    """
    n = size * SS
    rad = n / 2.0
    yy, xx = np.mgrid[0:n, 0:n]
    x = (xx + 0.5) - rad
    y = (yy + 0.5) - rad
    r = np.sqrt(x * x + y * y) / rad          # 0..1 of disc radius
    theta = np.degrees(np.arctan2(y, x))      # -180..180 (static features)

    # --- base vinyl with concentric grooves ---
    base = np.array(VINYL_RGB, float)
    # deepen slightly toward the rim
    rim_mix = np.clip((r - 0.55) / 0.45, 0.0, 1.0)[..., None]
    lum_rgb = base * (1 - rim_mix) + np.array(RIM_RGB, float) * rim_mix
    # fine concentric grooves (radial sinusoid), only in the grooved band
    groove_band = np.clip((r - R_GROOVE_IN) / 0.03, 0.0, 1.0) * \
                  np.clip((R_GROOVE_OUT - r) / 0.03, 0.0, 1.0)
    grooves = np.sin(r * GROOVE_FREQ * np.pi) * 0.5 * GROOVE_DEPTH * groove_band
    lum_rgb = lum_rgb + grooves[..., None]

    # --- rotating 2-lobe specular sheen (the visible spin cue) ---
    sheen = SHEEN_GAIN * np.maximum(0.0, np.cos(np.radians(2.0 * (theta - rot)))) ** SHEEN_POW
    lum_rgb = lum_rgb + (sheen * groove_band)[..., None]
    # --- static broad top gloss (fixed lighting) ---
    gloss = GLOSS_GAIN * np.maximum(0.0, np.cos(np.radians(theta - GLOSS_ANGLE))) ** 2
    lum_rgb = lum_rgb + (gloss * np.clip(1.0 - r, 0, 1))[..., None]

    rgb = lum_rgb

    # --- center: white label / accent ring / spindle hole ---
    out = np.full_like(rgb, 255.0)                   # white page
    m = r < 1.0
    out[m] = rgb[m]
    band = (r >= R_GROOVE_OUT) & (r < 1.0)           # smooth outer rim
    out[band] = np.array(RIM_RGB, float)
    band = r < R_LABEL_RNG                            # accent ring
    out[band] = np.array(LABEL_RING_RGB, float)
    band = r < R_LABEL                                # white label
    out[band] = np.array(LABEL_RGB, float)
    band = r < R_HOLE                                 # spindle hole = screen bg
    out[band] = 255.0

    # thin darker delimiters at ring boundaries (≈1 final px)
    px = SS / rad
    for edge, dim in ((R_HOLE, 0.85), (R_LABEL, 0.90),
                      (R_GROOVE_OUT, 0.92), (1.0 - 0.5 * px, 0.92)):
        band = np.abs(r - edge) < (0.5 * px)
        out[band] *= dim

    out = np.clip(out, 0.0, 255.0)
    out = out.reshape(size, SS, size, SS, 3).mean(axis=(1, 3))
    return np.round(out).astype(np.uint8)


def render_tonearm():
    """Draw the tonearm overlay (TRUE_COLOR_ALPHA): pivot hub -> tube -> headshell
    + stylus, entering from the right. Returns (rgb HxWx3, alpha HxW) at 1x."""
    s = SS
    im = Image.new("RGBA", (ARM_W * s, ARM_H * s), (0, 0, 0, 0))
    d = ImageDraw.Draw(im)
    px = (ARM_PIVOT[0] - ARM_X0) * s
    py = (ARM_PIVOT[1] - ARM_Y0) * s
    tx = (ARM_TIP[0] - ARM_X0) * s
    ty = (ARM_TIP[1] - ARM_Y0) * s
    # tube + thin specular highlight along it
    d.line([(px, py), (tx, ty)], fill=(74, 80, 92, 255), width=int(2.4 * s))
    d.line([(px, py), (tx, ty)], fill=(120, 128, 142, 255), width=max(1, int(0.8 * s)))
    # pivot hub + bright center (counterweight end)
    r = int(4.5 * s)
    d.ellipse([px - r, py - r, px + r, py + r], fill=(96, 102, 114, 255),
              outline=(60, 64, 72, 255), width=max(1, int(0.5 * s)))
    r2 = int(1.6 * s)
    d.ellipse([px - r2, py - r2, px + r2, py + r2], fill=(150, 156, 168, 255))
    # headshell block at the stylus end + stylus tip onto the disc
    hw, hh = int(5.5 * s), int(3.2 * s)
    d.rectangle([tx - hw // 2, ty - hh // 2, tx + hw // 2, ty + hh // 2], fill=(44, 48, 58, 255))
    d.line([(tx, ty + hh // 2), (tx, ty + hh // 2 + int(1.6 * s))],
           fill=(30, 32, 38, 255), width=max(1, int(0.6 * s)))
    im = im.resize((ARM_W, ARM_H), Image.LANCZOS)
    arr = np.array(im)
    return arr[..., :3].astype(np.uint8), arr[..., 3].astype(np.uint8)


def to_alpha_bytes(rgb, a):
    """TRUE_COLOR_ALPHA for LV_COLOR_DEPTH=16, swap=0: [lo, hi, alpha] per px."""
    r = (rgb[..., 0].astype(np.uint16) >> 3) << 11
    g = (rgb[..., 1].astype(np.uint16) >> 2) << 5
    b = rgb[..., 2].astype(np.uint16) >> 3
    px = (r | g | b).flatten()
    al = a.flatten()
    out = np.empty(px.size * 3, dtype=np.uint8)
    out[0::3] = px & 0xFF
    out[1::3] = px >> 8
    out[2::3] = al
    return out


def to_rgb565_bytes(img):
    r = (img[..., 0].astype(np.uint16) >> 3) << 11
    g = (img[..., 1].astype(np.uint16) >> 2) << 5
    b = img[..., 2].astype(np.uint16) >> 3
    px = (r | g | b).flatten()
    data = np.empty(px.size * 2, dtype=np.uint8)
    data[0::2] = px & 0xFF          # LV_COLOR_16_SWAP == 0: little-endian
    data[1::2] = px >> 8
    return data


def write_header(path, frames, size, arm_rgb, arm_a):
    lines = []
    lines.append("// Auto-generated by tools/gen_vinyl_image.py. Do not edit.")
    lines.append("// Now Playing spinning-VINYL artwork: %d pre-rotated %dx%d RGB565 frames" % (len(frames), size, size))
    lines.append("// (LV_IMG_CF_TRUE_COLOR) spanning 180 degrees — the rotating sheen is")
    lines.append("// 2-fold symmetric, so cycling the frames reads as a full revolution.")
    lines.append("// Baked onto white = the Now Playing screen background.")
    lines.append("#pragma once")
    lines.append("")
    for fi, data in enumerate(frames):
        lines.append("static const uint8_t vinyl_disc_map_%02d[%d] = {" % (fi, data.size))
        for i in range(0, data.size, 24):
            chunk = ",".join("0x%02x" % b for b in data[i:i + 24])
            lines.append("    " + chunk + ",")
        lines.append("};")
        lines.append("")
    lines.append("#define VINYL_DISC_FRAMES %d" % len(frames))
    lines.append("static const lv_img_dsc_t vinyl_disc_frames[VINYL_DISC_FRAMES] = {")
    for fi, data in enumerate(frames):
        lines.append("    { .header.cf = LV_IMG_CF_TRUE_COLOR, .header.always_zero = 0,")
        lines.append("      .header.w = %d, .header.h = %d," % (size, size))
        lines.append("      .data_size = %du, .data = vinyl_disc_map_%02d }," % (data.size, fi))
    lines.append("};")
    lines.append("")

    # --- static tonearm overlay (TRUE_COLOR_ALPHA; does NOT spin) ---
    arm = to_alpha_bytes(arm_rgb, arm_a)
    lines.append("// Tonearm overlay: drawn on top of the disc, entering from the right.")
    lines.append("static const uint8_t vinyl_tonearm_map[%d] = {" % arm.size)
    for i in range(0, arm.size, 24):
        lines.append("    " + ",".join("0x%02x" % b for b in arm[i:i + 24]) + ",")
    lines.append("};")
    lines.append("static const lv_img_dsc_t vinyl_tonearm_img = {")
    lines.append("    .header.cf = LV_IMG_CF_TRUE_COLOR_ALPHA, .header.always_zero = 0,")
    lines.append("    .header.w = %d, .header.h = %d, .data_size = %du, .data = vinyl_tonearm_map };"
                 % (ARM_W, ARM_H, arm.size))
    lines.append("")
    # Center-offset placement (screen 160x144): align the arm image CENTER with
    # these offsets, like the disc, so it doesn't depend on the parent's origin.
    dx = ARM_X0 + ARM_W / 2.0 - SCREEN_W / 2.0
    dy = ARM_Y0 + ARM_H / 2.0 - SCREEN_H / 2.0
    lines.append("#define VINYL_ARM_W   %d" % ARM_W)
    lines.append("#define VINYL_ARM_H   %d" % ARM_H)
    lines.append("#define VINYL_ARM_DX  %d   // center-offset placement (px from screen center)" % int(round(dx)))
    lines.append("#define VINYL_ARM_DY  %d" % int(round(dy)))
    lines.append("")

    with open(path, "w") as f:
        f.write("\n".join(lines))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--size", type=int, default=100, help="disc diameter in px (CD_DIAMETER)")
    ap.add_argument("--frames", type=int, default=15, help="frames across 180 degrees")
    args = ap.parse_args()

    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    imgs = [render(args.size, rot=180.0 * i / args.frames) for i in range(args.frames)]

    preview = os.path.join(root, "images", "vinyl_disc_preview.png")
    pils = [Image.fromarray(im, "RGB").resize((args.size * 4, args.size * 4), Image.NEAREST)
            for im in imgs]
    pils[0].save(preview)
    gif = os.path.join(root, "images", "vinyl_disc_spin.gif")
    pils[0].save(gif, save_all=True, append_images=pils[1:], duration=100, loop=0)

    arm_rgb, arm_a = render_tonearm()
    header = os.path.join(root, "vinyl_disc_img.h")
    write_header(header, [to_rgb565_bytes(im) for im in imgs], args.size, arm_rgb, arm_a)
    total = args.frames * args.size * args.size * 2
    print("wrote %s (%d frames, %.0f KB pixel data, +tonearm %dx%d), %s, %s" %
          (header, args.frames, total / 1024.0, ARM_W, ARM_H, preview, gif))


if __name__ == "__main__":
    main()

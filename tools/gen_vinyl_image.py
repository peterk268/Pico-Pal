#!/usr/bin/env python3
# Renders the Now Playing spinning-VINYL artwork (translucent colored-vinyl record
# with a swirled dye, concentric grooves, a white center label, and a glossy
# sheen) as PRE-ROTATED frames and emits them as embedded LVGL images:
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
# the disc, so this is a deliberately LIGHT TRANSLUCENT colored-vinyl pressing --
# a swirled dye that runs palest at the rim -- light enough that the existing
# 0x202020 text stays readable with no text-color change, while grooves + white
# label + tonearm still read as a record.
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
# Translucent "colored-vinyl" pressing rather than a flat paint fill: the dye is
# poured into the puck, so its DENSITY swirls -- pale (the white page showing
# through) where the dye ran thin, saturated where it pooled -- and the pressing
# thins toward the rim, which makes the OUTER EDGE the lightest part of the disc.
# The swirl field is 2-fold symmetric in theta and rotates with the sheen, so the
# frames-over-180-degrees loop still reads as one revolution.
DYE_PALE    = (236, 247, 252)   # thinnest dye (nearly the white background)
DYE_DEEP    = (140, 196, 226)   # thickest dye pool
DYE_EDGE    = 0.55              # how much the dye thins out at the rim (0..1)
DYE_CORE    = 0.92              # dye density just outside the label
SWIRL_LOBES = 2.0               # fundamental lobe count; MUST stay EVEN -- every
                                # harmonic below is a multiple of it, and only even
                                # harmonics keep the swirl 2-fold symmetric (which
                                # is what lets N frames over 180 deg loop seamlessly)
SWIRL_GAIN  = 0.18              # marbled pour-streak strength (dye density)
SWIRL_TWIST_A = 2.6             # stroke sweep per unit radius (field A)
SWIRL_TWIST_B = -3.4            # oppositely-swept second field = marbling
GROOVE_DEPTH = 8.0              # peak-to-trough groove shading (modest = readable)
GROOVE_FREQ = 130.0             # concentric groove count across the radius
LABEL_RGB   = (249, 248, 251)   # near-white center label ("white center")
LABEL_RING_RGB = (0, 148, 225)  # accent ring (ACCENT_COLOR 0x0094E1)
SHEEN_GAIN  = 12.0              # rotating 2-lobe specular highlight (the spin cue)
SHEEN_POW   = 2.5               # LOWER = broader, softer lobes (higher = a hard streak)
GLOSS_GAIN  = 10.0              # static top-left gloss (lighting, doesn't rotate)
GLOSS_ANGLE = 125.0
RIM_EDGE_DIM = 0.86             # 1px contour so the pale rim keeps a silhouette

SS = 4  # supersampling factor (box-filter downsample = anti-aliasing)

# ---------------- tonearm (overlay; does NOT spin, but ADVANCES) ----------------
# Placement is "B" (low): the arm enters from the right between the album and
# time lines. It pivots about a fixed hub so the stylus tracks the grooves
# INWARD as the track plays — frame 0 = progress 0 (outer groove), last frame =
# progress 1 (inner, near the white label). The firmware swaps frames by
# playback progress (the cassette-cog frame-swap pattern), so there is no runtime
# rotation. The emitted image is the bounding box of the WHOLE sweep, and
# VINYL_ARM_DX/DY (emitted) center it on screen so the firmware aligns it CENTER
# like the disc (robust to the parent's origin).
SCREEN_W, SCREEN_H = 160, 144
ARM_PIVOT  = (153, 80)       # pivot hub (right edge) in screen coords (fixed)
ARM_TIP    = (99, 88)        # stylus at progress 1 (inner, end of record)
ARM_SWEEP_DEG = 12.0         # total outward swing at progress 0 (tune via mockup)
ARM_FRAMES = 12              # stepped sweep frames (progress 0 -> 1)
# Generous work canvas (screen coords) the sweep is drawn into before auto-crop.
ARM_WORK_X0, ARM_WORK_Y0 = 90, 72
ARM_WORK_W,  ARM_WORK_H  = 70, 36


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

    # --- translucent dye: density swirls, and thins out toward the rim ---
    # radial dye profile: dense just outside the label, thinning to the edge
    t = np.clip((r - R_GROOVE_IN) / (1.0 - R_GROOVE_IN), 0.0, 1.0)
    dens = DYE_CORE - DYE_EDGE * t ** 1.5
    # marbled pour: two oppositely-swept streak fields (even harmonics only =
    # 2-fold symmetric), swept by radius so the streaks curve like brush strokes
    a = np.radians(theta - rot) + SWIRL_TWIST_A * r
    b = np.radians(theta - rot) + SWIRL_TWIST_B * r * r
    swirl = (0.70 * np.sin(1.0 * SWIRL_LOBES * a + 1.3) +
             0.26 * np.sin(2.0 * SWIRL_LOBES * b + 1.1) +
             0.10 * np.sin(4.0 * SWIRL_LOBES * a + 2.2))
    # the pour is thinnest at the rim, so let the streaks fade out there too
    dens = np.clip(dens + SWIRL_GAIN * swirl * (1.0 - 0.45 * t), 0.0, 1.0)

    pale = np.array(DYE_PALE, float)
    deep = np.array(DYE_DEEP, float)
    lum_rgb = pale + (deep - pale) * dens[..., None]

    # --- fine concentric grooves (radial sinusoid), only in the grooved band ---
    groove_band = np.clip((r - R_GROOVE_IN) / 0.03, 0.0, 1.0) * \
                  np.clip((R_GROOVE_OUT - r) / 0.03, 0.0, 1.0)
    grooves = np.sin(r * GROOVE_FREQ * np.pi) * 0.5 * GROOVE_DEPTH * groove_band
    lum_rgb = lum_rgb + grooves[..., None]

    # --- rotating 2-lobe specular sheen (the visible spin cue) ---
    # carried all the way out over the smooth rim, unlike the grooves
    disc_band = np.clip((r - R_LABEL_RNG) / 0.04, 0.0, 1.0) * \
                np.clip((1.0 - r) / 0.03, 0.0, 1.0)
    sheen = SHEEN_GAIN * np.maximum(0.0, np.cos(np.radians(2.0 * (theta - rot)))) ** SHEEN_POW
    lum_rgb = lum_rgb + (sheen * disc_band)[..., None]
    # --- static broad top gloss (fixed lighting) ---
    gloss = GLOSS_GAIN * np.maximum(0.0, np.cos(np.radians(theta - GLOSS_ANGLE))) ** 2
    lum_rgb = lum_rgb + (gloss * np.clip(1.0 - r, 0, 1))[..., None]

    rgb = lum_rgb

    # --- center: white label / accent ring / spindle hole ---
    out = np.full_like(rgb, 255.0)                   # white page
    m = r < 1.0
    out[m] = rgb[m]
    band = r < R_LABEL_RNG                            # accent ring
    out[band] = np.array(LABEL_RING_RGB, float)
    band = r < R_LABEL                                # white label
    out[band] = np.array(LABEL_RGB, float)
    band = r < R_HOLE                                 # spindle hole = screen bg
    out[band] = 255.0

    # thin darker delimiters at ring boundaries (≈1 final px)
    px = SS / rad
    for edge, dim in ((R_HOLE, 0.85), (R_LABEL, 0.90),
                      (R_GROOVE_OUT, 0.94), (1.0 - 0.5 * px, RIM_EDGE_DIM)):
        band = np.abs(r - edge) < (0.5 * px)
        out[band] *= dim

    out = np.clip(out, 0.0, 255.0)
    out = out.reshape(size, SS, size, SS, 3).mean(axis=(1, 3))
    return np.round(out).astype(np.uint8)


def arm_tip_for_progress(p):
    """Stylus position at progress p (0..1): on an arc of fixed arm-length about
    the pivot, swinging from the outer groove (p=0) to ARM_TIP inner (p=1)."""
    dx, dy = ARM_TIP[0] - ARM_PIVOT[0], ARM_TIP[1] - ARM_PIVOT[1]
    length = np.hypot(dx, dy)
    phi_inner = np.arctan2(dy, dx)
    phi = phi_inner - np.radians(ARM_SWEEP_DEG) * (1.0 - p)   # smaller phi = outer
    return ARM_PIVOT[0] + length * np.cos(phi), ARM_PIVOT[1] + length * np.sin(phi)


def render_tonearm_frame(p):
    """Draw one tonearm frame (pivot hub -> tube -> headshell + stylus) for
    progress p onto the full SS work canvas. Returns an RGBA PIL image."""
    s = SS
    im = Image.new("RGBA", (ARM_WORK_W * s, ARM_WORK_H * s), (0, 0, 0, 0))
    d = ImageDraw.Draw(im)
    px = (ARM_PIVOT[0] - ARM_WORK_X0) * s
    py = (ARM_PIVOT[1] - ARM_WORK_Y0) * s
    tipx, tipy = arm_tip_for_progress(p)
    tx = (tipx - ARM_WORK_X0) * s
    ty = (tipy - ARM_WORK_Y0) * s
    # tube + thin specular highlight along it
    d.line([(px, py), (tx, ty)], fill=(74, 80, 92, 255), width=int(2.4 * s))
    d.line([(px, py), (tx, ty)], fill=(120, 128, 142, 255), width=max(1, int(0.8 * s)))
    # pivot hub + bright center (counterweight end)
    r = int(4.5 * s)
    d.ellipse([px - r, py - r, px + r, py + r], fill=(96, 102, 114, 255),
              outline=(60, 64, 72, 255), width=max(1, int(0.5 * s)))
    r2 = int(1.6 * s)
    d.ellipse([px - r2, py - r2, px + r2, py + r2], fill=(150, 156, 168, 255))
    # headshell block at the stylus end + stylus tip dropping onto the disc
    hw, hh = int(5.5 * s), int(3.2 * s)
    d.rectangle([tx - hw // 2, ty - hh // 2, tx + hw // 2, ty + hh // 2], fill=(44, 48, 58, 255))
    d.line([(tx, ty + hh // 2), (tx, ty + hh // 2 + int(1.6 * s))],
           fill=(30, 32, 38, 255), width=max(1, int(0.6 * s)))
    return im


def build_tonearm_frames():
    """Render the sweep, auto-crop to the union bounding box of all frames, and
    downsample. Returns (frames[(rgb,a)], arm_w, arm_h, dx, dy) where dx/dy are
    the center-offset placement (px from screen center)."""
    ss_frames = [render_tonearm_frame(i / (ARM_FRAMES - 1)) for i in range(ARM_FRAMES)]
    # union alpha bbox (at SS scale)
    union = np.zeros((ARM_WORK_H * SS, ARM_WORK_W * SS), dtype=np.uint8)
    for im in ss_frames:
        union = np.maximum(union, np.array(im)[..., 3])
    ys, xs = np.where(union > 0)
    m = SS  # 1px margin
    x0 = max(0, xs.min() - m); x1 = min(union.shape[1], xs.max() + 1 + m)
    y0 = max(0, ys.min() - m); y1 = min(union.shape[0], ys.max() + 1 + m)
    # snap the crop to whole output pixels so downsampling stays aligned
    x0 -= x0 % SS; y0 -= y0 % SS
    x1 += (-x1) % SS; y1 += (-y1) % SS
    arm_w, arm_h = (x1 - x0) // SS, (y1 - y0) // SS

    frames = []
    for im in ss_frames:
        crop = im.crop((x0, y0, x1, y1)).resize((arm_w, arm_h), Image.LANCZOS)
        arr = np.array(crop)
        frames.append((arr[..., :3].astype(np.uint8), arr[..., 3].astype(np.uint8)))

    # crop origin back to screen coords -> center offset placement
    ox = ARM_WORK_X0 + x0 / SS
    oy = ARM_WORK_Y0 + y0 / SS
    dx = ox + arm_w / 2.0 - SCREEN_W / 2.0
    dy = oy + arm_h / 2.0 - SCREEN_H / 2.0
    return frames, arm_w, arm_h, int(round(dx)), int(round(dy))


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


def write_header(path, frames, size, arm_frames, arm_w, arm_h, arm_dx, arm_dy):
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

    # --- tonearm sweep (TRUE_COLOR_ALPHA frames; swapped by playback progress,
    #     frame 0 = outer groove .. last = inner near the label) ---
    lines.append("// Tonearm sweep: %d frames swapped by progress (0=outer groove, last=inner)."
                 % len(arm_frames))
    for fi, (rgb, a) in enumerate(arm_frames):
        arm = to_alpha_bytes(rgb, a)
        lines.append("static const uint8_t vinyl_tonearm_map_%02d[%d] = {" % (fi, arm.size))
        for i in range(0, arm.size, 24):
            lines.append("    " + ",".join("0x%02x" % b for b in arm[i:i + 24]) + ",")
        lines.append("};")
    lines.append("#define VINYL_ARM_FRAMES %d" % len(arm_frames))
    lines.append("static const lv_img_dsc_t vinyl_tonearm_frames[VINYL_ARM_FRAMES] = {")
    for fi, (rgb, a) in enumerate(arm_frames):
        sz = rgb.shape[0] * rgb.shape[1] * 3
        lines.append("    { .header.cf = LV_IMG_CF_TRUE_COLOR_ALPHA, .header.always_zero = 0,")
        lines.append("      .header.w = %d, .header.h = %d, .data_size = %du, .data = vinyl_tonearm_map_%02d },"
                     % (arm_w, arm_h, sz, fi))
    lines.append("};")
    lines.append("")
    # Center-offset placement (screen 160x144): align the arm image CENTER with
    # these offsets, like the disc, so it doesn't depend on the parent's origin.
    lines.append("#define VINYL_ARM_W   %d" % arm_w)
    lines.append("#define VINYL_ARM_H   %d" % arm_h)
    lines.append("#define VINYL_ARM_DX  %d   // center-offset placement (px from screen center)" % arm_dx)
    lines.append("#define VINYL_ARM_DY  %d" % arm_dy)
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

    arm_frames, arm_w, arm_h, arm_dx, arm_dy = build_tonearm_frames()
    header = os.path.join(root, "vinyl_disc_img.h")
    write_header(header, [to_rgb565_bytes(im) for im in imgs], args.size,
                 arm_frames, arm_w, arm_h, arm_dx, arm_dy)

    # Sweep preview: the arm advancing 0->1 over a static disc (frame 0).
    sweep = os.path.join(root, "images", "vinyl_arm_sweep.gif")
    base = Image.fromarray(imgs[0], "RGB").convert("RGBA")
    sw = []
    # screen-coord top-left of the arm image (inverse of the emitted center offset)
    ox = int(round(arm_dx + SCREEN_W / 2.0 - arm_w / 2.0))
    oy = int(round(arm_dy + SCREEN_H / 2.0 - arm_h / 2.0))
    # the disc image is centered on screen; its top-left in screen coords:
    dlx, dly = (SCREEN_W - args.size) // 2, (SCREEN_H - args.size) // 2
    for rgb, a in arm_frames:
        frame = base.copy()
        arm_im = Image.fromarray(np.dstack([rgb, a]), "RGBA")
        frame.alpha_composite(arm_im, (ox - dlx, oy - dly))
        sw.append(frame.resize((args.size * 4, args.size * 4), Image.NEAREST))
    sw[0].save(sweep, save_all=True, append_images=sw[1:], duration=160, loop=0)

    total = args.frames * args.size * args.size * 2
    print("wrote %s (%d disc frames, %.0f KB, +tonearm %d frames %dx%d, DX=%d DY=%d), %s, %s, %s" %
          (header, args.frames, total / 1024.0, len(arm_frames), arm_w, arm_h,
           arm_dx, arm_dy, preview, gif, sweep))


if __name__ == "__main__":
    main()

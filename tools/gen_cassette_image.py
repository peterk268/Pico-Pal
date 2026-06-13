#!/usr/bin/env python3
# Renders the Now Playing cassette artwork as embedded LVGL images:
#
#   cassette_img.h               static shell + N pre-rotated hub-cog frames
#   images/cassette_preview.png  4x composite preview (shell + reels at ~35%)
#
# Unlike the CD, the cassette has TWO independent motions — the reels spin AND
# the tape winds from one reel to the other across the song — so it can't be a
# single rotating loop. Split:
#   * SHELL  : one static photoreal transparent/tinted body (this file) drawn
#              as TRUE_COLOR_ALPHA so its rounded corners are really see-through
#              on the white screen, and a runtime accent recolor tints only the
#              shell (not the corners).
#   * REELS  : drawn live by the firmware on top — a dark wound-tape pack per
#              reel (LVGL circle, radius from playback progress) + the spinning
#              hub cog (the pre-rotated frames from this file). Freezes on pause.
#
# The shell is rendered NEUTRAL grey; the firmware recolors it toward the UI
# ACCENT_COLOR at runtime, so the tint follows the compile-time accent.
#
# Usage: python3 tools/gen_cassette_image.py [--cogframes 12]

import argparse
import os
import numpy as np
from PIL import Image

SS = 4                       # supersampling (box-filter downsample = AA)

# ---- shell geometry (px, must match the CASS_* #defines emitted below) ----
W, H        = 144, 92        # shell image size
REEL_DX     = 30             # reel center offset from middle (+/- x)
REEL_CY     = 6              # reel center offset below middle (y)
PACK_RMIN   = 7.0            # wound-tape pack radius when the reel is empty (= hub)
PACK_RMAX   = 17.0           # ...when the reel is full
COG_SZ      = 18             # hub-cog frame size (square)
COG_TEETH   = 6              # clutch-gear teeth

# ---- neutral palette (RGB, recolored toward accent at runtime) ----
SHELL_RGB   = (206, 211, 216)
SHELL_TOP   = (224, 228, 232)   # lighter toward the top (molded gradient)
EDGE_RGB    = (150, 156, 162)   # outline / molded edge
LABEL_RGB   = (244, 246, 248)
WINDOW_RGB  = (120, 128, 136)   # darker "see inside" smoke
SEAT_RGB    = (232, 235, 238)   # white reel-seat ring
SCREW_RGB   = (140, 146, 152)
COG_RGB     = (228, 232, 236)   # light clutch gear
SHELL_A     = 0.62              # base shell translucency
WINDOW_A    = 0.50


def grid(w, h):
    yy, xx = np.mgrid[0:h, 0:w]
    return (xx + 0.5), (yy + 0.5)


def rrect(x, y, cx, cy, w, h, r):
    """Soft (1px-AA) rounded-rectangle coverage in [0,1]."""
    dx = np.abs(x - cx) - (w / 2.0 - r)
    dy = np.abs(y - cy) - (h / 2.0 - r)
    dx = np.maximum(dx, 0.0)
    dy = np.maximum(dy, 0.0)
    dist = np.sqrt(dx * dx + dy * dy) - r
    return np.clip(0.5 - dist, 0.0, 1.0)


def disc(x, y, cx, cy, r):
    d = np.sqrt((x - cx) ** 2 + (y - cy) ** 2) - r
    return np.clip(0.5 - d, 0.0, 1.0)


def ring(x, y, cx, cy, r, width):
    d = np.abs(np.sqrt((x - cx) ** 2 + (y - cy) ** 2) - r) - width / 2.0
    return np.clip(0.5 - d, 0.0, 1.0)


def over(dst_rgb, dst_a, cov, rgb, a):
    """Composite a flat-color layer (coverage*a) over an RGBA accumulator."""
    src_a = cov * a
    out_a = src_a + dst_a * (1.0 - src_a)
    safe = np.where(out_a > 1e-6, out_a, 1.0)[..., None]
    src = np.array(rgb, float)
    dst_rgb[:] = (src * src_a[..., None] + dst_rgb * (dst_a * (1.0 - src_a))[..., None]) / safe
    dst_a[:] = out_a


def render_shell():
    w, h = W * SS, H * SS
    x, y = grid(w, h)
    cx, cy = w / 2.0, h / 2.0
    s = float(SS)
    rgb = np.zeros((h, w, 3))
    a = np.zeros((h, w))

    # body with vertical molded gradient (lighter at the top)
    body = rrect(x, y, cx, cy, (W - 6) * s, (H - 6) * s, 9 * s)
    grad = np.clip(y / h, 0, 1)[..., None]
    body_rgb = np.array(SHELL_TOP) * (1 - grad) + np.array(SHELL_RGB) * grad
    src_a = body * SHELL_A
    a[:] = src_a
    rgb[:] = body_rgb * src_a[..., None]
    # premultiplied-ish accumulate handled by over() afterwards; seed straight:
    rgb[:] = np.where(src_a[..., None] > 1e-6, rgb / np.where(src_a > 1e-6, src_a, 1)[..., None], 0)

    # outline + inner molded highlight
    over(rgb, a, ring(x, y, cx, cy, (W - 6) / 2.0 * s, 1.5 * s) * 0 +
         rrect(x, y, cx, cy, (W - 6) * s, (H - 6) * s, 9 * s) -
         rrect(x, y, cx, cy, (W - 9) * s, (H - 9) * s, 8 * s), EDGE_RGB, 0.55)

    # top label strip (blank write-on) with faint ruled lines
    over(rgb, a, rrect(x, y, cx, cy - 28 * s, (W - 26) * s, 18 * s, 3 * s), LABEL_RGB, 0.92)
    for dy in (-32, -24):
        over(rgb, a, rrect(x, y, cx, cy + dy * s, (W - 40) * s, 1.0 * s, 0.5 * s), EDGE_RGB, 0.30)

    # central window (see inside), darker smoke
    over(rgb, a, rrect(x, y, cx, cy + 8 * s, (W - 20) * s, 40 * s, 5 * s), WINDOW_RGB, WINDOW_A)

    # reel seat rings (the white toothed seats the hubs sit in)
    for sx in (-REEL_DX, REEL_DX):
        rcx, rcy = cx + sx * s, cy + REEL_CY * s
        over(rgb, a, ring(x, y, rcx, rcy, (PACK_RMAX + 3) * s, 2.0 * s), SEAT_RGB, 0.85)

    # exposed tape band across the window bottom between the reels
    over(rgb, a, rrect(x, y, cx, cy + (REEL_CY + PACK_RMAX + 1) * s,
                       (REEL_DX * 2) * s, 2.0 * s, 0.5 * s), (60, 60, 66), 0.85)

    # 5 screw posts (4 corners + bottom center)
    screws = [(-(W / 2 - 11), -(H / 2 - 11)), ((W / 2 - 11), -(H / 2 - 11)),
              (-(W / 2 - 11), (H / 2 - 11)), ((W / 2 - 11), (H / 2 - 11)),
              (0, (H / 2 - 9))]
    for sx, sy in screws:
        scx, scy = cx + sx * s, cy + sy * s
        over(rgb, a, disc(x, y, scx, scy, 3.2 * s), SCREW_RGB, 0.8)
        over(rgb, a, disc(x, y, scx, scy, 1.4 * s), EDGE_RGB, 0.9)

    # bottom front-lip detail: head-access cutout + capstan/sprocket holes
    over(rgb, a, rrect(x, y, cx, cy + (H / 2 - 7) * s, 34 * s, 9 * s, 2 * s), WINDOW_RGB, 0.55)
    over(rgb, a, rrect(x, y, cx, cy + (H / 2 - 7) * s, 14 * s, 5 * s, 1 * s), (70, 70, 76), 0.85)  # felt pad
    for sx in (-9, 9):
        over(rgb, a, disc(x, y, cx + sx * s, cy + (H / 2 - 7) * s, 1.6 * s), (40, 40, 46), 0.9)

    return downsample(rgb, a)


def render_cog(rot_deg):
    n = COG_SZ * SS
    x, y = grid(n, n)
    cx = cy = n / 2.0
    s = float(SS)
    rgb = np.zeros((n, n, 3))
    a = np.zeros((n, n))

    # gear ring
    over(rgb, a, ring(x, y, cx, cy, 5.5 * s, 3.0 * s), COG_RGB, 0.95)
    # teeth: short notches cut darker around the ring, advanced by rot_deg
    th = np.degrees(np.arctan2(y - cy, x - cx))
    rr = np.sqrt((x - cx) ** 2 + (y - cy) ** 2)
    for k in range(COG_TEETH):
        ang = rot_deg + k * (360.0 / COG_TEETH)
        d = (th - ang + 180.0) % 360.0 - 180.0
        notch = (np.abs(d) < 14.0) & (rr > 3.5 * s) & (rr < 7.0 * s)
        over(rgb, a, notch.astype(float), (90, 96, 102), 0.9)
    # center hole (spindle) — leave transparent; ring around it
    over(rgb, a, ring(x, y, cx, cy, 3.0 * s, 1.2 * s), EDGE_RGB, 0.8)
    return downsample(rgb, a)


def downsample(rgb, a):
    h = rgb.shape[0] // SS
    w = rgb.shape[1] // SS
    rgb = rgb.reshape(h, SS, w, SS, 3).mean(axis=(1, 3))
    a = a.reshape(h, SS, w, SS).mean(axis=(1, 3))
    rgb = np.clip(rgb, 0, 255).astype(np.uint8)
    a = np.clip(a * 255.0, 0, 255).astype(np.uint8)
    return rgb, a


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


def emit_img(lines, name, rgb, a):
    data = to_alpha_bytes(rgb, a)
    h, w = rgb.shape[:2]
    lines.append("static const uint8_t %s_map[%d] = {" % (name, data.size))
    for i in range(0, data.size, 24):
        lines.append("    " + ",".join("0x%02x" % b for b in data[i:i + 24]) + ",")
    lines.append("};")
    lines.append("static const lv_img_dsc_t %s = {" % name)
    lines.append("    .header.cf = LV_IMG_CF_TRUE_COLOR_ALPHA, .header.always_zero = 0,")
    lines.append("    .header.w = %d, .header.h = %d, .data_size = %du, .data = %s_map };" %
                 (w, h, data.size, name))
    lines.append("")


def composite_preview(shell, cogs, progress, accent, accent_opa, cog_idx=0):
    """Mimic the runtime composite (shell + packs + cogs) for eyeballing."""
    srgb, sa = shell
    base = np.full((H, W, 3), 255.0)        # white screen
    # accent recolor of the shell (only where opaque), then composite over white
    acc = np.array(accent, float)
    tint = srgb * (1 - accent_opa) + acc * accent_opa
    af = (sa / 255.0)[..., None]
    img = tint * af + base * (1 - af)

    cx, cy = W / 2.0, H / 2.0
    rsup = np.sqrt(PACK_RMIN ** 2 + (1 - progress) * (PACK_RMAX ** 2 - PACK_RMIN ** 2))
    rtak = np.sqrt(PACK_RMIN ** 2 + progress * (PACK_RMAX ** 2 - PACK_RMIN ** 2))
    x, y = grid(W, H)
    crgb, ca = cogs[cog_idx]
    ct = crgb * (1 - accent_opa) + acc * accent_opa
    for sx, rp in ((-REEL_DX, rsup), (REEL_DX, rtak)):
        m = disc(x, y, cx + sx, cy + REEL_CY, rp)[..., None]
        img = np.array([54, 50, 58]) * m + img * (1 - m)     # dark wound tape
        oy = int(cy + REEL_CY - COG_SZ / 2)
        ox = int(cx + sx - COG_SZ / 2)
        caf = (ca / 255.0)[..., None]
        img[oy:oy + COG_SZ, ox:ox + COG_SZ] = (
            ct * caf + img[oy:oy + COG_SZ, ox:ox + COG_SZ] * (1 - caf))
    return np.clip(img, 0, 255).astype(np.uint8)


def write_gif(path, shell, cogs, accent, accent_opa):
    """Spin + wind preview: cogs rotate while progress sweeps 0 -> 1."""
    n = 40
    frames = []
    for i in range(n):
        prog = i / (n - 1)
        idx = i % len(cogs)
        arr = composite_preview(shell, cogs, prog, accent, accent_opa, idx)
        frames.append(Image.fromarray(arr, "RGB").resize((W * 3, H * 3), Image.NEAREST))
    frames[0].save(path, save_all=True, append_images=frames[1:], duration=90, loop=0)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--cogframes", type=int, default=12, help="hub-cog rotation frames")
    args = ap.parse_args()
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

    shell = render_shell()
    # a 6-tooth cog repeats every 60 deg; frames span that for a seamless loop
    cogs = [render_cog(60.0 * i / args.cogframes) for i in range(args.cogframes)]

    lines = ["// Auto-generated by tools/gen_cassette_image.py. Do not edit.",
             "// Cassette Now Playing art: static TRUE_COLOR_ALPHA shell + %d cog frames." % args.cogframes,
             "#pragma once", "",
             "#define CASSETTE_W      %d" % W,
             "#define CASSETTE_H      %d" % H,
             "#define CASS_REEL_DX    %d" % REEL_DX,
             "#define CASS_REEL_CY    %d" % REEL_CY,
             "#define CASS_PACK_RMIN  %d" % int(PACK_RMIN),
             "#define CASS_PACK_RMAX  %d" % int(PACK_RMAX),
             "#define CASS_COG_SZ     %d" % COG_SZ,
             "#define CASS_COG_FRAMES %d" % args.cogframes, ""]
    emit_img(lines, "cassette_shell_img", *shell)
    for i, c in enumerate(cogs):
        emit_img(lines, "cassette_cog_%02d" % i, *c)
    lines.append("static const lv_img_dsc_t *cassette_cog_frames[CASS_COG_FRAMES] = {")
    lines.append("    " + ",".join("&cassette_cog_%02d" % i for i in range(args.cogframes)) + " };")
    lines.append("")
    header = os.path.join(root, "cassette_img.h")
    with open(header, "w") as f:
        f.write("\n".join(lines))

    accent, accent_opa = (0x00, 0x94, 0xE1), 0.22
    prev = composite_preview(shell, cogs, 0.35, accent, accent_opa)
    ppath = os.path.join(root, "images", "cassette_preview.png")
    Image.fromarray(prev, "RGB").resize((W * 4, H * 4), Image.NEAREST).save(ppath)
    gpath = os.path.join(root, "images", "cassette_spin.gif")
    write_gif(gpath, shell, cogs, accent, accent_opa)
    print("wrote %s (shell %dx%d + %d cog frames), %s, %s" %
          (header, W, H, args.cogframes, ppath, gpath))


if __name__ == "__main__":
    main()

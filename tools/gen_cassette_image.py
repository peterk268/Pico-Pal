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

# ---- geometry (px, must match the CASS_* #defines emitted below) ----
# Classic full cassette shell: label strip on top, central window with the two
# reels in the middle, bottom head-access detail. (The Snowsky side-reel deck
# was tried and reverted; user preferred this shape with the light palette.)
W, H        = 152, 106       # shell image size (width grown in +2/side steps; height
                             # leaves a small symmetric ~2px gap to both bars)
REEL_DX     = 30             # reel center offset from middle (+/- x)
REEL_CY     = 11             # reel center offset below middle — keeps the reels
                             # centered in the area below the (top) label strip
PACK_RMIN   = 10.0           # wound-tape pack radius when the reel is empty — kept
                             # >= the cog radius so the pack always reads as a clean
                             # ring around the cog (never a blob smaller than it)
PACK_RMAX   = 17.0           # ...when the reel is full
COG_SZ      = 18             # hub-cog frame size (square)
COG_TEETH   = 6              # clutch-gear teeth

# ---- CD-silver palette (light everywhere so dark metadata text stays
#      readable on it; NO dark window/packs, NO blue tint at runtime) ----
# COOL (blue-grey) silver — blue channel clearly above red/green so it reads as
# cool brushed metal, not dead grey. Brightest at the top. Still light enough that
# the dark metadata text overlaid on it remains readable.
SHELL_RGB   = (212, 222, 238)   # body — blue clearly > red (cool); kept above the
SHELL_TOP   = (233, 240, 251)   # 0xD0D0D0 (208) progress-bar track so the bar reads on it
SHEEN_RGB   = (255, 255, 255)   # diagonal specular highlight (premium molded-plastic look)
SHEEN_OPA   = 0.55              # highlight strength
SHADE_OPA   = 0.30              # lower-right shadow strength (molded depth)
SHEEN_ON    = True              # master toggle (comparison script flips this)
EDGE_RGB    = (158, 164, 170)   # outline / molded edge (stays dark for definition)
LABEL_RGB   = (251, 252, 253)   # near-white write-on label, stands out from the shell
WINDOW_RGB  = (200, 205, 210)   # bottom-detail recess — a touch darker than the shell
SEAT_RGB    = (246, 247, 248)   # reel-seat ring (light highlight on the lighter shell)
SCREW_RGB   = (156, 162, 168)
COG_RGB     = (214, 218, 222)   # silver clutch gear
TICK_RGB    = (140, 146, 152)   # exposed tape / detail (medium — still < text)
SHELL_A     = 0.90              # near-opaque silver, like the CD disc
WINDOW_A    = 0.85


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

    # diagonal specular sheen — a soft broad highlight sweeping top-left to
    # bottom-right, clipped to the body. This is the biggest "molded/lit plastic"
    # vs "flat grey rectangle" cue (the CD gets its richness the same way). A
    # second faint dark band along the bottom edge adds molded depth. Both are
    # gentle and confined below the label band so text contrast is untouched.
    if SHEEN_ON:
        # Glossy molded-plastic look. The shell is near-white, so a white
        # highlight alone has no headroom to read — first lay a diagonal TONAL
        # SWEEP (light top-left -> deeper bottom-right) to create a light/dark
        # field, then a crisp bright STREAK + thin GLINT on top of it = the
        # classic "window reflection on glossy plastic" cue.
        diag = (x - cx) / w + (y - cy) / h          # -1..1 along the TL->BR diagonal
        sweep = np.clip(0.5 + 0.5 * diag, 0.0, 1.0)               # 0 (TL) .. 1 (BR)
        over(rgb, a, body * sweep, EDGE_RGB, SHADE_OPA)           # darken toward BR
        over(rgb, a, body * (1.0 - sweep), SHEEN_RGB, SHEEN_OPA * 0.5)  # lift TL
        sheen = np.exp(-((diag + 0.30) ** 2) / (2 * 0.085 ** 2))  # main bright streak
        over(rgb, a, body * sheen, SHEEN_RGB, SHEEN_OPA)
        glint = np.exp(-((diag + 0.55) ** 2) / (2 * 0.040 ** 2))  # thin parallel glint
        over(rgb, a, body * glint, SHEEN_RGB, SHEEN_OPA)

    # outline + inner molded edge
    over(rgb, a, rrect(x, y, cx, cy, (W - 6) * s, (H - 6) * s, 9 * s) -
         rrect(x, y, cx, cy, (W - 9) * s, (H - 9) * s, 8 * s), EDGE_RGB, 0.55)

    # full-width write-on label at the very top — CLIPPED to the shell body so its
    # top corners follow the shell's rounded corners (no corner-cutting). The track
    # title is drawn over it by LVGL -> reads as the sticker.
    body_clip = rrect(x, y, cx, cy, (W - 8) * s, (H - 8) * s, 8 * s)
    lbl = rrect(x, y, cx, cy - 40 * s, (W - 10) * s, 23 * s, 3 * s)  # taller: fits 2 lines
    over(rgb, a, np.minimum(lbl, body_clip), LABEL_RGB, 0.95)
    # two faint grey ruled "write-on" lines across the label (8px apart, under the title)
    for ly in (-39, -31):
        over(rgb, a, rrect(x, y, cx, cy + ly * s, (W - 18) * s, 1.0 * s, 0.5 * s), EDGE_RGB, 0.35)

    # (No central window — removed: it read too dark behind the metadata text.
    # The reels sit directly on the uniform light shell. No bottom notch either.)

    # reel seat rings (the seats the hubs sit in)
    for sx in (-REEL_DX, REEL_DX):
        over(rgb, a, ring(x, y, cx + sx * s, cy + REEL_CY * s, (PACK_RMAX + 3) * s, 2.0 * s),
             SEAT_RGB, 0.85)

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
        over(rgb, a, notch.astype(float), TICK_RGB, 0.9)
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
        img = np.array([168, 173, 179]) * m + img * (1 - m)  # wound tape (= CASS_PACK_HEX)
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

    # CD gray: no accent tint (firmware sets CASS_TINT_OPA = 0).
    accent, accent_opa = (0x00, 0x94, 0xE1), 0.0
    prev = composite_preview(shell, cogs, 0.35, accent, accent_opa)
    ppath = os.path.join(root, "images", "cassette_preview.png")
    Image.fromarray(prev, "RGB").resize((W * 4, H * 4), Image.NEAREST).save(ppath)
    gpath = os.path.join(root, "images", "cassette_spin.gif")
    write_gif(gpath, shell, cogs, accent, accent_opa)
    print("wrote %s (shell %dx%d + %d cog frames), %s, %s" %
          (header, W, H, args.cogframes, ppath, gpath))


if __name__ == "__main__":
    main()

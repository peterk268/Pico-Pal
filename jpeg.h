// jpeg.h — baseline JPEG (.jpg/.jpeg) decode to an RGB565 buffer.
//
// The photo viewer's sibling to sd.h's png_load_rgb565_inflate(): same
// contract (path in, freshly malloc'd RGB565 buffer + size out, caller frees
// with free()), so photo_viewer.h can dispatch on the file extension and
// everything downstream — launcher_wrap_img, the lv_img, the wallpaper
// installer — stays identical.
//
// The one thing PNGs here never needed is SCALING. A screenshot is 160x144 and
// decodes 1:1, but a .jpg dropped on the card comes off a phone: 12 megapixels
// is 24MB of RGB565, which no heap on this board can hold and no 160x144 panel
// can show. So this decoder never materialises the full image:
//
//   1. TJpgDec (ext/tjpgd, JD_FORMAT=1 -> RGB565 straight out) streams the file
//      MCU block by MCU block through a ~8KB work pool, calling jpg_out() with
//      one small rectangle at a time.
//   2. Its built-in 1/1, 1/2, 1/4, 1/8 descaler is set to the coarsest step
//      that still lands ABOVE the target size (jpg_pick_scale), which is also
//      what makes a big file fast: at 1/8 the IDCT is skipped entirely.
//   3. jpg_out() then point-samples each rectangle straight into the final
//      screen-sized buffer, so peak RAM is one 160x144 image (46KB) + the pool
//      no matter how large the source is.
//
// EXIF orientation (tag 0x0112) is honoured, otherwise every portrait phone
// photo would show up on its side. The rotation runs once, after the decode,
// through a second buffer of the same (already small) size.
//
// Progressive JPEGs are NOT supported — TJpgDec is baseline-only (SOF0). They
// fail cleanly (JDR_FMT3) and the viewer shows its decode-failed state.
//
// Include order: AFTER gpio.h/global.h (GPIO_SW_OUT + low_power_shutdown: a
// long decode aborts on a power-switch flip like the card scan does) and
// sdcard.h (FatFs), BEFORE sd.h (which uses it for .jpg wallpapers).
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#include "hardware/watchdog.h"
#include "tjpgd.h"

// TJpgDec work pool. R0.03 needs ~3.1KB for a 4:2:0 image (input buffer +
// quant/huffman tables + MCU and output work buffers), and JD_FASTDECODE=2 adds
// its huffman LUTs on top: 2KB per AC table + 1KB per DC table -- 6KB for the
// usual 2+2, 12KB for the 4+4 a baseline file may carry. 16KB covers the worst
// case. Heap, never stack — the core stacks are 8KB [[feedback_big_buffers_heap]].
#define JPG_POOL_BYTES 16384

// Sources bigger than this are refused outright rather than ground through a
// multi-second decode. 8000x8000 covers any phone/camera JPEG (64MP).
#define JPG_MAX_SRC_DIM 8000

// ---------------------------------------------------------------
// ".jpg" / ".jpeg" tail test, case-insensitive. Kept here (not sd.h's
// str_endswith_ci) so this header stays includable before sd.h.
// ---------------------------------------------------------------
static bool jpg_is_jpeg_name(const char *name) {
    if (!name) return false;
    size_t n = strlen(name);
    for (int i = 0; i < 2; i++) {
        const char *ext = i ? ".jpeg" : ".jpg";
        size_t e = i ? 5 : 4;
        if (n <= e) continue;
        const char *p = name + n - e;
        size_t k = 0;
        for (; k < e; k++) {
            char a = p[k], b = ext[k];
            if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
            if (a != b) break;
        }
        if (k == e) return true;
    }
    return false;
}

// Optional "should I stop?" hook, polled between MCU rows and stream refills.
// A megapixel JPEG is seconds of blocking decode, so the app that owns the
// screen (the photo viewer) points this at its own button poll and gets to
// abandon a picture the user has already navigated away from. NULL = no hook,
// which is what the launcher's wallpaper decode runs with.
static bool (*g_jpg_cancel_cb)(void) = NULL;

// Per-decode state handed to TJpgDec as its "device" pointer.
typedef struct {
    FIL      *fp;
    uint16_t *dst;      // destination buffer, already in UPRIGHT orientation
    int       dw, dh;   // sampling grid, in the FILE's orientation
    int       ow;       // dst row stride (= dh for the transposing orientations)
    int       sw, sh;   // size of the descaled image TJpgDec is emitting
    int       orient;   // EXIF orientation applied as pixels are stored
    bool      aborted;  // power-switch flip / low battery mid-decode
} jpg_ctx_t;

// ---------------------------------------------------------------
// TJpgDec input: read (buf != NULL) or skip (buf == NULL) from the open file.
// ---------------------------------------------------------------
static size_t jpg_in(JDEC *jd, uint8_t *buf, size_t nbyte) {
    jpg_ctx_t *c = (jpg_ctx_t *)jd->device;
    watchdog_update();
    // Returning 0 here reads as a short stream, which unwinds jd_prepare/
    // jd_decomp with an error -- the same clean exit as a truncated file.
    if (g_jpg_cancel_cb && g_jpg_cancel_cb()) { c->aborted = true; return 0; }
    if (buf) {
        UINT br = 0;
        if (f_read(c->fp, buf, (UINT)nbyte, &br) != FR_OK) return 0;
        return (size_t)br;
    }
    if (f_lseek(c->fp, f_tell(c->fp) + (FSIZE_t)nbyte) != FR_OK) return 0;
    return nbyte;
}

// ---------------------------------------------------------------
// TJpgDec output: point-sample one decoded rectangle into the destination.
//
// Rather than walking the rectangle's own pixels and rounding them onto the
// destination (which writes some pixels twice and leaves others untouched),
// this walks the DESTINATION pixels that map back inside this rectangle:
// dest column dx samples source column (dx * sw) / dw, so the dx range for a
// rectangle [left..right] is ceil(left*dw/sw) .. floor(((right+1)*dw - 1)/sw).
// Every destination pixel is then written exactly once across the whole image.
//
// (dx, dy) is a position in the FILE's orientation; the EXIF rotation is
// applied to the STORE address, so an upright picture comes out of a single
// pass with no second buffer to hold a rotated copy of it.
// ---------------------------------------------------------------
static int jpg_out(JDEC *jd, void *bitmap, JRECT *rect) {
    jpg_ctx_t *c = (jpg_ctx_t *)jd->device;
    watchdog_update();

    // A megapixel decode is long enough that the power switch can move during
    // it; returning 0 unwinds jd_decomp() with JDR_INTR so the caller can tear
    // the card down instead of finishing a picture nobody will see. The same
    // exit serves the cancel hook -- a user who has pressed on to the next
    // picture is not waiting for this one.
    if (!gpio_read(GPIO_SW_OUT) || low_power_shutdown) { c->aborted = true; return 0; }
    if (g_jpg_cancel_cb && g_jpg_cancel_cb()) { c->aborted = true; return 0; }

    const uint16_t *src = (const uint16_t *)bitmap;
    const int rw = (int)rect->right - (int)rect->left + 1;

    int dy0 = ((int)rect->top * c->dh + c->sh - 1) / c->sh;
    int dy1 = (((int)rect->bottom + 1) * c->dh - 1) / c->sh;
    int dx0 = ((int)rect->left * c->dw + c->sw - 1) / c->sw;
    int dx1 = (((int)rect->right + 1) * c->dw - 1) / c->sw;
    if (dy0 < 0) dy0 = 0;
    if (dx0 < 0) dx0 = 0;
    if (dy1 >= c->dh) dy1 = c->dh - 1;
    if (dx1 >= c->dw) dx1 = c->dw - 1;

    for (int dy = dy0; dy <= dy1; dy++) {
        int sy = (dy * c->sh) / c->dh - (int)rect->top;
        const uint16_t *srow = src + (size_t)sy * rw;
        if (c->orient == 1) {                       // upright: plain row copy
            uint16_t *drow = c->dst + (size_t)dy * c->ow;
            for (int dx = dx0; dx <= dx1; dx++) {
                int sx = (dx * c->sw) / c->dw - (int)rect->left;
                drow[dx] = srow[sx];
            }
            continue;
        }
        for (int dx = dx0; dx <= dx1; dx++) {
            int sx = (dx * c->sw) / c->dw - (int)rect->left;
            int fx, fy;
            switch (c->orient) {
                case 2: fx = c->dw - 1 - dx; fy = dy;              break;  // mirror H
                case 3: fx = c->dw - 1 - dx; fy = c->dh - 1 - dy;  break;  // 180
                case 4: fx = dx;             fy = c->dh - 1 - dy;  break;  // mirror V
                case 5: fx = dy;             fy = dx;              break;  // transpose
                case 6: fx = c->dh - 1 - dy; fy = dx;              break;  // 90 CW
                case 7: fx = c->dh - 1 - dy; fy = c->dw - 1 - dx;  break;  // anti-transpose
                default:fx = dy;             fy = c->dw - 1 - dx;  break;  // 8: 270 CW
            }
            c->dst[(size_t)fy * c->ow + fx] = srow[sx];
        }
    }
    return 1;
}

// ---------------------------------------------------------------
// EXIF orientation (IFD0 tag 0x0112), 1..8; 1 (or "no EXIF") means upright.
//
// Only the APP1 segment right after SOI is looked at, and only its first
// JPG_EXIF_SCAN bytes — that is where every camera puts IFD0. Anything odd
// (no EXIF, a thumbnail-first layout, a far-away IFD) just falls back to 1,
// which is exactly how the picture would have been shown anyway.
// ---------------------------------------------------------------
#define JPG_EXIF_SCAN 4096

static inline uint16_t jpg_u16(const uint8_t *p, bool be) {
    return be ? (uint16_t)((p[0] << 8) | p[1]) : (uint16_t)((p[1] << 8) | p[0]);
}
static inline uint32_t jpg_u32(const uint8_t *p, bool be) {
    return be ? ((uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3])
              : ((uint32_t)p[3] << 24 | (uint32_t)p[2] << 16 | (uint32_t)p[1] << 8 | p[0]);
}

static int jpg_read_orientation(FIL *fp) {
    int orient = 1;
    uint8_t hdr[4];
    UINT br = 0;

    if (f_lseek(fp, 0) != FR_OK) return 1;
    if (f_read(fp, hdr, 2, &br) != FR_OK || br != 2) return 1;
    if (hdr[0] != 0xFF || hdr[1] != 0xD8) return 1;      // not a SOI

    uint8_t *seg = (uint8_t *)malloc(JPG_EXIF_SCAN);
    if (!seg) return 1;

    for (int guard = 0; guard < 16; guard++) {           // a few markers, no more
        if (f_read(fp, hdr, 4, &br) != FR_OK || br != 4) break;
        if (hdr[0] != 0xFF) break;
        uint8_t  m   = hdr[1];
        uint32_t len = (uint32_t)((hdr[2] << 8) | hdr[3]);
        if (len < 2) break;
        if (m == 0xD8 || m == 0xD9 || m == 0xDA) break;   // SOI/EOI/scan: past the metadata

        if (m == 0xE1) {                                  // APP1 — the EXIF carrier
            uint32_t want = len - 2;
            if (want > JPG_EXIF_SCAN) want = JPG_EXIF_SCAN;
            if (f_read(fp, seg, want, &br) != FR_OK || br != want) break;

            // 6 ("Exif\0\0") + 8 (TIFF header) is the least that can carry an
            // IFD offset; anything shorter is not worth looking at.
            if (want >= 14 && memcmp(seg, "Exif\0\0", 6) == 0) {
                const uint8_t *tiff = seg + 6;            // TIFF header base
                uint32_t avail = want - 6;
                bool be = (tiff[0] == 'M' && tiff[1] == 'M');
                bool le = (tiff[0] == 'I' && tiff[1] == 'I');
                if ((be || le) && jpg_u16(tiff + 2, be) == 42) {
                    // The IFD offset comes out of the file, so bound it against
                    // what was actually read -- written as a subtraction so a
                    // bogus 0xFFFFFFFF cannot wrap past the check.
                    uint32_t ifd = jpg_u32(tiff + 4, be);
                    if (ifd < avail && avail - ifd >= 2) {
                        uint32_t n = jpg_u16(tiff + ifd, be);
                        for (uint32_t i = 0; i < n; i++) {
                            uint32_t e = ifd + 2 + i * 12;
                            if (e + 12 > avail) break;
                            if (jpg_u16(tiff + e, be) == 0x0112) {
                                int v = (int)jpg_u16(tiff + e + 8, be);   // SHORT, inline
                                if (v >= 1 && v <= 8) orient = v;
                                break;
                            }
                        }
                    }
                }
            }
            break;   // EXIF is the first APP1; nothing further to look for
        }
        if (f_lseek(fp, f_tell(fp) + (FSIZE_t)(len - 2)) != FR_OK) break;
    }

    free(seg);
    return orient;
}

// True for the four EXIF orientations that swap width and height.
static inline bool jpg_orient_swaps(int o) { return o >= 5 && o <= 8; }

// Coarsest TJpgDec descale (0..3 = 1/1..1/8) whose output is still at least as
// big as the target in both axes, so the point-sampler above only ever
// downsamples and the decode does the least work it can.
static uint8_t jpg_pick_scale(int w, int h, int tw, int th) {
    uint8_t s = 0;
    while (s < 3 && (w >> (s + 1)) >= tw && (h >> (s + 1)) >= th) s++;
    return s;
}

// ---------------------------------------------------------------
// Decode `path` into a freshly malloc'd RGB565 buffer, scaled to fit inside
// max_w x max_h (aspect preserved, never upscaled) and rotated upright per
// EXIF. *out_src_w/h (optional) report the file's own pixel size, which is what
// the Info panel should show — *out_w/h is the size that ended up on screen.
// Caller frees *out_pixels with free().
// ---------------------------------------------------------------
static bool jpg_load_rgb565_fit(const char *path, int max_w, int max_h,
                                uint16_t **out_pixels, int *out_w, int *out_h,
                                int *out_src_w, int *out_src_h) {
    if (!out_pixels || !out_w || !out_h) return false;
    *out_pixels = NULL; *out_w = *out_h = 0;
    if (out_src_w) *out_src_w = 0;
    if (out_src_h) *out_src_h = 0;

    // FIL is ~500B and JDEC ~200B — both off the stack.
    FIL     *fp   = (FIL *)malloc(sizeof(FIL));
    JDEC    *jd   = (JDEC *)malloc(sizeof(JDEC));
    uint8_t *pool = (uint8_t *)malloc(JPG_POOL_BYTES);
    uint16_t *dst = NULL;
    bool ok = false;
    if (!fp || !jd || !pool) {
        printf("E jpg OOM: pool/JDEC\n");
        goto done_nofile;
    }
    if (f_open(fp, path, FA_READ) != FR_OK) goto done_nofile;

    int orient = jpg_read_orientation(fp);
    if (f_lseek(fp, 0) != FR_OK) goto done;

    jpg_ctx_t ctx = { .fp = fp, .dst = NULL, .dw = 0, .dh = 0, .ow = 0,
                      .sw = 0, .sh = 0, .orient = 1, .aborted = false };

    JRESULT jr = jd_prepare(jd, jpg_in, pool, JPG_POOL_BYTES, &ctx);
    if (jr != JDR_OK) {
        // JDR_FMT3 here is almost always a progressive JPEG.
        printf("E jpg prepare failed (%d)%s\n", (int)jr,
               jr == JDR_FMT3 ? " -- progressive/unsupported JPEG" : "");
        goto done;
    }

    int w = (int)jd->width, h = (int)jd->height;
    if (w <= 0 || h <= 0 || w > JPG_MAX_SRC_DIM || h > JPG_MAX_SRC_DIM) {
        printf("E jpg size out of range: %dx%d\n", w, h);
        goto done;
    }
    if (out_src_w) *out_src_w = w;
    if (out_src_h) *out_src_h = h;

    // Upright (post-rotation) size, fitted into the caller's box.
    int uw = jpg_orient_swaps(orient) ? h : w;
    int uh = jpg_orient_swaps(orient) ? w : h;
    int fw = uw, fh = uh;
    if (fw > max_w) { fh = (int)(((int64_t)fh * max_w + fw / 2) / fw); fw = max_w; }
    if (fh > max_h) { fw = (int)(((int64_t)fw * max_h + fh / 2) / fh); fh = max_h; }
    if (fw < 1) fw = 1;
    if (fh < 1) fh = 1;

    // ...expressed back in the file's own orientation, which is what the
    // decoder actually fills.
    int dw = jpg_orient_swaps(orient) ? fh : fw;
    int dh = jpg_orient_swaps(orient) ? fw : fh;

    uint8_t scale = jpg_pick_scale(w, h, dw, dh);
    ctx.sw = w >> scale;
    ctx.sh = h >> scale;
    if (ctx.sw < dw) dw = ctx.sw;            // tiny source: never upsample
    if (ctx.sh < dh) dh = ctx.sh;
    if (dw < 1 || dh < 1) goto done;

    // The buffer is the UPRIGHT picture: for the four transposing orientations
    // that is the sampling grid turned on its side. jpg_out() writes straight
    // into it, so nothing here ever holds two copies of a picture.
    int ow = jpg_orient_swaps(orient) ? dh : dw;
    int oh = jpg_orient_swaps(orient) ? dw : dh;

    // Plain malloc: SRAM-first, spilling into the big PSRAM pool for an
    // over-sized target such as the photo viewer's zoom source.
    dst = (uint16_t *)malloc((size_t)ow * oh * sizeof(uint16_t));
    if (!dst) {
        printf("E jpg OOM: %dx%d dest (%lu B)\n", ow, oh,
               (unsigned long)((size_t)ow * oh * sizeof(uint16_t)));
        goto done;
    }
    memset(dst, 0, (size_t)ow * oh * sizeof(uint16_t));   // edges the sampler misses
    ctx.dst = dst; ctx.dw = dw; ctx.dh = dh; ctx.ow = ow; ctx.orient = orient;

    uint32_t t0 = to_ms_since_boot(get_absolute_time());
    jr = jd_decomp(jd, jpg_out, scale);
    if (jr != JDR_OK) {
        printf("E jpg decomp failed (%d)%s\n", (int)jr, ctx.aborted ? " -- aborted" : "");
        goto done;
    }
    printf("[jpg] %s: %dx%d -> 1/%d -> %dx%d, orient=%d, %lums\n",
           path, w, h, 1 << scale, ow, oh, orient,
           (unsigned long)(to_ms_since_boot(get_absolute_time()) - t0));

    *out_pixels = dst;
    *out_w = ow;
    *out_h = oh;
    dst = NULL;          // ownership passed to the caller
    ok = true;

done:
    f_close(fp);
done_nofile:
    free(dst);           // NULL unless the decode failed after allocating it
    free(pool); free(jd); free(fp);
    return ok;
}

// Screen-sized convenience wrapper: the same signature as sd.h's
// png_load_rgb565_inflate(), so callers can dispatch on the extension alone.
static bool jpg_load_rgb565(const char *path,
                            uint16_t **out_pixels, int *out_w, int *out_h) {
    // The home screen's wallpaper decode is the only user: its panel.
    return jpg_load_rgb565_fit(path, HOME_PIC_W, HOME_PIC_H,
                               out_pixels, out_w, out_h, NULL, NULL);
}

#if JPG_BENCH
#include "hardware/clocks.h"

// ---------------------------------------------------------------
// Decode benchmark: "could MJPEG video keep up?"
//
// The [jpg] time printed by jpg_load_rgb565_fit() is not a video number: it
// includes 2KB f_read refills and the point-sampler, and a small source gets
// descaled. A video player would pull a whole frame off the card in one read
// and decode it 1:1 into a frame buffer, so this does exactly that:
//
//   1. the file is read into RAM with ONE f_read (timed separately: SD cost),
//   2. it is decoded JPG_BENCH_RUNS times from memory at scale 1/1, first
//      discarding the output (pure decoder cost), then storing every rect into
//      a full-size RGB565 frame (decoder + the frame-buffer writes).
//
// prepare (header + tables parse) is counted per frame because every MJPEG
// frame carries its own headers. Runs on whichever core calls it -- from the
// photo viewer that is core0 with core1 scanning out, i.e. the real split.
// ---------------------------------------------------------------
#define JPG_BENCH_RUNS      10
#define JPG_BENCH_MAX_FILE  (256 * 1024)   // a video frame, not a phone photo
#define JPG_BENCH_MAX_DIM   640

typedef struct {
    const uint8_t *buf;
    size_t         len, pos;
    uint16_t      *dst;      // NULL = discard the decoded rects
    int            stride;
} jpg_bench_ctx_t;

static size_t jpg_bench_in(JDEC *jd, uint8_t *buf, size_t nbyte) {
    jpg_bench_ctx_t *c = (jpg_bench_ctx_t *)jd->device;
    size_t left = c->len - c->pos;
    if (nbyte > left) nbyte = left;
    if (buf) memcpy(buf, c->buf + c->pos, nbyte);
    c->pos += nbyte;
    return nbyte;
}

static int jpg_bench_out(JDEC *jd, void *bitmap, JRECT *rect) {
    jpg_bench_ctx_t *c = (jpg_bench_ctx_t *)jd->device;
    if (!c->dst) return 1;
    const uint16_t *src = (const uint16_t *)bitmap;
    const int rw = (int)rect->right - (int)rect->left + 1;
    for (int y = rect->top; y <= (int)rect->bottom; y++, src += rw)
        memcpy(c->dst + (size_t)y * c->stride + rect->left, src, (size_t)rw * 2);
    return 1;
}

// Which memory a buffer landed in -- a PSRAM frame buffer is a different number.
static const char *jpg_bench_where(const void *p) {
    uintptr_t a = (uintptr_t)p;
    if (a >= 0x20000000u && a < 0x20082000u) return "SRAM";
    if (a >= 0x11000000u && a < 0x12000000u) return "PSRAM";
    return "?";
}

typedef struct { uint32_t prep_sum, dec_sum, dec_min, dec_max; } jpg_bench_stat_t;

// JPG_BENCH_RUNS prepare+decomp passes over the in-RAM file. False on a decode
// error or a power-switch flip between runs.
static bool jpg_bench_pass(JDEC *jd, uint8_t *pool, jpg_bench_ctx_t *ctx,
                           jpg_bench_stat_t *st) {
    *st = (jpg_bench_stat_t){ 0, 0, UINT32_MAX, 0 };
    for (int i = 0; i < JPG_BENCH_RUNS; i++) {
        if (!gpio_read(GPIO_SW_OUT) || low_power_shutdown) return false;
        watchdog_update();
        ctx->pos = 0;
        uint64_t t0 = time_us_64();
        if (jd_prepare(jd, jpg_bench_in, pool, JPG_POOL_BYTES, ctx) != JDR_OK) return false;
        uint64_t t1 = time_us_64();
        if (jd_decomp(jd, jpg_bench_out, 0) != JDR_OK) return false;
        uint32_t prep = (uint32_t)(t1 - t0), dec = (uint32_t)(time_us_64() - t1);
        st->prep_sum += prep;
        st->dec_sum  += dec;
        if (dec < st->dec_min) st->dec_min = dec;
        if (dec > st->dec_max) st->dec_max = dec;
    }
    return true;
}

static void jpg_bench_print(const char *label, const jpg_bench_stat_t *st) {
    uint32_t prep  = st->prep_sum / JPG_BENCH_RUNS;
    uint32_t dec   = st->dec_sum / JPG_BENCH_RUNS;
    uint32_t frame = prep + dec;
    uint32_t fps10 = frame ? 10000000u / frame : 0;
    printf("[jpgbench] %s: prepare %luus + decomp avg %lu / min %lu / max %luus"
           " = %lu.%02lums/frame -> %lu.%lu fps (%lu%% of a 24fps frame, %lu%% of 30fps)\n",
           label, (unsigned long)prep, (unsigned long)dec,
           (unsigned long)st->dec_min, (unsigned long)st->dec_max,
           (unsigned long)(frame / 1000), (unsigned long)(frame % 1000 / 10),
           (unsigned long)(fps10 / 10), (unsigned long)(fps10 % 10),
           (unsigned long)(frame * 24u / 10000u), (unsigned long)(frame * 30u / 10000u));
}

// Bench `path`; writes a one-line result ("18.4ms = 54.3 fps", or why it could
// not run) into `summary` for the caller to put on screen.
static bool jpg_bench_file(const char *path, char *summary, size_t summary_sz) {
    FIL      *fp   = (FIL *)malloc(sizeof(FIL));
    JDEC     *jd   = (JDEC *)malloc(sizeof(JDEC));
    uint8_t  *pool = (uint8_t *)malloc(JPG_POOL_BYTES);
    uint8_t  *buf  = NULL;
    uint16_t *dst  = NULL;
    bool ok = false;
    snprintf(summary, summary_sz, "Bench failed");
    if (!fp || !jd || !pool) goto done_nofile;
    if (f_open(fp, path, FA_READ) != FR_OK) goto done_nofile;

    UINT len = (UINT)f_size(fp);
    if (len == 0 || len > JPG_BENCH_MAX_FILE) {
        printf("[jpgbench] %s: %lu B -- over the %u B video-frame cap\n",
               path, (unsigned long)len, (unsigned)JPG_BENCH_MAX_FILE);
        snprintf(summary, summary_sz, "File too big");
        goto done;
    }
    buf = (uint8_t *)malloc(len);
    if (!buf) goto done;

    UINT br = 0;
    uint64_t t0 = time_us_64();
    FRESULT fr = f_read(fp, buf, len, &br);
    uint32_t read_us = (uint32_t)(time_us_64() - t0);
    if (fr != FR_OK || br != len) goto done;

    jpg_bench_ctx_t ctx = { .buf = buf, .len = len, .pos = 0, .dst = NULL, .stride = 0 };
    if (jd_prepare(jd, jpg_bench_in, pool, JPG_POOL_BYTES, &ctx) != JDR_OK) {
        snprintf(summary, summary_sz, "Not baseline JPEG");
        goto done;
    }
    int w = (int)jd->width, h = (int)jd->height;
    if (w > JPG_BENCH_MAX_DIM || h > JPG_BENCH_MAX_DIM) {
        printf("[jpgbench] %s: %dx%d -- bench wants <= %dpx (a video frame)\n",
               path, w, h, JPG_BENCH_MAX_DIM);
        snprintf(summary, summary_sz, "Max %dpx", JPG_BENCH_MAX_DIM);
        goto done;
    }
    const char *sub = jd->ncomp == 1 ? "gray"
                    : (jd->msx == 2 && jd->msy == 2) ? "4:2:0"
                    : (jd->msx == 2) ? "4:2:2" : "4:4:4";

    printf("[jpgbench] %s: %dx%d %s, %lu B/frame (= %lu KB/s at 24fps, %lu KB/s at 30fps)"
           " clk_sys %lu MHz\n",
           path, w, h, sub, (unsigned long)len,
           (unsigned long)(len * 24u / 1024u), (unsigned long)(len * 30u / 1024u),
           (unsigned long)(clock_get_hz(clk_sys) / 1000000u));
    printf("[jpgbench] SD: one f_read %luus (%lu KB/s) into %s\n",
           (unsigned long)read_us,
           (unsigned long)(read_us ? (uint64_t)len * 1000000u / 1024u / read_us : 0),
           jpg_bench_where(buf));

    jpg_bench_stat_t st;
    if (!jpg_bench_pass(jd, pool, &ctx, &st)) goto done;
    jpg_bench_print("decode only ", &st);

    // The video case: every rect lands in a full-size frame. Plain malloc, so a
    // big frame may spill to PSRAM -- the line says where it went.
    dst = (uint16_t *)malloc((size_t)w * h * sizeof(uint16_t));
    if (dst) {
        ctx.dst = dst; ctx.stride = w;
        if (!jpg_bench_pass(jd, pool, &ctx, &st)) goto done;
        char label[32];
        snprintf(label, sizeof label, "decode+store (%s)", jpg_bench_where(dst));
        jpg_bench_print(label, &st);
    } else {
        printf("[jpgbench] decode+store: skipped, no heap for a %dx%d frame\n", w, h);
    }

    uint32_t frame = (st.prep_sum + st.dec_sum) / JPG_BENCH_RUNS;
    uint32_t fps10 = frame ? 10000000u / frame : 0;
    snprintf(summary, summary_sz, "%lu.%lums = %lu.%lu fps",
             (unsigned long)(frame / 1000), (unsigned long)(frame % 1000 / 100),
             (unsigned long)(fps10 / 10), (unsigned long)(fps10 % 10));
    ok = true;

done:
    f_close(fp);
done_nofile:
    free(dst); free(buf);
    free(pool); free(jd); free(fp);
    return ok;
}
#endif // JPG_BENCH

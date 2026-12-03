/* The GBA picture scaled 4:3 for the Pico Pal's 320-wide panel: 240x160 ->
 * 320x213 RGB565, one output line at a time. The device's scanout
 * (gba_bench.h) and the host checks (tools/gba_host/scale) build this same
 * file. In-house code (GPLv3).
 *
 * Nearest neighbour (a b c -> a a b c, and every 3rd line twice) is sharp but
 * shimmers in motion: a 1-pixel feature is 2 output pixels wide on one phase
 * of the pattern and 1 on the other two, so while the picture scrolls its
 * width and brightness pulse 2:1:1 (the crawl over fast scrolling).
 *
 * The area scale gives each output pixel the source pixels it covers, by area:
 *     a b c -> a, (a + 2b)/3, (2b + c)/3, c      (the same down the lines)
 * Every source pixel lands on 4/3 of an output pixel whatever its phase, so
 * nothing pulses. The price is a slight softness: half the columns (and, in
 * GBA_SCALE_AREA, half the lines) are blends of two neighbours.
 * Weights in 32nds, 11 and 21: 1/3 and 2/3 within 1%, and a flat colour comes
 * out exact (11 + 21 = 32).
 *
 * The frame is RGB565 by the time it's scaled: the device converts each row
 * once, right after the PPU draws it (gba_scale_row_to565), instead of the
 * scanout converting it every time it reads it (~2.7 times a frame). The
 * blends work on two pixels a word: one mask takes every other colour field,
 * which leaves 5 spare bits above each for the products, and a second mask
 * (after a 5-bit shift) takes the rest.
 */
#ifndef GBA_SCALE_H_INCLUDED
#define GBA_SCALE_H_INCLUDED

#include "gba.h"

#define GBA_SCALE_OUT_W 320
#define GBA_SCALE_OUT_H 213             /* 160 * 4/3, rounded down */

enum {
	GBA_SCALE_NEAREST,                  /* a a b c both ways: sharp, shimmers */
	GBA_SCALE_AREA_X,                   /* area across, nearest down */
	GBA_SCALE_AREA,                     /* area both ways */
	GBA_SCALE_MODES
};

#define GBA_SCALE_INLINE static inline __attribute__((always_inline))
/* A constant GCC can't see through, so it stays in a register. Otherwise GCC
 * turns each multiply by 11 or 21 into 2-3 shift-adds and splits the masks
 * into runs of BICs (~95 instructions per 6 pixels instead of ~40); MUL and
 * MLA are single-cycle on the M33. */
#define GBA_SCALE_REG(x) __asm__("" : "+r"(x))

/* Halfword packing, one PKHBT / PKHTB each on the M33 (GCC doesn't emit them
 * from the C, and spends two instructions instead):
 *   lo_lo(a, b) = a's low half, b's low half above it
 *   hi_hi(a, b) = a's high half, b's high half above it */
#if defined(__ARM_FEATURE_DSP) && __ARM_FEATURE_DSP
GBA_SCALE_INLINE uint32_t gba_scale_lo_lo(uint32_t a, uint32_t b) {
	uint32_t r;
	__asm__("pkhbt %0, %1, %2, lsl #16" : "=r"(r) : "r"(a), "r"(b));
	return r;
}
GBA_SCALE_INLINE uint32_t gba_scale_hi_hi(uint32_t a, uint32_t b) {
	uint32_t r;
	__asm__("pkhtb %0, %1, %2, asr #16" : "=r"(r) : "r"(b), "r"(a));
	return r;
}
#else
GBA_SCALE_INLINE uint32_t gba_scale_lo_lo(uint32_t a, uint32_t b) { return (a & 0xFFFFu) | (b << 16); }
GBA_SCALE_INLINE uint32_t gba_scale_hi_hi(uint32_t a, uint32_t b) { return (a >> 16) | (b & 0xFFFF0000u); }
#endif

/* a BGR555 pair (two pixels a word, bit 15 of each clear) -> an RGB565 pair;
 * g7c0 = 0x07C007C0 */
GBA_SCALE_INLINE uint32_t gba_scale_565x2(uint32_t w, uint32_t g7c0) {
	return ((w & 0x001F001Fu) << 11) | ((w << 1) & g7c0) | ((w & 0x7C007C00u) >> 10);
}

/* (11 u + 21 v) / 32 per colour field, both halves of an RGB565 pair.
 * m1 = 0x07E0F81F takes B0 R0 G1; m2 = 0x07C0F83F, after >> 5, G0 B1 R1. */
GBA_SCALE_INLINE uint32_t gba_scale_mix(uint32_t u, uint32_t v, uint32_t m1, uint32_t m2, uint32_t k11,
                                        uint32_t k21) {
	const uint32_t e = (((u & m1) * k11 + (v & m1) * k21) >> 5) & m1;
	const uint32_t o = ((((u >> 5) & m2) * k11 + ((v >> 5) & m2) * k21) >> 5) & m2;
	return e | (o << 5);
}

/* One frame row (GBA_W pixels, GBA_W / 2 words) BGR555 -> RGB565 in place. */
static void __attribute__((noinline)) GBA_HOT(gba_scale_row_to565)(uint32_t *r) {
	uint32_t g7c0 = 0x07C007C0u;
	GBA_SCALE_REG(g7c0);
	for (uint32_t *end = r + GBA_W / 2; r < end; r += 2) {
		r[0] = gba_scale_565x2(r[0], g7c0);
		r[1] = gba_scale_565x2(r[1], g7c0);
	}
}

/* The shell's wash-out and night warmth (gpu.h washed_desaturate_level, which
 * GB and GG bake into their palettes) for a picture with no palette to bake
 * into: per pixel, in the conversion, only while one of them is on.
 *   tint = kg | wq << 8 (gba_scale_tint_word):
 *   c' = (c (256 - 3 kg) + (r + g + b) kg) / 256    kg = 256 L / 765, so L = 255
 *        is grey and a grey stays itself, as gpu.h's (c (255 - L) + grey L) / 255
 *   red + wq, blue - wq, clamped                   wq = (warmth / 4) / 8 of a
 *        5-bit step, as gpu.h adds warmth / 4 to the 8-bit channel
 * in 5-bit channels with 8 fraction bits. Green comes out as the plain
 * conversion's does (g5 << 1), so tint 0 here == gba_scale_row_to565. */
GBA_SCALE_INLINE uint32_t gba_scale_tint_word(uint32_t wash_level, uint32_t warmth) {
	return (wash_level * 256u + 382u) / 765u | ((warmth >> 2) * 32u) << 8;
}

GBA_SCALE_INLINE int32_t gba_scale_sat5(int32_t v) {
#if defined(__ARM_FEATURE_SAT) && __ARM_FEATURE_SAT
	return (int32_t) __builtin_arm_usat(v, 5);
#else
	return v < 0 ? 0 : v > 31 ? 31 : v;
#endif
}

GBA_SCALE_INLINE uint32_t gba_scale_tint1(uint32_t c, uint32_t ka, uint32_t kg, int32_t wq) {
	const uint32_t r = c & 31u, g = (c >> 5) & 31u, b = (c >> 10) & 31u;
	const uint32_t s = (r + g + b) * kg;
	const int32_t rr = (int32_t) (r * ka + s) + wq, bb = (int32_t) (b * ka + s) - wq;
	return (uint32_t) gba_scale_sat5(rr >> 8) << 11 | ((g * ka + s) >> 7) << 5 | (uint32_t) gba_scale_sat5(bb >> 8);
}

/* Saturating halfword add / subtract (UQADD16 / UQSUB16 on the M33) */
GBA_SCALE_INLINE uint32_t gba_scale_uqadd16(uint32_t a, uint32_t b) {
#if defined(__ARM_FEATURE_SIMD32) && __ARM_FEATURE_SIMD32
	return __builtin_arm_uqadd16(a, b);
#else
	const uint32_t lo = (a & 0xFFFFu) + (b & 0xFFFFu), hi = (a >> 16) + (b >> 16);
	return (lo > 0xFFFFu ? 0xFFFFu : lo) | (hi > 0xFFFFu ? 0xFFFFu : hi) << 16;
#endif
}
GBA_SCALE_INLINE uint32_t gba_scale_uqsub16(uint32_t a, uint32_t b) {
#if defined(__ARM_FEATURE_SIMD32) && __ARM_FEATURE_SIMD32
	return __builtin_arm_uqsub16(a, b);
#else
	const uint32_t al = a & 0xFFFFu, bl = b & 0xFFFFu, ah = a >> 16, bh = b >> 16;
	return (al > bl ? al - bl : 0) | (ah > bh ? ah - bh : 0) << 16;
#endif
}

/* gba_scale_row_to565 with the tint above (tint != 0). Warmth alone (kg 0,
 * the usual night) takes two pixels a word: red + wq / 256 rounded down, blue
 * - wq / 256 rounded up, as the per-pixel sums give (~3x cheaper). */
static void __attribute__((noinline)) GBA_HOT(gba_scale_row_to565_tint)(uint32_t *r, uint32_t tint) {
	const uint32_t kg = tint & 0xFFu, ka = 256u - 3u * kg;
	const int32_t wq = (int32_t) (tint >> 8);
	if (kg == 0) {
		uint32_t g7c0 = 0x07C007C0u;
		GBA_SCALE_REG(g7c0);
		const uint32_t dr = ((uint32_t) wq >> 8) * 0x08000800u, db = (((uint32_t) wq + 255u) >> 8) * 0x00010001u;
		for (uint32_t *end = r + GBA_W / 2; r < end; r++) {
			const uint32_t w = gba_scale_565x2(*r, g7c0);
			*r = (w & g7c0) | (gba_scale_uqadd16(w & 0xF800F800u, dr) & 0xF800F800u) |
			     gba_scale_uqsub16(w & 0x001F001Fu, db);
		}
		return;
	}
	for (uint32_t *end = r + GBA_W / 2; r < end; r++) {
		const uint32_t w = *r;
		*r = gba_scale_tint1(w & 0xFFFFu, ka, kg, wq) | gba_scale_tint1(w >> 16, ka, kg, wq) << 16;
	}
}

/* One RGB565 row (GBA_W / 2 words) -> one 320-pixel line (GBA_SCALE_OUT_W / 2
 * words). Per pass, 6 source pixels a b c d e f (3 words) -> 8 out (4 words). */

/* nearest: a a b c d d e f (run 12's picture) */
static void __attribute__((noinline)) GBA_HOT(gba_scale_row_nearest)(uint32_t *d, const uint32_t *s) {
	for (const uint32_t *end = s + GBA_W / 2; s < end; s += 3, d += 4) {
		const uint32_t w0 = s[0], w1 = s[1], w2 = s[2];
		d[0] = gba_scale_lo_lo(w0, w0);                           /* a a */
		d[1] = gba_scale_lo_lo(w0 >> 16, w1);                     /* b c */
		d[2] = gba_scale_hi_hi(w1, w1);                           /* d d */
		d[3] = w2;                                                /* e f */
	}
}

/* area across: a x y c d x' y' f, x = (a + 2b)/3, y = (2b + c)/3, x' y' the
 * same for d e f. One pair blend makes two: (x, y) = mix((a, c), (b, b)). */
GBA_SCALE_INLINE void gba_scale_6to8(uint32_t *d, uint32_t w0, uint32_t w1, uint32_t w2, uint32_t m1, uint32_t m2,
                                     uint32_t k11, uint32_t k21) {
	const uint32_t ac = gba_scale_lo_lo(w0, w1), bb = gba_scale_hi_hi(w0, w0);
	const uint32_t df = gba_scale_hi_hi(w1, w2), ee = gba_scale_lo_lo(w2, w2);
	const uint32_t xy = gba_scale_mix(ac, bb, m1, m2, k11, k21);
	const uint32_t xy2 = gba_scale_mix(df, ee, m1, m2, k11, k21);
	d[0] = gba_scale_lo_lo(ac, xy);                               /* a x */
	d[1] = gba_scale_hi_hi(xy, ac);                               /* y c */
	d[2] = gba_scale_lo_lo(df, xy2);                              /* d x' */
	d[3] = gba_scale_hi_hi(xy2, df);                              /* y' f */
}

static void __attribute__((noinline)) GBA_HOT(gba_scale_row_area)(uint32_t *d, const uint32_t *s) {
	uint32_t m1 = 0x07E0F81Fu, m2 = 0x07C0F83Fu, k11 = 11, k21 = 21;
	GBA_SCALE_REG(m1);
	GBA_SCALE_REG(m2);
	GBA_SCALE_REG(k11);
	GBA_SCALE_REG(k21);
	for (const uint32_t *end = s + GBA_W / 2; s < end; s += 3, d += 4)
		gba_scale_6to8(d, s[0], s[1], s[2], m1, m2, k11, k21);
}

/* the same across a line between two rows: (11 p + 21 q) / 32 first */
static void __attribute__((noinline)) GBA_HOT(gba_scale_row_area_mix)(uint32_t *d, const uint32_t *p,
                                                                      const uint32_t *q) {
	uint32_t m1 = 0x07E0F81Fu, m2 = 0x07C0F83Fu, k11 = 11, k21 = 21;
	GBA_SCALE_REG(m1);
	GBA_SCALE_REG(m2);
	GBA_SCALE_REG(k11);
	GBA_SCALE_REG(k21);
	for (const uint32_t *end = p + GBA_W / 2; p < end; p += 3, q += 3, d += 4)
		gba_scale_6to8(d, gba_scale_mix(p[0], q[0], m1, m2, k11, k21), gba_scale_mix(p[1], q[1], m1, m2, k11, k21),
		               gba_scale_mix(p[2], q[2], m1, m2, k11, k21), m1, m2, k11, k21);
}

/* GBA_SCALE_AREA, output line 4g + k (k = 0..3) from rows 3g, 3g+1, 3g+2,
 * which start at r0 and follow each other in memory (a frame stored in pieces
 * splits at a multiple of 3 rows) */
GBA_SCALE_INLINE void gba_scale_area_line(uint32_t *d, const uint16_t *r0_16, uint32_t k) {
	const uint32_t *r0 = (const uint32_t *) r0_16;
	const uint32_t row = GBA_W / 2;
	switch (k & 3u) {
	case 0: gba_scale_row_area(d, r0); break;
	case 1: gba_scale_row_area_mix(d, r0, r0 + row); break;            /* 1/3 of 3g, 2/3 of 3g+1 */
	case 2: gba_scale_row_area_mix(d, r0 + 2 * row, r0 + row); break;  /* 1/3 of 3g+2, 2/3 of 3g+1 */
	default: gba_scale_row_area(d, r0 + 2 * row); break;
	}
}

/* Output line oy (0 .. GBA_SCALE_OUT_H - 1) of frame fb (GBA_W x GBA_H
 * RGB565, word aligned) into d (GBA_SCALE_OUT_W RGB565). Down the lines,
 * rows 3g, 3g+1, 3g+2 make output lines 4g .. 4g+3:
 *     area:    3g, (3g + 2(3g+1))/3, (2(3g+1) + 3g+2)/3, 3g+2
 *     nearest: 3g, 3g, 3g+1, 3g+2 */
GBA_SCALE_INLINE void gba_scale_line(uint32_t *d, const uint16_t *fb, uint32_t oy, uint32_t mode) {
	const uint32_t *f = (const uint32_t *) fb;
	const uint32_t row = GBA_W / 2;
	if (mode != GBA_SCALE_AREA) {
		const uint32_t *s = f + ((oy * 3u) >> 2) * row;
		if (mode == GBA_SCALE_NEAREST) gba_scale_row_nearest(d, s);
		else gba_scale_row_area(d, s);
		return;
	}
	gba_scale_area_line(d, fb + (oy >> 2) * 3u * GBA_W, oy);
}

#endif

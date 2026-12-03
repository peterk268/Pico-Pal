/* cores/gba/gba_scale.h built for the Cortex-M33 the way the firmware builds
 * it (-O3), run in Unicorn by tools/gba_host/ppu_m33/runner.c: the
 * instructions one panel refresh (213 lines) takes, and the picture back for a
 * bit-exact compare with the host build (scale_test). In-house code (GPLv3).
 *
 * -DMODE= picks what harness_frame does:
 *   0, 1, 2   one refresh in that mode (GBA_SCALE_NEAREST / _AREA_X / _AREA)
 *   -1        the row conversion, all 160 rows (once per drawn frame)
 *   9         run 12's scanout loop (nearest, converting as it reads): the
 *             baseline, copied here from gba_bench.h as it was
 * -DTINT= (gba_scale_tint_word; default 0): the conversion with wash-out /
 * night warmth, in setup and in MODE -1.
 * The snapshot is a 240x160 P6 PPM (gba_host `shot`). */
#include "gba_scale.h"

#ifndef MODE
#define MODE GBA_SCALE_AREA
#endif

#ifndef TINT
#define TINT 0
#endif

static uint32_t fb32[GBA_W * GBA_H / 2];

static void conv_row(uint32_t *r) {
#if TINT
	gba_scale_row_to565_tint(r, TINT);
#else
	gba_scale_row_to565(r);
#endif
}
static uint32_t out32[GBA_SCALE_OUT_W * GBA_SCALE_OUT_H / 2];

void harness_setup(const uint8_t *ppm) {
	for (int nl = 0; nl < 3;)
		if (*ppm++ == '\n') ++nl;
	uint16_t *fb = (uint16_t *) fb32;
	for (int i = 0; i < GBA_W * GBA_H; ++i, ppm += 3)
		fb[i] = (uint16_t) ((ppm[0] >> 3) | ((ppm[1] >> 3) << 5) | ((ppm[2] >> 3) << 10));
#if MODE >= 0 && MODE <= 2   /* (the enum is invisible to #if) */
	for (int y = 0; y < GBA_H; ++y) conv_row(fb32 + y * (GBA_W / 2));
#endif
}

#if MODE == 9
static void __attribute__((noinline)) run12_line(uint32_t *d, const uint32_t *s) {
#define GBA_565x2(w) ((((w) & 0x001F001Fu) << 11) | (((w) & 0x03E003E0u) << 1) | (((w) & 0x7C007C00u) >> 10))
	for (int i = 0; i < GBA_W / 2; i += 3) {
		const uint32_t w0 = GBA_565x2(s[i]), w1 = GBA_565x2(s[i + 1]), w2 = GBA_565x2(s[i + 2]);
		d[0] = (w0 & 0xFFFFu) * 0x10001u;
		d[1] = (w0 >> 16) | (w1 << 16);
		d[2] = (w1 >> 16) * 0x10001u;
		d[3] = w2;
		d += 4;
	}
#undef GBA_565x2
}
#endif

void harness_frame(void) {
#if MODE == -1
	for (int y = 0; y < GBA_H; ++y) conv_row(fb32 + y * (GBA_W / 2));
#elif MODE == 9
	for (uint32_t oy = 0; oy < GBA_SCALE_OUT_H; ++oy)
		run12_line(out32 + oy * (GBA_SCALE_OUT_W / 2), fb32 + ((oy * 3u) >> 2) * (GBA_W / 2));
#else
	for (uint32_t oy = 0; oy < GBA_SCALE_OUT_H; ++oy)
		gba_scale_line(out32 + oy * (GBA_SCALE_OUT_W / 2), (const uint16_t *) fb32, oy, MODE);
#endif
}

uint16_t *harness_fb(void) { return (uint16_t *) out32; }

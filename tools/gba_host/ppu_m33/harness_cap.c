/* core1's real per-row work on one captured frame, for the M33 cost model:
 * the frame's 160 line captures (gba_host --ppu-defer, GBA_HOST_CAPDUMP_EVERY),
 * each drawn with gba_ppu_draw_line -- plus a tall frame's rows above / below
 * with gba_ppu_draw_extra from line 0's / 159's capture -- and turned into
 * RGB565, as gba_video_draw does on the device. Unlike harness.c's
 * end-of-frame snapshot, per-line register changes (HBlank DMA / IRQ effects)
 * and the frame's extent are the device's. In-house code (GPLv3).
 *   tools/gba_host/ppu_m33/run_cap.sh FILE.cap... (docs/gba-emerald.md §23) */
#include "gba.h"
#include "gba_scale.h"
#include <string.h>

/* the .cap layout: gba_ppu_line_t x 160 (by y), pal, oam, vram */
static gba_t G;
static uint8_t vram[GBA_VRAM_SIZE];
static uint16_t fb[GBA_W * 216];
static uint16_t *fb_rows[216];
static gba_ppu_line_t cap[GBA_H];
/* the frame's rows and gba_ppu_yield calls (run_cap.sh prints them: on the
 * device each yield is a try for a scanline, under two spin locks) */
volatile uint32_t yields, rows;
static void count_yield(void) { yields++; }

void harness_setup(const uint8_t *snap) {
	memcpy(cap, snap, sizeof cap);
	snap += sizeof cap;
	memcpy(G.pal, snap, GBA_PAL_SIZE);
	snap += GBA_PAL_SIZE;
	memcpy(G.oam, snap, GBA_OAM_SIZE);
	gba_ppu_oam_touch();   /* (a new OAM: gba.h) */
	snap += GBA_OAM_SIZE;
	memcpy(vram, snap, GBA_VRAM_SIZE);
	G.vram = vram;
	for (int y = 0; y < 216; ++y) fb_rows[y] = fb + y * GBA_W;
	G.frame_rows = fb_rows - cap[0].tall_top;
}

static void row(const gba_ppu_line_t *c, int r) {
	if (r == c->y) gba_ppu_draw_line(&G, c);
	else gba_ppu_draw_extra(&G, c, r);
	gba_scale_row_to565((uint32_t *) G.frame_rows[r]);
	rows++;
}

void harness_frame(void) {
	yields = rows = 0;
	gba_ppu_yield = count_yield;
	for (int i = 0; i < GBA_H; ++i) {
		row(&cap[i], cap[i].y);
		if (i == 0) for (int r = cap[0].tall_top; r < 0; ++r) row(&cap[0], r);
		if (i == GBA_H - 1) for (int r = GBA_H; r < cap[i].tall_bot; ++r) row(&cap[i], r);
	}
}

uint16_t *harness_fb(void) { return fb; }
uint32_t harness_yields(void) { return yields; }
uint32_t harness_rows(void) { return rows; }

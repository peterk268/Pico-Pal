/* Runs cores/gba/gba_ppu.c, built for the Cortex-M33 the way the firmware
 * builds it, on one saved frame (a gba_host `dump` file) inside Unicorn, so
 * run.sh can count M33 instructions per PPU function. In-house code (GPLv3).
 *
 * The snapshot is a frame-static picture of the registers (no HBlank effects):
 * this is a cost model, not a correctness check (run_tests.sh is that). */
#include "gba.h"
#include <string.h>

/* gba_host's dump layout: ewram, iwram, io, pal, vram, oam, r0-r15, cpsr, next_pc */
#define SNAP_IO   (GBA_EWRAM_SIZE + GBA_IWRAM_SIZE)
#define SNAP_PAL  (SNAP_IO + GBA_IO_SIZE)
#define SNAP_VRAM (SNAP_PAL + GBA_PAL_SIZE)
#define SNAP_OAM  (SNAP_VRAM + GBA_VRAM_SIZE)

static gba_t G;
static uint8_t vram[GBA_VRAM_SIZE];
static uint16_t fb[GBA_W * GBA_H];
static uint16_t *fb_rows[GBA_H];   /* gba_t.frame_rows: one piece here */

void harness_setup(const uint8_t *snap) {
	memcpy(G.io, snap + SNAP_IO, GBA_IO_SIZE);
	memcpy(G.pal, snap + SNAP_PAL, GBA_PAL_SIZE);
	memcpy(vram, snap + SNAP_VRAM, GBA_VRAM_SIZE);
	memcpy(G.oam, snap + SNAP_OAM, GBA_OAM_SIZE);
	gba_ppu_oam_touch();   /* (a new OAM: gba.h) */
	G.vram = vram;
	for (int y = 0; y < GBA_H; ++y) fb_rows[y] = fb + y * GBA_W;
	G.frame_rows = fb_rows;
}

void harness_frame(void) {
	gba_ppu_vblank_latch(&G);
	for (int y = 0; y < GBA_H; ++y) {
		gba_ppu_render_line(&G, y);
		gba_ppu_affine_line_step(&G);
	}
}

/* the harness's frame buffer (PPU_M33_FB=1 saves it next to each snapshot) */
uint16_t *harness_fb(void) { return fb; }

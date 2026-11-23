/* GBA save states. In-house code (GPLv3). See gba.h.
 *
 * A state is the whole gba_t (CPU, RAM, I/O, DMA, timers, FIFOs, RTC,
 * scheduler), then EWRAM, the save chip and VRAM (outside the struct), behind a header with the struct size, so a build with a
 * different layout refuses the file instead of misreading it (the rule from
 * docs/adding-a-core.md). Pointers and hooks belong to the running instance
 * and are kept across a load. States are taken between frames, when the
 * recompiled code has handed everything back to gba_t.
 */
#include "gba.h"
#include <string.h>

#define STATE_MAGIC   0x54535050u  /* "PPST" */
#define STATE_VERSION 5u   /* 2: EWRAM and flash moved out of gba_t; 3: VRAM too; 4: EWRAM pages; 5: timer wait */

typedef struct {
	uint32_t magic, version, size, reserved;
} state_hdr_t;

size_t gba_state_size(void) {
	return sizeof(state_hdr_t) + sizeof(gba_t) + GBA_EWRAM_SIZE + GBA_FLASH_SIZE + GBA_VRAM_SIZE;
}

void gba_state_save(gba_t *g, uint8_t *buf) {
	gba_ppu_sync(g);   /* deferred PPU: video memory as the game sees it */
	state_hdr_t h = { STATE_MAGIC, STATE_VERSION, (uint32_t) sizeof(gba_t), 0 };
	memcpy(buf, &h, sizeof(h));
	memcpy(buf + sizeof(h), g, sizeof(*g));
	for (int i = 0; i < GBA_EWRAM_PAGES; ++i)   /* guest order: independent of where the pages live */
		memcpy(buf + sizeof(h) + sizeof(*g) + (size_t) i * GBA_EWRAM_PAGE, g->ewram[i], GBA_EWRAM_PAGE);
	memcpy(buf + sizeof(h) + sizeof(*g) + GBA_EWRAM_SIZE, g->flash, GBA_FLASH_SIZE);
	memcpy(buf + sizeof(h) + sizeof(*g) + GBA_EWRAM_SIZE + GBA_FLASH_SIZE, g->vram, GBA_VRAM_SIZE);
}

int gba_state_load(gba_t *g, const uint8_t *buf, size_t len) {
	state_hdr_t h;
	if (len < sizeof(h)) return -1;
	memcpy(&h, buf, sizeof(h));
	if (h.magic != STATE_MAGIC || h.version != STATE_VERSION || h.size != sizeof(gba_t) ||
	    len < gba_state_size()) {
		return -1;
	}
	/* keep what belongs to this instance, not to the saved machine */
	gba_ppu_sync(g);   /* deferred PPU: the worker must not be drawing from what gets overwritten */
	gba_ppu_defer_t *pd = g->ppu_defer;
	const uint8_t *rom = g->rom;
	uint32_t rom_size = g->rom_size;
	const gba_rom_map_t *rom_map = g->rom_map;
	uint8_t *ewram[GBA_EWRAM_PAGES], *flash = g->flash;
	memcpy(ewram, g->ewram, sizeof(ewram));
	uint16_t **frame_rows = g->frame_rows;
	uint8_t *vram = g->vram, *bios = g->bios;
	int n_seg = g->n_ckpt_seg;
	__typeof__(g->ckpt_seg) seg;
	memcpy(seg, g->ckpt_seg, sizeof(seg));
	__typeof__(g->native_ready) nr = g->native_ready;
	__typeof__(g->cpu_run) cr = g->cpu_run;
	__typeof__(g->insn_hook) ih = g->insn_hook;
	uint32_t idle_pc = g->idle_pc, twait_pc = g->twait_pc;

	memcpy(g, buf + sizeof(h), sizeof(*g));

	g->rom = rom;
	g->rom_size = rom_size;
	g->rom_map = rom_map;
	memcpy(g->ewram, ewram, sizeof(ewram));
	g->flash = flash;
	g->frame_rows = frame_rows;
	g->vram = vram;
	g->bios = bios;
	memcpy(vram, buf + sizeof(h) + sizeof(*g) + GBA_EWRAM_SIZE + GBA_FLASH_SIZE, GBA_VRAM_SIZE);
	for (int i = 0; i < GBA_EWRAM_PAGES; ++i)
		memcpy(ewram[i], buf + sizeof(h) + sizeof(*g) + (size_t) i * GBA_EWRAM_PAGE, GBA_EWRAM_PAGE);
	memcpy(flash, buf + sizeof(h) + sizeof(*g) + GBA_EWRAM_SIZE, GBA_FLASH_SIZE);
	g->n_ckpt_seg = n_seg;
	memcpy(g->ckpt_seg, seg, sizeof(seg));
	g->native_ready = nr;
	g->cpu_run = cr;
	g->insn_hook = ih;
	g->idle_pc = idle_pc;
	g->twait_pc = twait_pc;
	g->twait_t = 0;   /* a lap must run before the next skip */
	g->ppu_defer = pd;
	if (pd) {   /* the loaded palette and OAM are current; nothing pending */
		pd->vblank = 0;
		pd->log_n = 0;
	}
	return 0;
}

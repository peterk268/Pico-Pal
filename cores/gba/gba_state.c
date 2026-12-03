/* GBA save states. In-house code (GPLv3). See gba.h.
 *
 * A state is the whole gba_t (CPU, RAM, I/O, DMA, timers, FIFOs, RTC,
 * scheduler), then EWRAM, the save chip and VRAM (outside the struct), behind a header with the struct size, so a build with a
 * different layout refuses the file instead of misreading it (the rule from
 * docs/adding-a-core.md). Pointers and hooks belong to the running instance
 * and are kept across a load. States are taken between frames, when the
 * recompiled code has handed everything back to gba_t.
 *
 * The device streams them to and from its file (gba_state_*_stream): ~520 KB
 * is more than any buffer it has. The buffer versions (the PC harness) go
 * through the same code.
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

/* ---------------------------------------------------------------- in pieces */
int gba_state_save_stream(gba_t *g, gba_state_io_fn write, void *ctx) {
	gba_ppu_sync(g);   /* deferred PPU: video memory as the game sees it */
	state_hdr_t h = { STATE_MAGIC, STATE_VERSION, (uint32_t) sizeof(gba_t), 0 };
	if (write(ctx, &h, sizeof(h)) || write(ctx, g, sizeof(*g))) return -1;
	for (int i = 0; i < GBA_EWRAM_PAGES; ++i)   /* guest order: independent of where the pages live */
		if (write(ctx, g->ewram[i], GBA_EWRAM_PAGE)) return -1;
	if (write(ctx, g->flash, GBA_FLASH_SIZE) || write(ctx, g->vram, GBA_VRAM_SIZE)) return -1;
	return 0;
}

int gba_state_load_stream(gba_t *g, gba_state_io_fn read, void *ctx, size_t len) {
	state_hdr_t h;
	if (len < gba_state_size() || read(ctx, &h, sizeof(h))) return -1;
	if (h.magic != STATE_MAGIC || h.version != STATE_VERSION || h.size != sizeof(gba_t)) return -1;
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

	int bad = read(ctx, g, sizeof(*g));

	g->rom = rom;
	g->rom_size = rom_size;
	g->rom_map = rom_map;
	memcpy(g->ewram, ewram, sizeof(ewram));
	g->flash = flash;
	g->frame_rows = frame_rows;
	g->vram = vram;
	g->bios = bios;
	g->n_ckpt_seg = n_seg;
	memcpy(g->ckpt_seg, seg, sizeof(seg));
	g->native_ready = nr;
	g->cpu_run = cr;
	g->insn_hook = ih;
	g->idle_pc = idle_pc;
	g->twait_pc = twait_pc;
	g->twait_t = 0;   /* a lap must run before the next skip */
	g->ppu_defer = pd;
	gba_ppu_oam_touch();   /* (the loaded OAM: the PPU's sprite candidates are stale) */
	if (pd) {   /* the loaded palette and OAM are current; nothing pending */
		pd->vblank = 0;
		pd->log_n = 0;
		pd->stage_used = 0;
	}
	for (int i = 0; i < GBA_EWRAM_PAGES && !bad; ++i) bad = read(ctx, ewram[i], GBA_EWRAM_PAGE);
	if (!bad) bad = read(ctx, flash, GBA_FLASH_SIZE);
	if (!bad) bad = read(ctx, vram, GBA_VRAM_SIZE);
	return bad ? -2 : 0;
}

/* ---------------------------------------------------------------- whole buffers */
typedef struct {
	uint8_t *p;
	size_t left;
} mem_io_t;

static int mem_write(void *ctx, void *buf, size_t len) {
	mem_io_t *m = (mem_io_t *) ctx;
	memcpy(m->p, buf, len);
	m->p += len;
	return 0;
}

static int mem_read(void *ctx, void *buf, size_t len) {
	mem_io_t *m = (mem_io_t *) ctx;
	if (len > m->left) return -1;
	memcpy(buf, m->p, len);
	m->p += len;
	m->left -= len;
	return 0;
}

void gba_state_save(gba_t *g, uint8_t *buf) {
	mem_io_t m = { buf, gba_state_size() };
	(void) gba_state_save_stream(g, mem_write, &m);
}

int gba_state_load(gba_t *g, const uint8_t *buf, size_t len) {
	mem_io_t m = { (uint8_t *) buf, len };
	return gba_state_load_stream(g, mem_read, &m, len) ? -1 : 0;   /* len checked first: never -2 */
}

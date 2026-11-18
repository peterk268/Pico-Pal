/* GBA save states. In-house code (GPLv3). See gba.h.
 *
 * A state is the whole gba_t (CPU, RAM, I/O, DMA, timers, FIFOs, flash, RTC,
 * scheduler) behind a header with the struct size, so a build with a
 * different layout refuses the file instead of misreading it (the rule from
 * docs/adding-a-core.md). Pointers and hooks belong to the running instance
 * and are kept across a load. States are taken between frames, when the
 * recompiled code has handed everything back to gba_t.
 */
#include "gba.h"
#include <string.h>

#define STATE_MAGIC   0x54535050u  /* "PPST" */
#define STATE_VERSION 1u

typedef struct {
	uint32_t magic, version, size, reserved;
} state_hdr_t;

size_t gba_state_size(void) {
	return sizeof(state_hdr_t) + sizeof(gba_t);
}

void gba_state_save(const gba_t *g, uint8_t *buf) {
	state_hdr_t h = { STATE_MAGIC, STATE_VERSION, (uint32_t) sizeof(gba_t), 0 };
	memcpy(buf, &h, sizeof(h));
	memcpy(buf + sizeof(h), g, sizeof(*g));
}

int gba_state_load(gba_t *g, const uint8_t *buf, size_t len) {
	state_hdr_t h;
	if (len < sizeof(h)) return -1;
	memcpy(&h, buf, sizeof(h));
	if (h.magic != STATE_MAGIC || h.version != STATE_VERSION || h.size != sizeof(gba_t) ||
	    len < sizeof(h) + sizeof(gba_t)) {
		return -1;
	}
	/* keep what belongs to this instance, not to the saved machine */
	const uint8_t *rom = g->rom;
	uint32_t rom_size = g->rom_size;
	const gba_rom_map_t *rom_map = g->rom_map;
	int n_seg = g->n_ckpt_seg;
	__typeof__(g->ckpt_seg) seg;
	memcpy(seg, g->ckpt_seg, sizeof(seg));
	__typeof__(g->native_ready) nr = g->native_ready;
	__typeof__(g->cpu_run) cr = g->cpu_run;
	__typeof__(g->insn_hook) ih = g->insn_hook;
	uint32_t idle_pc = g->idle_pc;

	memcpy(g, buf + sizeof(h), sizeof(*g));

	g->rom = rom;
	g->rom_size = rom_size;
	g->rom_map = rom_map;
	g->n_ckpt_seg = n_seg;
	memcpy(g->ckpt_seg, seg, sizeof(seg));
	g->native_ready = nr;
	g->cpu_run = cr;
	g->insn_hook = ih;
	g->idle_pc = idle_pc;
	return 0;
}

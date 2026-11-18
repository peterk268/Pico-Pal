/* Emerald device runtime around the recompiled code. In-house code (GPLv3).
 * See gba_rt.h and docs/gba-emerald.md section 11. */
#include "gba_rt.h"
#include <stddef.h>
#include <stdint.h>
#include <string.h>

static gba_rt_t *rt;   /* the running instance (the helpers only pass ctx) */

#define HASH(key, mask) ((((key) * 0x9E3779B1u) >> 12) & (mask))   /* = gba_rt_m33.S */

/* ---------------------------------------------------------------- dispatch table */
static void each_entry(const gba_rec_t *rec, void (*fn)(void *, uint32_t, uint32_t), void *arg) {
	for (int si = 0; si < rec->nseg; ++si) {
		const gba_rec_seg_t *s = &rec->seg[si];
		uint32_t n = (s->hi - s->lo) >> 1;
		for (uint32_t i = 0; i < n; ++i) {
			if (!((s->allowed[i >> 3] >> (i & 7)) & 1) || !s->map[i]) continue;
			uint32_t pc_t = (s->lo + 2 * i) | ((s->thumb[i >> 3] >> (i & 7)) & 1);
			uint32_t host = gba_rec_lookup(rec, pc_t);   /* 0 for a misaligned ARM pc */
			if (host) fn(arg, pc_t, host);
		}
	}
}

static void count_fn(void *arg, uint32_t pc_t, uint32_t host) { (void) pc_t; (void) host; ++*(uint32_t *) arg; }

uint32_t gba_rt_dispatch_slots(const gba_rec_t *rec) {
	uint32_t n = 0, slots = 1024;
	each_entry(rec, count_fn, &n);
	while (slots * 3 < n * 4) slots *= 2;   /* at most 75% full (Emerald: 78.6k in 128k slots, 1 MB) */
	return slots;
}

typedef struct { uint32_t *t, mask; } fill_t;
static void fill_fn(void *arg, uint32_t pc_t, uint32_t host) {
	fill_t *f = arg;
	uint32_t i = HASH(pc_t, f->mask);
	while (f->t[2 * i]) i = (i + 1) & f->mask;
	f->t[2 * i] = pc_t;
	f->t[2 * i + 1] = host | 1;
}

void gba_rt_build_dispatch(const gba_rec_t *rec, uint32_t *table, uint32_t slots) {
	memset(table, 0, (size_t) slots * 8);
	fill_t f = { table, slots - 1 };
	each_entry(rec, fill_fn, &f);
}

/* ---------------------------------------------------------------- state */
static void ctx_from_g(gba_rec_ctx_t *c, const gba_t *g) {
	for (int i = 0; i < 8; ++i) c->gr[i] = g->cpu.r[i];
	for (int i = 0; i < 5; ++i) c->r8_12[i] = g->cpu.r[8 + i];
	c->sp = g->cpu.r[13];
	c->lr = g->cpu.r[14];
	c->budget = g->run_budget;
	c->flags = g->cpu.cpsr & 0xF0000000u;
}

static void g_from_ctx(gba_t *g, const gba_rec_ctx_t *c) {
	for (int i = 0; i < 8; ++i) g->cpu.r[i] = c->gr[i];
	for (int i = 0; i < 5; ++i) g->cpu.r[8 + i] = c->r8_12[i];
	g->cpu.r[13] = c->sp;
	g->cpu.r[14] = c->lr;
	g->run_budget = c->budget;
	g->cpu.cpsr = (g->cpu.cpsr & 0x0FFFFFFFu) | (c->flags & 0xF0000000u);
}

/* leave native code at the next checkpoint if the interpreter has work */
static void check_event(gba_t *g, gba_rec_ctx_t *c) {
	if (g->cpu.halted || (!(g->cpu.cpsr & PSR_I) && gba_irq_pending(g))) c->event = 1;
}

/* the fast path reads the cart GPIO port (RTC) from the ROM view */
static void gpio_refresh(gba_rt_t *t) {
	if (!t->rom_view) return;
	for (int i = 0; i < 3; ++i) {
		uint32_t off = 0xC4 + 2u * (uint32_t) i;
		uint16_t v;
		if (!gba_gpio_read(t->g, 0x08000000u + off, &v)) v = t->gpio_orig[i];
		t->rom_view[off] = (uint8_t) v;
		t->rom_view[off + 1] = (uint8_t) (v >> 8);
	}
}

/* ---------------------------------------------------------------- slow path */
uint32_t gba_rt_slow(gba_rec_ctx_t *c, uint32_t op, uint32_t a, uint32_t v) {
	gba_t *g = rt->g;
	int io = (a >> 24) == 4;
	uint32_t r = 0;
	++rt->st.slow;
	switch (op) {
	case REC_OP_LD8: case REC_OP_LD16R: case REC_OP_LDS8: case REC_OP_LDS16: case REC_OP_LD32R: case REC_OP_LD32A:
		if (io) g->run_budget = c->budget;
		switch (op) {
		case REC_OP_LD8: r = gba_read8(g, a); break;
		case REC_OP_LD16R: r = gba_ld16_rot(g, a); break;
		case REC_OP_LDS8: r = (uint32_t) (int32_t) (int8_t) gba_read8(g, a); break;
		case REC_OP_LDS16: r = gba_ld16_signed(g, a); break;
		case REC_OP_LD32R: r = gba_ld32_rot(g, a); break;
		default: r = gba_read32(g, a & ~3u); break;
		}
		if (io) {
			c->budget = g->run_budget;
			check_event(g, c);
		}
		return r;
	case REC_OP_ST8: case REC_OP_ST16: case REC_OP_ST32:
		if (io) g->run_budget = c->budget;
		if (op == REC_OP_ST8) gba_write8(g, a, (uint8_t) v);
		else if (op == REC_OP_ST16) gba_write16(g, a & ~1u, (uint16_t) v);
		else gba_write32(g, a & ~3u, v);
		if (io) c->budget = g->run_budget;
		if ((a >> 24) >= 8 && (a >> 24) <= 0xD) gpio_refresh(rt);
		check_event(g, c);
		return 0;
	case REC_OP_PUSH: {
		uint32_t n = (uint32_t) __builtin_popcount(a & 0x1FF), p = c->sp - 4 * n;
		c->sp = p;
		g->run_budget = c->budget;
		for (int reg = 0; reg < 8; ++reg) {
			if (a & (1u << reg)) { gba_write32(g, p & ~3u, c->gr[reg]); p += 4; }
		}
		if (a & 0x100) gba_write32(g, p & ~3u, c->lr);
		c->budget = g->run_budget;
		check_event(g, c);
		return 0;
	}
	case REC_OP_POP: case REC_OP_POPPC: {
		uint32_t p = c->sp;
		for (int reg = 0; reg < 8; ++reg) {
			if (a & (1u << reg)) { c->gr[reg] = gba_read32(g, p & ~3u); p += 4; }
		}
		if (op == REC_OP_POPPC) { r = gba_read32(g, p & ~3u); p += 4; }
		c->sp = p;
		return r;
	}
	case REC_OP_SWI: {
		uint32_t next = v & ~1u, flags = c->flags;
		g_from_ctx(g, c);
		g->cpu.next_pc = next;
		g->run_budget -= gba_bios_swi(g, a, 1);
		ctx_from_g(c, g);
		/* IntrWait rewinds to re-run itself, Halt halts, SoftReset jumps to ARM
		 * code: anything but "continue after the SWI" goes back to the runtime */
		if (g->cpu.next_pc != next || g->cpu.halted || !(g->cpu.cpsr & PSR_T)) {
			c->exit_reason = REC_EX_SWI;
			c->exit_pc = g->cpu.next_pc | ((g->cpu.cpsr & PSR_T) ? 1u : 0u);
			return 1;
		}
		c->flags = flags;   /* carries on with the flags it had */
		check_event(g, c);
		return 0;
	}
	}
	return 0;
}

/* ---------------------------------------------------------------- run loop */
static void note_miss(gba_rt_t *t, uint32_t pc_t) {
	for (int i = 0; i < t->n_miss; ++i) {
		if (t->miss_pc[i] == pc_t) { ++t->miss_n[i]; return; }
	}
	if (t->n_miss < 64) {
		t->miss_pc[t->n_miss] = pc_t;
		t->miss_n[t->n_miss++] = 1;
	}
}

static void enter_native(gba_t *g, uint32_t pc_t) {
	gba_rec_ctx_t *c = rt->ctx;
	ctx_from_g(c, g);
	c->event = 0;
	c->exit_reason = REC_EX_NONE;
	gpio_refresh(rt);
	++rt->st.entries;
	rt->exec(c, gba_rec_lookup(rt->rec, pc_t) | 1);
	g_from_ctx(g, c);
	uint32_t pc = c->exit_pc & ~1u;
	int thumb = c->exit_pc & 1;
	g->cpu.next_pc = pc;
	g->cpu.cpsr = (g->cpu.cpsr & ~PSR_T) | (thumb ? PSR_T : 0);
	if (c->exit_reason < 5) ++rt->st.exits[c->exit_reason];
	if (c->exit_reason == REC_EX_INTERP) {
		g->native_skip_pc = pc;   /* in gba_t so save states stay exact */
	} else if (c->exit_reason == REC_EX_MISS && gba_rec_lookup(rt->rec, c->exit_pc)) {
		note_miss(rt, c->exit_pc);   /* a translated target the recipe doesn't allow: a gap */
	}
}

static int native_ready(gba_t *g, uint32_t pc_t) {
	if (g->native_skip_pc && (pc_t & ~1u) == g->native_skip_pc) {
		g->native_skip_pc = 0;
		return 0;
	}
	return (pc_t & ~1u) != rt->rec->idle_pc && gba_rec_lookup(rt->rec, pc_t) != 0;
}

static int32_t rt_run(gba_t *g, int32_t cycles) {
	for (;;) {
		g->want_native = 0;
		gba_cpu_run(g, cycles);
		if (!g->want_native) break;
		enter_native(g, g->cpu.next_pc | ((g->cpu.cpsr & PSR_T) ? 1u : 0u));
	}
	return g->slice_len - g->run_budget;
}

/* ---------------------------------------------------------------- setup */
static void region(gba_rt_region_t *e, uint32_t base, uint32_t mask, uint32_t split, uint32_t delta) {
	e->base = base;
	e->mask = mask;
	e->split = split;
	e->delta = delta;
}

uint32_t gba_rt_rom_layout(const uint8_t *rom, uint32_t size, uint32_t len[16], uint8_t fill[16]) {
	uint32_t zero = 0;
	for (uint32_t c = 0; c < 16; ++c) {
		uint32_t lo = c * GBA_ROM_CHUNK, n = size > lo ? size - lo : 0;
		if (n > GBA_ROM_CHUNK) n = GBA_ROM_CHUNK;
		const uint8_t *p = rom + lo;
		fill[c] = n ? p[n - 1] : 0;
		if (n < GBA_ROM_CHUNK) {
			fill[c] = 0;   /* past the ROM: open bus, never via the map */
		} else {
			while (n && p[n - 1] == fill[c]) --n;
			if (GBA_ROM_CHUNK - n < 0x10000) n = GBA_ROM_CHUNK;   /* a short run is data: keep it whole */
		}
		len[c] = n;
		if (n && n < GBA_ROM_CHUNK && fill[c] == 0 && GBA_ROM_CHUNK - n > zero) zero = GBA_ROM_CHUNK - n;
	}
	return zero;
}

/* one 16 MB region in the 1 MB-granular load table */
static void ld_region(gba_rec_ctx_t *c, int r, uint32_t base, uint32_t mask, uint32_t split, uint32_t delta) {
	for (int k = 0; k < 16; ++k) region(&c->ld[r * 16 + k], base, mask, split, delta);
}

void gba_rt_init(gba_rt_t *t, gba_t *g, const gba_rec_t *rec, gba_rec_ctx_t *ctx, uint32_t *disp, uint32_t disp_slots,
                 const gba_rt_addrs_t *a, gba_rt_exec_fn exec) {
	memset(t, 0, sizeof(*t));
	t->g = g;
	t->rec = rec;
	t->ctx = ctx;
	t->exec = exec;
	t->disp = disp;
	t->disp_n = disp_slots;
	memset(ctx, 0, sizeof(*ctx));
	ctx->slow = a->slow;
	ctx->disp_table = a->disp;
	ctx->disp_mask = disp_slots - 1;

	/* guest RAM and video memory, straight into the gba_t */
	uint32_t ew = a->g + (uint32_t) offsetof(gba_t, ewram), iw = a->g + (uint32_t) offsetof(gba_t, iwram);
	uint32_t pal = a->g + (uint32_t) offsetof(gba_t, pal), vram = a->g + (uint32_t) offsetof(gba_t, vram);
	uint32_t oam = a->g + (uint32_t) offsetof(gba_t, oam);
	ld_region(ctx, 2, ew, GBA_EWRAM_SIZE - 1, 0, 0);
	ld_region(ctx, 3, iw, GBA_IWRAM_SIZE - 1, 0, 0);
	ld_region(ctx, 5, pal, GBA_PAL_SIZE - 1, 0, 0);
	/* 0x18000-0x1FFFF mirrors 0x10000-0x17FFF: base - 0x8000, +0x8000 below the split */
	ld_region(ctx, 6, vram - 0x8000, 0x1FFFF, 0x18000, 0x8000);
	ld_region(ctx, 7, oam, GBA_OAM_SIZE - 1, 0, 0);
	region(&ctx->st[2], ew, GBA_EWRAM_SIZE - 1, 0, 0);
	region(&ctx->st[3], iw, GBA_IWRAM_SIZE - 1, 0, 0);
	region(&ctx->st[5], pal, GBA_PAL_SIZE - 1, 0, 0);
	region(&ctx->st[6], vram - 0x8000, 0x1FFFF, 0x18000, 0x8000);
	region(&ctx->st[7], oam, GBA_OAM_SIZE - 1, 0, 0);
	/* byte stores: video memory has its own rules (gba_write8) */
	region(&ctx->st8[2], ew, GBA_EWRAM_SIZE - 1, 0, 0);
	region(&ctx->st8[3], iw, GBA_IWRAM_SIZE - 1, 0, 0);
	/* ROM loads, per 1 MB chunk, in all three wait-state mirrors (the second
	 * 16 MB of each is open bus: slow path). A chunk stored whole maps
	 * straight; one with a zero tail maps its stored part below the split and
	 * the tail onto the zero block (base = zero - len). Anything else (a 0xFF
	 * tail, an empty chunk) takes the slow path, which reads g->rom_map. */
	const gba_rom_map_t *m = g->rom_map;
	for (uint32_t c = 0; c < 16; ++c) {
		uint32_t len = m->len[c], at = a->rom_chunk[c];
		gba_rt_region_t e = { 0, 0, 0, 0 };
		if (!at || (c + 1) * GBA_ROM_CHUNK > g->rom_size) {
			/* slow */
		} else if (len == GBA_ROM_CHUNK) {
			e = (gba_rt_region_t) { at, GBA_ROM_CHUNK - 1, 0, 0 };
		} else if (len && m->fill[c] == 0 && a->zero && GBA_ROM_CHUNK - len <= a->zero_len) {
			e = (gba_rt_region_t) { a->zero - len, GBA_ROM_CHUNK - 1, len, at - (a->zero - len) };
		}
		for (int r = 8; r <= 0xC; r += 2) ctx->ld[r * 16 + c] = e;
	}
	/* the GPIO bytes (0xC4-0xC9) live in chunk 0, which native loads read */
	t->rom_view = (ctx->ld[0x80].mask && m->len[0] >= 0xCA) ? (uint8_t *) (uintptr_t) m->ptr[0] : NULL;
	for (int i = 0; t->rom_view && i < 3; ++i) {
		t->gpio_orig[i] = (uint16_t) (t->rom_view[0xC4 + 2 * i] | (t->rom_view[0xC5 + 2 * i] << 8));
	}
	rt = t;
	gba_rt_attach(t, g);
}

void gba_rt_attach(gba_rt_t *t, gba_t *g) {
	const gba_rec_t *rec = t->rec;
	g->n_ckpt_seg = rec->nseg;
	for (int i = 0; i < rec->nseg; ++i) {
		g->ckpt_seg[i].lo = rec->seg[i].lo;
		g->ckpt_seg[i].hi = rec->seg[i].hi;
		g->ckpt_seg[i].bits = rec->seg[i].ckpt;
	}
	g->native_ready = native_ready;
	g->cpu_run = rt_run;
	rt = t;
}

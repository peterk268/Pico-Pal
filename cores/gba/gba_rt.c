/* Emerald device runtime around the recompiled code. In-house code (GPLv3).
 * See gba_rt.h and docs/gba-emerald.md section 11. */
#include "gba_rt.h"
#include <stddef.h>
#include <stdint.h>
#include <string.h>

static gba_rt_t *rt;   /* the running instance (the helpers only pass ctx) */

/* ---------------------------------------------------------------- state */
static void GBA_HOT(ctx_from_g)(gba_rec_ctx_t *c, const gba_t *g) {
	for (int i = 0; i < 8; ++i) c->gr[i] = g->cpu.r[i];
	for (int i = 0; i < 5; ++i) c->r8_12[i] = g->cpu.r[8 + i];
	c->sp = g->cpu.r[13];
	c->lr = g->cpu.r[14];
	c->budget = g->run_budget;
	c->flags = g->cpu.cpsr & 0xF0000000u;
}

static void GBA_HOT(g_from_ctx)(gba_t *g, const gba_rec_ctx_t *c) {
	for (int i = 0; i < 8; ++i) g->cpu.r[i] = c->gr[i];
	for (int i = 0; i < 5; ++i) g->cpu.r[8 + i] = c->r8_12[i];
	g->cpu.r[13] = c->sp;
	g->cpu.r[14] = c->lr;
	g->run_budget = c->budget;
	g->cpu.cpsr = (g->cpu.cpsr & 0x0FFFFFFFu) | (c->flags & 0xF0000000u);
}

/* leave native code at the next checkpoint if the interpreter has work */
static void GBA_HOT(check_event)(gba_t *g, gba_rec_ctx_t *c) {
	if (g->cpu.halted || (!(g->cpu.cpsr & PSR_I) && gba_irq_pending(g))) c->event = 1;
}

/* the fast path reads the cart GPIO port (RTC) from the ROM view */
static void GBA_HOT(gpio_refresh)(gba_rt_t *t) {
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
static uint32_t rt_slow(gba_rec_ctx_t *c, uint32_t op, uint32_t a, uint32_t v);
uint32_t GBA_HOT(gba_rt_slow)(gba_rec_ctx_t *c, uint32_t op, uint32_t a, uint32_t v) {
	/* A timer's count (TM0-3CNT_L). AgbRFU polls Timer 3 in a busy loop -- 3.5M
	 * reads while it looks for a wireless adapter at boot and on CONTINUE,
	 * ~11k a frame -- and the full path (sync, event check, profiling) made the
	 * loop run ~2x slower than real time: the sound starved. Exact, nothing
	 * advanced (gba_timer_peek) -- only while the slice has budget left: past
	 * its end the slice's event (often a sound timer's overflow: FIFO pop,
	 * refill DMA) is due, and the full path processes it right here. */
	if (op == REC_OP_LD16R && (a & 0xFFFFFFF3u) == 0x04000100u && c->budget > 0) {
		uint16_t t;
		if (gba_timer_peek(rt->g, (int) ((a >> 2) & 3u), c->budget, &t)) {
			++rt->st.tpeek;
			check_event(rt->g, c);
			return t;
		}
	}
	/* The PPU's registers that are plain memory (gba_io_write16's default
	 * case: no side effect, no clock), and VCOUNT: exactly what the full path
	 * does, minus its calls (the store front end and gba_io_write16 in flash,
	 * the profiler). Scanline effects write these from the HBlank IRQ on
	 * every line -- the swirl's BG1-3HOFS, after a VCOUNT read. The deferred
	 * PPU only reads them at its line captures. Not DISPSTAT / VCOUNT
	 * (stores) or the BG2/3 reference points (they reload the internal ones). */
	{
		const uint32_t off = a - 0x04000000u;
		if (off < GBA_PPU_IO_BYTES) {
			gba_t *g = rt->g;
			const uint64_t plain = 0x00000FFF0F0FFFF3ull;   /* bit n: the halfword at 2n */
			uint32_t r = 0;
			if (op == REC_OP_ST16 && ((plain >> (off >> 1)) & 1u)) {
				gba_io16_set(g, off & ~1u, (uint16_t) v);
			} else if (op == REC_OP_ST32 && ((plain >> ((off >> 1) & ~1u)) & 3u) == 3u) {
				gba_io16_set(g, off & ~3u, (uint16_t) v);
				gba_io16_set(g, (off & ~3u) + 2u, (uint16_t) (v >> 16));
			} else if (op == REC_OP_LD16R && off == REG_VCOUNT) {
				r = g->vcount;
			} else {
				goto full;
			}
			++rt->st.tpeek;
			check_event(g, c);
			return r;
		}
	}
full:;
	GBA_PROF_BEGIN(GBA_PROF_SLOW);
	uint32_t r = rt_slow(c, op, a, v);
	GBA_PROF_END();
	return r;
}

static uint32_t GBA_HOT(rt_slow)(gba_rec_ctx_t *c, uint32_t op, uint32_t a, uint32_t v) {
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
	case REC_OP_SYSREG:
		/* an ARM MRS/MSR at guest pc a (IntrMain's mode switches, crt0):
		 * the interpreter's own step, so the banking, SPSR and cost are its.
		 * Native ARM code is running: T is 0, whatever g's says (gba.h). A
		 * cleared I bit lets a pending IRQ in at the next checkpoint. */
		g_from_ctx(g, c);
		g->cpu.cpsr &= ~PSR_T;
		g->run_budget -= gba_cpu_step_arm(g, a);
		ctx_from_g(c, g);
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
		/* the state the SWI ran in: the call site's (v = pc | T). g's T bit is
		 * the one native code was entered with, and an ARM -> Thumb bx since
		 * (crt0 into AgbMain, IntrMain into a handler) doesn't touch it */
		g->cpu.cpsr = (g->cpu.cpsr & ~PSR_T) | ((v & 1u) ? PSR_T : 0u);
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

static void GBA_HOT(enter_native)(gba_t *g, uint32_t pc_t) {
	gba_rec_ctx_t *c = rt->ctx;
	ctx_from_g(c, g);
	c->event = 0;
	c->exit_reason = REC_EX_NONE;
	gpio_refresh(rt);
	++rt->st.entries;
	{
		const uint32_t host = gba_pp_lookup(rt->pp, rt->img, pc_t);
		GBA_PROF_BEGIN(GBA_PROF_NATIVE);
		rt->exec(c, host);
		GBA_PROF_END();
	}
	g_from_ctx(g, c);
	uint32_t pc = c->exit_pc & ~1u;
	int thumb = c->exit_pc & 1;
	g->cpu.next_pc = pc;
	g->cpu.cpsr = (g->cpu.cpsr & ~PSR_T) | (thumb ? PSR_T : 0);
	if (c->exit_reason < 5) ++rt->st.exits[c->exit_reason];
	if (c->exit_reason == REC_EX_INTERP) {
		g->native_skip_pc = pc;   /* in gba_t so save states stay exact */
		gba_resume_pc = pc + (thumb ? 2u : 4u);   /* native again from the next one (gba.h) */
	} else if (c->exit_reason == REC_EX_MISS) {
		/* a refused target inside translated code = a recipe gap (BIOS etc. is expected) */
		for (uint32_t i = 0; i < rt->pp->nseg; ++i) {
			if (pc >= rt->pp->seg[i].lo && pc < rt->pp->seg[i].hi) note_miss(rt, c->exit_pc);
		}
		if ((pc >> 24) == 3u && thumb) gba_fread_probe(g, pc);   /* code on the stack: the flash read loop? */
	}
}

static int GBA_HOT(native_ready)(gba_t *g, uint32_t pc_t) {
	if (g->native_skip_pc && (pc_t & ~1u) == g->native_skip_pc) {
		g->native_skip_pc = 0;
		return 0;
	}
	return (pc_t & ~1u) != rt->pp->idle_pc && (pc_t & ~1u) != rt->pp->twait_pc &&
	       (pc_t & ~1u) != rt->pp->fprog_pc && (pc_t & ~1u) != rt->pp->mix_pc &&
	       gba_pp_lookup(rt->pp, rt->img, pc_t) != 0;
}

static int32_t GBA_HOT(rt_run)(gba_t *g, int32_t cycles) {
	for (;;) {
		g->want_native = 0;
		{
			GBA_PROF_BEGIN(GBA_PROF_INTERP);
			gba_cpu_run(g, cycles);
			GBA_PROF_END();
		}
		if (!g->want_native) break;
		enter_native(g, g->cpu.next_pc | ((g->cpu.cpsr & PSR_T) ? 1u : 0u));
	}
	return g->slice_len - g->run_budget;
}

/* ---------------------------------------------------------------- setup */
static void region(gba_rt_region_t *e, uint32_t ptab, uint32_t omask, uint32_t shift, uint32_t pmask) {
	e->ptab = ptab;
	e->omask = omask;
	e->sp = shift | pmask << 8;
	e->spare = 0;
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
			/* whole 64 KB pages (a short run of the fill inside the last one is data) */
			n = (n + GBA_RT_ROM_PAGE - 1) & ~(GBA_RT_ROM_PAGE - 1);
		}
		len[c] = n;
		if (n < GBA_ROM_CHUNK && fill[c] == 0) zero = GBA_RT_ROM_PAGE;
	}
	return zero;
}

void gba_rt_layout_init(gba_rt_layout_t *t) { memset(t, 0, sizeof(*t)); }

void gba_rt_layout_feed(gba_rt_layout_t *t, const uint8_t *p, uint32_t n) {
	while (n) {
		uint32_t c = t->pos / GBA_ROM_CHUNK, off = t->pos & (GBA_ROM_CHUNK - 1);
		uint32_t m = GBA_ROM_CHUNK - off < n ? GBA_ROM_CHUNK - off : n;
		if (c < 16) {
			/* the trailing run of this piece: p[j..m) all equal its last byte */
			uint8_t b = p[m - 1];
			uint32_t j = m - 1;
			while (j && p[j - 1] == b) --j;
			if (j) {
				t->run_start = off + j;
				t->run_byte = b;
			} else if (!off || b != t->run_byte) {
				t->run_start = off;
				t->run_byte = b;
			}   /* else the run goes on from the piece before */
			if (off + m == GBA_ROM_CHUNK) {   /* a whole chunk: gba_rt_rom_layout's trim and pages */
				t->len[c] = (t->run_start + GBA_RT_ROM_PAGE - 1) & ~(GBA_RT_ROM_PAGE - 1);
				t->fill[c] = t->run_byte;
			}
		}
		t->pos += m;
		p += m;
		n -= m;
	}
}

uint32_t gba_rt_layout_end(gba_rt_layout_t *t, uint32_t len[16], uint8_t fill[16]) {
	uint32_t c = t->pos / GBA_ROM_CHUNK, off = t->pos & (GBA_ROM_CHUNK - 1), zero = 0;
	if (c < 16 && off) {   /* a short last chunk: past the ROM is open bus, never via the map */
		t->len[c] = off;
		t->fill[c] = 0;
	}
	for (c = 0; c < 16; ++c) {
		len[c] = t->len[c];
		fill[c] = t->fill[c];
		if (len[c] < GBA_ROM_CHUNK && fill[c] == 0) zero = GBA_RT_ROM_PAGE;
	}
	return zero;
}

uint32_t gba_rt_entry(const gba_pp_hdr_t *pp, const uint8_t *img, int idx) {
	uint32_t off;
	memcpy(&off, img + pp->blob_off + 4u * (uint32_t) idx, 4);
	return pp->base + pp->blob_off + off;
}

void gba_rt_init(gba_rt_t *t, gba_t *g, const uint8_t *img, gba_rec_ctx_t *ctx, const gba_rt_addrs_t *a,
                 gba_rt_exec_fn exec) {
	const gba_pp_hdr_t *pp = (const gba_pp_hdr_t *) (const void *) img;
	memset(t, 0, sizeof(*t));
	t->g = g;
	t->pp = pp;
	t->img = img;
	t->ctx = ctx;
	t->exec = exec;
	memset(ctx, 0, sizeof(*ctx));
	ctx->slow = a->slow;
	ctx->disp_table = pp->base + pp->disp_off;
	ctx->disp_mask = pp->disp_slots - 1;

	/* guest RAM and video memory: each region is a page table in the context
	 * (addresses as the native code sees them) */
	const uint32_t cx = a->ctx;
#define PT(f) (cx + (uint32_t) offsetof(gba_rec_ctx_t, f))
	for (int i = 0; i < GBA_EWRAM_PAGES; ++i) ctx->pt_ewram[i] = a->ewram[i];
	ctx->pt_iwram = a->g + (uint32_t) offsetof(gba_t, iwram);
	ctx->pt_pal = a->g + (uint32_t) offsetof(gba_t, pal);
	ctx->pt_oam = a->g + (uint32_t) offsetof(gba_t, oam);
	for (uint32_t i = 0; i < 4; ++i)   /* 0x18000-0x1FFFF mirrors 0x10000-0x17FFF */
		ctx->pt_vram[i] = a->vram + 0x8000u * (i < 3 ? i : 2);
	gba_rt_region_t *tab[3] = { ctx->ld, ctx->st, ctx->st8 };
	for (int t3 = 0; t3 < 3; ++t3) {
		region(&tab[t3][2], PT(pt_ewram), GBA_EWRAM_PAGE - 1, GBA_EWRAM_PAGE_BITS, GBA_EWRAM_PAGES - 1);
		region(&tab[t3][3], PT(pt_iwram), GBA_IWRAM_SIZE - 1, 15, 0);
		if (tab[t3] == ctx->st8) continue;   /* byte stores to video memory have their own rules (gba_write8) */
		region(&tab[t3][5], PT(pt_pal), GBA_PAL_SIZE - 1, 10, 0);
		region(&tab[t3][6], PT(pt_vram), 0x7FFF, 15, 3);
		region(&tab[t3][7], PT(pt_oam), GBA_OAM_SIZE - 1, 10, 0);
	}
	/* ROM loads, in all three wait-state mirrors (the second 16 MB of each is
	 * open bus: slow path): 64 KB pages, each one of its chunk's stored pages
	 * or, past them, the shared page of the chunk's fill. A layout this can't
	 * express (a stored length that isn't whole pages, a missing chunk or fill
	 * page, a ROM that isn't 16 MB) leaves every ROM load on the slow path,
	 * which reads g->rom_map. */
	const gba_rom_map_t *m = g->rom_map;
	int rom_ok = g->rom_size == 16u * GBA_ROM_CHUNK;
	for (uint32_t c = 0; c < 16 && rom_ok; ++c) {
		uint32_t len = m->len[c], at = a->rom_chunk[c];
		if ((len & (GBA_RT_ROM_PAGE - 1)) || (len && !at)) rom_ok = 0;
		for (uint32_t p = 0; p < GBA_ROM_CHUNK / GBA_RT_ROM_PAGE && rom_ok; ++p) {
			uint32_t off = p * GBA_RT_ROM_PAGE;
			uint32_t e = off < len ? at + off : m->fill[c] == 0x00 ? a->zero : m->fill[c] == 0xFF ? a->ff : 0;
			if (!e) rom_ok = 0;
			ctx->pt_rom[c * (GBA_ROM_CHUNK / GBA_RT_ROM_PAGE) + p] = e;
		}
	}
	for (int r = 8; rom_ok && r <= 0xC; r += 2)
		region(&ctx->ld[r], PT(pt_rom), GBA_RT_ROM_PAGE - 1, GBA_RT_ROM_PAGE_BITS, 255);
#undef PT
	/* deferred PPU (gba.h): video memory only through gba_mem.c, which knows
	 * when a write must wait or go to a back copy (Emerald's go through DMA and
	 * the BIOS anyway) */
	if (g->ppu_defer) {
		for (int r = 5; r <= 7; ++r) ctx->ld[r].omask = ctx->st[r].omask = 0;
	}
	/* the GPIO bytes (0xC4-0xC9) live in chunk 0, which native loads read */
	t->rom_view = (ctx->ld[8].omask && m->len[0] >= 0xCA) ? (uint8_t *) (uintptr_t) m->ptr[0] : NULL;
	for (int i = 0; t->rom_view && i < 3; ++i) {
		t->gpio_orig[i] = (uint16_t) (t->rom_view[0xC4 + 2 * i] | (t->rom_view[0xC5 + 2 * i] << 8));
	}
	rt = t;
	gba_rt_attach(t, g);
}

void gba_rt_attach(gba_rt_t *t, gba_t *g) {
	g->n_ckpt_seg = (int) t->pp->nseg;
	for (uint32_t i = 0; i < t->pp->nseg; ++i) {
		g->ckpt_seg[i].lo = t->pp->seg[i].lo;
		g->ckpt_seg[i].hi = t->pp->seg[i].hi;
		g->ckpt_seg[i].bits = t->img + t->pp->seg[i].ckpt_off;
	}
	g->native_ready = native_ready;
	g->cpu_run = rt_run;
	rt = t;
}

/* GBA I/O registers, DMA, timers, IRQs, DirectSound FIFOs and the frame
 * scheduler. In-house code (GPLv3). See gba.h. */
#include "gba.h"
#include <string.h>

static const uint32_t timer_prescale[4] = { 1, 64, 256, 1024 };

/* cycles executed in the current CPU slice that the timers have not seen yet */
static void sync(gba_t *g) {
	int32_t done = g->slice_len - g->run_budget;
	if (done > g->slice_synced) {
		gba_timers_advance(g, (uint32_t) (done - g->slice_synced));
		g->slice_synced = done;
	}
}

static uint64_t now(const gba_t *g) {
	return g->cycles + (uint64_t) (g->slice_len - g->run_budget);
}

/* ---------------------------------------------------------------- IRQ */
void gba_irq_raise(gba_t *g, uint16_t bits) {
	gba_io16_set(g, REG_IF, gba_io16(g, REG_IF) | bits);
}

/* SRAM: the interpreter asks at every checkpoint, the runtime after every slow call */
int GBA_HOT(gba_irq_pending)(gba_t *g) {
	return (gba_io16(g, REG_IME) & 1) && (gba_io16(g, REG_IE) & gba_io16(g, REG_IF) & 0x3FFF);
}

/* ---------------------------------------------------------------- DirectSound */
static void fifo_reset(gba_t *g, int ch) {
	g->dsound.head[ch] = 0;
	g->dsound.count[ch] = 0;
}

static void fifo_push(gba_t *g, int ch, uint16_t v) {
	for (int i = 0; i < 2; ++i) {
		if (g->dsound.count[ch] < 32) {
			g->dsound.fifo[ch][(g->dsound.head[ch] + g->dsound.count[ch]) & 31] = (int8_t) (v >> (8 * i));
			++g->dsound.count[ch];
		}
	}
}

static void GBA_HOT(fifo_pop)(gba_t *g, int ch) {
	gba_apu_sync(g);  /* samples before this moment still hear the old latch */
	if (g->dsound.count[ch]) {
		g->dsound.latch[ch] = g->dsound.fifo[ch][g->dsound.head[ch]];
		g->dsound.head[ch] = (g->dsound.head[ch] + 1) & 31;
		--g->dsound.count[ch];
	}
	if (g->dsound.count[ch] <= 16) {
		/* refill: the DMA channel (1 or 2) in "special" timing aimed at this FIFO */
		uint32_t fifo = 0x040000A0u + 4u * (uint32_t) ch;
		for (int d = 1; d <= 2; ++d) {
			gba_dma_t *dm = &g->dma[d];
			if (dm->active && ((dm->cnt >> 12) & 3) == 3 && (dm->dst & ~3u) == fifo) {
				gba_dma_trigger(g, 0x10 | d);
			}
		}
	}
}

/* ---------------------------------------------------------------- DMA */
#ifdef GBA_HOST
void gba_host_dma_note(int ch, uint32_t src, uint32_t dst, uint32_t count, int word, int sctl, int dctl);   /* tools/gba_host */
#endif
static void dma_body(gba_t *g, int i);

/* A DMA between plain memory as blocks: what the unit loop below would leave,
 * without a read and a write call per unit. Sources EWRAM, IWRAM and ROM
 * (stored bytes only: not the cart's GPIO port, a chunk's fill tail or past
 * the end), incrementing or fixed (a fill); destinations EWRAM, IWRAM and VRAM
 * (gba_video_write_block: the deferred PPU's rules), incrementing. Anything
 * else -- I/O, palette, OAM, the save chip, decrementing, overlapping RAM --
 * returns 0 before touching anything, and the unit loop runs. Flash: once per
 * DMA. The big ones are Emerald clearing VRAM (96 KB at once, or 4 KB at a
 * time) and loading tiles and maps: up to ~24 ms a frame on the device as
 * single units, and the log of VRAM writes since VBlank overflowing into a
 * wait for core1 (run 34's worst frames). */
static int __attribute__((noinline)) dma_block(gba_t *g, uint32_t s, uint32_t t, uint32_t count, int word, int sctl,
                                               int dctl) {
	if ((sctl != 0 && sctl != 2) || (dctl != 0 && dctl != 3)) return 0;
	const uint32_t unit = word ? 4u : 2u, len = count * unit;
	s &= ~(unit - 1u);   /* (the unit loop aligns every unit; with a step of one unit, all alike) */
	t &= ~(unit - 1u);
	const uint32_t sr = s >> 24, dr = t >> 24;
	if (dr != 2 && dr != 3 && dr != 6) return 0;
	if ((t + len - 1u) >> 24 != dr) return 0;
	const int is_rom = sr >= 8 && sr <= 0xD;
	if (sr != 2 && sr != 3 && !is_rom) return 0;
	const uint32_t slen = sctl == 2 ? unit : len;
	if ((s + slen - 1u) >> 24 != sr) return 0;
	if (is_rom) {
		const uint32_t off = s & 0x1FFFFFFu;
		if (off + slen > g->rom_size || (off < 0xCAu && off + slen > 0xC4u)) return 0;   /* open bus, GPIO */
		for (uint32_t c = off >> 20; c <= (off + slen - 1u) >> 20; ++c) {   /* stored bytes only */
			const uint32_t end = (off + slen - 1u) >> 20 == c ? ((off + slen - 1u) & (GBA_ROM_CHUNK - 1u)) : GBA_ROM_CHUNK - 1u;
			if (end >= g->rom_map->len[c]) return 0;
		}
	}
	if (sctl == 0 && sr == dr && sr != 6) {   /* RAM to the same RAM: only if they can't overlap */
		const uint32_t m = sr == 2 ? 0x3FFFFu : 0x7FFFu, so = s & m, to = t & m;
		if (so + len > m + 1u || to + len > m + 1u || (so < to + len && to < so + len)) return 0;
	}
	uint32_t fill = 0;
	if (sctl == 2) fill = word ? gba_read32(g, s) : gba_read16(g, s);   /* (no side effects in these regions) */
	uint32_t left = len;
	while (left) {
		uint32_t k = left;
		const uint8_t *sp = NULL;
		if (sctl == 0) {
			uint32_t avail;
			if (sr == 2) {
				sp = gba_ewram_at(g, s);
				avail = GBA_EWRAM_PAGE - (s & (GBA_EWRAM_PAGE - 1u));
			} else if (sr == 3) {
				sp = g->iwram + (s & 0x7FFFu);
				avail = 0x8000u - (s & 0x7FFFu);
			} else {
				const uint32_t off = s & 0x1FFFFFFu, c = off >> 20, i = off & (GBA_ROM_CHUNK - 1u);
				sp = g->rom_map->ptr[c] + i;
				avail = g->rom_map->len[c] - i;
			}
			if (k > avail) k = avail;
		}
		uint8_t *dp = NULL;
		uint32_t voff = 0;
		if (dr == 2) {
			dp = gba_ewram_at(g, t);
			if (k > GBA_EWRAM_PAGE - (t & (GBA_EWRAM_PAGE - 1u))) k = GBA_EWRAM_PAGE - (t & (GBA_EWRAM_PAGE - 1u));
		} else if (dr == 3) {
			dp = g->iwram + (t & 0x7FFFu);
			if (k > 0x8000u - (t & 0x7FFFu)) k = 0x8000u - (t & 0x7FFFu);
		} else {
			const uint32_t a = t & 0x1FFFFu, edge = a < 0x18000u ? 0x18000u : 0x20000u;   /* vram_off's pieces */
			voff = a < 0x18000u ? a : a - 0x8000u;
			if (k > edge - a) k = edge - a;
		}
		if (dr == 6) {
			gba_video_write_block(g, voff, sp, fill, k, (int) unit);
		} else if (sp) {
			memcpy(dp, sp, k);
		} else if (word) {
			for (uint32_t i = 0; i < k; i += 4) memcpy(dp + i, &fill, 4);
		} else {
			const uint16_t h = (uint16_t) fill;
			for (uint32_t i = 0; i < k; i += 2) memcpy(dp + i, &h, 2);
		}
		if (sctl == 0) s += k;
		t += k;
		left -= k;
	}
	return 1;
}

/* In flash, not the code slice: core0 only, ~30 calls a frame. Its room went to
 * core1's picture code, which must never run from flash (docs/gba-emerald.md,
 * run 55: the red lines at map loads). */
static void __attribute__((noinline)) dma_run(gba_t *g, int i) {
	GBA_PROF_BEGIN(GBA_PROF_DMA);
	dma_body(g, i);
	GBA_PROF_END();
}

static void GBA_HOT(dma_body)(gba_t *g, int i) {
	gba_dma_t *d = &g->dma[i];
	uint16_t cnt = d->cnt;
	int timing = (cnt >> 12) & 3;
	int word = (cnt >> 10) & 1;
	int dctl = (cnt >> 5) & 3, sctl = (cnt >> 7) & 3;
	uint32_t count = d->count;
	int fifo = (timing == 3 && (i == 1 || i == 2));
	if (fifo) {
		word = 1;
		count = 4;
		dctl = 2;
	}
	int step = word ? 4 : 2;
	int32_t sstep = sctl == 0 ? step : sctl == 1 ? -step : 0;
	int32_t dstep = (dctl == 0 || dctl == 3) ? step : dctl == 1 ? -step : 0;
	uint32_t s = d->src, t = d->dst;
	if (!fifo && count >= 16u && dma_block(g, s, t, count, word, sctl, dctl)) {
		s += (uint32_t) sstep * count;
		t += (uint32_t) dstep * count;
	} else {
		for (uint32_t n = 0; n < count; ++n) {
			if (word) {
				gba_write32(g, t & ~3u, gba_read32(g, s & ~3u));
			} else {
				gba_write16(g, t & ~1u, gba_read16(g, s & ~1u));
			}
			s += (uint32_t) sstep;
			t += (uint32_t) dstep;
		}
	}
	g->dma_stall += count * 2 + 2;
#ifdef GBA_HOST
	gba_host_dma_note(i, d->src, d->dst, count, word, sctl, dctl);
#endif
	d->src = s;
	if (!fifo) {
		d->dst = t;
	}
	if (cnt & 0x4000) {
		gba_irq_raise(g, (uint16_t) (IRQ_DMA0 << i));
	}
	if ((cnt & 0x0200) && timing != 0) {
		/* repeat: reload the count (and the destination for mode 3) */
		uint32_t base = REG_DMA0SAD + 12u * (uint32_t) i;
		uint32_t c = gba_io16(g, base + 8);
		d->count = c ? c : (i == 3 ? 0x10000u : 0x4000u);
		if (dctl == 3) {
			d->dst = gba_io16(g, base + 4) | ((uint32_t) gba_io16(g, base + 6) << 16);
		}
	} else {
		d->active = 0;
		d->cnt &= 0x7FFF;
		gba_io16_set(g, REG_DMA0SAD + 12u * (uint32_t) i + 10, d->cnt);
	}
}

void gba_dma_trigger(gba_t *g, int timing) {
	if (timing & 0x10) { /* one specific FIFO channel */
		dma_run(g, timing & 3);
		return;
	}
	for (int i = 0; i < 4; ++i) {
		if (g->dma[i].active && ((g->dma[i].cnt >> 12) & 3) == timing) {
			dma_run(g, i);
		}
	}
}

static void dma_control_write(gba_t *g, int i, uint16_t v) {
	gba_dma_t *d = &g->dma[i];
	uint16_t old = d->cnt;
	uint32_t base = REG_DMA0SAD + 12u * (uint32_t) i;
	d->cnt = v;
	if ((v & 0x8000) && !(old & 0x8000)) {
		uint32_t src = gba_io16(g, base) | ((uint32_t) gba_io16(g, base + 2) << 16);
		uint32_t dst = gba_io16(g, base + 4) | ((uint32_t) gba_io16(g, base + 6) << 16);
		uint32_t c = gba_io16(g, base + 8);
		d->src = src & (i == 0 ? 0x07FFFFFFu : 0x0FFFFFFFu);
		d->dst = dst & (i == 3 ? 0x0FFFFFFFu : 0x07FFFFFFu);
		d->count = c ? (c & (i == 3 ? 0xFFFFu : 0x3FFFu)) : (i == 3 ? 0x10000u : 0x4000u);
		if (!d->count) {
			d->count = i == 3 ? 0x10000u : 0x4000u;
		}
		d->active = 1;
		if (((v >> 12) & 3) == 0) {
			dma_run(g, i);
		}
	} else if (!(v & 0x8000)) {
		d->active = 0;
	}
}

/* ---------------------------------------------------------------- timers */
static void timer_overflow(gba_t *g, int i);

static void GBA_HOT(timer_tick)(gba_t *g, int i, uint32_t ticks) {
	gba_timer_t *t = &g->timer[i];
	t->counter += ticks;
	while (t->counter >= 0x10000u) {
		t->counter = t->counter - 0x10000u + t->reload;
		timer_overflow(g, i);
	}
}

static void timer_overflow(gba_t *g, int i) {
	if (g->timer[i].cnt & 0x40) {
		gba_irq_raise(g, (uint16_t) (IRQ_TIMER0 << i));
	}
	uint16_t sc = gba_io16(g, REG_SOUNDCNT_H);
	if (i < 2) {
		if (((sc >> 10) & 1) == i) {
			fifo_pop(g, 0);
		}
		if (((sc >> 14) & 1) == i) {
			fifo_pop(g, 1);
		}
	}
	if (i < 3) {
		gba_timer_t *n = &g->timer[i + 1];
		if ((n->cnt & 0x84) == 0x84) { /* enabled + count-up */
			timer_tick(g, i + 1, 1);
		}
	}
}

void GBA_HOT(gba_timers_advance)(gba_t *g, uint32_t cycles) {
	for (int i = 0; i < 4; ++i) {
		gba_timer_t *t = &g->timer[i];
		if ((t->cnt & 0x80) && !(t->cnt & 0x04)) {
			uint32_t p = timer_prescale[t->cnt & 3];
			t->accum += cycles;
			uint32_t ticks = t->accum / p;
			t->accum -= ticks * p;
			if (ticks) {
				timer_tick(g, i, ticks);
			}
		}
	}
}

/* A timer's count right now, read without advancing anything (the native
 * code's fast timer read; budget = its run_budget). Exact: a slice ends at the
 * next timer event, so no overflow can be due mid-slice and the next sync
 * lands on the same state. 0 = use the full read: a count-up timer, or an
 * overflow the full path must process. */
/* (In flash: core0 only, 0 calls a frame in the field, ~110 at a map load:
 * its room in the code slice went to core1's PPU, run 57) */
int __attribute__((noinline)) gba_timer_peek(const gba_t *g, int i, int32_t budget, uint16_t *out) {
	const gba_timer_t *t = &g->timer[i];
	if (!(t->cnt & 0x80)) {
		*out = (uint16_t) t->counter;
		return 1;
	}
	if (t->cnt & 0x04) return 0;
	int32_t done = g->slice_len - budget;
	uint32_t unsynced = done > g->slice_synced ? (uint32_t) (done - g->slice_synced) : 0;
	uint32_t c = t->counter + (t->accum + unsynced) / timer_prescale[t->cnt & 3];
	if (c >= 0x10000u) return 0;
	*out = (uint16_t) c;
	return 1;
}

uint32_t GBA_HOT(gba_timers_next_event)(gba_t *g) {
	uint32_t best = 0xFFFFFFFFu;
	for (int i = 0; i < 4; ++i) {
		gba_timer_t *t = &g->timer[i];
		if ((t->cnt & 0x80) && !(t->cnt & 0x04)) {
			uint32_t p = timer_prescale[t->cnt & 3];
			uint32_t c = (0x10000u - t->counter) * p - t->accum;
			if (c < best) {
				best = c;
			}
		}
	}
	return best;
}

/* ---------------------------------------------------------------- registers */
static int32_t affine_ref(gba_t *g, uint32_t off) {
	uint32_t v = gba_io16(g, off) | ((uint32_t) gba_io16(g, off + 2) << 16);
	return (int32_t) (v << 4) >> 4;  /* 28-bit signed */
}

uint16_t gba_io_read16(gba_t *g, uint32_t off) {
	switch (off) {
	case REG_DISPSTAT: {
		uint16_t v = gba_io16(g, REG_DISPSTAT) & 0xFF38;
		if (g->vcount >= 160 && g->vcount < 227) {
			v |= 1;
		}
		if (now(g) - g->line_start >= GBA_CYCLES_HDRAW) {
			v |= 2;
		}
		if (g->vcount == (v >> 8)) {
			v |= 4;
		}
		return v;
	}
	case REG_VCOUNT:
		return g->vcount;
	case REG_TM0CNT_L: case REG_TM0CNT_L + 4: case REG_TM0CNT_L + 8: case REG_TM0CNT_L + 12:
		sync(g);
		return (uint16_t) g->timer[(off - REG_TM0CNT_L) >> 2].counter;
	case REG_KEYINPUT:
		return (uint16_t) (~g->keys & 0x3FF);
	case REG_SOUNDCNT_X:
	case 0x90: case 0x92: case 0x94: case 0x96: case 0x98: case 0x9A: case 0x9C: case 0x9E:
		return gba_apu_read(g, off);
	case REG_DMA0SAD + 10: case REG_DMA0SAD + 22: case REG_DMA0SAD + 34: case REG_DMA0SAD + 46:
		return g->dma[(off - REG_DMA0SAD) / 12].cnt;
	default:
		return gba_io16(g, off);
	}
}

void gba_io_write16(gba_t *g, uint32_t off, uint16_t v) {
	if (off >= 0x60 && off < 0xA0) {
		/* sound: render up to now with the old settings first */
		gba_apu_sync(g);
		if (off == REG_SOUNDCNT_H) {
			if (v & 0x0800) fifo_reset(g, 0);
			if (v & 0x8000) fifo_reset(g, 1);
			v &= 0x770F;
		}
		gba_io16_set(g, off, v);
		gba_apu_write(g, off, v);
		return;
	}
	switch (off) {
	case REG_DISPSTAT:
		gba_io16_set(g, off, (uint16_t) ((gba_io16(g, off) & 7) | (v & 0xFF38)));
		return;
	case REG_VCOUNT:
		return;
	case REG_BG2X: case REG_BG2X + 2: case REG_BG2Y: case REG_BG2Y + 2:
	case REG_BG3X: case REG_BG3X + 2: case REG_BG3Y: case REG_BG3Y + 2:
		gba_io16_set(g, off, v);
		/* writing a reference point reloads the internal one immediately */
		g->bg_ref_x[0] = affine_ref(g, REG_BG2X);
		g->bg_ref_y[0] = affine_ref(g, REG_BG2Y);
		g->bg_ref_x[1] = affine_ref(g, REG_BG3X);
		g->bg_ref_y[1] = affine_ref(g, REG_BG3Y);
		return;
	case REG_FIFO_A: case REG_FIFO_A + 2:
		fifo_push(g, 0, v);
		return;
	case REG_FIFO_B: case REG_FIFO_B + 2:
		fifo_push(g, 1, v);
		return;
	case REG_DMA0SAD + 10: case REG_DMA0SAD + 22: case REG_DMA0SAD + 34: case REG_DMA0SAD + 46: {
		int i = (int) ((off - REG_DMA0SAD) / 12);
		gba_io16_set(g, off, v);
		dma_control_write(g, i, v);
		return;
	}
	case REG_TM0CNT_L: case REG_TM0CNT_L + 4: case REG_TM0CNT_L + 8: case REG_TM0CNT_L + 12:
		sync(g);
		g->timer[(off - REG_TM0CNT_L) >> 2].reload = v;
		gba_io16_set(g, off, v);
		return;
	case REG_TM0CNT_L + 2: case REG_TM0CNT_L + 6: case REG_TM0CNT_L + 10: case REG_TM0CNT_L + 14: {
		sync(g);
		gba_timer_t *t = &g->timer[(off - REG_TM0CNT_L) >> 2];
		if ((v & 0x80) && !(t->cnt & 0x80)) {
			t->counter = t->reload;
			t->accum = 0;
		}
		t->cnt = v & 0xC7;
		gba_io16_set(g, off, t->cnt);
		/* a newly started timer may overflow before the current slice ends */
		if (g->run_budget > 0) {
			uint32_t ne = gba_timers_next_event(g);
			if ((uint32_t) g->run_budget > ne) {
				g->slice_len -= g->run_budget - (int32_t) ne;
				g->run_budget = (int32_t) ne;
			}
		}
		return;
	}
	case REG_IF:
		gba_io16_set(g, off, gba_io16(g, off) & (uint16_t) ~v);
		return;
	case REG_KEYINPUT:
		return;
	case REG_POSTFLG: /* POSTFLG (byte) + HALTCNT (byte) */
		g->io[REG_POSTFLG] = (uint8_t) v;
		if (!(v & 0x8000)) {
			g->cpu.halted = 1;
		}
		return;
	default:
		gba_io16_set(g, off, v);
		return;
	}
}

void gba_io_write8(gba_t *g, uint32_t off, uint8_t v) {
	if (off == REG_HALTCNT) {
		if (!(v & 0x80)) {
			g->cpu.halted = 1;
		}
		return;
	}
	if (off == REG_IF || off == REG_IF + 1) {
		uint16_t m = (uint16_t) (off & 1 ? v << 8 : v);
		gba_io16_set(g, REG_IF, gba_io16(g, REG_IF) & (uint16_t) ~m);
		return;
	}
	if (off >= REG_FIFO_A && off < REG_FIFO_B + 4) {
		int ch = off >= REG_FIFO_B;
		if (g->dsound.count[ch] < 32) {
			g->dsound.fifo[ch][(g->dsound.head[ch] + g->dsound.count[ch]) & 31] = (int8_t) v;
			++g->dsound.count[ch];
		}
		return;
	}
	uint32_t a = off & ~1u;
	uint16_t cur = gba_io16(g, a);
	uint16_t nv = off & 1 ? (uint16_t) ((cur & 0x00FF) | (v << 8)) : (uint16_t) ((cur & 0xFF00) | v);
	gba_io_write16(g, a, nv);
}

/* ---------------------------------------------------------------- scheduler */
/* Run the CPU for n cycles. An instruction (or a native block up to its next
 * checkpoint) can run past the end; that overshoot is carried into the next
 * call as debt instead of being forgiven, or the CPU would run fast. */
static void GBA_HOT(run_cycles)(gba_t *g, uint32_t n_in) {
	int64_t left = (int64_t) n_in - g->cycle_debt;
	g->cycle_debt = 0;
	while (left > 0) {
		uint32_t n = (uint32_t) left;
		uint32_t slice = n;
		uint32_t ne = gba_timers_next_event(g);
		if (ne < slice) {
			slice = ne ? ne : 1;
		}
		if (g->cpu.halted) {
			if (gba_io16(g, REG_IE) & gba_io16(g, REG_IF) & 0x3FFF) {
				g->cpu.halted = 0;
				continue;
			}
			g->cycles += slice;
			gba_timers_advance(g, slice);
			left -= slice;
			continue;
		}
		g->slice_len = (int32_t) slice;
		g->run_budget = (int32_t) slice;
		g->slice_synced = 0;
		g->dma_stall = 0;
		/* may be more than the slice: the overshoot becomes debt below */
		int32_t done = g->cpu_run ? g->cpu_run(g, (int32_t) slice) : gba_cpu_run(g, (int32_t) slice);
		if (done < 1) {
			done = 1;
		}
		uint32_t unsynced = (uint32_t) done - (uint32_t) g->slice_synced;
		g->slice_len = 0;
		g->run_budget = 0;
		g->slice_synced = 0;
		const uint32_t stall = g->dma_stall;
		g->cycles += (uint32_t) done + stall;
		gba_timers_advance(g, unsynced + stall);
		/* DMA those timers just started (FIFO refills: a slice ends at a timer
		 * event, so most do) is charged to left below, and must be to g->cycles
		 * too: the APU cuts its frames by g->cycles, and losing ~20-60 cycles a
		 * frame slid its frames ~30 lines off the real ones within 10 s -- the
		 * DirectSound latch froze at each frame's end, then jumped (a 60 Hz
		 * crackle) */
		g->cycles += g->dma_stall - stall;
		left -= (int64_t) done + g->dma_stall;
	}
	g->cycle_debt = (int32_t) -left;
}

/* ---------------------------------------------------------------- deferred PPU (gba.h) */
/* the worker: draw the next captured line (on the device: core1, from SRAM) */
int GBA_HOT(gba_ppu_defer_step)(gba_t *g) {
	gba_ppu_defer_t *d = __atomic_load_n(&g->ppu_defer, __ATOMIC_ACQUIRE);
	if (!d) return 0;   /* drawing at once right now (only switched with nothing pending) */
	uint32_t done = d->done_seq;
	if (done == __atomic_load_n(&d->cap_seq, __ATOMIC_ACQUIRE)) return 0;
	gba_ppu_draw_line(g, &d->line[done % GBA_H]);
	gba_ppu_defer_extras(g, &d->line[done % GBA_H]);   /* a tall frame's rows above / below (gba_ppu.c) */
	__atomic_store_n(&d->done_seq, done + 1, __ATOMIC_RELEASE);
	return 1;
}

/* gba.h: what core0 does while it waits for another core's lines */
void (*gba_ppu_wait)(void);

/* until every captured line is drawn */
static void GBA_HOT(ppu_drain)(gba_t *g) {
	gba_ppu_defer_t *d = g->ppu_defer;
	if (__atomic_load_n(&d->done_seq, __ATOMIC_ACQUIRE) == d->cap_seq) return;
	++d->waits;
	GBA_PROF_BEGIN(GBA_PROF_WAIT);
	if (d->external) {
		void (*const wait)(void) = gba_ppu_wait;
		while (__atomic_load_n(&d->done_seq, __ATOMIC_ACQUIRE) != d->cap_seq) {
			if (wait) wait();
		}
	} else {
		while (gba_ppu_defer_step(g)) {
		}
	}
	GBA_PROF_END();
}

/* len bytes at p: a copy of src, or (src NULL) unit-sized fill values. Flash:
 * only DMA blocks come here */
static void __attribute__((noinline)) vram_block_put(uint8_t *p, const uint8_t *src, uint32_t fill, uint32_t len, int unit) {
	if (src) {
		memcpy(p, src, len);
	} else if (unit == 4) {
		for (uint32_t i = 0; i < len; i += 4) memcpy(p + i, &fill, 4);
	} else {
		const uint16_t h = (uint16_t) fill;
		for (uint32_t i = 0; i < len; i += 2) memcpy(p + i, &h, 2);
	}
}

void gba_ppu_sync(gba_t *g);

/* gba.h. As len / unit gba_video_write calls would leave it: mid-frame, the
 * lines captured so far drawn first, then straight in (no line is captured in
 * between: a DMA is one step); from VBlank, straight in if the worker is done
 * and nothing is logged, else one range entry (a copy's bytes staged), else as
 * single writes (no stage, or it's full: they log until the log fills, then
 * the sync, as before). */
void gba_video_write_block(gba_t *g, uint32_t off, const uint8_t *src, uint32_t fill, uint32_t len, int unit) {
	gba_ppu_defer_t *d = g->ppu_defer;
	if (d) {
		if (!d->vblank) {
			ppu_drain(g);
		} else if (d->log_n || __atomic_load_n(&d->done_seq, __ATOMIC_ACQUIRE) != d->cap_seq) {
			const int fits = d->log_n + 2u <= GBA_PPU_LOG_MAX;
			if (fits && !src) {
				d->log_a[d->log_n] = off | GBA_PPU_LOG_RANGE | GBA_PPU_LOG_FILL | (unit == 4 ? 0x80000000u : 0);
				d->log_v[d->log_n++] = len;
				d->log_v[d->log_n++] = fill;
				return;
			}
			if (fits && d->stage && d->stage_used + len <= d->stage_cap) {
				memcpy(d->stage + d->stage_used, src, len);
				d->log_a[d->log_n] = off | GBA_PPU_LOG_RANGE | (unit == 4 ? 0x80000000u : 0);
				d->log_v[d->log_n++] = len;
				d->log_v[d->log_n++] = d->stage_used;
				d->stage_used += len;
				return;
			}
			for (uint32_t i = 0; i < len; i += (uint32_t) unit) {   /* single writes, as before */
				uint32_t v = 0;
				if (src) memcpy(&v, src + i, (size_t) unit);
				else v = fill;
				gba_video_write(g, 6, off + i, v, unit);
			}
			return;
		}
	}
	vram_block_put(g->vram + off, src, fill, len, unit);
}

/* In flash, not the code slice: core0 only, once a frame. Its room went to
 * core1's picture code, which must never run from flash (docs/gba-emerald.md,
 * run 55: the red lines at map loads). */
void __attribute__((noinline)) gba_ppu_sync(gba_t *g) {
	gba_ppu_defer_t *d = g->ppu_defer;
	if (!d) return;
	ppu_drain(g);
	if (d->vblank) {   /* the back copies are current from VBlank on */
		memcpy(g->pal, d->pal_back, GBA_PAL_SIZE);
		memcpy(g->oam, d->oam_back, GBA_OAM_SIZE);
		gba_ppu_oam_touch();
	}
	for (uint32_t i = 0; i < d->log_n; ++i) {
		uint32_t a = d->log_a[i], off = a & 0x1FFFF;
		if (a & GBA_PPU_LOG_RANGE) {   /* a DMA's block: two slots */
			const uint32_t len = d->log_v[i], v = d->log_v[++i];
			vram_block_put(g->vram + off, (a & GBA_PPU_LOG_FILL) ? NULL : d->stage + v, v, len, (a >> 31) ? 4 : 2);
			continue;
		}
		if (a >> 31) {
			memcpy(g->vram + off, &d->log_v[i], 4);
		} else {
			uint16_t h = (uint16_t) d->log_v[i];
			memcpy(g->vram + off, &h, 2);
		}
	}
	d->log_n = 0;
	d->stage_used = 0;
}

uint8_t *GBA_HOT(gba_video_read_ptr)(gba_t *g, uint32_t region, uint32_t off) {
	gba_ppu_defer_t *d = g->ppu_defer;
	if (region == 5) return (d->vblank ? d->pal_back : g->pal) + off;
	if (region == 7) return (d->vblank ? d->oam_back : g->oam) + off;
	if (d->log_n) gba_ppu_sync(g);   /* VRAM: the log first */
	return g->vram + off;
}

/* size 2 or 4, off aligned to it (the 8-bit write rules are applied before) */
void GBA_HOT(gba_video_write)(gba_t *g, uint32_t region, uint32_t off, uint32_t v, int size) {
	gba_ppu_defer_t *d = g->ppu_defer;
	uint8_t *p;
	if (!d->vblank) {
		ppu_drain(g);   /* mid-frame: the lines captured so far must not see it */
		p = (region == 5 ? g->pal : region == 7 ? g->oam : g->vram) + off;
		gba_ppu_oam_touch();   /* (OAM or not: mid-frame writes are rare, a spare rebuild costs nothing) */
	} else if (region != 6) {
		p = (region == 5 ? d->pal_back : d->oam_back) + off;
	} else if (!d->log_n && __atomic_load_n(&d->done_seq, __ATOMIC_ACQUIRE) == d->cap_seq) {
		p = g->vram + off;   /* the worker is done with the frame: straight in */
	} else if (d->log_n < GBA_PPU_LOG_MAX) {
		d->log_a[d->log_n] = off | (size == 4 ? 0x80000000u : 0);
		d->log_v[d->log_n++] = v;
		return;
	} else {
		++d->overflows;
		gba_ppu_sync(g);
		p = g->vram + off;
	}
	if (size == 4) {
		memcpy(p, &v, 4);
	} else {
		uint16_t h = (uint16_t) v;
		memcpy(p, &h, 2);
	}
}

static void set_vcount(gba_t *g, uint16_t line) {
	g->vcount = line;
	uint16_t ds = gba_io16(g, REG_DISPSTAT);
	if ((ds & 0x20) && line == (ds >> 8)) {
		gba_irq_raise(g, IRQ_VCOUNT);
	}
}

void GBA_HOT(gba_run_frame)(gba_t *g) {
	for (int line = 0; line < GBA_LINES; ++line) {
		g->line_start = g->cycles;
		set_vcount(g, (uint16_t) line);
		if (line == 0 && g->ppu_defer) {
			gba_ppu_defer_t *d = g->ppu_defer;
			d->skipping = d->skip_frame && d->vblank;   /* gba.h, "Frame skip" */
			if (d->skipping) {
				++d->skipped;
			} else {
				/* the new frame's lines see everything written since VBlank */
				gba_ppu_sync(g);
				d->vblank = 0;
			}
		}
		if (line == 160) {
			if (g->ppu_defer && !g->ppu_defer->skipping) {
				/* to the next frame: palette/OAM writes to back copies, VRAM to the log
				 * (a skipped frame is in VBlank mode already: its back copies are current) */
				gba_ppu_defer_t *d = g->ppu_defer;
				memcpy(d->pal_back, g->pal, GBA_PAL_SIZE);
				memcpy(d->oam_back, g->oam, GBA_OAM_SIZE);
				d->vblank = 1;
			}
			if (gba_io16(g, REG_DISPSTAT) & 0x08) {
				gba_irq_raise(g, IRQ_VBLANK);
			}
			gba_dma_trigger(g, 1);
			GBA_PROF_BEGIN(GBA_PROF_PPU);
			gba_ppu_vblank_latch(g);
			GBA_PROF_END();
		}
		run_cycles(g, GBA_CYCLES_HDRAW);
		if (line < 160) {
			GBA_PROF_BEGIN(GBA_PROF_PPU);
			if (g->ppu_defer) {   /* another core draws it: capture + publish (not when skipped) */
				gba_ppu_defer_t *d = g->ppu_defer;
				if (!d->skipping) {
					gba_ppu_capture_line(g, &d->line[d->cap_seq % GBA_H], line);
					__atomic_store_n(&d->cap_seq, d->cap_seq + 1, __ATOMIC_RELEASE);
				}
			} else if (gba_prof_now) { /* device benchmark: time spent drawing */
				uint32_t t0 = gba_prof_now();
				gba_ppu_render_line(g, line);
				gba_prof_ppu += gba_prof_now() - t0;
			} else {
				gba_ppu_render_line(g, line);
			}
			gba_ppu_affine_line_step(g);
			GBA_PROF_END();
		}
		if (gba_io16(g, REG_DISPSTAT) & 0x10) {
			gba_irq_raise(g, IRQ_HBLANK);
		}
		if (line < 160) {
			gba_dma_trigger(g, 2);
		}
		run_cycles(g, GBA_CYCLES_HBLANK);
	}
	gba_apu_end_frame(g);
	++g->frame;
}

uint32_t (*gba_prof_now)(void);
uint32_t gba_prof_ppu;
#if GBA_PROFILE
gba_prof_bucket_t gba_prof[GBA_PROF_N];
uint32_t gba_prof_cur, gba_prof_c0, gba_prof_a0, gba_prof_h0;
#endif

static gba_rom_map_t flat_map GBA_BSS(flat_map);              /* gba_reset's map of a flat ROM */
static const gba_rom_map_t *custom_map GBA_BSS(custom_map);   /* set by gba_set_rom_map each session */

void gba_set_memory(gba_t *g, const gba_memory_t *m) {
	memcpy(g->ewram, m->ewram, sizeof(g->ewram));
	g->flash = m->flash;
	g->vram = m->vram;
	g->bios = m->bios;
	g->frame_rows = m->frame_rows;
}

void gba_set_rom_map(gba_t *g, const gba_rom_map_t *map) {
	custom_map = map;
	g->rom_map = map;
}

void gba_reset(gba_t *g, const uint8_t *rom, uint32_t rom_size) {
	gba_ppu_defer_t *pd = g->ppu_defer;
	memset(g, 0, offsetof(gba_t, rom));
	memset(&g->dma, 0, sizeof(*g) - offsetof(gba_t, dma));
	g->ppu_defer = pd;
	if (pd) {   /* nothing captured, nothing deferred */
		pd->cap_seq = pd->done_seq = 0;
		pd->vblank = 0;
		pd->log_n = 0;
	}
	for (int i = 0; i < GBA_EWRAM_PAGES; ++i) memset(g->ewram[i], 0, GBA_EWRAM_PAGE);
	memset(g->vram, 0, GBA_VRAM_SIZE);
	memset(g->flash, 0xFF, GBA_FLASH_SIZE);
	g->rom = rom;
	g->rom_size = rom_size;
	if (!custom_map) {
		for (uint32_t c = 0; c < 16; ++c) {
			uint32_t lo = c * GBA_ROM_CHUNK;
			flat_map.ptr[c] = rom ? rom + lo : NULL;
			flat_map.len[c] = rom_size > lo ? (rom_size - lo < GBA_ROM_CHUNK ? rom_size - lo : GBA_ROM_CHUNK) : 0;
			flat_map.fill[c] = 0;   /* never read: past rom_size is open bus */
		}
	}
	g->rom_map = custom_map ? custom_map : &flat_map;
	gba_bios_init(g);
	gba_ppu_reset();
	gba_cpu_reset(g);
	gba_io16_set(g, REG_KEYINPUT, 0x3FF);
	g->rtc.status = 0x40;  /* 24-hour mode, no power-loss flag */
	gba_apu_reset(g, 738); /* the firmware's AUDIO_SAMPLES per frame (~44.08 kHz) */
}

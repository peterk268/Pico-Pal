/* GBA BIOS, high-level emulated. In-house code (GPLv3). See gba.h.
 *
 * No Nintendo BIOS code is used or needed. The BIOS image holds only the IRQ
 * entry/exit stubs below (six instructions of our own); every SWI the game
 * makes is emulated here in C. Emerald uses SWIs 0x00 01 02 05 06 08 0A 0B
 * 0C 0E 0F 11 12 14 15 25 2A (gen_recipe.py's linear sweep).
 */
#include "gba.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define CPU (g->cpu)
#define R (g->cpu.r)

#define BIOS_IF_ADDR 0x03007FF8u   /* the game's IRQ handler ORs handled bits here */

static int16_t sin_tab[256] GBA_BSS(sin_tab);   /* sin(2*pi*i/256) in 1.14 fixed point; built by gba_bios_init */

static void put32(gba_t *g, uint32_t a, uint32_t v) {
	g->bios[a] = (uint8_t) v;
	g->bios[a + 1] = (uint8_t) (v >> 8);
	g->bios[a + 2] = (uint8_t) (v >> 16);
	g->bios[a + 3] = (uint8_t) (v >> 24);
}

void gba_bios_init(gba_t *g) {
	memset(g->bios, 0, GBA_BIOS_SIZE);
	/* 0x18: IRQ vector */
	put32(g, BIOS_IRQ_VECTOR, 0xEA000042);          /* b 0x128 */
	/* 0x128: save the scratch registers and call the game's handler */
	put32(g, BIOS_IRQ_ENTRY + 0x0, 0xE92D500F);     /* stmfd sp!, {r0-r3, r12, lr} */
	put32(g, BIOS_IRQ_ENTRY + 0x4, 0xE3A00301);     /* mov r0, #0x04000000 */
	put32(g, BIOS_IRQ_ENTRY + 0x8, 0xE28FE000);     /* add lr, pc, #0  (lr = 0x138) */
	put32(g, BIOS_IRQ_ENTRY + 0xC, 0xE510F004);     /* ldr pc, [r0, #-4]  ([0x03007FFC]) */
	/* 0x138: return from the IRQ */
	put32(g, BIOS_IRQ_RETURN + 0x0, 0xE8BD500F);    /* ldmfd sp!, {r0-r3, r12, lr} */
	put32(g, BIOS_IRQ_RETURN + 0x4, 0xE25EF004);    /* subs pc, lr, #4 */
	for (int i = 0; i < 256; ++i) {
		sin_tab[i] = (int16_t) lrint(sin(i * 6.283185307179586 / 256.0) * 16384.0);
	}
}

/* ---------------------------------------------------------------- helpers */
static uint32_t isqrt(uint32_t v) {
	uint32_t r = 0, bit = 1u << 30;
	while (bit > v) {
		bit >>= 2;
	}
	while (bit) {
		if (v >= r + bit) {
			v -= r + bit;
			r = (r >> 1) + bit;
		} else {
			r >>= 1;
		}
		bit >>= 2;
	}
	return r;
}

static int32_t arctan(int32_t i) {
	int32_t a = -((i * i) >> 14);
	int32_t b = ((0xA9 * a) >> 14) + 0x390;
	b = ((b * a) >> 14) + 0x91C;
	b = ((b * a) >> 14) + 0xFB6;
	b = ((b * a) >> 14) + 0x16AA;
	b = ((b * a) >> 14) + 0x2081;
	b = ((b * a) >> 14) + 0x3651;
	b = ((b * a) >> 14) + 0xA2F9;
	return (i * b) >> 16;
}

static uint32_t arctan2(int32_t x, int32_t y) {
	if (!y) {
		return x >= 0 ? 0 : 0x8000;
	}
	if (!x) {
		return y >= 0 ? 0x4000 : 0xC000;
	}
	if (y >= 0) {
		if (x >= 0) {
			if (x >= y) {
				return (uint32_t) arctan((y << 14) / x);
			}
		} else if (-x >= y) {
			return (uint32_t) (arctan((y << 14) / x) + 0x8000);
		}
		return (uint32_t) (0x4000 - arctan((x << 14) / y));
	}
	if (x <= 0) {
		if (-x > -y) {
			return (uint32_t) (arctan((y << 14) / x) + 0x8000);
		}
	} else if (x >= -y) {
		return (uint32_t) (arctan((y << 14) / x) + 0x10000) & 0xFFFF;
	}
	return (uint32_t) (0xC000 - arctan((x << 14) / y));
}

/* The decompressors stream their output: nothing is allocated. They used to
 * malloc the whole output (up to 256 KB), unchecked; on the device the heap
 * is full during a game, the 16 KB map tilesets got NULL, and the boot ROM's
 * bytes were drawn as the grass (docs/gba-emerald.md, run 7). LZ77 looks back
 * at most 4 KB, so a 4 KB window of the output is all it keeps.
 * The guest sees the same writes in the same order as the buffered version:
 * 16-bit units when dst is even (VRAM-safe), the odd last byte -- or every
 * byte when dst is odd -- on its own (halfword read-modify-write for VRAM). */
#define BIOS_WIN 0x1000u
static uint8_t bios_win[BIOS_WIN] GBA_BSS(bios_win);

/* ---------------------------------------------------------------- fast paths
 * (run 58) The decompressors and CpuSet / CpuFastSet read and write guest
 * memory through pointers where it is plain memory -- ROM (past the GPIO bytes,
 * inside the stored ROM), EWRAM, IWRAM -- instead of a call into gba_mem.c and
 * a region switch per unit: the same values, read and written in the same
 * order and units, and those regions have no side effects, so the guest sees
 * exactly what the old path gave it. Everything else -- video memory (the
 * deferred PPU's rules), I/O, the save chip, open bus, a chunk's fill, the
 * BIOS -- takes gba_read8 / gba_write16 as before. A span stops at a ROM
 * chunk's end, an EWRAM page's, the IWRAM mirror's. A load moves ~100 KB
 * through these (an LZ77'd tileset, fills, OAM copies; docs/gba-emerald.md). */
static const uint8_t *src_span(gba_t *g, uint32_t a, uint32_t *n) {
	switch (a >> 24) {
	case 0x2:
		*n = GBA_EWRAM_PAGE - (a & (GBA_EWRAM_PAGE - 1u));
		return gba_ewram_at(g, a);
	case 0x3:
		*n = 0x8000u - (a & 0x7FFFu);
		return g->iwram + (a & 0x7FFFu);
	case 0x8: case 0x9: case 0xA: case 0xB: case 0xC: case 0xD: {
		const uint32_t off = a & 0x1FFFFFFu, c = off >> 20, i = off & (GBA_ROM_CHUNK - 1u);
		const gba_rom_map_t *m = g->rom_map;
		if (off < 0x100u || off >= g->rom_size || i >= m->len[c] || !m->ptr[c]) return NULL;   /* GPIO, open bus, fill */
		const uint32_t to_end = g->rom_size - off, in_chunk = m->len[c] - i;
		*n = in_chunk < to_end ? in_chunk : to_end;
		return m->ptr[c] + i;
	}
	default:
		return NULL;
	}
}
static uint8_t *dst_span(gba_t *g, uint32_t a, uint32_t *n) {
	switch (a >> 24) {
	case 0x2:
		*n = GBA_EWRAM_PAGE - (a & (GBA_EWRAM_PAGE - 1u));
		return gba_ewram_at(g, a);
	case 0x3:
		*n = 0x8000u - (a & 0x7FFFu);
		return g->iwram + (a & 0x7FFFu);
	default:
		return NULL;
	}
}

/* the compressed stream, a byte at a time */
typedef struct {
	gba_t *g;
	uint32_t a, n;   /* the next byte's address; bytes left at p */
	const uint8_t *p;
} bios_in_t;
static inline uint8_t in_byte(bios_in_t *r) {
	if (!r->n && !(r->p = src_span(r->g, r->a, &r->n))) {
		r->n = 0;
		return gba_read8(r->g, r->a++);
	}
	r->n--;
	r->a++;
	return *r->p++;
}

/* The decompressors stream their output: nothing is allocated. They used to
 * malloc the whole output (up to 256 KB), unchecked; on the device the heap
 * is full during a game, the 16 KB map tilesets got NULL, and the boot ROM's
 * bytes were drawn as the grass (docs/gba-emerald.md, run 7). LZ77 looks back
 * at most 4 KB, so a 4 KB window of the output is all it keeps.
 * The guest sees the same writes in the same order as the buffered version:
 * 16-bit units when dst is even (VRAM-safe), the odd last byte -- or every
 * byte when dst is odd -- on its own (halfword read-modify-write for VRAM). */
typedef struct {
	gba_t   *g;
	uint32_t dst, n;   /* n = bytes written to the guest so far */
	int      vram16;
	int      pend;     /* dst even: a low byte waiting for its high byte */
	uint8_t  lo;
	uint8_t *wp;       /* plain memory at dst + n, wn bytes of it (else the slow path) */
	uint32_t wn;
} bios_out_t;

static void out_one(bios_out_t *w, uint8_t b) {
	uint32_t a = w->dst + w->n++;
	if (w->vram16) {
		uint32_t h = a & ~1u;
		uint16_t old = gba_read16(w->g, h);
		gba_write16(w->g, h, a & 1 ? (uint16_t) ((old & 0x00FF) | (b << 8)) : (uint16_t) ((old & 0xFF00) | b));
	} else {
		uint32_t n;
		uint8_t *p = dst_span(w->g, a, &n);
		if (p) *p = b;
		else gba_write8(w->g, a, b);
	}
	w->wn = 0;   /* (dst + n moved on by one: find the span again) */
}

static inline void out_byte(bios_out_t *w, uint8_t b) {
	if (w->dst & 1) {
		out_one(w, b);
	} else if (!w->pend) {
		w->lo = b;
		w->pend = 1;
	} else {
		const uint16_t h = (uint16_t) (w->lo | (b << 8));
		if (w->wn < 2u) {   /* (dst + n is even here: a halfword never straddles a span) */
			w->wp = dst_span(w->g, w->dst + w->n, &w->wn);
			if (!w->wp) w->wn = 0;
		}
		if (w->wn >= 2u) {
			memcpy(w->wp, &h, 2);
			w->wp += 2;
			w->wn -= 2;
		} else {
			gba_write16(w->g, w->dst + w->n, h);
		}
		w->n += 2;
		w->pend = 0;
	}
}

static void out_end(bios_out_t *w) {
	if (w->pend) {
		w->pend = 0;
		out_one(w, w->lo);
	}
}

static uint32_t lz77(gba_t *g, uint32_t src, uint32_t dst, int vram16) {
	uint32_t hdr = gba_read32(g, src & ~3u);
	uint32_t size = hdr >> 8;
	if (size == 0) {
		/* a no-op on hardware. Emerald does this on purpose-free paths, e.g. the
		 * battle intro "decompresses" the uncompressed gTrainerBackPic_Brendan */
		return 0;
	}
	if ((hdr & 0xF0) != 0x10 || size > 0x40000) {
		gba_host_log("LZ77 bad header %08x at %08x\n", hdr, src);
		return 0;
	}
	bios_out_t w = { g, dst, 0, vram16, 0, 0, NULL, 0 };
	bios_in_t r = { g, src + 4, 0, NULL };
	uint32_t o = 0;
	while (o < size) {
		uint8_t flags = in_byte(&r);
		for (int b = 0; b < 8 && o < size; ++b, flags <<= 1) {
			if (flags & 0x80) {
				uint8_t b0 = in_byte(&r), b1 = in_byte(&r);
				uint32_t len = (uint32_t) (b0 >> 4) + 3;
				uint32_t disp = (((uint32_t) (b0 & 0xF) << 8) | b1) + 1;   /* 1..4096 */
				for (uint32_t k = 0; k < len && o < size; ++k, ++o) {
					/* read before the write: at disp 4096 they share a slot */
					uint8_t v = o >= disp ? bios_win[(o - disp) & (BIOS_WIN - 1)] : 0;
					bios_win[o & (BIOS_WIN - 1)] = v;
					out_byte(&w, v);
				}
			} else {
				uint8_t v = in_byte(&r);
				bios_win[o++ & (BIOS_WIN - 1)] = v;
				out_byte(&w, v);
			}
		}
	}
	out_end(&w);
	return size;
}

static uint32_t rl(gba_t *g, uint32_t src, uint32_t dst, int vram16) {
	uint32_t hdr = gba_read32(g, src & ~3u);
	uint32_t size = hdr >> 8;
	if ((hdr & 0xF0) != 0x30 || size == 0 || size > 0x40000) {
		gba_host_log("RL bad header %08x at %08x\n", hdr, src);
		return 0;
	}
	bios_out_t w = { g, dst, 0, vram16, 0, 0, NULL, 0 };
	bios_in_t r = { g, src + 4, 0, NULL };
	uint32_t o = 0;
	while (o < size) {
		uint8_t f = in_byte(&r);
		if (f & 0x80) {
			uint32_t len = (uint32_t) (f & 0x7F) + 3;
			uint8_t v = in_byte(&r);
			for (uint32_t k = 0; k < len && o < size; ++k, ++o) {
				out_byte(&w, v);
			}
		} else {
			uint32_t len = (uint32_t) (f & 0x7F) + 1;
			for (uint32_t k = 0; k < len && o < size; ++k, ++o) {
				out_byte(&w, in_byte(&r));
			}
		}
	}
	out_end(&w);
	return size;
}

/* count units of 2 or 4 bytes from src (or the value at src, fill) to dst,
 * ascending, a unit at a time (an overlap copies as the BIOS's loop does):
 * plain memory a span at a time, anything else through gba_mem.c */
static void set_units(gba_t *g, uint32_t src, uint32_t dst, uint32_t count, int fill, uint32_t unit) {
	const uint32_t v = unit == 4 ? gba_read32(g, src) : gba_read16(g, src);
	uint32_t i = 0;
	/* not plain memory at one end (OAM: the game's 1 KB copy every frame;
	 * video, I/O): the old loop throughout, no span looked up per unit */
	const uint32_t dr = dst >> 24, sr = src >> 24;
	if ((dr != 2 && dr != 3) || (!fill && sr != 2 && sr != 3 && (sr < 8 || sr > 0xD))) {
		for (; i < count; ++i) {
			const uint32_t x = fill ? v : unit == 4 ? gba_read32(g, src + 4 * i) : gba_read16(g, src + 2 * i);
			if (unit == 4) gba_write32(g, dst + 4 * i, x);
			else gba_write16(g, dst + 2 * i, (uint16_t) x);
		}
		return;
	}
	while (i < count) {
		uint32_t dn = 0, sn = ~0u;
		uint8_t *d = dst_span(g, dst + unit * i, &dn);
		const uint8_t *s = (d && !fill) ? src_span(g, src + unit * i, &sn) : NULL;
		uint32_t k = d && (fill || s) ? (dn < sn ? dn : sn) / unit : 0;
		if (k > count - i) k = count - i;
		if (!k) {   /* one unit the old way */
			const uint32_t x = fill ? v : unit == 4 ? gba_read32(g, src + 4 * i) : gba_read16(g, src + 2 * i);
			if (unit == 4) gba_write32(g, dst + 4 * i, x);
			else gba_write16(g, dst + 2 * i, (uint16_t) x);
			++i;
			continue;
		}
		if (unit == 4) {
			if (fill) for (uint32_t j = 0; j < k; ++j) memcpy(d + 4 * j, &v, 4);
			else for (uint32_t j = 0; j < k; ++j) { uint32_t x; memcpy(&x, s + 4 * j, 4); memcpy(d + 4 * j, &x, 4); }
		} else {
			const uint16_t v16 = (uint16_t) v;
			if (fill) for (uint32_t j = 0; j < k; ++j) memcpy(d + 2 * j, &v16, 2);
			else for (uint32_t j = 0; j < k; ++j) { uint16_t x; memcpy(&x, s + 2 * j, 2); memcpy(d + 2 * j, &x, 2); }
		}
		i += k;
	}
}

static uint32_t cpu_set(gba_t *g, uint32_t src, uint32_t dst, uint32_t ctl) {
	uint32_t count = ctl & 0x1FFFFF;
	int fill = (ctl >> 24) & 1;
	if (ctl & (1u << 26)) set_units(g, src & ~3u, dst & ~3u, count, fill, 4);
	else set_units(g, src & ~1u, dst & ~1u, count, fill, 2);
	return count;
}

static uint32_t cpu_fast_set(gba_t *g, uint32_t src, uint32_t dst, uint32_t ctl) {
	uint32_t count = ((ctl & 0x1FFFFF) + 7) & ~7u;
	set_units(g, src & ~3u, dst & ~3u, count, (ctl >> 24) & 1, 4);
	return count;
}

static void bg_affine_set(gba_t *g, uint32_t src, uint32_t dst, uint32_t n) {
	for (uint32_t i = 0; i < n; ++i, src += 20, dst += 16) {
		int32_t ox = (int32_t) gba_read32(g, src), oy = (int32_t) gba_read32(g, src + 4);
		int32_t cx = (int16_t) gba_read16(g, src + 8), cy = (int16_t) gba_read16(g, src + 10);
		int32_t sx = (int16_t) gba_read16(g, src + 12), sy = (int16_t) gba_read16(g, src + 14);
		uint32_t th = gba_read16(g, src + 16) >> 8;
		int32_t sn = sin_tab[th], cs = sin_tab[(th + 64) & 255];
		int32_t pa = (sx * cs) >> 14, pb = -((sx * sn) >> 14);
		int32_t pc = (sy * sn) >> 14, pd = (sy * cs) >> 14;
		gba_write16(g, dst, (uint16_t) pa);
		gba_write16(g, dst + 2, (uint16_t) pb);
		gba_write16(g, dst + 4, (uint16_t) pc);
		gba_write16(g, dst + 6, (uint16_t) pd);
		gba_write32(g, dst + 8, (uint32_t) (ox - (pa * cx + pb * cy)));
		gba_write32(g, dst + 12, (uint32_t) (oy - (pc * cx + pd * cy)));
	}
}

static void obj_affine_set(gba_t *g, uint32_t src, uint32_t dst, uint32_t n, uint32_t stride) {
	for (uint32_t i = 0; i < n; ++i, src += 8) {
		int32_t sx = (int16_t) gba_read16(g, src), sy = (int16_t) gba_read16(g, src + 2);
		uint32_t th = gba_read16(g, src + 4) >> 8;
		int32_t sn = sin_tab[th], cs = sin_tab[(th + 64) & 255];
		gba_write16(g, dst, (uint16_t) ((sx * cs) >> 14));
		gba_write16(g, dst + stride, (uint16_t) (-((sx * sn) >> 14)));
		gba_write16(g, dst + 2 * stride, (uint16_t) ((sy * sn) >> 14));
		gba_write16(g, dst + 3 * stride, (uint16_t) ((sy * cs) >> 14));
		dst += 4 * stride;
	}
}

static void register_ram_reset(gba_t *g, uint32_t f) {
	for (int i = 0; (f & 0x01) && i < GBA_EWRAM_PAGES; ++i) memset(g->ewram[i], 0, GBA_EWRAM_PAGE);
	if (f & 0x02) memset(g->iwram, 0, sizeof(g->iwram) - 0x200);
	gba_ppu_sync(g);   /* deferred PPU: all drawn and applied, so video memory clears in place */
	if (f & 0x04) memset(g->pal, 0, sizeof(g->pal));
	if (f & 0x08) memset(g->vram, 0, GBA_VRAM_SIZE);
	if (f & 0x10) {
		memset(g->oam, 0, sizeof(g->oam));
		gba_ppu_oam_touch();
	}
	if (g->ppu_defer && g->ppu_defer->vblank) {   /* ...and the copies core0 sees until the next frame */
		if (f & 0x04) memset(g->ppu_defer->pal_back, 0, GBA_PAL_SIZE);
		if (f & 0x10) memset(g->ppu_defer->oam_back, 0, GBA_OAM_SIZE);
	}
	if (f & 0x80) {
		/* display, BG, window, blend and DMA/timer registers */
		for (uint32_t off = 0; off < 0x60; off += 2) {
			gba_io_write16(g, off, 0);
		}
		gba_io_write16(g, REG_DISPCNT, 0x0080);
		gba_io_write16(g, 0x20, 0x100);  /* BG2PA */
		gba_io_write16(g, 0x26, 0x100);  /* BG2PD */
		gba_io_write16(g, 0x30, 0x100);  /* BG3PA */
		gba_io_write16(g, 0x36, 0x100);  /* BG3PD */
	}
}

static void soft_reset(gba_t *g) {
	uint8_t to_ram = g->iwram[0x7FFA];
	memset(g->iwram + 0x7E00, 0, 0x200);
	CPU.bank_r13[2] = 0x03007FA0;
	CPU.bank_r13[3] = 0x03007FE0;
	CPU.bank_r14[2] = CPU.bank_r14[3] = 0;
	CPU.bank_spsr[2] = CPU.bank_spsr[3] = 0;
	gba_cpu_set_mode(g, MODE_SYS);
	CPU.cpsr = MODE_SYS;
	R[13] = 0x03007F00;
	R[14] = 0;
	for (int i = 0; i < 13; ++i) {
		R[i] = 0;
	}
	CPU.next_pc = to_ram ? 0x02000000 : 0x08000000;
}

/* ---------------------------------------------------------------- dispatch */
static int bios_swi(gba_t *g, uint32_t num, int thumb);
int gba_bios_swi(gba_t *g, uint32_t num, int thumb) {
	GBA_PROF_BEGIN(GBA_PROF_BIOS);
	int r = bios_swi(g, num, thumb);
	GBA_PROF_END();
	return r;
}

static int bios_swi(gba_t *g, uint32_t num, int thumb) {
	if (num < 64) {
		++g->swi_count[num];
	}
	switch (num) {
	case 0x00:
		soft_reset(g);
		return 20;
	case 0x01:
		register_ram_reset(g, R[0]);
		return 200;
	case 0x02:
		CPU.halted = 1;
		return 0;
	case 0x03: /* Stop: treat as Halt */
		CPU.halted = 1;
		return 0;
	case 0x04:
	case 0x05: {
		uint16_t mask = num == 5 ? IRQ_VBLANK : (uint16_t) R[1];
		int discard = num == 5 ? 1 : (int) (R[0] & 1);
		gba_io16_set(g, REG_IME, 1);
		if (!CPU.intr_wait && discard) {
			gba_write16(g, BIOS_IF_ADDR, gba_read16(g, BIOS_IF_ADDR) & (uint16_t) ~mask);
		}
		uint16_t f = gba_read16(g, BIOS_IF_ADDR);
		if (f & mask) {
			gba_write16(g, BIOS_IF_ADDR, f & (uint16_t) ~mask);
			CPU.intr_wait = 0;
			return 0;
		}
		/* halt, then run this SWI again after the IRQ handler returns */
		CPU.intr_wait = 1;
		CPU.halted = 1;
		CPU.next_pc -= thumb ? 2 : 4;
		return 0;
	}
	case 0x06:
	case 0x07: {
		int32_t n = (int32_t) (num == 6 ? R[0] : R[1]), d = (int32_t) (num == 6 ? R[1] : R[0]);
		if (d == 0) {
			gba_host_log("BIOS Div by zero\n");
			R[0] = n < 0 ? 0xFFFFFFFFu : 1;
			R[1] = (uint32_t) n;
			R[3] = 1;
			return 20;
		}
		if (n == INT32_MIN && d == -1) {
			R[0] = (uint32_t) INT32_MIN;
			R[1] = 0;
			R[3] = (uint32_t) INT32_MIN;
			return 20;
		}
		int32_t q = n / d, r = n % d;
		R[0] = (uint32_t) q;
		R[1] = (uint32_t) r;
		R[3] = (uint32_t) (q < 0 ? -q : q);
		return 40;
	}
	case 0x08:
		R[0] = isqrt(R[0]);
		return 40;
	case 0x09:
		R[0] = (uint32_t) arctan((int16_t) R[0]) & 0xFFFF;
		return 40;
	case 0x0A:
		R[0] = arctan2((int16_t) R[0], (int16_t) R[1]);
		return 60;
	case 0x0B:
		return (int) cpu_set(g, R[0], R[1], R[2]) * 2 + 10;
	case 0x0C:
		return (int) cpu_fast_set(g, R[0], R[1], R[2]) + 10;
	case 0x0E:
		bg_affine_set(g, R[0], R[1], R[2]);
		return 40 * (int) R[2] + 10;
	case 0x0F:
		obj_affine_set(g, R[0], R[1], R[2], R[3]);
		return 30 * (int) R[2] + 10;
	case 0x11:
	case 0x12:
		return (int) lz77(g, R[0], R[1], num == 0x12) * 2 + 20;
	case 0x14:
	case 0x15:
		return (int) rl(g, R[0], R[1], num == 0x15) * 2 + 20;
	case 0x25: /* MultiBoot: no link partner */
		R[0] = 1;
		return 10;
	case 0x2A: /* SoundGetJumpList: not used for playback by Emerald */
		return 10;
	default:
		gba_host_log("unhandled SWI %02x at %08x\n", num, CPU.next_pc - (thumb ? 2 : 4));
		return 10;
	}
}

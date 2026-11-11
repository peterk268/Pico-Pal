/*
 * nes_ppu.c -- the NES PPU: registers and a scanline renderer. RP2350-GBC, GPLv3.
 *
 * Register behaviour ($2000-$2007, OAM DMA, the v/t/x/w scroll registers)
 * follows agnes (MIT, Copyright (c) 2022 Krzysztof Gabis, ext/agnes). The
 * renderer is ours: agnes stepped the PPU one dot at a time (89k calls a
 * frame, every fetch through the mapper); here a whole line is drawn at once,
 * at the start of the line, from the scroll state the PPU has then:
 *
 *  - background: 33 tile fetches from the page tables, each tile's 8 pixels
 *    decoded at once (bit-spreading table, two words), copied out at fine X;
 *  - sprites: up to 8 per line (overflow flag past that), painted onto the line
 *    in REVERSE OAM order -- a lower sprite then always wins, and a lower
 *    behind-background sprite over opaque background puts the background back,
 *    which is the hardware's sprite-priority quirk;
 *  - sprite 0 hit: found while painting sprite 0 (last), returned as the dot it
 *    happens on; the frame loop sets the flag when the CPU reaches that dot.
 *
 * Raster effects that change scroll in the middle of a visible line are not
 * seen until the next line (writes in horizontal blank -- what games do --
 * are exact). Output pixels are palette RAM indices: 0 = backdrop, 1-15
 * background, 0x11-0x1F sprites.
 */
#include "nes_internal.h"

/* expand[b][h]: the 4 pixels of half h (0 = left) of pattern byte b, one byte
   each (0/1), leftmost pixel in the lowest byte. rev[b]: b bit-reversed. */
static uint32_t expand[256][2] NES_BSS(nes_ppu_expand);
static uint8_t  rev[256] NES_BSS(nes_ppu_rev);
static uint32_t bgrow[66] NES_BSS(nes_ppu_bgrow);   /* 33 tiles x 8 pixels */
int32_t nes_vbl_dot NES_BSS(nes_vbl_dot);

void nes_ppu_reset(void)
{
	for (int b = 0; b < 256; b++) {
		uint32_t h0 = 0, h1 = 0;
		for (int k = 0; k < 4; k++) {
			h0 |= (uint32_t)((b >> (7 - k)) & 1) << (8 * k);
			h1 |= (uint32_t)((b >> (3 - k)) & 1) << (8 * k);
		}
		expand[b][0] = h0;
		expand[b][1] = h1;
		uint8_t r = 0;
		for (int k = 0; k < 8; k++) if (b & (1 << k)) r |= (uint8_t)(0x80 >> k);
		rev[b] = r;
	}
	nes.v = nes.t = 0;
	nes.fine_x = nes.w = 0;
	nes.ctrl = nes.mask = 0;
	nes.status = 0;
	nes_vbl_dot = 0;
	nes.oam_addr = 0;
	nes.data_buf = 0;
	nes.odd_frame = 0;
}

/* ---- PPU memory --------------------------------------------------------- */
static inline unsigned pal_index(uint16_t addr)
{
	unsigned i = addr & 0x1F;
	if ((i & 0x13) == 0x10) i &= 0x0F;   /* $3F10/14/18/1C mirror $3F00/04/08/0C */
	return i;
}

static uint8_t NES_HOT(ppu_mem_read)(uint16_t addr)
{
	addr &= 0x3FFF;
	if (addr < 0x2000) return nes_map.chr[addr >> 10][addr & 0x3FF];
	if (addr < 0x3F00) return nes_map.nt[(addr >> 10) & 3][addr & 0x3FF];
	return nes.palette[pal_index(addr)];
}

static void NES_HOT(ppu_mem_write)(uint16_t addr, uint8_t val)
{
	addr &= 0x3FFF;
	if (addr < 0x2000) {
		if (nes_map.chr_writable) nes_map.chr[addr >> 10][addr & 0x3FF] = val;
	} else if (addr < 0x3F00) {
		nes_map.nt[(addr >> 10) & 3][addr & 0x3FF] = val;
	} else {
		const unsigned i = pal_index(addr);
		if (nes.palette[i] != (val & 0x3F)) {
			nes.palette[i] = val & 0x3F;
			nes_palette_dirty();
		}
	}
}

/* ---- Registers ---------------------------------------------------------- */
uint8_t NES_HOT(nes_ppu_read)(uint16_t reg)
{
	switch (reg & 7) {
	case 2: {   /* PPUSTATUS: reading clears vblank and the write toggle */
		/* nes.cyc3 is the instruction's start; an absolute read (LDA/BIT
		   $2002) happens on its 4th cycle, 9 dots later. */
		if (nes_vbl_dot && nes.cyc3 + 9 >= nes_vbl_dot) nes_vbl_start();
		const uint8_t r = (uint8_t)((nes.status & 0xE0) | (nes.open_bus & 0x1F));
		nes.status &= 0x7F;
		nes.w = 0;
		return r;
	}
	case 4:
		return nes.oam[nes.oam_addr];
	case 7: {   /* PPUDATA: buffered except palette reads */
		uint8_t r;
		if ((nes.v & 0x3FFF) < 0x3F00) {
			r = nes.data_buf;
			nes.data_buf = ppu_mem_read(nes.v);
		} else {
			r = ppu_mem_read(nes.v);
			nes.data_buf = ppu_mem_read((uint16_t)(nes.v - 0x1000));
		}
		nes.v = (uint16_t)((nes.v + ((nes.ctrl & 0x04) ? 32 : 1)) & 0x7FFF);
		return r;
	}
	default:
		return nes.open_bus;
	}
}

void NES_HOT(nes_ppu_write)(uint16_t reg, uint8_t val)
{
	nes.open_bus = val;
	switch (reg & 7) {
	case 0: {   /* PPUCTRL */
		const uint8_t was = nes.ctrl;
		nes.ctrl = val;
		nes.t = (uint16_t)((nes.t & 0xF3FF) | ((val & 3) << 10));
		/* Enabling NMI during vblank fires one immediately. */
		if (!(was & 0x80) && (val & 0x80) && (nes.status & 0x80)) nes.nmi_pending = 1;
		break;
	}
	case 1:     /* PPUMASK: grayscale / emphasis change the colours */
		if ((nes.mask ^ val) & 0xE1) nes_palette_dirty();
		nes.mask = val;
		break;
	case 3:
		nes.oam_addr = val;
		break;
	case 4:
		nes.oam[nes.oam_addr++] = val;
		break;
	case 5:
		if (!nes.w) {
			nes.t = (uint16_t)((nes.t & 0xFFE0) | (val >> 3));
			nes.fine_x = val & 7;
			nes.w = 1;
		} else {
			nes.t = (uint16_t)((nes.t & 0x8C1F) | ((val & 7) << 12) | ((val & 0xF8) << 2));
			nes.w = 0;
		}
		break;
	case 6:
		if (!nes.w) {
			nes.t = (uint16_t)((nes.t & 0x00FF) | ((val & 0x3F) << 8));
			nes.w = 1;
		} else {
			nes.t = (uint16_t)((nes.t & 0xFF00) | val);
			nes.v = nes.t;
			nes.w = 0;
		}
		break;
	default:    /* 7: PPUDATA */
		ppu_mem_write(nes.v, val);
		nes.v = (uint16_t)((nes.v + ((nes.ctrl & 0x04) ? 32 : 1)) & 0x7FFF);
		break;
	}
}

void NES_HOT(nes_ppu_oam_dma)(uint8_t page)
{
	const uint16_t base = (uint16_t)(page << 8);
	for (int i = 0; i < 256; i++)
		nes.oam[(uint8_t)(nes.oam_addr + i)] = nes_read((uint16_t)(base + i));
	/* 513 cycles, 514 on an odd cycle. */
	nes.cyc3 += 3 * (513 + ((nes.cyc3 / 3) & 1));
}

/* ---- Scroll register steps (the PPU's own, per line) --------------------- */
static inline uint16_t inc_vert(uint16_t v)
{
	if ((v & 0x7000) != 0x7000) return (uint16_t)(v + 0x1000);
	v &= (uint16_t)~0x7000;
	unsigned cy = (v >> 5) & 0x1F;
	if (cy == 29) { cy = 0; v ^= 0x0800; }
	else if (cy == 31) cy = 0;
	else cy++;
	return (uint16_t)((v & ~0x03E0) | (cy << 5));
}

void NES_HOT(nes_ppu_prerender)(void)
{
	if (nes.mask & 0x18)   /* dots 280-304: vertical scroll from t */
		nes.v = (uint16_t)((nes.v & 0x841F) | (nes.t & 0x7BE0));
}

/* ---- The line renderer -------------------------------------------------- */
static void NES_HOT(render_bg)(uint16_t v)
{
	const unsigned table = (nes.ctrl & 0x10) << 8;
	const unsigned fine_y = (v >> 12) & 7;
	for (int i = 0; i < 33; i++) {
		const uint8_t *nt = nes_map.nt[(v >> 10) & 3];
		const unsigned tile = nt[v & 0x3FF];
		const uint8_t at = nt[0x3C0 | ((v >> 4) & 0x38) | ((v >> 2) & 7)];
		const unsigned pal = (at >> (((v >> 4) & 4) | (v & 2))) & 3;
		const unsigned pa = table + (tile << 4) + fine_y;
		const uint8_t *chr = nes_map.chr[pa >> 10];
		const uint8_t lo = chr[pa & 0x3FF], hi = chr[(pa + 8) & 0x3FF];
		uint32_t p0 = expand[lo][0] | (expand[hi][0] << 1);
		uint32_t p1 = expand[lo][1] | (expand[hi][1] << 1);
		/* Opaque pixels get the palette; colour 0 stays 0 (backdrop). */
		p0 |= ((p0 | (p0 >> 1)) & 0x01010101u) * (pal << 2);
		p1 |= ((p1 | (p1 >> 1)) & 0x01010101u) * (pal << 2);
		bgrow[2 * i] = p0;
		bgrow[2 * i + 1] = p1;
		/* coarse X + 1, wrapping into the next horizontal nametable */
		if ((v & 0x1F) == 31) v = (uint16_t)((v & ~0x1F) ^ 0x0400);
		else v++;
	}
}

int NES_HOT(nes_ppu_line)(int line, uint8_t *out)
{
	const uint8_t mask = nes.mask;
	if (!(mask & 0x18)) {   /* rendering off: backdrop, scroll registers untouched */
		if (out) memset(out, 0, 256);
		return 0;
	}

	const int sh = (nes.ctrl & 0x20) ? 16 : 8;
	const bool show_bg = mask & 0x08, show_spr = mask & 0x10;
	/* Sprite 0 on this line? (Skipped frames only need the hit check.) */
	const int s0row = line - (nes.oam[0] + 1);
	const bool s0_here = show_bg && show_spr && s0row >= 0 && s0row < sh;
	const uint8_t *bg = NULL;
	int hit = 0;

	if (show_bg && (out || s0_here)) {
		render_bg(nes.v);
		bg = (const uint8_t *)bgrow + nes.fine_x;
	}

	if (out) {
		if (bg) {
			memcpy(out, bg, 256);
			if (!(mask & 0x02)) memset(out, 0, 8);   /* left 8 pixels of background hidden */
		} else {
			memset(out, 0, 256);
		}
	}

	if (show_spr && (out || s0_here)) {
		/* Evaluation: the first 8 sprites on the line, in OAM order. */
		uint8_t found[8];
		int n = 0;
		for (int i = 0; i < 64; i++) {
			const int row = line - (nes.oam[i * 4] + 1);
			if (row < 0 || row >= sh) continue;
			if (n == 8) { nes.status |= 0x20; break; }
			found[n++] = (uint8_t)i;
		}
		if (!out) {   /* skipped frame: only sprite 0 matters */
			n = (n && found[0] == 0) ? 1 : 0;
		}
		const int xmin = (mask & 0x04) ? 0 : 8;
		for (int k = n - 1; k >= 0; k--) {
			const int i = found[k];
			const uint8_t *s = &nes.oam[i * 4];
			int row = line - (s[0] + 1);
			const uint8_t attr = s[2];
			unsigned tile = s[1], table;
			if (attr & 0x80) row = sh - 1 - row;
			if (sh == 16) {
				table = (tile & 1) << 12;
				tile &= 0xFE;
				if (row >= 8) { tile++; row -= 8; }
			} else {
				table = (nes.ctrl & 0x08) << 9;
			}
			const unsigned pa = table + (tile << 4) + (unsigned)row;
			const uint8_t *chr = nes_map.chr[pa >> 10];
			uint8_t lo = chr[pa & 0x3FF], hi = chr[(pa + 8) & 0x3FF];
			if (!(lo | hi)) continue;
			if (attr & 0x40) { lo = rev[lo]; hi = rev[hi]; }
			const uint8_t colour = (uint8_t)(0x10 | ((attr & 3) << 2));
			const bool behind = attr & 0x20;
			const int sx = s[3];
			for (int b = 0; b < 8; b++) {
				const int x = sx + b;
				if (x > 255) break;
				const unsigned c = ((lo >> (7 - b)) & 1) | (((hi >> (7 - b)) & 1) << 1);
				if (!c || x < xmin) continue;
				const uint8_t bgp = (bg && (x >= 8 || (mask & 0x02))) ? bg[x] : 0;
				if (i == 0 && !hit && bgp && x != 255 && s0_here) hit = x + 1;
				if (out) out[x] = (behind && bgp) ? bgp : (uint8_t)(colour | c);
			}
		}
	}

	/* End of the line: vertical step, horizontal bits back from t (dots 256-257). */
	nes.v = inc_vert(nes.v);
	nes.v = (uint16_t)((nes.v & ~0x041F) | (nes.t & 0x041F));
	return hit;
}

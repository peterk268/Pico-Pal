/*
 * nes_mapper.c -- cartridge mappers. RP2350-GBC, GPLv3.
 *
 * Register behaviour of NROM (0), MMC1 (1), UxROM (2) and MMC3 (4) follows
 * agnes (MIT, Copyright (c) 2022 Krzysztof Gabis, ext/agnes); the rest is
 * written from the NESdev wiki: CNROM (3), MMC5 (5), AxROM (7), MMC2 (9),
 * MMC4 (10), Color Dreams (11), BNROM / NINA-001 (34), GxROM (66), FME-7
 * (69), Camerica (71), TxSROM (118), UNROM-7408 (180), Namco 108 (206).
 *
 * A mapper only turns its registers into page tables (nes_map: 8 KB PRG
 * pages, 1 KB CHR pages, nametable pages) that the CPU and PPU index directly
 * -- no per-access switch. Bank numbers wrap to the ROM's real size, so no
 * register value can point outside the image.
 *
 * MMC1: writes on consecutive CPU cycles are ignored (the second write of a
 * read-modify-write -- games reset it with INC $FFFF); 512 KB boards (SUROM:
 * Dragon Warrior III / IV) take PRG A18 from CHR bank 0's bit 4.
 * MMC3: the IRQ counter follows the common ("new") behaviour: a clock reloads
 * it when it is 0 or a reload was requested, otherwise decrements; reaching 0
 * with IRQs enabled raises the IRQ. Clocked by rises of PPU A12: the frame
 * loop's per-line point, and $2006 / $2007 moving the PPU address.
 * MMC5: PRG modes 0-3 with RAM banks, CHR modes 0-3 with the A/B sets for 8x16
 * sprites, ExRAM as nametable / extended attributes / RAM, fill mode,
 * scanline IRQ, multiplier. Not done: vertical split, its sound channels.
 *
 * SRAM budget: the NES core's slice must stay within the GB core's (the game
 * RAM region is the largest slice; growing it takes heap from every app).
 * MMC5 and FME-7 code runs only on their register writes, so it lives in
 * flash (noinline, no NES_HOT); the common boards' paths stay in SRAM.
 */
#include "nes_internal.h"
#include <limits.h>

nes_ext_t nes_x NES_BSS(nes_x);
uint8_t   nes_mmc5_wram_hi[NES_MMC5_WRAM_HI] NES_BSS(nes_mmc5_wram_hi);

static int32_t  m1_last NES_BSS(nes_m1_last);     /* MMC1: dot of the last write */
static uint16_t a12_bus NES_BSS(nes_a12_bus);     /* MMC3: PPU address last on the bus */

static const uint8_t *NES_HOT(prg_page)(unsigned bank)
{
	const unsigned count = nes_map.prg_size >> 13;   /* 8 KB banks */
	return nes_map.rom + nes_map.prg_off + ((bank % count) << 13);
}

static void NES_HOT(map_prg8)(int slot, unsigned bank)
{
	nes_map.prg[slot] = prg_page(bank);
	nes_map.prg_w[slot] = NULL;
}

static uint8_t *NES_HOT(chr_page)(unsigned bank)
{
	if (nes_map.chr_size) {
		const unsigned count = nes_map.chr_size >> 10;   /* 1 KB banks */
		return (uint8_t *)(nes_map.rom + nes_map.chr_off + ((bank % count) << 10));
	}
	return nes.chr_ram + ((bank & 7) << 10);
}

static void NES_HOT(map_chr1)(int slot, unsigned bank) { nes_map.chr[slot] = chr_page(bank); }

static void NES_HOT(map_chr4)(int half, unsigned bank4)
{
	for (int i = 0; i < 4; i++) map_chr1(half * 4 + i, bank4 * 4 + i);
}

static void NES_HOT(map_chr8)(unsigned bank8)
{
	for (int i = 0; i < 8; i++) map_chr1(i, bank8 * 8 + i);
}

static void NES_HOT(map_prg16)(int half, unsigned bank16)
{
	map_prg8(half * 2, bank16 * 2);
	map_prg8(half * 2 + 1, bank16 * 2 + 1);
}

static void NES_HOT(map_prg32)(unsigned bank32)
{
	for (int i = 0; i < 4; i++) map_prg8(i, bank32 * 4 + i);
}

static void NES_HOT(map_nametables)(void)
{
	uint8_t *const v = nes.vram;
	switch (nes.mirror) {
	case NES_MIRROR_VERTICAL:
		nes_map.nt[0] = nes_map.nt[2] = v; nes_map.nt[1] = nes_map.nt[3] = v + 0x400; break;
	case NES_MIRROR_SINGLE_LOWER:
		nes_map.nt[0] = nes_map.nt[1] = nes_map.nt[2] = nes_map.nt[3] = v; break;
	case NES_MIRROR_SINGLE_UPPER:
		nes_map.nt[0] = nes_map.nt[1] = nes_map.nt[2] = nes_map.nt[3] = v + 0x400; break;
	case NES_MIRROR_FOUR_SCREEN:
		for (int i = 0; i < 4; i++) nes_map.nt[i] = v + i * 0x400;
		break;
	default:   /* horizontal */
		nes_map.nt[0] = nes_map.nt[1] = v; nes_map.nt[2] = nes_map.nt[3] = v + 0x400; break;
	}
}

/* ---- MMC3 family -------------------------------------------------------- */
static void NES_HOT(update_mmc3)(void)
{
	const uint8_t *r = nes.mr.m4.regs;
	const bool n108 = nes.mapper == 206;   /* Namco 108: no mode bits */
	const uint8_t sel = n108 ? 0 : nes.mr.m4.sel;
	const unsigned count8 = nes_map.prg_size >> 13;
	const bool chr_mode = (sel >> 7) & 1;
	const int lo = chr_mode ? 4 : 0, hi = chr_mode ? 0 : 4;
	map_chr1(lo + 0, r[0] & 0xFE); map_chr1(lo + 1, r[0] | 1);
	map_chr1(lo + 2, r[1] & 0xFE); map_chr1(lo + 3, r[1] | 1);
	map_chr1(hi + 0, r[2]); map_chr1(hi + 1, r[3]);
	map_chr1(hi + 2, r[4]); map_chr1(hi + 3, r[5]);
	if ((sel >> 6) & 1) {
		map_prg8(0, count8 - 2); map_prg8(1, r[7]); map_prg8(2, r[6]);
	} else {
		map_prg8(0, r[6]); map_prg8(1, r[7]); map_prg8(2, count8 - 2);
	}
	map_prg8(3, count8 - 1);
	if (nes.mapper == 118) {   /* TxSROM: CHR bank bit 7 picks each nametable's CIRAM page */
		for (int i = 0; i < 4; i++) {
			const uint8_t b = chr_mode ? r[2 + i] : r[i >> 1];
			nes_map.nt[i] = nes.vram + ((b >> 7) & 1) * 0x400;
		}
	} else {
		map_nametables();
	}
}

void NES_HOT(nes_mapper_scanline)(void)
{
	a12_bus = 0;   /* the line's last fetches are nametable reads: A12 low again */
	if (nes.mr.m4.counter == 0 || nes.mr.m4.latch) {
		nes.mr.m4.counter = nes.mr.m4.reload;
		nes.mr.m4.latch = 0;
	} else {
		nes.mr.m4.counter--;
	}
	if (nes.mr.m4.counter == 0 && nes.mr.m4.irq_en) nes.irq |= NES_IRQ_MAPPER;
}

void NES_HOT(nes_mapper_a12)(uint16_t ppu_addr)
{
	const uint16_t was = a12_bus;
	a12_bus = ppu_addr & 0x1000;
	if (!was && a12_bus) nes_mapper_scanline();
	a12_bus = ppu_addr & 0x1000;
}

/* ---- MMC2 / MMC4 latches ------------------------------------------------- */
static void NES_HOT(update_latch_chr)(void)
{
	map_chr4(0, nes.mr.m9.chr[nes.mr.m9.latch0 ? 1 : 0]);
	map_chr4(1, nes.mr.m9.chr[nes.mr.m9.latch1 ? 3 : 2]);
}

void NES_HOT(nes_mapper_latch)(uint16_t a)
{
	/* MMC2: latch 0 on exactly $0FD8 / $0FE8; MMC4 and latch 1: the 8-byte ranges. */
	const bool exact = nes.mapper == 9 && a < 0x1000;
	const uint16_t key = exact ? a : (uint16_t)(a & 0xFFF8);
	uint8_t *l = (a < 0x1000) ? &nes.mr.m9.latch0 : &nes.mr.m9.latch1;
	uint8_t nv;
	switch (key & 0x0FFF) {
	case 0x0FD8: nv = 0; break;
	case 0x0FE8: nv = 1; break;
	default: return;
	}
	if (*l != nv) { *l = nv; update_latch_chr(); }
}

/* ---- FME-7 cycle counter ------------------------------------------------- */
void NES_HOT(nes_mapper_sync)(int32_t now)
{
	if (nes.mapper != 69) return;
	if (!(nes_x.r.fme7.irq_ctl & 0x80)) { nes_x.r.fme7.t = now; return; }
	const int32_t cycles = (now - nes_x.r.fme7.t) / 3;
	if (cycles <= 0) return;
	nes_x.r.fme7.t += cycles * 3;
	if ((uint32_t)cycles > nes_x.r.fme7.counter && (nes_x.r.fme7.irq_ctl & 1)) nes.irq |= NES_IRQ_MAPPER;
	nes_x.r.fme7.counter = (uint16_t)(nes_x.r.fme7.counter - (uint32_t)cycles);
}

int32_t NES_HOT(nes_mapper_irq_dot)(void)
{
	if (nes.mapper != 69 || (nes_x.r.fme7.irq_ctl & 0x81) != 0x81) return INT32_MAX;
	return nes_x.r.fme7.t + 3 * ((int32_t)nes_x.r.fme7.counter + 1);
}

void nes_mapper_frame_end(int32_t len)
{
	m1_last -= len;
	if (nes.mapper == 69) nes_x.r.fme7.t -= len;
}

/* ---- MMC5 ----------------------------------------------------------------- */
/* PRG RAM bank (8 KB): 32 KB as four pages. Bit 2 is the second chip on
   two-chip boards (ETROM: banks 0 and 4), folded onto page 1. */
static uint8_t *__attribute__((noinline)) mmc5_wram(unsigned bank)
{
	const unsigned p = ((bank & 3) + ((bank >> 2) & 1)) & 3;
	switch (p) {
	case 0:  return nes.prg_ram;
	case 1:  return nes.chr_ram;
	case 2:  return nes_mmc5_wram_hi;
	default: return nes_mmc5_wram_hi + 8192;
	}
}

static void __attribute__((noinline)) mmc5_slot(int slot, uint8_t reg, bool rom_only, bool writable)
{
	if (rom_only || (reg & 0x80)) {
		map_prg8(slot, reg & 0x7F);
	} else {
		uint8_t *p = mmc5_wram(reg & 7);
		nes_map.prg[slot] = p;
		nes_map.prg_w[slot] = writable ? p : NULL;
	}
}

static void __attribute__((noinline)) update_mmc5(void)
{
	const uint8_t *pr = nes_x.r.mmc5.prg;
	const bool w = nes_x.r.mmc5.prot1 == 2 && nes_x.r.mmc5.prot2 == 1;
	switch (nes_x.r.mmc5.prg_mode & 3) {
	case 0:
		for (int i = 0; i < 4; i++) mmc5_slot(i, (uint8_t)((pr[3] & 0x7C) | i | 0x80), true, w);
		break;
	case 1:
		mmc5_slot(0, (uint8_t)(pr[1] & ~1), false, w); mmc5_slot(1, (uint8_t)(pr[1] | 1), false, w);
		mmc5_slot(2, (uint8_t)(pr[3] & ~1), true, w);  mmc5_slot(3, (uint8_t)(pr[3] | 1), true, w);
		break;
	case 2:
		mmc5_slot(0, (uint8_t)(pr[1] & ~1), false, w); mmc5_slot(1, (uint8_t)(pr[1] | 1), false, w);
		mmc5_slot(2, pr[2], false, w);                 mmc5_slot(3, pr[3], true, w);
		break;
	default:
		mmc5_slot(0, pr[0], false, w); mmc5_slot(1, pr[1], false, w);
		mmc5_slot(2, pr[2], false, w); mmc5_slot(3, pr[3], true, w);
		break;
	}
	uint8_t *ram6 = mmc5_wram(nes_x.r.mmc5.ram6);
	nes_map.prg6 = ram6;
	nes_map.prg6_w = w ? ram6 : NULL;

	/* CHR: set A ($5120-$5127) and set B ($5128-$512B), in 1 KB pages. */
	const uint16_t *c = nes_x.r.mmc5.chr;
	uint8_t *a[8], *b[8];
	for (int i = 0; i < 8; i++) {
		switch (nes_x.r.mmc5.chr_mode & 3) {
		case 0:  a[i] = chr_page(c[7] * 8u + i);                     b[i] = chr_page(c[11] * 8u + i); break;
		case 1:  a[i] = chr_page(c[i < 4 ? 3 : 7] * 4u + (i & 3));    b[i] = chr_page(c[11] * 4u + (i & 3)); break;
		case 2:  a[i] = chr_page(c[(i >> 1) * 2 + 1] * 2u + (i & 1)); b[i] = chr_page(c[(i & 2) ? 11 : 9] * 2u + (i & 1)); break;
		default: a[i] = chr_page(c[i]);                              b[i] = chr_page(c[8 + (i & 3)]); break;
		}
	}
	if (nes.ctrl & 0x20) {   /* 8x16 sprites: A for sprites, B for the background */
		memcpy(nes_map.chr, a, sizeof(a));
		memcpy(nes_map.chr_b, b, sizeof(b));
		nes_map.bg_chr = nes_map.chr_b;
	} else {                 /* 8x8: the set written last, for everything */
		memcpy(nes_map.chr, nes_x.r.mmc5.last_b ? b : a, sizeof(a));
		nes_map.bg_chr = nes_map.chr;
	}

	/* Nametables: CIRAM page 0 / 1, ExRAM, fill. */
	uint8_t *const exram = nes.vram + 0x800, *const fill = nes.vram + 0xC00;
	memset(fill, nes_x.r.mmc5.fill_tile, 0x3C0);
	memset(fill + 0x3C0, (nes_x.r.mmc5.fill_attr & 3) * 0x55, 0x40);
	for (int i = 0; i < 4; i++) {
		switch ((nes_x.r.mmc5.nt_map >> (2 * i)) & 3) {
		case 0:  nes_map.nt[i] = nes.vram; break;
		case 1:  nes_map.nt[i] = nes.vram + 0x400; break;
		case 2:  nes_map.nt[i] = exram; break;
		default: nes_map.nt[i] = fill; break;
		}
	}
	nes_map.exattr = (nes_x.r.mmc5.ex_mode == 1 && nes_map.chr_size) ? exram : NULL;
}

static void __attribute__((noinline)) mmc5_irq_line(void)
{
	if (nes_x.r.mmc5.irq_pend && nes_x.r.mmc5.irq_en) nes.irq |= NES_IRQ_MAPPER;
	else nes.irq &= (uint8_t)~NES_IRQ_MAPPER;
}

void __attribute__((noinline)) nes_mapper_mmc5_line(int line)
{
	if (line < 0) {   /* pre-render line: the frame starts */
		nes_x.r.mmc5.in_frame = 1;
		nes_x.r.mmc5.ctr = 0;
		nes_x.r.mmc5.irq_pend = 0;
		mmc5_irq_line();
		return;
	}
	if (!nes_x.r.mmc5.in_frame) return;
	nes_x.r.mmc5.ctr++;
	if (nes_x.r.mmc5.ctr == nes_x.r.mmc5.irq_cmp) {
		nes_x.r.mmc5.irq_pend = 1;
		mmc5_irq_line();
	}
}

void __attribute__((noinline)) nes_mapper_mmc5_idle(void) { nes_x.r.mmc5.in_frame = 0; }

static void __attribute__((noinline)) mmc5_write(uint16_t addr, uint8_t val)
{
	if (addr >= 0x5C00) {   /* ExRAM */
		const uint8_t m = nes_x.r.mmc5.ex_mode;
		if (m == 3) return;
		nes.vram[0x800 + (addr & 0x3FF)] = (m <= 1 && !nes_x.r.mmc5.in_frame) ? 0 : val;
		return;
	}
	switch (addr) {
	case 0x5100: nes_x.r.mmc5.prg_mode = val & 3; break;
	case 0x5101: nes_x.r.mmc5.chr_mode = val & 3; break;
	case 0x5102: nes_x.r.mmc5.prot1 = val & 3; break;
	case 0x5103: nes_x.r.mmc5.prot2 = val & 3; break;
	case 0x5104: nes_x.r.mmc5.ex_mode = val & 3; break;
	case 0x5105: nes_x.r.mmc5.nt_map = val; break;
	case 0x5106: nes_x.r.mmc5.fill_tile = val; break;
	case 0x5107: nes_x.r.mmc5.fill_attr = val & 3; break;
	case 0x5113: nes_x.r.mmc5.ram6 = val & 7; break;
	case 0x5114: case 0x5115: case 0x5116: case 0x5117:
		nes_x.r.mmc5.prg[addr - 0x5114] = val;
		break;
	case 0x5130: nes_x.r.mmc5.chr_hi = val & 3; return;
	case 0x5203: nes_x.r.mmc5.irq_cmp = val; return;
	case 0x5204: nes_x.r.mmc5.irq_en = val >> 7; mmc5_irq_line(); return;
	case 0x5205: nes_x.r.mmc5.mul_a = val; return;
	case 0x5206: nes_x.r.mmc5.mul_b = val; return;
	default:
		if (addr >= 0x5120 && addr <= 0x512B) {
			nes_x.r.mmc5.chr[addr - 0x5120] = (uint16_t)(val | (nes_x.r.mmc5.chr_hi << 8));
			nes_x.r.mmc5.last_b = addr >= 0x5128;
			break;
		}
		return;   /* sound, vertical split: not emulated */
	}
	nes_mapper_update();
}

static uint8_t __attribute__((noinline)) mmc5_read(uint16_t addr)
{
	if (addr >= 0x5C00) {
		if (nes_x.r.mmc5.ex_mode >= 2) return nes.vram[0x800 + (addr & 0x3FF)];
		return (uint8_t)(addr >> 8);
	}
	switch (addr) {
	case 0x5204: {
		const uint8_t r = (uint8_t)((nes_x.r.mmc5.irq_pend << 7) | (nes_x.r.mmc5.in_frame << 6));
		nes_x.r.mmc5.irq_pend = 0;
		mmc5_irq_line();
		return r;
	}
	case 0x5205: return (uint8_t)(nes_x.r.mmc5.mul_a * nes_x.r.mmc5.mul_b);
	case 0x5206: return (uint8_t)((nes_x.r.mmc5.mul_a * nes_x.r.mmc5.mul_b) >> 8);
	default: return (uint8_t)(addr >> 8);
	}
}

/* ---- FME-7 ---------------------------------------------------------------- */
static void __attribute__((noinline)) update_fme7(void)
{
	for (int i = 0; i < 8; i++) map_chr1(i, nes_x.r.fme7.chr[i]);
	map_prg8(0, nes_x.r.fme7.prg[1] & 0x3F);
	map_prg8(1, nes_x.r.fme7.prg[2] & 0x3F);
	map_prg8(2, nes_x.r.fme7.prg[3] & 0x3F);
	map_prg8(3, (nes_map.prg_size >> 13) - 1);
	const uint8_t p6 = nes_x.r.fme7.prg[0];
	if (p6 & 0x40) {   /* RAM at $6000; bit 7 enables it */
		nes_map.prg6 = nes.prg_ram;
		nes_map.prg6_w = (p6 & 0x80) ? nes.prg_ram : NULL;
	} else {
		nes_map.prg6 = prg_page(p6 & 0x3F);
		nes_map.prg6_w = NULL;
	}
	static const uint8_t mir[4] = { NES_MIRROR_VERTICAL, NES_MIRROR_HORIZONTAL,
	                                NES_MIRROR_SINGLE_LOWER, NES_MIRROR_SINGLE_UPPER };
	nes.mirror = mir[nes_x.r.fme7.mirror & 3];
	map_nametables();
}

/* ---- Update --------------------------------------------------------------- */
void NES_HOT(nes_mapper_update)(void)
{
	const unsigned last16 = (nes_map.prg_size >> 14) - 1;
	const unsigned count8 = nes_map.prg_size >> 13;
	nes_map.prg6 = nes.prg_ram;
	nes_map.prg6_w = nes.prg_ram;
	nes_map.bg_chr = nes_map.chr;
	switch (nes.mapper) {
	case 1: {   /* MMC1 */
		const uint8_t ctl = nes.mr.m1.control;
		static const uint8_t mir[4] = { NES_MIRROR_SINGLE_LOWER, NES_MIRROR_SINGLE_UPPER,
		                                NES_MIRROR_VERTICAL, NES_MIRROR_HORIZONTAL };
		nes.mirror = mir[ctl & 3];
		/* SUROM (512 KB): CHR bank 0's bit 4 is PRG A18 for both halves. */
		const unsigned outer = (nes_map.prg_size >= 512 * 1024) ? (nes.mr.m1.chr0 & 0x10) : 0;
		const unsigned prg = (nes.mr.m1.prg & 0x0F) | outer;
		switch ((ctl >> 2) & 3) {
		case 0: case 1: map_prg16(0, prg & ~1u); map_prg16(1, prg | 1u); break;
		case 2: map_prg16(0, outer); map_prg16(1, prg); break;
		default: map_prg16(0, prg); map_prg16(1, 0x0F | outer); break;
		}
		if (ctl & 0x10) { map_chr4(0, nes.mr.m1.chr0); map_chr4(1, nes.mr.m1.chr1); }
		else { map_chr4(0, nes.mr.m1.chr0 & ~1u); map_chr4(1, nes.mr.m1.chr0 | 1u); }
		map_nametables();
		return;
	}
	case 2:     /* UxROM */
		map_prg16(0, nes.mr.m2.bank);
		map_prg16(1, last16);
		map_chr8(0);
		break;
	case 180:   /* UNROM-7408: first bank fixed, $C000 switched */
		map_prg16(0, 0);
		map_prg16(1, nes.mr.m2.bank);
		map_chr8(0);
		break;
	case 3:     /* CNROM */
		map_prg32(0);
		map_chr8(nes.mr.m3.bank);
		break;
	case 4: case 118: case 206:
		update_mmc3();
		return;
	case 5:
		update_mmc5();
		return;
	case 7:     /* AxROM: 32 KB PRG, one-screen nametable */
		map_prg32(nes.mr.m3.bank & 0x0F);
		map_chr8(0);
		nes.mirror = (nes.mr.m3.bank & 0x10) ? NES_MIRROR_SINGLE_UPPER : NES_MIRROR_SINGLE_LOWER;
		break;
	case 9:     /* MMC2: 8 KB at $8000, last three fixed */
		map_prg8(0, nes.mr.m9.prg);
		map_prg8(1, count8 - 3); map_prg8(2, count8 - 2); map_prg8(3, count8 - 1);
		update_latch_chr();
		break;
	case 10:    /* MMC4: 16 KB at $8000, last fixed */
		map_prg16(0, nes.mr.m9.prg);
		map_prg16(1, last16);
		update_latch_chr();
		break;
	case 11:    /* Color Dreams */
		map_prg32(nes.mr.m3.bank & 3);
		map_chr8(nes.mr.m3.bank >> 4);
		break;
	case 34:    /* BNROM (CHR RAM) / NINA-001 (CHR ROM, 4 KB banks) */
		map_prg32(nes.mr.m34.prg);
		if (nes_map.chr_size > 8192) { map_chr4(0, nes.mr.m34.chr0); map_chr4(1, nes.mr.m34.chr1); }
		else map_chr8(0);
		break;
	case 66:    /* GxROM */
		map_prg32((nes.mr.m3.bank >> 4) & 3);
		map_chr8(nes.mr.m3.bank & 3);
		break;
	case 69:
		update_fme7();
		return;
	case 71:    /* Camerica: 16 KB at $8000, last fixed */
		map_prg16(0, nes.mr.m3.bank);
		map_prg16(1, last16);
		map_chr8(0);
		break;
	default:    /* NROM: 16 KB mirrored or 32 KB */
		map_prg32(0);
		map_chr8(0);
		break;
	}
	map_nametables();
}

bool nes_mapper_init(void)
{
	memset(&nes.mr, 0, sizeof(nes.mr));
	memset(&nes_x, 0, sizeof(nes_x));
	memset(nes_map.prg_w, 0, sizeof(nes_map.prg_w));
	nes_map.exattr = NULL;
	m1_last = INT32_MIN / 2;
	a12_bus = 0;
	switch (nes.mapper) {
	case 0: case 2: case 3: case 7: case 11: case 34: case 66: case 71: case 180:
		break;
	case 1:
		nes.mr.m1.control = 0x0C;   /* PRG mode 3: last bank fixed at $C000 */
		break;
	case 4: case 118: case 206: {
		static const uint8_t init[8] = { 0, 2, 4, 5, 6, 7, 0, 1 };
		memcpy(nes.mr.m4.regs, init, 8);
		break;
	}
	case 5:
		if (!nes_map.chr_size) return false;   /* PRG RAM bank 1 lives in nes.chr_ram */
		nes_x.r.mmc5.prg_mode = 3;
		memset(nes_x.r.mmc5.prg, 0xFF, sizeof(nes_x.r.mmc5.prg));
		break;
	case 9: case 10:
		nes.mr.m9.latch0 = nes.mr.m9.latch1 = 1;   /* $FE */
		break;
	case 69:
		nes_x.r.fme7.prg[3] = 0;
		break;
	default:
		return false;
	}
	nes_map.chr_writable = (nes_map.chr_size == 0);
	nes_map.latch = nes.mapper == 9 || nes.mapper == 10;
	nes_map.cycle_irq = nes.mapper == 69;
	nes_map.a12 = nes.mapper == 4 || nes.mapper == 118;
	nes_map.mmc5 = nes.mapper == 5;
	nes_mapper_update();
	return true;
}

size_t nes_mapper_ext_size(void)
{
	return (nes.mapper == 5 || nes.mapper == 69) ? sizeof(nes_x.r) : 0;
}

/* ---- Writes ---------------------------------------------------------------- */
void NES_HOT(nes_mapper_write)(uint16_t addr, uint8_t val)
{
	switch (nes.mapper) {
	case 1: {
		/* Writes on consecutive cycles: only the first counts. */
		const int32_t gap = nes.cyc3 - m1_last;
		m1_last = nes.cyc3;
		if (gap == 3) return;
		if (val & 0x80) {
			nes.mr.m1.shift = 0;
			nes.mr.m1.count = 0;
			nes.mr.m1.control |= 0x0C;
		} else {
			nes.mr.m1.shift = (uint8_t)((nes.mr.m1.shift >> 1) | ((val & 1) << 4));
			if (++nes.mr.m1.count < 5) return;
			const uint8_t d = nes.mr.m1.shift & 0x1F;
			switch ((addr >> 13) & 3) {
			case 0: nes.mr.m1.control = d; break;
			case 1: nes.mr.m1.chr0 = d; break;
			case 2: nes.mr.m1.chr1 = d; break;
			default: nes.mr.m1.prg = d; break;
			}
			nes.mr.m1.shift = 0;
			nes.mr.m1.count = 0;
		}
		nes_mapper_update();
		break;
	}
	case 2: case 180:
		nes.mr.m2.bank = val;
		nes_mapper_update();
		break;
	case 3: case 7: case 11: case 66:
		nes.mr.m3.bank = val;
		nes_mapper_update();
		break;
	case 71:
		if (addr >= 0xC000) nes.mr.m3.bank = val;
		else if (addr < 0xA000) {   /* BF9097 (Fire Hawk): one-screen select */
			nes.mirror = (val & 0x10) ? NES_MIRROR_SINGLE_UPPER : NES_MIRROR_SINGLE_LOWER;
		}
		nes_mapper_update();
		break;
	case 34:
		if (nes_map.chr_size <= 8192) { nes.mr.m34.prg = val; nes_mapper_update(); }
		break;
	case 4: case 118: case 206: {
		const bool odd = addr & 1;
		if (nes.mapper == 206 && addr >= 0xA000) break;   /* Namco 108: $8000-$9FFF only */
		switch (addr & 0xE000) {
		case 0x8000:
			if (odd) nes.mr.m4.regs[nes.mr.m4.sel & 7] = val;
			else nes.mr.m4.sel = val;
			nes_mapper_update();
			break;
		case 0xA000:
			if (!odd && nes.mapper == 4 && nes.mirror != NES_MIRROR_FOUR_SCREEN) {
				nes.mirror = (val & 1) ? NES_MIRROR_HORIZONTAL : NES_MIRROR_VERTICAL;
				nes_mapper_update();
			}
			break;   /* odd: PRG RAM protect, ignored */
		case 0xC000:
			if (odd) { nes.mr.m4.counter = 0; nes.mr.m4.latch = 1; }   /* reload on next clock */
			else nes.mr.m4.reload = val;
			break;
		default:   /* $E000 */
			if (odd) nes.mr.m4.irq_en = 1;
			else { nes.mr.m4.irq_en = 0; nes.irq &= (uint8_t)~NES_IRQ_MAPPER; }   /* disable + acknowledge */
			break;
		}
		break;
	}
	case 9: case 10:
		switch (addr & 0xF000) {
		case 0xA000: nes.mr.m9.prg = val & 0x0F; break;
		case 0xB000: nes.mr.m9.chr[0] = val & 0x1F; break;
		case 0xC000: nes.mr.m9.chr[1] = val & 0x1F; break;
		case 0xD000: nes.mr.m9.chr[2] = val & 0x1F; break;
		case 0xE000: nes.mr.m9.chr[3] = val & 0x1F; break;
		case 0xF000: nes.mirror = (val & 1) ? NES_MIRROR_HORIZONTAL : NES_MIRROR_VERTICAL; break;
		default: return;
		}
		nes_mapper_update();
		break;
	case 69:
		if (addr < 0xA000) { nes_x.r.fme7.cmd = val & 0x0F; break; }
		if (addr >= 0xC000) break;   /* $C000-$FFFF: the 5B sound chip, not emulated */
		switch (nes_x.r.fme7.cmd) {
		case 0x0: case 0x1: case 0x2: case 0x3: case 0x4: case 0x5: case 0x6: case 0x7:
			nes_x.r.fme7.chr[nes_x.r.fme7.cmd] = val; break;
		case 0x8: case 0x9: case 0xA: case 0xB:
			nes_x.r.fme7.prg[nes_x.r.fme7.cmd - 8] = val; break;
		case 0xC: nes_x.r.fme7.mirror = val & 3; break;
		case 0xD:   /* IRQ control; any write acknowledges */
			nes_mapper_sync(nes.cyc3);
			nes_x.r.fme7.irq_ctl = val;
			nes_x.r.fme7.t = nes.cyc3;
			nes.irq &= (uint8_t)~NES_IRQ_MAPPER;
			return;
		case 0xE:
			nes_mapper_sync(nes.cyc3);
			nes_x.r.fme7.counter = (uint16_t)((nes_x.r.fme7.counter & 0xFF00) | val);
			return;
		default:
			nes_mapper_sync(nes.cyc3);
			nes_x.r.fme7.counter = (uint16_t)((nes_x.r.fme7.counter & 0x00FF) | (val << 8));
			return;
		}
		nes_mapper_update();
		break;
	default:
		break;
	}
}

void __attribute__((noinline)) nes_mapper_write_lo(uint16_t addr, uint8_t val)
{
	if (nes.mapper == 5) {
		if (addr >= 0x5000 && addr < 0x6000) mmc5_write(addr, val);
		return;
	}
	if (nes.mapper == 34 && nes_map.chr_size > 8192) {   /* NINA-001 */
		switch (addr) {
		case 0x7FFD: nes.mr.m34.prg = val & 1; break;
		case 0x7FFE: nes.mr.m34.chr0 = val & 0x0F; break;
		case 0x7FFF: nes.mr.m34.chr1 = val & 0x0F; break;
		default: return;
		}
		nes_mapper_update();
	}
}

uint8_t __attribute__((noinline)) nes_mapper_read_lo(uint16_t addr)
{
	if (nes.mapper == 5 && addr >= 0x5000) return mmc5_read(addr);
	return (uint8_t)(addr >> 8);   /* open bus: the address's high byte was last on it */
}

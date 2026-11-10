/*
 * nes_mapper.c -- cartridge mappers. RP2350-GBC, GPLv3.
 *
 * Register behaviour follows agnes (MIT, Copyright (c) 2022 Krzysztof Gabis,
 * ext/agnes) for NROM (0), MMC1 (1), UxROM (2) and MMC3 (4); CNROM (3) is
 * ours. Rewritten so a mapper only turns its registers into page tables
 * (nes_map: 8 KB PRG pages, 1 KB CHR pages, nametable pages) that the CPU and
 * PPU index directly -- no per-access switch. Fixed on the way: bank numbers
 * wrap to the ROM's real size (agnes's MMC3 could index past the ROM), MMC1's
 * 32 KB PRG mode used (bank & 0xE) x 32 KB instead of (bank >> 1).
 *
 * MMC3's IRQ counter follows the common ("new") behaviour: a clock reloads it
 * when it is 0 or a reload was requested, otherwise decrements; reaching 0 with
 * IRQs enabled raises the IRQ. The frame loop clocks it once per rendered line.
 */
#include "nes_internal.h"

static void NES_HOT(map_prg8)(int slot, unsigned bank)
{
	const unsigned count = nes_map.prg_size >> 13;   /* 8 KB banks */
	nes_map.prg[slot] = nes_map.rom + nes_map.prg_off + ((bank % count) << 13);
}

static void NES_HOT(map_chr1)(int slot, unsigned bank)
{
	if (nes_map.chr_size) {
		const unsigned count = nes_map.chr_size >> 10;   /* 1 KB banks */
		nes_map.chr[slot] = (uint8_t *)(nes_map.rom + nes_map.chr_off + ((bank % count) << 10));
	} else {
		nes_map.chr[slot] = nes.chr_ram + ((bank & 7) << 10);
	}
}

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

void NES_HOT(nes_mapper_update)(void)
{
	const unsigned last16 = (nes_map.prg_size >> 14) - 1;
	const unsigned count8 = nes_map.prg_size >> 13;
	switch (nes.mapper) {
	case 1: {   /* MMC1 */
		const uint8_t ctl = nes.mr.m1.control;
		static const uint8_t mir[4] = { NES_MIRROR_SINGLE_LOWER, NES_MIRROR_SINGLE_UPPER,
		                                NES_MIRROR_VERTICAL, NES_MIRROR_HORIZONTAL };
		nes.mirror = mir[ctl & 3];
		const unsigned prg = nes.mr.m1.prg & 0x0F;
		switch ((ctl >> 2) & 3) {
		case 0: case 1: map_prg16(0, prg & ~1u); map_prg16(1, prg | 1u); break;
		case 2: map_prg16(0, 0); map_prg16(1, prg); break;
		default: map_prg16(0, prg); map_prg16(1, last16); break;
		}
		if (ctl & 0x10) { map_chr4(0, nes.mr.m1.chr0); map_chr4(1, nes.mr.m1.chr1); }
		else { map_chr4(0, nes.mr.m1.chr0 & ~1u); map_chr4(1, nes.mr.m1.chr0 | 1u); }
		break;
	}
	case 2:     /* UxROM */
		map_prg16(0, nes.mr.m2.bank);
		map_prg16(1, last16);
		map_chr8(0);
		break;
	case 3:     /* CNROM */
		for (int i = 0; i < 4; i++) map_prg8(i, (unsigned)i);
		map_chr8(nes.mr.m3.bank);
		break;
	case 4: {   /* MMC3 */
		const uint8_t *r = nes.mr.m4.regs;
		const bool chr_mode = (nes.mr.m4.sel >> 7) & 1;
		const int lo = chr_mode ? 4 : 0, hi = chr_mode ? 0 : 4;
		map_chr1(lo + 0, r[0] & 0xFE); map_chr1(lo + 1, r[0] | 1);
		map_chr1(lo + 2, r[1] & 0xFE); map_chr1(lo + 3, r[1] | 1);
		map_chr1(hi + 0, r[2]); map_chr1(hi + 1, r[3]);
		map_chr1(hi + 2, r[4]); map_chr1(hi + 3, r[5]);
		if ((nes.mr.m4.sel >> 6) & 1) {
			map_prg8(0, count8 - 2); map_prg8(1, r[7]); map_prg8(2, r[6]);
		} else {
			map_prg8(0, r[6]); map_prg8(1, r[7]); map_prg8(2, count8 - 2);
		}
		map_prg8(3, count8 - 1);
		break;
	}
	default:    /* NROM: 16 KB mirrored or 32 KB */
		for (int i = 0; i < 4; i++) map_prg8(i, (unsigned)i);
		map_chr8(0);
		break;
	}
	map_nametables();
}

bool nes_mapper_init(void)
{
	memset(&nes.mr, 0, sizeof(nes.mr));
	switch (nes.mapper) {
	case 0: case 2: case 3:
		break;
	case 1:
		nes.mr.m1.control = 0x0C;   /* PRG mode 3: last bank fixed at $C000 */
		break;
	case 4: {
		static const uint8_t init[8] = { 0, 2, 4, 5, 6, 7, 0, 1 };
		memcpy(nes.mr.m4.regs, init, 8);
		break;
	}
	default:
		return false;
	}
	nes_map.chr_writable = (nes_map.chr_size == 0);
	nes_mapper_update();
	return true;
}

void NES_HOT(nes_mapper_write)(uint16_t addr, uint8_t val)
{
	switch (nes.mapper) {
	case 1:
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
	case 2:
		nes.mr.m2.bank = val;
		nes_mapper_update();
		break;
	case 3:
		nes.mr.m3.bank = val;
		nes_mapper_update();
		break;
	case 4: {
		const bool odd = addr & 1;
		switch (addr & 0xE000) {
		case 0x8000:
			if (odd) nes.mr.m4.regs[nes.mr.m4.sel & 7] = val;
			else nes.mr.m4.sel = val;
			nes_mapper_update();
			break;
		case 0xA000:
			if (!odd && nes.mirror != NES_MIRROR_FOUR_SCREEN) {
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
	default:
		break;
	}
}

void NES_HOT(nes_mapper_scanline)(void)
{
	if (nes.mapper != 4) return;
	if (nes.mr.m4.counter == 0 || nes.mr.m4.latch) {
		nes.mr.m4.counter = nes.mr.m4.reload;
		nes.mr.m4.latch = 0;
	} else {
		nes.mr.m4.counter--;
	}
	if (nes.mr.m4.counter == 0 && nes.mr.m4.irq_en) nes.irq |= NES_IRQ_MAPPER;
}

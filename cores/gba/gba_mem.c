/* GBA memory map: region dispatch for every guest load and store.
 * In-house code (GPLv3). See gba.h. */
#include "gba.h"
#include <string.h>

static inline uint32_t vram_off(uint32_t a) {
	a &= 0x1FFFF;
	if (a >= 0x18000) {
		a -= 0x8000;  /* 0x06018000-0x0601FFFF mirrors the OBJ area */
	}
	return a;
}

static inline uint16_t ld16(const uint8_t *p) { return (uint16_t) (p[0] | (p[1] << 8)); }
static inline uint32_t ld32(const uint8_t *p) { return (uint32_t) p[0] | ((uint32_t) p[1] << 8) | ((uint32_t) p[2] << 16) | ((uint32_t) p[3] << 24); }
static inline void st16(uint8_t *p, uint16_t v) { p[0] = (uint8_t) v; p[1] = (uint8_t) (v >> 8); }
static inline void st32(uint8_t *p, uint32_t v) { p[0] = (uint8_t) v; p[1] = (uint8_t) (v >> 8); p[2] = (uint8_t) (v >> 16); p[3] = (uint8_t) (v >> 24); }

/* video memory (region 5 palette, 6 VRAM at a vram_off offset, 7 OAM) as
 * core0 sees it: through the deferred PPU's rules when another core draws */
static inline const uint8_t *vid_rd(gba_t *g, uint32_t r, uint32_t off) {
	if (g->ppu_defer) return gba_video_read_ptr(g, r, off);
	return (r == 5 ? g->pal : r == 7 ? g->oam : g->vram) + off;
}
static inline void vid_wr(gba_t *g, uint32_t r, uint32_t off, uint32_t v, int size) {
	if (g->ppu_defer) {
		gba_video_write(g, r, off, v, size);
		return;
	}
	uint8_t *p = (r == 5 ? g->pal : r == 7 ? g->oam : g->vram) + off;
	if (size == 4) st32(p, v);
	else st16(p, (uint16_t) v);
	if (r == 7) gba_ppu_oam_touch();
}

/* ROM bytes through the chunk map (gba.h); off < rom_size */
static inline uint8_t rom_byte(const gba_rom_map_t *m, uint32_t off) {
	uint32_t c = off >> 20, i = off & (GBA_ROM_CHUNK - 1);
	return i < m->len[c] ? m->ptr[c][i] : m->fill[c];
}
static inline uint16_t rom_ld16(const gba_rom_map_t *m, uint32_t off) {
	uint32_t c = off >> 20, i = off & (GBA_ROM_CHUNK - 1);
	if (i + 1 < m->len[c]) return ld16(m->ptr[c] + i);
	return (uint16_t) (rom_byte(m, off) | (rom_byte(m, off + 1) << 8));
}
static inline uint32_t rom_ld32(const gba_rom_map_t *m, uint32_t off) {
	uint32_t c = off >> 20, i = off & (GBA_ROM_CHUNK - 1);
	if (i + 3 < m->len[c]) return ld32(m->ptr[c] + i);
	return rom_ld16(m, off) | ((uint32_t) rom_ld16(m, off + 2) << 16);
}

static uint16_t GBA_HOT(rom_read16)(gba_t *g, uint32_t a) {
	uint32_t off = a & 0x1FFFFFF;
	uint16_t v;
	if (off >= 0xC4 && off < 0xCA && gba_gpio_read(g, a, &v)) {
		return v;
	}
	if (off + 1 < g->rom_size) {
		return rom_ld16(g->rom_map, off);
	}
	return (uint16_t) (off >> 1);  /* open bus past the end of the ROM */
}

uint8_t GBA_HOT(gba_read8)(gba_t *g, uint32_t a) {
	switch (a >> 24) {
	case 0x0:
		if (a < GBA_BIOS_SIZE) {
			return g->bios[a];
		}
		return 0;
	case 0x2: return *gba_ewram_at(g, a);
	case 0x3: return g->iwram[a & 0x7FFF];
	case 0x4:
		if ((a & 0xFFFFFF) < GBA_IO_SIZE) {
			uint16_t v = gba_io_read16(g, a & 0x3FE);
			return (uint8_t) (a & 1 ? v >> 8 : v);
		}
		return 0;
	case 0x5: return *vid_rd(g, 5, a & 0x3FF);
	case 0x6: return *vid_rd(g, 6, vram_off(a));
	case 0x7: return *vid_rd(g, 7, a & 0x3FF);
	case 0x8: case 0x9: case 0xA: case 0xB: case 0xC: case 0xD: {
		uint16_t v = rom_read16(g, a & ~1u);
		return (uint8_t) (a & 1 ? v >> 8 : v);
	}
	case 0xE: case 0xF:
		return gba_flash_read(g, a & 0xFFFF);
	}
	return 0;
}

uint16_t GBA_HOT(gba_read16)(gba_t *g, uint32_t a) {
	switch (a >> 24) {
	case 0x0:
		if (a < GBA_BIOS_SIZE) {
			return ld16(g->bios + a);
		}
		return 0;
	case 0x2: return ld16(gba_ewram_at(g, a & ~1u));
	case 0x3: return ld16(g->iwram + (a & 0x7FFE));
	case 0x4:
		if ((a & 0xFFFFFF) < GBA_IO_SIZE) {
			return gba_io_read16(g, a & 0x3FE);
		}
		return 0;
	case 0x5: return ld16(vid_rd(g, 5, a & 0x3FE));
	case 0x6: return ld16(vid_rd(g, 6, vram_off(a & ~1u)));
	case 0x7: return ld16(vid_rd(g, 7, a & 0x3FE));
	case 0x8: case 0x9: case 0xA: case 0xB: case 0xC: case 0xD:
		return rom_read16(g, a);
	case 0xE: case 0xF: {
		uint8_t b = gba_flash_read(g, a & 0xFFFF);
		return (uint16_t) (b * 0x0101);
	}
	}
	return 0;
}

uint32_t GBA_HOT(gba_read32)(gba_t *g, uint32_t a) {
	switch (a >> 24) {
	case 0x2: return ld32(gba_ewram_at(g, a & ~3u));
	case 0x3: return ld32(g->iwram + (a & 0x7FFC));
	case 0x5: return ld32(vid_rd(g, 5, a & 0x3FC));
	case 0x6: return ld32(vid_rd(g, 6, vram_off(a & ~3u)));
	case 0x7: return ld32(vid_rd(g, 7, a & 0x3FC));
	case 0x8: case 0x9: case 0xA: case 0xB: case 0xC: case 0xD: {
		uint32_t off = a & 0x1FFFFFC;
		if (off >= 0xC4 && off < 0xCA) {
			return gba_read16(g, a) | ((uint32_t) gba_read16(g, a + 2) << 16);
		}
		if (off + 3 < g->rom_size) {
			return rom_ld32(g->rom_map, off);
		}
		return (off >> 1 & 0xFFFF) | (((off >> 1) + 1) << 16);
	}
	case 0xE: case 0xF:
		return gba_flash_read(g, a & 0xFFFF) * 0x01010101u;
	default:
		return gba_read16(g, a) | ((uint32_t) gba_read16(g, a + 2) << 16);
	}
}

/* In flash, not the code slice: core0 only, ~1-4 calls a frame with the .pp
 * image. Its room went to core1's picture code, which must never run from
 * flash (docs/gba-emerald.md, run 55: the red lines at map loads). */
void __attribute__((noinline)) gba_write8(gba_t *g, uint32_t a, uint8_t v) {
	switch (a >> 24) {
	case 0x2: *gba_ewram_at(g, a) = v; return;
	case 0x3: g->iwram[a & 0x7FFF] = v; return;
	case 0x4:
		if ((a & 0xFFFFFF) < GBA_IO_SIZE) {
			gba_io_write8(g, a & 0x3FF, v);
		}
		return;
	case 0x5: vid_wr(g, 5, a & 0x3FE, (uint16_t) (v * 0x0101), 2); return;
	case 0x6: {
		/* 8-bit writes reach BG VRAM as a doubled halfword; OBJ VRAM ignores them */
		uint32_t off = vram_off(a);
		uint32_t limit = (gba_io16(g, REG_DISPCNT) & 7) >= 3 ? 0x14000 : 0x10000;
		if (off < limit) {
			vid_wr(g, 6, off & ~1u, (uint16_t) (v * 0x0101), 2);
		}
		return;
	}
	case 0x7: return;  /* OAM ignores 8-bit writes */
	case 0x8: case 0x9: case 0xA: case 0xB: case 0xC: case 0xD:
		return;
	case 0xE: case 0xF:
		gba_flash_write(g, a & 0xFFFF, v);
		return;
	}
}

void GBA_HOT(gba_write16)(gba_t *g, uint32_t a, uint16_t v) {
	switch (a >> 24) {
	case 0x2: st16(gba_ewram_at(g, a & ~1u), v); return;
	case 0x3: st16(g->iwram + (a & 0x7FFE), v); return;
	case 0x4:
		if ((a & 0xFFFFFF) < GBA_IO_SIZE) {
			gba_io_write16(g, a & 0x3FE, v);
		}
		return;
	case 0x5: vid_wr(g, 5, a & 0x3FE, v, 2); return;
	case 0x6: vid_wr(g, 6, vram_off(a & ~1u), v, 2); return;
	case 0x7: vid_wr(g, 7, a & 0x3FE, v, 2); return;
	case 0x8: case 0x9: case 0xA: case 0xB: case 0xC: case 0xD:
		gba_gpio_write(g, a, v);
		return;
	case 0xE: case 0xF:
		gba_flash_write(g, a & 0xFFFF, (uint8_t) (a & 1 ? v >> 8 : v));
		return;
	}
}

void GBA_HOT(gba_write32)(gba_t *g, uint32_t a, uint32_t v) {
	switch (a >> 24) {
	case 0x2: st32(gba_ewram_at(g, a & ~3u), v); return;
	case 0x3: st32(g->iwram + (a & 0x7FFC), v); return;
	case 0x5: vid_wr(g, 5, a & 0x3FC, v, 4); return;
	case 0x6: vid_wr(g, 6, vram_off(a & ~3u), v, 4); return;
	case 0x7: vid_wr(g, 7, a & 0x3FC, v, 4); return;
	case 0x4:
		if ((a & 0xFFFFFF) < GBA_IO_SIZE) {
			/* FIFO writes are 32-bit pushes; everything else is two halves */
			uint32_t off = a & 0x3FC;
			if (off == REG_FIFO_A || off == REG_FIFO_B) {
				gba_io_write16(g, off, (uint16_t) v);
				gba_io_write16(g, off + 2, (uint16_t) (v >> 16));
				return;
			}
			gba_io_write16(g, off, (uint16_t) v);
			gba_io_write16(g, off + 2, (uint16_t) (v >> 16));
		}
		return;
	default:
		gba_write16(g, a & ~3u, (uint16_t) v);
		gba_write16(g, (a & ~3u) + 2, (uint16_t) (v >> 16));
		return;
	}
}

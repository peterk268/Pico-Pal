/*
 * nes_internal.h -- state shared by the NES core's files. RP2350-GBC, GPLv3.
 *
 * The CPU instruction semantics and the mappers are derived from agnes
 * (https://github.com/kgabis/agnes, MIT, Copyright (c) 2022 Krzysztof Gabis;
 * pristine copy in ext/agnes); the structure, the scanline PPU renderer, the
 * APU and the glue are ours. See ext/agnes/README.md.
 *
 * One instance (`nes`), in the NES state slice of the game-only RAM region.
 * Everything a save state needs is in nes_state_t; nes_map_t is DERIVED from
 * it (page pointers into the ROM / RAMs) and rebuilt by nes_mapper_update().
 */
#ifndef NES_INTERNAL_H
#define NES_INTERNAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* Placement: hot code in the NES core slice, big zeroed state in the NES state
 * slice (linker_custom.ld). The PC harness (tools/nes_host) builds plain. */
#ifdef NES_HOST
#define NES_HOT(name) name
#define NES_BSS(name)
#define NES_RODATA(name) name
#else
#define NES_HOT(name) __attribute__((section(".game_core_nes." #name))) name
#define NES_BSS(name) __attribute__((section(".game_bss_nes." #name)))
#define NES_RODATA(name) __attribute__((section(".game_core_nes." #name))) name
#endif

/* NTSC timing, in PPU dots (3 per CPU cycle). */
#define NES_DOTS_PER_LINE  341
#define NES_LINES          262
#define NES_FRAME_DOTS     (NES_DOTS_PER_LINE * NES_LINES)   /* 89342 */

/* IRQ sources (level, ORed into cpu.irq). */
enum { NES_IRQ_MAPPER = 1, NES_IRQ_FRAME = 2, NES_IRQ_DMC = 4 };

typedef enum {
	NES_MIRROR_HORIZONTAL = 0,
	NES_MIRROR_VERTICAL,
	NES_MIRROR_SINGLE_LOWER,
	NES_MIRROR_SINGLE_UPPER,
	NES_MIRROR_FOUR_SCREEN,
} nes_mirror_t;

typedef struct {
	/* CPU */
	uint16_t pc;
	uint8_t  a, x, y, sp;
	uint8_t  fc, fi, fd, fv;  /* flags C I D V (0/1) */
	uint8_t  zv, nv;          /* Z = (zv == 0), N = (nv & 0x80) */
	uint8_t  nmi_pending;     /* edge latched by the PPU */
	uint8_t  irq;             /* NES_IRQ_* level sources */
	int32_t  cyc3;            /* CPU time in PPU dots (cycles x 3), frame-relative */

	/* PPU */
	uint16_t v, t;
	uint8_t  fine_x, w;
	uint8_t  ctrl, mask, status;
	uint8_t  oam_addr, data_buf, open_bus;
	uint8_t  odd_frame;
	uint16_t line;            /* scanline the frame loop is on */

	/* Memories */
	uint8_t  ram[2048];
	uint8_t  vram[4096];      /* nametables (4 KB only for four-screen carts) */
	uint8_t  palette[32];
	uint8_t  oam[256];
	uint8_t  chr_ram[8192];
	uint8_t  prg_ram[8192];

	/* Cartridge */
	uint8_t  mapper;
	uint8_t  mirror;          /* nes_mirror_t */
	uint8_t  battery;         /* header says the PRG RAM is battery-backed */
	uint8_t  prg_ram_used;    /* the game wrote its PRG RAM (worth a .sav) */
	union {
		struct { uint8_t shift, count, control, chr0, chr1, prg; } m1;   /* MMC1 */
		struct { uint8_t bank; } m2;                                     /* UxROM */
		struct { uint8_t bank; } m3;                                     /* CNROM */
		struct {                                                         /* MMC3 */
			uint8_t sel, regs[8], latch, counter, reload, irq_en;
		} m4;
	} mr;

	/* Controller */
	uint8_t  pad, pad_shift, strobe;
} nes_state_t;

typedef struct {
	const uint8_t *rom;            /* the whole iNES image */
	uint32_t prg_off, prg_size;    /* PRG ROM within it */
	uint32_t chr_off, chr_size;    /* CHR ROM within it (0 = CHR RAM) */
	const uint8_t *prg[4];         /* $8000/$A000/$C000/$E000, 8 KB each */
	uint8_t *chr[8];               /* PPU $0000-$1FFF, 1 KB each */
	uint8_t *nt[4];                /* PPU $2000/$2400/$2800/$2C00 */
	bool chr_writable;             /* CHR RAM */
} nes_map_t;

extern nes_state_t nes;
extern nes_map_t   nes_map;

/* nes_mapper.c */
bool nes_mapper_init(void);                 /* false: mapper not supported */
void nes_mapper_update(void);               /* rebuild nes_map from nes.mr / nes.mirror */
void nes_mapper_write(uint16_t addr, uint8_t val);   /* $8000-$FFFF */
void nes_mapper_scanline(void);             /* MMC3 counter clock (A12 rise) */

/* nes_cpu.c */
void nes_cpu_reset(void);
void nes_cpu_run(int32_t until_dot);        /* run until cyc3 >= until_dot */

/* nes_ppu.c */
/* Vblank start (frame dot) the frame loop is running the CPU toward; 0 = not
 * armed. The CPU runs whole instructions, so the one straddling that dot used
 * to see the flag only after it finished -- by then the NMI was taken first
 * and its handler's $2002 read ate the flag. A $2002 poll loop with NMI on
 * (SMB3's game-over END -> $841D) then never exits; on hardware the poll wins
 * the race within a frame or two. A $2002 read inside that instruction now
 * raises vblank itself (nes_vbl_start). Set and cleared within one
 * nes_run_frame, so not part of the save state. */
extern int32_t nes_vbl_dot;
static inline void nes_vbl_start(void)
{
	nes_vbl_dot = 0;
	nes.status |= 0x80;
	if (nes.ctrl & 0x80) nes.nmi_pending = 1;
}
void    nes_ppu_reset(void);
uint8_t nes_ppu_read(uint16_t reg);         /* $2000-$2007 (mirrored) */
void    nes_ppu_write(uint16_t reg, uint8_t val);
void    nes_ppu_oam_dma(uint8_t page);
/* Draw visible line `line` (0..239) into out[256] as palette indices 0..31,
 * and advance v as the PPU does over a line. Returns the dot sprite 0 hits on
 * (0 = none). out NULL: only the sprite-0 check (skipped frames). */
int     nes_ppu_line(int line, uint8_t *out);
void    nes_ppu_prerender(void);            /* line 261: copy t's vertical bits to v */

/* nes_apu.c */
void    nes_apu_reset(void);
uint8_t nes_apu_read_status(void);          /* $4015 */
void    nes_apu_write(uint16_t addr, uint8_t val);   /* $4000-$4013, $4015, $4017 */

/* Palette changed (palette RAM, grayscale/emphasis): nes_system.c rebuilds the
 * RGB565 copy the front end reads. */
void nes_palette_dirty(void);

/* CPU memory access, inline: ROM and RAM directly, the rest out of line. */
uint8_t nes_read_io(uint16_t addr);
void    nes_write_io(uint16_t addr, uint8_t val);

static inline uint8_t nes_read(uint16_t addr)
{
	if (addr >= 0x8000) return nes_map.prg[(addr >> 13) & 3][addr & 0x1FFF];
	if (addr < 0x2000) return nes.ram[addr & 0x7FF];
	return nes_read_io(addr);
}

static inline void nes_write(uint16_t addr, uint8_t val)
{
	if (addr < 0x2000) { nes.ram[addr & 0x7FF] = val; return; }
	nes_write_io(addr, val);
}

#endif /* NES_INTERNAL_H */

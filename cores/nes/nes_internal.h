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
	uint16_t abs_shift;       /* frame dots since power, mod 6 (CPU-cycle parity; was an unused `line`) */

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
	union {   /* 13 bytes: nes_state_t has no room to grow (saves stay compatible) */
		struct { uint8_t shift, count, control, chr0, chr1, prg; } m1;   /* MMC1 */
		struct { uint8_t bank; } m2;            /* UxROM (2), UNROM-7408 (180) */
		struct { uint8_t bank; } m3;            /* CNROM (3), AxROM (7), Color Dreams (11),
		                                           GxROM (66), Camerica (71) */
		struct {                                /* MMC3 (4), TxSROM (118), Namco 108 (206) */
			uint8_t sel, regs[8], latch, counter, reload, irq_en;
		} m4;
		struct { uint8_t prg, chr[4], latch0, latch1; } m9;   /* MMC2 (9) / MMC4 (10):
		                                           chr = $FD/$FE banks for $0000, then $1000 */
		struct { uint8_t prg, chr0, chr1; } m34;   /* BNROM / NINA-001 (34) */
	} mr;

	/* Controller */
	uint8_t  pad, pad_shift, strobe;
} nes_state_t;

/* Mappers whose registers do not fit nes_state_t's union: FME-7 (69) and MMC5
 * (5). Saved after the APU only for those mappers (nes_system.c). */
typedef struct {
	union {
		struct {   /* Sunsoft FME-7: CPU-cycle IRQ counter */
			uint8_t  cmd, chr[8], prg[4], mirror, irq_ctl, pad;
			uint16_t counter;
			int32_t  t;           /* frame dot the counter was last brought up to */
		} fme7;
		struct {
			uint8_t  prg_mode, chr_mode, prot1, prot2, ex_mode, nt_map, fill_tile, fill_attr;
			uint8_t  ram6, prg[4], chr_hi, last_b, irq_cmp, irq_en, irq_pend, in_frame, ctr;
			uint8_t  mul_a, mul_b;
			uint16_t chr[12];     /* $5120-$512B with their $5130 upper bits */
		} mmc5;
	} r;
} nes_ext_t;

/* MMC5 PRG RAM (32 KB, banks of 8 KB): bank 0 is nes.prg_ram, bank 1
 * nes.chr_ram (MMC5 boards have CHR ROM), banks 2-3 this. ExRAM is nes.vram
 * + $800 and the fill-mode nametable + $C00 (MMC5 has no four-screen). */
#define NES_MMC5_WRAM_HI 16384

typedef struct {
	const uint8_t *rom;            /* the whole iNES image */
	uint32_t prg_off, prg_size;    /* PRG ROM within it */
	uint32_t chr_off, chr_size;    /* CHR ROM within it (0 = CHR RAM) */
	const uint8_t *prg[4];         /* $8000/$A000/$C000/$E000, 8 KB each */
	uint8_t *prg_w[4];             /* the same pages when they are RAM (MMC5), else NULL */
	const uint8_t *prg6;           /* $6000-$7FFF reads */
	uint8_t *prg6_w;               /* $6000-$7FFF writes (NULL: ignored) */
	uint8_t *chr[8];               /* PPU $0000-$1FFF, 1 KB each: sprites, $2007 */
	uint8_t *chr_b[8];             /* MMC5: background pages in 8x16 sprite mode */
	uint8_t *const *bg_chr;        /* the background's table: chr, or chr_b */
	uint8_t *nt[4];                /* PPU $2000/$2400/$2800/$2C00 */
	const uint8_t *exattr;         /* MMC5 extended attributes: the ExRAM, else NULL */
	bool chr_writable;             /* CHR RAM */
	bool latch;                    /* MMC2 / MMC4: pattern fetches of tiles $FD/$FE switch CHR */
	bool cycle_irq;                /* FME-7: the frame loop stops at nes_mapper_irq_dot() */
	bool a12;                      /* MMC3 family: A12 rises clock the IRQ counter */
	bool mmc5;
} nes_map_t;

extern nes_state_t nes;
extern nes_map_t   nes_map;
extern nes_ext_t   nes_x;
extern uint8_t     nes_mmc5_wram_hi[NES_MMC5_WRAM_HI];

/* nes_mapper.c */
bool nes_mapper_init(void);                 /* false: mapper not supported */
void nes_mapper_update(void);               /* rebuild nes_map from the registers */
void nes_mapper_write(uint16_t addr, uint8_t val);   /* $8000-$FFFF */
void nes_mapper_write_lo(uint16_t addr, uint8_t val);   /* $4020-$7FFF (MMC5, NINA-001) */
uint8_t nes_mapper_read_lo(uint16_t addr);  /* $4020-$5FFF */
void nes_mapper_scanline(void);             /* MMC3 counter clock (A12 rise) */
void nes_mapper_a12(uint16_t ppu_addr);     /* PPU bus address set by $2006 / $2007 */
void nes_mapper_latch(uint16_t ppu_addr);   /* MMC2/4: a pattern high-plane fetch */
void nes_mapper_mmc5_line(int line);        /* MMC5 scanline detector, end of line (-1: pre-render) */
void nes_mapper_mmc5_idle(void);            /* MMC5: the PPU stopped rendering */
int32_t nes_mapper_irq_dot(void);           /* FME-7: dot its counter fires on (INT32_MAX: never) */
void nes_mapper_sync(int32_t now);          /* FME-7: run the counter to `now` */
void nes_mapper_frame_end(int32_t len);     /* frame-relative times shift by len */
size_t nes_mapper_ext_size(void);           /* bytes of nes_x saved for this mapper */

/* Frame-relative dots + nes.abs_shift = dots since power, mod 6 -- enough for
 * the parity of the absolute CPU cycle (OAM DMA, $4017), which frame-relative
 * time loses (frames are not whole CPU cycles). */
static inline unsigned nes_cpu_odd(int32_t dot) { return (unsigned)(((dot + (int32_t)nes.abs_shift) / 3) & 1); }

/* nes_cpu.c */
void nes_cpu_reset(void);
void nes_cpu_run(int32_t until_dot);        /* run until cyc3 >= until_dot */

/* nes_ppu.c */
/* PPU events the frame loop runs the CPU toward (vblank set, sprite 0 hit,
 * vblank clear), as a frame dot. The CPU runs whole instructions; a $2002 read
 * inside the instruction that straddles the event's dot sees it at the read's
 * own cycle (nes_ppu_fire), as on hardware -- including the vblank-flag race:
 * a read 1 dot before suppresses the flag and NMI for the frame, a read on the
 * dot or 1 after sees the flag but suppresses the NMI. (A $2002 poll loop with
 * NMI on, like SMB3's game-over END, never exited when the NMI was always
 * taken first and its handler's read ate the flag.) Armed and fired within one
 * nes_run_frame: not part of the save state. */
enum { NES_EVT_NONE = 0, NES_EVT_VBL, NES_EVT_S0, NES_EVT_VCLR };
extern int32_t nes_evt_dot;
extern uint8_t nes_evt;
void    nes_ppu_fire(void);                 /* raise the armed event now */
void    nes_ppu_reset(void);
uint8_t nes_ppu_read(uint16_t reg);         /* $2000-$2007 (mirrored) */
void    nes_ppu_write(uint16_t reg, uint8_t val);
void    nes_ppu_oam_dma(uint8_t page);
/* Draw visible line `line` (0..239) into out[256] as palette indices 0..31,
 * and advance v as the PPU does over a line. Returns the dot sprite 0 hits on
 * (0 = none). out NULL: only the sprite-0 check (skipped frames). */
int     nes_ppu_line(int line, uint8_t *out);
void    nes_ppu_prerender(void);            /* line 261: copy t's vertical bits to v */
uint8_t nes_ppu_mask_at(int32_t dot);       /* PPUMASK as it was at `dot` of this frame */
void    nes_ppu_frame_end(int32_t len);     /* frame-relative times shift by len */

/* nes_apu.c */
void    nes_apu_reset(void);
uint8_t nes_apu_read_status(void);          /* $4015 */
void    nes_apu_write(uint16_t addr, uint8_t val);   /* $4000-$4013, $4015, $4017 */
int32_t nes_apu_irq_dot(void);              /* next frame / DMC IRQ (INT32_MAX: none) */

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

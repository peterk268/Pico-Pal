/* GBA runtime for the Pokemon Emerald recompiler (docs/gba-emerald.md).
 *
 * In-house code (GPLv3, part of the RP2350-GBC firmware). This is the GBA
 * hardware the recompiled game talks to: memory map, I/O, DMA, timers, IRQs,
 * keypad, PPU, flash save chip and the cart RTC, plus an ARMv4T interpreter
 * that is both the reference for the recompiler and the device's fallback for
 * code the recipe did not list.
 *
 * Built natively for tools/gba_host (GBA_HOST) and later for the device.
 */
#ifndef GBA_CORE_H
#define GBA_CORE_H

#include <stdint.h>
#include <stddef.h>

/* ---------------------------------------------------------------- sizes */
#define GBA_EWRAM_SIZE   0x40000
#define GBA_EWRAM_PAGE_BITS 12           /* EWRAM is 64 pages of 4 KB, each anywhere: */
#define GBA_EWRAM_PAGE   (1u << GBA_EWRAM_PAGE_BITS)  /* the hot ones in SRAM, the rest in PSRAM */
#define GBA_EWRAM_PAGES  (GBA_EWRAM_SIZE >> GBA_EWRAM_PAGE_BITS)
#define GBA_IWRAM_SIZE   0x8000
#define GBA_IO_SIZE      0x400
#define GBA_PAL_SIZE     0x400
#define GBA_VRAM_SIZE    0x18000
#define GBA_OAM_SIZE     0x400
#define GBA_BIOS_SIZE    0x4000
#define GBA_FLASH_SIZE   0x20000     /* Emerald: 128 KB Flash 1M */

#define GBA_W 240
#define GBA_H 160

/* timing (cycles of the 16.78 MHz CPU clock) */
#define GBA_CYCLES_HDRAW  960
#define GBA_CYCLES_HBLANK 272
#define GBA_CYCLES_LINE   1232
#define GBA_LINES         228

/* ---------------------------------------------------------------- I/O offsets */
#define REG_DISPCNT   0x000
#define REG_DISPSTAT  0x004
#define REG_VCOUNT    0x006
#define REG_BG0CNT    0x008
#define REG_BG0HOFS   0x010
#define REG_BG2PA     0x020
#define REG_BG2X      0x028
#define REG_BG2Y      0x02C
#define REG_BG3PA     0x030
#define REG_BG3X      0x038
#define REG_BG3Y      0x03C
#define REG_WIN0H     0x040
#define REG_WIN1H     0x042
#define REG_WIN0V     0x044
#define REG_WIN1V     0x046
#define REG_WININ     0x048
#define REG_WINOUT    0x04A
#define REG_MOSAIC    0x04C
#define REG_BLDCNT    0x050
#define REG_BLDALPHA  0x052
#define REG_BLDY      0x054
#define REG_SOUNDCNT_H 0x082
#define REG_SOUNDCNT_X 0x084
#define REG_FIFO_A    0x0A0
#define REG_FIFO_B    0x0A4
#define REG_DMA0SAD   0x0B0
#define REG_TM0CNT_L  0x100
#define REG_KEYINPUT  0x130
#define REG_KEYCNT    0x132
#define REG_RCNT      0x134
#define REG_IE        0x200
#define REG_IF        0x202
#define REG_WAITCNT   0x204
#define REG_IME       0x208
#define REG_POSTFLG   0x300
#define REG_HALTCNT   0x301

/* IRQ bits */
#define IRQ_VBLANK  0x0001
#define IRQ_HBLANK  0x0002
#define IRQ_VCOUNT  0x0004
#define IRQ_TIMER0  0x0008
#define IRQ_SERIAL  0x0080
#define IRQ_DMA0    0x0100
#define IRQ_KEYPAD  0x1000
#define IRQ_GAMEPAK 0x2000

/* keys (KEYINPUT bit order) */
enum {
	GBA_KEY_A = 1 << 0, GBA_KEY_B = 1 << 1, GBA_KEY_SELECT = 1 << 2, GBA_KEY_START = 1 << 3,
	GBA_KEY_RIGHT = 1 << 4, GBA_KEY_LEFT = 1 << 5, GBA_KEY_UP = 1 << 6, GBA_KEY_DOWN = 1 << 7,
	GBA_KEY_R = 1 << 8, GBA_KEY_L = 1 << 9,
};

/* CPSR */
#define PSR_N 0x80000000u
#define PSR_Z 0x40000000u
#define PSR_C 0x20000000u
#define PSR_V 0x10000000u
#define PSR_I 0x00000080u
#define PSR_F 0x00000040u
#define PSR_T 0x00000020u
#define MODE_USR 0x10
#define MODE_FIQ 0x11
#define MODE_IRQ 0x12
#define MODE_SVC 0x13
#define MODE_ABT 0x17
#define MODE_UND 0x1B
#define MODE_SYS 0x1F

/* Our own minimal BIOS image (no Nintendo code): IRQ entry/exit stubs only.
 * SWIs are high-level emulated by the CPU, never executed in the BIOS. */
#define BIOS_IRQ_VECTOR   0x18
#define BIOS_IRQ_ENTRY    0x128
#define BIOS_IRQ_RETURN   0x138

typedef struct {
	uint32_t r[16];
	uint32_t cpsr;
	uint32_t spsr;            /* SPSR of the current mode (0 in usr/sys) */
	uint32_t bank_r13[6], bank_r14[6], bank_spsr[6];
	uint32_t bank_fiq[2][5];  /* r8-r12: [0] everyone else, [1] FIQ */
	uint32_t next_pc;         /* address of the next instruction to execute */
	uint8_t  halted;          /* HALTCNT / SWI Halt: wait for (IE & IF) */
	uint8_t  intr_wait;       /* inside SWI IntrWait: re-run it after each IRQ */
	uint16_t intr_wait_mask;
	uint32_t last_bios_fetch; /* open-bus value for BIOS reads */
} gba_cpu_t;

typedef struct {
	uint32_t src, dst, count;     /* internal (latched) registers */
	uint16_t cnt;                 /* control */
	uint8_t  active;              /* enabled and waiting for its trigger */
} gba_dma_t;

typedef struct {
	uint16_t reload, cnt;
	uint32_t counter;             /* 16.16: integer part is the visible count */
	uint32_t accum;               /* sub-prescaler cycles */
} gba_timer_t;

typedef struct {
	int8_t   fifo[2][32];
	uint8_t  head[2], count[2];
	int8_t   latch[2];            /* current DirectSound output sample */
} gba_dsound_t;

#define GBA_AUDIO_MAX_SPF 1024        /* output samples per frame, max */

typedef struct {
	uint8_t  on, dac, duty, vol, env_dir, env_period, env_timer, len_en;
	uint16_t len, freq;
	int32_t  timer;                   /* GBA cycles to the next duty/sample/LFSR step */
	uint8_t  pos;                     /* duty step / wave sample index */
	/* channel 1 sweep */
	uint8_t  sw_period, sw_timer, sw_shift, sw_dir, sw_on;
	uint16_t sw_shadow;
	/* channel 3 */
	uint8_t  vol_code, force75, bank_mode, bank_play;
	/* channel 4 */
	uint16_t lfsr;
	uint8_t  width7, div, shift;
} gba_psg_ch_t;

typedef struct {
	gba_psg_ch_t ch[4];
	uint8_t  wave[2][16];             /* two banks of wave RAM */
	int32_t  seq_timer;               /* cycles to the next 512 Hz frame-sequencer step */
	uint8_t  seq_step;
	uint32_t time;                    /* cycles of this frame already rendered */
	uint64_t frame_start;             /* nominal start of this frame (g->cycles units) */
	uint32_t spf;                     /* output samples per frame */
	uint32_t out_pos;                 /* samples written this frame */
	int64_t  acc[2];                  /* integral of the current sample (level x cycles) */
	uint32_t acc_t;                   /* cycles integrated into the current sample */
	int32_t  dc_in[2], dc_out[2];     /* DC blocker state (x16) */
	uint8_t  synth;                   /* 0: registers still update, output is silence */
	uint8_t  ds_mute;                 /* 1: DirectSound left out of buf (the MP2K HLE mixer replaces it,
	                                   * gba_mp2k.h); in what was padding, so gba_t and states keep their size */
	int16_t  buf[2 * GBA_AUDIO_MAX_SPF];
} gba_apu_t;
_Static_assert(__builtin_offsetof(gba_apu_t, buf) - __builtin_offsetof(gba_apu_t, synth) == 2,
               "ds_mute must sit in synth's padding (save states)");

typedef struct {
	/* Flash 1M (Macronix MX29L010 IDs) command state machine */
	uint8_t  state, id_mode, bank, erase_armed;
	uint8_t  dirty;               /* written since the host last saved it */
} gba_flash_t;

typedef struct {
	/* Seiko S-3511A on the cart GPIO port (ROM 0x080000C4/C6/C8) */
	uint8_t  pins, dir, readable;
	uint8_t  state;               /* 0 idle, 1 command, 2 data out, 3 data in */
	uint8_t  bits, byte_count, cmd;
	uint8_t  shift, status;
	uint8_t  out[8];
	uint8_t  out_len, out_pos;
	uint8_t  in[8];
	uint32_t time_offset;         /* seconds added to the host clock (game sets the time) */
} gba_rtc_t;

/* The ROM as 16 chunks of 1 MB: chunk c holds ROM offsets [c MB, c+1 MB).
 * Only the first len bytes are stored; the rest of the chunk reads as fill.
 * Lets the device keep each chunk in PSRAM or flash and drop Emerald's zero
 * gaps (14.24 MB flat, 12.48 MB stored). gba_reset() installs a flat map of
 * the ROM it is given; gba_set_rom_map() replaces it. */
typedef struct gba_rom_map {
	const uint8_t *ptr[16];
	uint32_t len[16];
	uint8_t fill[16];
} gba_rom_map_t;
#define GBA_ROM_CHUNK 0x100000u

/* What the PPU reads from the registers to draw one line: captured at the
 * start of the line's HBlank (gba_ppu_capture_line) */
#define GBA_PPU_IO_BYTES 0x58         /* DISPCNT..BLDY */
typedef struct {
	uint8_t  io[GBA_PPU_IO_BYTES];
	int32_t  ref_x[2], ref_y[2];      /* BG2/BG3 internal affine reference points */
	int16_t  y;                       /* the line (a tall frame's extra row: that row, gba_ppu_draw_extra) */
	int8_t   tall_top;                /* the frame's extent, gba_ppu_tall as this line was captured */
	uint8_t  tall_bot;
} gba_ppu_line_t;

/* Tall frames (docs/gba-emerald.md §19): rows above line 0 (tall_top < 0:
 * -tall_top of them, drawn from line 0's registers) and below line 159
 * (tall_bot > 160: rows 160 .. tall_bot - 1, from line 159's), for a picture
 * taller than the GBA's. The caller sets gba_ppu_tall between frames; every
 * capture carries it, so a frame is drawn the way it was set when its lines
 * were captured. The PPU then also lets sprites stand in those rows (a
 * sprite at y 160 .. tall_bot - 1 counts as on screen, not wrapped) and
 * stretches a window that reaches the screen's top or bottom over them.
 * { 0, 160 }: a plain frame, drawn exactly as before. The frame's rows must
 * exist for every y in [tall_top, tall_bot) (gba_frame_row). */
typedef struct { int8_t top; uint8_t bot; } gba_ppu_tall_t;
extern gba_ppu_tall_t gba_ppu_tall;
/* A tall frame places each sprite once: OAM y below tall_bot - this is
 * below line 160, from there up it is above line 0 (wrapped). The slack
 * covers the game hiding a sprite a frame late (gba_emerald.h's culling
 * patches: a sprite leaving the top reads OAM y 216+, but for one frame it
 * may still read a few lines less; 8 = a fast bike's step and more). */
#define GBA_PPU_TALL_SLACK 8

/* Deferred PPU: another core draws the lines (docs/gba-emerald.md, "PPU on
 * core1"). core0 captures each visible line and carries on; the worker draws
 * from the capture and the live video memory. Video memory core0 writes in the
 * meantime must not show on lines captured before the write:
 *  - in the visible part of a frame, a write first waits until every line
 *    captured so far is drawn (Emerald hardly ever does this);
 *  - from VBlank to the next frame (where Emerald does all its uploads),
 *    palette and OAM writes go to back copies and VRAM writes to a log; the
 *    next frame first waits for the worker, then applies them. A VRAM read in
 *    that time applies the log first. The CPU, DMA and BIOS reach video memory
 *    only through gba_mem.c here (the native code's fast path skips it).
 * Exact: pixel- and state-identical to drawing each line at once (run_tests.sh). */
#define GBA_PPU_LOG_MAX 1024
/* Frame skip: skip_frame set before gba_run_frame (only honoured right after
 * a VBlank, when the back copies are live) runs that frame without capturing
 * any line -- it isn't drawn. It stays in VBlank mode throughout (palette/OAM
 * writes to the back copies, VRAM writes to the log), so the lines of the last
 * drawn frame the worker is still on never see it, and core0 doesn't wait for
 * them. The next drawn frame's line 0 syncs as usual. The machine is
 * unaffected: only pixels are dropped (run_tests.sh, skip-defer). */
typedef struct gba_ppu_defer {
	gba_ppu_line_t line[GBA_H];       /* capture s lives in line[s % GBA_H] */
	uint32_t cap_seq;                 /* captures published (core0) */
	uint32_t done_seq;                /* captures drawn (the worker) */
	uint8_t  external;                /* 1: another core draws, core0 only waits; 0: core0 draws when it would wait */
	uint8_t  vblank;                  /* VBlank to the next frame: back copies + log */
	uint8_t  skip_frame;              /* caller: don't draw the next frame */
	uint8_t  skipping;                /* the frame running isn't drawn */
	uint32_t skipped;                 /* frames not drawn */
	uint8_t  pal_back[GBA_PAL_SIZE], oam_back[GBA_OAM_SIZE];
	uint32_t log_n;
	uint32_t log_a[GBA_PPU_LOG_MAX];  /* VRAM offset, bit 31 = a word (else a halfword); GBA_PPU_LOG_RANGE below */
	uint32_t log_v[GBA_PPU_LOG_MAX];
	uint32_t waits, overflows;        /* times core0 waited for the worker; full logs */
	/* A DMA into VRAM (gba_video_write_block) is one range entry, two slots:
	 * log_a = offset | GBA_PPU_LOG_RANGE [| GBA_PPU_LOG_FILL] [| bit 31 word],
	 * log_v = its length in bytes; then log_v = the fill value, or where its
	 * bytes are in stage. A 96 KB VRAM clear is one entry instead of a full
	 * log and a wait for the worker. stage: set by the owner (PSRAM on the
	 * device; NULL = copies go as single writes, as before). Emptied with the log. */
	uint8_t *stage;
	uint32_t stage_cap, stage_used;
} gba_ppu_defer_t;
#define GBA_PPU_LOG_RANGE 0x40000000u
#define GBA_PPU_LOG_FILL  0x20000000u

typedef struct gba {
	gba_cpu_t cpu;

	uint8_t  iwram[GBA_IWRAM_SIZE];
	uint8_t  io[GBA_IO_SIZE];
	uint8_t  pal[GBA_PAL_SIZE];
	uint8_t  oam[GBA_OAM_SIZE];

	const uint8_t *rom;           /* flat ROM (host tools); reads go through rom_map */
	uint32_t rom_size;
	const gba_rom_map_t *rom_map;
	/* the big blocks live outside the struct, so the device can put each
	 * where it is cheapest (gba_set_memory() before gba_reset()) */
	uint8_t *ewram[GBA_EWRAM_PAGES]; /* GBA_EWRAM_PAGE each, in guest order (gba_ewram_at) */
	uint8_t *flash;               /* GBA_FLASH_SIZE, the save chip */
	uint8_t *vram;                /* GBA_VRAM_SIZE (the PPU reads it per pixel: SRAM) */
	uint8_t *bios;                /* GBA_BIOS_SIZE (our 6-instruction stub; rarely read) */
	/* The PPU's output, RGB555: row y (GBA_W pixels) at frame_rows[y], a
	 * table of GBA_H pointers. Rows can be anywhere: the device packs a frame
	 * into whatever SRAM holes it has, in bands. Swap the table to switch
	 * frames. gba_frame_row() for any row. */
	uint16_t **frame_rows;

	gba_dma_t   dma[4];
	gba_timer_t timer[4];
	gba_dsound_t dsound;
	gba_apu_t   apu;
	gba_flash_t flash_ctl;
	gba_rtc_t   rtc;

	/* scheduler */
	uint64_t cycles;              /* total cycles since reset */
	uint32_t line_cycle;          /* cycles into the current line */
	uint16_t vcount;
	uint16_t keys;                /* pressed keys, GBA_KEY_* (active high here) */
	uint32_t frame;               /* frames completed */
	int32_t  run_budget;          /* cycles left in the current CPU slice */
	int32_t  slice_len;           /* cycles the current slice started with */
	int32_t  slice_synced;        /* of those, already applied to the timers */
	uint32_t dma_stall;           /* cycles DMA took from the CPU this slice */
	int32_t  cycle_debt;          /* CPU overshoot past the last scheduler segment, carried over */
	uint64_t line_start;          /* g->cycles at the start of the current line */

	/* PPU internal affine reference points (latched at VBlank, +pb/pd per line) */
	int32_t  bg_ref_x[2], bg_ref_y[2];

	/* frame output: RGB555 as the PPU produced it */

	/* stats for the harness */
	uint32_t swi_count[64];
	uint32_t unknown_op;          /* undefined instructions executed */
	uint64_t instructions;        /* guest instructions executed (perf budget) */
	uint64_t instr_where[4];      /* interpreter: Thumb ROM, Thumb RAM, ARM ROM, ARM other */
	uint64_t idle_skips;          /* times the idle loop was turned into a halt */

	/* Idle loop: a busy-wait whose only exit is an IRQ (Emerald's WaitForVBlank
	 * polls gMain.intrCheck). Reaching idle_pc with no IRQ pending is treated
	 * as Halt. 0 = off. Supplied by the recipe (IDLE) on the device. The lap
	 * after each wake (5 instructions) is done in C when it loops back
	 * (gba_cpu.c idle_lap; exact). */
	uint32_t idle_pc;
	uint8_t  idle_waited;         /* halted at idle_pc; next arrival runs the loop once */

	/* Timer wait (gba_cpu.c, twait): a busy-wait polling a timer's count,
	 * `ldrh r0, [r4]; cmp r0, #imm; bls <itself>` (Emerald's AgbRFU_checkID
	 * looking for a wireless adapter, ~2 ms a lap of 32 ticks, at boot and on
	 * CONTINUE). At its head the interpreter charges every lap that would read
	 * the same count in one go: exact. 0 = off. The .pp image carries it. */
	uint32_t twait_pc;
	uint64_t twait_t;             /* when the last lap started (absolute cycles) */
	uint64_t twait_slice;         /* g->cycles then: the slice it started in */
	uint32_t twait_v;             /* the count that lap read */
	uint64_t twait_skipped;       /* laps charged without running them (stats) */

	/* Checkpoint mode (the recompiler's timing model, docs/gba-emerald.md
	 * section 9). Translated code only stops, takes IRQs and halts at
	 * checkpoints: function entries, loop heads, recipe entries. With
	 * ckpt_bits set, the interpreter does exactly the same, so an interpreter
	 * run and a recompiled run are bit-identical. One bit per halfword of
	 * each translated segment (ROM code, RAM copies); a 0 bit = a translated
	 * instruction that is not a checkpoint. Outside every segment, and on
	 * every untranslated halfword, every instruction is a checkpoint. */
	struct { uint32_t lo, hi; const uint8_t *bits; } ckpt_seg[4];
	int n_ckpt_seg;
	/* native runner: at a checkpoint, return 1 to hand the PC to native code */
	int (*native_ready)(struct gba *g, uint32_t pc);
	uint8_t  want_native;
	uint32_t native_skip_pc;      /* runner: interpret this pc once (after an INTERP stub) */
	/* CPU engine used by the scheduler; NULL = gba_cpu_run (interpreter) */
	int32_t (*cpu_run)(struct gba *g, int32_t cycles);
	/* debugging: called after every interpreted instruction (pc|T, cycles charged) */
	void (*insn_hook)(struct gba *g, uint32_t pc_t, int cost);
	/* deferred PPU (another core draws the lines); NULL = draw each line at once.
	 * Set before gba_reset and the runtime's gba_rt_init; kept across reset and
	 * state loads. */
	gba_ppu_defer_t *ppu_defer;
} gba_t;

/* Hot code that must not run from flash on the device: there it competes with
 * the ROM data (PSRAM) for the 16 KB XIP cache. In SRAM as the GBA core's
 * slice of the game-only RAM region (.game_core_gba, linker_custom.ld): copied
 * in when a GBA session starts, overlaid with the other cores' slices, so
 * other apps don't pay for it. Usage: void GBA_HOT(name)(args).
 *
 * GBA_BSS(name): big ZERO-initialised statics, in the core's state slice
 * (.game_bss_gba, NOLOAD: zeroed by whoever copies the slice in, not by crt0).
 * Never for a static with an initialiser (it would read 0), and anything
 * whose value must survive another core's session in between needs a reset
 * in gba_reset. Usage, as GG_BSS: static T name[n] GBA_BSS(name); */
#if defined(PICO_ON_DEVICE) && PICO_ON_DEVICE
#define GBA_HOT(name) __attribute__((section(".game_core_gba." #name))) name
#define GBA_BSS(name) __attribute__((section(".game_bss_gba." #name)))
#else
#define GBA_HOT(name) name
#define GBA_BSS(name)
#endif

/* Profiling for the device benchmark: every frame's cycles and XIP-cache
 * traffic split into exclusive buckets that add up to the whole frame (a
 * nested part is charged to itself, not to its caller). GBA_PROFILE 0 = no
 * code at all: the host tools, the test gate and a shipping build. */
enum { GBA_PROF_SCHED, GBA_PROF_INTERP, GBA_PROF_NATIVE, GBA_PROF_SLOW, GBA_PROF_BIOS,
       GBA_PROF_DMA, GBA_PROF_APU, GBA_PROF_PPU, GBA_PROF_WAIT, GBA_PROF_N };
#ifndef GBA_PROFILE
#if defined(PICO_ON_DEVICE) && PICO_ON_DEVICE
#define GBA_PROFILE 1   /* the device only runs the core in the benchmark so far */
#else
#define GBA_PROFILE 0
#endif
#endif
#if GBA_PROFILE
#include "hardware/regs/addressmap.h"
#include "hardware/regs/m33.h"
#include "hardware/regs/xip.h"
typedef struct { uint32_t cyc, acc, hit, n; } gba_prof_bucket_t;
extern gba_prof_bucket_t gba_prof[GBA_PROF_N];
extern uint32_t gba_prof_cur, gba_prof_c0, gba_prof_a0, gba_prof_h0;
#define GBA_PROF_REG(a) (*(volatile uint32_t *) (uintptr_t) (a))
/* charge everything since the last switch to the current bucket, then make b current */
static inline uint32_t gba_prof_switch(uint32_t b) {
	uint32_t c = GBA_PROF_REG(PPB_BASE + M33_DWT_CYCCNT_OFFSET);
	uint32_t a = GBA_PROF_REG(XIP_CTRL_BASE + XIP_CTR_ACC_OFFSET);
	uint32_t h = GBA_PROF_REG(XIP_CTRL_BASE + XIP_CTR_HIT_OFFSET);
	gba_prof_bucket_t *p = &gba_prof[gba_prof_cur];
	p->cyc += c - gba_prof_c0;
	p->acc += a - gba_prof_a0;
	p->hit += h - gba_prof_h0;
	gba_prof_c0 = c;
	gba_prof_a0 = a;
	gba_prof_h0 = h;
	uint32_t prev = gba_prof_cur;
	gba_prof_cur = b;
	return prev;
}
#define GBA_PROF_BEGIN(b) const uint32_t gba_prof_prev_ = gba_prof_switch(b); ++gba_prof[b].n
#define GBA_PROF_END() ((void) gba_prof_switch(gba_prof_prev_))
#else
#define GBA_PROF_BEGIN(b) ((void) 0)
#define GBA_PROF_END() ((void) 0)
#endif

/* ---------------------------------------------------------------- API */
void gba_reset(gba_t *g, const uint8_t *rom, uint32_t rom_size);
void gba_set_rom_map(gba_t *g, const gba_rom_map_t *map);  /* kept across reset and state loads */
/* the blocks outside gba_t: before gba_reset; kept across reset and state loads */
typedef struct {
	uint8_t *ewram[GBA_EWRAM_PAGES];   /* each 4 KB page anywhere (no two the same) */
	uint8_t *flash, *vram, *bios;
	uint16_t **frame_rows;             /* GBA_H row pointers (gba_t.frame_rows) */
} gba_memory_t;
/* row y of the frame; always inlined: SRAM code calls it */
static inline __attribute__((always_inline)) uint16_t *gba_frame_row(const struct gba *g, int32_t y) {   /* (y < 0: a tall frame's rows above) */
	return g->frame_rows[y];
}
void gba_set_memory(gba_t *g, const gba_memory_t *m);
void gba_run_frame(gba_t *g);                 /* one full 228-line frame */

/* memory (GBA addresses; the CPU and the recompiled code use these) */
uint8_t  gba_read8(gba_t *g, uint32_t a);
uint16_t gba_read16(gba_t *g, uint32_t a);    /* a must be halfword aligned */
uint32_t gba_read32(gba_t *g, uint32_t a);    /* a must be word aligned */
void gba_write8(gba_t *g, uint32_t a, uint8_t v);
void gba_write16(gba_t *g, uint32_t a, uint16_t v);
void gba_write32(gba_t *g, uint32_t a, uint32_t v);

/* I/O (gba_io.c) */
uint16_t gba_io_read16(gba_t *g, uint32_t off);
void gba_io_write16(gba_t *g, uint32_t off, uint16_t v);
void gba_io_write8(gba_t *g, uint32_t off, uint8_t v);
void gba_irq_raise(gba_t *g, uint16_t bits);
int  gba_irq_pending(gba_t *g);               /* IME && (IE & IF) */
void gba_dma_trigger(gba_t *g, int timing);   /* 1 = VBlank, 2 = HBlank, 3 = special */
void gba_timers_advance(gba_t *g, uint32_t cycles);
uint32_t gba_timers_next_event(gba_t *g);     /* cycles until the next overflow (or ~0) */
int gba_timer_peek(const gba_t *g, int i, int32_t budget, uint16_t *out);   /* 1: *out = count now, nothing advanced */

/* CPU (gba_cpu.c) */
void gba_cpu_reset(gba_t *g);
int32_t gba_cpu_run(gba_t *g, int32_t cycles); /* returns cycles executed */
void gba_cpu_set_mode(gba_t *g, uint32_t mode);
int  gba_cpu_is_checkpoint(const gba_t *g, uint32_t pc, int thumb);
/* Flash program loop (gba_cpu.c, fprog): the head of the byte loop in
 * Emerald's ProgramFlashSector_MX, where the interpreter does the bytes of a
 * sector itself -- an in-game SAVE writes ~56 KB a byte at a time, each one
 * ~20 I/O and flash accesses plus a poll through code in RAM, which ran far
 * slower than real time on the device. Not exact like twait: see gba_cpu.c.
 * 0 = off. The .pp image carries it (like twait_pc); kept out of gba_t so
 * save states keep their layout. */
void     gba_set_fprog_pc(uint32_t pc);
uint32_t gba_get_fprog_pc(void);
uint64_t gba_fprog_bytes(void);               /* bytes it programmed (stats) */
/* The game's music mixer (gba_mix.c): SoundMainRAM's entry in IWRAM, where
 * the interpreter, when mix_on, does what the mixer does to the channels
 * without mixing them (the MP2K HLE plays them instead: gba_mp2k.h), and
 * charges the game the mixer's exact cycles. mix_pc = 0: off. The .pp image
 * carries mix_pc (like fprog_pc); mix_on is the session's (the HLE running).
 * Kept out of gba_t so save states keep their layout. */
void     gba_set_mix_pc(uint32_t pc);
uint32_t gba_get_mix_pc(void);
void     gba_set_mix_on(int on);
uint32_t gba_mix_runs(void);                   /* frames the stub mixed (stats) */
/* The flash read loop (gba_cpu.c, fread): ReadFlash_Core, which Emerald copies
 * onto the stack to read the save chip a byte at a time (all 128 KB at boot and
 * on CONTINUE). Exact. Found by its code when native code jumps into it: the
 * runtime calls gba_fread_probe on a MISS exit into IWRAM. Kept out of gba_t
 * so save states keep their layout. */
void     gba_fread_probe(gba_t *g, uint32_t pc);
/* Resume after an INTERP stub (gba_cpu.c): native code hands one instruction
 * it can't translate (MRS/MSR, exception returns, ...) to the interpreter.
 * Without this the interpreter carries on to the next checkpoint -- for
 * Emerald's IRQ handler (IntrMain: an MRS near its top) that was ~50 ARM
 * instructions per IRQ, 148 HBlank IRQs a frame in the battle transitions.
 * The runner sets gba_resume_pc to the instruction after the stub; arriving
 * there (not a checkpoint), the interpreter asks native_ready and hands over.
 * The image indexes those points (gba_pp.h v6). Exact: native code charges
 * the interpreter's costs and checks the budget and IRQs at the same
 * checkpoints; entering at a block start changes nothing but who runs it. A
 * stale value is harmless (any indexed point is a valid entry). */
extern uint32_t gba_resume_pc;
/* One ARM instruction at pc through the interpreter (its cost): the native
 * code's MRS/MSR (gba_rec.h SYSREG) */
int gba_cpu_step_arm(gba_t *g, uint32_t pc);
/* The IRQ path in C (gba_cpu.c, irq_fast): our BIOS stub (entry at 0x18,
 * return at 0x138) and Emerald's IntrMain (IWRAM irq_pc, ARM) from the IRQ
 * up to the call into the game's handler, and from the handler's return
 * (irq_pc + GBA_IRQ_RET_OFF, IntrMain_RetAddr) back to the code the IRQ
 * stopped. Exact: what each instruction does and costs, stopping at the same
 * checkpoints with the same state. The battle transitions take an HBlank
 * IRQ on every line (229 a frame); the path was ~18 slow calls, an
 * interpreter round trip and the BIOS stub interpreted, every IRQ, and the
 * frame took ~25 ms on the device (docs/gba-emerald.md, "Diagnosis
 * 2026-11-27"). The handler itself stays native. irq_pc = 0: off. The .pp
 * image carries irq_pc (v8): the translator makes the return point an
 * interpreter stub, so native code hands it over. Kept out of gba_t. */
#define GBA_IRQ_RET_OFF 0x12Cu
void     gba_set_irq_pc(uint32_t pc);
uint32_t gba_get_irq_pc(void);
void     gba_set_irq_on(int on);                 /* host: 0 = the real code throughout */
uint32_t gba_irq_fast_n(void);                   /* IRQs it took (stats) */
uint32_t gba_idle_laps(void);                    /* idle-loop laps done in C (stats) */
void     gba_set_fread_on(int on);              /* host: 0 = the real loop throughout */
uint64_t gba_fread_bytes(void);                 /* bytes it copied (stats) */
int      gba_mix_stub(gba_t *g);               /* the interpreter, at mix_pc: 1 = handled */
/* what SoundMainRAM does to the channels (chans: si + 0x50, or a copy of it),
 * and the cycles it costs (tools/gba_host checks both against the real code) */
uint32_t gba_mix_model(gba_t *g, const uint8_t *si, uint8_t *chans);
/* the interpreter's load semantics, shared with the recompiler's helpers */
uint32_t gba_ld32_rot(gba_t *g, uint32_t a);    /* LDR: unaligned rotates */
uint32_t gba_ld16_rot(gba_t *g, uint32_t a);    /* LDRH: odd address rotates */
uint32_t gba_ld16_signed(gba_t *g, uint32_t a); /* LDRSH: odd address = LDRSB */

/* BIOS HLE (gba_bios.c) */
void gba_bios_init(gba_t *g);
int  gba_bios_swi(gba_t *g, uint32_t num, int thumb); /* returns extra cycles */

/* PPU (gba_ppu.c) */
void gba_ppu_reset(void);                     /* gba_reset: the PPU's own state back to power-on */
/* OAM's generation: bumped whenever g->oam itself changes (not the deferred
 * PPU's back copy), so the PPU rebuilds its sprite candidates only then --
 * one word compared a line instead of 128 (docs/gba-emerald.md, run 57). Every
 * writer of g->oam calls gba_ppu_oam_touch: gba_ppu_sync's copy, mid-frame
 * and non-deferred writes, the BIOS RAM reset, a state load. With the deferred
 * PPU those all happen with the worker drained, so it never sees OAM change
 * under a line it is drawing. */
extern volatile uint32_t gba_ppu_oam_gen;
static inline void gba_ppu_oam_touch(void) { gba_ppu_oam_gen = gba_ppu_oam_gen + 1u; }
void gba_ppu_render_line(gba_t *g, int y);    /* capture + draw at once */
void gba_ppu_capture_line(const gba_t *g, gba_ppu_line_t *ln, int y);
void gba_ppu_draw_line(gba_t *g, const gba_ppu_line_t *ln);
/* Row r of a tall frame outside lines 0-159, from capture c (line 0's for a
 * row above, line 159's for one below): c's registers, the affine BGs'
 * reference points stepped r - c->y lines. */
void gba_ppu_draw_extra(gba_t *g, const gba_ppu_line_t *c, int r);
/* deferred PPU (gba_io.c): the worker's step (draw the next captured line;
 * 0 = none waiting), and everything drawn + applied (frame boundary, states) */
int  gba_ppu_defer_step(gba_t *g);
void gba_ppu_defer_extras(gba_t *g, const gba_ppu_line_t *ln);   /* (the step's: a tall frame's extra rows) */
void gba_ppu_sync(gba_t *g);
/* called between the parts of drawing a line (each a few thousand cycles):
 * the core that draws also feeds the display, which can't wait a whole line.
 * NULL = nothing to do (the host, and core0 drawing). */
extern void (*gba_ppu_yield)(void);
/* called over and over while core0 waits for the worker (another core draws:
 * external), so the waiting core can do other work meanwhile (the device's
 * scanout). NULL = just spin (the host). */
extern void (*gba_ppu_wait)(void);
/* video memory as core0 must see it now (gba_mem.c, deferred PPU) */
uint8_t *gba_video_read_ptr(gba_t *g, uint32_t region, uint32_t off);
void gba_video_write(gba_t *g, uint32_t region, uint32_t off, uint32_t v, int size);
/* len bytes (a multiple of unit, 2 or 4) into VRAM at off, none past a mirror
 * edge: copied from src, or src NULL = unit-sized fill values. Leaves video
 * memory as len / unit gba_video_write calls would (gba_io.c; DMA) */
void gba_video_write_block(gba_t *g, uint32_t off, const uint8_t *src, uint32_t fill, uint32_t len, int unit);
void gba_ppu_vblank_latch(gba_t *g);
void gba_ppu_affine_line_step(gba_t *g);

/* save chip + RTC (gba_cart.c) */
uint8_t gba_flash_read(gba_t *g, uint32_t a);
void    gba_flash_write(gba_t *g, uint32_t a, uint8_t v);
int     gba_gpio_read(gba_t *g, uint32_t a, uint16_t *out);  /* 1 if handled */
int     gba_gpio_write(gba_t *g, uint32_t a, uint16_t v);    /* 1 if handled */
/* The RTC's footer in a .sav, after the 128 KB save chip, as mGBA writes it
 * (so a .sav moves between the device and mGBA either way): the date/time in
 * BCD (year, month, day, weekday, hour, minute, second), the status/control
 * byte, then the host's unix time when they were read (uint64, little-endian).
 * load: 0 = the clock now runs from it, -1 = not a valid footer (ignored). */
#define GBA_RTC_FOOTER_SIZE 16
void    gba_rtc_footer_save(const gba_t *g, uint8_t out[GBA_RTC_FOOTER_SIZE]);
int     gba_rtc_footer_load(gba_t *g, const uint8_t in[GBA_RTC_FOOTER_SIZE]);

/* sound (gba_apu.c): DirectSound A/B + the four PSG channels, rendered to
 * apu.spf stereo samples per frame in apu.buf (filled by gba_run_frame) */
#define GBA_FRAME_CYCLES (GBA_CYCLES_LINE * GBA_LINES)   /* 280896 */
void gba_apu_reset(gba_t *g, uint32_t samples_per_frame);
void gba_apu_sync(gba_t *g);                  /* render up to the current CPU time */
void gba_apu_write(gba_t *g, uint32_t off, uint16_t v);  /* 0x060-0x09F, after sync */
uint16_t gba_apu_read(gba_t *g, uint32_t off);
void gba_apu_end_frame(gba_t *g);

/* save states (gba_state.c): taken between frames. A state is this build's
 * gba_t with a header; a build with a different layout refuses it. */
size_t gba_state_size(void);
void gba_state_save(gba_t *g, uint8_t *buf);   /* syncs a deferred PPU first */
int  gba_state_load(gba_t *g, const uint8_t *buf, size_t len);  /* 0 = ok */
/* The same in pieces through io(ctx, buf, len) (0 = ok), for a front end with
 * no buffer as big as a state (~520 KB: EWRAM, the save chip and VRAM). Both
 * buffer versions above go through these. load: len is what the source holds;
 * 0 = loaded, -1 = refused (header, size: nothing changed), -2 = a read failed
 * part way (the machine is in pieces: reset it). */
typedef int (*gba_state_io_fn)(void *ctx, void *buf, size_t len);
int  gba_state_save_stream(gba_t *g, gba_state_io_fn write, void *ctx);   /* 0 = ok */
int  gba_state_load_stream(gba_t *g, gba_state_io_fn read, void *ctx, size_t len);

/* host hooks (provided by the harness / front end) */
/* profiling (device benchmark): when set, gba_run_frame adds the time spent
 * in gba_ppu_render_line to gba_prof_ppu, in gba_prof_now() units */
extern uint32_t (*gba_prof_now)(void);
extern uint32_t gba_prof_ppu;
uint32_t gba_host_unix_time(void);
void gba_host_log(const char *fmt, ...);

/* the host byte for EWRAM guest address/offset a (mirrors every 256 KB). An
 * aligned halfword or word never straddles a page. */
static inline uint8_t *gba_ewram_at(const gba_t *g, uint32_t a) {
	return g->ewram[(a >> GBA_EWRAM_PAGE_BITS) & (GBA_EWRAM_PAGES - 1)] + (a & (GBA_EWRAM_PAGE - 1));
}

static inline uint16_t gba_io16(const gba_t *g, uint32_t off) {
	return (uint16_t) (g->io[off] | (g->io[off + 1] << 8));
}
static inline void gba_io16_set(gba_t *g, uint32_t off, uint16_t v) {
	g->io[off] = (uint8_t) v;
	g->io[off + 1] = (uint8_t) (v >> 8);
}

#endif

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
	int16_t  buf[2 * GBA_AUDIO_MAX_SPF];
} gba_apu_t;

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

typedef struct gba {
	gba_cpu_t cpu;

	uint8_t  bios[GBA_BIOS_SIZE];
	uint8_t  iwram[GBA_IWRAM_SIZE];
	uint8_t  io[GBA_IO_SIZE];
	uint8_t  pal[GBA_PAL_SIZE];
	uint8_t  vram[GBA_VRAM_SIZE];
	uint8_t  oam[GBA_OAM_SIZE];

	const uint8_t *rom;           /* flat ROM (host tools); reads go through rom_map */
	uint32_t rom_size;
	const gba_rom_map_t *rom_map;
	/* the two big blocks live outside the struct (the device keeps them in
	 * PSRAM, the rest in SRAM): gba_set_memory() before gba_reset() */
	uint8_t *ewram;               /* GBA_EWRAM_SIZE */
	uint8_t *flash;               /* GBA_FLASH_SIZE, the save chip */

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
	uint16_t frame_buf[GBA_W * GBA_H];

	/* stats for the harness */
	uint32_t swi_count[64];
	uint32_t unknown_op;          /* undefined instructions executed */
	uint64_t instructions;        /* guest instructions executed (perf budget) */
	uint64_t instr_where[4];      /* interpreter: Thumb ROM, Thumb RAM, ARM ROM, ARM other */
	uint64_t idle_skips;          /* times the idle loop was turned into a halt */

	/* Idle loop: a busy-wait whose only exit is an IRQ (Emerald's WaitForVBlank
	 * polls gMain.intrCheck). Reaching idle_pc with no IRQ pending is treated
	 * as Halt. 0 = off. Supplied by the recipe (IDLE) on the device. */
	uint32_t idle_pc;
	uint8_t  idle_waited;         /* halted at idle_pc; next arrival runs the loop once */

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
} gba_t;

/* ---------------------------------------------------------------- API */
void gba_reset(gba_t *g, const uint8_t *rom, uint32_t rom_size);
void gba_set_rom_map(gba_t *g, const gba_rom_map_t *map);  /* kept across reset and state loads */
void gba_set_memory(gba_t *g, uint8_t *ewram, uint8_t *flash);   /* before gba_reset; kept likewise */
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

/* CPU (gba_cpu.c) */
void gba_cpu_reset(gba_t *g);
int32_t gba_cpu_run(gba_t *g, int32_t cycles); /* returns cycles executed */
void gba_cpu_set_mode(gba_t *g, uint32_t mode);
int  gba_cpu_is_checkpoint(const gba_t *g, uint32_t pc, int thumb);
/* the interpreter's load semantics, shared with the recompiler's helpers */
uint32_t gba_ld32_rot(gba_t *g, uint32_t a);    /* LDR: unaligned rotates */
uint32_t gba_ld16_rot(gba_t *g, uint32_t a);    /* LDRH: odd address rotates */
uint32_t gba_ld16_signed(gba_t *g, uint32_t a); /* LDRSH: odd address = LDRSB */

/* BIOS HLE (gba_bios.c) */
void gba_bios_init(gba_t *g);
int  gba_bios_swi(gba_t *g, uint32_t num, int thumb); /* returns extra cycles */

/* PPU (gba_ppu.c) */
void gba_ppu_render_line(gba_t *g, int y);
void gba_ppu_vblank_latch(gba_t *g);
void gba_ppu_affine_line_step(gba_t *g);

/* save chip + RTC (gba_cart.c) */
uint8_t gba_flash_read(gba_t *g, uint32_t a);
void    gba_flash_write(gba_t *g, uint32_t a, uint8_t v);
int     gba_gpio_read(gba_t *g, uint32_t a, uint16_t *out);  /* 1 if handled */
int     gba_gpio_write(gba_t *g, uint32_t a, uint16_t v);    /* 1 if handled */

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
void gba_state_save(const gba_t *g, uint8_t *buf);
int  gba_state_load(gba_t *g, const uint8_t *buf, size_t len);  /* 0 = ok */

/* host hooks (provided by the harness / front end) */
/* profiling (device benchmark): when set, gba_run_frame adds the time spent
 * in gba_ppu_render_line to gba_prof_ppu, in gba_prof_now() units */
extern uint32_t (*gba_prof_now)(void);
extern uint32_t gba_prof_ppu;
uint32_t gba_host_unix_time(void);
void gba_host_log(const char *fmt, ...);

static inline uint16_t gba_io16(const gba_t *g, uint32_t off) {
	return (uint16_t) (g->io[off] | (g->io[off + 1] << 8));
}
static inline void gba_io16_set(gba_t *g, uint32_t off, uint16_t v) {
	g->io[off] = (uint8_t) v;
	g->io[off + 1] = (uint8_t) (v >> 8);
}

#endif

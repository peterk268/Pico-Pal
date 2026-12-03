/*
 * gg_system.c -- Game Gear / Master System core glue. RP2350-GBC, GPLv3.
 *
 * The platform side of the vendored SMS Plus hardware code (ext/smsplus):
 * the globals it expects, the MAME-style CPU interface over our Z80
 * (ext/z80), palette and line callbacks, and the API in gg_api.h. Replaces
 * pico-smsplus's system.c, which was mostly that project's own platform code
 * (FatFs save states, YM2413, MAME cores).
 */
#include "../../ext/smsplus/shared.h"
#include "../../ext/z80/z80.h"
#include "gg_api.h"
#include "gg_psg.h"

/* ---- Globals the SMS Plus code expects --------------------------------- */
/* All zero-initialised and set up by gg_load(), so they live in the GG state
 * slice of the game-only RAM region rather than in every app's .bss. */
t_bitmap bitmap GG_BSS(bitmap);
t_snd    snd GG_BSS(snd);
t_cart   cart GG_BSS(cart);
t_input  input GG_BSS(input);
/* Word-aligned: the front end copies lines out a word at a time. */
uint8_t  smsBufferLine[SMS_WIDTH] __attribute__((aligned(4))) GG_BSS(smsBufferLine);
uint8_t *cpu_readmap[8] GG_BSS(cpu_readmap);
uint8_t *cpu_writemap[8] GG_BSS(cpu_writemap);

/* ---- Core state (GG slice of the game-only RAM region) ------------------ */
static z80      cpu GG_BSS(cpu);
static uint8_t  work_ram[RAMSIZE] GG_BSS(work_ram);          /* 8 KB */
static int16_t  snd_l[GG_MAX_AUDIO_SAMPLES] GG_BSS(snd_l);
static int16_t  snd_r[GG_MAX_AUDIO_SAMPLES] GG_BSS(snd_r);
static uint16_t pal565[PALETTE_SIZE] GG_BSS(pal565);
static uint32_t pal_epoch GG_BSS(pal_epoch);
static int    (*irq_ack)(int) GG_BSS(irq_ack);
static uint32_t vint_pc GG_BSS(vint_pc);   /* gg_debug_vint_pc() */
static void free_buffers(void);

/* ---- CPU: MAME-style interface (smsplus_port.h) ------------------------- */
void z80_reset(void *param)
{
	(void)param;
	z80_init(&cpu);
}

int in_ram(z80_execute)(int cycles)
{
	z80_run(&cpu, (unsigned long)cycles);
	return cycles;
}

int in_ram(z80_cycles_left)(void)
{
	const long left = (long)(cpu.run_end - cpu.cyc);
	return left > 0 ? (int)left : 0;
}

void in_ram(z80_set_irq_line)(int irqline, int state)
{
	(void)irqline;
	/* First assertion of the FRAME interrupt this frame (status bit 7, after
	 * the last active line): note where the CPU was (gg_debug_vint_pc). */
	if (state != CLEAR_LINE && vint_pc == 0xFFFFFFFFu && (vdp.status & 0x80) &&
	    vdp.line > VDP_LINES)
		vint_pc = cpu.pc;
	/* The SMS/GG ignores the vector (IM 1); the ack callback returns 0xFF. */
	z80_set_int(&cpu, state != CLEAR_LINE, irq_ack ? (uint8_t)irq_ack(0) : 0xFF);
}

void z80_set_nmi_line(int state)
{
	if (state == ASSERT_LINE) z80_gen_nmi(&cpu);
}

void z80_set_reg(int regnum, unsigned val)
{
	if (regnum == Z80_SP) cpu.sp = (uint16_t)val;
	else if (regnum == Z80_PC) cpu.pc = (uint16_t)val;
}

void z80_set_irq_callback(int (*callback)(int))
{
	irq_ack = callback;
}

/* ---- Not ported --------------------------------------------------------- */
extern uint8 *linebuf;   /* render.c */

/* TMS9918 modes (smsplus_port.h): draw the backdrop. */
void tms_render_bg(int line)  { (void)line; memset(linebuf, BACKDROP_COLOR, SMS_WIDTH); }
void tms_render_obj(int line) { (void)line; }

/* No YM2413. */
void ym2413_write(int chip, int offset, int data) { (void)chip; (void)offset; (void)data; }
void in_ram(system_mix_fm)(int16_t *left, int16_t *right, int n) { (void)left; (void)right; (void)n; }

/* ---- Palette ------------------------------------------------------------ */
/* Game Gear CRAM: 12-bit, byte 0 = GGGGRRRR, byte 1 = ----BBBB. All 4 bits
 * of each channel are kept (4096 colours), widened by bit replication. */
void in_ram(sms_palette_syncGG)(int index)
{
	const uint8_t lo = vdp.cram[(index << 1) | 0];
	const uint8_t hi = vdp.cram[(index << 1) | 1];
	const unsigned r4 = lo & 0x0F, g4 = lo >> 4, b4 = hi & 0x0F;
	const unsigned r5 = (r4 << 1) | (r4 >> 3);
	const unsigned g6 = (g4 << 2) | (g4 >> 2);
	const unsigned b5 = (b4 << 1) | (b4 >> 3);
	pal565[index & 31] = (uint16_t)((r5 << 11) | (g6 << 5) | b5);
	pal_epoch++;
}

/* Master System CRAM: 6-bit, --BBGGRR. */
void in_ram(sms_palette_sync)(int index)
{
	static const uint8_t lvl5[4] = { 0, 10, 21, 31 };
	static const uint8_t lvl6[4] = { 0, 21, 42, 63 };
	const uint8_t c = vdp.cram[index & 31];
	pal565[index & 31] = (uint16_t)((lvl5[c & 3] << 11) | (lvl6[(c >> 2) & 3] << 5) | lvl5[(c >> 4) & 3]);
	pal_epoch++;
}

/* SG-1000 / TMS modes: not ported, black. */
void sms_palette_syncSG(int index)
{
	pal565[index & 31] = 0;
	pal_epoch++;
}

/* ---- Video -------------------------------------------------------------- */
extern int render_frame_h;   /* render.c */

void in_ram(sms_render_line)(int line, const uint8_t *buffer)
{
	if (!IS_GG) {
		/* Master System: the full 256-pixel line, lines 0..render_frame_h-1
		   (the front end scales it, gpu.h INDEXED FRAMES). */
		if (line >= 0 && line < render_frame_h)
			sms_line_out((unsigned)line, buffer, (unsigned)render_frame_h);
		return;
	}
	line -= 24;           /* the GG window is active lines 24..167 */
	if (line < 0 || line >= GG_SCREEN_H) return;
	gg_line_out((unsigned)line, buffer ? buffer + 48 : NULL);   /* ...and columns 48..207 */
}

/* Called per line by the front end's gg_line_out(), so in the GG slice too. */
const uint16_t *in_ram(gg_palette)(void)    { return pal565; }
uint32_t        in_ram(gg_palette_epoch)(void) { return pal_epoch; }

/* ---- Memory ------------------------------------------------------------- */
/* The Mode 4 tile cache: an index (512 tiles x 4 flips, int16 = 4 KB), a used
 * flag per slot, and the store (64 B per cached tile, up to 512 = 32 KB).
 *
 * On the device it lives in the parts of the game-only RAM region that GB's
 * bigger slices own and GG's leave empty while GG runs: after GG's code, and
 * after GG's state (linker_custom.ld). So it costs no heap, and the region
 * does not grow for everyone. Whatever does not fit comes from the heap. The
 * cart RAM (32 KB) is heap -- a GB session's cart RAM takes the same place. */
int gg_cache_tiles GG_BSS(gg_cache_tiles);   /* CACHEDTILES (shared.h) */
static uint8_t heap_bufs GG_BSS(heap_bufs);  /* which buffers came from malloc */
#define HEAP_INDEX 1u
#define HEAP_USED  2u
#define HEAP_STORE 4u
#define CACHE_INDEX_BYTES (512 * 4 * sizeof(int16))
#define CACHE_MIN_TILES   256

#ifndef GG_HOST
extern char __game_core_gg_end__[], __game_core_end__[];
extern char __game_bss_gg_end__[], __game_bss_end__[];
#endif

static void *arena_take(uintptr_t *cur, uintptr_t end, size_t n)
{
	const uintptr_t p = (*cur + 7u) & ~(uintptr_t)7u;
	if (p + n > end) return NULL;
	*cur = p + n;
	return (void *)p;
}

static void free_buffers(void)
{
	if (heap_bufs & HEAP_INDEX) free(cachePtr);
	if (heap_bufs & HEAP_USED)  free(cacheStoreUsed);
	if (heap_bufs & HEAP_STORE) free(cacheStore);
	cachePtr = NULL;
	cacheStoreUsed = NULL;
	cacheStore = NULL;
	heap_bufs = 0;
	free(sms.sram);
	sms.sram = NULL;
}

static bool alloc_buffers(void)
{
	uintptr_t a1 = 0, e1 = 0, a2 = 0, e2 = 0;   /* code gap, state gap */
#ifndef GG_HOST
	a1 = (uintptr_t)__game_core_gg_end__; e1 = (uintptr_t)__game_core_end__;
	a2 = (uintptr_t)__game_bss_gg_end__;  e2 = (uintptr_t)__game_bss_end__;
#endif
	heap_bufs = 0;

	/* Index and used flags: the smaller gap first. */
	cachePtr = arena_take(&a1, e1, CACHE_INDEX_BYTES);
	if (!cachePtr) cachePtr = arena_take(&a2, e2, CACHE_INDEX_BYTES);
	if (!cachePtr) { cachePtr = malloc(CACHE_INDEX_BYTES); heap_bufs |= HEAP_INDEX; }
	cacheStoreUsed = arena_take(&a1, e1, 512);
	if (!cacheStoreUsed) cacheStoreUsed = arena_take(&a2, e2, 512);
	if (!cacheStoreUsed) { cacheStoreUsed = malloc(512); heap_bufs |= HEAP_USED; }

	/* Store: as many tiles as the state gap holds, up to 512. */
	size_t room = (e2 > ((a2 + 7u) & ~(uintptr_t)7u)) ? (size_t)(e2 - ((a2 + 7u) & ~(uintptr_t)7u)) : 0;
	int tiles = (int)(room / 64u);
	if (tiles > 512) tiles = 512;
	if (tiles >= CACHE_MIN_TILES) {
		cacheStore = arena_take(&a2, e2, (size_t)tiles * 64u);
	} else {
		tiles = 512;
#ifdef GG_HOST
		/* The device's count (the state gap holds 462 tiles in the current
		   layout), so host runs evict as the device does.
		   GG_HOST_CACHE_TILES=n overrides it. */
		tiles = getenv("GG_HOST_CACHE_TILES") ? atoi(getenv("GG_HOST_CACHE_TILES")) : 462;
		if (tiles < 64 || tiles > 512) tiles = 512;
#endif
		cacheStore = malloc((size_t)tiles * 64u);
		heap_bufs |= HEAP_STORE;
	}
	gg_cache_tiles = tiles;

	sms.sram = (uint8 *)malloc(SRAMSIZE);
	if (!cachePtr || !cacheStoreUsed || !cacheStore || !sms.sram) {
		free_buffers();
		return false;
	}
	memset(cachePtr, 0, CACHE_INDEX_BYTES);
	memset(cacheStoreUsed, 0, 512);
	memset(cacheStore, 0, (size_t)tiles * 64u);
	memset(sms.sram, 0, SRAMSIZE);
	return true;
}

/* ---- Audio modes -------------------------------------------------------- */
/* Normal: each frame renders samples_per_frame samples. Turbo: each frame
 * renders HALF that, at twice the chip time per sample, into alternate halves
 * of the buffer -- so the buffer the front end plays (every other frame in
 * turbo) holds two frames back to back: continuous, pitched-up fast-forward
 * audio, as the GB core's merged window gives. */
static uint16_t spf GG_BSS(spf);               /* samples per frame */
static uint8_t  audio_half GG_BSS(audio_half);
static uint8_t  audio_slot GG_BSS(audio_slot); /* half the next frame writes */
static uint8_t  audio_last GG_BSS(audio_last); /* half the last frame wrote */

void gg_set_audio_turbo(bool on)
{
	if ((uint8_t)on == audio_half) return;
	audio_half = on;
	audio_slot = audio_last = 0;
	snd.bufsize = on ? spf / 2 : spf;
	snd.buffer[0] = snd_l;
	snd.buffer[1] = snd_r;
	gg_psg_set_rate(on ? 22050 : 44100);
	memset(snd_l, 0, sizeof(snd_l));
	memset(snd_r, 0, sizeof(snd_r));
}

void gg_set_audio_synth(bool on)
{
	gg_psg_set_synth(on);
}

/* ---- System ------------------------------------------------------------- */
static uint8_t sram_used GG_BSS(sram_used);   /* the game has used its cart RAM */

void system_reset(void)
{
	cpu_reset();
	vdp_reset();
	sms_reset();      /* keeps cart RAM, as the console's reset does (sms.c) */
	render_reset();
	gg_psg_reset(audio_half ? 22050 : 44100);
}

bool gg_load(const uint8_t *rom, size_t size, bool game_gear, unsigned samples_per_frame)
{
	if (samples_per_frame == 0 || samples_per_frame > GG_MAX_AUDIO_SAMPLES ||
	    (samples_per_frame & 1)) return false;
	free_buffers();

	load_rom((uintptr_t)rom, (int)size, game_gear ? TYPE_GG : TYPE_SMS);
	if (!alloc_buffers()) return false;
	sms.ram = work_ram;
	sram_used = 0;

	memset(&snd, 0, sizeof(snd));
	snd.enabled   = 1;
	spf           = (uint16_t)samples_per_frame;
	snd.bufsize   = (int)samples_per_frame;
	snd.buffer[0] = snd_l;
	snd.buffer[1] = snd_r;
	audio_half = audio_slot = audio_last = 0;
	memset(&input, 0, sizeof(input));

	vdp_init();
	sms_init();      /* cpu_reset() + sms_reset(): memory map from the mapper */
	render_init();   /* palette + tile cache invalidation, viewport */
	gg_psg_reset(44100);
	gg_psg_set_synth(true);
	return true;
}

void gg_unload(void)
{
	free_buffers();
}

void gg_reset(void)
{
	system_reset();
}

void in_ram(gg_run_frame)(bool render)
{
	vint_pc = 0xFFFFFFFFu;
	if (audio_half) {
		snd.buffer[0] = snd_l + audio_slot * (spf / 2);
		snd.buffer[1] = snd_r + audio_slot * (spf / 2);
	}
	sms_frame(render ? 0 : 1);
	if (audio_half) {
		audio_last = audio_slot;
		audio_slot ^= 1;
	}
	if (sms.save) sram_used = 1;
}

uint32_t gg_debug_vint_pc(void) { return vint_pc; }
uint32_t gg_debug_pc(void) { return cpu.pc; }
uint32_t gg_debug_cache_evictions(void) { return gg_cache_evictions; }
uint8_t *gg_debug_ram(void) { return work_ram; }
bool gg_debug_dead(void) { return cpu.halted && !cpu.iff1 && !cpu.nmi_pending; }
#ifdef GG_HOST
void gg_debug_cycles_wrap_in(uint64_t wrap_in)
{
	const unsigned long c = (unsigned long)(0 - wrap_in);
	cpu.run_end = c + (cpu.run_end - cpu.cyc);
	cpu.cyc = c;
}
#endif

void gg_set_input(uint8_t pad, bool start, bool pause)
{
	input.pad[0] = pad & 0x3F;   /* GG_PAD_* match SMS Plus's INPUT_* bits */
	input.system = (start ? INPUT_START : 0) | (pause ? INPUT_PAUSE : 0);
}

void in_ram(gg_audio_frame)(int16_t *stereo)
{
	if (!audio_half) {
		for (int i = 0; i < spf; i++) {
			stereo[2 * i + 0] = snd_l[i];
			stereo[2 * i + 1] = snd_r[i];
		}
		return;
	}
	/* Turbo: the older half first, then the frame just run. */
	const int half = spf / 2;
	const int16_t *l0 = snd_l + (audio_last ^ 1) * half, *r0 = snd_r + (audio_last ^ 1) * half;
	const int16_t *l1 = snd_l + audio_last * half,       *r1 = snd_r + audio_last * half;
	for (int i = 0; i < half; i++) {
		stereo[2 * i + 0] = l0[i];
		stereo[2 * i + 1] = r0[i];
		stereo[2 * (half + i) + 0] = l1[i];
		stereo[2 * (half + i) + 1] = r1[i];
	}
}

/* ---- Cart RAM (battery save) -------------------------------------------- */
uint8_t *gg_sram(size_t *size)
{
	if (size) *size = SRAMSIZE;
	return sms.sram;
}

bool gg_sram_in_use(void)
{
	return sram_used || sms.save;
}

void gg_sram_loaded(void)
{
	sram_used = 1;
}

/* ---- Save states -------------------------------------------------------- */
/* Payload v1, in order: the size of each block (so a build whose structs
 * changed refuses the file instead of misreading it), the CPU, the VDP, the
 * PSG, the console's registers, work RAM, cart RAM. Pointers are never
 * written. Everything DERIVED from those bytes is rebuilt on load: the memory
 * map from the mapper registers, the tile cache and palette from VRAM/CRAM. */
typedef struct {
	uint16_t z80, vdp, psg, regs;
	uint32_t ram, sram;
} gg_state_sizes_t;

typedef struct {
	uint8_t fcr[4];
	uint8_t paused, save, country, port_3F, port_F2, use_fm, irq, psg_mask;
} gg_state_regs_t;

static gg_state_sizes_t state_sizes(void)
{
	size_t psg_size = 0;
	gg_psg_state(&psg_size);
	const gg_state_sizes_t z = {
		(uint16_t)sizeof(z80), (uint16_t)sizeof(t_vdp), (uint16_t)psg_size,
		(uint16_t)sizeof(gg_state_regs_t), RAMSIZE, SRAMSIZE };
	return z;
}

uint32_t gg_state_size(void)
{
	const gg_state_sizes_t z = state_sizes();
	return (uint32_t)sizeof(z) + z.z80 + z.vdp + z.psg + z.regs + z.ram + z.sram;
}

bool gg_state_save(gg_io_fn write, void *ctx)
{
	const gg_state_sizes_t z = state_sizes();
	gg_state_regs_t r;
	memcpy(r.fcr, sms.fcr, 4);
	r.paused = sms.paused; r.save = sms.save; r.country = sms.country;
	r.port_3F = sms.port_3F; r.port_F2 = sms.port_F2; r.use_fm = sms.use_fm;
	r.irq = sms.irq; r.psg_mask = sms.psg_mask;
	size_t psg_size = 0;
	void *psg = gg_psg_state(&psg_size);
	return write(ctx, &z, sizeof(z)) &&
	       write(ctx, &cpu, sizeof(cpu)) &&
	       write(ctx, &vdp, sizeof(vdp)) &&
	       write(ctx, psg, psg_size) &&
	       write(ctx, &r, sizeof(r)) &&
	       write(ctx, work_ram, RAMSIZE) &&
	       write(ctx, sms.sram, SRAMSIZE);
}

bool gg_state_load(const void *payload, size_t len)
{
	const gg_state_sizes_t want = state_sizes();
	gg_state_sizes_t z;
	if (len != gg_state_size()) return false;
	const uint8_t *p = (const uint8_t *)payload;
	memcpy(&z, p, sizeof(z));
	if (memcmp(&z, &want, sizeof(z)) != 0) return false;
	p += sizeof(z);

	memcpy(&cpu, p, sizeof(cpu)); p += sizeof(cpu);
	memcpy(&vdp, p, sizeof(vdp)); p += sizeof(vdp);
	size_t psg_size = 0;
	void *psg = gg_psg_state(&psg_size);
	memcpy(psg, p, psg_size); p += psg_size;
	gg_state_regs_t r;
	memcpy(&r, p, sizeof(r)); p += sizeof(r);
	memcpy(work_ram, p, RAMSIZE); p += RAMSIZE;
	memcpy(sms.sram, p, SRAMSIZE);

	memcpy(sms.fcr, r.fcr, 4);
	sms.paused = r.paused; sms.save = r.save; sms.country = r.country;
	sms.port_3F = r.port_3F; sms.port_F2 = r.port_F2; sms.use_fm = r.use_fm;
	sms.irq = r.irq; sms.psg_mask = r.psg_mask;

	/* Derived state. */
	sms_memory_map();                       /* cpu_readmap/writemap from fcr */
	render_reset();                         /* tile cache + palette from VRAM/CRAM */
	/* cpu.run_end comes from the file with the rest of the CPU: it carries the
	   cycles the last instruction ran past its slice, so resetting it here
	   would shift every later frame by a few cycles. */
	gg_psg_set_rate(audio_half ? 22050 : 44100);   /* the rate is ours, not the file's */
	if (sms.save) sram_used = 1;
	return true;
}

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
uint8_t  smsBufferLine[SMS_WIDTH] GG_BSS(smsBufferLine);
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
void in_ram(sms_render_line)(int line, const uint8_t *buffer)
{
	if (!IS_GG) return;   /* Master System output needs the 320-wide mode (roadmap Phase 3) */
	line -= 24;           /* the GG window is active lines 24..167 */
	if (line < 0 || line >= GG_SCREEN_H) return;
	gg_line_out((unsigned)line, buffer ? buffer + 48 : NULL);   /* ...and columns 48..207 */
}

/* Called per line by the front end's gg_line_out(), so in the GG slice too. */
const uint16_t *in_ram(gg_palette)(void)    { return pal565; }
uint32_t        in_ram(gg_palette_epoch)(void) { return pal_epoch; }

/* ---- System ------------------------------------------------------------- */
void system_reset(void)
{
	cpu_reset();
	vdp_reset();
	sms_reset();
	render_reset();
	gg_psg_reset(44100);
}

static void free_buffers(void)
{
	free(cachePtr);       cachePtr = NULL;
	free(cacheStore);     cacheStore = NULL;
	free(cacheStoreUsed); cacheStoreUsed = NULL;
	free(sms.sram);       sms.sram = NULL;
}

bool gg_load(const uint8_t *rom, size_t size, bool game_gear, unsigned samples_per_frame)
{
	if (samples_per_frame == 0 || samples_per_frame > GG_MAX_AUDIO_SAMPLES) return false;
	free_buffers();

	load_rom((uintptr_t)rom, (int)size, game_gear ? TYPE_GG : TYPE_SMS);

	/* Mode 4 tile cache (512 tiles x 64 B + its index) and 32 KB cart RAM: heap,
	 * not the GG state slice, so that slice stays smaller than GB's and the
	 * shared game-only RAM region does not grow for everyone. */
	cachePtr       = (int16 *)malloc(512 * 4 * sizeof(int16));
	cacheStore     = (uint8 *)malloc(CACHEDTILES * 64);
	cacheStoreUsed = (uint8 *)malloc(CACHEDTILES);
	sms.sram       = (uint8 *)malloc(SRAMSIZE);
	if (!cachePtr || !cacheStore || !cacheStoreUsed || !sms.sram) {
		free_buffers();
		return false;
	}
	memset(cachePtr, 0, 512 * 4 * sizeof(int16));
	memset(cacheStore, 0, CACHEDTILES * 64);
	memset(cacheStoreUsed, 0, CACHEDTILES);
	sms.ram = work_ram;

	memset(&snd, 0, sizeof(snd));
	snd.enabled   = 1;
	snd.bufsize   = (int)samples_per_frame;
	snd.buffer[0] = snd_l;
	snd.buffer[1] = snd_r;
	memset(&input, 0, sizeof(input));

	vdp_init();
	sms_init();      /* cpu_reset() + sms_reset(): memory map from the mapper */
	render_init();   /* palette + tile cache invalidation, viewport */
	gg_psg_reset(44100);
	return true;
}

void gg_unload(void)
{
	free_buffers();
}

void in_ram(gg_run_frame)(bool render)
{
	vint_pc = 0xFFFFFFFFu;
	sms_frame(render ? 0 : 1);
}

uint32_t gg_debug_vint_pc(void) { return vint_pc; }

void gg_set_input(uint8_t pad, bool start, bool pause)
{
	input.pad[0] = pad & 0x3F;   /* GG_PAD_* match SMS Plus's INPUT_* bits */
	input.system = (start ? INPUT_START : 0) | (pause ? INPUT_PAUSE : 0);
}

void in_ram(gg_audio_frame)(int16_t *stereo)
{
	for (int i = 0; i < snd.bufsize; i++) {
		stereo[2 * i + 0] = snd_l[i];
		stereo[2 * i + 1] = snd_r[i];
	}
}

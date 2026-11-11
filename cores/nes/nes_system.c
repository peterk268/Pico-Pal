/*
 * nes_system.c -- NES core glue: cartridge load, I/O map, frame loop,
 * palette, audio modes, battery RAM, save states. RP2350-GBC, GPLv3.
 *
 * The frame loop works a line at a time (nes_ppu.c draws whole lines). In each
 * line the CPU runs in pieces, stopped at the dots where something it can see
 * happens: the sprite-0 hit, the MMC3 counter clock, vblank start (line 241,
 * dot 1) and its end (line 261, dot 1). The picture is cropped to the 224
 * lines a TV shows (nes_api.h).
 *
 * The master palette is agnes's (MIT, Copyright (c) 2022 Krzysztof Gabis).
 */
#include "nes_internal.h"
#include "nes_apu.h"
#include "nes_api.h"
#include <limits.h>

nes_state_t nes NES_BSS(nes_state);
nes_map_t   nes_map NES_BSS(nes_map);

extern uint32_t nes_cpu_bad_ops;   /* nes_cpu.c */

/* ---- Palette ------------------------------------------------------------ */
static const uint8_t NES_RODATA(master_rgb)[64][3] = {
	{0x7c,0x7c,0x7c},{0x00,0x00,0xfc},{0x00,0x00,0xbc},{0x44,0x28,0xbc},{0x94,0x00,0x84},{0xa8,0x00,0x20},{0xa8,0x10,0x00},{0x88,0x14,0x00},
	{0x50,0x30,0x00},{0x00,0x78,0x00},{0x00,0x68,0x00},{0x00,0x58,0x00},{0x00,0x40,0x58},{0x00,0x00,0x00},{0x00,0x00,0x00},{0x00,0x00,0x00},
	{0xbc,0xbc,0xbc},{0x00,0x78,0xf8},{0x00,0x58,0xf8},{0x68,0x44,0xfc},{0xd8,0x00,0xcc},{0xe4,0x00,0x58},{0xf8,0x38,0x00},{0xe4,0x5c,0x10},
	{0xac,0x7c,0x00},{0x00,0xb8,0x00},{0x00,0xa8,0x00},{0x00,0xa8,0x44},{0x00,0x88,0x88},{0x00,0x00,0x00},{0x00,0x00,0x00},{0x00,0x00,0x00},
	{0xf8,0xf8,0xf8},{0x3c,0xbc,0xfc},{0x68,0x88,0xfc},{0x98,0x78,0xf8},{0xf8,0x78,0xf8},{0xf8,0x58,0x98},{0xf8,0x78,0x58},{0xfc,0xa0,0x44},
	{0xf8,0xb8,0x00},{0xb8,0xf8,0x18},{0x58,0xd8,0x54},{0x58,0xf8,0x98},{0x00,0xe8,0xd8},{0x78,0x78,0x78},{0x00,0x00,0x00},{0x00,0x00,0x00},
	{0xfc,0xfc,0xfc},{0xa4,0xe4,0xfc},{0xb8,0xb8,0xf8},{0xd8,0xb8,0xf8},{0xf8,0xb8,0xf8},{0xf8,0xa4,0xc0},{0xf0,0xd0,0xb0},{0xfc,0xe0,0xa8},
	{0xf8,0xd8,0x78},{0xd8,0xf8,0x78},{0xb8,0xf8,0xb8},{0xb8,0xf8,0xd8},{0x00,0xfc,0xfc},{0xf8,0xd8,0xf8},{0x00,0x00,0x00},{0x00,0x00,0x00},
};

static uint16_t pal565[32] NES_BSS(nes_pal565);
static uint32_t pal_epoch NES_BSS(nes_pal_epoch);
static uint8_t  pal_dirty NES_BSS(nes_pal_dirty);

void NES_HOT(nes_palette_dirty)(void) { pal_dirty = 1; }

const uint16_t *NES_HOT(nes_palette)(void)
{
	if (pal_dirty) {
		pal_dirty = 0;
		const uint8_t gray = (nes.mask & 0x01) ? 0x30 : 0x3F;
		const unsigned emph = (nes.mask >> 5) & 7;   /* bit 0 R, 1 G, 2 B */
		for (int i = 0; i < 32; i++) {
			const unsigned src = ((i & 0x13) == 0x10) ? (unsigned)(i & 0x0F) : (unsigned)i;
			const uint8_t *c = master_rgb[nes.palette[src] & gray];
			unsigned r = c[0], g = c[1], b = c[2];
			/* Emphasis dims the channels NOT emphasised (~0.75). */
			if (emph) {
				if (!(emph & 1)) r = r * 3 / 4;
				if (!(emph & 2)) g = g * 3 / 4;
				if (!(emph & 4)) b = b * 3 / 4;
			}
			pal565[i] = (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
		}
		pal_epoch++;
	}
	return pal565;
}

uint32_t NES_HOT(nes_palette_epoch)(void)
{
	if (pal_dirty) nes_palette();
	return pal_epoch;
}

/* ---- I/O ---------------------------------------------------------------- */
uint8_t NES_HOT(nes_read_io)(uint16_t addr)
{
	if (addr < 0x4000) return nes_ppu_read(addr);
	if (addr >= 0x6000) {
		if (addr < 0x8000) return nes_map.prg6[addr & 0x1FFF];
		return nes_map.prg[(addr >> 13) & 3][addr & 0x1FFF];
	}
	switch (addr) {
	case 0x4015: return nes_apu_read_status();
	case 0x4016: {
		if (nes.strobe) nes.pad_shift = nes.pad;
		const uint8_t r = nes.pad_shift & 1;
		nes.pad_shift = (uint8_t)((nes.pad_shift >> 1) | 0x80);   /* 1s after 8 reads */
		return (uint8_t)(0x40 | r);
	}
	case 0x4017: return 0x40;   /* no second controller */
	default:
		if (addr >= 0x4020) return nes_mapper_read_lo(addr);
		return (uint8_t)(addr >> 8);   /* open bus */
	}
}

void NES_HOT(nes_write_io)(uint16_t addr, uint8_t val)
{
	if (addr < 0x4000) { nes_ppu_write(addr, val); return; }
	if (addr >= 0x8000) {
		uint8_t *w = nes_map.prg_w[(addr >> 13) & 3];   /* MMC5 RAM in PRG space */
		if (w) { w[addr & 0x1FFF] = val; nes.prg_ram_used = 1; }
		nes_mapper_write(addr, val);
		return;
	}
	if (addr >= 0x6000) {
		if (nes_map.prg6_w) { nes_map.prg6_w[addr & 0x1FFF] = val; nes.prg_ram_used = 1; }
		if (nes.mapper == 34) nes_mapper_write_lo(addr, val);   /* NINA-001 registers */
		return;
	}
	if (addr == 0x4014) { nes_ppu_oam_dma(val); return; }
	if (addr == 0x4016) {
		nes.strobe = val & 1;
		if (nes.strobe) nes.pad_shift = nes.pad;
		return;
	}
	if (addr <= 0x4017) { nes_apu_write(addr, val); return; }
	if (addr >= 0x4020) nes_mapper_write_lo(addr, val);
}

/* ---- Audio modes (as cores/gg/gg_system.c) ------------------------------ */
static int16_t  snd[NES_MAX_AUDIO_SAMPLES] NES_BSS(nes_snd);
static uint16_t spf NES_BSS(nes_spf);
static uint8_t  audio_half NES_BSS(nes_audio_half);
static uint8_t  audio_slot NES_BSS(nes_audio_slot);
static uint8_t  audio_last NES_BSS(nes_audio_last);

void nes_set_audio_turbo(bool on)
{
	if ((uint8_t)on == audio_half) return;
	audio_half = on;
	audio_slot = audio_last = 0;
	memset(snd, 0, sizeof(snd));
}

void nes_set_audio_synth(bool on) { nes_apu_set_synth(on); }

void NES_HOT(nes_audio_frame)(int16_t *stereo)
{
	if (!audio_half) {
		for (int i = 0; i < spf; i++) stereo[2 * i] = stereo[2 * i + 1] = snd[i];
		return;
	}
	const int half = spf / 2;
	const int16_t *s0 = snd + (audio_last ^ 1) * half, *s1 = snd + audio_last * half;
	for (int i = 0; i < half; i++) {
		stereo[2 * i] = stereo[2 * i + 1] = s0[i];
		stereo[2 * (half + i)] = stereo[2 * (half + i) + 1] = s1[i];
	}
}

/* ---- Frame -------------------------------------------------------------- */
static uint8_t line_buf[NES_SCREEN_W] __attribute__((aligned(4))) NES_BSS(nes_line_buf);

/* Run the CPU to `dot`, stopping on the way where an IRQ source the CPU can
   see fires between the frame loop's own stops: the APU frame counter / DMC
   and the FME-7's cycle counter. (Their state is otherwise only brought up to
   date when the game touches their registers.) */
static void NES_HOT(run_to)(int32_t dot)
{
	while (nes.cyc3 < dot) {
		int32_t stop = dot;
		int32_t ai = nes_apu_irq_dot();
		if (ai <= nes.cyc3) {   /* already due: raise it, look again */
			nes_apu_sync(nes.cyc3);
			ai = nes_apu_irq_dot();
			if (ai <= nes.cyc3) ai = INT32_MAX;
		}
		if (ai < stop) stop = ai;
		int32_t mi = INT32_MAX;
		if (nes_map.cycle_irq) {
			mi = nes_mapper_irq_dot();
			if (mi <= nes.cyc3) { nes_mapper_sync(nes.cyc3); mi = nes_mapper_irq_dot(); if (mi <= nes.cyc3) mi = INT32_MAX; }
			if (mi < stop) stop = mi;
		}
		nes_cpu_run(stop);
		if (ai <= nes.cyc3) nes_apu_sync(nes.cyc3);
		if (mi <= nes.cyc3) nes_mapper_sync(nes.cyc3);
	}
}

/* Run to a PPU event's dot and raise it (a $2002 read on the way may have).
   Arm it early (arm()) when the frame loop stops just before its dot,
   so a read in the instruction straddling that stop sees it too. */
#define ODD_SKIP_DOT 337   /* rendering on at this pre-render dot: the frame skips one */
#define NMI_LATE_DOTS 5   /* vblank this close to the end of an instruction: NMI after the next (ppu_vbl_nmi 05) */
static inline void arm(int32_t dot, uint8_t evt) { nes_evt_dot = dot; nes_evt = evt; }

static void NES_HOT(run_event)(int32_t dot, uint8_t evt)
{
	arm(dot, evt);
	run_to(dot);
	if (nes_evt) {
		/* Vblank in the last CPU cycle of the instruction: the NMI waits for
		   the next one (the CPU polled before it rose). */
		const bool late = evt == NES_EVT_VBL && nes.cyc3 - dot < NMI_LATE_DOTS;
		nes_ppu_fire();
		if (late && nes.nmi_pending) nes.nmi_pending = 2;
	}
}

/* The MMC3 counter is clocked by A12's rise once per rendered line: when the
   sprite patterns are fetched from $1000 (8x16 sprites: always, their unused
   slots fetch tile $FF) with the background at $0000, or when the next line's
   background comes from $1000 with the sprites at $0000. Both tables equal:
   no rise the MMC3's filter lets through. The dots are where the IRQ lands
   for the CPU to the cycle (mmc3_test 4-scanline_timing), not the fetch's. */
#define MMC3_DOT_SPR 266
#define MMC3_DOT_BG  (MMC3_DOT_SPR + 64)
#define MMC3_DOT_PRE (MMC3_DOT_SPR - 256)   /* pre-render's first background fetch */
static inline int32_t mmc3_dot(void)
{
	const bool bg_hi = nes.ctrl & 0x10;
	const bool spr_hi = (nes.ctrl & 0x20) || (nes.ctrl & 0x08);
	if (!bg_hi && spr_hi) return MMC3_DOT_SPR;
	if (bg_hi && !spr_hi) return MMC3_DOT_BG;
	return -1;
}

void NES_HOT(nes_run_frame)(bool render)
{
	int16_t *buf = snd;
	unsigned n = spf;
	if (audio_half) { n = spf / 2; buf = snd + audio_slot * n; }
	nes_apu_begin_frame(buf, n, NES_FRAME_DOTS);

	const bool mmc3 = nes_map.a12;
	const bool mmc5 = nes_map.mmc5;
	for (int line = 0; line < 240; line++) {
		const int32_t base = line * NES_DOTS_PER_LINE;
		const bool on = nes.mask & 0x18;
		const bool shown = render && line >= NES_CROP_TOP && line < NES_CROP_TOP + NES_SCREEN_H;
		if (mmc5 && !on) nes_mapper_mmc5_idle();
		const int hit = nes_ppu_line(line, shown ? line_buf : NULL);
		if (shown) nes_line_out((unsigned)(line - NES_CROP_TOP), line_buf);
		if (hit) run_event(base + hit, NES_EVT_S0);
		if (mmc3 && on) {
			const int32_t md = mmc3_dot();
			if (md >= 0) { run_to(base + md); nes_mapper_scanline(); }
		}
		if (mmc5 && on && line < 239) { run_to(base + 337); nes_mapper_mmc5_line(line); }
		run_to(base + NES_DOTS_PER_LINE);
	}
	if (mmc5) nes_mapper_mmc5_idle();   /* line 240: no fetches */
	/* 240 idle; vblank from line 241 dot 1. */
	run_event(241 * NES_DOTS_PER_LINE + 1, NES_EVT_VBL);
	/* Pre-render line 261: flags cleared at dot 1, scroll reload at 280. */
	const int32_t pre = 261 * NES_DOTS_PER_LINE;
	arm(pre + 1, NES_EVT_VCLR);
	for (int line = 242; line <= 261; line++) run_to(line * NES_DOTS_PER_LINE);
	run_event(pre + 1, NES_EVT_VCLR);
	const bool on = nes.mask & 0x18;
	if (on) {
		const int32_t md = mmc3 ? mmc3_dot() : -1;
		/* Background at $1000: A12 was low through vblank, so the line's
		   first pattern fetch is a rise too (a second clock this line). */
		if (mmc3 && (nes.ctrl & 0x10)) { run_to(pre + MMC3_DOT_PRE); nes_mapper_scanline(); }
		if (md >= 0 && md < 280) { run_to(pre + md); nes_mapper_scanline(); }
		run_to(pre + 280);
		nes_ppu_prerender();
		if (md >= 280) { run_to(pre + md); nes_mapper_scanline(); }
		if (mmc5) { run_to(pre + 337); nes_mapper_mmc5_line(-1); }
	}
	/* Odd frames with rendering on (at dot 339) are one dot short: dot 340 of
	   the pre-render line is skipped. */
	run_to(pre + ODD_SKIP_DOT);
	const int32_t len = NES_FRAME_DOTS - ((nes.odd_frame && (nes_ppu_mask_at(pre + ODD_SKIP_DOT) & 0x18)) ? 1 : 0);
	run_to(len);
	nes.cyc3 -= len;
	nes.abs_shift = (uint16_t)((nes.abs_shift + len) % 6);
	nes_ppu_frame_end(len);
	nes_apu_end_frame(len);
	nes_mapper_frame_end(len);
	nes.odd_frame ^= 1;
	if (audio_half) { audio_last = audio_slot; audio_slot ^= 1; }
}

void NES_HOT(nes_set_input)(uint8_t pad) { nes.pad = pad; }

/* ---- Load / reset ------------------------------------------------------- */
static uint8_t hdr_mirror NES_BSS(nes_hdr_mirror);
static const char *load_err NES_BSS(nes_load_err);

const char *nes_load_error(void) { return load_err ? load_err : "ok"; }

/* Power-on state of everything but the cartridge's battery RAM. */
static void power_on(void)
{
	memset(nes.ram, 0, sizeof(nes.ram));
	memset(nes.vram, 0, sizeof(nes.vram));
	/* Palette RAM at power: what a real console holds (blargg's power_up_palette). */
	static const uint8_t pal0[32] = {
		0x09, 0x01, 0x00, 0x01, 0x00, 0x02, 0x02, 0x0D, 0x08, 0x10, 0x08, 0x24, 0x00, 0x00, 0x04, 0x2C,
		0x09, 0x01, 0x34, 0x03, 0x00, 0x04, 0x00, 0x14, 0x08, 0x3A, 0x00, 0x02, 0x00, 0x20, 0x2C, 0x08 };
	memcpy(nes.palette, pal0, sizeof(nes.palette));
	memset(nes.oam, 0, sizeof(nes.oam));
	if (nes.mapper != 5) memset(nes.chr_ram, 0, sizeof(nes.chr_ram));   /* MMC5: PRG RAM bank 1 */
	nes.mirror = hdr_mirror;
	nes.pad = nes.pad_shift = nes.strobe = 0;
	nes.cyc3 = 0;
	nes.abs_shift = 0;
	nes_mapper_init();
	nes_ppu_reset();
	nes_apu_reset();
	nes_cpu_reset();
	pal_dirty = 1;
}

_Static_assert(sizeof(nes_state_t) == 22872, "nes_state_t changed: old save states would load wrong");

bool nes_load(const uint8_t *rom, size_t size, unsigned samples_per_frame)
{
	load_err = NULL;
	if (samples_per_frame == 0 || samples_per_frame > NES_MAX_AUDIO_SAMPLES || (samples_per_frame & 1)) {
		load_err = "bad audio frame"; return false;
	}
	if (size < 16 || memcmp(rom, "NES\x1a", 4) != 0) { load_err = "not an iNES file"; return false; }
	const uint8_t f6 = rom[6], f7 = rom[7];
	const uint32_t prg = (uint32_t)rom[4] * 16384u, chr = (uint32_t)rom[5] * 8192u;
	const uint32_t prg_off = 16 + ((f6 & 4) ? 512 : 0);
	if (prg == 0 || prg_off + prg + chr > size) { load_err = "file shorter than its header"; return false; }

	memset(&nes, 0, sizeof(nes));
	memset(&nes_map, 0, sizeof(nes_map));
	nes_map.rom = rom;
	nes_map.prg_off = prg_off;
	nes_map.prg_size = prg;
	nes_map.chr_off = prg_off + prg;
	nes_map.chr_size = chr;
	/* Mapper number: low nibble in byte 6, high in byte 7 -- unless bytes
	   7-15 are an old dumper's junk ("DiskDude!" and friends: a non-NES 2.0
	   header with anything in bytes 12-15), then only the low nibble. */
	const bool nes2 = (f7 & 0x0C) == 0x08;
	const bool junk = !nes2 && (rom[12] | rom[13] | rom[14] | rom[15]);
	unsigned mapper = (f6 >> 4) | (junk ? 0 : (f7 & 0xF0));
	if (nes2 && (rom[8] & 0x0F)) mapper = 0x100;   /* plane 1+: none we have */
	if (mapper > 255) { load_err = "mapper not supported"; return false; }
	nes.mapper = (uint8_t)mapper;
	nes.battery = (f6 >> 1) & 1;
	hdr_mirror = (f6 & 8) ? NES_MIRROR_FOUR_SCREEN : (f6 & 1) ? NES_MIRROR_VERTICAL : NES_MIRROR_HORIZONTAL;
	nes.mirror = hdr_mirror;
	if (!nes_mapper_init()) { load_err = "mapper not supported"; return false; }

	spf = (uint16_t)samples_per_frame;
	audio_half = audio_slot = audio_last = 0;
	memset(snd, 0, sizeof(snd));
	memset(nes.prg_ram, 0, sizeof(nes.prg_ram));
	memset(nes.chr_ram, 0, sizeof(nes.chr_ram));
	memset(nes_mmc5_wram_hi, 0, sizeof(nes_mmc5_wram_hi));
	nes_cpu_bad_ops = 0;
	nes_apu_set_synth(true);
	power_on();
	return true;
}

void nes_unload(void) { nes_map.rom = NULL; }

void nes_reset(void)
{
	const uint8_t used = nes.prg_ram_used;
	power_on();   /* prg_ram (the battery save) is not touched */
	nes.prg_ram_used = used;
}

void nes_soft_reset(void)
{
	nes.ctrl = nes.mask = 0;
	nes.w = 0;
	nes.t = 0;
	nes.fine_x = 0;
	nes.data_buf = 0;
	nes_apu_write(0x4015, 0);
	nes_apu_soft_reset();   /* frame counter restarts in the mode it had */
	nes.irq = 0;
	nes.nmi_pending = 0;
	nes.sp = (uint8_t)(nes.sp - 3);
	nes.fi = 1;
	nes.pc = (uint16_t)(nes_read(0xFFFC) | (nes_read(0xFFFD) << 8));
	pal_dirty = 1;
}

uint32_t nes_debug_bad_ops(void) { return nes_cpu_bad_ops; }

/* ---- Battery RAM -------------------------------------------------------- */
/* 8 KB ($6000-$7FFF) for every board but MMC5, whose 32 KB is three pieces
   (nes_internal.h): the .sav is the chunks in bank order. */
uint8_t *nes_sram_chunk(unsigned i, size_t *size)
{
	uint8_t *p = NULL;
	size_t n = 0;
	switch (i) {
	case 0: p = nes.prg_ram; n = sizeof(nes.prg_ram); break;
	case 1: if (nes.mapper == 5) { p = nes.chr_ram; n = sizeof(nes.chr_ram); } break;
	case 2: if (nes.mapper == 5) { p = nes_mmc5_wram_hi; n = sizeof(nes_mmc5_wram_hi); } break;
	default: break;
	}
	if (size) *size = n;
	return p;
}

uint8_t *nes_sram(size_t *size) { return nes_sram_chunk(0, size); }
bool nes_has_battery(void) { return nes.battery; }
bool nes_sram_in_use(void) { return nes.battery && nes.prg_ram_used; }
void nes_sram_loaded(void) { nes.prg_ram_used = 1; }

/* ---- Save states -------------------------------------------------------- */
/* Payload: the block sizes (a build whose structs changed refuses the file),
   the whole machine state, the APU, then -- FME-7 and MMC5 only -- their
   registers (nes_x) and MMC5's upper PRG RAM. Page tables and the RGB565
   palette are derived and rebuilt on load. */
typedef struct { uint32_t state, apu; } nes_state_sizes_t;

static nes_state_sizes_t state_sizes(void)
{
	size_t apu_size = 0;
	nes_apu_state(&apu_size);
	const nes_state_sizes_t z = { (uint32_t)sizeof(nes_state_t), (uint32_t)apu_size };
	return z;
}

static size_t wram_hi_size(void) { return nes.mapper == 5 ? sizeof(nes_mmc5_wram_hi) : 0; }

uint32_t nes_state_size(void)
{
	const nes_state_sizes_t z = state_sizes();
	return (uint32_t)(sizeof(z) + z.state + z.apu + nes_mapper_ext_size() + wram_hi_size());
}

bool nes_state_save(nes_io_fn write, void *ctx)
{
	const nes_state_sizes_t z = state_sizes();
	size_t apu_size = 0;
	void *apu = nes_apu_state(&apu_size);
	if (!(write(ctx, &z, sizeof(z)) && write(ctx, &nes, sizeof(nes)) && write(ctx, apu, apu_size))) return false;
	if (nes_mapper_ext_size() && !write(ctx, &nes_x.r, nes_mapper_ext_size())) return false;
	if (wram_hi_size() && !write(ctx, nes_mmc5_wram_hi, wram_hi_size())) return false;
	return true;
}

bool nes_state_load(const void *payload, size_t len)
{
	const nes_state_sizes_t want = state_sizes();
	nes_state_sizes_t z;
	if (len != nes_state_size()) return false;
	const uint8_t *p = (const uint8_t *)payload;
	memcpy(&z, p, sizeof(z));
	if (memcmp(&z, &want, sizeof(z)) != 0) return false;
	p += sizeof(z);
	/* Keep the cartridge identity of the running ROM; refuse another game's state. */
	const nes_state_t *s = (const nes_state_t *)p;
	if (s->mapper != nes.mapper) return false;
	memcpy(&nes, p, sizeof(nes));
	p += sizeof(nes);
	size_t apu_size = 0;
	void *apu = nes_apu_state(&apu_size);
	const bool synth = nes_apu_get_synth();   /* battery save is the front end's, not the file's */
	memcpy(apu, p, apu_size);
	p += apu_size;
	nes_apu_set_synth(synth);
	if (nes_mapper_ext_size()) { memcpy(&nes_x.r, p, nes_mapper_ext_size()); p += nes_mapper_ext_size(); }
	if (wram_hi_size()) memcpy(nes_mmc5_wram_hi, p, wram_hi_size());
	nes_evt = NES_EVT_NONE;
	nes_mapper_update();   /* page tables from the mapper registers */
	pal_dirty = 1;
	return true;
}

/*
 * smsplus_port.h -- what the vendored SMS Plus hardware code (sms.c, vdp.c,
 * render.c, loadrom.c) expects from the platform, and where this project
 * provides it. Part of RP2350-GBC, GPLv3. See README.md in this directory.
 *
 * The SMS Plus code was written against MAME's Z80 core and SN76496 sound
 * core. Both carried MAME's old non-commercial licence, so neither is used:
 * the CPU is superzazu/z80 (MIT, ext/z80, modified) behind the MAME-style API
 * below (cores/gg/gg_cpu.c), and the PSG is our own (cores/gg/gg_psg.c).
 */
#ifndef SMSPLUS_PORT_H
#define SMSPLUS_PORT_H

#include <stdint.h>

/* ---- Placement in the game-only RAM region (linker_custom.ld) ----------
 * Hot code goes in the GG core's slice (.game_core_gg), linked at the same
 * address as GB's and copied in only while the GG core runs. Large zeroed
 * state goes in .game_bss_gg the same way. Anything placed here must be
 * reachable ONLY from the games loop. */
#ifdef GG_HOST   /* tools/gg_host: native build on a PC, no placement */
#define in_ram(name) name
#define GG_BSS(name)
#else
#define in_ram(name) __attribute__((section(".game_core_gg." #name))) name
#define GG_BSS(name) __attribute__((section(".game_bss_gg." #name)))
#endif

/* ---- CPU: MAME-style interface (cores/gg/gg_cpu.c) --------------------- */
#define CLEAR_LINE  0
#define ASSERT_LINE 1
enum { Z80_PC = 1, Z80_SP };

/* 8 KB pages. Reads go straight through cpu_readmap (no side effects on this
 * hardware); writes go through cpu_writemem16() in sms.c (mapper registers). */
extern uint8_t *cpu_readmap[8];
extern uint8_t *cpu_writemap[8];

void z80_reset(void *param);
int  z80_execute(int cycles);
void z80_set_irq_line(int irqline, int state);   /* level-triggered */
void z80_set_nmi_line(int state);                /* edge: ASSERT fires it */
void z80_set_reg(int regnum, unsigned val);
void z80_set_irq_callback(int (*callback)(int));

/* MAME's "cycles left in the current z80_execute() slice", read by
 * vdp_hcounter_r(). Computed on demand instead of kept in a variable that
 * would need a store after every instruction. */
int z80_cycles_left(void);
#define z80_ICount (z80_cycles_left())

/* Defined in sms.c; called by the CPU. */
void cpu_writemem16(int address, int data);
int  cpu_readport(int port);
void cpu_writeport(int port, int data);

/* ---- PSG (cores/gg/gg_psg.c) ------------------------------------------
 * mask: bit (4 + ch) = channel ch on the LEFT, bit ch = on the RIGHT (the
 * Game Gear stereo register, port $06; 0xFF on a Master System). */
void SN76496Write(int chip, int data);
void SN76496Update(int chip, int16_t *buffer[2], int length, unsigned char mask);

/* ---- Platform callbacks (cores/gg/gg_system.c) -------------------------- */
void sms_render_line(int line, const uint8_t *buffer);  /* one 8-bit line, 256 wide */
void sms_palette_sync(int index);     /* SMS CRAM entry changed */
void sms_palette_syncGG(int index);   /* GG CRAM entry changed (12-bit colour) */
void sms_palette_syncSG(int index);   /* SG-1000 fixed palette */

/* The TMS9918 modes (SG-1000, and SMS/GG games that use the old modes) come
 * from SMS Plus GX's tms.c, which says "GPL v2" without "or later"; not
 * ported until that is resolved. These draw the backdrop instead. */
void tms_render_bg(int line);
void tms_render_obj(int line);

/* No YM2413 FM unit (Japanese Master System only). */
void ym2413_write(int chip, int offset, int data);
void system_mix_fm(int16_t *left, int16_t *right, int n);

#endif /* SMSPLUS_PORT_H */

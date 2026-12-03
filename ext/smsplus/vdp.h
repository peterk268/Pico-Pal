/*
 * SMS Plus - Sega Master System / Game Gear emulator
 * Copyright (C) 1998-2007 Charles MacDonald (released under the GNU GPL,
 * version 2 or any later version).
 * Modified by Frank Hoedemakers for pico-smsplus (GPLv3), taken at commit
 * 5697fe6 (2026-11-08); the original header of this file had been removed.
 * Modified for RP2350-GBC (GPLv3): see ext/smsplus/README.md for the changes.
 *
 * This program is free software: you can redistribute it and/or modify it
 * under the terms of the GNU General Public License as published by the Free
 * Software Foundation, either version 3 of the License, or (at your option)
 * any later version. It is distributed WITHOUT ANY WARRANTY; see the GNU
 * General Public License for details.
 */

#ifndef _VDP_H_
#define _VDP_H_

/* Display timing (NTSC) */
#define MASTER_CLOCK        (3579545)
#define LINES_PER_FRAME     (262)
#define FRAMES_PER_SECOND   (60)
/* 228 Z80 cycles per line on the hardware (684 master clocks / 3). The old
 * (MASTER_CLOCK / 60) / 262 = 227 gave the CPU 262 cycles a frame too few, so
 * a game that only just fits its frame on a real console lagged here. */
#ifndef CYCLES_PER_LINE
#define CYCLES_PER_LINE     (228)
#endif

/* VDP context */
typedef struct {
    uint8 vram[0x4000];
    uint8 cram[0x40];
    uint8 reg[0x10];
    uint8 status;
    uint8 latch;
    uint8 pending;
    uint8 buffer;
    uint8 code;
    uint16 addr;
    int ntab;
    int satb;
    int line;
    int left;
    uint8 limit;
    /* Line interrupt pending. Internal: status bit 6 is SPRITE OVERFLOW on the
       real chip, and upstream kept this flag there, so every status read with
       a line interrupt pending showed a phantom overflow (VDPTEST). It sits in
       what was tail padding: sizeof(t_vdp) and old save states are unchanged
       (gg_state_load checks the size; the padding was saved as zero). */
    uint8 line_irq;
} t_vdp;

/* Global data */
extern t_vdp vdp;

/* Function prototypes */
void vdp_init(void);

void vdp_reset(void);

void vdp_ctrl_w(int data);

int vdp_ctrl_r(void);

uint8 vdp_vcounter_r(void);

uint8 vdp_hcounter_r(void);

void vdp_data_w(int data);

int vdp_data_r(void);

void vdp_run(void);

#endif /* _VDP_H_ */


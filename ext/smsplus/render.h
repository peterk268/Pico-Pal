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

#ifndef _RENDER_H_
#define _RENDER_H_

/* Pack RGB data into a 16-bit RGB 5:6:5 format */
#define MAKE_PIXEL(r, g, b)   (((r << 8) & 0xF800) | ((g << 3) & 0x07E0) | ((b >> 3) & 0x001F))

/* Used for blanking a line in whole or in part */
#define BACKDROP_COLOR      (0x10 | (vdp.reg[7] & 0x0F))


/* Function prototypes */
void render_init(void);

void render_reset(void);

void render_bg_gg(int line);

void render_bg_sms(int line);

void render_obj(int line);
void render_sprite_flags(int line);   /* sprite status flags of an undrawn line */

void render_line(int line);

void update_cache(void);

void palette_sync(int index);

void remap_8_to_16(int line);

void vramMarkTileDirty(int tile);

#endif /* _RENDER_H_ */

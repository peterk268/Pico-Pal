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
#ifndef _LOADROM_H_
#define _LOADROM_H_

/* Function prototypes */
//int load_rom(char *filename);
int load_rom(uintptr_t addr, int size, int cartType);
int load_rom_mem(uint8_t *rom, size_t size);

#endif /* _LOADROM_H_ */

/*
 * shared.h -- common include for the vendored SMS Plus hardware code.
 * Rewritten for RP2350-GBC (GPLv3): the original pulled in MAME's Z80 and
 * SN76496 cores, FatFs and the YM2413; those are replaced or dropped, see
 * smsplus_port.h and README.md.
 */
#ifndef _SHARED_H_
#define _SHARED_H_

#ifdef __cplusplus
extern "C" {
#endif

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdbool.h>
#include <stdint.h>

#define VERSION     "0.9.4a"

/* Little-endian host (RP2350, and x86/ARM PCs for tools/gg_host). The code
 * tests it with #ifdef; upstream passed -DLSB_FIRST=0 on the command line.
 * Without it every name-table entry is byte-swapped: wrong background tiles. */
#define LSB_FIRST 1

#include "types.h"
#include "smsplus_port.h"
#include "loadrom.h"
#include "sms.h"
#include "vdp.h"
#include "render.h"
#include "system.h"

typedef int16_t INT16;

// Each tile takes up 8*8=64 bytes. We have 512 tiles * 4 attribs, so 2K tiles max.
// How many the cache holds is decided at load time (cores/gg/gg_system.c puts
// it in free space of the game-only RAM region): up to 512.
extern int gg_cache_tiles;
#define CACHEDTILES gg_cache_tiles
extern uint32 gg_cache_evictions;   /* render.c: overflow evictions (gg_debug_cache_evictions) */

extern int16 *cachePtr;                  /// [512 * 4];            // 512 * 4 *2    (tile+attr<<9) -> cache tile store index (i<<6); -1 if not cached
extern uint8 *cacheStore;                // [CACHEDTILES * 64]; // Tile store
extern uint8 *cacheStoreUsed;            // [CACHEDTILES];  // Marks if a tile is used

#ifdef __cplusplus
}
#endif

#endif /* _SHARED_H_ */

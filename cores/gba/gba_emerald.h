/* Pokemon Emerald (US) addresses the runtime's C takes over from the game's
 * own code (gba.h): facts about the one ROM we run, like the recipe's
 * (docs/gba-emerald.md §0, §8). The translator makes each an interpreter stub
 * in the image (gba_pp_in_t), and the image's header hands them to the
 * runtime. Used by the on-device translator (gba_load.h) and tools/gba_host,
 * so both make the same image. In-house code (GPLv3). */
#ifndef GBA_EMERALD_H
#define GBA_EMERALD_H

#include <stdint.h>
#include "gba_pp.h"   /* gba_pp_crc32: the patches' checks */

#define GBA_EM_IDLE_PC  0x080008C6u   /* WaitForVBlank's poll loop head (ldrh r1, [r2, #0x1c]): a halt */
#define GBA_EM_TWAIT_PC 0x082E6DCCu   /* AgbRFU_checkID's timer wait (three instructions that branch back to themselves) */
#define GBA_EM_FPROG_PC 0x082E212Eu   /* ProgramFlashSector_MX's byte loop head (ldrh r0, [r6]) */
#define GBA_EM_MIX_PC   0x03001AA8u   /* SoundMainRAM's entry (SoundMainRAM_Buffer): the music mixer */
#define GBA_EM_IRQ_PC   0x03002750u   /* IntrMain in IWRAM (IntrMain_Buffer): the IRQ path in C */

/* The taller picture (docs/gba-emerald.md §19): which screen is up, from
 * gMain.callback2 (a Thumb pointer, bit 0 set), and the rows each one draws
 * past the GBA's 160 (gba_ppu_tall). Shared by the device (gba_core.h) and
 * tools/gba_host --tall. */
#define GBA_EM_MAIN_CB2_ADDR  0x030022C4u   /* gMain.callback2 */
#define GBA_EM_CB2_OVERWORLD  0x08085E5Du   /* CB2_Overworld */
#define GBA_EM_CB2_OW_BASIC   0x08085E51u   /* CB2_OverworldBasic: the field drawn under a battle's transition */
#define GBA_EM_CB2_MAIN_MENU  0x0802F6B1u   /* CB2_MainMenu: CONTINUE / NEW GAME / OPTION */

/* Patches to the game's code for the taller picture (docs §20): one Thumb
 * halfword each, in place (an immediate), so nothing moves and the recipe's
 * code is the same code. Applied to the ROM's bytes before the image is
 * translated (gba_load.h gba_translate, gba_host) and to the ROM the game
 * runs from (its chunk in RAM: gba_load.h, gba_host). Our bytes at the game's
 * addresses, like the recipe. The image's key includes the table, so a change
 * retranslates once.
 *
 * The check: the 16 aligned bytes around each patch must be the clean ROM's,
 * as a CRC-32 (gba_pp_crc32) with every patched halfword in them read as 0.
 * So the firmware holds none of the game's bytes, not even the 2-byte
 * instructions it replaces (docs/gba-emerald-legal.md §3), and a ROM that is
 * already patched still matches (the patched halfwords aren't in the CRC).
 * Each window lies inside one buffer: callers pass the ROM from a 1 MB-aligned
 * base (gba_core.h chunks) or from its start (gba_load.h, gba_host).
 *
 * The culling: on a 160-line GBA an object is hidden once it is past y 176
 * below or above the screen by about its height; a sprite's 8-bit OAM y
 * 160-255 then always means "above, wrapped". The taller overworld shows
 * GBA y -28 .. 187 (gba_em_tall), and the PPU reads OAM y below 180
 * (= 188 - GBA_PPU_TALL_SLACK) as below line 160, the rest as above
 * (gba_ppu.c). So the game must hide a sprite once its top is at y 180 or
 * lower, and only once it is past y -28 above (a 32-tall sprite: bottom
 * above -36, top above -68 = OAM y 188, so every sprite still shown above
 * reads OAM y 180+). Otherwise a sprite just above the screen showed again
 * at its bottom (run 50), or one above the old -16 limit vanished early.
 * Each function tests its own point of the sprite: Offscreen the bottom
 * (y + height < -36), SpriteInvisibility the top + height/4 (< -60: a
 * 32-tall sprite's bottom above -36, the same line). */
#define GBA_EM_PATCH_WIN 16u   /* the checked window: the 16 aligned bytes around a patch */
typedef struct {
	uint32_t addr;   /* the halfword */
	uint32_t to;     /* our instruction there (a halfword) */
	uint32_t win;    /* CRC-32 of the clean ROM's window, patched halfwords as 0 */
} gba_em_patch_t;
static const gba_em_patch_t gba_em_patches[] = {
	{ 0x080965F0u, 0x28B3u, 0x1E3ACA5Cu },   /* UpdateObjectEventOffscreen: cmp r0, #179 (y >= 180: off) */
	{ 0x080965F8u, 0x2124u, 0x1E3ACA5Cu },   /* ...: movs r1, #36 (bottom < -36: off) */
	{ 0x08097AA6u, 0x28B3u, 0x14899917u },   /* UpdateObjectEventSpriteInvisibility: y >= 180: off */
	{ 0x08097AAEu, 0x213Cu, 0x14899917u },   /* ...: movs r1, #60 (top + height/4 < -60: off) */
};
#define GBA_EM_PATCHES (sizeof gba_em_patches / sizeof gba_em_patches[0])

/* Does the window at w (in buf) hold the clean ROM's bytes, the patched
 * halfwords aside? */
static inline int gba_em_patch_win_ok(const uint8_t *buf, uint32_t base, uint32_t w, uint32_t want) {
	uint8_t b[GBA_EM_PATCH_WIN];
	for (unsigned k = 0; k < GBA_EM_PATCH_WIN; ++k) b[k] = buf[w - base + k];
	for (unsigned i = 0; i < GBA_EM_PATCHES; ++i) {
		const uint32_t a = gba_em_patches[i].addr;
		if (a >= w && a < w + GBA_EM_PATCH_WIN) b[a - w] = b[a - w + 1] = 0;
	}
	return gba_pp_crc32(0, b, GBA_EM_PATCH_WIN) == want;
}

/* Apply the patches that fall in buf, which holds the ROM's bytes from ROM
 * address base (0x08000000 + offset) on, len of them. The number applied
 * (patches outside buf are left for another call); -1 if a patch's window
 * isn't the clean ROM's, or isn't all in buf (nothing changed then). */
static inline int gba_em_patch_apply(uint8_t *buf, uint32_t base, uint32_t len) {
	int n = 0;
	for (int pass = 0; pass < 2; ++pass) {   /* (check all, then write: all or nothing) */
		for (unsigned i = 0; i < GBA_EM_PATCHES; ++i) {
			const gba_em_patch_t *p = &gba_em_patches[i];
			if (p->addr < base || p->addr + 2u > base + len) continue;
			uint8_t *h = buf + (p->addr - base);
			if (pass == 0) {
				const uint32_t w = p->addr & ~(GBA_EM_PATCH_WIN - 1u);
				if (w < base || w + GBA_EM_PATCH_WIN > base + len) return -1;
				if (!gba_em_patch_win_ok(buf, base, w, p->win)) return -1;
			} else {
				h[0] = (uint8_t) p->to;
				h[1] = (uint8_t) (p->to >> 8);
				++n;
			}
		}
	}
	return n;
}

#ifdef GBA_CORE_H   /* (gba.h first: gba_t, gba_ppu_tall_t) */
#include <stdbool.h>
#include <string.h>
#define GBA_EM_TALL_ABOVE_FIELD 28  /* the overworld's rows above line 0: the player centred (28 + 160 + 28) */
/* The extent of the next frame: 240x216 on the screens that have more to
 * show, the GBA's 160 elsewhere (letterboxed). The overworld: 28 rows above
 * and 28 below, the player in the middle as on the GBA. The game's map ring
 * (16 metatile rows, 256 px) is always current 40 px or more above AND below
 * the 160-line view: the camera pans 32 px down (sVerticalCameraPan), so
 * the view starts 40 px into the ring, and the 96 spare px split 40/56 by
 * the last step's direction (docs §21; run 50's 56 rows all below showed the
 * ring's stale 16th row after a step down). The main menu (CONTINUE / NEW
 * GAME) is 160 rows again (run 52): its rows past the 160 were all backdrop,
 * as are its lines 0 and 159, so the letterbox's bars continue that colour
 * (gba_video.h, solid bars) and it looks the same, with a quarter less for
 * core1 to draw (run 50-51: 39 fps there). The title screen stays at 160: its
 * art ends there (below it: black and stray cloud tiles; host renders, §19). */
static inline gba_ppu_tall_t gba_em_tall(const gba_t *g) {
	uint32_t cb2;
	memcpy(&cb2, g->iwram + (GBA_EM_MAIN_CB2_ADDR & 0x7FFF), 4);
	gba_ppu_tall_t t = { 0, 160 };
	if (cb2 == GBA_EM_CB2_OVERWORLD || cb2 == GBA_EM_CB2_OW_BASIC) {
		t.top = (int8_t) -GBA_EM_TALL_ABOVE_FIELD;
		t.bot = (uint8_t) (216 - GBA_EM_TALL_ABOVE_FIELD);
	}
	return t;
}

/* Is a window up in the overworld -- a message box, the Start menu, a sign,
 * the map-name popup? The field draws every window on BG0 and leaves its map
 * at tile 0 otherwise (blank; palette bits set: 0xE000 in the field, 0 on
 * other screens -- host log, GBA_HOST_WIN). The
 * overworld zoom (gba_video.h) zooms out while one is up: they reach the
 * screen's edges. Core0, once a frame: reads core1's VRAM unlocked, a frame
 * late at worst. */
static inline bool gba_em_window_up(const gba_t *g) {
	if (!(gba_io16(g, REG_DISPCNT) & 0x0100u)) return false;   /* BG0 off */
	const uint32_t cnt = gba_io16(g, REG_BG0CNT), sz = cnt >> 14;
	const uint32_t *m = (const uint32_t *) (g->vram + ((cnt >> 8) & 31u) * 0x800u);
	const uint32_t n = (0x800u / 4u) << (sz == 3u ? 2u : sz ? 1u : 0u);
	for (uint32_t i = 0; i < n; i++)
		if (m[i] & 0x03FF03FFu) return true;   /* any tile but 0 */
	return false;
}
#endif

#endif

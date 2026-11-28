/* Pokemon Emerald (US) addresses the runtime's C takes over from the game's
 * own code (gba.h): facts about the one ROM we run, like the recipe's
 * (docs/gba-emerald.md §0, §8). The translator makes each an interpreter stub
 * in the image (gba_pp_in_t), and the image's header hands them to the
 * runtime. Used by the on-device translator (gba_load.h) and tools/gba_host,
 * so both make the same image. In-house code (GPLv3). */
#ifndef GBA_EMERALD_H
#define GBA_EMERALD_H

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

#ifdef GBA_CORE_H   /* (gba.h first: gba_t, gba_ppu_tall_t) */
#include <string.h>
#define GBA_EM_TALL_ABOVE_MENU 27   /* the main menu's rows above line 0: its boxes centred (a multiple of 9) */
/* The extent of the next frame: 240x216 on the screens that have more to
 * show, the GBA's 160 elsewhere (letterboxed). The overworld's 56 rows are
 * all below (the game's map ring holds only 8 px above the view); the main
 * menu's are backdrop, 27 above and 29 below. The title screen stays at 160:
 * its art ends there (below it: black and stray cloud tiles; host renders,
 * docs §19). */
static inline gba_ppu_tall_t gba_em_tall(const gba_t *g) {
	uint32_t cb2;
	memcpy(&cb2, g->iwram + (GBA_EM_MAIN_CB2_ADDR & 0x7FFF), 4);
	gba_ppu_tall_t t = { 0, 160 };
	if (cb2 == GBA_EM_CB2_OVERWORLD || cb2 == GBA_EM_CB2_OW_BASIC) {
		t.bot = 216;
	} else if (cb2 == GBA_EM_CB2_MAIN_MENU) {
		t.top = (int8_t) -GBA_EM_TALL_ABOVE_MENU;
		t.bot = (uint8_t) (216 - GBA_EM_TALL_ABOVE_MENU);
	}
	return t;
}
#endif

#endif

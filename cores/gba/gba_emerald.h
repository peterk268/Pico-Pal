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

#endif

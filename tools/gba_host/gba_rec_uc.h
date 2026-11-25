/* tools/gba_host: recompiler runtime on Unicorn (test-only). See gba_rec_uc.c. */
#ifndef GBA_REC_UC_H
#define GBA_REC_UC_H

#include "../../cores/gba/gba.h"

/* native = 0: interpreter in checkpoint mode only (the bit-exact reference);
 * native = 1: recompiled Thumb-2 in Unicorn's Cortex-M33, helpers as hooks;
 * native = 2: the same with the device runtime (gba_rt_m33.S + gba_rt.c).
 * 0 on success. */
int gba_rec_uc_setup(gba_t *g, const uint8_t *rom, uint32_t rom_size, const char *recipe_path, int native,
                     const char *pp_in, const char *pp_out);   /* .pp image: run one / save the one built */
void gba_rec_uc_attach(gba_t *g);
void gba_rec_uc_report(void);
/* --rt/--pp totals since the start (zeros otherwise); m33 counts only with GBA_HOST_FRAME_PROF */
typedef struct { uint64_t entries, interp, miss, swi, slow, m33, uc_ns; } gba_rec_uc_counts_t;
void gba_rec_uc_counts(gba_rec_uc_counts_t *c);

#endif

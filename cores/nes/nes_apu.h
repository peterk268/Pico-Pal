/*
 * nes_apu.h -- the NES APU as the rest of the core sees it. RP2350-GBC, GPLv3.
 */
#ifndef NES_APU_H
#define NES_APU_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Render up to dot `until` of the frame (CPU time x 3, nes.cyc3). */
void nes_apu_sync(int32_t until);
/* A frame of `frame_dots` dots produces exactly `n` mono samples into buf. */
void nes_apu_begin_frame(int16_t *buf, unsigned n, int32_t frame_dots);
void nes_apu_end_frame(int32_t len);   /* the frame was `len` dots (odd frames: 1 short) */
/* false (battery save): no synthesis, silence out; counters and IRQs still run. */
void nes_apu_set_synth(bool on);
bool nes_apu_get_synth(void);
void *nes_apu_state(size_t *size);
void nes_apu_soft_reset(void);   /* RESET button: $4017 rewritten with its mode */

#endif /* NES_APU_H */

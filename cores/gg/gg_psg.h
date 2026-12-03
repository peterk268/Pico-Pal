/* gg_psg.h -- SN76489 PSG (gg_psg.c). RP2350-GBC, GPLv3. */
#ifndef GG_PSG_H
#define GG_PSG_H

#include <stdbool.h>
#include <stddef.h>

/* Power-on state; `sample_rate` is the output rate SN76496Update() renders at. */
void gg_psg_reset(unsigned sample_rate);
void gg_psg_set_rate(unsigned sample_rate);
void gg_psg_set_synth(bool on);
void *gg_psg_state(size_t *size);

#endif

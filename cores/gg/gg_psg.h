/* gg_psg.h -- SN76489 PSG (gg_psg.c). RP2350-GBC, GPLv3. */
#ifndef GG_PSG_H
#define GG_PSG_H

/* Power-on state; `sample_rate` is the output rate SN76496Update() renders at. */
void gg_psg_reset(unsigned sample_rate);

#endif

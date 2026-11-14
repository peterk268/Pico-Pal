/*
 * gg_psg.c -- SN76489 PSG for the Game Gear / Master System core.
 *
 * Written for RP2350-GBC (GPLv3) from the public hardware documentation
 * (SMS Power!, "SN76489"), replacing MAME's sn76496.c, which carried MAME's
 * old non-commercial licence. Implements the interface the SMS Plus code
 * calls (smsplus_port.h): SN76496Write() / SN76496Update().
 *
 * The chip: three square-wave tone channels and one noise channel, clocked at
 * the 3.579545 MHz system clock / 16. Each channel has a 4-bit attenuation in
 * 2 dB steps (15 = off). The Game Gear adds a stereo register (port $06) that
 * routes each channel to the left and/or right output; the SMS Plus code
 * passes it in as `mask`.
 *
 * Output is box-filtered: each output sample is the average of the chip's
 * ~5 internal ticks that fall inside it, which removes most of the aliasing a
 * point-sampled square wave would have. It then goes through a DC blocker
 * (one-pole high-pass, ~35 Hz), as the console's own output is AC-coupled: a
 * channel parked at a constant level (period 0/1 sample playback) otherwise
 * leaves an offset of thousands that clicks every time it starts or stops.
 */
#include "../../ext/smsplus/shared.h"
#include "gg_psg.h"

#define PSG_CLOCK_DIV16_FP  ((uint64_t)3579545u << 16) / 16u   /* ticks/s, 16.16 */

typedef struct {
	uint16_t period[4];   /* tone 0-2: 10-bit divider; [3] = noise control (low 3 bits) */
	uint16_t counter[4];
	uint8_t  atten[4];    /* 0 (loudest) .. 15 (off) */
	uint8_t  out[4];      /* square/noise output: 1 = high */
	uint8_t  noise_clk;   /* the noise channel's own divider output (shifts the LFSR on 0->1) */
	uint8_t  latch;       /* register 0-7 the last latch byte selected */
	uint16_t lfsr;
	uint32_t frac;        /* fractional chip ticks carried between samples (16.16) */
	uint32_t ticks_fp;    /* chip ticks per output sample (16.16) */
	int32_t  dc_x[2];     /* DC blocker: previous input, left/right */
	int32_t  dc_y[2];     /* DC blocker: previous output, 16.16 */
} gg_psg_t;

static gg_psg_t psg GG_BSS(psg);
static bool psg_mute GG_BSS(psg_mute);   /* synthesis off (gg_psg_set_synth) */

/* Per-channel peak level for attenuation 0..15 (2 dB steps). Four channels at
 * full volume sum to 4 * 7800 = 31200, inside int16 with headroom. */
static const int16_t psg_vol[16] = {
	7800, 6196, 4921, 3909, 3105, 2466, 1959, 1556,
	1236,  982,  780,  619,  492,  391,  310,    0
};

/* DC blocker pole: y = x - x1 + R*y1, R = 0.995 (cut-off ~35 Hz at 44.1 kHz). */
#define PSG_DC_R  65208   /* 0.995 in 16.16 */

static inline __attribute__((always_inline)) int16_t psg_dc_block(int ch, int32_t x)
{
	/* 64-bit: a step of more than 32767 between samples (all four channels
	   flipping at once; Sonic Chaos does it) overflowed the 16.16 sum and
	   wrapped into a full-scale pop. The state saturates at the output's range,
	   which only changes anything when the output clips anyway. */
	int64_t y = (int64_t)(x - psg.dc_x[ch]) * 65536 +(((int64_t)psg.dc_y[ch] * PSG_DC_R) >> 16);
	if (y > (int64_t)32767 << 16) y = (int64_t)32767 << 16;
	else if (y < (int64_t)-32768 * 65536) y = (int64_t)-32768 * 65536;
	psg.dc_x[ch] = x;
	psg.dc_y[ch] = (int32_t)y;
	return (int16_t)(y >> 16);
}

/* Reciprocals for the box filter (1..7 ticks per sample), 16.16. */
static const int32_t psg_recip[8] = { 0, 65536, 32768, 21845, 16384, 13107, 10923, 9362 };

/* Change the output rate without disturbing the chip (turbo renders each
 * frame at half the samples, so twice the chip time per sample). */
void gg_psg_set_rate(unsigned sample_rate)
{
	psg.ticks_fp = (uint32_t)(PSG_CLOCK_DIV16_FP / sample_rate);
}

/* Battery save: register writes still land (SN76496Write), only the per-sample
 * synthesis stops and the output is silence -- skipping the writes as well
 * would leave the chip in a stale state when audio comes back. */
void gg_psg_set_synth(bool on)
{
	psg_mute = !on;
}

/* The whole chip state, for save states. Rate fields are restored by the
 * caller (gg_psg_set_rate) since they belong to the output, not the game. */
void *gg_psg_state(size_t *size)
{
	*size = sizeof(psg);
	return &psg;
}

void gg_psg_reset(unsigned sample_rate)
{
	memset(&psg, 0, sizeof(psg));
	for (int ch = 0; ch < 4; ch++) {
		psg.atten[ch] = 15;
		psg.counter[ch] = 1;
	}
	psg.lfsr = 0x8000;
	psg.ticks_fp = (uint32_t)(PSG_CLOCK_DIV16_FP / sample_rate);
}

void in_ram(SN76496Write)(int chip, int data)
{
	(void)chip;
	if (data & 0x80) {
		/* Latch byte: 1 rr t dddd -- select register rr (t: 0 tone/noise, 1 volume)
		 * and write its low 4 bits. */
		psg.latch = (uint8_t)((data >> 4) & 7);
		const int ch = psg.latch >> 1;
		if (psg.latch & 1) {
			psg.atten[ch] = (uint8_t)(data & 0x0F);
		} else if (ch < 3) {
			psg.period[ch] = (uint16_t)((psg.period[ch] & 0x3F0) | (data & 0x0F));
		} else {
			psg.period[3] = (uint16_t)(data & 0x07);
			psg.lfsr = 0x8000;           /* any write to the noise register resets it */
		}
	} else {
		/* Data byte: 0 x dddddd -- the high 6 bits of a tone period, or (on
		 * Sega's chip) the low 4 bits of a volume / noise register again. */
		const int ch = psg.latch >> 1;
		if (psg.latch & 1) {
			psg.atten[ch] = (uint8_t)(data & 0x0F);
		} else if (ch < 3) {
			psg.period[ch] = (uint16_t)((psg.period[ch] & 0x00F) | ((data & 0x3F) << 4));
		} else {
			psg.period[3] = (uint16_t)(data & 0x07);
			psg.lfsr = 0x8000;
		}
	}
}

/* Advance the chip one tick (3.579545 MHz / 16). */
static inline __attribute__((always_inline)) void psg_tick(void)
{
	for (int ch = 0; ch < 3; ch++) {
		/* A period of 0 or 1 holds the output high: games use that with the
		 * volume register to play samples (speech, drums). */
		if (psg.period[ch] <= 1) {
			psg.out[ch] = 1;
			continue;
		}
		if (--psg.counter[ch] == 0) {
			psg.counter[ch] = psg.period[ch];
			psg.out[ch] ^= 1;
		}
	}

	if (--psg.counter[3] == 0) {
		const unsigned rate = psg.period[3] & 3;
		unsigned p = (rate == 3) ? psg.period[2] : (0x10u << rate);
		psg.counter[3] = (uint16_t)(p ? p : 1);
		psg.noise_clk ^= 1;
		if (psg.noise_clk) {
			/* 16-bit shift register. White noise taps bits 0 and 3 (Sega's
			 * chip); periodic noise feeds bit 0 straight back. */
			const unsigned fb = (psg.period[3] & 4)
			                  ? ((psg.lfsr ^ (psg.lfsr >> 3)) & 1)
			                  : (psg.lfsr & 1);
			psg.lfsr = (uint16_t)((psg.lfsr >> 1) | (fb << 15));
			psg.out[3] = (uint8_t)(psg.lfsr & 1);
		}
	}
}

void in_ram(SN76496Update)(int chip, int16_t *buffer[2], int length, unsigned char mask)
{
	(void)chip;
	int16_t *left = buffer[0], *right = buffer[1];
	if (psg_mute) {
		memset(left, 0, (size_t)length * sizeof(int16_t));
		memset(right, 0, (size_t)length * sizeof(int16_t));
		return;
	}

	for (int s = 0; s < length; s++) {
		psg.frac += psg.ticks_fp;
		unsigned n = psg.frac >> 16;
		psg.frac &= 0xFFFF;
		if (n > 7) n = 7;

		unsigned high[4] = { 0, 0, 0, 0 };
		for (unsigned t = 0; t < n; t++) {
			psg_tick();
			high[0] += psg.out[0];
			high[1] += psg.out[1];
			high[2] += psg.out[2];
			high[3] += psg.out[3];
		}

		int32_t l = 0, r = 0;
		for (int ch = 0; ch < 4; ch++) {
			/* Average of the bipolar output over the sample: level * (2h - n) / n. */
			const int32_t lvl = psg_vol[psg.atten[ch]];
			const int32_t v = n ? (lvl * ((int32_t)(2 * high[ch]) - (int32_t)n) * psg_recip[n]) >> 16
			                    : (psg.out[ch] ? lvl : -lvl);
			if (mask & (1u << (4 + ch))) l += v;
			if (mask & (1u << ch))       r += v;
		}
		left[s]  = psg_dc_block(0, l);
		right[s] = psg_dc_block(1, r);
	}
}

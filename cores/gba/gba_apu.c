/* GBA sound: DirectSound A/B + the four PSG channels. In-house code (GPLv3).
 *
 * Rendering is driven by time, not by a fixed tick: before any sound register
 * write and any DirectSound FIFO pop, gba_apu_sync() renders up to the current
 * CPU cycle. Each output sample is the box-filtered average of every channel
 * over its own span of cycles (sample k ends at cycle (k+1) * 280896 / spf of
 * the frame), then a DC blocker (~35 Hz high-pass) takes out the offset parked
 * channels leave (docs/adding-a-core.md, the PSG lessons from the GG core).
 *
 * All state lives in gba_t.apu, so save states and the interpreter-vs-
 * recompiler bit-exactness cover sound too. synth = 0 (battery save) keeps
 * every register write and every channel step but outputs silence.
 *
 * PSG timing in GBA cycles (16.78 MHz): square duty step (2048 - f) * 16,
 * wave sample (2048 - f) * 8, noise ((r ? r * 16 : 8) << s) * 4, frame
 * sequencer 512 Hz = 32768 (length 256 Hz, sweep 128 Hz, envelope 64 Hz).
 */
#include "gba.h"
#include <string.h>

#define A (g->apu)
#define SEQ_PERIOD 32768

static const uint8_t duty_table[4] = { 0x01, 0x81, 0x87, 0x7E };  /* 12.5, 25, 50, 75 % */

void gba_apu_reset(gba_t *g, uint32_t spf) {
	memset(&A, 0, sizeof(A));
	A.spf = spf > GBA_AUDIO_MAX_SPF ? GBA_AUDIO_MAX_SPF : spf;
	A.seq_timer = SEQ_PERIOD;
	A.frame_start = g->cycles;
	A.synth = 1;
	for (int c = 0; c < 4; ++c) A.ch[c].timer = 1;
	A.ch[3].lfsr = 0x7FFF;
}

/* ---------------------------------------------------------------- channels */
static int32_t period(const gba_psg_ch_t *ch, int c) {
	switch (c) {
	case 0: case 1: return (2048 - ch->freq) * 16;
	case 2: return (2048 - ch->freq) * 8;
	default: return ((ch->div ? ch->div * 16 : 8) << ch->shift) * 4;
	}
}

static int level(gba_t *g, int c) {
	gba_psg_ch_t *ch = &A.ch[c];
	if (!ch->on || !ch->dac) return 0;
	switch (c) {
	case 0: case 1:
		return ((duty_table[ch->duty] >> (7 - ch->pos)) & 1) ? ch->vol : -(int) ch->vol;
	case 2: {
		uint32_t pos = ch->pos;
		uint32_t bank = ch->bank_mode ? (ch->bank_play ^ (pos >> 5)) : ch->bank_play;
		uint8_t b = A.wave[bank & 1][(pos & 31) >> 1];
		int nib = (pos & 1) ? (b & 0xF) : (b >> 4);
		int v = nib * 2 - 15;
		if (ch->force75) return v * 3 / 4;
		switch (ch->vol_code) {
		case 0: return 0;
		case 1: return v;
		case 2: return v / 2;
		default: return v / 4;
		}
	}
	default:
		return (ch->lfsr & 1) ? -(int) ch->vol : ch->vol;
	}
}

static void step(gba_t *g, int c) {
	gba_psg_ch_t *ch = &A.ch[c];
	switch (c) {
	case 0: case 1: ch->pos = (uint8_t) ((ch->pos + 1) & 7); break;
	case 2: ch->pos = (uint8_t) ((ch->pos + 1) & (ch->bank_mode ? 63 : 31)); break;
	default:
		if (ch->shift < 14) {
			uint16_t x = (uint16_t) ((ch->lfsr ^ (ch->lfsr >> 1)) & 1);
			ch->lfsr = (uint16_t) ((ch->lfsr >> 1) | (x << 14));
			if (ch->width7) ch->lfsr = (uint16_t) ((ch->lfsr & ~0x40u) | (x << 6));
		}
		break;
	}
}

/* integral of channel c's level over dt cycles; advances its timer */
static int64_t GBA_HOT(integrate)(gba_t *g, int c, uint32_t dt) {
	gba_psg_ch_t *ch = &A.ch[c];
	if (!ch->on || !ch->dac) return 0;
	int64_t sum = 0;
	while (dt) {
		uint32_t s = (uint32_t) ch->timer < dt ? (uint32_t) ch->timer : dt;
		sum += (int64_t) level(g, c) * s;
		ch->timer -= (int32_t) s;
		dt -= s;
		if (ch->timer <= 0) {
			step(g, c);
			ch->timer = period(ch, c);
		}
	}
	return sum;
}

static void sweep_calc(gba_t *g, int write) {
	gba_psg_ch_t *ch = &A.ch[0];
	uint32_t d = ch->sw_shadow >> ch->sw_shift;
	uint32_t f = ch->sw_dir ? ch->sw_shadow - d : ch->sw_shadow + d;
	if (f > 2047) {
		ch->on = 0;
	} else if (write && ch->sw_shift) {
		ch->sw_shadow = (uint16_t) f;
		ch->freq = (uint16_t) f;
	}
}

static void seq_step(gba_t *g) {
	int s = A.seq_step;
	if (!(s & 1)) { /* length, 256 Hz */
		for (int c = 0; c < 4; ++c) {
			gba_psg_ch_t *ch = &A.ch[c];
			if (ch->len_en && ch->len && !--ch->len) ch->on = 0;
		}
	}
	if (s == 2 || s == 6) { /* sweep, 128 Hz */
		gba_psg_ch_t *ch = &A.ch[0];
		if (ch->sw_timer && !--ch->sw_timer) {
			ch->sw_timer = ch->sw_period ? ch->sw_period : 8;
			if (ch->sw_on && ch->sw_period) {
				sweep_calc(g, 1);
				sweep_calc(g, 0);
			}
		}
	}
	if (s == 7) { /* envelope, 64 Hz */
		static const int env_ch[3] = { 0, 1, 3 };
		for (int k = 0; k < 3; ++k) {
			gba_psg_ch_t *ch = &A.ch[env_ch[k]];
			if (!ch->env_period) continue;
			if (ch->env_timer && --ch->env_timer) continue;
			ch->env_timer = ch->env_period;
			if (ch->env_dir && ch->vol < 15) ++ch->vol;
			else if (!ch->env_dir && ch->vol) --ch->vol;
		}
	}
	A.seq_step = (uint8_t) ((s + 1) & 7);
}

/* ---------------------------------------------------------------- mixing */
static void GBA_HOT(emit)(gba_t *g) {
	for (int side = 0; side < 2; ++side) {
		/* about +-1000. The sum fits 32 bits by far (|acc| < ~2.3M: 4 PSG
		 * channels at 15 x 32 and 2 FIFOs at 128 x 16, over <= 381 cycles), so
		 * the M33's divider gives the same quotient as a 64-bit division
		 * (both truncate toward zero) at a fraction of the cost */
		int32_t x = 0;
		if (A.acc_t) {
			int64_t acc = A.acc[side];
			x = acc == (int32_t) acc ? (int32_t) acc / (int32_t) A.acc_t : (int32_t) (acc / (int64_t) A.acc_t);
		}
		x *= 48;  /* level-matched to mGBA (compare_wav.py) with headroom: intro peaks ~14k */
		/* DC blocker: y = x - x[-1] + 0.995 * y[-1] */
		int32_t y = x - A.dc_in[side] + (int32_t) (((int64_t) A.dc_out[side] * 4075) >> 12);
		A.dc_in[side] = x;
		A.dc_out[side] = y;
		if (y > 32767) y = 32767;
		if (y < -32768) y = -32768;
		if (!A.synth) y = 0;
		if (A.out_pos < A.spf) A.buf[2 * A.out_pos + (uint32_t) side] = (int16_t) y;
		A.acc[side] = 0;
	}
	A.acc_t = 0;
	++A.out_pos;
}

/* (k + 1) * 280896 < 2^32 for every k < GBA_AUDIO_MAX_SPF: 32-bit math and
 * the hardware divider, not a 64-bit library division */
static inline uint32_t sample_end(gba_t *g, uint32_t k) {
	return ((k + 1) * (uint32_t) GBA_FRAME_CYCLES) / A.spf;
}
_Static_assert((uint64_t) GBA_AUDIO_MAX_SPF * GBA_FRAME_CYCLES < 0x100000000ull, "sample_end overflows 32 bits");

/* render from A.time up to 'target' cycles into the frame */
static void GBA_HOT(advance)(gba_t *g, uint32_t target) {
	uint16_t cnt_l = gba_io16(g, 0x80), cnt_h = gba_io16(g, REG_SOUNDCNT_H);
	int master = (gba_io16(g, REG_SOUNDCNT_X) >> 7) & 1;
	static const int ratio_mul[4] = { 1, 2, 4, 4 };
	int psg_mul[2] = { ((cnt_l & 7) + 1) * ratio_mul[cnt_h & 3], (((cnt_l >> 4) & 7) + 1) * ratio_mul[cnt_h & 3] };
	int dsa = (cnt_h & 4) ? 16 : 8, dsb = (cnt_h & 8) ? 16 : 8;  /* x4 for the /4 at emit */
	while (A.time < target && A.out_pos < A.spf) {
		const uint32_t end = sample_end(g, A.out_pos);   /* out_pos only moves in emit, below */
		uint32_t s = target - A.time;
		uint32_t to_b = end - A.time;
		if (to_b < s) s = to_b;
		if ((uint32_t) A.seq_timer < s) s = (uint32_t) A.seq_timer;
		if (master) {
			for (int c = 0; c < 4; ++c) {
				int64_t v = integrate(g, c, s);
				if (cnt_l & (0x100 << c)) A.acc[0] += v * psg_mul[0];  /* right */
				if (cnt_l & (0x1000 << c)) A.acc[1] += v * psg_mul[1]; /* left */
			}
			if (!A.ds_mute) {
				int64_t la = (int64_t) g->dsound.latch[0] * dsa * s, lb = (int64_t) g->dsound.latch[1] * dsb * s;
				if (cnt_h & 0x0100) A.acc[0] += la;
				if (cnt_h & 0x0200) A.acc[1] += la;
				if (cnt_h & 0x1000) A.acc[0] += lb;
				if (cnt_h & 0x2000) A.acc[1] += lb;
			}
		} else {
			for (int c = 0; c < 4; ++c) integrate(g, c, s);
		}
		A.acc_t += s;
		A.time += s;
		A.seq_timer -= (int32_t) s;
		if (A.seq_timer <= 0) {
			A.seq_timer = SEQ_PERIOD;
			seq_step(g);
		}
		if (A.time >= end) {
			/* acc holds level x cycles x mul; /4 here brings DS and PSG to ~+-512 each */
			A.acc[0] /= 4;
			A.acc[1] /= 4;
			emit(g);
		}
	}
}

void GBA_HOT(gba_apu_sync)(gba_t *g) {
	uint64_t t = g->cycles + (uint64_t) (g->slice_len - g->run_budget);
	uint64_t rel = t > A.frame_start ? t - A.frame_start : 0;
	if (rel > GBA_FRAME_CYCLES) rel = GBA_FRAME_CYCLES;
	if (rel > A.time) {
		GBA_PROF_BEGIN(GBA_PROF_APU);
		advance(g, (uint32_t) rel);
		GBA_PROF_END();
	}
}

/* (flash, not the code slice: core0, once a frame -- its loop stays in the XIP
 * cache once it runs. The slice's room went to core1's code that runs with the
 * scan lock held, which must never touch flash: gba_video.h, run 54) */
void gba_apu_end_frame(gba_t *g) {
	GBA_PROF_BEGIN(GBA_PROF_APU);
	advance(g, GBA_FRAME_CYCLES);
	while (A.out_pos < A.spf) emit(g);  /* rounding guard */
	A.frame_start += GBA_FRAME_CYCLES;
	A.time = 0;
	A.out_pos = 0;
	GBA_PROF_END();
}

/* ---------------------------------------------------------------- registers */
static void trigger(gba_t *g, int c) {
	gba_psg_ch_t *ch = &A.ch[c];
	ch->on = ch->dac;
	if (!ch->len) ch->len = c == 2 ? 256 : 64;
	ch->timer = period(ch, c);
	if (c == 2) ch->pos = 0;
	if (c != 2) {
		uint16_t env = gba_io16(g, c == 0 ? 0x62 : c == 1 ? 0x68 : 0x78);
		ch->vol = (uint8_t) (env >> 12);
		ch->env_dir = (env >> 11) & 1;
		ch->env_period = (env >> 8) & 7;
		ch->env_timer = ch->env_period;
	}
	if (c == 3) ch->lfsr = ch->width7 ? 0x7F : 0x7FFF;
	if (c == 0) {
		ch->sw_shadow = ch->freq;
		ch->sw_timer = ch->sw_period ? ch->sw_period : 8;
		ch->sw_on = ch->sw_period || ch->sw_shift;
		if (ch->sw_shift) sweep_calc(g, 0);
	}
}

static void env_reg(gba_psg_ch_t *ch, uint16_t v, int has_duty) {
	ch->len = (uint16_t) (64 - (v & 63));
	if (has_duty) ch->duty = (v >> 6) & 3;
	ch->dac = (v & 0xF800) != 0;
	if (!ch->dac) ch->on = 0;
}

void gba_apu_write(gba_t *g, uint32_t off, uint16_t v) {
	gba_psg_ch_t *ch = A.ch;
	switch (off) {
	case 0x60: ch[0].sw_shift = v & 7; ch[0].sw_dir = (v >> 3) & 1; ch[0].sw_period = (v >> 4) & 7; break;
	case 0x62: env_reg(&ch[0], v, 1); break;
	case 0x64:
		ch[0].freq = v & 0x7FF; ch[0].len_en = (v >> 14) & 1;
		if (v & 0x8000) trigger(g, 0);
		break;
	case 0x68: env_reg(&ch[1], v, 1); break;
	case 0x6C:
		ch[1].freq = v & 0x7FF; ch[1].len_en = (v >> 14) & 1;
		if (v & 0x8000) trigger(g, 1);
		break;
	case 0x70:
		ch[2].bank_mode = (v >> 5) & 1; ch[2].bank_play = (v >> 6) & 1; ch[2].dac = (v >> 7) & 1;
		if (!ch[2].dac) ch[2].on = 0;
		break;
	case 0x72:
		ch[2].len = (uint16_t) (256 - (v & 0xFF)); ch[2].vol_code = (v >> 13) & 3; ch[2].force75 = (v >> 15) & 1;
		break;
	case 0x74:
		ch[2].freq = v & 0x7FF; ch[2].len_en = (v >> 14) & 1;
		if (v & 0x8000) trigger(g, 2);
		break;
	case 0x78: env_reg(&ch[3], v, 0); break;
	case 0x7C:
		ch[3].div = v & 7; ch[3].width7 = (v >> 3) & 1; ch[3].shift = (v >> 4) & 15; ch[3].len_en = (v >> 14) & 1;
		if (v & 0x8000) trigger(g, 3);
		break;
	case 0x84:
		if (!(v & 0x80)) {
			for (int c = 0; c < 4; ++c) A.ch[c].on = 0;
		}
		break;
	default:
		if (off >= 0x90 && off < 0xA0) {
			/* the CPU sees the bank that is not playing */
			uint8_t *b = A.wave[(ch[2].bank_play ^ 1) & 1];
			b[off - 0x90] = (uint8_t) v;
			b[off - 0x90 + 1] = (uint8_t) (v >> 8);
		}
		break;
	}
}

uint16_t gba_apu_read(gba_t *g, uint32_t off) {
	if (off == REG_SOUNDCNT_X) {
		gba_apu_sync(g);
		uint16_t v = gba_io16(g, off) & 0x80;
		for (int c = 0; c < 4; ++c) {
			if (A.ch[c].on) v |= (uint16_t) (1 << c);
		}
		return v;
	}
	if (off >= 0x90 && off < 0xA0) {
		const uint8_t *b = A.wave[(A.ch[2].bank_play ^ 1) & 1];
		return (uint16_t) (b[off - 0x90] | (b[off - 0x90 + 1] << 8));
	}
	return gba_io16(g, off);
}

/**
 * minigb_apu is released under the terms listed within the LICENSE file.
 *
 * minigb_apu emulates the audio processing unit (APU) of the Game Boy. This
 * project is based on MiniGBS by Alex Baines: https://github.com/baines/MiniGBS
 *
 * --------------------------------------------------------------------------
 * RP2350-GBC: two synthesis engines live in this file, selected at compile
 * time via MINIGB_APU_ACCURATE:
 *
 *   1 (default) - timed, frame-sequenced engine. Register writes carry a
 *                 frame-relative cycle timestamp (see audio_write) and are
 *                 replayed at the correct output sample instead of being
 *                 coalesced at the frame boundary. Channels are driven by real
 *                 frequency timers and a 512Hz frame sequencer (length 256Hz,
 *                 sweep 128Hz, envelope 64Hz), and each output sample is a box
 *                 average of the channel waveform (anti-aliasing). Channels mix
 *                 as bipolar (zero-centred) signals so enable/disable/trigger
 *                 transitions add no DC step (which would pop); residual DC is
 *                 removed by the hardware's output capacitor.
 *
 *   0           - legacy snapshot engine (original minigb_apu), kept verbatim
 *                 for instant A/B comparison or rollback on the device.
 * --------------------------------------------------------------------------
 */

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "minigb_apu.h"

#ifndef MINIGB_APU_ACCURATE
#define MINIGB_APU_ACCURATE 1
#endif

#if MINIGB_APU_ACCURATE
/* ======================================================================== *
 *  Accurate engine: timed writes + frame sequencer + frequency timers       *
 * ======================================================================== */

#define AUDIO_MEM_SIZE		(0xFF3F - 0xFF10 + 1)
#define AUDIO_ADDR_COMPENSATION	0xFF10

/* One emulated video frame spans this many APU cycles. The APU runs off a
 * constant 4.19MHz clock, so this is independent of CGB double-speed: the
 * write timestamps fed to audio_write are already normalised to single-speed
 * (CPU cycles >> doubleSpeed) by the emulator core. */
#define APU_FRAME_CYCLES	((uint32_t)SCREEN_REFRESH_CYCLES)

/* The frame sequencer steps at 512Hz => one step every 8192 APU cycles. */
#define FS_PERIOD		8192u

/* Output gain applied after the (master_vol + 1) multiply. Purely a loudness
 * knob; the I2S/DAC volume control sits downstream of this. (Channel output is
 * bipolar ±15, so this is half the gain a unsigned 0..15 mix would use.) */
#define APU_GAIN		28

/* Register writes buffered per frame for timed replay. Overflow writes still
 * land in audio_mem for CPU reads; only their sub-frame timing is dropped. */
/* Sized with headroom for a single GB frame. Turbo fast-forward merges two
 * frames into one buffer (see apu_cycle_base), so allow ~2 frames' worth. */
#define APU_MAX_EVENTS		1024

#define NR52_ADDR		0xFF26
#define WAVE_RAM_ADDR		0xFF30

struct apu_chan {
	uint8_t  dac_on;
	uint8_t  enabled;	/* channel currently producing output */
	uint8_t  on_left;
	uint8_t  on_right;

	uint16_t freq;		/* 11-bit frequency code */
	int32_t  timer;		/* frequency timer (APU cycles, counts down) */

	uint8_t  volume;	/* current volume 0..15 */
	uint8_t  env_init;	/* initial volume 0..15 */
	uint8_t  env_add;	/* envelope direction (1 = increase) */
	uint8_t  env_period;	/* envelope period 0..7 */
	uint8_t  env_timer;	/* envelope step countdown */

	uint16_t length;	/* length counter remaining */
	uint8_t  len_enable;

	/* square (channels 0, 1) */
	uint8_t  duty;		/* 0..3 */
	uint8_t  duty_pos;	/* 0..7 */

	/* sweep (channel 0 only) */
	uint8_t  sweep_period;
	uint8_t  sweep_neg;
	uint8_t  sweep_shift;
	uint8_t  sweep_timer;
	uint8_t  sweep_on;
	uint16_t sweep_shadow;

	/* wave (channel 2) */
	uint8_t  wave_pos;	/* 0..31 */
	uint8_t  wave_vol;	/* volume code 0..3 */

	/* noise (channel 3) */
	uint16_t lfsr;
	uint8_t  lfsr_short;	/* 1 = 7-bit LFSR */
	uint8_t  noise_div;	/* divisor code 0..7 */
	uint8_t  noise_shift;	/* clock shift 0..15 */
};

static struct apu_chan chans[4];
static uint8_t  wave_ram[16];
static uint8_t  audio_mem[AUDIO_MEM_SIZE];	/* register backing store for CPU reads */
static uint8_t  apu_power;
static uint8_t  master_l, master_r;		/* NR50 volumes 0..7 */

/* timed register-write queue */
struct apu_event { uint32_t cycle; uint16_t addr; uint8_t val; };
static struct apu_event evq[APU_MAX_EVENTS];
static uint16_t evq_count;
static uint32_t last_write_cycle;
/* Cycle offset for the current output buffer. Normal mode keeps this 0 (one GB
 * frame per buffer). Turbo calls audio_extend_window() to bump it by one frame
 * so a second frame's events accumulate after the first and both render into a
 * single callback -> continuous, pitched-up fast-forward audio. */
static uint32_t apu_cycle_base;

/* frame sequencer */
static uint32_t fs_counter;
static uint8_t  fs_step;

/* Duty waveforms, step 0 in bit 0. Densities: 12.5%, 25%, 50%, 75%. */
static const uint8_t duty_tbl[4]       = { 0x80, 0x81, 0xE1, 0x7E };
static const uint16_t noise_div_tbl[8] = { 8, 16, 32, 48, 64, 80, 96, 112 };

static inline uint32_t square_period(const struct apu_chan *c)
{
	return (uint32_t)((2048 - c->freq) * 4);
}

/* Returns the candidate sweep frequency and disables ch0 on overflow. */
static uint16_t sweep_calc(struct apu_chan *c)
{
	uint16_t delta = c->sweep_shadow >> c->sweep_shift;
	uint16_t nf = c->sweep_neg ? (uint16_t)(c->sweep_shadow - delta)
				   : (uint16_t)(c->sweep_shadow + delta);
	if (nf > 2047)
		c->enabled = 0;
	return nf;
}

static void chan_trigger(uint_fast8_t i)
{
	struct apu_chan *c = &chans[i];

	c->enabled = c->dac_on ? 1 : 0;

	if (c->length == 0)
		c->length = (i == 2) ? 256 : 64;

	c->volume    = c->env_init;
	c->env_timer = c->env_period ? c->env_period : 8;

	if (i == 2) {
		c->timer    = (int32_t)((2048 - c->freq) * 2);
		c->wave_pos = 0;
	} else if (i == 3) {
		c->timer = (int32_t)(noise_div_tbl[c->noise_div] << c->noise_shift);
		c->lfsr  = 0x7FFF;
	} else {
		c->timer = (int32_t)square_period(c);
	}

	if (i == 0) {
		c->sweep_shadow = c->freq;
		c->sweep_timer  = c->sweep_period ? c->sweep_period : 8;
		c->sweep_on     = (c->sweep_period || c->sweep_shift) ? 1 : 0;
		if (c->sweep_shift)
			sweep_calc(c);	/* trigger-time overflow check */
	}
}

static void clock_length(void)
{
	for (uint_fast8_t i = 0; i < 4; i++) {
		struct apu_chan *c = &chans[i];
		if (c->len_enable && c->length > 0) {
			c->length--;
			if (c->length == 0)
				c->enabled = 0;
		}
	}
}

static void clock_envelope(void)
{
	for (uint_fast8_t i = 0; i < 4; i++) {
		struct apu_chan *c = &chans[i];
		if (i == 2 || c->env_period == 0)	/* wave has no envelope */
			continue;
		if (c->env_timer > 0)
			c->env_timer--;
		if (c->env_timer == 0) {
			c->env_timer = c->env_period;
			if (c->env_add) {
				if (c->volume < 15) c->volume++;
			} else {
				if (c->volume > 0) c->volume--;
			}
		}
	}
}

static void clock_sweep(void)
{
	struct apu_chan *c = &chans[0];
	if (c->sweep_timer > 0)
		c->sweep_timer--;
	if (c->sweep_timer == 0) {
		c->sweep_timer = c->sweep_period ? c->sweep_period : 8;
		if (c->sweep_on && c->sweep_period) {
			uint16_t nf = sweep_calc(c);
			if (nf <= 2047 && c->sweep_shift) {
				c->sweep_shadow = nf;
				c->freq = nf;
				sweep_calc(c);	/* second overflow check */
			}
		}
	}
}

static void fs_clock(void)
{
	switch (fs_step) {
	case 0: case 4: clock_length(); break;
	case 2: case 6: clock_length(); clock_sweep(); break;
	case 7: clock_envelope(); break;
	default: break;
	}
	fs_step = (fs_step + 1) & 7;
}

/* Apply a register write to the synthesis state at its (replayed) moment. */
static void apply_reg(uint16_t addr, uint8_t val)
{
	if (addr >= WAVE_RAM_ADDR) {
		wave_ram[addr - WAVE_RAM_ADDR] = val;
		return;
	}

	if (addr == NR52_ADDR) {
		uint8_t now = (val & 0x80) ? 1 : 0;
		if (!now && apu_power) {
			memset(chans, 0, sizeof(chans));
			master_l = master_r = 0;
			fs_step = 0;
			fs_counter = 0;
		}
		apu_power = now;
		return;
	}

	if (!apu_power)
		return;

	uint_fast8_t i = (addr - 0xFF10) / 5;	/* channel for the per-channel block */

	switch (addr) {
	case 0xFF10:	/* NR10 sweep */
		chans[0].sweep_period = (val >> 4) & 0x07;
		chans[0].sweep_neg    = (val >> 3) & 1;
		chans[0].sweep_shift  = val & 0x07;
		break;

	case 0xFF11:	/* NR11 / NR21 duty + length */
	case 0xFF16:
		chans[i].duty   = val >> 6;
		chans[i].length = 64 - (val & 0x3F);
		break;

	case 0xFF12:	/* NR12 / NR22 / NR42 envelope + DAC */
	case 0xFF17:
	case 0xFF21:
		chans[i].env_init   = val >> 4;
		chans[i].env_add    = (val >> 3) & 1;
		chans[i].env_period = val & 0x07;
		chans[i].dac_on     = (val & 0xF8) ? 1 : 0;
		if (!chans[i].dac_on)
			chans[i].enabled = 0;
		break;

	case 0xFF13:	/* NR13 / NR23 freq low */
	case 0xFF18:
		chans[i].freq = (chans[i].freq & 0x0700) | val;
		break;

	case 0xFF14:	/* NR14 / NR24 freq high + length-enable + trigger */
	case 0xFF19:
		chans[i].freq = (chans[i].freq & 0x00FF) | ((uint16_t)(val & 0x07) << 8);
		chans[i].len_enable = (val >> 6) & 1;
		if (val & 0x80)
			chan_trigger(i);
		break;

	case 0xFF1A:	/* NR30 wave DAC power */
		chans[2].dac_on = (val & 0x80) ? 1 : 0;
		if (!chans[2].dac_on)
			chans[2].enabled = 0;
		break;

	case 0xFF1B:	/* NR31 wave length */
		chans[2].length = 256 - val;
		break;

	case 0xFF1C:	/* NR32 wave volume code */
		chans[2].wave_vol = (val >> 5) & 0x03;
		break;

	case 0xFF1D:	/* NR33 wave freq low */
		chans[2].freq = (chans[2].freq & 0x0700) | val;
		break;

	case 0xFF1E:	/* NR34 wave freq high + length-enable + trigger */
		chans[2].freq = (chans[2].freq & 0x00FF) | ((uint16_t)(val & 0x07) << 8);
		chans[2].len_enable = (val >> 6) & 1;
		if (val & 0x80)
			chan_trigger(2);
		break;

	case 0xFF20:	/* NR41 noise length */
		chans[3].length = 64 - (val & 0x3F);
		break;

	case 0xFF22:	/* NR43 noise clock */
		chans[3].noise_shift = (val >> 4) & 0x0F;
		chans[3].lfsr_short  = (val >> 3) & 1;
		chans[3].noise_div   = val & 0x07;
		break;

	case 0xFF23:	/* NR44 noise length-enable + trigger */
		chans[3].len_enable = (val >> 6) & 1;
		if (val & 0x80)
			chan_trigger(3);
		break;

	case 0xFF24:	/* NR50 master volume */
		master_l = (val >> 4) & 0x07;
		master_r = val & 0x07;
		break;

	case 0xFF25:	/* NR51 panning */
		for (uint_fast8_t j = 0; j < 4; j++) {
			chans[j].on_left  = (val >> (4 + j)) & 1;
			chans[j].on_right = (val >> j) & 1;
		}
		break;

	default:
		break;
	}
}

/* Each render_* returns the integral of the channel level over dt cycles, i.e.
 * sum(level * sub_cycles); the caller divides by dt for the box-averaged sample.
 * Levels are bipolar (centred on zero) rather than the raw unsigned 0..15 DAC
 * value, so a channel enabling/disabling or triggering does not inject a DC step
 * into the mix (which a highpass would turn into an audible pop). The hardware's
 * output capacitor removes any residual DC, so no software DC blocker is used. */
static int32_t render_square(struct apu_chan *c, uint32_t dt)
{
	if (!c->enabled || !c->dac_on)
		return 0;
	int32_t acc = 0;
	uint32_t rem = dt;
	while (rem) {
		uint32_t step = ((uint32_t)c->timer < rem) ? (uint32_t)c->timer : rem;
		if (step == 0)
			step = 1;
		int32_t lvl = ((duty_tbl[c->duty] >> c->duty_pos) & 1) ? c->volume : -c->volume;
		acc += lvl * (int32_t)step;
		c->timer -= (int32_t)step;
		rem -= step;
		if (c->timer <= 0) {
			c->timer += (int32_t)square_period(c);
			if (c->timer <= 0)
				c->timer = 4;
			c->duty_pos = (c->duty_pos + 1) & 7;
		}
	}
	return acc;
}

static int32_t render_wave(struct apu_chan *c, uint32_t dt)
{
	if (!c->enabled || !c->dac_on)
		return 0;
	int32_t acc = 0;
	uint32_t rem = dt;
	while (rem) {
		uint32_t step = ((uint32_t)c->timer < rem) ? (uint32_t)c->timer : rem;
		if (step == 0)
			step = 1;
		uint8_t byte = wave_ram[c->wave_pos >> 1];
		uint8_t nib  = (c->wave_pos & 1) ? (byte & 0x0F) : (byte >> 4);
		/* Centre the 4-bit sample (-15..+15) then apply the volume shift:
		 * code 0 = mute, 1 = 100%, 2 = 50%, 3 = 25%. */
		int32_t lvl = c->wave_vol ? (((int32_t)nib * 2 - 15) >> (c->wave_vol - 1)) : 0;
		acc += lvl * (int32_t)step;
		c->timer -= (int32_t)step;
		rem -= step;
		if (c->timer <= 0) {
			c->timer += (int32_t)((2048 - c->freq) * 2);
			if (c->timer <= 0)
				c->timer = 2;
			c->wave_pos = (c->wave_pos + 1) & 31;
		}
	}
	return acc;
}

static int32_t render_noise(struct apu_chan *c, uint32_t dt)
{
	if (!c->enabled || !c->dac_on)
		return 0;
	int32_t acc = 0;
	uint32_t rem = dt;
	while (rem) {
		uint32_t step = ((uint32_t)c->timer < rem) ? (uint32_t)c->timer : rem;
		if (step == 0)
			step = 1;
		int32_t lvl = ((~c->lfsr) & 1) ? c->volume : -c->volume;
		acc += lvl * (int32_t)step;
		c->timer -= (int32_t)step;
		rem -= step;
		if (c->timer <= 0) {
			c->timer += (int32_t)(noise_div_tbl[c->noise_div] << c->noise_shift);
			if (c->timer <= 0)
				c->timer = 8;
			uint16_t x = (c->lfsr ^ (c->lfsr >> 1)) & 1;
			c->lfsr = (uint16_t)((c->lfsr >> 1) | (x << 14));
			if (c->lfsr_short) {
				c->lfsr &= (uint16_t)~(1 << 6);
				c->lfsr |= (uint16_t)(x << 6);
			}
		}
	}
	return acc;
}

void audio_callback(void *userdata, int16_t *stream, size_t len)
{
	(void)userdata;
	(void)len;

	uint16_t ev = 0;
	uint32_t cycle_now = 0;
	uint32_t frac = 0;
	/* Cycles per output sample as a .16 fixed-point step, split into integer
	 * and fractional parts. Accumulating only the small fractional remainder
	 * keeps cycle_now bounded by APU_FRAME_CYCLES (a single uint32 accumulator
	 * of the full step would overflow ~4.6e9 part-way through the frame). */
	/* Render the whole accumulated window (one frame normally, two in turbo)
	 * into the fixed AUDIO_SAMPLES buffer. A wider span just makes each sample
	 * cover more cycles -> the audio plays back faster/higher-pitched. */
	const uint32_t span = apu_cycle_base + APU_FRAME_CYCLES;
	const uint32_t inc =
		(uint32_t)(((uint64_t)span << 16) / AUDIO_SAMPLES);
	const uint32_t inc_int  = inc >> 16;
	const uint32_t inc_frac = inc & 0xFFFFu;

	for (uint32_t s = 0; s < AUDIO_SAMPLES; s++) {
		uint32_t cycle_next = cycle_now + inc_int;
		frac += inc_frac;
		if (frac >= 0x10000u) {
			frac -= 0x10000u;
			cycle_next++;
		}
		if (cycle_next > span)
			cycle_next = span;

		/* apply timed register writes due by the end of this sample */
		while (ev < evq_count && evq[ev].cycle <= cycle_next) {
			apply_reg(evq[ev].addr, evq[ev].val);
			ev++;
		}

		uint32_t dt = cycle_next - cycle_now;
		cycle_now = cycle_next;
		if (dt == 0)
			dt = 1;

		/* advance the frame sequencer across this window */
		fs_counter += dt;
		while (fs_counter >= FS_PERIOD) {
			fs_counter -= FS_PERIOD;
			fs_clock();
		}

		int32_t i0 = render_square(&chans[0], dt);
		int32_t i1 = render_square(&chans[1], dt);
		int32_t i2 = render_wave(&chans[2], dt);
		int32_t i3 = render_noise(&chans[3], dt);

		int32_t li = 0, ri = 0;
		if (chans[0].on_left)  li += i0;
		if (chans[1].on_left)  li += i1;
		if (chans[2].on_left)  li += i2;
		if (chans[3].on_left)  li += i3;
		if (chans[0].on_right) ri += i0;
		if (chans[1].on_right) ri += i1;
		if (chans[2].on_right) ri += i2;
		if (chans[3].on_right) ri += i3;

		/* box-averaged bipolar level * (master + 1) * gain, then clamp */
		int32_t out_l = (li * (int32_t)(master_l + 1) * APU_GAIN) / (int32_t)dt;
		int32_t out_r = (ri * (int32_t)(master_r + 1) * APU_GAIN) / (int32_t)dt;
		if (out_l > 32767) out_l = 32767;
		else if (out_l < -32768) out_l = -32768;
		if (out_r > 32767) out_r = 32767;
		else if (out_r < -32768) out_r = -32768;

		stream[2 * s + 0] = (int16_t)out_l;
		stream[2 * s + 1] = (int16_t)out_r;
	}

	/* apply any writes timestamped past the frame end so synthesis and reads
	 * carry the right state into the next frame */
	while (ev < evq_count) {
		apply_reg(evq[ev].addr, evq[ev].val);
		ev++;
	}

	/* reflect live channel-enable status into NR52 for CPU reads */
	audio_mem[NR52_ADDR - AUDIO_ADDR_COMPENSATION] =
		(uint8_t)((apu_power ? 0x80 : 0x00) |
			  (chans[3].enabled << 3) | (chans[2].enabled << 2) |
			  (chans[1].enabled << 1) |  chans[0].enabled);

	evq_count = 0;
	last_write_cycle = 0;
	apu_cycle_base = 0;	/* close the merge window for the next buffer */
}

/* Advance one frame without rendering (battery save). See the header for why
 * skipping audio_callback() entirely strands the engine. Everything here is the
 * bookkeeping half of audio_callback(); only the per-sample synthesis loop is
 * left out. */
void audio_drain_frame(void)
{
	/* Apply this frame's writes at frame granularity. Sub-frame timing is the
	 * one thing genuinely lost, and it is inaudible in a mode that emits no
	 * audio -- what matters is that apu_power, the channel enables and the
	 * NR50/NR51 mix end up where the game put them. */
	for (uint16_t ev = 0; ev < evq_count; ev++)
		apply_reg(evq[ev].addr, evq[ev].val);

	/* Envelopes, length counters and sweeps are clocked by the 512Hz sequencer,
	 * not by the sample loop, so keep it running: without this a note that
	 * should have decayed or timed out during battery save comes back at full
	 * volume on exit. */
	fs_counter += APU_FRAME_CYCLES;
	while (fs_counter >= FS_PERIOD) {
		fs_counter -= FS_PERIOD;
		fs_clock();
	}

	/* The same NR52 readback audio_callback() maintains -- sound drivers poll it
	 * to tell whether a channel is still sounding, and a stale answer makes them
	 * skip the very writes that would bring audio back. */
	audio_mem[NR52_ADDR - AUDIO_ADDR_COMPENSATION] =
		(uint8_t)((apu_power ? 0x80 : 0x00) |
			  (chans[3].enabled << 3) | (chans[2].enabled << 2) |
			  (chans[1].enabled << 1) |  chans[0].enabled);

	evq_count = 0;
	last_write_cycle = 0;
	apu_cycle_base = 0;
}

uint8_t audio_read(const uint16_t addr)
{
	static const uint8_t ortab[] = {
		0x80, 0x3f, 0x00, 0xff, 0xbf,
		0xff, 0x3f, 0x00, 0xff, 0xbf,
		0x7f, 0xff, 0x9f, 0xff, 0xbf,
		0xff, 0xff, 0x00, 0x00, 0xbf,
		0x00, 0x00, 0x70,
		0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
		0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
	};

	return audio_mem[addr - AUDIO_ADDR_COMPENSATION] |
		ortab[addr - AUDIO_ADDR_COMPENSATION];
}

void audio_write(const uint16_t addr, const uint8_t val, uint32_t cycle)
{
	const uint16_t off = addr - AUDIO_ADDR_COMPENSATION;

	/* Clamp the frame-relative timestamp, then shift it into the current merge
	 * window. In turbo, audio_extend_window() advances apu_cycle_base by a frame
	 * so the second frame's events land after the first instead of overwriting
	 * them. In normal mode apu_cycle_base is always 0, so this is a no-op. */
	if (cycle > APU_FRAME_CYCLES)
		cycle = APU_FRAME_CYCLES;
	cycle += apu_cycle_base;

	/* A timestamp lower than the previous one marks a new window. This also
	 * discards events from frames whose audio_callback was skipped
	 * (power-save), keeping the queue bounded. */
	if (cycle < last_write_cycle)
		evq_count = 0;
	last_write_cycle = cycle;

	/* Keep audio_mem coherent for CPU reads, mirroring the power gating. */
	if (addr == NR52_ADDR) {
		audio_mem[off] = val & 0x80;
		if ((val & 0x80) == 0)
			memset(audio_mem, 0x00, NR52_ADDR - AUDIO_ADDR_COMPENSATION);
	} else if (addr >= WAVE_RAM_ADDR) {
		audio_mem[off] = val;		/* wave RAM is writable regardless of power */
	} else {
		if (audio_mem[NR52_ADDR - AUDIO_ADDR_COMPENSATION] == 0x00)
			return;			/* APU powered off: write ignored */
		audio_mem[off] = val;
	}

	if (evq_count < APU_MAX_EVENTS) {
		evq[evq_count].cycle = cycle;
		evq[evq_count].addr  = addr;
		evq[evq_count].val   = val;
		evq_count++;
	}
}

/* Turbo fast-forward: extend the current output window by one GB frame so the
 * next frame's events accumulate after the current ones (capped at a two-frame
 * window). The following audio_callback then folds both frames into a single
 * buffer. Normal mode never calls this, so it has no effect there. */
void audio_extend_window(void)
{
	if (apu_cycle_base < APU_FRAME_CYCLES)
		apu_cycle_base += APU_FRAME_CYCLES;
}

/* Drop any partially-accumulated window (e.g. when leaving turbo) so the next
 * buffer starts clean as a single frame. */
void audio_reset_window(void)
{
	apu_cycle_base = 0;
	evq_count = 0;
	last_write_cycle = 0;
}

void audio_init(void)
{
	static const uint8_t regs_init[] = {
		0x80, 0xBF, 0xF3, 0xFF, 0x3F,
		0xFF, 0x3F, 0x00, 0xFF, 0x3F,
		0x7F, 0xFF, 0x9F, 0xFF, 0x3F,
		0xFF, 0xFF, 0x00, 0x00, 0x3F,
		0x77, 0xF3, 0xF1
	};
	static const uint8_t wave_init[] = {
		0xac, 0xdd, 0xda, 0x48, 0x36, 0x02, 0xcf, 0x16,
		0x2c, 0x04, 0xe5, 0x2c, 0xac, 0xdd, 0xda, 0x48
	};

	memset(chans, 0, sizeof(chans));
	memset(audio_mem, 0, sizeof(audio_mem));
	memset(evq, 0, sizeof(evq));
	evq_count = 0;
	last_write_cycle = 0;
	apu_cycle_base = 0;
	fs_counter = 0;
	fs_step = 0;
	master_l = master_r = 0;
	apu_power = 0;
	chans[3].lfsr = 0x7FFF;

	/* Power on, then load the documented post-boot register state. */
	apply_reg(NR52_ADDR, 0x80);
	apu_power = 1;
	audio_mem[NR52_ADDR - AUDIO_ADDR_COMPENSATION] = 0x80;

	for (uint_fast8_t i = 0; i < 22; i++) {	/* 0xFF10 .. 0xFF25 */
		uint16_t a = 0xFF10 + i;
		audio_mem[a - AUDIO_ADDR_COMPENSATION] = regs_init[i];
		apply_reg(a, regs_init[i]);
	}
	audio_mem[NR52_ADDR - AUDIO_ADDR_COMPENSATION] = regs_init[22] & 0x80;

	for (uint_fast8_t i = 0; i < sizeof(wave_init); i++) {
		wave_ram[i] = wave_init[i];
		audio_mem[(WAVE_RAM_ADDR + i) - AUDIO_ADDR_COMPENSATION] = wave_init[i];
	}

	evq_count = 0;
	last_write_cycle = 0;
}

/* ---- Save state (accurate engine) --------------------------------------- *
 * Everything the synthesis needs to resume mid-note. The timed-write queue
 * (evq/evq_count/last_write_cycle/apu_cycle_base) is deliberately excluded: it
 * describes register writes belonging to the frame that was in flight when the
 * state was captured, which cannot be replayed against a different frame, so a
 * load starts it clean instead. */
struct apu_snapshot {
	struct apu_chan chans[4];
	uint8_t  wave_ram[16];
	uint8_t  audio_mem[AUDIO_MEM_SIZE];
	uint8_t  apu_power;
	uint8_t  master_l;
	uint8_t  master_r;
	uint32_t fs_counter;
	uint8_t  fs_step;
};

_Static_assert(sizeof(struct apu_snapshot) <= MINIGB_APU_STATE_BYTES,
	       "APU snapshot outgrew MINIGB_APU_STATE_BYTES; bump it and the "
	       "save-state version together");

void audio_save_state(minigb_apu_state_t *out)
{
	struct apu_snapshot s;

	if (out == NULL)
		return;

	memset(out, 0, sizeof(*out));
	memset(&s, 0, sizeof(s));

	memcpy(s.chans,     chans,     sizeof(s.chans));
	memcpy(s.wave_ram,  wave_ram,  sizeof(s.wave_ram));
	memcpy(s.audio_mem, audio_mem, sizeof(s.audio_mem));
	s.apu_power  = apu_power;
	s.master_l   = master_l;
	s.master_r   = master_r;
	s.fs_counter = fs_counter;
	s.fs_step    = fs_step;

	out->id   = MINIGB_APU_STATE_ID_ACCURATE;
	out->size = (uint32_t)sizeof(s);
	memcpy(out->blob, &s, sizeof(s));
}

bool audio_load_state(const minigb_apu_state_t *in)
{
	struct apu_snapshot s;

	if (in == NULL || in->id != MINIGB_APU_STATE_ID_ACCURATE ||
	    in->size != (uint32_t)sizeof(s))
		return false;

	memcpy(&s, in->blob, sizeof(s));

	memcpy(chans,     s.chans,     sizeof(chans));
	memcpy(wave_ram,  s.wave_ram,  sizeof(wave_ram));
	memcpy(audio_mem, s.audio_mem, sizeof(audio_mem));
	apu_power  = s.apu_power;
	master_l   = s.master_l;
	master_r   = s.master_r;
	fs_counter = s.fs_counter;
	fs_step    = s.fs_step;

	/* Start the write queue clean (see the note above the struct). */
	evq_count        = 0;
	last_write_cycle = 0;
	apu_cycle_base   = 0;

	return true;
}

/* LOCAL: the timed-write queue is game-only. A non-game app hands it to the
 * SRAM heap at dispatch (main.c donate_game_ram_to_heap), after which nothing
 * may call into the APU for the rest of that boot. */
void audio_game_only_region(void **mem, size_t *bytes)
{
	*mem   = evq;
	*bytes = sizeof(evq);
}

#else /* !MINIGB_APU_ACCURATE */
/* ======================================================================== *
 *  Legacy engine (original minigb_apu, per-frame snapshot synthesis)        *
 * ======================================================================== */

#define DMG_CLOCK_FREQ_U	((unsigned)DMG_CLOCK_FREQ)
#define AUDIO_NSAMPLES		(AUDIO_SAMPLES * 2u)

#define AUDIO_MEM_SIZE		(0xFF3F - 0xFF10 + 1)
#define AUDIO_ADDR_COMPENSATION	0xFF10

#define MAX(a, b)		( a > b ? a : b )
#define MIN(a, b)		( a <= b ? a : b )

#define VOL_INIT_MAX		(INT16_MAX/8)
#define VOL_INIT_MIN		(INT16_MIN/8)

/* Handles time keeping for sound generation.
 * FREQ_INC_REF must be equal to, or larger than AUDIO_SAMPLE_RATE in order
 * to avoid a division by zero error.
 * Using a square of 2 simplifies calculations. */
#define FREQ_INC_REF		(AUDIO_SAMPLE_RATE * 16)

#define MAX_CHAN_VOLUME		15

/**
 * Memory holding audio registers between 0xFF10 and 0xFF3F inclusive.
 */
static uint8_t audio_mem[AUDIO_MEM_SIZE];

struct chan_len_ctr {
	uint8_t load;
	unsigned enabled : 1;
	uint32_t counter;
	uint32_t inc;
};

struct chan_vol_env {
	uint8_t step;
	unsigned up : 1;
	uint32_t counter;
	uint32_t inc;
};

struct chan_freq_sweep {
	uint16_t freq;
	uint8_t rate;
	uint8_t shift;
	unsigned up : 1;
	uint32_t counter;
	uint32_t inc;
};

static struct chan {
	unsigned enabled : 1;
	unsigned powered : 1;
	unsigned on_left : 1;
	unsigned on_right : 1;
	unsigned muted : 1;

	uint8_t volume;
	uint8_t volume_init;

	uint16_t freq;
	uint32_t freq_counter;
	uint32_t freq_inc;

	int_fast16_t val;

	struct chan_len_ctr    len;
	struct chan_vol_env    env;
	struct chan_freq_sweep sweep;

	union {
		struct {
			uint8_t duty;
			uint8_t duty_counter;
		} square;
		struct {
			uint16_t lfsr_reg;
			uint8_t  lfsr_wide;
			uint8_t  lfsr_div;
		} noise;
		struct {
			uint8_t sample;
		} wave;
	};
} chans[4];

static int32_t vol_l, vol_r;

static void set_note_freq(struct chan *c, const uint32_t freq)
{
	/* Lowest expected value of freq is 64. */
	c->freq_inc = freq * (uint32_t)(FREQ_INC_REF / AUDIO_SAMPLE_RATE);
}

static void chan_enable(const uint_fast8_t i, const bool enable)
{
	uint8_t val;

	chans[i].enabled = enable;
	val = (audio_mem[0xFF26 - AUDIO_ADDR_COMPENSATION] & 0x80) |
		(chans[3].enabled << 3) | (chans[2].enabled << 2) |
		(chans[1].enabled << 1) | (chans[0].enabled << 0);

	audio_mem[0xFF26 - AUDIO_ADDR_COMPENSATION] = val;
	//audio_mem[0xFF26 - AUDIO_ADDR_COMPENSATION] |= 0x80 | ((uint8_t)enable) << i;
}

static void update_env(struct chan *c)
{
	c->env.counter += c->env.inc;

	while (c->env.counter > FREQ_INC_REF) {
		if (c->env.step) {
			c->volume += c->env.up ? 1 : -1;
			if (c->volume == 0 || c->volume == MAX_CHAN_VOLUME) {
				c->env.inc = 0;
			}
			c->volume = MAX(0, MIN(MAX_CHAN_VOLUME, c->volume));
		}
		c->env.counter -= FREQ_INC_REF;
	}
}

static void update_len(struct chan *c)
{
	if (!c->len.enabled)
		return;

	c->len.counter += c->len.inc;
	if (c->len.counter > FREQ_INC_REF) {
		chan_enable(c - chans, 0);
		c->len.counter = 0;
	}
}

static bool update_freq(struct chan *c, uint32_t *pos)
{
	uint32_t inc = c->freq_inc - *pos;
	c->freq_counter += inc;

	if (c->freq_counter > FREQ_INC_REF) {
		*pos		= c->freq_inc - (c->freq_counter - FREQ_INC_REF);
		c->freq_counter = 0;
		return true;
	} else {
		*pos = c->freq_inc;
		return false;
	}
}

static void update_sweep(struct chan *c)
{
	c->sweep.counter += c->sweep.inc;

	while (c->sweep.counter > FREQ_INC_REF) {
		if (c->sweep.shift) {
			uint16_t inc = (c->sweep.freq >> c->sweep.shift);
			if (!c->sweep.up)
				inc *= -1;

			c->freq += inc;
			if (c->freq > 2047) {
				c->enabled = 0;
			} else {
				set_note_freq(c,
					DMG_CLOCK_FREQ_U / ((2048 - c->freq)<< 5));
				c->freq_inc *= 8;
			}
		} else if (c->sweep.rate) {
			c->enabled = 0;
		}
		c->sweep.counter -= FREQ_INC_REF;
	}
}

static void update_square(int16_t* samples, const bool ch2)
{
	uint32_t freq;
	struct chan* c = chans + ch2;

	if (!c->powered || !c->enabled)
		return;

	freq = DMG_CLOCK_FREQ_U / ((2048 - c->freq) << 5);
	set_note_freq(c, freq);
	c->freq_inc *= 8;

	for (uint_fast16_t i = 0; i < AUDIO_NSAMPLES; i += 2) {
		update_len(c);

		if (!c->enabled)
			continue;

		update_env(c);
		if (!ch2)
			update_sweep(c);

		uint32_t pos = 0;
		uint32_t prev_pos = 0;
		int32_t sample = 0;

		while (update_freq(c, &pos)) {
			c->square.duty_counter = (c->square.duty_counter + 1) & 7;
			sample += ((pos - prev_pos) / c->freq_inc) * c->val;
			c->val = (c->square.duty & (1 << c->square.duty_counter)) ?
				VOL_INIT_MAX / MAX_CHAN_VOLUME :
				VOL_INIT_MIN / MAX_CHAN_VOLUME;
			prev_pos = pos;
		}

		if (c->muted)
			continue;

		sample += c->val;
		sample *= c->volume;
		sample /= 4;

		samples[i + 0] += sample * c->on_left * vol_l;
		samples[i + 1] += sample * c->on_right * vol_r;
	}
}

static uint8_t wave_sample(const unsigned int pos, const unsigned int volume)
{
	uint8_t sample;

	sample =  audio_mem[(0xFF30 + pos / 2) - AUDIO_ADDR_COMPENSATION];
	if (pos & 1) {
		sample &= 0xF;
	} else {
		sample >>= 4;
	}
	return volume ? (sample >> (volume - 1)) : 0;
}

static void update_wave(int16_t *samples)
{
	uint32_t freq;
	struct chan *c = chans + 2;

	if (!c->powered || !c->enabled)
		return;

	freq = (DMG_CLOCK_FREQ_U / 64) / (2048 - c->freq);
	set_note_freq(c, freq);

	c->freq_inc *= 32;

	for (uint_fast16_t i = 0; i < AUDIO_NSAMPLES; i += 2) {
		update_len(c);

		if (!c->enabled)
			continue;

		uint32_t pos      = 0;
		uint32_t prev_pos = 0;
		int32_t sample   = 0;

		c->wave.sample = wave_sample(c->val, c->volume);

		while (update_freq(c, &pos)) {
			c->val = (c->val + 1) & 31;
			sample += ((pos - prev_pos) / c->freq_inc) *
				((int)c->wave.sample - 8) * (INT16_MAX/64);
			c->wave.sample = wave_sample(c->val, c->volume);
			prev_pos  = pos;
		}

		sample += ((int)c->wave.sample - 8) * (int)(INT16_MAX/64);

		if (c->volume == 0)
			continue;

		{
			/* First element is unused. */
			int16_t div[] = { INT16_MAX, 1, 2, 4 };
			sample = sample / (div[c->volume]);
		}

		if (c->muted)
			continue;

		sample /= 4;

		samples[i + 0] += sample * c->on_left * vol_l;
		samples[i + 1] += sample * c->on_right * vol_r;
	}
}

static void update_noise(int16_t *samples)
{
	struct chan *c = chans + 3;

	if (!c->powered)
		return;

	{
		const uint32_t lfsr_div_lut[] = {
			8, 16, 32, 48, 64, 80, 96, 112
		};
		uint32_t freq;

		freq = DMG_CLOCK_FREQ_U / (lfsr_div_lut[c->noise.lfsr_div] << c->freq);
		set_note_freq(c, freq);
	}

	if (c->freq >= 14)
		c->enabled = 0;

	for (uint_fast16_t i = 0; i < AUDIO_NSAMPLES; i += 2) {
		update_len(c);

		if (!c->enabled)
			continue;

		update_env(c);

		uint32_t pos      = 0;
		uint32_t prev_pos = 0;
		int32_t sample    = 0;

		while (update_freq(c, &pos)) {
			c->noise.lfsr_reg = (c->noise.lfsr_reg << 1) |
				(c->val >= VOL_INIT_MAX/MAX_CHAN_VOLUME);

			if (c->noise.lfsr_wide) {
				c->val = !(((c->noise.lfsr_reg >> 14) & 1) ^
						((c->noise.lfsr_reg >> 13) & 1)) ?
					VOL_INIT_MAX / MAX_CHAN_VOLUME :
					VOL_INIT_MIN / MAX_CHAN_VOLUME;
			} else {
				c->val = !(((c->noise.lfsr_reg >> 6) & 1) ^
						((c->noise.lfsr_reg >> 5) & 1)) ?
					VOL_INIT_MAX / MAX_CHAN_VOLUME :
					VOL_INIT_MIN / MAX_CHAN_VOLUME;
			}

			sample += ((pos - prev_pos) / c->freq_inc) * c->val;
			prev_pos = pos;
		}

		if (c->muted)
			continue;

		sample += c->val;
		sample *= c->volume;
		sample /= 4;

		samples[i + 0] += sample * c->on_left * vol_l;
		samples[i + 1] += sample * c->on_right * vol_r;
	}
}

/**
 * SDL2 style audio callback function.
 */
void audio_callback(void *userdata, int16_t *stream, size_t len)
{
	/* Appease unused variable warning. */
	(void)userdata;

	memset(stream, 0, len);

	update_square(stream, 0);
	update_square(stream, 1);
	update_wave(stream);
	update_noise(stream);
}

static void chan_trigger(uint_fast8_t i)
{
	struct chan *c = chans + i;

	chan_enable(i, 1);
	c->volume = c->volume_init;

	// volume envelope
	{
		uint8_t val =
			audio_mem[(0xFF12 + (i * 5)) - AUDIO_ADDR_COMPENSATION];

		c->env.step = val & 0x07;
		c->env.up   = val & 0x08 ? 1 : 0;
		c->env.inc  = c->env.step ?
			(FREQ_INC_REF * 64ul) / ((uint32_t)c->env.step * AUDIO_SAMPLE_RATE) :
			(8ul * FREQ_INC_REF) / AUDIO_SAMPLE_RATE ;
		c->env.counter = 0;
	}

	// freq sweep
	if (i == 0) {
		uint8_t val = audio_mem[0xFF10 - AUDIO_ADDR_COMPENSATION];

		c->sweep.freq  = c->freq;
		c->sweep.rate  = (val >> 4) & 0x07;
		c->sweep.up    = !(val & 0x08);
		c->sweep.shift = (val & 0x07);
		c->sweep.inc   = c->sweep.rate ?
			((128 * FREQ_INC_REF) / (c->sweep.rate * AUDIO_SAMPLE_RATE)) : 0;
		c->sweep.counter = FREQ_INC_REF;
	}

	int len_max = 64;

	if (i == 2) { // wave
		len_max = 256;
		c->val = 0;
	} else if (i == 3) { // noise
		c->noise.lfsr_reg = 0xFFFF;
		c->val = VOL_INIT_MIN / MAX_CHAN_VOLUME;
	}

	c->len.inc = (256 * FREQ_INC_REF) / (AUDIO_SAMPLE_RATE * (len_max - c->len.load));
	c->len.counter = 0;
}

/**
 * Read audio register.
 * \param addr	Address of audio register. Must be 0xFF10 <= addr <= 0xFF3F.
 *				This is not checked in this function.
 * \return	Byte at address.
 */
uint8_t audio_read(const uint16_t addr)
{
	static const uint8_t ortab[] = {
		0x80, 0x3f, 0x00, 0xff, 0xbf,
		0xff, 0x3f, 0x00, 0xff, 0xbf,
		0x7f, 0xff, 0x9f, 0xff, 0xbf,
		0xff, 0xff, 0x00, 0x00, 0xbf,
		0x00, 0x00, 0x70,
		0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
		0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
	};

	return audio_mem[addr - AUDIO_ADDR_COMPENSATION] |
		ortab[addr - AUDIO_ADDR_COMPENSATION];
}

/**
 * Write audio register.
 * \param addr	Address of audio register. Must be 0xFF10 <= addr <= 0xFF3F.
 *				This is not checked in this function.
 * \param val	Byte to write at address.
 */
void audio_write(const uint16_t addr, const uint8_t val, uint32_t cycle)
{
	(void)cycle;
	/* Find sound channel corresponding to register address. */
	uint_fast8_t i;

	if(addr == 0xFF26)
	{
		audio_mem[addr - AUDIO_ADDR_COMPENSATION] = val & 0x80;
		/* On APU power off, clear all registers apart from wave
		 * RAM. */
		if((val & 0x80) == 0)
		{
			memset(audio_mem, 0x00, 0xFF26 - AUDIO_ADDR_COMPENSATION);
			chans[0].enabled = false;
			chans[1].enabled = false;
			chans[2].enabled = false;
			chans[3].enabled = false;
		}

		return;
	}

	/* Ignore register writes if APU powered off. */
	if(audio_mem[0xFF26 - AUDIO_ADDR_COMPENSATION] == 0x00)
		return;

	audio_mem[addr - AUDIO_ADDR_COMPENSATION] = val;
	i = (addr - AUDIO_ADDR_COMPENSATION) / 5;

	switch (addr) {
	case 0xFF12:
	case 0xFF17:
	case 0xFF21: {
		chans[i].volume_init = val >> 4;
		chans[i].powered     = (val >> 3) != 0;

		// "zombie mode" stuff, needed for Prehistorik Man and probably
		// others
		if (chans[i].powered && chans[i].enabled) {
			if ((chans[i].env.step == 0 && chans[i].env.inc != 0)) {
				if (val & 0x08) {
					chans[i].volume++;
				} else {
					chans[i].volume += 2;
				}
			} else {
				chans[i].volume = 16 - chans[i].volume;
			}

			chans[i].volume &= 0x0F;
			chans[i].env.step = val & 0x07;
		}
	} break;

	case 0xFF1C:
		chans[i].volume = chans[i].volume_init = (val >> 5) & 0x03;
		break;

	case 0xFF11:
	case 0xFF16:
	case 0xFF20: {
		const uint8_t duty_lookup[] = { 0x10, 0x30, 0x3C, 0xCF };
		chans[i].len.load = val & 0x3f;
		chans[i].square.duty = duty_lookup[val >> 6];
		break;
	}

	case 0xFF1B:
		chans[i].len.load = val;
		break;

	case 0xFF13:
	case 0xFF18:
	case 0xFF1D:
		chans[i].freq &= 0xFF00;
		chans[i].freq |= val;
		break;

	case 0xFF1A:
		chans[i].powered = (val & 0x80) != 0;
		chan_enable(i, val & 0x80);
		break;

	case 0xFF14:
	case 0xFF19:
	case 0xFF1E:
		chans[i].freq &= 0x00FF;
		chans[i].freq |= ((val & 0x07) << 8);
		/* Intentional fall-through. */
	case 0xFF23:
		chans[i].len.enabled = val & 0x40 ? 1 : 0;
		if (val & 0x80)
			chan_trigger(i);

		break;

	case 0xFF22:
		chans[3].freq = val >> 4;
		chans[3].noise.lfsr_wide = !(val & 0x08);
		chans[3].noise.lfsr_div = val & 0x07;
		break;

	case 0xFF24:
	{
		vol_l = ((val >> 4) & 0x07);
		vol_r = (val & 0x07);
		break;
	}

	case 0xFF25:
		for (uint_fast8_t j = 0; j < 4; j++) {
			chans[j].on_left  = (val >> (4 + j)) & 1;
			chans[j].on_right = (val >> j) & 1;
		}
		break;
	}
}

void audio_init(void)
{
	/* Initialise channels and samples. */
	memset(chans, 0, sizeof(chans));
	chans[0].val = chans[1].val = -1;

	/* Initialise IO registers. */
	{
		const uint8_t regs_init[] = { 0x80, 0xBF, 0xF3, 0xFF, 0x3F,
					      0xFF, 0x3F, 0x00, 0xFF, 0x3F,
					      0x7F, 0xFF, 0x9F, 0xFF, 0x3F,
					      0xFF, 0xFF, 0x00, 0x00, 0x3F,
					      0x77, 0xF3, 0xF1 };

		for(uint_fast8_t i = 0; i < sizeof(regs_init); ++i)
			audio_write(0xFF10 + i, regs_init[i], 0);
	}

	/* Initialise Wave Pattern RAM. */
	{
		const uint8_t wave_init[] = { 0xac, 0xdd, 0xda, 0x48,
					      0x36, 0x02, 0xcf, 0x16,
					      0x2c, 0x04, 0xe5, 0x2c,
					      0xac, 0xdd, 0xda, 0x48 };

		for(uint_fast8_t i = 0; i < sizeof(wave_init); ++i)
			audio_write(0xFF30 + i, wave_init[i], 0);
	}
}

/* ---- Save state (legacy engine) ----------------------------------------- *
 * The legacy engine keeps its whole synthesis state in chans[] (which embeds
 * the length/envelope/sweep counters and the wave sample), audio_mem[] and the
 * master volumes, so the snapshot is just those three. Tagged with a different
 * id than the accurate engine's: the two layouts share no fields, and loading
 * one into the other would drive the channel timers with garbage. */
struct apu_snapshot {
	struct chan chans[4];
	uint8_t     audio_mem[AUDIO_MEM_SIZE];
	int32_t     vol_l;
	int32_t     vol_r;
};

_Static_assert(sizeof(struct apu_snapshot) <= MINIGB_APU_STATE_BYTES,
	       "APU snapshot outgrew MINIGB_APU_STATE_BYTES; bump it and the "
	       "save-state version together");

void audio_save_state(minigb_apu_state_t *out)
{
	struct apu_snapshot s;

	if (out == NULL)
		return;

	memset(out, 0, sizeof(*out));
	memset(&s, 0, sizeof(s));

	memcpy(s.chans,     chans,     sizeof(s.chans));
	memcpy(s.audio_mem, audio_mem, sizeof(s.audio_mem));
	s.vol_l = vol_l;
	s.vol_r = vol_r;

	out->id   = MINIGB_APU_STATE_ID_LEGACY;
	out->size = (uint32_t)sizeof(s);
	memcpy(out->blob, &s, sizeof(s));
}

bool audio_load_state(const minigb_apu_state_t *in)
{
	struct apu_snapshot s;

	if (in == NULL || in->id != MINIGB_APU_STATE_ID_LEGACY ||
	    in->size != (uint32_t)sizeof(s))
		return false;

	memcpy(&s, in->blob, sizeof(s));

	memcpy(chans,     s.chans,     sizeof(chans));
	memcpy(audio_mem, s.audio_mem, sizeof(audio_mem));
	vol_l = s.vol_l;
	vol_r = s.vol_r;

	return true;
}

/* The legacy engine has no write queue to give away. */
void audio_game_only_region(void **mem, size_t *bytes)
{
	*mem   = NULL;
	*bytes = 0;
}

#endif /* MINIGB_APU_ACCURATE */

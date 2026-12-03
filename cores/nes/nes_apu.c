/*
 * nes_apu.c -- the NES 2A03 sound: 2 pulse, triangle, noise, DMC, frame
 * counter. RP2350-GBC, GPLv3 (ours; agnes has no APU).
 *
 * Written from the documented hardware behaviour (NESdev wiki: APU, APU Pulse,
 * Triangle, Noise, DMC, Frame Counter, Length Counter, Envelope, Sweep, Mixer).
 *
 * Timing is in PPU dots (3 per CPU cycle), the CPU's clock (nes.cyc3). Every
 * register write first renders up to the write's cycle (nes_apu_sync), so a
 * mid-frame change lands where the game made it. Each output sample is the
 * exact BOX AVERAGE of every channel over the dots it covers (no aliasing from
 * point sampling), mixed with the hardware's non-linear mixer formulas, then a
 * one-pole DC blocker. synth off (battery save): channels are not stepped and
 * the output is silence, but the frame counter, length counters, DMC fetches
 * and IRQs keep running -- games read $4015 and wait on those.
 */
#include "nes_internal.h"
#include "nes_apu.h"
#include <limits.h>

static const uint8_t NES_RODATA(len_table)[32] = {
	10, 254, 20, 2, 40, 4, 80, 6, 160, 8, 60, 10, 14, 12, 26, 14,
	12, 16, 24, 18, 48, 20, 96, 22, 192, 24, 72, 26, 16, 28, 32, 30 };
static const uint8_t NES_RODATA(duty_table)[4] = { 0x02, 0x06, 0x1E, 0xF9 };   /* bit s = output at step s */
static const uint8_t NES_RODATA(tri_table)[32] = {
	15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0,
	0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 };
static const uint16_t NES_RODATA(noise_table)[16] = {
	4, 8, 16, 32, 64, 96, 128, 160, 202, 254, 380, 508, 762, 1016, 2034, 4068 };
static const uint16_t NES_RODATA(dmc_table)[16] = {
	428, 380, 340, 320, 286, 254, 226, 214, 190, 160, 142, 128, 106, 84, 72, 54 };

typedef struct {
	uint8_t  duty, step, halt, constant, vol;
	uint8_t  env_start, env_div, env_decay;
	uint8_t  sw_en, sw_period, sw_neg, sw_shift, sw_div, sw_reload;
	uint8_t  len;
	uint16_t period;     /* 11-bit timer reload */
	int32_t  timer;      /* dots to the next sequencer step */
} pulse_t;

typedef struct {
	pulse_t  p[2];
	struct {
		uint8_t  step, len, ctrl, lin, lin_reload, lin_flag;
		uint16_t period;
		int32_t  timer;
	} tri;
	struct {
		uint8_t  mode, halt, constant, vol, env_start, env_div, env_decay, len;
		uint16_t lfsr, period;
		int32_t  timer;
	} noise;
	struct {
		uint8_t  irq_en, loop, rate, out;
		uint8_t  buf, buf_full, shift, bits, silence;
		uint16_t addr_start, addr, len_start, left;
		int32_t  timer;
	} dmc;
	uint8_t  enabled;        /* $4015 channel enables */
	uint8_t  fc_mode5, fc_inhibit, fc_step;
	int32_t  fc_next;        /* dot of the next frame-counter event */
	int32_t  now;            /* dot the APU has been rendered to */
	/* Output */
	uint32_t acc[5];         /* box-filter accumulators (channel level x dots) */
	int32_t  acc_dots;
	int32_t  next_sample;    /* dot where the current sample ends */
	uint16_t n_samples, sample_ix, spf;
	int32_t  frame_dots;
	float    dc_x, dc_y;
	uint8_t  synth;
} apu_t;

static apu_t apu NES_BSS(nes_apu);
static int16_t *out_buf NES_BSS(nes_apu_out);

/* Frame-counter events in dots (CPU cycles x 3) after the counter's reset.
   4-step: quarter, quarter+half, quarter, then the IRQ flag on three cycles
   in a row (29828 / 29829 / 29830) with quarter+half on the middle one; the
   last is also cycle 0 of the next sequence. 5-step: no IRQ. */
static const int32_t NES_RODATA(fc4)[6] = { 7457 * 3, 14913 * 3, 22371 * 3, 29828 * 3, 29829 * 3, 29830 * 3 };
static const int32_t NES_RODATA(fc5)[5] = { 7457 * 3, 14913 * 3, 22371 * 3, 29829 * 3, 37281 * 3 };
#define FC4_LEN (29830 * 3)
#define POWER_FC_LEAD 7   /* CPU cycles the power-on sequence started before cycle 0 */
#define FC5_LEN (37282 * 3)

/* ---- Units -------------------------------------------------------------- */
static void NES_HOT(env_clock)(uint8_t *start, uint8_t *div, uint8_t *decay, uint8_t vol, uint8_t loop)
{
	if (*start) { *start = 0; *decay = 15; *div = vol; return; }
	if (*div) { (*div)--; return; }
	*div = vol;
	if (*decay) (*decay)--;
	else if (loop) *decay = 15;
}

static uint16_t NES_HOT(sweep_target)(const pulse_t *p, int ch)
{
	const uint16_t c = p->period >> p->sw_shift;
	if (p->sw_neg) return (uint16_t)(p->period - c - (ch == 0 ? 1 : 0));   /* pulse 1: ones' complement */
	return (uint16_t)(p->period + c);
}

static bool NES_HOT(pulse_muted)(const pulse_t *p, int ch)
{
	return p->period < 8 || (!p->sw_neg && sweep_target(p, ch) > 0x7FF);
}

static void NES_HOT(quarter_frame)(void)
{
	for (int i = 0; i < 2; i++) {
		pulse_t *p = &apu.p[i];
		env_clock(&p->env_start, &p->env_div, &p->env_decay, p->vol, p->halt);
	}
	env_clock(&apu.noise.env_start, &apu.noise.env_div, &apu.noise.env_decay,
	          apu.noise.vol, apu.noise.halt);
	if (apu.tri.lin_flag) apu.tri.lin = apu.tri.lin_reload;
	else if (apu.tri.lin) apu.tri.lin--;
	if (!apu.tri.ctrl) apu.tri.lin_flag = 0;
}

static void NES_HOT(half_frame)(void)
{
	for (int i = 0; i < 2; i++) {
		pulse_t *p = &apu.p[i];
		if (!p->halt && p->len) p->len--;
		if (p->sw_div == 0 && p->sw_en && p->sw_shift && !pulse_muted(p, i))
			p->period = sweep_target(p, i);
		if (p->sw_div == 0 || p->sw_reload) { p->sw_div = p->sw_period; p->sw_reload = 0; }
		else p->sw_div--;
	}
	if (!apu.tri.ctrl && apu.tri.len) apu.tri.len--;
	if (!apu.noise.halt && apu.noise.len) apu.noise.len--;
}

static void NES_HOT(frame_counter_event)(void)
{
	const int s = apu.fc_step;
	if (!apu.fc_mode5) {
		if (s < 3 || s == 4) quarter_frame();
		if (s == 1 || s == 4) half_frame();
		if (s >= 3 && !apu.fc_inhibit) nes.irq |= NES_IRQ_FRAME;
		apu.fc_step = (uint8_t)(s >= 5 ? 0 : s + 1);
		/* Step 5 is cycle 0 of the next sequence: step 0 comes fc4[0] later. */
		apu.fc_next = (s >= 5) ? apu.fc_next + fc4[0] : apu.fc_next + (fc4[s + 1] - fc4[s]);
	} else {
		if (s != 3) quarter_frame();
		if (s == 1 || s == 4) half_frame();
		apu.fc_step = (uint8_t)(s == 4 ? 0 : s + 1);
		apu.fc_next = (s == 4) ? apu.fc_next + (FC5_LEN - fc5[4] + fc5[0]) : apu.fc_next + (fc5[s + 1] - fc5[s]);
	}
}

/* DMC: refill the sample buffer from CPU memory when it is empty. */
static void NES_HOT(dmc_fetch)(void)
{
	if (apu.dmc.buf_full || apu.dmc.left == 0) return;
	apu.dmc.buf = nes_read(apu.dmc.addr);
	apu.dmc.buf_full = 1;
	apu.dmc.addr = (apu.dmc.addr == 0xFFFF) ? 0x8000 : (uint16_t)(apu.dmc.addr + 1);
	if (--apu.dmc.left == 0) {
		if (apu.dmc.loop) { apu.dmc.addr = apu.dmc.addr_start; apu.dmc.left = apu.dmc.len_start; }
		else if (apu.dmc.irq_en) nes.irq |= NES_IRQ_DMC;
	}
}

static void NES_HOT(dmc_step)(void)
{
	if (!apu.dmc.silence) {
		if (apu.dmc.shift & 1) { if (apu.dmc.out <= 125) apu.dmc.out += 2; }
		else if (apu.dmc.out >= 2) apu.dmc.out -= 2;
	}
	apu.dmc.shift >>= 1;
	if (--apu.dmc.bits == 0) {
		apu.dmc.bits = 8;
		if (apu.dmc.buf_full) {
			apu.dmc.shift = apu.dmc.buf;
			apu.dmc.buf_full = 0;
			apu.dmc.silence = 0;
			dmc_fetch();
		} else {
			apu.dmc.silence = 1;
		}
	}
}

/* ---- Rendering ---------------------------------------------------------- */
static inline uint8_t pulse_level(const pulse_t *p, int ch)
{
	if (!p->len || pulse_muted(p, ch) || !((duty_table[p->duty] >> p->step) & 1)) return 0;
	return p->constant ? p->vol : p->env_decay;
}

static inline uint8_t noise_level(void)
{
	if (!apu.noise.len || (apu.noise.lfsr & 1)) return 0;
	return apu.noise.constant ? apu.noise.vol : apu.noise.env_decay;
}

/* Advance every channel by d dots (no frame-counter event or sample boundary
   inside), adding each channel's level x time to the box accumulators. */
static void NES_HOT(render_span)(int32_t d)
{
	if (apu.synth) {
		for (int i = 0; i < 2; i++) {
			pulse_t *p = &apu.p[i];
			const int32_t per = 6 * (p->period + 1);   /* 2 CPU cycles per timer clock */
			int32_t left = d;
			while (left >= p->timer) {
				apu.acc[i] += (uint32_t)pulse_level(p, i) * (uint32_t)p->timer;
				left -= p->timer;
				p->step = (uint8_t)((p->step + 1) & 7);
				p->timer = per;
			}
			apu.acc[i] += (uint32_t)pulse_level(p, i) * (uint32_t)left;
			p->timer -= left;
		}
		{   /* Triangle: steps only while both counters run; ultrasonic periods hold. */
			const bool run = apu.tri.len && apu.tri.lin && apu.tri.period >= 2;
			const int32_t per = 3 * (apu.tri.period + 1);
			int32_t left = d;
			if (run) {
				while (left >= apu.tri.timer) {
					apu.acc[2] += (uint32_t)tri_table[apu.tri.step] * (uint32_t)apu.tri.timer;
					left -= apu.tri.timer;
					apu.tri.step = (uint8_t)((apu.tri.step + 1) & 31);
					apu.tri.timer = per;
				}
				apu.tri.timer -= left;
			}
			apu.acc[2] += (uint32_t)tri_table[apu.tri.step] * (uint32_t)left;
		}
		{   /* Noise */
			const int32_t per = 3 * apu.noise.period;
			int32_t left = d;
			while (left >= apu.noise.timer) {
				apu.acc[3] += (uint32_t)noise_level() * (uint32_t)apu.noise.timer;
				left -= apu.noise.timer;
				const unsigned fb = (apu.noise.lfsr ^ (apu.noise.lfsr >> (apu.noise.mode ? 6 : 1))) & 1;
				apu.noise.lfsr = (uint16_t)((apu.noise.lfsr >> 1) | (fb << 14));
				apu.noise.timer = per;
			}
			apu.acc[3] += (uint32_t)noise_level() * (uint32_t)left;
			apu.noise.timer -= left;
		}
	}
	{   /* DMC: always stepped (memory reads, IRQ) */
		const int32_t per = 3 * dmc_table[apu.dmc.rate];
		int32_t left = d;
		while (left >= apu.dmc.timer) {
			apu.acc[4] += (uint32_t)apu.dmc.out * (uint32_t)apu.dmc.timer;
			left -= apu.dmc.timer;
			dmc_step();
			apu.dmc.timer = per;
		}
		apu.acc[4] += (uint32_t)apu.dmc.out * (uint32_t)left;
		apu.dmc.timer -= left;
	}
	apu.acc_dots += d;
}

static void NES_HOT(emit_sample)(void)
{
	int16_t s = 0;
	if (apu.synth && apu.acc_dots > 0) {
		const float n = (float)apu.acc_dots;
		const float p = (float)(apu.acc[0] + apu.acc[1]) / n;
		const float t = (float)apu.acc[2] / n, no = (float)apu.acc[3] / n, d = (float)apu.acc[4] / n;
		const float pulse = p > 0.0f ? 95.88f / (8128.0f / p + 100.0f) : 0.0f;
		const float tnd_in = t / 8227.0f + no / 12241.0f + d / 22638.0f;
		const float tnd = tnd_in > 0.0f ? 159.79f / (1.0f / tnd_in + 100.0f) : 0.0f;
		const float x = pulse + tnd;
		/* DC blocker (~35 Hz at 44.1 kHz): the mixer output never goes negative. */
		const float y = x - apu.dc_x + 0.995f * apu.dc_y;
		apu.dc_x = x;
		apu.dc_y = y;
		float v = y * 42000.0f;
		if (v > 32767.0f) v = 32767.0f;
		if (v < -32768.0f) v = -32768.0f;
		s = (int16_t)v;
	}
	if (out_buf && apu.sample_ix < apu.n_samples) out_buf[apu.sample_ix] = s;
	apu.sample_ix++;
	memset(apu.acc, 0, sizeof(apu.acc));
	apu.acc_dots = 0;
	/* <= 801 x 89342 < 2^31: 32-bit (hardware) division, no libgcc call. */
	apu.next_sample = (int32_t)(((uint32_t)(apu.sample_ix + 1) * (uint32_t)apu.frame_dots) / apu.n_samples);
}

void NES_HOT(nes_apu_sync)(int32_t until)
{
	while (apu.now < until) {
		int32_t next = until;
		if (apu.fc_next < next) next = apu.fc_next;
		if (apu.next_sample < next) next = apu.next_sample;
		if (next > apu.now) render_span(next - apu.now);
		apu.now = next;
		if (apu.now == apu.fc_next) frame_counter_event();
		if (apu.now == apu.next_sample && apu.sample_ix < apu.n_samples) emit_sample();
	}
}

/* ---- Frame boundaries --------------------------------------------------- */
void NES_HOT(nes_apu_begin_frame)(int16_t *buf, unsigned n, int32_t frame_dots)
{
	out_buf = buf;
	apu.n_samples = (uint16_t)n;
	apu.sample_ix = 0;
	apu.frame_dots = frame_dots;
	apu.next_sample = (int32_t)(frame_dots / (int32_t)n);
}

void NES_HOT(nes_apu_end_frame)(int32_t len)
{
	nes_apu_sync(len);
	while (apu.sample_ix < apu.n_samples) emit_sample();   /* rounding: never short */
	apu.now -= len;
	apu.fc_next -= len;
}

/* The next dot the frame counter or the DMC raises its IRQ (INT32_MAX: none
   coming, or already raised), so the frame loop can stop the CPU there. */
int32_t NES_HOT(nes_apu_irq_dot)(void)
{
	int32_t best = INT32_MAX;
	if (!apu.fc_mode5 && !apu.fc_inhibit && !(nes.irq & NES_IRQ_FRAME)) {
		int32_t t = apu.fc_next;
		for (int s = apu.fc_step; s < 3 && s < 5; s++) t += fc4[s + 1] - fc4[s];
		best = t;
	}
	if (apu.dmc.irq_en && !apu.dmc.loop && apu.dmc.left && !(nes.irq & NES_IRQ_DMC)) {
		/* Fetches happen as the sample buffer empties: when the bits left in the
		   shift register run out, then every 8 output steps. The IRQ comes with
		   the fetch of the last byte. */
		const int32_t per = 3 * dmc_table[apu.dmc.rate];
		int32_t t = apu.dmc.buf_full ? apu.now + apu.dmc.timer + (apu.dmc.bits - 1) * per : apu.now;
		t += (int32_t)(apu.dmc.left - 1) * 8 * per;
		if (t < best) best = t;
	}
	return best;
}

void NES_HOT(nes_apu_set_synth)(bool on) { apu.synth = on; }
bool nes_apu_get_synth(void) { return apu.synth; }

/* ---- Registers ---------------------------------------------------------- */
uint8_t NES_HOT(nes_apu_read_status)(void)
{
	nes_apu_sync(nes.cyc3);
	uint8_t r = 0;
	if (apu.p[0].len) r |= 0x01;
	if (apu.p[1].len) r |= 0x02;
	if (apu.tri.len) r |= 0x04;
	if (apu.noise.len) r |= 0x08;
	if (apu.dmc.left) r |= 0x10;
	if (nes.irq & NES_IRQ_FRAME) r |= 0x40;
	if (nes.irq & NES_IRQ_DMC) r |= 0x80;
	nes.irq &= (uint8_t)~NES_IRQ_FRAME;   /* reading acknowledges the frame IRQ */
	return r;
}

void NES_HOT(nes_apu_write)(uint16_t addr, uint8_t v)
{
	nes_apu_sync(nes.cyc3);
	if (addr < 0x4008) {
		pulse_t *p = &apu.p[(addr >> 2) & 1];
		switch (addr & 3) {
		case 0: p->duty = v >> 6; p->halt = (v >> 5) & 1; p->constant = (v >> 4) & 1; p->vol = v & 15; break;
		case 1: p->sw_en = v >> 7; p->sw_period = (v >> 4) & 7; p->sw_neg = (v >> 3) & 1;
		        p->sw_shift = v & 7; p->sw_reload = 1; break;
		case 2: p->period = (uint16_t)((p->period & 0x700) | v); break;
		default:
			p->period = (uint16_t)((p->period & 0xFF) | ((v & 7) << 8));
			if (apu.enabled & (1 << ((addr >> 2) & 1))) p->len = len_table[v >> 3];
			p->step = 0;
			p->env_start = 1;
			break;
		}
		return;
	}
	switch (addr) {
	case 0x4008: apu.tri.ctrl = v >> 7; apu.tri.lin_reload = v & 0x7F; break;
	case 0x400A: apu.tri.period = (uint16_t)((apu.tri.period & 0x700) | v); break;
	case 0x400B:
		apu.tri.period = (uint16_t)((apu.tri.period & 0xFF) | ((v & 7) << 8));
		if (apu.enabled & 4) apu.tri.len = len_table[v >> 3];
		apu.tri.lin_flag = 1;
		break;
	case 0x400C: apu.noise.halt = (v >> 5) & 1; apu.noise.constant = (v >> 4) & 1; apu.noise.vol = v & 15; break;
	case 0x400E: apu.noise.mode = v >> 7; apu.noise.period = noise_table[v & 15]; break;
	case 0x400F:
		if (apu.enabled & 8) apu.noise.len = len_table[v >> 3];
		apu.noise.env_start = 1;
		break;
	case 0x4010:
		apu.dmc.irq_en = v >> 7; apu.dmc.loop = (v >> 6) & 1; apu.dmc.rate = v & 15;
		if (!apu.dmc.irq_en) nes.irq &= (uint8_t)~NES_IRQ_DMC;
		break;
	case 0x4011: apu.dmc.out = v & 0x7F; break;
	case 0x4012: apu.dmc.addr_start = (uint16_t)(0xC000 + v * 64); break;
	case 0x4013: apu.dmc.len_start = (uint16_t)(v * 16 + 1); break;
	case 0x4015:
		nes.irq &= (uint8_t)~NES_IRQ_DMC;   /* first: a 1-byte start below raises it again */
		apu.enabled = v & 0x1F;
		if (!(v & 1)) apu.p[0].len = 0;
		if (!(v & 2)) apu.p[1].len = 0;
		if (!(v & 4)) apu.tri.len = 0;
		if (!(v & 8)) apu.noise.len = 0;
		if (!(v & 0x10)) apu.dmc.left = 0;
		else if (!apu.dmc.left) {
			apu.dmc.addr = apu.dmc.addr_start;
			apu.dmc.left = apu.dmc.len_start;
			dmc_fetch();
		}
		break;
	case 0x4017: {
		apu.fc_mode5 = v >> 7;
		apu.fc_inhibit = (v >> 6) & 1;
		if (apu.fc_inhibit) nes.irq &= (uint8_t)~NES_IRQ_FRAME;
		/* The sequence restarts 3 CPU cycles after the write on an even
		   cycle, 4 on an odd one (it waits for an APU cycle boundary). */
		const int32_t delay = 3 * (3 + (int32_t)nes_cpu_odd(apu.now));
		apu.fc_step = 0;
		apu.fc_next = apu.now + delay + (apu.fc_mode5 ? fc5[0] : fc4[0]);
		if (apu.fc_mode5) { quarter_frame(); half_frame(); }
		break;
	}
	default:
		break;
	}
}

void nes_apu_reset(void)
{
	const uint8_t synth = apu.synth;
	memset(&apu, 0, sizeof(apu));
	apu.synth = synth;
	apu.noise.lfsr = 1;
	apu.noise.period = noise_table[0];
	apu.dmc.rate = 0;
	apu.dmc.bits = 8;
	apu.dmc.silence = 1;
	for (int i = 0; i < 2; i++) apu.p[i].timer = 6;
	apu.tri.timer = 3;
	apu.noise.timer = 3 * noise_table[0];
	apu.dmc.timer = 3 * dmc_table[0];
	/* At power it is as if $00 were written to $4017 9-12 cycles before the
	   first instruction (apu_reset/4017_timing): 3-4 of write delay, so the
	   sequence started ~7 cycles before cycle 0. */
	apu.fc_next = fc4[0] - 3 * POWER_FC_LEAD;
	apu.n_samples = 1;
	apu.frame_dots = NES_FRAME_DOTS;
	apu.next_sample = NES_FRAME_DOTS;
}

void nes_apu_soft_reset(void)
{
	/* RESET: the last value is written again, as long before the first
	   instruction as at power. */
	nes_apu_write(0x4017, (uint8_t)((apu.fc_mode5 << 7) | (apu.fc_inhibit << 6)));
	apu.fc_next = apu.now + (apu.fc_mode5 ? fc5[0] : fc4[0]) - 3 * POWER_FC_LEAD;
}

void *nes_apu_state(size_t *size)
{
	*size = sizeof(apu);
	return &apu;
}

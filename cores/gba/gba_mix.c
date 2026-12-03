/* The game's music mixer, without the mixing (gba.h, mix_pc).
 *
 * Emerald's MP2K engine mixes its DirectSound channels itself, in
 * SoundMainRAM (pokeemerald src/m4a_1.s, copied to IWRAM at
 * SoundMainRAM_Buffer), once a frame from the VBlank interrupt: about half of
 * every instruction the game runs. The device doesn't play that mix -- the
 * MP2K HLE (gba_mp2k.h) renders the same channels at the output rate and the
 * APU leaves DirectSound out (apu.ds_mute) -- so with the HLE on, the
 * interpreter stops at SoundMainRAM's entry and runs this instead:
 *
 *  - gba_mix_model() does to the channels exactly what SoundMainRAM does --
 *    the envelope (attack, decay, sustain, release, pseudo-echo), the status
 *    flags, and each channel's position (currentPointer, count, fw, xpi)
 *    advanced sample by sample through the same paths (fixed frequency,
 *    interpolated, compressed and/or reversed, loops wrapped, one-shots run
 *    out) -- but mixes nothing: pcmBuffer and the DPCM decode buffer are left
 *    alone, and nothing reads them but the sound DMA.
 *  - It also counts what SoundMainRAM would have cost, instruction by
 *    instruction, at the interpreter's costs (gba_cpu.c: the native code
 *    charges the same). The stub charges the game that time a slice at a
 *    time -- events and IRQs land when they would have -- and then returns as
 *    SoundMainRAM does. So the game's timing doesn't move: it just costs the
 *    device nothing.
 *
 * tools/gba_host/run_tests.sh checks it against the real mixer: at every
 * entry the model runs on a copy, the real code runs, and the channels and
 * the cycles must match exactly (GBA_HOST_MIX_CHECK=1).
 *
 * US Emerald only: the stub checks that the code at mix_pc is the ROM's
 * SoundMainRAM, byte for byte, and that SoundInfo is what this models
 * (maxLines 0: no VCOUNT checks), and otherwise lets the real code run. */
#include "gba.h"
#include <string.h>

#define MIX_ROM   0x082DF0E0u   /* SoundMainRAM in US Emerald (ROM) */
#define MIX_LEN   0x704u        /* SoundMainRAM .. SoundMainBTM: with _Unk1 and _Unk2 */
#define MIX_ID    0x68736D53u   /* SoundInfo.ident unlocked (SoundMain adds 1 while it runs) */
#define MIX_BUF   0x630u        /* PCM_DMA_BUF_SIZE: r6 as SoundMain jumps here */
#define MIX_MARK  0x4D495830u   /* r6 while the stub charges the mixer's time */
#define MIX_CHANS 12

/* SoundInfo / SoundChannel / WaveData (m4a_constants.inc) */
enum {
	SI_IDENT = 0x00, SI_REVERB = 0x05, SI_MAXCHANS = 0x06, SI_MASTER = 0x07, SI_MAXLINES = 0x0C,
	SI_SPV = 0x10, SI_DIVFREQ = 0x18, SI_CHANS = 0x50,
	CH_STATUS = 0x00, CH_TYPE = 0x01, CH_RVOL = 0x02, CH_LVOL = 0x03, CH_ATTACK = 0x04, CH_DECAY = 0x05,
	CH_SUSTAIN = 0x06, CH_RELEASE = 0x07, CH_ENV = 0x09, CH_ENVR = 0x0A, CH_ENVL = 0x0B, CH_ECHOVOL = 0x0C,
	CH_ECHOLEN = 0x0D, CH_COUNT = 0x18, CH_FW = 0x1C, CH_FREQ = 0x20, CH_WAV = 0x24, CH_CUR = 0x28,
	CH_XPI = 0x3C,
	WAV_TYPE = 0x00, WAV_FLAGS = 0x03, WAV_LOOPSTART = 0x08, WAV_SIZE = 0x0C, WAV_DATA = 0x10,
};
#define SF_START   0x80u
#define SF_STOP    0x40u
#define SF_SPECIAL 0x20u
#define SF_LOOP    0x10u
#define SF_IEC     0x04u
#define SF_ON      0xC7u
#define T_FIX      0x08u
#define T_REV      0x10u
#define T_CMPREV   0x30u
#define FW_CLR     0x3F800000u   /* bic r9, r9, #0x3F800000 */

static uint32_t mix_on GBA_BSS(mix_on);
static uint32_t mix_runs GBA_BSS(mix_runs);

void gba_set_mix_on(int on) { mix_on = on ? 1u : 0u; }
uint32_t gba_mix_runs(void) { return mix_runs; }

static inline uint32_t rd32(const uint8_t *p) {
	return (uint32_t) p[0] | (uint32_t) p[1] << 8 | (uint32_t) p[2] << 16 | (uint32_t) p[3] << 24;
}
static inline void wr32(uint8_t *p, uint32_t v) {
	p[0] = (uint8_t) v, p[1] = (uint8_t) (v >> 8), p[2] = (uint8_t) (v >> 16), p[3] = (uint8_t) (v >> 24);
}
/* the ARM condition after `subs a, a, b` (or `cmp a, b`): signed a <= b, a > b */
static inline int s_le(uint32_t a, uint32_t b) { return (int64_t) (int32_t) a - (int64_t) (int32_t) b <= 0; }
/* after `adds a, a, b`: a + b > 0, signed */
static inline int s_add_gt(uint32_t a, uint32_t b) { return (int64_t) (int32_t) a + (int64_t) (int32_t) b > 0; }

/* One channel's position through the mixing loops: what SoundMainRAM leaves
 * in count (r2), currentPointer (r3) and fw (r9), and the cycles. */
typedef struct {
	gba_t *g;
	uint8_t *ch;
	uint32_t wav, spv;
	uint32_t llen, lptr;      /* [sp, 0x10], [sp, 0xC]: loop length (0: none), loop start pointer */
	uint32_t r2, r3, r9;
	uint32_t xpi;             /* SoundChannel.xpi as a word (xpi | xpc << 16) */
	uint32_t cy;
} mix_t;

/* SoundMainRAM_Unk2: the decode block of sample r3 (DPCM, 64 a block) */
static void unk2(mix_t *m, uint32_t r3) {
	const uint32_t b = r3 >> 6;
	if (b == m->xpi) {
		m->cy += 31;
	} else {
		m->xpi = b;
		m->cy += 718;
	}
}

/* the 4-sample group's end in the Unk1 loops (the counter is [sp]) */
static int unk1_group_end(mix_t *m, int32_t *left) {
	m->cy += 1 + 2 + 2 + 3 + 1 + 2;   /* bcc not taken, str, str, ldr, subs, str */
	*left -= 4;
	if (*left > 0) { m->cy += 3; return 1; }
	m->cy += 1;
	return 0;
}

/* SoundMainRAM_Unk1: compressed and/or reversed. 0 = ran out (status 0;
 * fw, count 0 and the pointer are stored all the same). */
static int mix_unk1(mix_t *m, uint8_t type, uint32_t div) {
	gba_t *g = m->g;
	uint8_t *ch = m->ch;
	const uint32_t wav = m->wav;
	const int cmp = gba_read16(g, wav + WAV_TYPE) != 0;
	m->cy += 3 + 3 + 1;   /* ldr r6, ldrb r0, tst SPECIAL */
	if (!(ch[CH_STATUS] & SF_SPECIAL)) {   /* the first frame: the pointer becomes what Unk1 follows */
		m->cy += 1 + 1 + 2 + 3 + 1;   /* bne not taken, orr, strb, ldrb, tst */
		ch[CH_STATUS] |= SF_SPECIAL;
		if (type & T_REV) {
			m->cy += 1 + 8;
			m->r3 = gba_read32(g, wav + WAV_SIZE) + (wav << 1) + 0x20u - m->r3;
			wr32(ch + CH_CUR, m->r3);
		} else {
			m->cy += 3;
		}
		m->cy += 3 + 1;   /* _081DD29C: ldrh, cmp */
		if (cmp) {
			m->cy += 1 + 4;
			m->r3 = m->r3 - wav - 0x10u;
			wr32(ch + CH_CUR, m->r3);
		} else {
			m->cy += 3;
		}
	} else {
		m->cy += 3;
	}
	const int fix = (type & T_FIX) != 0;
	const uint32_t step = fix ? 0x800000u : (uint32_t) (div * rd32(ch + CH_FREQ));
	m->cy += 5 + 1 + 1 + 3 + 3 + 1 + 1 + (fix ? 1 : 3) + 3 + 1;   /* push .. cmp */
	int32_t left = (int32_t) m->spv;   /* [sp]: pcmSamplesPerVBlank */
	uint32_t r2 = m->r2, r3 = m->r3, r9 = m->r9, lr;
	int grp = 0;
	if (cmp) {
		m->cy += 1 + 1 + 2 + 3 + 1;   /* beq not taken, mov, str xpi, ldrb, tst */
		m->xpi = 0xFF000000u;
		if (!(type & T_REV)) {
			m->cy += 1 + 3;
			unk2(m, r3);
			m->cy += 1 + 1 + 3;
			r3 += 1;
			unk2(m, r3);
			m->cy += 1;
			for (;;) {   /* _081DD308 */
				m->cy += 6;
				for (;;) {   /* _081DD310 */
					m->cy += 16;
					r9 += step;
					lr = r9 >> 23;
					if (lr) {
						m->cy += 1 + 1 + 1;
						r9 &= ~FW_CLR;
						const int le = s_le(r2, lr);
						r2 -= lr;
						if (le) {   /* _081DD398 */
							m->cy += 3 + 3 + 1;
							if (!m->llen) { m->cy += 3; goto out_end; }
							m->cy += 1 + 3 + 3 + 1;
							r3 = gba_read32(g, m->wav + WAV_LOOPSTART);
							lr = 0u - r2;
							for (;;) {   /* _081DD3B0 */
								m->cy += 1;
								const int gt = s_add_gt(r2, m->llen);
								r2 += m->llen;
								if (gt) { m->cy += 3; break; }
								m->cy += 1 + 1 + 3;
								lr -= m->llen;
							}
							goto l358;
						}
						m->cy += 1 + 1;   /* ble not taken, subs lr */
						lr -= 1;
						if (lr) {
							m->cy += 3;
l358:
							m->cy += 1 + 3;
							r3 += lr;
							unk2(m, r3);
							m->cy += 1;
						} else {
							m->cy += 1 + 1 + 3;
						}
						m->cy += 1 + 3;   /* _081DD364 */
						r3 += 1;
						unk2(m, r3);
						m->cy += 1;
					} else {
						m->cy += 3;
					}
					m->cy += 1;   /* _081DD370: adds r5 */
					if (++grp < 4) { m->cy += 3; continue; }
					grp = 0;
					break;
				}
				if (!unk1_group_end(m, &left)) break;
			}
			m->cy += 1 + 3;   /* sub r3, b _081DD4F0 */
			r3 -= 1;
			goto out_ok;
		}
		/* _081DD3C0: compressed, reversed */
		m->cy += 3 + 1 + 3;
		r3 -= 1;
		unk2(m, r3);
		m->cy += 1 + 1 + 3;
		r3 -= 1;
		unk2(m, r3);
		m->cy += 1;
		for (;;) {   /* _081DD3D8 */
			m->cy += 6;
			for (;;) {   /* _081DD3E0 */
				m->cy += 16;
				r9 += step;
				lr = r9 >> 23;
				if (lr) {
					m->cy += 1 + 1 + 1;
					r9 &= ~FW_CLR;
					const int le = s_le(r2, lr);
					r2 -= lr;
					if (le) { m->cy += 3; goto out_end; }
					m->cy += 1 + 1;
					lr -= 1;
					if (lr) {
						m->cy += 3 + 1 + 3;
						r3 -= lr;
						unk2(m, r3);
						m->cy += 1;
					} else {
						m->cy += 1 + 1 + 3;
					}
					m->cy += 1 + 3;   /* _081DD434 */
					r3 -= 1;
					unk2(m, r3);
					m->cy += 1;
				} else {
					m->cy += 3;
				}
				m->cy += 1;
				if (++grp < 4) { m->cy += 3; continue; }
				grp = 0;
				break;
			}
			if (!unk1_group_end(m, &left)) break;
		}
		m->cy += 1 + 3;   /* add r3, b _081DD4F0 */
		r3 += 2;
		goto out_ok;
	}
	/* _081DD468: plain samples */
	m->cy += 3 + 3 + 1;   /* beq taken, ldrb, tst */
	if (!(type & T_REV)) {   /* neither: nothing moves */
		m->cy += 3;   /* beq taken */
		goto out_ok;
	}
	m->cy += 1 + 3 + 3 + 1;
	r3 -= 1;
	for (;;) {   /* _081DD480 */
		m->cy += 6;
		for (;;) {   /* _081DD488 */
			m->cy += 16;
			r9 += step;
			lr = r9 >> 23;
			if (lr) {
				m->cy += 1 + 1 + 1;
				r9 &= ~FW_CLR;
				const int le = s_le(r2, lr);
				r2 -= lr;
				if (le) { m->cy += 3; goto out_end; }
				m->cy += 1 + 3 + 3 + 1;
				r3 -= lr;
			} else {
				m->cy += 3;
			}
			m->cy += 1;
			if (++grp < 4) { m->cy += 3; continue; }
			grp = 0;
			break;
		}
		if (!unk1_group_end(m, &left)) break;
	}
	m->cy += 1;   /* add r3, then on into _081DD4F0 */
	r3 += 1;
out_ok:
	m->cy += 5;   /* pop {r8, r12, pc} */
	m->r2 = r2, m->r3 = r3, m->r9 = r9;
	return 1;
out_end:   /* _081DD4F4: status 0, then fw, count 0 and the pointer stored all the same */
	m->cy += 18;
	m->r2 = 0, m->r3 = r3, m->r9 = r9;
	ch[CH_STATUS] = 0;
	return 0;
}

/* the fixed-frequency loop (type & 8): one sample per output sample. 1 =
 * count and pointer stored; 0 = ran out (status 0, nothing stored) */
static int mix_fixed(mix_t *m) {
	uint32_t r2 = m->r2, r3 = m->r3, r8 = m->spv, r9 = 0;
	int grp = 0;
	for (;;) {
		/* _081DD07C */
		m->cy += 1;
		if ((int32_t) r2 <= 4) {
			m->cy += 3;
		} else {
			m->cy += 1 + 1 + 1;   /* ble not taken, subs, movgt */
			const int gt = !s_le(r2, r8);
			r2 -= r8;
			if (gt) {
				r9 = 0;
				m->cy += 3;
			} else {
				m->cy += 1 + 6;
				r9 = r8;
				r2 += r8;
				r8 = r2 - 4;
				r9 -= r8;
				r2 &= 3;
				if (!r2) r2 = 4;
			}
			for (;;) {   /* _081DD0A8: 4 samples a turn */
				m->cy += 6 + 66 + 5;
				r3 += 4;
				const int more = !s_le(r8, 4);
				r8 -= 4;
				if (more) { m->cy += 3; continue; }
				m->cy += 1;
				break;
			}
			m->cy += 1;   /* adds r8, r8, r9 */
			r8 += r9;
			if (!r8) { m->cy += 3; goto store; }
			m->cy += 1;
		}
		m->cy += 6;   /* _081DD0EC */
		for (;;) {   /* _081DD0F4 */
			m->cy += 13 + 1;
			r3 += 1;
			r2 -= 1;
			if (!r2) {   /* _081DD164 */
				m->cy += 3 + 3 + 1;
				if (!m->llen) { m->cy += 1 + 1; return 0; }
				m->cy += 3 + 3;
				r2 = m->llen;
				r3 = m->lptr;
			} else {
				m->cy += 1;
			}
			m->cy += 1;   /* _081DD118: adds r5 */
			if (++grp < 4) { m->cy += 3; continue; }
			grp = 0;
			break;
		}
		m->cy += 1 + 2 + 2 + 1;
		const int more = !s_le(r8, 4);
		r8 -= 4;
		if (more) { m->cy += 3; continue; }
		m->cy += 1 + 3;
		break;
	}
store:
	m->r2 = r2, m->r3 = r3;
	return 1;
}

/* the interpolating loop. 1 = stored; 0 = ran out (status 0, nothing stored) */
static int mix_interp(mix_t *m, uint32_t div) {
	const uint32_t step = (uint32_t) (div * rd32(m->ch + CH_FREQ));
	uint32_t r2 = m->r2, r3 = m->r3 + 1u, r8 = m->spv, r9 = m->r9, lr;
	int grp = 0;
	m->cy += 4 + 3 + 3 + 3 + 3 + 1;   /* push {r4, r12}, ldr, mul, ldrsb, ldrsb!, sub */
	for (;;) {   /* _081DD1B4 */
		m->cy += 6;
		for (;;) {   /* _081DD1BC */
			m->cy += 16;
			r9 += step;
			lr = r9 >> 23;
			if (lr) {
				m->cy += 1 + 1 + 1;
				r9 &= ~FW_CLR;
				const int le = s_le(r2, lr);
				r2 -= lr;
				if (le) {   /* _081DD134 */
					m->cy += 3 + 3 + 1;
					if (!m->llen) { m->cy += 3 + 4 + 1 + 3; return 0; }
					m->cy += 1 + 3 + 1;
					r3 = m->lptr;
					lr = 0u - r2;
					for (;;) {   /* _081DD148 */
						m->cy += 1;
						const int gt = s_add_gt(r2, m->llen);
						r2 += m->llen;
						if (gt) { m->cy += 3; break; }
						m->cy += 1 + 1 + 3;
						lr -= m->llen;
					}
					m->cy += 3 + 3 + 1;   /* _081DD1FC: ldrsbne (taken), ldrsb!, sub */
					r3 += lr + 1u;
				} else {
					m->cy += 1 + 1 + 1;   /* ble not taken, subs lr, addeq */
					if (lr == 1) m->cy += 1; else m->cy += 3;
					m->cy += 3 + 1;
					r3 += lr;
				}
			} else {
				m->cy += 3;
			}
			m->cy += 1;   /* _081DD208 */
			if (++grp < 4) { m->cy += 3; continue; }
			grp = 0;
			break;
		}
		m->cy += 1 + 2 + 2 + 1;
		const int more = !s_le(r8, 4);
		r8 -= 4;
		if (more) { m->cy += 3; continue; }
		m->cy += 1;
		break;
	}
	m->cy += 1 + 4;   /* sub r3, pop {r4, r12} */
	m->r2 = r2, m->r3 = r3 - 1u, m->r9 = r9;
	return 1;
}

/* One channel of SoundMainRAM_ChanLoop, from _081DCF60 to _081DD240. */
static void mix_chan(gba_t *g, const uint8_t *si, uint8_t *ch, uint32_t spv, uint32_t div, uint32_t *cy) {
	mix_t m;
	m.g = g;
	m.ch = ch;
	m.spv = spv;
	m.cy = 0;
	const uint32_t wav = rd32(ch + CH_WAV);
	m.wav = wav;
	uint32_t s = ch[CH_STATUS], env;
	m.cy += 3 + 1 + 1;   /* ldrb r6, movs, tst */
	if (!(s & SF_ON)) { m.cy += 1 + 3; goto done; }
	m.cy += 3 + 1 + 1;   /* bne taken, movs, tst START */
	if (s & SF_START) {
		m.cy += 1 + 1 + 1;   /* beq not taken, movs, tst STOP */
		if (s & SF_STOP) { m.cy += 3 + 1 + 2 + 3; ch[CH_STATUS] = 0; goto done; }
		m.cy += 1 + 1 + 2 + 1 + 1 + 3 + 1 + 2 + 3 + 1 + 2 + 1 + 2 + 2 + 3 + 1 + 1;
		s = 3;
		ch[CH_STATUS] = (uint8_t) s;
		const uint32_t off = rd32(ch + CH_COUNT);
		wr32(ch + CH_CUR, wav + WAV_DATA + off);
		wr32(ch + CH_COUNT, gba_read32(g, wav + WAV_SIZE) - off);
		env = 0;
		ch[CH_ENV] = 0;
		wr32(ch + CH_FW, 0);
		if (gba_read8(g, wav + WAV_FLAGS) & 0xC0) {
			m.cy += 1 + 1 + 1 + 2 + 3;
			s |= SF_LOOP;
			ch[CH_STATUS] = (uint8_t) s;
		} else {
			m.cy += 3;
		}
		goto attack;
	}
	m.cy += 3 + 3 + 1 + 1;   /* beq taken, ldrb r5, movs, tst IEC */
	env = ch[CH_ENV];
	if (s & SF_IEC) {
		m.cy += 1 + 3 + 1 + 2;
		const uint32_t e = ch[CH_ECHOLEN];
		ch[CH_ECHOLEN] = (uint8_t) (e - 1u);
		if (e > 1) { m.cy += 3; goto store_env; }
		m.cy += 1 + 1 + 2 + 3;
		ch[CH_STATUS] = 0;
		goto done;
	}
	m.cy += 3 + 1 + 1;   /* beq taken, movs, tst STOP */
	if (s & SF_STOP) {
		m.cy += 1 + 3 + 3 + 1 + 3 + 1;
		env = (env * ch[CH_RELEASE]) >> 8;
		if (env > ch[CH_ECHOVOL]) { m.cy += 3; goto store_env; }
		m.cy += 1;
echo:
		m.cy += 3 + 1;
		env = ch[CH_ECHOVOL];
		if (!env) { m.cy += 3 + 1 + 2 + 3; ch[CH_STATUS] = 0; goto done; }
		m.cy += 1 + 1 + 1 + 2 + 3;
		s |= SF_IEC;
		ch[CH_STATUS] = (uint8_t) s;
		goto store_env;
	}
	m.cy += 3 + 1 + 1 + 1;   /* beq taken, movs, ands, cmp */
	if ((s & 3) == 2) {   /* decay */
		m.cy += 1 + 3 + 3 + 1 + 3 + 1;
		env = (env * ch[CH_DECAY]) >> 8;
		const uint32_t sus = ch[CH_SUSTAIN];
		if (env > sus) { m.cy += 3; goto store_env; }
		m.cy += 1 + 1;
		env = sus;
		if (!env) { m.cy += 3; goto echo; }
		m.cy += 1 + 1 + 2 + 3;
		s -= 1;
		ch[CH_STATUS] = (uint8_t) s;
		goto store_env;
	}
	m.cy += 3 + 1;   /* bne taken, cmp r2, #3 */
	if ((s & 3) != 3) { m.cy += 3; goto store_env; }
	m.cy += 1;
attack:
	m.cy += 3 + 1 + 1;
	env += ch[CH_ATTACK];
	if (env < 0xFF) {
		m.cy += 3;
	} else {
		m.cy += 1 + 1 + 1 + 2;
		env = 0xFF;
		s -= 1;
		ch[CH_STATUS] = (uint8_t) s;
	}
store_env:
	ch[CH_ENV] = (uint8_t) env;
	{
		const uint32_t v = ((si[SI_MASTER] + 1u) * env) >> 4;
		ch[CH_ENVR] = (uint8_t) ((ch[CH_RVOL] * v) >> 8);
		ch[CH_ENVL] = (uint8_t) ((ch[CH_LVOL] * v) >> 8);
	}
	m.cy += 35;
	if (s & SF_LOOP) {
		m.cy += 1 + 14;
		const uint32_t ls = gba_read32(g, wav + WAV_LOOPSTART);
		m.lptr = wav + WAV_DATA + ls;
		m.llen = gba_read32(g, wav + WAV_SIZE) - ls;
	} else {
		m.cy += 3;
		m.lptr = 0;
		m.llen = 0;
	}
	m.cy += 13 + 15;   /* _081DD03A, _081DD044 */
	m.r2 = rd32(ch + CH_COUNT);
	m.r3 = rd32(ch + CH_CUR);
	m.r9 = rd32(ch + CH_FW);
	{
		const uint8_t type = ch[CH_TYPE];
		if (type & T_CMPREV) {
			m.cy += 1 + 3;   /* beq not taken, bl */
			m.xpi = rd32(ch + CH_XPI);
			if (mix_unk1(&m, type, div) >= 0 && gba_read16(g, wav + WAV_TYPE)) wr32(ch + CH_XPI, m.xpi);
			m.cy += 3 + 2 + 2 + 2;   /* b _081DD228, str fw, count, pointer */
			wr32(ch + CH_FW, m.r9);
			wr32(ch + CH_COUNT, m.r2);
			wr32(ch + CH_CUR, m.r3);
		} else {
			m.cy += 3 + 6;   /* beq taken, _081DD068 */
			int ok;
			if (type & T_FIX) {
				m.cy += 1;
				ok = mix_fixed(&m);
				if (ok) {
					m.cy += 2 + 2;
					wr32(ch + CH_COUNT, m.r2);
					wr32(ch + CH_CUR, m.r3);
				}
			} else {
				m.cy += 3;
				ok = mix_interp(&m, div);
				if (ok) {
					m.cy += 2 + 2 + 2;
					wr32(ch + CH_FW, m.r9);
					wr32(ch + CH_COUNT, m.r2);
					wr32(ch + CH_CUR, m.r3);
				}
			}
			if (!ok) {   /* _081DD174: status 0, the partial word out */
				m.cy += 15;
				ch[CH_STATUS] = 0;
			}
		}
	}
	m.cy += 7;   /* _081DD234 */
done:
	*cy += m.cy;
}

uint32_t gba_mix_model(gba_t *g, const uint8_t *si, uint8_t *chans) {
	const uint32_t spv = rd32(si + SI_SPV), div = rd32(si + SI_DIVFREQ);
	uint32_t cy = 3 + 1;   /* ldrb r3, [r0, reverb]; cmp */
	if (si[SI_REVERB]) {
		cy += 1 + 1 + 3 + 4 + 1 + 3;   /* beq not taken, adr, bx, the setup, adr, bx */
		cy += 29u * (spv ? spv : 1u) - 2u;
	} else {
		cy += 3 + 1 + 1 + 1 + 1;   /* beq taken, movs, mov, adds, lsrs */
		uint32_t r1 = spv >> 3;
		cy += ((spv >> 2) & 1) ? 1 + 3 + 3 : 3;
		cy += 1;   /* lsrs */
		cy += (r1 & 1) ? 1 + 12 : 3;
		r1 >>= 1;
		const uint32_t n = (int32_t) r1 > 0 ? r1 : 1u;
		cy += 28u * n - 2u;
	}
	cy += 11;   /* _081DCF36 */
	uint32_t n = si[SI_MAXCHANS];
	uint8_t *ch = chans;
	for (uint32_t i = 0;; ++i, ch += 0x40) {
		cy += 12;   /* SoundMainRAM_ChanLoop, maxLines 0 */
		if (i < MIX_CHANS) mix_chan(g, si, ch, spv, div, &cy);
		cy += 3 + 1;   /* _081DD240: ldr, subs */
		if ((int32_t) n - 1 <= 0) { cy += 3; break; }
		cy += 1 + 1 + 3;
		--n;
	}
	return cy + 29;   /* _081DD24A */
}

/* ---------------------------------------------------------------- the stub */
#define R (g->cpu.r)

static const uint8_t *iwram_at(const gba_t *g, uint32_t a, uint32_t n) {
	if ((a >> 24) != 3) return 0;
	a &= GBA_IWRAM_SIZE - 1;
	return a + n <= GBA_IWRAM_SIZE ? g->iwram + a : 0;
}

/* the code at mix_pc is the ROM's SoundMainRAM, as copied */
static int mix_code_ok(gba_t *g) {
	const uint8_t *p = iwram_at(g, gba_get_mix_pc(), MIX_LEN);
	if (!p) return 0;
	for (uint32_t i = 0; i < MIX_LEN; i += 4)
		if (rd32(p + i) != gba_read32(g, MIX_ROM + i)) return 0;
	return 1;
}

/* SoundMainRAM's way out (_081DD24A): ident back, the frame and SoundMain's
 * saved registers off the stack, back to m4aSoundMain */
static void mix_return(gba_t *g) {
	uint32_t sp = R[13];
	const uint32_t si = gba_read32(g, sp + 0x18);
	const uint32_t nch = gba_read8(g, si + SI_MAXCHANS);
	gba_write32(g, si + SI_IDENT, MIX_ID);
	sp += 0x1C;
	for (int i = 0; i < 8; ++i) R[i] = gba_read32(g, sp + 4u * (uint32_t) i);
	sp += 32;
	R[8] = R[0], R[9] = R[1], R[10] = R[2], R[11] = R[3];
	const uint32_t ret = gba_read32(g, sp);
	R[3] = ret;
	R[13] = sp + 4;
	R[12] = gba_read32(g, si + SI_DIVFREQ);
	/* the flags of the last `subs r0, #1` in the channel loop */
	g->cpu.cpsr &= ~(PSR_N | PSR_Z | PSR_C | PSR_V);
	g->cpu.cpsr |= nch >= 1 ? (PSR_Z | PSR_C) : PSR_N;
	if (ret & 1) {
		g->cpu.cpsr |= PSR_T;
		g->cpu.next_pc = ret & ~1u;
	} else {
		g->cpu.cpsr &= ~PSR_T;
		g->cpu.next_pc = ret & ~3u;
	}
}

/* at mix_pc (Thumb), from the interpreter: 1 = handled (back to the
 * checkpoint, where the slice ends or an IRQ is taken), 0 = run the code */
int gba_mix_stub(gba_t *g) {
	if (R[6] == MIX_MARK) {   /* charging SoundMainRAM's time */
		uint32_t left = R[7];
		if (g->run_budget > 0) {
			const uint32_t n = left < (uint32_t) g->run_budget ? left : (uint32_t) g->run_budget;
			g->run_budget -= (int32_t) n;
			left -= n;
			R[7] = left;
		}
		if (!left) mix_return(g);
		return 1;
	}
	if (!mix_on || R[6] != MIX_BUF || g->insn_hook) return 0;
	const uint32_t si_a = R[0];
	const uint8_t *si = iwram_at(g, si_a, SI_CHANS + MIX_CHANS * 0x40);
	if (!si || rd32(si + SI_IDENT) != MIX_ID + 1u || si[SI_MAXLINES] || si[SI_MAXCHANS] > MIX_CHANS ||
	    rd32(si + SI_SPV) != R[8] || !mix_code_ok(g))
		return 0;
	R[7] = gba_mix_model(g, si, (uint8_t *) si + SI_CHANS);
	R[6] = MIX_MARK;
	++mix_runs;
	return gba_mix_stub(g);
}

/* MP2K ("m4a", "Sappy") HLE mixer: Emerald's music and cries mixed at the
 * output rate in float, instead of the game's own 8-bit mixer at 13,379 Hz.
 * In-house code (GPLv3); the engine's layout and behaviour from the pret
 * pokeemerald decompilation (include/gba/m4a_internal.h, src/m4a_1.s,
 * src/m4a_tables.c).
 *
 * Why: the game's mixer (SoundMainRAM) adds floor(sample * volume / 256) per
 * channel into a byte that wraps, at volumes so low (1-26 of 255 in the
 * intro) that each instrument gets a handful of levels, then the FIFO holds
 * each byte for 1/13,379 s. That is the "low bitrate" sound on every output
 * (docs/gba-emerald.md, runs 28-29). Other emulators (NanoBoyAdvance's "MP2K
 * HLE", mGBA's MP2K mixing) render the engine's channels themselves at the
 * output rate; so does this.
 *
 * How: the game keeps running its own mixer -- nothing it does changes, and
 * nothing here writes guest memory -- and the APU leaves DirectSound out of
 * its output (apu.ds_mute). After each frame, gba_mp2k_frame() reads the
 * engine's channels (SoundInfo, via the pointer at 0x03007FF0) and works out
 * exactly what the game mixed in that frame: which sample, from which
 * position to which (2^23 fixed point, the mixer's own units), at what
 * volume. gba_mp2k_render() plays that a frame and 0.78 later, as the
 * hardware does (MP2K_LAG_PER_MILLE), with cubic interpolation, the volume
 * ramped from the last frame's to this one's, float sums (no 8-bit wrap) and
 * the engine's own reverb. The reverb's history is kept at the engine's rate,
 * as the engine keeps it (pcmBuffer): one int16 per 13 kHz sample, the mean
 * of the output samples it covers, read back with linear interpolation --
 * 3 KB in PSRAM, ~1.3 KB of it touched a frame, so it stays in the XIP cache
 * (at the output rate in floats it was 23.6 KB and ~9 KB a frame). The PSG
 * channels stay the APU's.
 *
 * Positions: the mixer advances each channel by divFreq * frequency (2^23
 * units) per 13 kHz sample, pcmSamplesPerVBlank times a frame, so a channel
 * that keeps playing ends a frame exactly that far from where it ended the
 * last one (loops wrap by their length). A channel that doesn't, restarted
 * (a new note), and started from 0. A plain sample that ran out mid-frame
 * keeps last frame's pointer (the mixer doesn't store it then).
 *
 * Cries are compressed (voice_directsound_compressed, some _reverse): 33-byte
 * blocks of 64 samples, a raw first byte then 4-bit deltas (gDeltaEncodingTable)
 * summed into a byte that wraps. For those (SoundMainRAM_Unk1) currentPointer
 * is an index or runs backwards, so they are followed by count (samples left)
 * and fw instead: progress = size - count. One that runs out stores count 0.
 *
 * Cuts: a note the engine stops (its envelope reached 0, or the channel was
 * taken for a new note) would end on its last level in one sample, at the
 * plan boundary -- a click (the real mixer's 8-bit steps hide it). So its
 * sound goes on from where the last plan left it, faded to 0 over MP2K_FADE
 * samples, in a free slot of the new plan (a "tail": v1 0, so not part of
 * what the game mixed).
 *
 * Not handled: a note started and ended within one frame is lost. Nothing
 * here is saved in states: after a load the first frame treats every channel
 * as restarted (at worst one frame slightly off).
 */
#ifndef GBA_MP2K_H_INCLUDED
#define GBA_MP2K_H_INCLUDED

#include "gba.h"

#define MP2K_INFO_PTR  0x03007FF0u   /* SOUND_INFO_PTR: where the engine keeps &gSoundInfo */
#define MP2K_ID        0x68736D53u   /* SoundInfo.ident while unlocked ('Smsh') */
#define MP2K_CHANS     12            /* MAX_DIRECTSOUND_CHANNELS */
#define MP2K_REV_CAP   1584          /* reverb history, engine samples: pcmBuffer's length a FIFO, so
                                      * pcmDmaPeriod * pcmSamplesPerVBlank always fits (Emerald: 7 * 224) */
#define MP2K_REV_ONE   64.0f         /* history units per sample unit (int16: +-512, 1/64 steps) */

/* SoundInfo / SoundChannel / WaveData offsets (m4a_internal.h) */
enum {
	MP2K_SI_IDENT = 0x00, MP2K_SI_REVERB = 0x05, MP2K_SI_MAXCHANS = 0x06, MP2K_SI_MASTER = 0x07,
	MP2K_SI_PERIOD = 0x0B, MP2K_SI_SPV = 0x10, MP2K_SI_DIVFREQ = 0x18, MP2K_SI_CHANS = 0x50,
	MP2K_CH_SIZE = 0x40,
	MP2K_CH_STATUS = 0x00, MP2K_CH_TYPE = 0x01, MP2K_CH_ENVR = 0x0A, MP2K_CH_ENVL = 0x0B,
	MP2K_CH_COUNT = 0x18, MP2K_CH_FW = 0x1C, MP2K_CH_FREQ = 0x20, MP2K_CH_WAV = 0x24, MP2K_CH_CUR = 0x28,
	MP2K_WAV_TYPE = 0x00, MP2K_WAV_FLAGS = 0x03, MP2K_WAV_LOOPSTART = 0x08, MP2K_WAV_SIZE = 0x0C,
	MP2K_WAV_DATA = 0x10,
};
#define MP2K_SF_ON    0xC7u   /* START | STOP | IEC | ENV */
#define MP2K_WAV_LOOP 0x40u
#define MP2K_T_FIX    0x08u
#define MP2K_T_REV    0x10u
#define MP2K_T_CMPREV 0x30u   /* TONEDATA_TYPE_CMP | TONEDATA_TYPE_REV: SoundMainRAM_Unk1 */
#define MP2K_FRAC     23
#define MP2K_FMASK    ((1u << MP2K_FRAC) - 1)
#define MP2K_BLOCK    64      /* output samples a channel renders at a time */
#define MP2K_FADE     128     /* a cut note's fade-out, output samples (~2.9 ms) */

/* The game's mix of one frame plays from the NEXT VBlank on (line 160, 0.70
 * of a frame past the frame's end) plus the FIFO's few samples: measured on
 * the host against the APU's own DirectSound, 0.75-0.83 frames (+1 whole
 * frame), so each plan plays across two output frames. */
#define MP2K_LAG_PER_MILLE 779

typedef struct {          /* what the game mixed of one channel in one frame */
	uint8_t  play, loop, cmp, rev;
	uint32_t data;            /* guest address of sample 0 (compressed: of block 0) */
	uint32_t size, loop_start;
	uint64_t start, step;     /* progress at the frame's start, step per OUTPUT sample (2^23 units) */
	float    v0r, v1r, v0l, v1l;   /* volume ramp across the frame */
	uint16_t fade;            /* 0: the ramp spans the frame; else a tail: the ramp's length, silent after */
} gba_mp2k_seg_t;

typedef struct {          /* one frame's mix */
	gba_mp2k_seg_t ch[MP2K_CHANS];
	uint8_t  ok, reverb, period, slot;   /* engine found; SoundInfo.reverb, pcmDmaPeriod; reverb ring slot */
	uint16_t spv;             /* pcmSamplesPerVBlank: the slot's length in the reverb ring */
	uint16_t wj, wn;          /* reverb history being written: engine sample, output samples summed */
	float    wsum;            /* (its render spans two calls) */
	int16_t  wpend;           /* engine sample wj - 1, finished, stored once the reads are past it */
	uint8_t  wp;              /* wpend holds one */
} gba_mp2k_plan_t;

typedef struct {          /* a channel as the last frame left it */
	uint32_t wav;             /* WaveData address */
	uint64_t pos;             /* progress, sample << 23 | fw */
	uint8_t  on, vr, vl;      /* on; envelopeVolumeRight / Left it was mixed at */
} gba_mp2k_trk_t;

typedef struct {
	gba_mp2k_trk_t  trk[MP2K_CHANS];
	gba_mp2k_plan_t plan[2];  /* [newest] and [newest ^ 1] */
	uint8_t  newest;
	uint32_t out_spf;         /* output samples a frame (set before the first frame) */
	int16_t *rev;             /* reverb history: MP2K_REV_CAP engine samples, (A + B) * MP2K_REV_ONE */
	uint32_t slots;           /* plans made (reverb ring position) */
} gba_mp2k_t;

/* ------------------------------------------------------------ guest memory */
static inline const uint8_t *mp2k_ram(const gba_t *g, uint32_t a) {
	if ((a >> 24) == 3) return g->iwram + (a & (GBA_IWRAM_SIZE - 1));
	if ((a >> 24) == 2) return gba_ewram_at(g, a);
	return 0;
}
static inline uint32_t mp2k_rd32(const uint8_t *p) {
	return (uint32_t) p[0] | (uint32_t) p[1] << 8 | (uint32_t) p[2] << 16 | (uint32_t) p[3] << 24;
}
static inline int mp2k_is_rom(uint32_t a) { return (a >> 25) == 4; }   /* 0x08000000-0x09FFFFFF */
static inline uint8_t mp2k_rom8(const gba_rom_map_t *m, uint32_t a) {
	const uint32_t off = a & 0x01FFFFFFu, c = off / GBA_ROM_CHUNK, o = off % GBA_ROM_CHUNK;
	if (c >= 16) return 0;
	return o < m->len[c] ? m->ptr[c][o] : m->fill[c];
}
static inline uint32_t mp2k_rom32(const gba_rom_map_t *m, uint32_t a) {
	return (uint32_t) mp2k_rom8(m, a) | (uint32_t) mp2k_rom8(m, a + 1) << 8 | (uint32_t) mp2k_rom8(m, a + 2) << 16 |
	       (uint32_t) mp2k_rom8(m, a + 3) << 24;
}
/* host pointer to [a, a + n) of the ROM when one chunk stores all of it */
static inline const int8_t *mp2k_rom_span(const gba_rom_map_t *m, uint32_t a, uint32_t n) {
	if (!mp2k_is_rom(a)) return 0;
	const uint32_t off = a & 0x01FFFFFFu, c = off / GBA_ROM_CHUNK, o = off % GBA_ROM_CHUNK;
	if (c >= 16 || !m->ptr[c] || o + n + 1 > m->len[c]) return 0;
	return (const int8_t *) m->ptr[c] + o;
}

/* where a channel ends up n 2^23-units on from pos (loops wrap by their
 * length, as the mixer's count does); UINT64_MAX: ran off a one-shot's end */
static inline uint64_t mp2k_advance(uint64_t pos, uint64_t n, uint32_t size, int loop, uint32_t loop_start) {
	const uint64_t end = (uint64_t) size << MP2K_FRAC;
	pos += n;
	if (pos < end) return pos;
	if (!loop || loop_start >= size) return UINT64_MAX;
	const uint64_t ls = (uint64_t) loop_start << MP2K_FRAC, len = end - ls;
	return ls + (pos - ls) % len;
}

/* ------------------------------------------------------------ per frame */
/* After gba_run_frame (and after gba_mp2k_render for it): read what the
 * engine mixed this frame into a new plan. Sets g->apu.ds_mute while the
 * engine is there. */
static void gba_mp2k_frame(gba_mp2k_t *m, gba_t *g) {
	const gba_mp2k_plan_t *prev = &m->plan[m->newest];   /* last frame's: cut notes fade out from it */
	gba_mp2k_plan_t *pl = &m->plan[m->newest ^ 1];       /* the older plan has finished playing */
	m->newest ^= 1;
	const uint8_t *ptr = mp2k_ram(g, MP2K_INFO_PTR);
	const uint8_t *si = ptr ? mp2k_ram(g, mp2k_rd32(ptr)) : 0;
	const int ok = si && mp2k_rd32(si + MP2K_SI_IDENT) == MP2K_ID && m->rev && m->out_spf;
	pl->ok = (uint8_t) ok;
	if (!ok) {
		for (int c = 0; c < MP2K_CHANS; ++c) m->trk[c].on = 0, pl->ch[c].play = 0;
		g->apu.ds_mute = 0;
		return;
	}
	const gba_rom_map_t *rom = g->rom_map;
	const uint32_t spv = mp2k_rd32(si + MP2K_SI_SPV), div = mp2k_rd32(si + MP2K_SI_DIVFREQ);
	uint32_t nch = si[MP2K_SI_MAXCHANS];
	if (nch > MP2K_CHANS) nch = MP2K_CHANS;
	pl->reverb = si[MP2K_SI_REVERB];
	pl->period = si[MP2K_SI_PERIOD];
	pl->slot = (uint8_t) (pl->period ? m->slots++ % pl->period : 0);
	pl->spv = (uint16_t) (spv <= MP2K_REV_CAP ? spv : 0);
	pl->wj = pl->wn = 0;
	pl->wsum = 0.0f;
	pl->wp = 0;
	uint32_t kept = 0;   /* channels whose sound goes on into this plan (no tail) */
	for (uint32_t c = 0; c < MP2K_CHANS; ++c) {
		gba_mp2k_trk_t *k = &m->trk[c];
		gba_mp2k_seg_t *sg = &pl->ch[c];
		sg->play = 0;
		sg->fade = 0;
		if (c >= nch) { k->on = 0; continue; }
		const uint8_t *ch = si + MP2K_SI_CHANS + c * MP2K_CH_SIZE;
		const uint8_t status = ch[MP2K_CH_STATUS], type = ch[MP2K_CH_TYPE];
		const uint32_t wav = mp2k_rd32(ch + MP2K_CH_WAV);
		const int on = (status & MP2K_SF_ON) != 0;
		if (!mp2k_is_rom(wav)) { k->on = 0; continue; }
		const uint32_t data = wav + MP2K_WAV_DATA, size = mp2k_rom32(rom, wav + MP2K_WAV_SIZE);
		const uint32_t loop_start = mp2k_rom32(rom, wav + MP2K_WAV_LOOPSTART);
		const int special = (type & MP2K_T_CMPREV) != 0;   /* SoundMainRAM_Unk1 */
		const int rev = (type & MP2K_T_REV) != 0;
		const int cmp = special && (mp2k_rom8(rom, wav + MP2K_WAV_TYPE) | mp2k_rom8(rom, wav + MP2K_WAV_TYPE + 1));
		const int loop = !rev && (mp2k_rom8(rom, wav + MP2K_WAV_FLAGS) & MP2K_WAV_LOOP) != 0;   /* reverse never loops */
		const int fix = (type & MP2K_T_FIX) != 0;
		const uint64_t gstep = fix ? (uint64_t) 1 << MP2K_FRAC : (uint32_t) (div * mp2k_rd32(ch + MP2K_CH_FREQ));
		const uint64_t T = gstep * spv;   /* what the mixer advanced it this frame */
		const uint32_t count = mp2k_rd32(ch + MP2K_CH_COUNT), fw = mp2k_rd32(ch + MP2K_CH_FW) & MP2K_FMASK;
		uint64_t endpos;
		if (special)   /* the index or backwards pointer: progress from count instead (size - count) */
			endpos = count <= size ? ((uint64_t) (size - count) << MP2K_FRAC) | fw : 0;
		else
			endpos = ((uint64_t) (uint32_t) (mp2k_rd32(ch + MP2K_CH_CUR) - data) << MP2K_FRAC) | (fix ? 0 : fw);
		const uint8_t vr = ch[MP2K_CH_ENVR], vl = ch[MP2K_CH_ENVL];
		const int same = k->on && k->wav == wav;
		uint64_t start = 0;
		int mixed = 1, cont = 0;
		if (on && same && endpos == k->pos && T) {
			mixed = 0;        /* skipped this frame (SoundMain out of time: maxLines) */
			kept |= 1u << c;  /* (it goes on next frame) */
		} else if (on) {
			if (same && mp2k_advance(k->pos, T, size, loop, loop_start) == endpos) {
				start = k->pos;   /* kept playing */
				cont = 1;
			} else {
				start = endpos >= T ? endpos - T : 0;   /* a new note */
			}
		} else if (same && (special ? count == 0 : endpos == k->pos) &&
		           mp2k_advance(k->pos, T, size, loop, loop_start) == UINT64_MAX) {
			start = k->pos;   /* ran off its end this frame */
			cont = 1;
		} else {
			mixed = 0;        /* off, or stopped by its envelope before mixing */
		}
		if (cont) kept |= 1u << c;
		if (mixed && size) {
			sg->play = 1;
			sg->loop = (uint8_t) loop;
			sg->cmp = (uint8_t) cmp;
			sg->rev = (uint8_t) rev;
			sg->data = data;
			sg->size = size;
			sg->loop_start = loop_start;
			sg->start = start;
			sg->step = T / m->out_spf;
			sg->v1r = vr;
			sg->v1l = vl;
			sg->v0r = cont ? k->vr : vr;
			sg->v0l = cont ? k->vl : vl;
		}
		k->on = (uint8_t) on;
		k->wav = wav;
		k->pos = endpos;
		k->vr = vr;
		k->vl = vl;
	}
	/* tails: last plan's notes that stopped here, faded out from where they
	 * were (own slot if it's free, else any free one; none free: cut) */
	if (prev->ok) {
		const uint64_t whole = (uint64_t) m->out_spf;
		for (uint32_t c = 0; c < MP2K_CHANS; ++c) {
			const gba_mp2k_seg_t *o = &prev->ch[c];
			if (!o->play || o->fade || (kept >> c & 1) || (o->v1r == 0.0f && o->v1l == 0.0f)) continue;
			const uint64_t at = o->start + o->step * whole;
			if (at >= (uint64_t) o->size << MP2K_FRAC && !(o->loop && o->loop_start < o->size)) continue;   /* ran out */
			gba_mp2k_seg_t *t = pl->ch[c].play ? 0 : &pl->ch[c];
			for (int f = MP2K_CHANS - 1; !t && f >= 0; --f)
				if (!pl->ch[f].play) t = &pl->ch[f];
			if (!t) break;
			*t = *o;
			t->start = at;
			t->v0r = o->v1r;
			t->v0l = o->v1l;
			t->v1r = t->v1l = 0.0f;
			t->fade = MP2K_FADE;
		}
	}
	g->apu.ds_mute = 1;
}

/* ------------------------------------------------------------ samples */
/* A channel being rendered: one plan's segment, ready for the inner loop. */
typedef struct {
	const int8_t *p;          /* plain samples in host memory (0: through the ROM map) */
	const gba_mp2k_seg_t *k;
	uint64_t pos, step, end, len;   /* progress, 2^23 units; len 0 = one-shot */
	float vr, vl, dvr, dvl;   /* volume now, and per sample */
	uint8_t done;             /* a one-shot ran out (or a tail faded out): silent from here */
	uint32_t left;            /* samples before it's silent (a tail), else ~0 */
	int32_t blk;              /* compressed: the block in dec[] (-1: none) */
	int8_t dec[64];
} mp2k_live_t;

static const int8_t mp2k_delta[16] = { 0, 1, 4, 9, 16, 25, 36, 49, -64, -49, -36, -25, -16, -9, -4, -1 };

/* sample i (0 .. size - 1) as stored: compressed ones decoded a block at a
 * time (SoundMainRAM_Unk2) */
static inline float mp2k_raw(const gba_rom_map_t *rom, mp2k_live_t *L, uint32_t i) {
	const gba_mp2k_seg_t *k = L->k;
	if (!k->cmp) return (float) (L->p ? L->p[i] : (int8_t) mp2k_rom8(rom, k->data + i));
	const int32_t b = (int32_t) (i >> 6);
	if (b != L->blk) {
		uint32_t a = k->data + (uint32_t) b * 33u;
		uint32_t s = mp2k_rom8(rom, a++);
		L->dec[0] = (int8_t) s;
		uint8_t byte = mp2k_rom8(rom, a++);
		s += (uint32_t) (int32_t) mp2k_delta[byte & 0xF];
		L->dec[1] = (int8_t) s;
		for (int j = 2; j < 64; j += 2) {
			byte = mp2k_rom8(rom, a++);
			s += (uint32_t) (int32_t) mp2k_delta[byte >> 4];
			L->dec[j] = (int8_t) s;
			s += (uint32_t) (int32_t) mp2k_delta[byte & 0xF];
			L->dec[j + 1] = (int8_t) s;
		}
		L->blk = b;
	}
	return (float) L->dec[i & 63];
}

/* the sample at progress p: loops wrapped, reversed ones read from the end,
 * 0 past a one-shot's end */
static inline float mp2k_at(const gba_rom_map_t *rom, mp2k_live_t *L, int64_t p) {
	const gba_mp2k_seg_t *k = L->k;
	if (p < 0) p = 0;
	if ((uint64_t) p >= k->size) {
		if (!k->loop || k->loop_start >= k->size) return 0.0f;
		do p -= (int64_t) (k->size - k->loop_start); while ((uint64_t) p >= k->size);   /* (a few samples past) */
	}
	return mp2k_raw(rom, L, k->rev ? k->size - 1u - (uint32_t) p : (uint32_t) p);
}

/* cubic Hermite (Catmull-Rom) through p0 .. p3 at f between p1 and p2 */
static inline float mp2k_cubic(float p0, float p1, float p2, float p3, float f) {
	return p1 + 0.5f * f * (p2 - p0 + f * (2.0f * p0 - 5.0f * p1 + 4.0f * p2 - p3 + f * (3.0f * (p1 - p2) + p3 - p0)));
}

/* ------------------------------------------------------------ rendering */
/* a reverb history sample: the mean of the output samples centred on it */
static inline int16_t mp2k_rev_q(float sum, uint32_t cnt) {
	float v = cnt ? sum * (MP2K_REV_ONE / (float) cnt) : 0.0f;
	v += v >= 0.0f ? 0.5f : -0.5f;
	return (int16_t) (v > 32767.0f ? 32767 : v < -32768.0f ? -32768 : (int32_t) v);
}

/* plan pl's samples idx0 .. idx0 + n - 1, routed and ADDED into out (n
 * (right, left) pairs). MP2K_BLOCK samples at a time: the reverb into two
 * small accumulators, then each channel over the whole block (its state in
 * registers), then out. */
static void mp2k_part(gba_mp2k_t *m, const gba_rom_map_t *rom, gba_mp2k_plan_t *pl, uint32_t idx0, uint32_t n,
                      int16_t *out, float ka, float kb, uint16_t cnt_h) {
	if (!pl->ok || !n) return;
	mp2k_live_t live[MP2K_CHANS];
	uint32_t nl = 0;
	const float inv = 1.0f / (float) m->out_spf;
	for (int c = 0; c < MP2K_CHANS; ++c) {
		const gba_mp2k_seg_t *k = &pl->ch[c];
		if (!k->play) continue;
		if (k->v0r == 0.0f && k->v1r == 0.0f && k->v0l == 0.0f && k->v1l == 0.0f) continue;   /* silent all frame */
		if (k->fade && idx0 >= k->fade) continue;   /* a tail, faded out already */
		mp2k_live_t *L = &live[nl];
		L->k = k;
		L->done = 0;
		L->blk = -1;
		L->step = k->step;
		L->end = (uint64_t) k->size << MP2K_FRAC;
		L->len = k->loop && k->loop_start < k->size ? L->end - ((uint64_t) k->loop_start << MP2K_FRAC) : 0;
		L->pos = k->start + k->step * idx0;
		if (L->pos >= L->end) {
			if (!L->len) continue;
			L->pos = L->end - L->len + (L->pos - (L->end - L->len)) % L->len;
		}
		L->p = k->cmp ? 0 : mp2k_rom_span(rom, k->data, k->size);
		const float ri = k->fade ? 1.0f / (float) k->fade : inv;   /* the ramp's length */
		const float t = (float) idx0 * ri;
		L->vr = (k->v0r + (k->v1r - k->v0r) * t) * (1.0f / 256.0f);
		L->vl = (k->v0l + (k->v1l - k->v0l) * t) * (1.0f / 256.0f);
		L->dvr = (k->v1r - k->v0r) * ri * (1.0f / 256.0f);
		L->dvl = (k->v1l - k->v0l) * ri * (1.0f / 256.0f);
		L->left = k->fade ? k->fade - idx0 : UINT32_MAX;
		++nl;
	}
	/* The reverb ring: P slots of spv engine samples, slot after slot in
	 * time, so it reads as one signal of length L (wrapping). Output sample i
	 * of a plan sits at engine sample i * spv / out_spf (16.16) of its slot. */
	const uint32_t spv = pl->spv, P = pl->period;
	const uint32_t L = P >= 2 && spv && spv <= m->out_spf && P * spv <= MP2K_REV_CAP ? P * spv : 0;
	int16_t *const ring = m->rev;
	const uint32_t hbase = L ? (uint32_t) pl->slot * spv : 0;
	const uint32_t xstep = L ? (spv << 16) / m->out_spf : 0;
	const float rv = (float) pl->reverb * (1.0f / 512.0f) * (1.0f / MP2K_REV_ONE);
	const int wet = L && pl->reverb;
	uint32_t wj = pl->wj, wn = pl->wn, wp = pl->wp;
	float wsum = pl->wsum;
	int16_t wpend = pl->wpend;
	float acc_a[MP2K_BLOCK], acc_b[MP2K_BLOCK];
	for (uint32_t base = 0; base < n; base += MP2K_BLOCK) {
		const uint32_t nbk = n - base < MP2K_BLOCK ? n - base : MP2K_BLOCK;
		/* the engine's reverb: both buffers of the slot being overwritten (P
		 * frames old) and of the next one, x reverb / 512, into both FIFOs.
		 * Engine sample j of this slot isn't written until the output moves
		 * past it, so these read the old contents, as the engine does. */
		if (wet) {
			for (uint32_t j = 0; j < nbk; ++j) {
				const uint32_t x = (idx0 + base + j) * xstep;
				uint32_t h0 = hbase + (x >> 16), h1 = h0 + 1, g0 = h0 + spv, g1;
				if (h1 >= L) h1 -= L;
				if (g0 >= L) g0 -= L;
				g1 = g0 + 1;
				if (g1 >= L) g1 -= L;
				const float s0 = (float) (ring[h0] + ring[g0]), s1 = (float) (ring[h1] + ring[g1]);
				const float f = (float) (x & 0xFFFFu) * (1.0f / 65536.0f);
				acc_a[j] = acc_b[j] = (s0 + (s1 - s0) * f) * rv;
			}
		} else {
			for (uint32_t j = 0; j < nbk; ++j) acc_a[j] = acc_b[j] = 0.0f;
		}
		for (uint32_t c = 0; c < nl; ++c) {
			mp2k_live_t *L = &live[c];
			if (L->done) continue;
			const uint32_t nb = nbk < L->left ? nbk : L->left;   /* (a tail: up to its end) */
			L->left -= nb;
			if (!L->left) L->done = 1;
			uint64_t pos = L->pos;
			const uint64_t step = L->step;
			float vr = L->vr, vl = L->vl;
			const float dvr = L->dvr, dvl = L->dvl;
			const gba_mp2k_seg_t *k = L->k;
			const int8_t *const q = L->p;
			if (q && !k->rev && (pos >> MP2K_FRAC) >= 1 &&
			    ((pos + step * (nb - 1)) >> MP2K_FRAC) + 2 < k->size) {
				/* plain forward, nowhere near either end: straight from memory */
				for (uint32_t j = 0; j < nb; ++j) {
					const int8_t *s = q + (uint32_t) (pos >> MP2K_FRAC);
					const float f = (float) ((uint32_t) pos & MP2K_FMASK) * (1.0f / (1u << MP2K_FRAC));
					const float y = mp2k_cubic(s[-1], s[0], s[1], s[2], f);
					acc_a[j] += y * vr;   /* FIFO A: the right buffer */
					acc_b[j] += y * vl;   /* FIFO B: the left */
					vr += dvr;
					vl += dvl;
					pos += step;
				}
			} else {
				for (uint32_t j = 0; j < nb; ++j) {
					const int64_t s = (int64_t) (pos >> MP2K_FRAC);
					const float f = (float) ((uint32_t) pos & MP2K_FMASK) * (1.0f / (1u << MP2K_FRAC));
					const float y = mp2k_cubic(mp2k_at(rom, L, s - 1), mp2k_at(rom, L, s), mp2k_at(rom, L, s + 1),
					                           mp2k_at(rom, L, s + 2), f);
					acc_a[j] += y * vr;
					acc_b[j] += y * vl;
					vr += dvr;
					vl += dvl;
					pos += step;
					if (pos >= L->end) {
						if (!L->len) { L->done = 1; break; }   /* ran out */
						do pos -= L->len; while (pos >= L->end);
					}
				}
			}
			L->pos = pos;
			L->vr = vr;
			L->vl = vl;
		}
		for (uint32_t j = 0; j < nbk; ++j) {
			const float a = acc_a[j], b = acc_b[j];
			if (L) {
				/* the history, at the engine's rate: engine sample h is the
				 * mean of the output samples within half a sample of it (the
				 * last one takes the slot's tail). A finished sample waits
				 * one more before it's stored: the reads above still want
				 * the old h while the output is between h and h + 1. */
				uint32_t hj = ((idx0 + base + j) * xstep + 0x8000u) >> 16;
				if (hj >= spv) hj = spv - 1;
				if (hj != wj) {
					if (wp) ring[hbase + wj - 1] = wpend;
					wpend = mp2k_rev_q(wsum, wn);
					wp = 1;
					wj = hj, wn = 0, wsum = 0.0f;
				}
				wsum += a + b;
				++wn;
			}
			float r = 0.0f, l = 0.0f;
			if (cnt_h & 0x0100) r += a * ka;
			if (cnt_h & 0x0200) l += a * ka;
			if (cnt_h & 0x1000) r += b * kb;
			if (cnt_h & 0x2000) l += b * kb;
			int16_t *o = out + 2 * (base + j);
			const int32_t vr = o[0] + (int32_t) r, vl = o[1] + (int32_t) l;
			o[0] = (int16_t) (vr > 32767 ? 32767 : vr < -32768 ? -32768 : vr);
			o[1] = (int16_t) (vl > 32767 ? 32767 : vl < -32768 ? -32768 : vl);
		}
	}
	if (L && idx0 + n == m->out_spf) {   /* the plan's last sample: store what's left */
		if (wp) ring[hbase + wj - 1] = wpend;
		ring[hbase + wj] = mp2k_rev_q(wsum, wn);
		wp = 0, wn = 0, wsum = 0.0f;
	}
	pl->wj = (uint16_t) wj;
	pl->wn = (uint16_t) wn;
	pl->wsum = wsum;
	pl->wpend = wpend;
	pl->wp = (uint8_t) wp;
}

/* One output frame (n = out_spf samples) ADDED into buf ((right, left)
 * pairs, as apu.buf), at the APU's DirectSound levels and routing: the end of
 * the plan before last, then the start of the last one (MP2K_LAG_PER_MILLE). */
static void gba_mp2k_render(gba_mp2k_t *m, const gba_t *g, int16_t *buf, uint32_t n) {
	if (!m->rev || n != m->out_spf) return;
	const uint16_t cnt_h = gba_io16(g, REG_SOUNDCNT_H);
	if (!((gba_io16(g, REG_SOUNDCNT_X) >> 7) & 1)) return;
	/* the APU's level for a FIFO byte v: v * (16 or 8) / 4 * 48 (gba_apu.c) */
	const float ka = (cnt_h & 4) ? 192.0f : 96.0f, kb = (cnt_h & 8) ? 192.0f : 96.0f;
	const uint32_t lag = n * MP2K_LAG_PER_MILLE / 1000;
	mp2k_part(m, g->rom_map, &m->plan[m->newest ^ 1], n - lag, lag, buf, ka, kb, cnt_h);
	mp2k_part(m, g->rom_map, &m->plan[m->newest], 0, n - lag, buf + 2 * lag, ka, kb, cnt_h);
}

#endif

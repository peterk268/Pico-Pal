/* Emerald ".pp" image. In-house code (GPLv3). See gba_pp.h. */
#include "gba_pp.h"
#include "gba.h"   /* GBA_HOT, GBA_IRQ_RET_OFF */
#include <stdlib.h>
#include <string.h>

#define HASH(key, mask) ((((key) * 0x9E3779B1u) >> 12) & (mask))   /* = gba_rt_m33.S */
#define ALIGN16(x) (((x) + 15u) & ~15u)

/* CRC-32 (IEEE, reflected), four bits at a time: a 64-byte table in flash
 * instead of 1 KB of RAM, ~4x the bitwise loop's speed */
static const uint32_t crc_nib[16] = {
	0x00000000u, 0x1DB71064u, 0x3B6E20C8u, 0x26D930ACu, 0x76DC4190u, 0x6B6B51F4u, 0x4DB26158u, 0x5005713Cu,
	0xEDB88320u, 0xF00F9344u, 0xD6D6A3E8u, 0xCB61B38Cu, 0x9B64C2B0u, 0x86D3D2D4u, 0xA00AE278u, 0xBDBDF21Cu,
};

uint32_t gba_pp_crc32(uint32_t crc, const void *p, uint32_t len) {
	const uint8_t *b = p;
	crc = ~crc;
	while (len--) {
		crc ^= *b++;
		crc = (crc >> 4) ^ crc_nib[crc & 15];
		crc = (crc >> 4) ^ crc_nib[crc & 15];
	}
	return ~crc;
}

_Static_assert(sizeof(gba_pp_hdr_t) <= GBA_PP_HDR, "the header fits its 512 bytes");

uint32_t gba_pp_code_off(uint32_t blob_len) { return GBA_PP_HDR + ALIGN16(blob_len); }

/* every translated halfword the image indexes: allowed entries (dispatch
 * targets) and checkpoint-only ones (where the interpreter may hand over: its
 * checkpoints, and the resume points after INTERP stubs). All are block
 * starts, which gba_rec_lookup knows even when the code was streamed. */
static void each_entry(const gba_rec_t *rec, void (*fn)(void *, uint32_t, uint32_t), void *arg) {
	for (int si = 0; si < rec->nseg; ++si) {
		const gba_rec_seg_t *s = &rec->seg[si];
		uint32_t n = (s->hi - s->lo) >> 1;
		for (uint32_t i = 0; i < n; ++i) {
			unsigned b = gba_rec_bits(s, i);
			if (!(b & REC_B_MAPPED) || !(b & (REC_B_ALLOWED | REC_B_CKPT | REC_B_RESUME))) continue;
			uint32_t pc_t = (s->lo + 2 * i) | ((b & REC_B_THUMB) ? 1u : 0u);
			uint32_t host = gba_rec_lookup(rec, pc_t);   /* 0 for a BL suffix or a misaligned ARM pc */
			if (host) fn(arg, (b & REC_B_ALLOWED) ? pc_t : pc_t | GBA_PP_CKPT_ONLY, host);
		}
	}
}

typedef struct { uint32_t n, n_ckpt; } count_t;
static void count_fn(void *arg, uint32_t key, uint32_t host) {
	count_t *c = arg;
	(void) host;
	++c->n;
	if (key & GBA_PP_CKPT_ONLY) ++c->n_ckpt;
}

typedef struct { uint32_t *t, mask; } fill_t;
static void fill_fn(void *arg, uint32_t key, uint32_t host) {
	fill_t *f = arg;
	uint32_t i = HASH(key, f->mask);
	while (f->t[2 * i]) i = (i + 1) & f->mask;
	f->t[2 * i] = key;
	f->t[2 * i + 1] = host | 1;
}

/* ---------------------------------------------------------------- the stream */
static void put(gba_pp_out_t *o, const void *p, uint32_t n) {
	if (o->fail || !n) return;
	o->crc = gba_pp_crc32(o->crc, p, n);
	if (o->write(o->arg, o->at, p, n)) o->fail = 1;
	o->at += n;
}
static void pad_to(gba_pp_out_t *o, uint32_t to) {
	static const uint8_t zero[16];
	while (o->at < to && !o->fail) put(o, zero, to - o->at < 16 ? to - o->at : 16);
}
/* gba_rec_t.out: the code, as it's translated */
static int put_code(void *arg, const uint8_t *p, uint32_t n) {
	gba_pp_out_t *o = arg;
	put(o, p, n);
	return o->fail;
}

/* The start: the helper blob, then zeros to where the code goes */
static void stream_begin(gba_pp_out_t *o, const gba_pp_in_t *in) {
	o->at = GBA_PP_HDR;
	o->crc = 0;
	o->fail = 0;
	put(o, in->blob, in->blob_len);
	pad_to(o, gba_pp_code_off(in->blob_len));
}

/* After the code: the dispatch hash and the checkpoint bitmaps, then *h */
static int stream_finish(gba_pp_out_t *o, const gba_rec_t *rec, const gba_pp_in_t *in, gba_pp_hdr_t *h) {
	uint32_t code_off = gba_pp_code_off(in->blob_len);
	if (o->fail || o->at != code_off + rec->size || rec->nseg > REC_MAX_SEG) return -1;
	count_t cnt = { 0, 0 };
	each_entry(rec, count_fn, &cnt);
	uint32_t slots = 1024;
	while (slots * 3 < cnt.n * 4) slots *= 2;   /* at most 75% full */

	uint32_t disp_off = ALIGN16(code_off + rec->size);
	pad_to(o, disp_off);
	uint32_t *t = calloc(slots, 8);
	if (!t) return -1;
	fill_t f = { t, slots - 1 };
	each_entry(rec, fill_fn, &f);
	put(o, t, slots * 8);
	free(t);

	uint32_t ckpt_off[REC_MAX_SEG];
	for (int si = 0; si < rec->nseg; ++si) {
		const gba_rec_seg_t *s = &rec->seg[si];
		uint32_t n = (s->hi - s->lo) >> 1, nbytes = (n + 7) / 8;
		uint8_t buf[256];
		ckpt_off[si] = o->at;
		for (uint32_t at = 0; at < nbytes; at += sizeof buf) {
			uint32_t m = nbytes - at < sizeof buf ? nbytes - at : (uint32_t) sizeof buf;
			memset(buf, 0, m);
			for (uint32_t i = at * 8; i < (at + m) * 8 && i < n; ++i) {
				if (gba_rec_bits(s, i) & REC_B_CKPT) buf[(i >> 3) - at] |= (uint8_t) (1u << (i & 7));
			}
			put(o, buf, m);
		}
		pad_to(o, ALIGN16(o->at));
	}
	if (o->fail) return -1;

	memset(h, 0, sizeof(*h));
	h->magic = GBA_PP_MAGIC;
	h->version = GBA_PP_VERSION;
	h->hdr_size = GBA_PP_HDR;
	h->total_size = o->at;
	h->base = in->base;
	memcpy(h->rom_sha1, in->rom_sha1, 20);
	h->recipe_crc = in->recipe_crc;
	h->blob_crc = gba_pp_crc32(0, in->blob, in->blob_len);
	h->blob_off = GBA_PP_HDR;
	h->blob_len = in->blob_len;
	h->code_off = code_off;
	h->code_len = rec->size;
	h->disp_off = disp_off;
	h->disp_slots = slots;
	h->idle_pc = rec->idle_pc;
	h->twait_pc = rec->twait_pc;
	h->fprog_pc = rec->fprog_pc;
	h->mix_pc = rec->mix_pc;
	h->irq_pc = rec->irq_ret_pc ? rec->irq_ret_pc - GBA_IRQ_RET_OFF : 0;
	h->nseg = (uint32_t) rec->nseg;
	for (int i = 0; i < rec->nseg; ++i) {
		h->seg[i].lo = rec->seg[i].lo;
		h->seg[i].hi = rec->seg[i].hi;
		h->seg[i].ckpt_off = ckpt_off[i];
	}
	memcpy(h->rom_len, in->rom_len, sizeof(h->rom_len));
	memcpy(h->rom_fill, in->rom_fill, sizeof(h->rom_fill));
	h->zero_len = in->zero_len;
	h->n_allowed = cnt.n - cnt.n_ckpt;
	h->n_ckpt_only = cnt.n_ckpt;
	h->crc = o->crc;
	return 0;
}

int gba_pp_translate(const gba_recipe_t *rc, const uint8_t *rom, uint32_t rom_len, const gba_pp_in_t *in,
                     gba_pp_out_t *o, void (*free_rom)(void *arg), void *free_arg, gba_pp_hdr_t *hdr) {
	gba_rec_t rec;
	memset(&rec, 0, sizeof(rec));
	rec.rom = rom;
	rec.rom_size = rom_len;
	rec.rc = rc;
	/* linked for the image: the helpers in its blob (whose first words are
	 * their offsets, gba_rt_table), the code after them */
	if (in->blob_len < 4u * REC_H_COUNT) {
		if (free_rom) free_rom(free_arg);
		return -1;
	}
	rec.host_base = in->base + gba_pp_code_off(in->blob_len);
	for (int h = 0; h < REC_H_COUNT; ++h) {
		uint32_t off;
		memcpy(&off, in->blob + 4 * h, 4);
		rec.helper[h] = in->base + GBA_PP_HDR + off;
	}
	rec.idle_pc = in->idle_pc;
	rec.twait_pc = in->twait_pc;
	rec.fprog_pc = in->fprog_pc;
	rec.mix_pc = in->mix_pc;
	rec.irq_ret_pc = in->irq_pc ? in->irq_pc + GBA_IRQ_RET_OFF : 0;
	rec.out = put_code;
	rec.out_arg = o;
	rec.progress = o->progress;
	rec.progress_arg = o->progress_arg;
	stream_begin(o, in);
	int r = o->fail || gba_rec_translate(&rec);
	if (free_rom) free_rom(free_arg);
	if (!r) r = stream_finish(o, &rec, in, hdr);
	gba_rec_free(&rec);
	return r ? -1 : 0;
}

/* ---------------------------------------------------------------- in memory */
typedef struct { uint8_t *img; uint32_t cap; } mem_t;
static int mem_write(void *arg, uint32_t at, const uint8_t *p, uint32_t n) {
	mem_t *m = arg;
	if (at + n > m->cap) {
		uint32_t cap = m->cap ? m->cap : (1u << 20);
		while (at + n > cap) cap *= 2;
		uint8_t *q = realloc(m->img, cap);
		if (!q) return -1;
		memset(q + m->cap, 0, cap - m->cap);
		m->img = q;
		m->cap = cap;
	}
	memcpy(m->img + at, p, n);
	return 0;
}

uint8_t *gba_pp_build(const gba_rec_t *rec, const uint8_t *blob, uint32_t blob_len, uint32_t base,
                      const uint8_t rom_sha1[20], uint32_t recipe_crc, const uint32_t rom_len[16],
                      const uint8_t rom_fill[16], uint32_t zero_len, uint32_t *out_len) {
	if (rec->host_base != base + gba_pp_code_off(blob_len) || rec->out) return NULL;
	gba_pp_in_t in;
	memset(&in, 0, sizeof(in));
	in.base = base;
	in.blob = blob;
	in.blob_len = blob_len;
	memcpy(in.rom_sha1, rom_sha1, 20);
	in.recipe_crc = recipe_crc;
	memcpy(in.rom_len, rom_len, sizeof(in.rom_len));
	memcpy(in.rom_fill, rom_fill, sizeof(in.rom_fill));
	in.zero_len = zero_len;
	mem_t m = { NULL, 0 };
	gba_pp_out_t o = { .write = mem_write, .arg = &m };
	gba_pp_hdr_t h;
	stream_begin(&o, &in);
	put(&o, rec->code, rec->size);
	if (stream_finish(&o, rec, &in, &h) || mem_write(&m, 0, (const uint8_t *) &h, sizeof(h))) {
		free(m.img);
		return NULL;
	}
	*out_len = h.total_size;
	return m.img;
}

const gba_pp_hdr_t *gba_pp_check(const uint8_t *img, uint32_t len, int check_crc) {
	const gba_pp_hdr_t *h = (const gba_pp_hdr_t *) (const void *) img;
	if (len < GBA_PP_HDR || h->magic != GBA_PP_MAGIC || h->version != GBA_PP_VERSION || h->hdr_size != GBA_PP_HDR ||
	    h->total_size > len || h->nseg > REC_MAX_SEG || (h->disp_slots & (h->disp_slots - 1)) ||
	    h->disp_off + h->disp_slots * 8 > h->total_size || h->code_off + h->code_len > h->total_size) {
		return NULL;
	}
	for (uint32_t i = 0; i < h->nseg; ++i) {
		if (h->seg[i].hi < h->seg[i].lo || h->seg[i].ckpt_off + (((h->seg[i].hi - h->seg[i].lo) >> 1) + 7) / 8 > h->total_size) {
			return NULL;
		}
	}
	if (check_crc && gba_pp_crc32(0, img + GBA_PP_HDR, h->total_size - GBA_PP_HDR) != h->crc) return NULL;
	return h;
}

static uint32_t GBA_HOT(probe)(const uint32_t *t, uint32_t mask, uint32_t key) {
	for (uint32_t i = HASH(key, mask);; i = (i + 1) & mask) {
		if (t[2 * i] == key) return t[2 * i + 1];
		if (!t[2 * i]) return 0;
	}
}

/* The hash is 1 MB in flash: a lookup there is a cache miss or two, and the
 * runtime asks for the same few entry points every frame (IRQ handlers, the
 * code after an IRQ returns). A small direct-mapped cache of answers, misses
 * included; transparent, so nothing else changes. */
#define LK_N 128
static const uint8_t *lk_img GBA_BSS(lk_img);   /* zeroed with the slice each session: the cache starts over */
static uint32_t lk_key[LK_N] GBA_BSS(lk_key), lk_val[LK_N] GBA_BSS(lk_val);

uint32_t GBA_HOT(gba_pp_lookup)(const gba_pp_hdr_t *h, const uint8_t *img, uint32_t pc_t) {
	if (!(pc_t & 1)) pc_t &= ~3u;
	if (img != lk_img) {   /* another image: start over (0xFFFFFFFF is never a pc_t) */
		memset(lk_key, 0xFF, sizeof(lk_key));
		lk_img = img;
	}
	uint32_t k = ((pc_t >> 1) ^ (pc_t >> 8)) & (LK_N - 1);
	if (lk_key[k] == pc_t) return lk_val[k];
	const uint32_t *t = (const uint32_t *) (const void *) (img + h->disp_off);
	uint32_t host = probe(t, h->disp_slots - 1, pc_t);
	if (!host) host = probe(t, h->disp_slots - 1, pc_t | GBA_PP_CKPT_ONLY);
	lk_key[k] = pc_t;
	lk_val[k] = host;
	return host;
}

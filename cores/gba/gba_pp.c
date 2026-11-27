/* Emerald ".pp" image. In-house code (GPLv3). See gba_pp.h. */
#include "gba_pp.h"
#include "gba.h"   /* GBA_HOT */
#include <stdlib.h>
#include <string.h>

#define HASH(key, mask) ((((key) * 0x9E3779B1u) >> 12) & (mask))   /* = gba_rt_m33.S */
#define ALIGN16(x) (((x) + 15u) & ~15u)

uint32_t gba_pp_crc32(uint32_t crc, const void *p, uint32_t len) {
	const uint8_t *b = p;
	crc = ~crc;
	while (len--) {
		crc ^= *b++;
		for (int k = 0; k < 8; ++k) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1)));
	}
	return ~crc;
}

_Static_assert(sizeof(gba_pp_hdr_t) <= GBA_PP_HDR, "the header fits its 512 bytes");

uint32_t gba_pp_code_off(uint32_t blob_len) { return GBA_PP_HDR + ALIGN16(blob_len); }

/* every translated halfword the image indexes: allowed entries (dispatch
 * targets) and checkpoint-only ones (where the interpreter may hand over: its
 * checkpoints, and the resume points after INTERP stubs) */
static void each_entry(const gba_rec_t *rec, void (*fn)(void *, uint32_t, uint32_t), void *arg) {
	for (int si = 0; si < rec->nseg; ++si) {
		const gba_rec_seg_t *s = &rec->seg[si];
		uint32_t n = (s->hi - s->lo) >> 1;
		for (uint32_t i = 0; i < n; ++i) {
			int allowed = (s->allowed[i >> 3] >> (i & 7)) & 1, ckpt = (s->ckpt[i >> 3] >> (i & 7)) & 1;
			int resume = s->resume && ((s->resume[i >> 3] >> (i & 7)) & 1);
			if (!s->map[i] || !(allowed || ckpt || resume)) continue;
			uint32_t pc_t = (s->lo + 2 * i) | ((s->thumb[i >> 3] >> (i & 7)) & 1);
			uint32_t host = gba_rec_lookup(rec, pc_t);   /* 0 for a BL suffix or a misaligned ARM pc */
			if (host) fn(arg, allowed ? pc_t : pc_t | GBA_PP_CKPT_ONLY, host);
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

uint8_t *gba_pp_build(const gba_rec_t *rec, const uint8_t *blob, uint32_t blob_len, uint32_t base,
                      const uint8_t rom_sha1[20], uint32_t recipe_crc, const uint32_t rom_len[16],
                      const uint8_t rom_fill[16], uint32_t zero_len, uint32_t *out_len) {
	uint32_t code_off = gba_pp_code_off(blob_len);
	if (rec->host_base != base + code_off || rec->nseg > REC_MAX_SEG) return NULL;
	count_t cnt = { 0, 0 };
	each_entry(rec, count_fn, &cnt);
	uint32_t slots = 1024;
	while (slots * 3 < cnt.n * 4) slots *= 2;   /* at most 75% full */

	uint32_t disp_off = ALIGN16(code_off + rec->size), at = disp_off + slots * 8;
	uint32_t ckpt_off[REC_MAX_SEG];
	for (int i = 0; i < rec->nseg; ++i) {
		ckpt_off[i] = at;
		at = ALIGN16(at + (((rec->seg[i].hi - rec->seg[i].lo) >> 1) + 7) / 8);
	}
	uint8_t *img = calloc(1, at);
	if (!img) return NULL;
	memcpy(img + GBA_PP_HDR, blob, blob_len);
	memcpy(img + code_off, rec->code, rec->size);
	fill_t f = { (uint32_t *) (void *) (img + disp_off), slots - 1 };
	each_entry(rec, fill_fn, &f);
	for (int i = 0; i < rec->nseg; ++i) {
		memcpy(img + ckpt_off[i], rec->seg[i].ckpt, (((rec->seg[i].hi - rec->seg[i].lo) >> 1) + 7) / 8);
	}

	gba_pp_hdr_t h;
	memset(&h, 0, sizeof(h));
	h.magic = GBA_PP_MAGIC;
	h.version = GBA_PP_VERSION;
	h.hdr_size = GBA_PP_HDR;
	h.total_size = at;
	h.base = base;
	memcpy(h.rom_sha1, rom_sha1, 20);
	h.recipe_crc = recipe_crc;
	h.blob_crc = gba_pp_crc32(0, blob, blob_len);
	h.blob_off = GBA_PP_HDR;
	h.blob_len = blob_len;
	h.code_off = code_off;
	h.code_len = rec->size;
	h.disp_off = disp_off;
	h.disp_slots = slots;
	h.idle_pc = rec->idle_pc;
	h.twait_pc = rec->twait_pc;
	h.fprog_pc = rec->fprog_pc;
	h.mix_pc = rec->mix_pc;
	h.irq_pc = rec->irq_ret_pc ? rec->irq_ret_pc - GBA_IRQ_RET_OFF : 0;
	h.nseg = (uint32_t) rec->nseg;
	for (int i = 0; i < rec->nseg; ++i) {
		h.seg[i].lo = rec->seg[i].lo;
		h.seg[i].hi = rec->seg[i].hi;
		h.seg[i].ckpt_off = ckpt_off[i];
	}
	memcpy(h.rom_len, rom_len, sizeof(h.rom_len));
	memcpy(h.rom_fill, rom_fill, sizeof(h.rom_fill));
	h.zero_len = zero_len;
	h.n_allowed = cnt.n - cnt.n_ckpt;
	h.n_ckpt_only = cnt.n_ckpt;
	h.crc = gba_pp_crc32(0, img + GBA_PP_HDR, at - GBA_PP_HDR);
	memcpy(img, &h, sizeof(h));
	*out_len = at;
	return img;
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

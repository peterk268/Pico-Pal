/* Emerald recipe (PPRC v1) reader. In-house code (GPLv3). See gba_recipe.h. */
#include "gba_recipe.h"
#include <stdlib.h>
#include <string.h>

static uint32_t rd32(const uint8_t *p) {
	return (uint32_t) p[0] | ((uint32_t) p[1] << 8) | ((uint32_t) p[2] << 16) | ((uint32_t) p[3] << 24);
}

static uint32_t uleb(const uint8_t *p, uint32_t len, uint32_t *i) {
	uint32_t v = 0;
	int shift = 0;
	while (*i < len) {
		uint8_t b = p[(*i)++];
		v |= (uint32_t) (b & 0x7F) << shift;
		shift += 7;
		if (!(b & 0x80)) break;
	}
	return v;
}

static int cmp_u32(const void *a, const void *b) {
	uint32_t x = *(const uint32_t *) a, y = *(const uint32_t *) b;
	return x < y ? -1 : x > y;
}

static void add_list(uint32_t **dst, uint32_t *n, const uint8_t *p, uint32_t len, uint32_t count) {
	*dst = realloc(*dst, (*n + count) * sizeof(uint32_t));
	uint32_t i = 0, prev = 0;
	for (uint32_t k = 0; k < count; ++k) {
		prev += uleb(p, len, &i);
		(*dst)[(*n)++] = prev;
	}
}

int gba_recipe_parse(gba_recipe_t *rc, const uint8_t *blob, uint32_t len) {
	memset(rc, 0, sizeof(*rc));
	if (len < 32 || memcmp(blob, "PPRC", 4) || (blob[4] | (blob[5] << 8)) != 1) {
		return -1;
	}
	uint32_t nsec = blob[6] | (blob[7] << 8);
	memcpy(rc->sha1, blob + 8, 20);
	rc->used_end = rd32(blob + 28);
	uint32_t off = 32;
	for (uint32_t s = 0; s < nsec; ++s) {
		if (off + 12 > len) return -1;
		const uint8_t *tag = blob + off;
		uint32_t count = rd32(blob + off + 4), plen = rd32(blob + off + 8);
		const uint8_t *p = blob + off + 12;
		if (off + 12 + plen > len) return -1;
		off += 12 + plen;
		if (!memcmp(tag, "CODE", 4)) {
			rc->code = calloc(count, sizeof(*rc->code));
			rc->n_code = count;
			uint32_t i = 0, prev = 0;
			for (uint32_t k = 0; k < count; ++k) {
				prev += uleb(p, plen, &i);
				uint32_t n = uleb(p, plen, &i);
				rc->code[k].start = prev & ~1u;
				rc->code[k].end = (prev & ~1u) + n;
				rc->code[k].thumb = prev & 1;
			}
		} else if (!memcmp(tag, "FUNC", 4)) {
			add_list(&rc->funcs, &rc->n_funcs, p, plen, count);
			add_list(&rc->entries, &rc->n_entries, p, plen, count);
		} else if (!memcmp(tag, "FPTR", 4) || !memcmp(tag, "JTAB", 4) || !memcmp(tag, "XMOD", 4) ||
		           !memcmp(tag, "HWEN", 4)) {
			add_list(&rc->entries, &rc->n_entries, p, plen, count);
		} else if (!memcmp(tag, "COPY", 4)) {
			rc->copies = calloc(count, sizeof(*rc->copies));
			rc->n_copies = count;
			for (uint32_t k = 0; k < count; ++k) {
				rc->copies[k].src = rd32(p + 12 * k);
				rc->copies[k].dst = rd32(p + 12 * k + 4);
				rc->copies[k].len = rd32(p + 12 * k + 8);
			}
		} else if (!memcmp(tag, "PICS", 4)) {
			rc->pics = calloc(count, sizeof(*rc->pics));
			rc->n_pics = count;
			for (uint32_t k = 0; k < count; ++k) {
				rc->pics[k].entry = rd32(p + 8 * k);
				rc->pics[k].len = rd32(p + 8 * k + 4);
			}
		}
	}
	qsort(rc->entries, rc->n_entries, sizeof(uint32_t), cmp_u32);
	uint32_t w = 0;
	for (uint32_t r = 0; r < rc->n_entries; ++r) {
		if (!w || rc->entries[w - 1] != rc->entries[r]) rc->entries[w++] = rc->entries[r];
	}
	rc->n_entries = w;
	return rc->n_code ? 0 : -1;
}

int gba_recipe_is_entry(const gba_recipe_t *rc, uint32_t a) {
	uint32_t lo = 0, hi = rc->n_entries;
	while (lo < hi) {
		uint32_t mid = (lo + hi) / 2;
		if (rc->entries[mid] < a) lo = mid + 1;
		else hi = mid;
	}
	return lo < rc->n_entries && rc->entries[lo] == a;
}

void gba_recipe_free(gba_recipe_t *rc) {
	free(rc->code);
	free(rc->entries);
	free(rc->funcs);
	free(rc->copies);
	free(rc->pics);
	memset(rc, 0, sizeof(*rc));
}

/* Emerald recipe (PPRC v1) reader. In-house code (GPLv3).
 * Format: tools/gba_recipe/gen_recipe.py. Addresses and flags only; all
 * address lists hold addr|1 for Thumb. */
#ifndef GBA_RECIPE_H
#define GBA_RECIPE_H

#include <stdint.h>

typedef struct { uint32_t start, end; uint8_t thumb; } gba_rc_range_t;
typedef struct { uint32_t src, dst, len; } gba_rc_copy_t;
typedef struct { uint32_t entry, len; } gba_rc_pic_t;

typedef struct {
	uint8_t sha1[20];
	uint32_t used_end;
	gba_rc_range_t *code; uint32_t n_code;
	uint32_t *entries; uint32_t n_entries;   /* FUNC+FPTR+JTAB+XMOD+HWEN, sorted, unique */
	uint32_t *funcs; uint32_t n_funcs;       /* FUNC only, sorted */
	gba_rc_copy_t *copies; uint32_t n_copies;
	gba_rc_pic_t *pics; uint32_t n_pics;
} gba_recipe_t;

/* 0 on success; frees nothing on failure (host tool). */
int gba_recipe_parse(gba_recipe_t *rc, const uint8_t *blob, uint32_t len);
int gba_recipe_is_entry(const gba_recipe_t *rc, uint32_t addr_mode);
void gba_recipe_free(gba_recipe_t *rc);

#endif

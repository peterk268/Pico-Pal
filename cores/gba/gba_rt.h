/* Emerald device runtime: runs the recompiled code (gba_rec.c) with the
 * assembly helpers (gba_rt_m33.S), alternating with the interpreter in
 * checkpoint mode. In-house code (GPLv3). docs/gba-emerald.md section 11.
 *
 * The same C runs on the device (exec = gba_rt_enter) and in the host tests
 * (exec = the assembly blob inside Unicorn), so the host gate covers it.
 */
#ifndef GBA_RT_H
#define GBA_RT_H

#include "gba.h"
#include "gba_rec.h"
#include "gba_pp.h"

/* gba_rt_table[] entry indices after the REC_H_* helpers */
enum { GBA_RT_ENTER = REC_H_COUNT, GBA_RT_SLOW_TRAP, GBA_RT_STOP, GBA_RT_TABLE_N };

/* runs native code from host_pc | 1 until it exits (state in/out via ctx) */
typedef void (*gba_rt_exec_fn)(gba_rec_ctx_t *ctx, uint32_t host_pc);

/* addresses as the native code sees them (identity on the device) */
typedef struct {
	uint32_t ctx;            /* the context itself (its page tables) */
	uint32_t g;              /* the gba_t (IWRAM, palette, OAM) */
	uint32_t ewram[GBA_EWRAM_PAGES];  /* each EWRAM page (g->ewram order) */
	uint32_t vram;           /* g->vram */
	uint32_t rom_chunk[16];  /* each ROM chunk's stored bytes (g->rom_map order; a multiple of 64 KB).
	                          * Chunk 0 must be writable: the cart GPIO port reads from it */
	uint32_t zero, ff;       /* one 64 KB page of 0x00 / of 0xFF for chunk tails of that fill; 0 = none */
	uint32_t slow;           /* ctx->slow */
} gba_rt_addrs_t;
/* a chunk tail with this fill needs a.zero / a.ff (gba_rt_rom_layout's output) */
static inline int gba_rt_rom_needs_fill(const uint32_t len[16], const uint8_t fill[16], uint8_t f) {
	for (int c = 0; c < 16; ++c) {
		if (len[c] < GBA_ROM_CHUNK && fill[c] == f) return 1;
	}
	return 0;
}

typedef struct {
	gba_t *g;
	const gba_pp_hdr_t *pp;      /* the image (host pointer; it runs at pp->base) */
	const uint8_t *img;
	gba_rec_ctx_t *ctx;
	gba_rt_exec_fn exec;
	uint8_t *rom_view;           /* ROM chunk 0 (writable), when native loads read it */
	uint16_t gpio_orig[3];       /* ROM halfwords at 0xC4/C6/C8 */
	struct {
		uint64_t entries, exits[5], slow;
		uint64_t tpeek;      /* I/O on gba_rt_slow's fast paths: timer counts, VCOUNT, plain PPU registers */
	} st;
	uint32_t miss_pc[64], miss_n[64];
	int n_miss;
} gba_rt_t;

/* stored length of each 1 MB ROM chunk (its tail of one repeated byte, the
 * fill, dropped, rounded up to whole 64 KB pages) and the size of the zero page
 * that tails of 0x00 read from (64 KB, or 0 when no chunk needs it) */
uint32_t gba_rt_rom_layout(const uint8_t *rom, uint32_t size, uint32_t len[16], uint8_t fill[16]);

/* The same, for a ROM read in pieces (the device reads it from the card once,
 * for the SHA-1, the translator and this): feed every byte in order, any piece
 * size, then _end gives what gba_rt_rom_layout gives for the whole. */
typedef struct {
	uint32_t pos;            /* bytes fed */
	uint32_t run_start;      /* within the current chunk: where its trailing run of one byte starts */
	uint8_t run_byte;
	uint32_t len[16];
	uint8_t fill[16];
} gba_rt_layout_t;
void gba_rt_layout_init(gba_rt_layout_t *t);
void gba_rt_layout_feed(gba_rt_layout_t *t, const uint8_t *p, uint32_t n);
uint32_t gba_rt_layout_end(gba_rt_layout_t *t, uint32_t len[16], uint8_t fill[16]);

/* run address of a gba_rt_table entry (GBA_RT_* or REC_H_*) in the image */
uint32_t gba_rt_entry(const gba_pp_hdr_t *pp, const uint8_t *img, int idx);

/* img: a checked image (gba_pp_check) whose bytes run at pp->base; ctx must
 * already be at its native address; g->rom_map must describe the same chunks
 * as a->rom_chunk */
void gba_rt_init(gba_rt_t *rt, gba_t *g, const uint8_t *img, gba_rec_ctx_t *ctx, const gba_rt_addrs_t *a,
                 gba_rt_exec_fn exec);
/* hook into g (again after gba_reset, which clears the hooks) */
void gba_rt_attach(gba_rt_t *rt, gba_t *g);

/* the slow path the helpers call through ctx->slow */
uint32_t gba_rt_slow(gba_rec_ctx_t *c, uint32_t op, uint32_t a, uint32_t v);

/* gba_rt_m33.S */
extern const uint32_t gba_rt_table[];
void gba_rt_enter(gba_rec_ctx_t *ctx, uint32_t host_pc);

#endif

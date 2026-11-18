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

/* gba_rt_table[] entry indices after the REC_H_* helpers */
enum { GBA_RT_ENTER = REC_H_COUNT, GBA_RT_SLOW_TRAP, GBA_RT_STOP, GBA_RT_TABLE_N };

/* runs native code from host_pc | 1 until it exits (state in/out via ctx) */
typedef void (*gba_rt_exec_fn)(gba_rec_ctx_t *ctx, uint32_t host_pc);

/* addresses as the native code sees them (identity on the device) */
typedef struct {
	uint32_t g;              /* the gba_t (guest RAM, video memory) */
	uint32_t rom_chunk[16];  /* each ROM chunk's stored bytes (g->rom_map order); 0 = slow path.
	                          * Chunk 0 must be writable: the cart GPIO port reads from it */
	uint32_t zero;           /* zero block: chunk tails that read as 0 (0 = slow path) */
	uint32_t zero_len;
	uint32_t disp;           /* dispatch table */
	uint32_t slow;           /* ctx->slow */
} gba_rt_addrs_t;

typedef struct {
	gba_t *g;
	const gba_rec_t *rec;
	gba_rec_ctx_t *ctx;
	gba_rt_exec_fn exec;
	uint8_t *rom_view;           /* ROM chunk 0 (writable), when native loads read it */
	uint16_t gpio_orig[3];       /* ROM halfwords at 0xC4/C6/C8 */
	uint32_t *disp;
	uint32_t disp_n;             /* slots, a power of two */
	struct {
		uint64_t entries, exits[5], slow;
	} st;
	uint32_t miss_pc[64], miss_n[64];
	int n_miss;
} gba_rt_t;

/* dispatch table: slots needed for rec (power of two, 75% full at most),
 * then fill (n * 2 words; key 0 = empty) */
uint32_t gba_rt_dispatch_slots(const gba_rec_t *rec);
void gba_rt_build_dispatch(const gba_rec_t *rec, uint32_t *table, uint32_t slots);

/* stored length of each 1 MB ROM chunk (its tail of one repeated byte, the
 * fill, dropped) and the zero block size the stored layout needs */
uint32_t gba_rt_rom_layout(const uint8_t *rom, uint32_t size, uint32_t len[16], uint8_t fill[16]);

/* ctx and the dispatch table must already be at their native addresses, and
 * g->rom_map must describe the same chunks as a->rom_chunk */
void gba_rt_init(gba_rt_t *rt, gba_t *g, const gba_rec_t *rec, gba_rec_ctx_t *ctx, uint32_t *disp, uint32_t disp_slots,
                 const gba_rt_addrs_t *a, gba_rt_exec_fn exec);
/* hook into g (again after gba_reset, which clears the hooks) */
void gba_rt_attach(gba_rt_t *rt, gba_t *g);

/* the slow path the helpers call through ctx->slow */
uint32_t gba_rt_slow(gba_rec_ctx_t *c, uint32_t op, uint32_t a, uint32_t v);

/* gba_rt_m33.S */
extern const uint32_t gba_rt_table[];
void gba_rt_enter(gba_rec_ctx_t *ctx, uint32_t host_pc);

#endif

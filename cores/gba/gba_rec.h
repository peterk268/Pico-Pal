/* Emerald recompiler: guest ARMv4T (Thumb and ARM) -> host Thumb-2 (Cortex-M33).
 * In-house code (GPLv3). docs/gba-emerald.md section 9.
 *
 * Register convention of the generated code
 *   r0-r7   guest r0-r7 (so most Thumb ALU instructions are copied verbatim)
 *   r8      guest r13 (SP of the current mode)
 *   r9      cycle budget (= gba_t.run_budget while native code runs)
 *   r10     context pointer (gba_rec_ctx_t)
 *   r11/r12 scratch; lr scratch (helpers are called with BL)
 *   APSR    guest NZCV
 * Guest r8-r12 and r14 live in the context.
 *
 * Helpers (host-provided, within BL range of the code; all preserve r0-r10
 * and the flags):
 *   LD*      r12 = guest address           -> r12 = value
 *   ST*      r12 = guest address, r11 = value
 *   SWI      r12 = SWI number, r11 = guest PC after the SWI | 1   (called)
 *   DISPATCH r12 = guest target, bit 0 = Thumb                     (branched to)
 *   EXIT     r12 = guest PC | T, r11 = guest APSR   budget/event at a checkpoint
 *   INTERP   r12 = guest PC | T     hand this instruction to the interpreter
 *
 * Timing: every instruction is charged the interpreter's exact cycle cost,
 * flushed into r9 before anything that can observe it (helpers, branches,
 * block ends); the budget and the event flag are checked only at checkpoints
 * (see gba.h, ckpt_seg). An interpreter run in checkpoint mode and a
 * recompiled run are therefore bit-identical.
 *
 * Segments: one per guest address range. Segment 0 is the ROM code (Thumb
 * and ARM CODE ranges); then one per recipe COPY, translated at its RAM
 * address from the ROM bytes it is copied from.
 */
#ifndef GBA_REC_H
#define GBA_REC_H

#include <stdint.h>
#include "gba_recipe.h"

enum {
	REC_H_LD8, REC_H_LD16R, REC_H_LDS8, REC_H_LDS16, REC_H_LD32R, REC_H_LD32A,
	REC_H_ST8, REC_H_ST16, REC_H_ST32,
	REC_H_SWI, REC_H_DISPATCH, REC_H_EXIT, REC_H_INTERP,
	REC_H_COUNT
};

typedef struct {
	uint32_t r8_12[5];   /* guest r8-r12 */
	uint32_t lr;         /* guest r14 */
	uint32_t event;      /* nonzero: leave native code at the next checkpoint */
	uint32_t scratch;
	uint32_t scratch2;
} gba_rec_ctx_t;

#define REC_CTX_R8       0
#define REC_CTX_LR       20
#define REC_CTX_EVENT    24
#define REC_CTX_SCRATCH  28
#define REC_CTX_SCRATCH2 32

#define REC_MAX_SEG 4

typedef struct {
	uint32_t lo, hi;      /* guest address range */
	uint32_t src;         /* ROM address of the bytes at guest 'lo' */
	uint32_t *map;        /* per halfword: host offset + 1, 0 = none */
	uint8_t *ckpt;        /* bit per halfword: 1 = checkpoint or untranslated */
	uint8_t *allowed;     /* bit per halfword: dispatch may enter here */
	uint8_t *thumb;       /* bit per halfword: the instruction here is Thumb */
} gba_rec_seg_t;

typedef struct {
	/* inputs */
	const uint8_t *rom;
	uint32_t rom_size;
	const gba_recipe_t *rc;
	uint32_t host_base;              /* address code[0] runs at */
	uint32_t helper[REC_H_COUNT];    /* run addresses of the helpers */
	uint32_t idle_pc;                /* handed to the interpreter (idle-loop halt) */

	/* outputs */
	uint8_t *code;
	uint32_t size, cap;
	gba_rec_seg_t seg[REC_MAX_SEG];
	int nseg;

	/* stats */
	uint32_t n_insn, n_arm, n_verbatim, n_blocks, n_ckpt, n_interp, n_stub;
} gba_rec_t;

int gba_rec_translate(gba_rec_t *r);                 /* 0 on success */
/* host address of guest pc|T (bit 0 = Thumb), 0 = not translated in that mode */
uint32_t gba_rec_lookup(const gba_rec_t *r, uint32_t pc_t);
int gba_rec_is_allowed(const gba_rec_t *r, uint32_t pc_t);
void gba_rec_free(gba_rec_t *r);

#endif

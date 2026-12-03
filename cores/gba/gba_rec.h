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
 * except as stated, and the flags; they never touch the context's scratch
 * words, which the generated code keeps live across calls). Helper h lives at
 * helper[h]; the "foldable" ones (*) have 32 entry points 4 bytes apart, and
 * entry k (helper[h] - 4k) first subtracts k cycles from r9: the cycles of the
 * instructions before the call, folded into the call instead of a separate
 * SUBW (code size).
 *   LD* *    r12 = guest address           -> r12 = value
 *   ST* *    r12 = guest address, r11 = value
 *   SWI *    r12 = SWI number, r11 = guest PC after the SWI | 1
 *   CALL *   BL; .word guest LR     sets the guest LR, returns past the word
 *            (a guest BL is: BL call; .word lr; B.W target)
 *   PUSH *   BL; .hword list        Thumb push (bits 0-7 r0-r7, bit 8 lr, bits
 *                                   12-15 n = register count), r8 -= 4n
 *   POP *    BL; .hword list        Thumb pop without pc
 *   POPPC *  BL; .hword list        Thumb pop {.., pc}: then dispatches (no return)
 *   *_B<n> * BL; .hword offset       a load/store at r<n> + offset (n 8 = SP);
 *                                   loads return r12, stores take r11
 *   CHECK    BL; .word guest PC|T   a checkpoint: leaves native code if r9 <= 0
 *            or an event is pending, else returns past the word
 *   DISPATCH r12 = guest target, bit 0 = Thumb                     (branched to)
 *   EXIT     r12 = guest PC | T, r11 = guest APSR   budget/event at a checkpoint
 *   INTERP   r12 = guest PC | T     hand this instruction to the interpreter
 *   SYSREG   r12 = guest PC         an ARM MRS/MSR, run by the interpreter's own
 *            step through the slow path (mode switches bank SP/LR there; all
 *            guest registers and the flags come back from the context); returns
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
	REC_H_SWI, REC_H_CALL, REC_H_PUSH, REC_H_POP, REC_H_POPPC,
	/* base-register forms: BL; .hword offset, address = r<b> + offset (b 0-7
	 * = guest r0-r7, 8 = guest SP): REC_H_BASED + kind * 9 + b, kind in
	 * REC_BK_* order. Last foldable block. */
	REC_H_BASED,
	REC_H_CHECK = REC_H_BASED + 6 * 9, REC_H_DISPATCH, REC_H_EXIT, REC_H_INTERP, REC_H_SYSREG,
	REC_H_COUNT
};
enum { REC_BK_LD8, REC_BK_LD16R, REC_BK_LD32R, REC_BK_ST8, REC_BK_ST16, REC_BK_ST32 };
#define REC_H_FOLDABLE  REC_H_CHECK        /* helpers with cycle-folding entries */
#define REC_FOLD_MAX    31
#define REC_FOLD_MIN    (-2)
/* Folding entry k of helper h (gba_rec_helper_entry): each foldable helper is
 * preceded by a ladder of 31 "subw r9, r9, #1", so entering at helper[h] - 4k
 * subtracts exactly k cycles. Before the ladder, two "addw r9, r9, #1" and a
 * B.W to the helper give k = -1 (helper[h] - 132) and k = -2 (helper[h] - 136):
 * the 2 cycles a not-taken conditional branch hands back. */
#define REC_HELPER_STRIDE 256              /* host hook layout: bytes per helper (entries to -136) */
#define REC_CHECK_SIZE  8                  /* BL check + .word: entering past a checkpoint */

/* One region-table entry (used by the device helpers, gba_rt_m33.S). Every
 * table is indexed by a >> 24 (16 MB regions). omask 0 = take the C slow
 * path; else the address picks a page of the region's page table:
 *   host = ptab[(a >> shift) & pmask] + (a & omask),  sp = shift | pmask << 8
 * Pages: EWRAM 4 KB (each anywhere: the hot ones in SRAM), ROM 64 KB (stored,
 * or the one shared all-0x00 / all-0xFF page), VRAM 32 KB (the fourth is the
 * mirror of the third), IWRAM / palette / OAM a single page. */
typedef struct { uint32_t ptab, omask, sp, spare; } gba_rt_region_t;
#define GBA_RT_ROM_PAGE_BITS 16
#define GBA_RT_ROM_PAGE      (1u << GBA_RT_ROM_PAGE_BITS)

typedef struct {
	uint32_t r8_12[5];   /* 0   guest r8-r12 */
	uint32_t lr;         /* 20  guest r14 */
	uint32_t event;      /* 24  nonzero: leave native code at the next checkpoint */
	uint32_t scratch;    /* 28 */
	uint32_t scratch2;   /* 32 */
	/* used by the device runtime (gba_rt_m33.S + gba_rt.c) */
	uint32_t gr[8];      /* 36  guest r0-r7 while not running native */
	uint32_t sp;         /* 68  guest r13 */
	int32_t  budget;     /* 72  r9 */
	uint32_t flags;      /* 76  guest NZCV */
	uint32_t exit_reason;/* 80 */
	uint32_t exit_pc;    /* 84  guest pc | T */
	uint32_t host_sp;    /* 88 */
	uint32_t g;          /* 92  gba_t * (in the C runtime's address space) */
	uint32_t slow;       /* 96  slow-path handler: gba_rt_slow (device) / hooked trampoline (host) */
	uint32_t disp_table; /* 100 dispatch hash: pairs {guest pc|T, host addr|1}, key 0 = empty */
	uint32_t disp_mask;  /* 104 entries - 1 */
	uint32_t pad;        /* 108 */
	gba_rt_region_t st[16];   /* 112 16/32-bit stores, by a >> 24 */
	gba_rt_region_t st8[16];  /* 368 byte stores, by a >> 24 */
	gba_rt_region_t ld[16];   /* 624 loads, by a >> 24 (saturated: >= 0x10000000 -> 15) */
	/* the page tables the entries point into: host addresses of each page */
	uint32_t pt_ewram[64];    /* 880 */
	uint32_t pt_rom[256];     /* 1136: the 16 MB ROM in 64 KB pages */
	uint32_t pt_iwram, pt_pal, pt_oam, pt_vram[4];   /* 2160 */
} gba_rec_ctx_t;

#define REC_CTX_R8       0
#define REC_CTX_LR       20
#define REC_CTX_EVENT    24
#define REC_CTX_SCRATCH  28
#define REC_CTX_SCRATCH2 32

/* exit reasons (gba_rec_ctx_t.exit_reason) */
enum { REC_EX_NONE, REC_EX_CKPT, REC_EX_MISS, REC_EX_INTERP, REC_EX_SWI };

/* slow-path operations (gba_rt_slow) */
enum { REC_OP_LD8, REC_OP_LD16R, REC_OP_LDS8, REC_OP_LDS16, REC_OP_LD32R, REC_OP_LD32A,
       REC_OP_ST8, REC_OP_ST16, REC_OP_ST32, REC_OP_SWI, REC_OP_PUSH, REC_OP_POP, REC_OP_POPPC, REC_OP_SYSREG };

#define REC_MAX_SEG 4

typedef struct {
	uint32_t lo, hi;      /* guest address range */
	uint32_t src;         /* ROM address of the bytes at guest 'lo' */
	/* always (read them through gba_rec_bits / gba_rec_lookup): */
	uint8_t *flags;       /* per halfword: the translator's own flags */
	uint32_t *bmap;       /* bit per halfword: a block start (every branch target and image entry is one) */
	uint32_t *brank;      /* per 256 halfwords: block starts before them */
	uint32_t *boff;       /* each block start's code offset, in address order */
	uint32_t nblk;
	/* only when the code is kept (gba_rec_t.out NULL: the host tools), else NULL: */
	uint32_t *map;        /* per halfword: host offset + 1, 0 = none */
	uint8_t *ckpt;        /* bit per halfword: 1 = checkpoint or untranslated */
	uint8_t *allowed;     /* bit per halfword: dispatch may enter here */
	uint8_t *thumb;       /* bit per halfword: the instruction here is Thumb */
	uint8_t *resume;      /* bit per halfword: right after an INTERP stub, a block start where the
	                       * interpreter hands back to native code (not a checkpoint: gba.h gba_resume_pc) */
} gba_rec_seg_t;

/* what a halfword is, for the image (gba_rec_bits) */
enum {
	REC_B_CKPT    = 1,   /* the interpreter stops here: a checkpoint, or no native code */
	REC_B_ALLOWED = 2,   /* the dispatcher may enter here */
	REC_B_THUMB   = 4,   /* a Thumb instruction */
	REC_B_RESUME  = 8,   /* native code takes over again here after an INTERP stub */
	REC_B_MAPPED  = 16,  /* has native code */
};

typedef struct {
	/* inputs */
	const uint8_t *rom;
	uint32_t rom_size;
	const gba_recipe_t *rc;
	uint32_t host_base;              /* address code[0] runs at */
	uint32_t helper[REC_H_COUNT];    /* run addresses of the helpers */
	uint32_t idle_pc;                /* handed to the interpreter (idle-loop halt) */
	uint32_t twait_pc;               /* handed to the interpreter (timer wait, gba.h) */
	uint32_t fprog_pc;               /* handed to the interpreter (flash program loop, gba.h) */
	uint32_t mix_pc;                 /* handed to the interpreter (the music mixer, gba.h) */
	uint32_t irq_ret_pc;             /* handed to the interpreter (IntrMain_RetAddr: gba.h irq_pc) */
	/* NULL: keep the code in 'code' (and the full per-halfword map). Else the
	 * code is streamed: each finished piece in order (4 KB, the last one
	 * shorter), nothing kept; nonzero from out stops the translation */
	int (*out)(void *arg, const uint8_t *p, uint32_t n);
	void *out_arg;
	/* optional: how far each pass is (0 = decode, 1 = size, 2 = emit), in code
	 * ranges of the recipe; every 512 ranges and at each pass's start */
	void (*progress)(void *arg, int pass, uint32_t done, uint32_t total);
	void *progress_arg;

	/* outputs */
	uint8_t *code;
	uint32_t size, cap;
	gba_rec_seg_t seg[REC_MAX_SEG];
	int nseg;

	/* stats */
	uint32_t n_insn, n_arm, n_verbatim, n_blocks, n_ckpt, n_interp, n_stub, n_sysreg;
} gba_rec_t;

/* 0 on success; gba_rec_free afterwards either way. ROM bytes are read only
 * below rom_size (reads past it give 0): gba_rec_rom_need() is enough. */
int gba_rec_translate(gba_rec_t *r);
/* how much of the ROM (from 0x08000000) the translation reads: the code
 * ranges plus the reach of a PC-relative literal past their end */
uint32_t gba_rec_rom_need(const gba_recipe_t *rc);
/* host address of guest pc|T (bit 0 = Thumb), 0 = not translated in that mode.
 * Streamed (no full map): block starts only, 0 for any other instruction. */
uint32_t gba_rec_lookup(const gba_rec_t *r, uint32_t pc_t);
/* REC_B_* of halfword i of a segment */
unsigned gba_rec_bits(const gba_rec_seg_t *s, uint32_t i);
/* run address of foldable helper h's entry that first subtracts k cycles */
uint32_t gba_rec_helper_entry(const gba_rec_t *r, int h, int32_t k);
int gba_rec_is_allowed(const gba_rec_t *r, uint32_t pc_t);
void gba_rec_free(gba_rec_t *r);
/* code size by kind of guest instruction, one line per kind (host tools) */
void gba_rec_size_report(const gba_rec_t *r, void (*out)(const char *line));

#endif

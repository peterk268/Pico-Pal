/* Emerald runtime helpers for the recompiled code, Cortex-M33 (Thumb-2).
 * In-house code (GPLv3). docs/gba-emerald.md section 11.
 *
 * The generated code (gba_rec.c) calls these with BL; the register convention
 * and each helper's contract are in gba_rec.h. Everything here preserves the
 * guest flags (APSR NZCV) and guest r0-r10, and never touches the context's
 * scratch words (the generated code keeps those live across calls). Host SP
 * is ours: the generated code never uses it (guest SP lives in r8).
 *
 * Memory: a guest address a selects the entry {ptab, omask, shift | pmask << 8}
 * of a table in the context by USAT(a >> 24, 4) (16 regions; loads, stores and
 * byte stores have a table each). omask 0 = the C slow path (I/O, BIOS, save
 * chip, cart GPIO stores, byte stores to video memory...), else
 * host = ptab[(a >> shift) & pmask] + (a & omask): EWRAM is 4 KB pages that
 * can each live anywhere (hot ones in SRAM), ROM 64 KB pages (stored, or one
 * shared zero / 0xFF page), the VRAM mirror is a repeated page.
 *
 * Position independent (no absolute addresses): the host test tools run this
 * exact blob in Unicorn, the firmware links it. gba_rt_table gives every
 * entry point as an offset from the table.
 */
	.syntax unified
	.cpu cortex-m33
	.thumb

/* gba_rec_ctx_t (gba_rec.h) */
#define C_LR       20
#define C_EVENT    24
#define C_GR       36
#define C_SP       68
#define C_BUDGET   72
#define C_FLAGS    76
#define C_REASON   80
#define C_EXIT_PC  84
#define C_HOST_SP  88
#define C_SLOW     96
#define C_DISP     100
#define C_DISP_MSK 104
#define T_ST       112
#define T_ST8      368
#define T_LD       624

/* exit reasons / slow ops (gba_rec.h) */
#define EX_CKPT    1
#define EX_MISS    2
#define EX_INTERP  3
#define OP_LD8     0
#define OP_LD16R   1
#define OP_LDS8    2
#define OP_LDS16   3
#define OP_LD32R   4
#define OP_LD32A   5
#define OP_ST8     6
#define OP_ST16    7
#define OP_ST32    8
#define OP_SWI     9
#define OP_PUSH    10
#define OP_POP     11
#define OP_POPPC   12
#define OP_SYSREG  13

	.section .text.gba_rt, "ax", %progbits
	.balign 4

/* entry offsets, in REC_H_* order, then enter, the slow trap and the stop pad */
	.global gba_rt_table
gba_rt_table:
	.word h_ld8 - gba_rt_table
	.word h_ld16r - gba_rt_table
	.word h_lds8 - gba_rt_table
	.word h_lds16 - gba_rt_table
	.word h_ld32r - gba_rt_table
	.word h_ld32a - gba_rt_table
	.word h_st8 - gba_rt_table
	.word h_st16 - gba_rt_table
	.word h_st32 - gba_rt_table
	.word h_swi - gba_rt_table
	.word h_call - gba_rt_table
	.word h_push - gba_rt_table
	.word h_pop - gba_rt_table
	.word h_poppc - gba_rt_table
	.irp k, ld8, ld16r, ld32r, st8, st16, st32
	.irp b, 0, 1, 2, 3, 4, 5, 6, 7, 8
	.word h_\k\()_b\b - gba_rt_table
	.endr
	.endr
	.word h_check - gba_rt_table
	.word h_dispatch - gba_rt_table
	.word h_exit - gba_rt_table
	.word h_interp - gba_rt_table
	.word h_sysreg - gba_rt_table
	.word enter - gba_rt_table
	.word slow_trap - gba_rt_table
	.word stop_pad - gba_rt_table

/* before each foldable helper: entry k = helper - 4k runs k of the 31
 * "subw r9, r9, #1"; entries k = -1 / -2 (helper - 132 / - 136) add back */
.macro LADDER
	addw	r9, r9, #1            /* helper - 136: k = -2 */
	addw	r9, r9, #1            /* helper - 132: k = -1 */
	b.w	9f                    /* helper - 128 */
	.rept 31
	subw	r9, r9, #1
	.endr
9:
.endm

/* r12 = guest address -> r1 = host address; clobbers r0, r2, r12.
 * Region with omask 0: branch to \slow (r0-r2 garbage, r12 intact).
 * \run = 1 (push/pop): r11 = the list halfword (n << 12 | registers) and the
 * n words from r12 up must lie in one page, else \slow as well. */
.macro XLATE tab, slow, run=0
	usat	r0, #4, r12, asr #24
	add.w	r0, r10, r0, lsl #4
	ldr.w	r1, [r0, #(\tab + 4)]     /* omask: 0 = slow */
	cbz	r1, \slow
	.if \run
	and.w	r2, r12, r1               /* offset of the first word in its page */
	add.w	r2, r2, r11, lsr #10      /* + 4n (list bits 9-11 are 0) */
	sub.w	r2, r2, #1                /* last byte */
	bic.w	r2, r2, r1
	cbnz	r2, \slow                 /* runs off the end of the page */
	.endif
	ldr.w	r2, [r0, #(\tab + 8)]     /* shift | pmask << 8 */
	and.w	r1, r1, r12               /* offset in the page */
	lsr.w	r12, r12, r2              /* a >> shift (LSR uses r2's low byte) */
	and.w	r12, r12, r2, lsr #8      /* page index */
	ldr.w	r2, [r0, #\tab]           /* page table */
	ldr.w	r12, [r2, r12, lsl #2]    /* page base */
	add.w	r1, r1, r12
.endm

/* C slow path: gba_rt_slow(ctx, op, a = r12, v = r11) via slow_call. On entry
 * the host stack holds guest r0-r2 (when \popped) above the return address
 * into the generated code; afterwards only that return address is left. */
.macro SLOW op, popped=1
	.if \popped
	pop	{r0, r1, r2}
	.endif
	str.w	r0, [r10, #C_GR]
	str.w	r1, [r10, #(C_GR + 4)]
	str.w	r2, [r10, #(C_GR + 8)]
	str.w	r3, [r10, #(C_GR + 12)]
	mov	r2, r12
	mov	r3, r11
	movw	r1, #\op
	bl	slow_call
.endm

/* ------------------------------------------------------------ loads and stores
 * One macro per access kind: r1 = host address in, loads leave r12 = value,
 * stores write r11. */
.macro BODY kind
	.ifc \kind, ld8
	ldrb.w	r12, [r1]
	.endif
	.ifc \kind, ld16r
	bic.w	r2, r1, #1
	ldrh.w	r12, [r2]
	and.w	r1, r1, #1
	lsl.w	r1, r1, #3
	ror.w	r12, r12, r1          /* odd address: rotated */
	.endif
	.ifc \kind, lds8
	ldrsb.w	r12, [r1]
	.endif
	.ifc \kind, lds16
	bic.w	r2, r1, #1
	ldrh.w	r12, [r2]
	and.w	r1, r1, #1
	lsl.w	r1, r1, #3
	add.w	r1, r1, #16
	lsl.w	r12, r12, #16
	asr.w	r12, r12, r1          /* odd address: the high byte, sign-extended */
	.endif
	.ifc \kind, ld32r
	bic.w	r2, r1, #3
	ldr.w	r12, [r2]
	and.w	r1, r1, #3
	lsl.w	r1, r1, #3
	ror.w	r12, r12, r1          /* unaligned: rotated */
	.endif
	.ifc \kind, ld32a
	bic.w	r1, r1, #3
	ldr.w	r12, [r1]
	.endif
	.ifc \kind, st8
	strb.w	r11, [r1]
	.endif
	.ifc \kind, st16
	bic.w	r1, r1, #1
	strh.w	r11, [r1]
	.endif
	.ifc \kind, st32
	bic.w	r1, r1, #3
	str.w	r11, [r1]
	.endif
.endm

/* a memory helper: r12 = guest address; or, with base = 0-8, the address is
 * register r<base> (r8 = guest SP) + the halfword after the BL, and the
 * helper returns past it */
.macro MEM name, tab, kind, op, base=-1
	LADDER
\name:
	.if \base >= 0
	ldrh.w	r12, [lr, #-1]
	add.w	lr, lr, #2
	.endif
	push	{r0, r1, r2, lr}
	.if \base >= 0
	add.w	r12, r12, r\base
	.endif
	XLATE	\tab, 1f
	BODY	\kind
	pop	{r0, r1, r2, pc}
1:	SLOW	\op
	pop	{pc}
.endm

	MEM	h_ld8, T_LD, ld8, OP_LD8
	MEM	h_ld16r, T_LD, ld16r, OP_LD16R
	MEM	h_lds8, T_LD, lds8, OP_LDS8
	MEM	h_lds16, T_LD, lds16, OP_LDS16
	MEM	h_ld32r, T_LD, ld32r, OP_LD32R
	MEM	h_ld32a, T_LD, ld32a, OP_LD32A
	MEM	h_st8, T_ST8, st8, OP_ST8
	MEM	h_st16, T_ST, st16, OP_ST16
	MEM	h_st32, T_ST, st32, OP_ST32

/* base-register forms (REC_H_BASED): BL h_<kind>_b<n>; .hword offset */
	.irp b, 0, 1, 2, 3, 4, 5, 6, 7, 8
	MEM	h_ld8_b\b, T_LD, ld8, OP_LD8, \b
	MEM	h_ld16r_b\b, T_LD, ld16r, OP_LD16R, \b
	MEM	h_ld32r_b\b, T_LD, ld32r, OP_LD32R, \b
	MEM	h_st8_b\b, T_ST8, st8, OP_ST8, \b
	MEM	h_st16_b\b, T_ST, st16, OP_ST16, \b
	MEM	h_st32_b\b, T_ST, st32, OP_ST32, \b
	.endr

/* ------------------------------------------------------------ SWI: r12 = number, r11 = next pc | 1 */
	LADDER
h_swi:
	push	{lr}
	SLOW	OP_SWI, 0             /* exits from slow_call if control flow changed */
	pop	{pc}

/* ------------------------------------------------------------ CALL: BL; .word guest lr */
	LADDER
h_call:
	ldrh.w	r12, [lr, #-1]
	ldrh.w	r11, [lr, #1]
	orr.w	r12, r12, r11, lsl #16
	str.w	r12, [r10, #C_LR]
	add.w	lr, lr, #4
	bx	lr

/* ------------------------------------------------------------ PUSH / POP / POPPC: BL; .hword list | n << 12 */
	LADDER
h_push:
	push	{r0, r1, r2, lr}
	ldrh.w	r11, [lr, #-1]
	lsr.w	r12, r11, #12
	sub.w	r12, r8, r12, lsl #2
	XLATE	T_ST, 1f, 1
	b.n	3f
1:	ldr.w	r0, [sp, #12]         /* return past the list */
	add.w	r0, r0, #2
	str.w	r0, [sp, #12]
	mov	r12, r11
	SLOW	OP_PUSH
	pop	{pc}
3:	lsr.w	r12, r11, #12
	sub.w	r8, r8, r12, lsl #2
	bic.w	r12, r1, #3
	pop	{r0, r1, r2}
	mrs	lr, apsr              /* lr is on the stack */
	.irp reg, 0, 1, 2, 3, 4, 5, 6, 7
	tst.w	r11, #(1 << \reg)
	it	ne
	strne.w	r\reg, [r12], #4
	.endr
	tst.w	r11, #0x100
	itt	ne
	ldrne.w	r11, [r10, #C_LR]
	strne.w	r11, [r12]
	msr	apsr_nzcvq, lr
	pop	{lr}
	add.w	lr, lr, #2
	bx	lr

	LADDER
h_pop:
	push	{r0, r1, r2, lr}
	ldrh.w	r11, [lr, #-1]
	mov	r12, r8
	XLATE	T_LD, 1f, 1
	b.n	3f
1:	ldr.w	r0, [sp, #12]
	add.w	r0, r0, #2
	str.w	r0, [sp, #12]
	mov	r12, r11
	SLOW	OP_POP
	pop	{pc}
3:	bic.w	r12, r1, #3
	pop	{r0, r1, r2}
	mrs	lr, apsr
	.irp reg, 0, 1, 2, 3, 4, 5, 6, 7
	tst.w	r11, #(1 << \reg)
	it	ne
	ldrne.w	r\reg, [r12], #4
	.endr
	lsr.w	r11, r11, #12
	add.w	r8, r8, r11, lsl #2
	msr	apsr_nzcvq, lr
	pop	{lr}
	add.w	lr, lr, #2
	bx	lr

	LADDER
h_poppc:
	push	{r0, r1, r2, lr}
	ldrh.w	r11, [lr, #-1]
	mov	r12, r8
	XLATE	T_LD, 1f, 1
	b.n	3f
1:	mov	r12, r11
	SLOW	OP_POPPC              /* r12 = the popped pc */
	pop	{lr}                  /* no return: dispatch */
	orr.w	r12, r12, #1
	b.w	h_dispatch
3:	bic.w	r12, r1, #3
	pop	{r0, r1, r2}
	mrs	lr, apsr
	.irp reg, 0, 1, 2, 3, 4, 5, 6, 7
	tst.w	r11, #(1 << \reg)
	it	ne
	ldrne.w	r\reg, [r12], #4
	.endr
	ldr.w	r12, [r12]
	orr.w	r12, r12, #1          /* pop {pc} stays in Thumb on ARMv4T */
	lsr.w	r11, r11, #12
	add.w	r8, r8, r11, lsl #2
	msr	apsr_nzcvq, lr
	pop	{lr}
	b.w	h_dispatch

/* ------------------------------------------------------------ CHECK: BL; .word guest pc | T
 * leave native code if the budget is spent (r9 <= 0) or an event is pending.
 * Flag-free: bit 31 of (r9 - 1) | event << 31 indexes a table branch. */
h_check:
	ldr.w	r12, [r10, #C_EVENT]
	sub.w	r11, r9, #1
	orr.w	r12, r11, r12, lsl #31
	lsr.w	r12, r12, #31
	tbb	[pc, r12]
2:	.byte	(3f - 2b) / 2, (4f - 2b) / 2
3:	add.w	lr, lr, #4
	bx	lr
4:	ldrh.w	r12, [lr, #-1]
	ldrh.w	r11, [lr, #1]
	orr.w	r12, r12, r11, lsl #16
	mov.w	r11, #EX_CKPT
	b.w	exit_flags

/* ------------------------------------------------------------ DISPATCH: r12 = guest target, bit 0 = Thumb
 * open-addressing hash of the allowed entries: pairs {pc | T, host | 1},
 * slot (key * 0x9E3779B1 >> 12) & mask, linear probing, key 0 = empty */
	.balign 4
h_dispatch:
	push	{r0, r1, r2}
	mrs	r11, apsr
	tst.w	r12, #1
	it	eq
	biceq.w	r12, r12, #3          /* ARM: word aligned */
	movw	r0, #0x79B1
	movt	r0, #0x9E37
	mul	r1, r12, r0
	ldr.w	r0, [r10, #C_DISP_MSK]
	and.w	r1, r0, r1, lsr #12
	ldr.w	r2, [r10, #C_DISP]
1:	ldr.w	lr, [r2, r1, lsl #3]
	cmp	lr, r12
	beq.n	2f
	cmp	lr, #0
	beq.n	3f
	add.w	r1, r1, #1
	and.w	r1, r1, r0
	b.n	1b
2:	add.w	r2, r2, r1, lsl #3
	ldr.w	lr, [r2, #4]
	msr	apsr_nzcvq, r11
	pop	{r0, r1, r2}
	bx	lr
3:	msr	apsr_nzcvq, r11
	pop	{r0, r1, r2}
	mov.w	r11, #EX_MISS
	b.w	exit_flags

/* ------------------------------------------------------------ EXIT: r12 = pc | T, r11 = guest APSR */
h_exit:
	str.w	r11, [r10, #C_FLAGS]
	str.w	r12, [r10, #C_EXIT_PC]
	mov.w	r11, #EX_CKPT
	str.w	r11, [r10, #C_REASON]
	b.w	exit_regs

/* ------------------------------------------------------------ SYSREG: r12 = guest pc of an ARM MRS/MSR
 * The C slow path runs it with the interpreter's own step; slow_call reloads
 * every guest register, SP (a mode switch banks it) and the flags. */
	.balign 4
h_sysreg:
	push	{lr}
	SLOW	OP_SYSREG, 0
	pop	{pc}

/* ------------------------------------------------------------ INTERP: r12 = pc | T */
h_interp:
	mov.w	r11, #EX_INTERP
	/* fall through */

/* r11 = reason, r12 = pc | T, guest flags in APSR */
exit_flags:
	str.w	r11, [r10, #C_REASON]
	str.w	r12, [r10, #C_EXIT_PC]
	mrs	r11, apsr
	str.w	r11, [r10, #C_FLAGS]
exit_regs:
	str.w	r0, [r10, #C_GR]
	str.w	r1, [r10, #(C_GR + 4)]
	str.w	r2, [r10, #(C_GR + 8)]
	str.w	r3, [r10, #(C_GR + 12)]
	str.w	r4, [r10, #(C_GR + 16)]
	str.w	r5, [r10, #(C_GR + 20)]
	str.w	r6, [r10, #(C_GR + 24)]
	str.w	r7, [r10, #(C_GR + 28)]
	str.w	r8, [r10, #C_SP]
	str.w	r9, [r10, #C_BUDGET]
exit_ret:                             /* context complete: back to gba_rt_enter's caller */
	ldr.w	r0, [r10, #C_HOST_SP]
	mov	sp, r0
	add	sp, sp, #4
	pop	{r4-r11, pc}

/* ------------------------------------------------------------ slow_call
 * r0-r3 already in ctx.gr; r1 = op, r2 = a, r3 = v. Spills the rest of the
 * guest state, calls ctx->slow(ctx, op, a, v), reloads everything (the C side
 * may change any of it), r12 = its result. If it set an exit reason (SWI
 * changed control flow), leaves native code instead of returning. */
slow_call:
	push	{lr}                  /* + the generated code's return = 8-byte aligned */
	str.w	r4, [r10, #(C_GR + 16)]
	str.w	r5, [r10, #(C_GR + 20)]
	str.w	r6, [r10, #(C_GR + 24)]
	str.w	r7, [r10, #(C_GR + 28)]
	str.w	r8, [r10, #C_SP]
	str.w	r9, [r10, #C_BUDGET]
	mrs	r4, apsr
	str.w	r4, [r10, #C_FLAGS]
	mov	r0, r10
	ldr.w	r4, [r10, #C_SLOW]
	blx	r4
	mov	r12, r0
	ldr.w	r4, [r10, #C_REASON]
	cbz	r4, 1f
	b.w	exit_ret
1:	ldr.w	r4, [r10, #C_FLAGS]
	msr	apsr_nzcvq, r4
	ldr.w	r0, [r10, #C_GR]
	ldr.w	r1, [r10, #(C_GR + 4)]
	ldr.w	r2, [r10, #(C_GR + 8)]
	ldr.w	r3, [r10, #(C_GR + 12)]
	ldr.w	r4, [r10, #(C_GR + 16)]
	ldr.w	r5, [r10, #(C_GR + 20)]
	ldr.w	r6, [r10, #(C_GR + 24)]
	ldr.w	r7, [r10, #(C_GR + 28)]
	ldr.w	r8, [r10, #C_SP]
	ldr.w	r9, [r10, #C_BUDGET]
	pop	{pc}

/* ------------------------------------------------------------ gba_rt_enter(ctx, host_pc | 1)
 * runs native code from host_pc with the guest state in ctx until it exits;
 * the context then holds the guest state, exit_reason and exit_pc. */
	.global gba_rt_enter
	.type gba_rt_enter, %function
	.thumb_func
gba_rt_enter:
enter:
	push	{r4-r11, lr}
	sub	sp, sp, #4            /* 40 bytes: stays 8-byte aligned */
	mov	r2, sp
	str.w	r2, [r0, #C_HOST_SP]
	mov	r10, r0
	mov	r12, r1
	ldr.w	r11, [r10, #C_FLAGS]
	msr	apsr_nzcvq, r11
	ldr.w	r0, [r10, #C_GR]
	ldr.w	r1, [r10, #(C_GR + 4)]
	ldr.w	r2, [r10, #(C_GR + 8)]
	ldr.w	r3, [r10, #(C_GR + 12)]
	ldr.w	r4, [r10, #(C_GR + 16)]
	ldr.w	r5, [r10, #(C_GR + 20)]
	ldr.w	r6, [r10, #(C_GR + 24)]
	ldr.w	r7, [r10, #(C_GR + 28)]
	ldr.w	r8, [r10, #C_SP]
	ldr.w	r9, [r10, #C_BUDGET]
	bx	r12
	.size gba_rt_enter, . - gba_rt_enter

/* host tests: ctx->slow points here and a Unicorn hook does the C call */
	.balign 4
slow_trap:
	bx	lr
	nop
/* host tests: gba_rt_enter is called with lr = here, and the run stops here */
stop_pad:
	nop
	nop
/* end of the blob (the firmware CRCs gba_rt_table .. gba_rt_end against an
 * image's blob_crc) */
	.global gba_rt_end
gba_rt_end:

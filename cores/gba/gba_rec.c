/* Emerald recompiler: guest ARMv4T (Thumb and ARM) -> host Thumb-2 (Cortex-M33).
 * In-house code (GPLv3). See gba_rec.h for the register and helper
 * conventions and docs/gba-emerald.md section 9 for the design.
 *
 * Three passes, so the memory needed is bounded (the device translates in
 * PSRAM and streams the code into flash; docs/gba-emerald.md §18):
 *   A  per segment (ROM code, then each RAM copy), decode every CODE range:
 *      instruction starts, block starts (branch targets, after branches,
 *      entries, return sites, adr targets) and checkpoints (recipe entries,
 *      BL targets, loop heads, the idle loop) -- one flag byte per halfword
 *   B  size every segment: the same emitter, its bytes thrown away, giving
 *      the code offset of every block start (a compact table: a bit per
 *      halfword + one word per block)
 *   C  emit every segment for real: [checkpoint check] instructions, cycle
 *      costs flushed into r9 before anything that can observe the budget.
 *      Direct branches are encoded on the spot from B's offsets (every branch
 *      target is a block start); a target that wasn't translated gets a stub
 *      after all the code that goes through the dispatcher (so: interpreter).
 * Every encoding's size is independent of the branch targets, so B and C
 * agree byte for byte (checked at each block start). The code goes into a
 * growing buffer (the host tools: gba_rec_t.out NULL, plus the full
 * per-halfword map), or out in 4 KB pieces through an 8 KB window (out set:
 * the device).
 */
#include "gba_rec.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define F_INSN    1
#define F_BLOCK   2
#define F_CKPT    4
#define F_ALLOWED 8
#define F_BLSUF   16
#define F_THUMB   32
#define F_RESUME  64   /* after an INTERP stub: native code takes over again here */
#define F_MAPPED  128  /* has native code (set in pass B) */

enum { PASS_SIZE, PASS_EMIT };

#define WIN_SIZE  8192u   /* the streamed code's window: the instruction being emitted + one unsent page */
#define OUT_PAGE  4096u   /* bytes handed to gba_rec_t.out at a time (the last piece may be shorter) */

typedef struct {
	gba_rec_t *r;
	gba_rec_seg_t *s;
	uint8_t *flags;      /* per halfword of the current segment (= s->flags) */
	int pass;
	uint8_t *buf;        /* the code: r->code (growing), or the window */
	uint32_t mask;       /* offset -> buf index: ~0 (growing) or WIN_SIZE - 1 */
	uint32_t sent;       /* window: bytes before this are gone (handed to out, or dropped in pass B) */
	uint32_t main_size;  /* pass C: the code's size without the stubs (from pass B) */
	uint32_t *stub;      /* pass C: the guest target of each dispatch stub, in order */
	uint32_t nstub, capstub;
	int32_t pending;     /* cycles charged by the interpreter but not yet subtracted from r9;
	                      * negative after a not-taken conditional branch (see thumb_body) */
	int fail;            /* a branch out of range, a full window, B and C disagreeing: translation fails */
} ctx_t;

#define IDX(s, a) (((a) - (s)->lo) >> 1)
#define INR(s, a) ((a) >= (s)->lo && (a) < (s)->hi)

static ctx_t *cur;  /* the translation in progress */

/* ---------------------------------------------------------------- guest bytes */
static uint32_t src_of(const gba_rec_seg_t *s, uint32_t a) {
	return INR(s, a) ? s->src + (a - s->lo) : a;
}
static uint16_t rom16(const gba_rec_t *r, uint32_t a) {
	uint32_t o = a - 0x08000000u;
	return o + 1 < r->rom_size ? (uint16_t) (r->rom[o] | (r->rom[o + 1] << 8)) : 0;
}
static uint32_t rom32(const gba_rec_t *r, uint32_t a) {
	return rom16(r, a) | ((uint32_t) rom16(r, a + 2) << 16);
}
static uint16_t g16(const ctx_t *c, uint32_t a) { return rom16(c->r, src_of(c->s, a)); }
static uint32_t g32(const ctx_t *c, uint32_t a) { return rom32(c->r, src_of(c->s, a)); }

static uint32_t ror32(uint32_t v, unsigned n) {
	n &= 31;
	return n ? (v >> n) | (v << (32 - n)) : v;
}
static int32_t sx(uint32_t v, int bits) { return (int32_t) (v << (32 - bits)) >> (32 - bits); }

/* ---------------------------------------------------------------- emitter */
/* code offset -> byte: r->code itself (growing), or the window, which holds
 * everything from cur->sent on; patches only ever go back inside the
 * instruction being emitted, which the window always holds */
static void need(gba_rec_t *r, uint32_t n) {
	ctx_t *c = cur;
	if (c->mask != ~0u) {
		if (r->size + n - c->sent > WIN_SIZE) c->fail = 1;
		return;
	}
	if (r->size + n > r->cap) {
		uint32_t cap = r->cap ? r->cap : (1u << 20);
		while (r->size + n > cap) cap *= 2;
		uint8_t *p = realloc(r->code, cap);
		if (!p) { c->fail = 1; return; }
		r->code = c->buf = p;
		r->cap = cap;
	}
}
static void e16(gba_rec_t *r, uint32_t v) {
	need(r, 2);
	if (cur->fail) { r->size += 2; return; }
	cur->buf[r->size++ & cur->mask] = (uint8_t) v;
	cur->buf[r->size++ & cur->mask] = (uint8_t) (v >> 8);
}
static void e32(gba_rec_t *r, uint32_t a, uint32_t b) { e16(r, a); e16(r, b); }
static void put16(gba_rec_t *r, uint32_t at, uint32_t v) {
	(void) r;
	if (at < cur->sent || cur->fail) { cur->fail = 1; return; }
	cur->buf[at & cur->mask] = (uint8_t) v;
	cur->buf[(at + 1) & cur->mask] = (uint8_t) (v >> 8);
}

/* after each guest instruction (nothing patches across one): hand the
 * window's finished pages out (pass C) or drop them (pass B) */
static void sink_pages(ctx_t *c) {
	if (c->mask == ~0u) return;
	gba_rec_t *r = c->r;
	while (r->size - c->sent >= OUT_PAGE && !c->fail) {
		if (c->pass == PASS_EMIT && r->out(r->out_arg, c->buf + (c->sent & c->mask), OUT_PAGE)) c->fail = 1;
		c->sent += OUT_PAGE;
	}
}
/* the end of a pass: the window's last piece (shorter than a page) */
static void sink_end(ctx_t *c) {
	sink_pages(c);
	gba_rec_t *r = c->r;
	if (c->mask == ~0u || c->fail || r->size == c->sent) return;
	if (c->pass == PASS_EMIT && r->out(r->out_arg, c->buf + (c->sent & c->mask), r->size - c->sent)) c->fail = 1;
	c->sent = r->size;
}

static void movw(gba_rec_t *r, int rd, uint32_t imm) {
	e32(r, 0xF240 | (((imm >> 11) & 1) << 10) | ((imm >> 12) & 0xF),
	    (((imm >> 8) & 7) << 12) | ((uint32_t) rd << 8) | (imm & 0xFF));
}
static void movt(gba_rec_t *r, int rd, uint32_t imm) {
	e32(r, 0xF2C0 | (((imm >> 11) & 1) << 10) | ((imm >> 12) & 0xF),
	    (((imm >> 8) & 7) << 12) | ((uint32_t) rd << 8) | (imm & 0xFF));
}
static void mov32(gba_rec_t *r, int rd, uint32_t v) {
	movw(r, rd, v & 0xFFFF);
	if (v >> 16) movt(r, rd, v >> 16);
}
static void mov32_fixed(gba_rec_t *r, int rd, uint32_t v) {
	movw(r, rd, v & 0xFFFF);
	movt(r, rd, v >> 16);
}
static void mov_reg(gba_rec_t *r, int rd, int rm) {
	if (rd != rm) e16(r, 0x4600 | ((uint32_t) (rd >> 3) << 7) | ((uint32_t) rm << 3) | (uint32_t) (rd & 7));
}
static void addw(gba_rec_t *r, int rd, int rn, uint32_t imm) {
	if (!imm) { mov_reg(r, rd, rn); return; }
	e32(r, 0xF200 | (((imm >> 11) & 1) << 10) | (uint32_t) rn, (((imm >> 8) & 7) << 12) | ((uint32_t) rd << 8) | (imm & 0xFF));
}
static void subw(gba_rec_t *r, int rd, int rn, uint32_t imm) {
	if (!imm) { mov_reg(r, rd, rn); return; }
	e32(r, 0xF2A0 | (((imm >> 11) & 1) << 10) | (uint32_t) rn, (((imm >> 8) & 7) << 12) | ((uint32_t) rd << 8) | (imm & 0xFF));
}
static void ldr_ctx(gba_rec_t *r, int rt, uint32_t off) { e32(r, 0xF8DA, ((uint32_t) rt << 12) | off); }
static void str_ctx(gba_rec_t *r, int rt, uint32_t off) { e32(r, 0xF8CA, ((uint32_t) rt << 12) | off); }

/* Thumb-2 data processing. op: AND 0 BIC 1 ORR 2 ORN 3 EOR 4 ADD 8 ADC 10 SBC 11 SUB 13 RSB 14 */
enum { T_AND = 0, T_BIC = 1, T_ORR = 2, T_ORN = 3, T_EOR = 4, T_ADD = 8, T_ADC = 10, T_SBC = 11, T_SUB = 13, T_RSB = 14 };
static void dp_reg(gba_rec_t *r, int op, int s, int rd, int rn, int rm, int type, int imm5) {
	e32(r, 0xEA00 | ((uint32_t) op << 5) | ((uint32_t) s << 4) | (uint32_t) rn,
	    ((uint32_t) (imm5 >> 2) << 12) | ((uint32_t) rd << 8) | ((uint32_t) (imm5 & 3) << 6) | ((uint32_t) type << 4) | (uint32_t) rm);
}
static void dp_imm(gba_rec_t *r, int op, int s, int rd, int rn, uint32_t enc) {
	e32(r, 0xF000 | (((enc >> 11) & 1) << 10) | ((uint32_t) op << 5) | ((uint32_t) s << 4) | (uint32_t) rn,
	    (((enc >> 8) & 7) << 12) | ((uint32_t) rd << 8) | (enc & 0xFF));
}
/* LSL/LSR/ASR/ROR (register) .W */
static void shift_reg(gba_rec_t *r, int type, int s, int rd, int rn, int rm) {
	e32(r, 0xFA00 | ((uint32_t) type << 5) | ((uint32_t) s << 4) | (uint32_t) rn, 0xF000 | ((uint32_t) rd << 8) | (uint32_t) rm);
}
static void add_w(gba_rec_t *r, int rd, int rn, int rm) { dp_reg(r, T_ADD, 0, rd, rn, rm, 0, 0); }
static void cmp_w(gba_rec_t *r, int rn, int rm) { dp_reg(r, T_SUB, 1, 15, rn, rm, 0, 0); }
static void orr1(gba_rec_t *r, int rd) { e32(r, 0xF040 | (uint32_t) rd, ((uint32_t) rd << 8) | 1); }
static void bic3(gba_rec_t *r, int rd) { e32(r, 0xF020 | (uint32_t) rd, ((uint32_t) rd << 8) | 3); }

/* encode v as a Thumb-2 modified immediate; 0 if impossible */
static int t2_imm(uint32_t v, uint32_t *enc) {
	if (v <= 0xFF) { *enc = v; return 1; }
	uint32_t b = v & 0xFF;
	if (v == (b | (b << 16))) { *enc = 0x100 | b; return 1; }
	if (v == ((b << 8) | (b << 24)) && b) { *enc = 0x200 | b; return 1; }
	uint32_t b1 = (v >> 8) & 0xFF;
	if (v == (b1 << 8 | b1 << 24) && b1) { *enc = 0x200 | b1; return 1; }
	if (v == b * 0x01010101u) { *enc = 0x300 | b; return 1; }
	for (unsigned n = 8; n < 32; ++n) {
		uint32_t x = ror32(v, 32 - n);  /* rotate left by n */
		if (x >= 0x80 && x <= 0xFF) { *enc = (n << 7) | (x & 0x7F); return 1; }
	}
	return 0;
}

/* B.W (link = 0) or BL (link = 1) at code offset 'at' to absolute host address */
static void enc_branch(gba_rec_t *r, uint32_t at, uint32_t target, int link) {
	int32_t off = (int32_t) (target - (r->host_base + at + 4));
	uint32_t s = ((uint32_t) off >> 24) & 1, i1 = ((uint32_t) off >> 23) & 1, i2 = ((uint32_t) off >> 22) & 1;
	uint32_t imm10 = ((uint32_t) off >> 12) & 0x3FF, imm11 = ((uint32_t) off >> 1) & 0x7FF;
	uint32_t j1 = (~i1 ^ s) & 1, j2 = (~i2 ^ s) & 1;
	put16(r, at, 0xF000 | (s << 10) | imm10);
	put16(r, at + 2, (link ? 0xD000u : 0x9000u) | (j1 << 13) | (j2 << 11) | imm11);
}
/* Bcc.W (T3) at code offset 'at' to code offset 'to' */
static void enc_bcc_w(gba_rec_t *r, uint32_t at, uint32_t to, uint32_t cond) {
	int32_t off = (int32_t) (to - (at + 4));
	uint32_t s = ((uint32_t) off >> 20) & 1, j2 = ((uint32_t) off >> 19) & 1, j1 = ((uint32_t) off >> 18) & 1;
	uint32_t imm6 = ((uint32_t) off >> 12) & 0x3F, imm11 = ((uint32_t) off >> 1) & 0x7FF;
	put16(r, at, 0xF000 | (s << 10) | (cond << 6) | imm6);
	put16(r, at + 2, 0x8000 | (j1 << 13) | (j2 << 11) | imm11);
}
static void bw_to(gba_rec_t *r, uint32_t target) {
	uint32_t at = r->size;
	e32(r, 0, 0);
	enc_branch(r, at, target, 0);
}
static void bl_helper(gba_rec_t *r, int h) {
	uint32_t at = r->size;
	e32(r, 0, 0);
	enc_branch(r, at, r->helper[h], 1);
}
static void b_helper(gba_rec_t *r, int h) { bw_to(r, r->helper[h]); }

static uint32_t resolve(ctx_t *c, uint32_t pc_t);

/* B.W (cond 0xE) or Bcc.W to guest target|T. Pass B: 4 bytes, whatever they
 * are. Pass C: encoded now, to the target's code from pass B, or to a new
 * dispatch stub after all the code (one per such branch, in order). */
static void bw_guest_cond(ctx_t *c, uint32_t guest_target_t, uint32_t cond) {
	gba_rec_t *r = c->r;
	uint32_t at = r->size;
	e32(r, 0, 0);
	if (c->pass != PASS_EMIT) return;
	uint32_t host = resolve(c, guest_target_t);
	if (!host) {
		if (c->nstub == c->capstub) {
			uint32_t cap = c->capstub ? c->capstub * 2 : 64;
			uint32_t *p = realloc(c->stub, cap * sizeof(uint32_t));
			if (!p) { c->fail = 1; return; }
			c->stub = p;
			c->capstub = cap;
		}
		host = r->host_base + c->main_size + 12u * c->nstub;   /* mov32_fixed + B.W */
		c->stub[c->nstub++] = guest_target_t;
	}
	if (cond == 0xE) {
		enc_branch(r, at, host, 0);
	} else {
		int32_t off = (int32_t) (host - (r->host_base + at + 4));
		if (off < -(1 << 20) || off >= (1 << 20)) c->fail = 1;   /* Bcc.W reaches +-1 MB */
		enc_bcc_w(r, at, host - r->host_base, cond);
	}
}
static void bw_guest(ctx_t *c, uint32_t guest_target_t) { bw_guest_cond(c, guest_target_t, 0xE); }

static void interp_stub(gba_rec_t *r, uint32_t pc_t) {
	mov32_fixed(r, 12, pc_t);
	b_helper(r, REC_H_INTERP);
	++r->n_interp;
}

/* checkpoint: BL check; .word pc|T. The helper leaves native code if the
 * budget is spent or an event (IRQ, halt) is pending, else returns past the
 * word. REC_CHECK_SIZE bytes (was 36 inline). */
static void emit_check(gba_rec_t *r, uint32_t pc_t) {
	bl_helper(r, REC_H_CHECK);
	e32(r, pc_t & 0xFFFF, pc_t >> 16);
}

/* ---------------------------------------------------------------- cycles */
/* The interpreter subtracts each instruction's cost after it runs; I/O reads
 * (timers, DISPSTAT) and SWIs see that running budget. Native code keeps r9
 * exact wherever the outside world can look: costs so far are flushed (SUBW,
 * flag-free) right before every helper call, branch and block end. */
/* code size by kind (gba_rec_size_report): the host tools only, counted in
 * pass C (no SRAM on the device) */
#ifdef GBA_HOST
#define REC_STATS 1
static uint32_t flush_bytes, flush_count;
#define FLUSH_COUNT() (flush_bytes += 4, ++flush_count)
#else
#define REC_STATS 0
#define FLUSH_COUNT() ((void) 0)
#endif
static void flush(ctx_t *c) {
	if (c->pending) {
		if (c->pending > 0) subw(c->r, 9, 9, (uint32_t) c->pending);
		else addw(c->r, 9, 9, (uint32_t) -c->pending);
		c->pending = 0;
		FLUSH_COUNT();
	}
}

/* ---------------------------------------------------------------- guest regs */
static uint32_t ctx_off(int gr) { return gr == 14 ? REC_CTX_LR : REC_CTX_R8 + 4u * (uint32_t) (gr - 8); }

/* host register holding guest register gr ('pcval' = what r15 reads as) */
static int src_reg(gba_rec_t *r, int gr, int scratch, uint32_t pcval) {
	if (gr < 8) return gr;
	if (gr == 13) return 8;
	if (gr == 15) { mov32(r, scratch, pcval); return scratch; }
	ldr_ctx(r, scratch, ctx_off(gr));
	return scratch;
}
static void write_reg(gba_rec_t *r, int gr, int hreg) {
	if (gr < 8) mov_reg(r, gr, hreg);
	else if (gr == 13) mov_reg(r, 8, hreg);
	else str_ctx(r, hreg, ctx_off(gr));
}
/* where to compute a result for guest register gr */
static int dst_reg(int gr, int scratch) { return gr < 8 ? gr : gr == 13 ? 8 : scratch; }

/* BL to helper h with the pending cycles folded into its entry point (entry k,
 * at helper[h] - 4k, runs k "subw r9, #1" first), so the helper still sees the
 * exact budget and no separate SUBW is needed. Larger amounts, or non-foldable
 * helpers: flush. */
static void call_helper(ctx_t *c, int h) {
	int32_t k = c->pending;
	if (h >= REC_H_FOLDABLE || k > REC_FOLD_MAX || k < REC_FOLD_MIN) {
		flush(c);
		k = 0;
	}
	c->pending = 0;
	uint32_t at = c->r->size;
	e32(c->r, 0, 0);
	enc_branch(c->r, at, gba_rec_helper_entry(c->r, h, k), 1);
}

uint32_t gba_rec_helper_entry(const gba_rec_t *r, int h, int32_t k) {
	return k >= 0 ? r->helper[h] - 4u * (uint32_t) k : r->helper[h] - 128u - 4u * (uint32_t) -k;
}

static void ld(int h, int rd) { call_helper(cur, h); mov_reg(cur->r, rd, 12); }
static void st(int h, int rs) { mov_reg(cur->r, 11, rs); call_helper(cur, h); }

/* [base + imm]: BL helper_b<base>; .hword imm (8 B with the move, vs 10 B
 * with an ADDW); a zero offset keeps "mov r12, base" + the generic helper */
static const int bk_generic[6] = { REC_H_LD8, REC_H_LD16R, REC_H_LD32R, REC_H_ST8, REC_H_ST16, REC_H_ST32 };
static void ldst_imm(gba_rec_t *r, int bk, int base_host, uint32_t imm, int reg) {
	int store = bk >= REC_BK_ST8;
	if (!imm) {
		mov_reg(r, 12, base_host);
		if (store) st(bk_generic[bk], reg); else ld(bk_generic[bk], reg);
		return;
	}
	if (store) mov_reg(r, 11, reg);
	call_helper(cur, REC_H_BASED + bk * 9 + base_host);
	e16(r, imm);
	if (!store) mov_reg(r, reg, 12);
}

/* ---------------------------------------------------------------- decode */
enum { K_NORMAL, K_END, K_INTERP };
typedef struct { int size, cost, kind; } info_t;

static info_t thumb_info(uint16_t hw, uint16_t hw2, int have_hw2) {
	info_t in = { 2, 1, K_NORMAL };
	switch (hw >> 13) {
	case 0: case 1:
		return in;
	case 2:
		if ((hw >> 10) == 0x10) {
			int op = (hw >> 6) & 0xF;
			in.cost = (op == 2 || op == 3 || op == 4 || op == 7) ? 2 : op == 0xD ? 3 : 1;
			return in;
		}
		if ((hw >> 10) == 0x11) {
			int op = (hw >> 8) & 3, rd = (hw & 7) | ((hw >> 4) & 8);
			if (op == 3) {
				if (hw & 0x80) { in.kind = K_INTERP; return in; }
				in.cost = 3; in.kind = K_END; return in;
			}
			if (op != 1 && rd == 15) { in.cost = 3; in.kind = K_END; }
			return in;
		}
		if ((hw >> 11) == 9) { in.cost = 3; return in; }
		if (hw & 0x0200) in.cost = ((hw >> 10) & 3) == 0 ? 2 : 3;
		else in.cost = ((hw >> 11) & 1) ? 3 : 2;
		return in;
	case 3: case 4:
		in.cost = (hw & 0x0800) ? 3 : 2;
		return in;
	case 5:
		if ((hw >> 12) == 10 || (hw >> 8) == 0xB0) return in;
		if (((hw >> 9) & 3) == 2) {
			int n = __builtin_popcount(hw & 0xFF) + ((hw & 0x0100) ? 1 : 0);
			if (hw & 0x0800) {
				in.cost = n + 2;
				if (hw & 0x0100) in.kind = K_END;
			} else {
				in.cost = n + 1;
			}
			return in;
		}
		in.kind = K_INTERP;
		return in;
	case 6:
		if ((hw >> 12) == 12) {
			if (!(hw & 0xFF)) { in.kind = K_INTERP; return in; }
			in.cost = __builtin_popcount(hw & 0xFF) + 2;
			return in;
		} else {
			uint32_t cond = (hw >> 8) & 0xF;
			if (cond == 0xE) { in.kind = K_INTERP; return in; }
			if (cond == 0xF) { in.cost = 3; in.kind = K_END; return in; }
			in.kind = K_END;
			return in;
		}
	default:
		switch ((hw >> 11) & 3) {
		case 0: in.cost = 3; in.kind = K_END; return in;
		case 2:
			if (have_hw2 && (hw2 >> 11) == 0x1F) { in.size = 4; in.cost = 4; in.kind = K_END; return in; }
			in.kind = K_INTERP;
			return in;
		default:
			in.kind = K_INTERP;
			return in;
		}
	}
}

/* ARM: cost when the condition passes (a failed condition always costs 1) */
static info_t arm_info(uint32_t op) {
	info_t in = { 4, 1, K_NORMAL };
	if ((op >> 28) == 0xF) { in.kind = K_INTERP; return in; }
	switch ((op >> 25) & 7) {
	case 0:
		if ((op & 0x0FFFFFF0) == 0x012FFF10) { in.cost = 3; in.kind = K_END; return in; }
		if ((op & 0x0FC000F0) == 0x00000090) { in.cost = 3; return in; }
		if ((op & 0x0F8000F0) == 0x00800090 || (op & 0x0FB00FF0) == 0x01000090) { in.kind = K_INTERP; return in; }
		if ((op & 0x0E000090) == 0x00000090 && (op & 0x60)) {
			int l = (op >> 20) & 1, sh = (op >> 5) & 3, rd = (op >> 12) & 0xF;
			if (rd == 15 || (!l && sh != 1)) { in.kind = K_INTERP; return in; }
			in.cost = l ? 3 : 2;
			return in;
		}
		/* fall through */
	case 1: {
		if ((op & 0x01900000) == 0x01000000) { in.kind = K_INTERP; return in; }  /* MRS/MSR */
		int opc = (op >> 21) & 0xF, rd = (op >> 12) & 0xF;
		int test = opc >= 8 && opc <= 11;
		if (rd == 15 && !test) {
			if (op & 0x00100000) { in.kind = K_INTERP; return in; }  /* exception return */
			in.cost = 3; in.kind = K_END;
		}
		return in;
	}
	case 2: case 3: {
		if ((op & 0x02000010) == 0x02000010) { in.kind = K_INTERP; return in; }
		int l = (op >> 20) & 1, rd = (op >> 12) & 0xF;
		if (!(op & (1u << 24)) && (op & (1u << 21))) { in.kind = K_INTERP; return in; } /* LDRT/STRT */
		if (l) { in.cost = rd == 15 ? 5 : 3; if (rd == 15) in.kind = K_END; }
		else in.cost = 2;
		return in;
	}
	case 4: {
		uint32_t list = op & 0xFFFF;
		if (!list || (op & (1u << 22))) { in.kind = K_INTERP; return in; }
		in.cost = __builtin_popcount(list) + 2;
		if ((op & (1u << 20)) && (list & 0x8000)) in.kind = K_END;
		return in;
	}
	case 5:
		in.cost = 3;
		in.kind = K_END;
		return in;
	default:
		in.kind = K_INTERP;
		return in;
	}
}

/* ---------------------------------------------------------------- Thumb emit */
static void end_charge(ctx_t *c, info_t in) {
	c->pending += in.cost;
	flush(c);
}

/* a Thumb instruction of this segment that gets native code (Bcc.W can reach it) */
static int direct_thumb_target(const ctx_t *c, uint32_t t) {
	if (!INR(c->s, t)) return 0;
	uint8_t f = c->flags[IDX(c->s, t)];
	return (f & F_INSN) && (f & F_THUMB) && !(f & F_BLSUF) && t != c->r->idle_pc && t != c->r->twait_pc &&
	       t != c->r->fprog_pc && t != c->r->mix_pc;
}

static void thumb_body(ctx_t *c, uint32_t pc, uint16_t hw, uint16_t hw2, info_t in) {
	gba_rec_t *r = c->r;
	switch (hw >> 13) {
	case 0: case 1:
		e16(r, hw); ++r->n_verbatim; return;
	case 2:
		if ((hw >> 10) == 0x10) { e16(r, hw); ++r->n_verbatim; return; }
		if ((hw >> 10) == 0x11) {
			int op = (hw >> 8) & 3, rd = (hw & 7) | ((hw >> 4) & 8), rs = (hw >> 3) & 0xF;
			switch (op) {
			case 0:
				if (rd == 15) {
					int s = src_reg(r, rs, 12, pc + 4);
					mov32(r, 11, pc + 4);
					add_w(r, 12, 11, s);
					orr1(r, 12);
					end_charge(c, in);
					b_helper(r, REC_H_DISPATCH);
				} else {
					int s = src_reg(r, rs, 12, pc + 4);
					if (rd < 8 || rd == 13) {
						int h = rd < 8 ? rd : 8;
						add_w(r, h, h, s);
					} else {
						int d = src_reg(r, rd, 11, pc + 4);
						add_w(r, 11, d, s);
						write_reg(r, rd, 11);
					}
				}
				return;
			case 1: {
				int a = src_reg(r, rd, 11, pc + 4), b = src_reg(r, rs, 12, pc + 4);
				cmp_w(r, a, b);
				return;
			}
			case 2: {
				int s = src_reg(r, rs, 12, pc + 4);
				if (rd == 15) {
					mov_reg(r, 12, s);
					orr1(r, 12);
					end_charge(c, in);
					b_helper(r, REC_H_DISPATCH);
				} else {
					write_reg(r, rd, s);
				}
				return;
			}
			default: {
				int s = src_reg(r, rs, 12, pc + 4);
				mov_reg(r, 12, s);
				end_charge(c, in);
				b_helper(r, REC_H_DISPATCH);
				return;
			}
			}
		}
		if ((hw >> 11) == 9) { /* ldr rd, [pc, #imm]: a constant from the ROM bytes */
			uint32_t a = ((pc + 4) & ~3u) + (uint32_t) (hw & 0xFF) * 4;
			mov32(r, (hw >> 8) & 7, g32(c, a));
			return;
		}
		{
			int rd = hw & 7, rb = (hw >> 3) & 7, ro = (hw >> 6) & 7;
			add_w(r, 12, rb, ro);
			int op = (hw >> 10) & 3;
			if (!(hw & 0x0200)) {
				switch (op) {
				case 0: st(REC_H_ST32, rd); return;
				case 1: st(REC_H_ST8, rd); return;
				case 2: ld(REC_H_LD32R, rd); return;
				default: ld(REC_H_LD8, rd); return;
				}
			}
			switch (op) {
			case 0: st(REC_H_ST16, rd); return;
			case 1: ld(REC_H_LDS8, rd); return;
			case 2: ld(REC_H_LD16R, rd); return;
			default: ld(REC_H_LDS16, rd); return;
			}
		}
	case 3: {
		int rd = hw & 7, rb = (hw >> 3) & 7, l = (hw >> 11) & 1;
		uint32_t imm = (hw >> 6) & 31;
		if (hw & 0x1000) ldst_imm(r, l ? REC_BK_LD8 : REC_BK_ST8, rb, imm, rd);
		else ldst_imm(r, l ? REC_BK_LD32R : REC_BK_ST32, rb, imm * 4, rd);
		return;
	}
	case 4:
		if ((hw >> 12) == 8) {
			int rd = hw & 7, rb = (hw >> 3) & 7;
			ldst_imm(r, (hw & 0x0800) ? REC_BK_LD16R : REC_BK_ST16, rb, ((hw >> 6) & 31) * 2u, rd);
		} else {
			int rd = (hw >> 8) & 7;
			ldst_imm(r, (hw & 0x0800) ? REC_BK_LD32R : REC_BK_ST32, 8, (hw & 0xFFu) * 4, rd);
		}
		return;
	case 5:
		if ((hw >> 12) == 10) {
			int rd = (hw >> 8) & 7;
			uint32_t imm = (hw & 0xFFu) * 4;
			if (hw & 0x0800) addw(r, rd, 8, imm);
			else mov32(r, rd, ((pc + 4) & ~3u) + imm);
			return;
		}
		if ((hw >> 8) == 0xB0) {
			uint32_t imm = (hw & 0x7Fu) * 4;
			if (hw & 0x80) subw(r, 8, 8, imm); else addw(r, 8, 8, imm);
			return;
		}
		{ /* push / pop: one helper call, the register list in a halfword after it
		   * (bits 0-7 = r0-r7, bit 8 = lr for push / pc for pop; bits 12-15 =
		   * the register count, as the M33 has no popcount) */
			uint32_t list = hw & 0x1FF;
			list |= (uint32_t) __builtin_popcount(list) << 12;
			if (!(hw & 0x0800)) {
				call_helper(c, REC_H_PUSH);
			} else if (hw & 0x0100) {
				/* pop {.., pc}: the helper dispatches, so the cost goes in first
				 * (its reads are of the stack, which never observes the budget) */
				c->pending += in.cost;
				call_helper(c, REC_H_POPPC);
			} else {
				call_helper(c, REC_H_POP);
			}
			e16(r, list);
			return;
		}
	case 6:
		if ((hw >> 12) == 12) {
			int rb = (hw >> 8) & 7;
			uint32_t list = hw & 0xFF, n = (uint32_t) __builtin_popcount(list), k = 0;
			if (hw & 0x0800) {
				int in_list = (list >> rb) & 1;
				if (in_list) str_ctx(r, rb, REC_CTX_SCRATCH);
				for (int reg = 0; reg < 8; ++reg) {
					if (!(list & (1u << reg))) continue;
					if (in_list) {
						ldr_ctx(r, 12, REC_CTX_SCRATCH);
						addw(r, 12, 12, 4 * k++);
					} else {
						addw(r, 12, rb, 4 * k++);
					}
					ld(REC_H_LD32A, reg);
				}
				if (!in_list) addw(r, rb, rb, 4 * n);
			} else {
				int first = 1;
				for (int reg = 0; reg < 8; ++reg) {
					if (!(list & (1u << reg))) continue;
					addw(r, 12, rb, 4 * k++);
					if (reg == rb && !first) addw(r, 11, rb, 4 * n);
					else mov_reg(r, 11, reg);
					call_helper(c, REC_H_ST32);
					first = 0;
				}
				addw(r, rb, rb, 4 * n);
			}
			return;
		} else {
			uint32_t cond = (hw >> 8) & 0xF;
			if (cond == 0xF) { /* SWI: sees the budget before its own cost, like the interpreter */
				movw(r, 12, hw & 0xFF);
				mov32_fixed(r, 11, (pc + 2) | 1);
				call_helper(c, REC_H_SWI);
				end_charge(c, in);
				return;
			}
			uint32_t target = (uint32_t) ((int32_t) (pc + 4) + sx(hw & 0xFF, 8) * 2);
			if (direct_thumb_target(c, target)) {
				/* charge the taken cost (3) and branch straight there; the
				 * not-taken path owes 2 back, folded into its next flush */
				c->pending += in.cost + 2;
				flush(c);
				bw_guest_cond(c, target | 1, cond);
				c->pending = -2;
				return;
			}
			end_charge(c, in);                        /* the not-taken cost (1) */
			e16(r, 0xD000 | ((cond ^ 1) << 8) | 3);   /* b<!cond> over the taken path */
			subw(r, 9, 9, 2);                         /* taken branch: +2 cycles */
			bw_guest(c, target | 1);
			c->pending = 0;
			return;
		}
	default:
		if (((hw >> 11) & 3) == 0) {
			end_charge(c, in);
			bw_guest(c, (uint32_t) ((int32_t) (pc + 4) + sx(hw & 0x7FF, 11) * 2) | 1);
			return;
		}
		{ /* BL pair: BL call (sets the guest LR, cycles folded in); .word lr; B.W target */
			uint32_t target = (uint32_t) ((int32_t) (pc + 4) + (sx(hw & 0x7FF, 11) * 4096)) + ((uint32_t) (hw2 & 0x7FF) << 1);
			uint32_t lr = (pc + 4) | 1;
			c->pending += in.cost;
			call_helper(c, REC_H_CALL);
			e32(r, lr & 0xFFFF, lr >> 16);
			bw_guest(c, target | 1);
			return;
		}
	}
}

/* ---------------------------------------------------------------- ARM emit */
static const int arm_to_t2[16] = { T_AND, T_EOR, T_SUB, T_RSB, T_ADD, T_ADC, T_SBC, -1,
                                   T_AND, T_EOR, T_SUB, T_ADD, T_ORR, T_ORR, T_BIC, T_ORN };

/* set APSR.C to 'bit' without touching N/Z/V (S-logical ops with a rotated immediate) */
static void set_carry(gba_rec_t *r, int bit) {
	e32(r, 0xF3EF, 0x8E00);                            /* mrs lr, APSR */
	if (bit) e32(r, 0xF04E, 0x5E00);                   /* orr lr, lr, #0x20000000 */
	else e32(r, 0xF02E, 0x5E00);                       /* bic lr, lr, #0x20000000 */
	e32(r, 0xF38E, 0x8800);                            /* msr APSR_nzcvq, lr */
}

static void arm_dp(ctx_t *c, uint32_t pc, uint32_t op, info_t in) {
	gba_rec_t *r = c->r;
	int opc = (op >> 21) & 0xF, s = (op >> 20) & 1, rn = (op >> 16) & 0xF, rd = (op >> 12) & 0xF;
	int logical = opc <= 1 || (opc >= 8 && opc <= 9) || opc >= 12;
	int test = opc >= 8 && opc <= 11;
	int reg_shift = !(op & 0x02000000) && (op & 0x10);
	uint32_t pcval = pc + 8 + (reg_shift ? 4 : 0);
	int rnh = 15;
	if (opc != 13 && opc != 15) rnh = src_reg(r, rn, 11, pcval);
	int use_imm = 0, rmh = 12, type = 0, imm5 = 0, fix_carry = -1;
	uint32_t enc = 0;
	if (op & 0x02000000) {
		uint32_t rot = ((op >> 8) & 0xF) * 2, v = ror32(op & 0xFF, rot);
		int ok = t2_imm(v, &enc);
		int s_logic = s && logical;
		if (ok && s_logic && ((((enc >> 10) & 3) == 0) != (rot == 0))) ok = 0;
		if (ok && opc != 7) {
			use_imm = 1;
		} else {
			mov32(r, 12, v);
			if (s_logic && rot) fix_carry = (int) (v >> 31);
		}
	} else if (reg_shift) {
		int a = src_reg(r, op & 0xF, 12, pcval), b = src_reg(r, (op >> 8) & 0xF, 14, pcval);
		shift_reg(r, (op >> 5) & 3, (s && logical) ? 1 : 0, 12, a, b);
	} else {
		rmh = src_reg(r, op & 0xF, 12, pcval);
		type = (op >> 5) & 3;
		imm5 = (op >> 7) & 31;
	}
	if (opc == 7) { /* RSC: op2 - rn - !C == SBC op2, rn */
		if (type || imm5) { dp_reg(r, T_ORR, 0, 12, 15, rmh, type, imm5); rmh = 12; }
		int dh = rd == 15 ? 12 : dst_reg(rd, 11);
		dp_reg(r, T_SBC, s, dh, rmh, rnh, 0, 0);
		if (rd == 15) goto jump;
		write_reg(r, rd, dh);
		return;
	}
	{
		int t2 = arm_to_t2[opc];
		int dh = test ? 15 : rd == 15 ? 12 : dst_reg(rd, 11);
		int rnf = (opc == 13 || opc == 15) ? 15 : rnh;
		if (use_imm) dp_imm(r, t2, test ? 1 : s, dh, rnf, enc);
		else dp_reg(r, t2, test ? 1 : s, dh, rnf, rmh, type, imm5);
		if (fix_carry >= 0) set_carry(r, fix_carry);
		if (test) return;
		if (rd == 15) goto jump;
		write_reg(r, rd, dh);
		return;
	}
jump:
	bic3(r, 12);  /* stays in ARM: no interworking on ARMv4T data processing */
	end_charge(c, in);
	b_helper(r, REC_H_DISPATCH);
}

static void arm_mul(ctx_t *c, uint32_t pc, uint32_t op) {
	gba_rec_t *r = c->r;
	int rd = (op >> 16) & 0xF, rn = (op >> 12) & 0xF, rs = (op >> 8) & 0xF, rm = op & 0xF;
	int a = src_reg(r, rm, 11, pc + 8), b = src_reg(r, rs, 12, pc + 8);
	int dh = dst_reg(rd, 11);
	if (op & 0x00200000) {
		int acc = src_reg(r, rn, 14, pc + 8);
		e32(r, 0xFB00 | (uint32_t) a, ((uint32_t) acc << 12) | ((uint32_t) dh << 8) | (uint32_t) b);  /* mla */
	} else {
		e32(r, 0xFB00 | (uint32_t) a, 0xF000 | ((uint32_t) dh << 8) | (uint32_t) b);                  /* mul */
	}
	if (op & 0x00100000) dp_reg(r, T_AND, 1, 15, dh, dh, 0, 0);  /* tst: N,Z; C,V kept (as the interpreter) */
	write_reg(r, rd, dh);
}

/* single transfers (word/byte) and halfword transfers */
static void arm_transfer(ctx_t *c, uint32_t pc, uint32_t op, info_t in, int half) {
	gba_rec_t *r = c->r;
	int p = (op >> 24) & 1, u = (op >> 23) & 1, w = (op >> 21) & 1, l = (op >> 20) & 1;
	int rn = (op >> 16) & 0xF, rd = (op >> 12) & 0xF;
	int need_wb = !p || w;
	int base = src_reg(r, rn, 11, pc + 8);
	/* offset: immediate, or a register (word/byte: with an immediate shift) */
	int imm_off, reg_off = -1, type = 0, imm5 = 0;
	uint32_t imm = 0;
	if (half) {
		imm_off = (op >> 22) & 1;
		if (imm_off) imm = ((op >> 4) & 0xF0) | (op & 0xF);
		else reg_off = src_reg(r, op & 0xF, 14, pc + 8);
	} else {
		imm_off = !((op >> 25) & 1);
		if (imm_off) imm = op & 0xFFF;
		else { reg_off = src_reg(r, op & 0xF, 14, pc + 8); type = (op >> 5) & 3; imm5 = (op >> 7) & 31; }
	}
	/* r12 = address; scratch2 = written-back base */
	#define OFFSET_INTO(dst) do { \
		if (imm_off) { if (u) addw(r, dst, base, imm); else subw(r, dst, base, imm); } \
		else dp_reg(r, u ? T_ADD : T_SUB, 0, dst, base, reg_off, type, imm5); \
	} while (0)
	if (p) OFFSET_INTO(12); else mov_reg(r, 12, base);
	if (need_wb && !(l && rn == rd)) {
		if (p) str_ctx(r, 12, REC_CTX_SCRATCH2);
		else { OFFSET_INTO(11); str_ctx(r, 11, REC_CTX_SCRATCH2); }
	}
	#undef OFFSET_INTO
	int h;
	if (l) {
		if (half) {
			int sh = (op >> 5) & 3;
			h = sh == 1 ? REC_H_LD16R : sh == 2 ? REC_H_LDS8 : REC_H_LDS16;
		} else {
			h = (op & (1u << 22)) ? REC_H_LD8 : REC_H_LD32R;
		}
		call_helper(c, h);
		if (need_wb && rn != rd) {
			ldr_ctx(r, 11, REC_CTX_SCRATCH2);
			write_reg(r, rn, 11);
		}
		if (rd == 15) {
			bic3(r, 12);
			end_charge(c, in);
			b_helper(r, REC_H_DISPATCH);
			return;
		}
		write_reg(r, rd, 12);
		return;
	}
	h = half ? REC_H_ST16 : (op & (1u << 22)) ? REC_H_ST8 : REC_H_ST32;
	int v = src_reg(r, rd, 11, pc + 12);
	mov_reg(r, 11, v);
	call_helper(c, h);
	if (need_wb) {
		ldr_ctx(r, 11, REC_CTX_SCRATCH2);
		write_reg(r, rn, 11);
	}
}

static void arm_block(ctx_t *c, uint32_t pc, uint32_t op, info_t in) {
	gba_rec_t *r = c->r;
	int p = (op >> 24) & 1, u = (op >> 23) & 1, w = (op >> 21) & 1, l = (op >> 20) & 1;
	int rn = (op >> 16) & 0xF;
	uint32_t list = op & 0xFFFF, n = (uint32_t) __builtin_popcount(list), k = 0;
	int base = src_reg(r, rn, 11, pc + 8);
	if (u) addw(r, 11, base, p ? 4 : 0);
	else subw(r, 11, base, p ? 4 * n : 4 * n - 4);
	str_ctx(r, 11, REC_CTX_SCRATCH);
	int first = 1;
	for (int reg = 0; reg < 16; ++reg) {
		if (!(list & (1u << reg))) continue;
		ldr_ctx(r, 12, REC_CTX_SCRATCH);
		addw(r, 12, 12, 4 * k++);
		if (l) {
			call_helper(c, REC_H_LD32A);
			if (reg == 15) str_ctx(r, 12, REC_CTX_SCRATCH2);
			else write_reg(r, reg, 12);
		} else {
			if (reg == rn && !first && w) {
				int b2 = src_reg(r, rn, 11, pc + 8);
				if (u) addw(r, 11, b2, 4 * n); else subw(r, 11, b2, 4 * n);
			} else {
				int v = src_reg(r, reg, 11, pc + 12);
				mov_reg(r, 11, v);
			}
			call_helper(c, REC_H_ST32);
		}
		first = 0;
	}
	if (w && !(l && (list & (1u << rn)))) {
		int b2 = src_reg(r, rn, 11, pc + 8);
		if (u) addw(r, 11, b2, 4 * n); else subw(r, 11, b2, 4 * n);
		write_reg(r, rn, 11);
	}
	if (l && (list & 0x8000)) {
		ldr_ctx(r, 12, REC_CTX_SCRATCH2);
		bic3(r, 12);  /* LDM to pc: no interworking on ARMv4T */
		end_charge(c, in);
		b_helper(r, REC_H_DISPATCH);
	}
}

static void arm_body(ctx_t *c, uint32_t pc, uint32_t op, info_t in) {
	gba_rec_t *r = c->r;
	switch ((op >> 25) & 7) {
	case 0:
		if ((op & 0x0FFFFFF0) == 0x012FFF10) {
			int s = src_reg(r, op & 0xF, 12, pc + 8);
			mov_reg(r, 12, s);
			end_charge(c, in);
			b_helper(r, REC_H_DISPATCH);
			return;
		}
		if ((op & 0x0FC000F0) == 0x00000090) { arm_mul(c, pc, op); return; }
		if ((op & 0x0E000090) == 0x00000090 && (op & 0x60)) { arm_transfer(c, pc, op, in, 1); return; }
		arm_dp(c, pc, op, in);
		return;
	case 1:
		arm_dp(c, pc, op, in);
		return;
	case 2: case 3:
		arm_transfer(c, pc, op, in, 0);
		return;
	case 4:
		arm_block(c, pc, op, in);
		return;
	default: { /* 5: B / BL */
		uint32_t target = (uint32_t) ((int32_t) (pc + 8) + (sx(op & 0xFFFFFF, 24) * 4));
		if (op & 0x01000000) { /* BL call; .word lr; B.W target */
			c->pending += in.cost;
			call_helper(c, REC_H_CALL);
			e32(r, (pc + 4) & 0xFFFF, (pc + 4) >> 16);
		} else {
			end_charge(c, in);
		}
		bw_guest(c, target);
		return;
	}
	}
}

/* ---------------------------------------------------------------- per-instruction */
/* code-size accounting by kind (gba_rec_size_report) */
enum { SZ_VERBATIM, SZ_HIREG, SZ_LDRPC, SZ_LDST, SZ_SPREL, SZ_ADDR, SZ_PUSH, SZ_POP, SZ_LDMSTM,
       SZ_BCOND, SZ_SWI, SZ_B, SZ_BL, SZ_ARM, SZ_INTERP, SZ_CHECK, SZ_FLUSH, SZ_STUB, SZ_N };
#if REC_STATS
static const char *const sz_name[SZ_N] = { "thumb verbatim", "hi-reg/bx", "ldr pc-rel", "load/store",
	"sp-relative", "add pc/sp", "push", "pop", "ldmia/stmia", "b<cond>", "swi", "b", "bl", "arm",
	"interp stubs", "checkpoints", "cycle flush (in the above)", "dispatch stubs" };
static uint32_t sz_bytes[SZ_N], sz_count[SZ_N];
#define SZ_ADD(k, bytes) (sz_bytes[k] += (bytes), ++sz_count[k])
static void stats_reset(void) {
	memset(sz_bytes, 0, sizeof sz_bytes);
	memset(sz_count, 0, sizeof sz_count);
	flush_bytes = flush_count = 0;
}
#else
#define SZ_ADD(k, bytes) ((void) 0)
static void stats_reset(void) {}
#endif

#if REC_STATS
static int thumb_kind(uint16_t hw) {
	switch (hw >> 13) {
	case 0: case 1: return SZ_VERBATIM;
	case 2:
		if ((hw >> 10) == 0x10) return SZ_VERBATIM;
		if ((hw >> 10) == 0x11) return SZ_HIREG;
		if ((hw >> 11) == 9) return SZ_LDRPC;
		return SZ_LDST;
	case 3: return SZ_LDST;
	case 4: return (hw >> 12) == 8 ? SZ_LDST : SZ_SPREL;
	case 5:
		if ((hw >> 12) == 10 || (hw >> 8) == 0xB0) return SZ_ADDR;
		return (hw & 0x0800) ? SZ_POP : SZ_PUSH;
	case 6: return (hw >> 12) == 12 ? SZ_LDMSTM : (((hw >> 8) & 0xF) == 0xF ? SZ_SWI : SZ_BCOND);
	default: return ((hw >> 11) & 3) == 0 ? SZ_B : SZ_BL;
	}
}

void gba_rec_size_report(const gba_rec_t *r, void (*out)(const char *line)) {
	char line[160];
	sz_bytes[SZ_FLUSH] = flush_bytes;
	sz_count[SZ_FLUSH] = flush_count;
	for (int k = 0; k < SZ_N; ++k) {
		if (!sz_count[k]) continue;
		snprintf(line, sizeof(line), "  %-28s %7u x  %8u bytes  (%5.1f B each, %4.1f%%)", sz_name[k], (unsigned) sz_count[k],
		         (unsigned) sz_bytes[k], (double) sz_bytes[k] / sz_count[k], 100.0 * sz_bytes[k] / r->size);
		out(line);
	}
}
#else
void gba_rec_size_report(const gba_rec_t *r, void (*out)(const char *line)) { (void) r; (void) out; }
#endif

static void emit_thumb_body_counted(ctx_t *c, uint32_t pc, uint16_t hw, uint16_t hw2, info_t in);

static void emit_thumb(ctx_t *c, uint32_t pc, uint16_t hw, uint16_t hw2, info_t in) {
#if REC_STATS
	uint32_t before = c->r->size;
	int k = in.kind == K_INTERP ? SZ_INTERP : thumb_kind(hw);
	emit_thumb_body_counted(c, pc, hw, hw2, in);
	SZ_ADD(k, c->r->size - before);
#else
	emit_thumb_body_counted(c, pc, hw, hw2, in);
#endif
}

static void emit_thumb_body_counted(ctx_t *c, uint32_t pc, uint16_t hw, uint16_t hw2, info_t in) {
	if (in.kind == K_INTERP) {
		flush(c);  /* the interpreter charges this instruction itself */
		interp_stub(c->r, pc | 1);
		return;
	}
	thumb_body(c, pc, hw, hw2, in);
	if (in.kind == K_NORMAL) c->pending += in.cost;
}

static void emit_arm(ctx_t *c, uint32_t pc, uint32_t op, info_t in) {
	gba_rec_t *r = c->r;
	++r->n_arm;
	uint32_t cond = op >> 28;
	if (in.kind == K_INTERP) {
		flush(c);
		/* MRS / MSR (register or immediate): through the SYSREG helper, and
		 * native code carries on -- IntrMain switches modes this way on
		 * every IRQ, ~150 a frame in the battle transitions (run 36) */
		if ((op & 0x0FBF0FFFu) == 0x010F0000u || (op & 0x0FB0FFF0u) == 0x0120F000u ||
		    (op & 0x0FB0F000u) == 0x0320F000u) {
			mov32_fixed(r, 12, pc);
			call_helper(c, REC_H_SYSREG);
			++r->n_sysreg;
			return;
		}
		interp_stub(r, pc);
		return;
	}
	if (cond == 0xE) {
		arm_body(c, pc, op, in);
		if (in.kind == K_NORMAL) c->pending += in.cost;
		return;
	}
	/* conditional: b<!cond> skip; body; charge cost; b end; skip: charge 1; end: */
	flush(c);
	uint32_t at_bcc = r->size;
	e32(r, 0, 0);
	arm_body(c, pc, op, in);
	uint32_t at_b = 0;
	if (in.kind == K_NORMAL) {
		c->pending += in.cost;
		flush(c);
		at_b = r->size;
		e16(r, 0xE000);  /* b end (patched) */
	}
	uint32_t skip = r->size;
	subw(r, 9, 9, 1);
	enc_bcc_w(r, at_bcc, skip, cond ^ 1);
	if (in.kind == K_NORMAL) {
		uint32_t end = r->size;
		int32_t off = (int32_t) (end - (at_b + 4)) / 2;
		put16(r, at_b, 0xE000 | ((uint32_t) off & 0x7FF));
	}
}

/* ---------------------------------------------------------------- segments */
typedef struct { uint32_t start, end, thumb; } grange_t;

/* recipe CODE range k as it lies in segment si (0 = the ROM code, then each
 * COPY at its RAM address); 0 if it isn't there */
static int seg_range(const gba_rec_t *r, int si, uint32_t k, grange_t *out) {
	const gba_recipe_t *rc = r->rc;
	const gba_rc_range_t *g = &rc->code[k];
	if (si == 0) {
		if (g->start < 0x08000000u || g->end > 0x0A000000u) return 0;
		out->start = g->start; out->end = g->end; out->thumb = g->thumb;
		return 1;
	}
	const gba_rc_copy_t *cp = &rc->copies[si - 1];
	uint32_t a = g->start > cp->src ? g->start : cp->src;
	uint32_t b = g->end < cp->src + cp->len ? g->end : cp->src + cp->len;
	if (a >= b) return 0;
	out->start = cp->dst + (a - cp->src); out->end = cp->dst + (b - cp->src); out->thumb = g->thumb;
	return 1;
}

static void mark(ctx_t *c, uint32_t a, uint8_t f) {
	if (INR(c->s, a)) c->flags[IDX(c->s, a)] |= f;
}

static void analyse(ctx_t *c, int si) {
	gba_rec_t *r = c->r;
	grange_t g;
	for (uint32_t k = 0; k < r->rc->n_code; ++k) {
		if (r->progress && !(k & 511)) r->progress(r->progress_arg, 0, k, r->rc->n_code);
		if (!seg_range(r, si, k, &g)) continue;
		for (uint32_t pc = g.start; pc < g.end;) {
			c->flags[IDX(c->s, pc)] |= F_INSN | (g.thumb ? F_THUMB : 0);
			if (g.thumb) {
				uint16_t hw = g16(c, pc);
				int have2 = pc + 2 < g.end;
				uint16_t hw2 = have2 ? g16(c, pc + 2) : 0;
				info_t in = thumb_info(hw, hw2, have2);
				if ((hw >> 11) == 0x1E && in.size == 4) {
					uint32_t t = (uint32_t) ((int32_t) (pc + 4) + (sx(hw & 0x7FF, 11) * 4096)) + ((uint32_t) (hw2 & 0x7FF) << 1);
					mark(c, t, F_BLOCK | F_CKPT);
					mark(c, pc + 4, F_BLOCK | F_ALLOWED);
					c->flags[IDX(c->s, pc + 2)] |= F_BLSUF;
				} else if ((hw >> 12) == 0xD && ((hw >> 8) & 0xF) < 0xE) {
					uint32_t t = (uint32_t) ((int32_t) (pc + 4) + sx(hw & 0xFF, 8) * 2);
					mark(c, t, F_BLOCK | (t <= pc ? F_CKPT : 0));
				} else if ((hw >> 11) == 0x1C) {
					uint32_t t = (uint32_t) ((int32_t) (pc + 4) + sx(hw & 0x7FF, 11) * 2);
					mark(c, t, F_BLOCK | (t <= pc ? F_CKPT : 0));
				} else if ((hw >> 11) == 0x14) { /* adr: a code address the code computes */
					mark(c, ((pc + 4) & ~3u) + (hw & 0xFFu) * 4, F_BLOCK | F_CKPT | F_ALLOWED);
				}
				/* a conditional branch falls through without ending the block */
				int bcond = (hw >> 12) == 0xD && ((hw >> 8) & 0xF) < 0xE;
				if (in.kind != K_NORMAL && !bcond) mark(c, pc + (uint32_t) in.size, F_BLOCK | (in.kind == K_INTERP ? F_RESUME : 0));
				pc += (uint32_t) in.size;
			} else {
				uint32_t op = g32(c, pc);
				info_t in = arm_info(op);
				if (((op >> 25) & 7) == 5 && (op >> 28) != 0xF) {
					uint32_t t = (uint32_t) ((int32_t) (pc + 8) + (sx(op & 0xFFFFFF, 24) * 4));
					int bl = (op >> 24) & 1;
					mark(c, t, F_BLOCK | ((bl || t <= pc) ? F_CKPT : 0));
					if (bl) mark(c, pc + 4, F_BLOCK | F_ALLOWED);
				}
				if ((op & 0x0FEF0000) == 0x028F0000 || (op & 0x0FEF0000) == 0x024F0000) { /* adr */
					uint32_t rot = ((op >> 8) & 0xF) * 2, v = ror32(op & 0xFF, rot);
					uint32_t t = ((op >> 21) & 0xF) == 4 ? pc + 8 + v : pc + 8 - v;
					mark(c, t & ~1u, F_BLOCK | F_CKPT | F_ALLOWED);
				}
				if ((op & 0x0FFFFFFF) == 0x01A0E00F) mark(c, pc + 8, F_BLOCK | F_ALLOWED); /* mov lr, pc */
				if (in.kind != K_NORMAL) mark(c, pc + 4, F_BLOCK | (in.kind == K_INTERP ? F_RESUME : 0));
				pc += 4;
			}
		}
	}
}

/* ---------------------------------------------------------------- block table */
/* Every halfword that will start a block (an instruction, not a BL's second
 * half, flagged a block start) gets a bit in bmap; boff holds their code
 * offsets in address order (pass B fills it), brank the running count per 256
 * halfwords, so a block's place in boff is brank + a popcount. */
static int build_blocks(gba_rec_seg_t *s) {
	uint32_t n = (s->hi - s->lo) >> 1, nw = (n + 31) / 32, ng = (nw + 7) / 8;
	s->bmap = calloc(nw + 1, sizeof(uint32_t));
	s->brank = malloc((ng + 1) * sizeof(uint32_t));
	if (!s->bmap || !s->brank) return -1;
	for (uint32_t i = 0; i < n; ++i) {
		if ((s->flags[i] & (F_INSN | F_BLSUF | F_BLOCK)) == (F_INSN | F_BLOCK)) s->bmap[i >> 5] |= 1u << (i & 31);
	}
	uint32_t cnt = 0;
	for (uint32_t gi = 0; gi < ng; ++gi) {
		s->brank[gi] = cnt;
		for (uint32_t k = gi * 8; k < gi * 8 + 8 && k < nw; ++k) cnt += (uint32_t) __builtin_popcount(s->bmap[k]);
	}
	s->brank[ng] = cnt;
	s->nblk = cnt;
	s->boff = malloc((cnt + 1) * sizeof(uint32_t));
	return s->boff ? 0 : -1;
}

static uint32_t rank(const gba_rec_seg_t *s, uint32_t i) {
	uint32_t w = i >> 5, n = s->brank[i >> 8];
	for (uint32_t k = (i >> 8) << 3; k < w; ++k) n += (uint32_t) __builtin_popcount(s->bmap[k]);
	return n + (uint32_t) __builtin_popcount(s->bmap[w] & ((1u << (i & 31)) - 1u));
}

static int is_block(const gba_rec_seg_t *s, uint32_t i) { return (s->bmap[i >> 5] >> (i & 31)) & 1; }

static const gba_rec_seg_t *find_seg(const gba_rec_t *r, uint32_t pc) {
	for (int i = 0; i < r->nseg; ++i) {
		if (INR(&r->seg[i], pc)) return &r->seg[i];
	}
	return NULL;
}

/* guest pc|T -> host address from the block table (0 = no native code in that
 * mode there); *not_block: it has native code, but isn't a block start, so
 * only the full map knows where */
static uint32_t lookup_blk(const gba_rec_t *r, uint32_t pc_t, int *not_block) {
	uint32_t pc = pc_t & ~1u;
	const gba_rec_seg_t *s = find_seg(r, pc);
	if (!s) return 0;
	uint32_t i = IDX(s, pc);
	uint8_t f = s->flags[i];
	if (!(f & F_MAPPED) || ((f & F_THUMB) ? 1u : 0u) != (pc_t & 1)) return 0;
	if (!(pc_t & 1) && (pc & 3)) return 0;
	if (!is_block(s, i)) {
		*not_block = 1;
		return 0;
	}
	return r->host_base + s->boff[rank(s, i)];
}

/* a direct branch's target in pass C (every one is a block start of its own
 * segment, marked by analyse) */
static uint32_t resolve(ctx_t *c, uint32_t pc_t) {
	int not_block = 0;
	uint32_t host = lookup_blk(c->r, pc_t, &not_block);
	if (not_block) c->fail = 1;
	return host;
}

/* ---------------------------------------------------------------- emit */
static void emit_segment(ctx_t *c, int si) {
	gba_rec_t *r = c->r;
	gba_rec_seg_t *s = c->s;
	grange_t g;
	for (uint32_t k = 0; k < r->rc->n_code; ++k) {
		if (r->progress && !(k & 511)) r->progress(r->progress_arg, c->pass == PASS_SIZE ? 1 : 2, k, r->rc->n_code);
		if (!seg_range(r, si, k, &g)) continue;
		for (uint32_t pc = g.start; pc < g.end;) {
			sink_pages(c);   /* (the previous instruction is complete) */
			uint32_t i = IDX(s, pc);
			uint32_t step = g.thumb ? 2 : 4;
			if (!(c->flags[i] & F_INSN) || (c->flags[i] & F_BLSUF)) { pc += 2; continue; }
			uint32_t pc_t = pc | (g.thumb ? 1u : 0u);
			if (c->pass == PASS_SIZE) {
				c->flags[i] |= F_MAPPED;
				if (c->flags[i] & F_BLOCK) s->boff[rank(s, i)] = r->size;
			} else {
				if ((c->flags[i] & F_BLOCK) && s->boff[rank(s, i)] != r->size) c->fail = 1;   /* B and C disagree */
				if (s->map) s->map[i] = r->size + 1;
			}
			++r->n_insn;
			if (c->flags[i] & F_BLOCK) {
				++r->n_blocks;
				if (pc == r->idle_pc || (r->twait_pc && pc == r->twait_pc) || (r->fprog_pc && pc == r->fprog_pc) ||
				    (r->mix_pc && pc == r->mix_pc) || (r->irq_ret_pc && pc == r->irq_ret_pc)) {
					interp_stub(r, pc_t);
					pc += step;
					continue;
				}
				if (c->flags[i] & F_CKPT) {
#if REC_STATS
					uint32_t b0 = r->size;
					emit_check(r, pc_t);
					SZ_ADD(SZ_CHECK, r->size - b0);
#else
					emit_check(r, pc_t);
#endif
					++r->n_ckpt;
				}
			}
			if (g.thumb) {
				uint16_t hw = g16(c, pc);
				int have2 = pc + 2 < g.end;
				uint16_t hw2 = have2 ? g16(c, pc + 2) : 0;
				info_t in = thumb_info(hw, hw2, have2);
				emit_thumb(c, pc, hw, hw2, in);
				pc += (uint32_t) in.size;
			} else {
				uint32_t op = g32(c, pc);
#if REC_STATS
				uint32_t b0 = r->size;
				emit_arm(c, pc, op, arm_info(op));
				SZ_ADD(SZ_ARM, r->size - b0);
#else
				emit_arm(c, pc, op, arm_info(op));
#endif
				pc += 4;
			}
			if (pc >= g.end || (c->flags[IDX(s, pc)] & F_BLOCK)) flush(c);
		}
		flush(c);
	}
}

static void stats_zero(gba_rec_t *r) {
	r->n_insn = r->n_arm = r->n_verbatim = r->n_blocks = r->n_ckpt = r->n_interp = r->n_stub = r->n_sysreg = 0;
	stats_reset();
}

int gba_rec_translate(gba_rec_t *r) {
	const gba_recipe_t *rc = r->rc;
	ctx_t c;
	memset(&c, 0, sizeof(c));
	c.r = r;
	cur = &c;
	int seg_si[REC_MAX_SEG];
	uint8_t *win = NULL;
	r->nseg = 0;
	r->size = 0;
	int nseg = 1 + (int) rc->n_copies;
	if (nseg > REC_MAX_SEG) nseg = REC_MAX_SEG;

	/* A: each segment's extent and flags, then its block table */
	for (int si = 0; si < nseg; ++si) {
		gba_rec_seg_t *s = &r->seg[r->nseg];
		grange_t g;
		int any = 0;
		memset(s, 0, sizeof(*s));
		s->lo = 0xFFFFFFFFu;
		for (uint32_t k = 0; k < rc->n_code; ++k) {
			if (!seg_range(r, si, k, &g)) continue;
			any = 1;
			if (g.start < s->lo) s->lo = g.start;
			if (g.end > s->hi) s->hi = g.end;
		}
		if (!any) continue;
		seg_si[r->nseg++] = si;
		s->src = si == 0 ? s->lo : rc->copies[si - 1].src + (s->lo - rc->copies[si - 1].dst);
		uint32_t n = (s->hi - s->lo) >> 1;
		s->flags = calloc(n + 1, 1);
		if (!s->flags) goto fail;
		c.s = s;
		c.flags = s->flags;
		analyse(&c, si);
		for (uint32_t k = 0; k < rc->n_entries; ++k) {
			uint32_t e = rc->entries[k];
			mark(&c, e & ~1u, F_BLOCK | F_CKPT | F_ALLOWED);
		}
		if (r->idle_pc) mark(&c, r->idle_pc, F_BLOCK | F_CKPT);
		if (r->twait_pc) mark(&c, r->twait_pc, F_BLOCK | F_CKPT);
		if (r->fprog_pc) mark(&c, r->fprog_pc, F_BLOCK | F_CKPT);
		if (r->mix_pc) mark(&c, r->mix_pc, F_BLOCK | F_CKPT);
		/* (already one: a recipe entry; its stub hands the return path to the interpreter's C) */
		if (r->irq_ret_pc) mark(&c, r->irq_ret_pc, F_BLOCK | F_CKPT);
		if (build_blocks(s)) goto fail;
	}
	if (!r->nseg) goto fail;

	/* B: sizes, through the window, the bytes dropped */
	win = malloc(WIN_SIZE);
	if (!win) goto fail;
	c.pass = PASS_SIZE;
	c.buf = win;
	c.mask = WIN_SIZE - 1;
	c.sent = 0;
	for (int j = 0; j < r->nseg; ++j) {
		c.s = &r->seg[j];
		c.flags = c.s->flags;
		emit_segment(&c, seg_si[j]);
	}
	sink_end(&c);
	if (c.fail) goto fail;
	c.main_size = r->size;
	for (int j = 0; j < r->nseg; ++j) {   /* every block start was emitted, so its offset is known */
		const gba_rec_seg_t *s = &r->seg[j];
		uint32_t n = (s->hi - s->lo) >> 1;
		for (uint32_t i = 0; i < n; ++i) {
			if (is_block(s, i) && !(s->flags[i] & F_MAPPED)) goto fail;
		}
	}

	/* C: the code, into r->code or out through the window */
	stats_zero(r);
	r->size = 0;
	c.pass = PASS_EMIT;
	c.sent = 0;
	if (!r->out) {
		c.buf = r->code;
		c.mask = ~0u;
		for (int j = 0; j < r->nseg; ++j) {
			gba_rec_seg_t *s = &r->seg[j];
			uint32_t n = (s->hi - s->lo) >> 1;
			s->map = calloc(n + 1, sizeof(uint32_t));
			s->ckpt = calloc((n + 7) / 8 + 1, 1);
			s->allowed = calloc((n + 7) / 8 + 1, 1);
			s->thumb = calloc((n + 7) / 8 + 1, 1);
			s->resume = calloc((n + 7) / 8 + 1, 1);
			if (!s->map || !s->ckpt || !s->allowed || !s->thumb || !s->resume) goto fail;
		}
	}
	for (int j = 0; j < r->nseg; ++j) {
		c.s = &r->seg[j];
		c.flags = c.s->flags;
		emit_segment(&c, seg_si[j]);
	}
	if (r->size != c.main_size) c.fail = 1;
	/* the dispatch stubs, one per branch to code that wasn't translated */
	for (uint32_t k = 0; k < c.nstub; ++k) {
		sink_pages(&c);
		mov32_fixed(r, 12, c.stub[k]);
		b_helper(r, REC_H_DISPATCH);
		++r->n_stub;
		SZ_ADD(SZ_STUB, 12);
	}
	sink_end(&c);
	if (c.fail) goto fail;
	if (!r->out) {   /* the full map's bitmaps (the host tools) */
		for (int j = 0; j < r->nseg; ++j) {
			gba_rec_seg_t *s = &r->seg[j];
			uint32_t n = (s->hi - s->lo) >> 1;
			for (uint32_t i = 0; i < n; ++i) {
				unsigned b = gba_rec_bits(s, i);
				uint8_t bit = (uint8_t) (1u << (i & 7));
				if (b & REC_B_CKPT) s->ckpt[i >> 3] |= bit;
				if (b & REC_B_ALLOWED) s->allowed[i >> 3] |= bit;
				if (b & REC_B_THUMB) s->thumb[i >> 3] |= bit;
				if (b & REC_B_RESUME) s->resume[i >> 3] |= bit;
			}
		}
	}
	free(win);
	free(c.stub);
	cur = NULL;
	return 0;

fail:
	free(win);
	free(c.stub);
	cur = NULL;
	return -1;
}

uint32_t gba_rec_rom_need(const gba_recipe_t *rc) {
	uint32_t end = 0;
	for (uint32_t k = 0; k < rc->n_code; ++k) {
		const gba_rc_range_t *g = &rc->code[k];
		if (g->start >= 0x08000000u && g->end <= 0x0A000000u && g->end > end) end = g->end;
	}
	for (uint32_t k = 0; k < rc->n_copies; ++k) {   /* (a copy's ranges lie inside its source) */
		if (rc->copies[k].src + rc->copies[k].len > end) end = rc->copies[k].src + rc->copies[k].len;
	}
	if (end < 0x08000000u) return 0;
	/* a Thumb "ldr rd, [pc, #imm]" reads up to pc + 4 + 1020 + 4 */
	return (end - 0x08000000u + 1028u + 4095u) & ~4095u;
}

unsigned gba_rec_bits(const gba_rec_seg_t *s, uint32_t i) {
	uint8_t f = s->flags[i];
	int translated = (f & F_MAPPED) != 0;
	unsigned b = translated ? REC_B_MAPPED : 0;
	/* the second half of a Thumb BL is never a stopping point: native code
	 * runs the pair as one instruction, so the interpreter must too */
	if ((!translated && !(f & F_BLSUF)) || (f & F_CKPT)) b |= REC_B_CKPT;
	if (translated && (f & F_ALLOWED)) b |= REC_B_ALLOWED;
	if (f & F_THUMB) b |= REC_B_THUMB;
	if (translated && (f & F_RESUME)) b |= REC_B_RESUME;
	return b;
}

uint32_t gba_rec_lookup(const gba_rec_t *r, uint32_t pc_t) {
	uint32_t pc = pc_t & ~1u;
	const gba_rec_seg_t *s = find_seg(r, pc);
	if (!s) return 0;
	if (!s->map) {
		int not_block = 0;
		return lookup_blk(r, pc_t, &not_block);
	}
	uint32_t i = IDX(s, pc);
	if (!s->map[i] || ((s->thumb[i >> 3] >> (i & 7)) & 1) != (pc_t & 1)) return 0;
	if (!(pc_t & 1) && (pc & 3)) return 0;
	return r->host_base + s->map[i] - 1;
}

int gba_rec_is_allowed(const gba_rec_t *r, uint32_t pc_t) {
	uint32_t pc = pc_t & ~1u;
	const gba_rec_seg_t *s = find_seg(r, pc);
	if (!s) return 0;
	return (gba_rec_bits(s, IDX(s, pc)) & REC_B_ALLOWED) && gba_rec_lookup(r, pc_t) != 0;
}

void gba_rec_free(gba_rec_t *r) {
	free(r->code);
	for (int i = 0; i < r->nseg; ++i) {
		gba_rec_seg_t *s = &r->seg[i];
		free(s->map);
		free(s->ckpt);
		free(s->allowed);
		free(s->resume);
		free(s->thumb);
		free(s->flags);
		free(s->bmap);
		free(s->brank);
		free(s->boff);
	}
	memset(r, 0, sizeof(*r));
}

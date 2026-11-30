/* ARMv4T (ARM7TDMI) interpreter. In-house code (GPLv3). See gba.h.
 *
 * Two jobs: the reference the recompiler is checked against (tools/gba_host
 * runs both and compares), and the device's fallback for code the recipe did
 * not list (docs/gba-emerald.md section 8). Clarity over speed.
 *
 * PC model: while an instruction at address A runs, r[15] reads as A+8 (ARM)
 * or A+4 (Thumb), and cpu.next_pc holds A+4 / A+2. Anything that writes the PC
 * writes next_pc instead.
 */
#include "gba.h"
#include <string.h>

#define CPU (g->cpu)
#define R (g->cpu.r)

static inline uint32_t ror32(uint32_t v, unsigned s) {
	s &= 31;
	return s ? (v >> s) | (v << (32 - s)) : v;
}

static int bank_of(uint32_t mode) {
	switch (mode & 0x1F) {
	case MODE_FIQ: return 1;
	case MODE_IRQ: return 2;
	case MODE_SVC: return 3;
	case MODE_ABT: return 4;
	case MODE_UND: return 5;
	default: return 0;
	}
}

/* In flash, not the code slice: core0 only, ~8 calls a frame. Its room went to
 * core1's picture code, which must never run from flash (docs/gba-emerald.md,
 * run 55: the red lines at map loads). */
void __attribute__((noinline)) gba_cpu_set_mode(gba_t *g, uint32_t mode) {
	int ob = bank_of(CPU.cpsr), nb = bank_of(mode);
	if (ob != nb) {
		CPU.bank_r13[ob] = R[13];
		CPU.bank_r14[ob] = R[14];
		CPU.bank_spsr[ob] = CPU.spsr;
		int of = ob == 1, nf = nb == 1;
		if (of != nf) {
			memcpy(CPU.bank_fiq[of], &R[8], 5 * sizeof(uint32_t));
			memcpy(&R[8], CPU.bank_fiq[nf], 5 * sizeof(uint32_t));
		}
		R[13] = CPU.bank_r13[nb];
		R[14] = CPU.bank_r14[nb];
		CPU.spsr = CPU.bank_spsr[nb];
	}
	CPU.cpsr = (CPU.cpsr & ~0x1Fu) | (mode & 0x1F);
}

static void write_cpsr(gba_t *g, uint32_t v) {
	gba_cpu_set_mode(g, v & 0x1F);
	CPU.cpsr = v;
}

void gba_cpu_reset(gba_t *g) {
	memset(&CPU, 0, sizeof(CPU));
	/* state the real BIOS leaves when it jumps to the cartridge */
	CPU.cpsr = MODE_SYS;
	CPU.bank_r13[2] = 0x03007FA0;  /* IRQ */
	CPU.bank_r13[3] = 0x03007FE0;  /* SVC */
	R[13] = 0x03007F00;
	CPU.next_pc = 0x08000000;
}

static void take_irq(gba_t *g) {
	uint32_t old = CPU.cpsr;
	gba_cpu_set_mode(g, MODE_IRQ);
	CPU.spsr = old;
	CPU.cpsr = (CPU.cpsr & ~PSR_T) | PSR_I;
	R[14] = CPU.next_pc + 4;
	CPU.next_pc = BIOS_IRQ_VECTOR;
}

/* ---------------------------------------------------------------- flags */
static inline int cond_pass(uint32_t cpsr, uint32_t c) {
	int n = !!(cpsr & PSR_N), z = !!(cpsr & PSR_Z), cy = !!(cpsr & PSR_C), v = !!(cpsr & PSR_V);
	switch (c) {
	case 0x0: return z;
	case 0x1: return !z;
	case 0x2: return cy;
	case 0x3: return !cy;
	case 0x4: return n;
	case 0x5: return !n;
	case 0x6: return v;
	case 0x7: return !v;
	case 0x8: return cy && !z;
	case 0x9: return !cy || z;
	case 0xA: return n == v;
	case 0xB: return n != v;
	case 0xC: return !z && n == v;
	case 0xD: return z || n != v;
	case 0xE: return 1;
	default: return 0;
	}
}

static inline void set_nz(gba_t *g, uint32_t r) {
	CPU.cpsr = (CPU.cpsr & ~(PSR_N | PSR_Z)) | (r & PSR_N) | (r ? 0 : PSR_Z);
}

static inline void set_c(gba_t *g, int c) {
	CPU.cpsr = c ? CPU.cpsr | PSR_C : CPU.cpsr & ~PSR_C;
}

static inline uint32_t do_add(gba_t *g, uint32_t a, uint32_t b, uint32_t cin, int s) {
	uint64_t wide = (uint64_t) a + b + cin;
	uint32_t r = (uint32_t) wide;
	if (s) {
		set_nz(g, r);
		set_c(g, wide >> 32);
		CPU.cpsr = (~(a ^ b) & (a ^ r) & 0x80000000u) ? CPU.cpsr | PSR_V : CPU.cpsr & ~PSR_V;
	}
	return r;
}

/* a - b - (1 - cin); cin = 1 for plain SUB/CMP */
static inline uint32_t do_sub(gba_t *g, uint32_t a, uint32_t b, uint32_t cin, int s) {
	uint32_t borrow = 1 - cin;
	uint32_t r = a - b - borrow;
	if (s) {
		set_nz(g, r);
		set_c(g, (uint64_t) a >= (uint64_t) b + borrow);
		CPU.cpsr = ((a ^ b) & (a ^ r) & 0x80000000u) ? CPU.cpsr | PSR_V : CPU.cpsr & ~PSR_V;
	}
	return r;
}

static inline void wreg(gba_t *g, int rd, uint32_t v) {
	if (rd == 15) {
		CPU.next_pc = v & ((CPU.cpsr & PSR_T) ? ~1u : ~3u);
	} else {
		R[rd] = v;
	}
}

/* ---------------------------------------------------------------- loads */
static inline uint32_t ld32_rot(gba_t *g, uint32_t a) {
	return ror32(gba_read32(g, a & ~3u), (a & 3) * 8);
}
static inline uint32_t ld16_rot(gba_t *g, uint32_t a) {
	uint32_t v = gba_read16(g, a & ~1u);
	return a & 1 ? ror32(v, 8) : v;
}
static inline uint32_t ld16_signed(gba_t *g, uint32_t a) {
	if (a & 1) {
		return (uint32_t) (int32_t) (int8_t) gba_read8(g, a);
	}
	return (uint32_t) (int32_t) (int16_t) gba_read16(g, a);
}

/* ---------------------------------------------------------------- ARM */
static uint32_t shifter(gba_t *g, uint32_t op, int *carry) {
	int c = !!(CPU.cpsr & PSR_C);
	if (op & 0x02000000) { /* immediate */
		uint32_t rot = ((op >> 8) & 0xF) * 2;
		uint32_t v = ror32(op & 0xFF, rot);
		*carry = rot ? (int) (v >> 31) : c;
		return v;
	}
	int rm = op & 0xF;
	int type = (op >> 5) & 3;
	uint32_t v = R[rm];
	uint32_t amt;
	if (op & 0x10) { /* shift by register: PC reads one instruction further */
		if (rm == 15) {
			v += 4;
		}
		amt = R[(op >> 8) & 0xF] & 0xFF;
		if (amt == 0) {
			*carry = c;
			return v;
		}
		switch (type) {
		case 0:
			if (amt < 32) { *carry = (v >> (32 - amt)) & 1; return v << amt; }
			*carry = amt == 32 ? (int) (v & 1) : 0;
			return 0;
		case 1:
			if (amt < 32) { *carry = (v >> (amt - 1)) & 1; return v >> amt; }
			*carry = amt == 32 ? (int) (v >> 31) : 0;
			return 0;
		case 2:
			if (amt < 32) { *carry = (v >> (amt - 1)) & 1; return (uint32_t) ((int32_t) v >> amt); }
			*carry = (int) (v >> 31);
			return v >> 31 ? 0xFFFFFFFFu : 0;
		default:
			amt &= 31;
			if (amt == 0) { *carry = (int) (v >> 31); return v; }
			*carry = (v >> (amt - 1)) & 1;
			return ror32(v, amt);
		}
	}
	amt = (op >> 7) & 31;
	switch (type) {
	case 0:
		if (amt == 0) { *carry = c; return v; }
		*carry = (v >> (32 - amt)) & 1;
		return v << amt;
	case 1:
		if (amt == 0) { *carry = (int) (v >> 31); return 0; }
		*carry = (v >> (amt - 1)) & 1;
		return v >> amt;
	case 2:
		if (amt == 0) { *carry = (int) (v >> 31); return v >> 31 ? 0xFFFFFFFFu : 0; }
		*carry = (v >> (amt - 1)) & 1;
		return (uint32_t) ((int32_t) v >> amt);
	default:
		if (amt == 0) { /* RRX */
			*carry = (int) (v & 1);
			return ((uint32_t) c << 31) | (v >> 1);
		}
		*carry = (v >> (amt - 1)) & 1;
		return ror32(v, amt);
	}
}

static int arm_data_proc(gba_t *g, uint32_t op) {
	int opc = (op >> 21) & 0xF;
	int s = (op >> 20) & 1;
	int rn = (op >> 16) & 0xF, rd = (op >> 12) & 0xF;
	int sc;
	uint32_t b = shifter(g, op, &sc);
	uint32_t a = R[rn];
	if (rn == 15 && !(op & 0x02000000) && (op & 0x10)) {
		a += 4;
	}
	int cin = !!(CPU.cpsr & PSR_C);
	int logic_s = s && rd != 15;
	int arith_s = s && rd != 15;
	uint32_t r = 0;
	int write = 1;
	switch (opc) {
	case 0x0: r = a & b; break;
	case 0x1: r = a ^ b; break;
	case 0x2: r = do_sub(g, a, b, 1, arith_s); break;
	case 0x3: r = do_sub(g, b, a, 1, arith_s); break;
	case 0x4: r = do_add(g, a, b, 0, arith_s); break;
	case 0x5: r = do_add(g, a, b, (uint32_t) cin, arith_s); break;
	case 0x6: r = do_sub(g, a, b, (uint32_t) cin, arith_s); break;
	case 0x7: r = do_sub(g, b, a, (uint32_t) cin, arith_s); break;
	case 0x8: r = a & b; write = 0; break;
	case 0x9: r = a ^ b; write = 0; break;
	case 0xA: do_sub(g, a, b, 1, 1); write = 0; break;
	case 0xB: do_add(g, a, b, 0, 1); write = 0; break;
	case 0xC: r = a | b; break;
	case 0xD: r = b; break;
	case 0xE: r = a & ~b; break;
	case 0xF: r = ~b; break;
	}
	int logical = opc <= 1 || opc == 8 || opc == 9 || opc >= 0xC;
	if (logical && (logic_s || (s && !write))) {
		set_nz(g, r);
		set_c(g, sc);
	}
	if (write) {
		if (rd == 15 && s) { /* exception return: CPSR = SPSR */
			write_cpsr(g, CPU.spsr);
			CPU.next_pc = r & ((CPU.cpsr & PSR_T) ? ~1u : ~3u);
		} else {
			wreg(g, rd, r);
		}
	}
	return rd == 15 && write ? 3 : 1;
}

static int arm_psr(gba_t *g, uint32_t op) {
	int spsr = (op >> 22) & 1;
	if ((op & 0x0FBF0FFF) == 0x010F0000) { /* MRS */
		R[(op >> 12) & 0xF] = spsr ? CPU.spsr : CPU.cpsr;
		return 1;
	}
	/* MSR */
	uint32_t v;
	if (op & 0x02000000) {
		v = ror32(op & 0xFF, ((op >> 8) & 0xF) * 2);
	} else {
		v = R[op & 0xF];
	}
	uint32_t mask = 0;
	if (op & (1 << 16)) mask |= 0x000000FF;
	if (op & (1 << 17)) mask |= 0x0000FF00;
	if (op & (1 << 18)) mask |= 0x00FF0000;
	if (op & (1 << 19)) mask |= 0xFF000000;
	if (spsr) {
		if (bank_of(CPU.cpsr)) {
			CPU.spsr = (CPU.spsr & ~mask) | (v & mask);
		}
	} else {
		if ((CPU.cpsr & 0x1F) == MODE_USR) {
			mask &= 0xFF000000;
		}
		uint32_t nv = (CPU.cpsr & ~mask) | (v & mask);
		nv = (nv & ~PSR_T) | (CPU.cpsr & PSR_T); /* MSR never changes the state bit */
		write_cpsr(g, nv);
	}
	return 1;
}

static int arm_halfword(gba_t *g, uint32_t op) {
	int p = (op >> 24) & 1, u = (op >> 23) & 1, w = (op >> 21) & 1, l = (op >> 20) & 1;
	int rn = (op >> 16) & 0xF, rd = (op >> 12) & 0xF;
	int sh = (op >> 5) & 3;
	uint32_t off = (op & 0x00400000) ? (((op >> 4) & 0xF0) | (op & 0xF)) : R[op & 0xF];
	uint32_t base = R[rn];
	uint32_t addr = p ? (u ? base + off : base - off) : base;
	uint32_t wb = u ? base + off : base - off;
	if (l) {
		uint32_t v = sh == 1 ? ld16_rot(g, addr) : sh == 2 ? (uint32_t) (int32_t) (int8_t) gba_read8(g, addr) : ld16_signed(g, addr);
		if (!p || w) {
			if (rn != rd) {
				R[rn] = wb;
			}
		}
		wreg(g, rd, v);
		return 3;
	}
	uint32_t v = R[rd] + (rd == 15 ? 4 : 0);
	gba_write16(g, addr & ~1u, (uint16_t) v);
	if (!p || w) {
		R[rn] = wb;
	}
	return 2;
}

static int arm_single(gba_t *g, uint32_t op) {
	int i = (op >> 25) & 1, p = (op >> 24) & 1, u = (op >> 23) & 1, bt = (op >> 22) & 1;
	int w = (op >> 21) & 1, l = (op >> 20) & 1;
	int rn = (op >> 16) & 0xF, rd = (op >> 12) & 0xF;
	uint32_t off;
	if (i) {
		/* register offset with an immediate shift. In this encoding bit 25 set
		 * means "register", the opposite of data processing, so clear it before
		 * handing the word to shifter(). */
		int dummy;
		off = shifter(g, op & ~0x02000010u, &dummy);
	} else {
		off = op & 0xFFF;
	}
	uint32_t base = R[rn];
	uint32_t addr = p ? (u ? base + off : base - off) : base;
	uint32_t wb = u ? base + off : base - off;
	if (l) {
		uint32_t v = bt ? gba_read8(g, addr) : ld32_rot(g, addr);
		if (!p || w) {
			if (rn != rd) {
				R[rn] = wb;
			}
		}
		wreg(g, rd, v);
		return rd == 15 ? 5 : 3;
	}
	uint32_t v = R[rd] + (rd == 15 ? 4 : 0);
	if (bt) {
		gba_write8(g, addr, (uint8_t) v);
	} else {
		gba_write32(g, addr & ~3u, v);
	}
	if (!p || w) {
		R[rn] = wb;
	}
	return 2;
}

static int arm_block(gba_t *g, uint32_t op) {
	int p = (op >> 24) & 1, u = (op >> 23) & 1, s = (op >> 22) & 1, w = (op >> 21) & 1, l = (op >> 20) & 1;
	int rn = (op >> 16) & 0xF;
	uint32_t list = op & 0xFFFF;
	uint32_t base = R[rn];
	int n = __builtin_popcount(list);
	if (!list) { /* ARMv4 quirk: transfers r15, base moves by 0x40 */
		list = 1u << 15;
		n = 16;
	}
	uint32_t start, nbase;
	if (u) {
		start = p ? base + 4 : base;
		nbase = base + 4u * (uint32_t) n;
	} else {
		start = p ? base - 4u * (uint32_t) n : base - 4u * (uint32_t) n + 4;
		nbase = base - 4u * (uint32_t) n;
	}
	/* S bit without PC in a load: user-bank registers (rare; approximated) */
	int user_bank = s && !(l && (list & 0x8000));
	uint32_t saved_mode = CPU.cpsr & 0x1F;
	if (user_bank && bank_of(saved_mode)) {
		gba_cpu_set_mode(g, MODE_SYS);
	}
	uint32_t a = start;
	int first = 1;
	for (int r = 0; r < 16; ++r) {
		if (!(list & (1u << r))) {
			continue;
		}
		if (l) {
			uint32_t v = gba_read32(g, a & ~3u);
			if (r == 15) {
				if (s) {
					write_cpsr(g, CPU.spsr);
				}
				CPU.next_pc = v & ((CPU.cpsr & PSR_T) ? ~1u : ~3u);
			} else {
				R[r] = v;
			}
		} else {
			uint32_t v = R[r] + (r == 15 ? 4 : 0);
			if (r == rn && !first && w) {
				v = nbase; /* base stored after the first transfer: the new value */
			}
			gba_write32(g, a & ~3u, v);
		}
		first = 0;
		a += 4;
	}
	if (user_bank && bank_of(saved_mode)) {
		gba_cpu_set_mode(g, saved_mode);
	}
	if (w && !(l && (list & (1u << rn)))) {
		R[rn] = nbase;
	}
	return n + 2;
}

/* Flash, not inlined into gba_cpu_run's SRAM copy: with the IRQ path in C
 * (irq_fast below) Emerald interprets almost no ARM code (the BIOS stub was
 * ~1,600 interpreted ARM instructions a frame in the battle transitions, now
 * ~0), and its ~3.5 KB (with shifter) pay for irq_fast in SRAM. The Thumb
 * interpreter stays in gba_cpu_run. */
static int __attribute__((noinline)) step_arm(gba_t *g, uint32_t pc) {
	uint32_t op = gba_read32(g, pc);
	if (pc < GBA_BIOS_SIZE) {
		CPU.last_bios_fetch = op;
	}
	R[15] = pc + 8;
	CPU.next_pc = pc + 4;
	if (!cond_pass(CPU.cpsr, op >> 28)) {
		return 1;
	}
	switch ((op >> 25) & 7) {
	case 0:
		if ((op & 0x0FFFFFF0) == 0x012FFF10) { /* BX */
			uint32_t t = R[op & 0xF];
			if (t & 1) {
				CPU.cpsr |= PSR_T;
				CPU.next_pc = t & ~1u;
			} else {
				CPU.next_pc = t & ~3u;
			}
			return 3;
		}
		if ((op & 0x0FC000F0) == 0x00000090) { /* MUL / MLA */
			int rd = (op >> 16) & 0xF, rn = (op >> 12) & 0xF, rs = (op >> 8) & 0xF, rm = op & 0xF;
			uint32_t r = R[rm] * R[rs] + ((op & 0x00200000) ? R[rn] : 0);
			R[rd] = r;
			if (op & 0x00100000) {
				set_nz(g, r);
			}
			return 3;
		}
		if ((op & 0x0F8000F0) == 0x00800090) { /* UMULL / UMLAL / SMULL / SMLAL */
			int hi = (op >> 16) & 0xF, lo = (op >> 12) & 0xF, rs = (op >> 8) & 0xF, rm = op & 0xF;
			uint64_t r;
			if (op & 0x00400000) {
				r = (uint64_t) ((int64_t) (int32_t) R[rm] * (int64_t) (int32_t) R[rs]);
			} else {
				r = (uint64_t) R[rm] * (uint64_t) R[rs];
			}
			if (op & 0x00200000) {
				r += ((uint64_t) R[hi] << 32) | R[lo];
			}
			R[lo] = (uint32_t) r;
			R[hi] = (uint32_t) (r >> 32);
			if (op & 0x00100000) {
				CPU.cpsr = (CPU.cpsr & ~(PSR_N | PSR_Z)) | ((uint32_t) (r >> 32) & PSR_N) | (r ? 0 : PSR_Z);
			}
			return 4;
		}
		if ((op & 0x0FB00FF0) == 0x01000090) { /* SWP / SWPB */
			int rn = (op >> 16) & 0xF, rd = (op >> 12) & 0xF, rm = op & 0xF;
			uint32_t a = R[rn];
			if (op & 0x00400000) {
				uint8_t t = gba_read8(g, a);
				gba_write8(g, a, (uint8_t) R[rm]);
				R[rd] = t;
			} else {
				uint32_t t = ld32_rot(g, a);
				gba_write32(g, a & ~3u, R[rm]);
				R[rd] = t;
			}
			return 4;
		}
		if ((op & 0x0E000090) == 0x00000090 && (op & 0x60)) {
			return arm_halfword(g, op);
		}
		/* fall through */
	case 1:
		if ((op & 0x01900000) == 0x01000000) { /* TST/TEQ/CMP/CMN with S=0: PSR transfer */
			return arm_psr(g, op);
		}
		return arm_data_proc(g, op);
	case 2:
	case 3:
		if ((op & 0x02000010) == 0x02000010) {
			++g->unknown_op;
			return 1;
		}
		return arm_single(g, op);
	case 4:
		return arm_block(g, op);
	case 5: {
		int32_t off = (int32_t) (op << 8) >> 6;
		if (op & 0x01000000) {
			R[14] = pc + 4;
		}
		CPU.next_pc = (uint32_t) ((int32_t) (pc + 8) + off);
		return 3;
	}
	case 7:
		if ((op & 0x0F000000) == 0x0F000000) {
			return 3 + gba_bios_swi(g, (op >> 16) & 0xFF, 0);
		}
		/* fall through */
	default:
		++g->unknown_op;
		return 1;
	}
}

/* ---------------------------------------------------------------- Thumb */
static int step_thumb(gba_t *g, uint32_t pc) {
	uint16_t op = gba_read16(g, pc);
	R[15] = pc + 4;
	CPU.next_pc = pc + 2;
	switch (op >> 13) {
	case 0: {
		int rd = op & 7, rs = (op >> 3) & 7;
		if ((op >> 11) == 3) { /* add/sub */
			uint32_t b = (op & 0x0400) ? (uint32_t) ((op >> 6) & 7) : R[(op >> 6) & 7];
			R[rd] = (op & 0x0200) ? do_sub(g, R[rs], b, 1, 1) : do_add(g, R[rs], b, 0, 1);
			return 1;
		}
		int amt = (op >> 6) & 31;
		uint32_t v = R[rs];
		int c = !!(CPU.cpsr & PSR_C);
		switch ((op >> 11) & 3) {
		case 0:
			if (amt) { c = (v >> (32 - amt)) & 1; v <<= amt; }
			break;
		case 1:
			if (!amt) { c = (int) (v >> 31); v = 0; }
			else { c = (v >> (amt - 1)) & 1; v >>= amt; }
			break;
		default:
			if (!amt) { c = (int) (v >> 31); v = v >> 31 ? 0xFFFFFFFFu : 0; }
			else { c = (v >> (amt - 1)) & 1; v = (uint32_t) ((int32_t) v >> amt); }
			break;
		}
		R[rd] = v;
		set_nz(g, v);
		set_c(g, c);
		return 1;
	}
	case 1: {
		int rd = (op >> 8) & 7;
		uint32_t imm = op & 0xFF;
		switch ((op >> 11) & 3) {
		case 0: R[rd] = imm; set_nz(g, imm); break;
		case 1: do_sub(g, R[rd], imm, 1, 1); break;
		case 2: R[rd] = do_add(g, R[rd], imm, 0, 1); break;
		default: R[rd] = do_sub(g, R[rd], imm, 1, 1); break;
		}
		return 1;
	}
	case 2:
		if ((op >> 10) == 0x10) { /* ALU */
			int rd = op & 7, rs = (op >> 3) & 7;
			uint32_t a = R[rd], b = R[rs];
			int cin = !!(CPU.cpsr & PSR_C);
			switch ((op >> 6) & 0xF) {
			case 0x0: R[rd] = a & b; set_nz(g, R[rd]); break;
			case 0x1: R[rd] = a ^ b; set_nz(g, R[rd]); break;
			case 0x2: { /* LSL */
				uint32_t s = b & 0xFF;
				if (s) {
					if (s < 32) { set_c(g, (a >> (32 - s)) & 1); a <<= s; }
					else { set_c(g, s == 32 ? (int) (a & 1) : 0); a = 0; }
				}
				R[rd] = a; set_nz(g, a); return 2;
			}
			case 0x3: { /* LSR */
				uint32_t s = b & 0xFF;
				if (s) {
					if (s < 32) { set_c(g, (a >> (s - 1)) & 1); a >>= s; }
					else { set_c(g, s == 32 ? (int) (a >> 31) : 0); a = 0; }
				}
				R[rd] = a; set_nz(g, a); return 2;
			}
			case 0x4: { /* ASR */
				uint32_t s = b & 0xFF;
				if (s) {
					if (s < 32) { set_c(g, (a >> (s - 1)) & 1); a = (uint32_t) ((int32_t) a >> s); }
					else { set_c(g, (int) (a >> 31)); a = a >> 31 ? 0xFFFFFFFFu : 0; }
				}
				R[rd] = a; set_nz(g, a); return 2;
			}
			case 0x5: R[rd] = do_add(g, a, b, (uint32_t) cin, 1); break;
			case 0x6: R[rd] = do_sub(g, a, b, (uint32_t) cin, 1); break;
			case 0x7: { /* ROR */
				uint32_t s = b & 0xFF;
				if (s) {
					s &= 31;
					if (s) { set_c(g, (a >> (s - 1)) & 1); a = ror32(a, s); }
					else { set_c(g, (int) (a >> 31)); }
				}
				R[rd] = a; set_nz(g, a); return 2;
			}
			case 0x8: set_nz(g, a & b); break;
			case 0x9: R[rd] = do_sub(g, 0, b, 1, 1); break;
			case 0xA: do_sub(g, a, b, 1, 1); break;
			case 0xB: do_add(g, a, b, 0, 1); break;
			case 0xC: R[rd] = a | b; set_nz(g, R[rd]); break;
			case 0xD: R[rd] = a * b; set_nz(g, R[rd]); return 3;
			case 0xE: R[rd] = a & ~b; set_nz(g, R[rd]); break;
			default: R[rd] = ~b; set_nz(g, R[rd]); break;
			}
			return 1;
		}
		if ((op >> 10) == 0x11) { /* hi-register ops / BX */
			int rd = (op & 7) | ((op >> 4) & 8), rs = (op >> 3) & 0xF;
			uint32_t b = R[rs];
			switch ((op >> 8) & 3) {
			case 0: wreg(g, rd, R[rd] + b); return rd == 15 ? 3 : 1;
			case 1: do_sub(g, R[rd], b, 1, 1); return 1;
			case 2: wreg(g, rd, b); return rd == 15 ? 3 : 1;
			default:
				if (b & 1) {
					CPU.next_pc = b & ~1u;
				} else {
					CPU.cpsr &= ~PSR_T;
					CPU.next_pc = b & ~3u;
				}
				return 3;
			}
		}
		if ((op >> 11) == 9) { /* ldr rd, [pc, #imm] */
			uint32_t a = ((pc + 4) & ~3u) + (uint32_t) (op & 0xFF) * 4;
			R[(op >> 8) & 7] = gba_read32(g, a);
			return 3;
		}
		{ /* load/store with register offset */
			int rd = op & 7;
			uint32_t a = R[(op >> 3) & 7] + R[(op >> 6) & 7];
			if (!(op & 0x0200)) {
				switch ((op >> 10) & 3) {
				case 0: gba_write32(g, a & ~3u, R[rd]); return 2;
				case 1: gba_write8(g, a, (uint8_t) R[rd]); return 2;
				case 2: R[rd] = ld32_rot(g, a); return 3;
				default: R[rd] = gba_read8(g, a); return 3;
				}
			}
			switch ((op >> 10) & 3) {
			case 0: gba_write16(g, a & ~1u, (uint16_t) R[rd]); return 2;
			case 1: R[rd] = (uint32_t) (int32_t) (int8_t) gba_read8(g, a); return 3;
			case 2: R[rd] = ld16_rot(g, a); return 3;
			default: R[rd] = ld16_signed(g, a); return 3;
			}
		}
	case 3: { /* load/store with immediate offset */
		int rd = op & 7;
		uint32_t imm = (op >> 6) & 31;
		uint32_t base = R[(op >> 3) & 7];
		if (op & 0x1000) { /* byte */
			uint32_t a = base + imm;
			if (op & 0x0800) { R[rd] = gba_read8(g, a); return 3; }
			gba_write8(g, a, (uint8_t) R[rd]);
			return 2;
		}
		uint32_t a = base + imm * 4;
		if (op & 0x0800) { R[rd] = ld32_rot(g, a); return 3; }
		gba_write32(g, a & ~3u, R[rd]);
		return 2;
	}
	case 4:
		if ((op >> 12) == 8) { /* ldrh/strh immediate */
			int rd = op & 7;
			uint32_t a = R[(op >> 3) & 7] + ((op >> 6) & 31) * 2;
			if (op & 0x0800) { R[rd] = ld16_rot(g, a); return 3; }
			gba_write16(g, a & ~1u, (uint16_t) R[rd]);
			return 2;
		} else { /* sp-relative */
			int rd = (op >> 8) & 7;
			uint32_t a = R[13] + (uint32_t) (op & 0xFF) * 4;
			if (op & 0x0800) { R[rd] = ld32_rot(g, a); return 3; }
			gba_write32(g, a & ~3u, R[rd]);
			return 2;
		}
	case 5:
		if ((op >> 12) == 10) { /* add rd, pc/sp, #imm */
			int rd = (op >> 8) & 7;
			uint32_t imm = (uint32_t) (op & 0xFF) * 4;
			R[rd] = (op & 0x0800) ? R[13] + imm : ((pc + 4) & ~3u) + imm;
			return 1;
		}
		if ((op >> 8) == 0xB0) { /* add sp, #+-imm */
			uint32_t imm = (uint32_t) (op & 0x7F) * 4;
			R[13] = (op & 0x80) ? R[13] - imm : R[13] + imm;
			return 1;
		}
		if (((op >> 9) & 3) == 2) { /* push / pop */
			uint32_t list = op & 0xFF;
			if (op & 0x0800) { /* pop */
				uint32_t a = R[13];
				int n = 0;
				for (int r = 0; r < 8; ++r) {
					if (list & (1u << r)) { R[r] = gba_read32(g, a & ~3u); a += 4; ++n; }
				}
				if (op & 0x0100) { /* pop {pc}: stays in Thumb on ARMv4T */
					CPU.next_pc = gba_read32(g, a & ~3u) & ~1u;
					a += 4;
					++n;
				}
				R[13] = a;
				return n + 2;
			}
			int n = __builtin_popcount(list) + ((op & 0x0100) ? 1 : 0);
			uint32_t a = R[13] - 4u * (uint32_t) n;
			R[13] = a;
			for (int r = 0; r < 8; ++r) {
				if (list & (1u << r)) { gba_write32(g, a & ~3u, R[r]); a += 4; }
			}
			if (op & 0x0100) {
				gba_write32(g, a & ~3u, R[14]);
			}
			return n + 1;
		}
		++g->unknown_op;
		return 1;
	case 6:
		if ((op >> 12) == 12) { /* ldmia / stmia */
			int rb = (op >> 8) & 7;
			uint32_t list = op & 0xFF;
			uint32_t a = R[rb];
			if (!list) { /* ARMv4 quirk */
				if (op & 0x0800) {
					CPU.next_pc = gba_read32(g, a & ~3u) & ~1u;
				} else {
					gba_write32(g, a & ~3u, pc + 6);
				}
				R[rb] = a + 0x40;
				return 3;
			}
			int n = __builtin_popcount(list);
			uint32_t end = a + 4u * (uint32_t) n;
			int first = 1;
			for (int r = 0; r < 8; ++r) {
				if (!(list & (1u << r))) {
					continue;
				}
				if (op & 0x0800) {
					R[r] = gba_read32(g, a & ~3u);
				} else {
					gba_write32(g, a & ~3u, (r == rb && !first) ? end : R[r]);
				}
				first = 0;
				a += 4;
			}
			if (!((op & 0x0800) && (list & (1u << rb)))) {
				R[rb] = end;
			}
			return n + 2;
		} else {
			uint32_t cond = (op >> 8) & 0xF;
			if (cond == 0xF) {
				return 3 + gba_bios_swi(g, op & 0xFF, 1);
			}
			if (cond == 0xE) {
				++g->unknown_op;
				return 1;
			}
			if (cond_pass(CPU.cpsr, cond)) {
				CPU.next_pc = (uint32_t) ((int32_t) (pc + 4) + (int32_t) (int8_t) (op & 0xFF) * 2);
				return 3;
			}
			return 1;
		}
	default:
		switch ((op >> 11) & 3) {
		case 0: { /* b */
			int32_t off = (int32_t) ((uint32_t) (op & 0x7FF) << 21) >> 20;
			CPU.next_pc = (uint32_t) ((int32_t) (pc + 4) + off);
			return 3;
		}
		case 2: { /* bl prefix */
			int32_t off = (int32_t) ((uint32_t) (op & 0x7FF) << 21) >> 9;
			R[14] = (uint32_t) ((int32_t) (pc + 4) + off);
			return 1;
		}
		case 3: { /* bl suffix */
			uint32_t t = R[14] + ((uint32_t) (op & 0x7FF) << 1);
			R[14] = (pc + 2) | 1;
			CPU.next_pc = t & ~1u;
			return 3;
		}
		default:
			++g->unknown_op;
			return 1;
		}
	}
}

uint32_t gba_ld32_rot(gba_t *g, uint32_t a) { return ld32_rot(g, a); }
uint32_t gba_ld16_rot(gba_t *g, uint32_t a) { return ld16_rot(g, a); }
uint32_t gba_ld16_signed(gba_t *g, uint32_t a) { return ld16_signed(g, a); }

int gba_cpu_is_checkpoint(const gba_t *g, uint32_t pc, int thumb) {
	(void) thumb;
	for (int s = 0; s < g->n_ckpt_seg; ++s) {
		if (pc >= g->ckpt_seg[s].lo && pc < g->ckpt_seg[s].hi) {
			uint32_t i = (pc - g->ckpt_seg[s].lo) >> 1;
			return (g->ckpt_seg[s].bits[i >> 3] >> (i & 7)) & 1;
		}
	}
	return 1;  /* untranslated code: every instruction, as the plain interpreter */
}

/* ---------------------------------------------------------------- timer wait */
/* gba.h, twait_pc: Emerald's AgbRFU_checkID polls `while (TMxCNT_L < 32);`
 * as three instructions that branch back to themselves (r4 = &TMxCNT_L, prescaler
 * 1024), ~2 ms a lap of 32 ticks, again and again at boot and on CONTINUE;
 * polled lap by lap it ran slower than real time and the sound starved.
 *
 * A lap reads the count at its start (the LDRH reads before its cycles are
 * charged) and changes nothing but r0 and the flags, which every lap rewrites
 * the same way for the same count. So once a lap has read count v and looped,
 * every lap that starts before the count's next tick reads v and loops too:
 * charging them in one go is exactly what running them would do. Safe because
 *  - the laps skipped fit in the slice with budget to spare: the slice ends at
 *    the next timer event, so nothing in them overflows or raises an IRQ, and
 *    every budget check they'd have made passes;
 *  - no IRQ is pending (one would be taken at the loop head, a checkpoint);
 *  - a lap's cycles are measured, not assumed, between two arrivals in the
 *    same slice (same count): nothing but the lap's three instructions runs
 *    there. Across a slice boundary the scheduler may have charged more (a
 *    sound FIFO refill DMA stalls the bus ~20 cycles), and a lap measured
 *    across one charged laps at the wrong cost. Anything else -- the first
 *    lap, a new slice, a return from an IRQ handler -- just records. */
static const uint32_t twait_prescale[4] = { 1, 64, 256, 1024 };
/* (flash, not GBA_HOT: once per batch of laps, ~270 a frame on CONTINUE) */
static void twait(gba_t *g) {
	if (gba_read16(g, g->twait_pc) != 0x8820 || gba_read16(g, g->twait_pc + 2) != 0x281F ||
	    gba_read16(g, g->twait_pc + 4) != 0xD9FC) {
		return;   /* not the loop this was written for */
	}
	const uint32_t a = R[4];
	if ((a & ~0xCu) != 0x04000100u) return;
	const gba_timer_t *t = &g->timer[(a >> 2) & 3u];
	if (!(t->cnt & 0x80) || (t->cnt & 0x04)) return;   /* stopped (fixed count) or count-up */
	const uint32_t p = twait_prescale[t->cnt & 3];
	int32_t done = g->slice_len - g->run_budget;
	uint32_t acc = t->accum + (done > g->slice_synced ? (uint32_t) (done - g->slice_synced) : 0u);
	uint32_t v = t->counter + acc / p;
	uint64_t now = g->cycles + (uint64_t) done;
	const uint64_t lap = now - g->twait_t;
	if (g->twait_t && g->twait_slice == g->cycles && lap > 0 && lap <= 64 && v == g->twait_v && v < 0x10000u &&
	    !gba_irq_pending(g) && !g->insn_hook) {
		const uint32_t to_tick = p - acc % p;                  /* cycles until the count changes */
		uint32_t n = (to_tick + (uint32_t) lap - 1) / (uint32_t) lap;   /* laps that start before it */
		const uint32_t cap = (uint32_t) (g->run_budget - 1) / (uint32_t) lap;
		if (n > cap) n = cap;
		if (n) {
			g->run_budget -= (int32_t) (n * lap);
			g->instructions += 3u * n;
			g->instr_where[0] += 3u * n;   /* Thumb ROM */
			g->twait_skipped += n;
			done = g->slice_len - g->run_budget;
			acc = t->accum + (done > g->slice_synced ? (uint32_t) (done - g->slice_synced) : 0u);
			v = t->counter + acc / p;
			now = g->cycles + (uint64_t) done;
		}
	}
	g->twait_t = now;   /* the lap about to run: when it starts, in which slice, what it reads */
	g->twait_slice = g->cycles;
	g->twait_v = v;
}

/* ---------------------------------------------------------------- flash program loop */
/* gba.h, fprog_pc: Emerald's ProgramFlashSector_MX writes a 4 KB sector a byte
 * at a time:
 *     while (gFlashNumRemainingBytes > 0) {        <- fprog_pc, r6 = &that count
 *         if (ProgramByte(src, dest)) break;          r7 = src, r4 = dest
 *         gFlashNumRemainingBytes--; src++; dest++;
 *     }
 * ProgramByte sends the chip AA 55 A0 and the byte, then WaitForFlashWrite arms
 * timer N as a timeout (IME, IE, IF, the timer's reload and control), polls
 * the byte through a copy of ReadFlash1 on the stack, and disarms it. Our chip
 * is done at once (one poll), so every iteration after the first leaves the
 * machine as the one before did: the same I/O registers, timer, chip state
 * and stack frame; only the byte, src, dest and the count move on. On the
 * device each iteration is ~20 slow I/O and flash accesses plus a trip to the
 * interpreter for the RAM poll: an in-game SAVE (14 sectors) ran at ~22 fps,
 * with the sound starving, for ~4 s.
 *
 * Here, at the loop head: once an iteration has been timed (two arrivals one
 * byte apart in the same slice, so no event, IRQ or DMA stall in it) and the
 * same cost measured twice, the iterations up to the slice's end are done
 * in C -- each byte through the chip's own command sequence, each charged the
 * measured cycles and instructions -- the last one running past the end as
 * native blocks do (cycle_debt). Then the slice ends at the head, events and
 * IRQs are handled there, and the next slice carries on.
 *
 * Not exact like twait: an event or IRQ that would have landed mid-iteration
 * lands up to one iteration (~a few hundred cycles) later, at the head, and
 * r1-r3/r12 (dead at the head: ProgramByte's scratch) keep the last real
 * iteration's values, which an IRQ in between pushes on its stack. The flash
 * contents, the count, src, dest and every register the code reads are what
 * the loop would leave. The first iterations of each sector (until timed) and
 * its last byte always run for real. tools/gba_host/run_tests.sh checks it
 * against the real loop (GBA_HOST_NO_FPROG=1): same flash contents after a
 * save, the same game afterwards. */
static uint32_t fprog_pc GBA_BSS(fprog_pc);
static uint32_t fprog_lap GBA_BSS(fprog_lap);                /* an iteration's cycles (0: not timed) */
static uint32_t fprog_lap_ins[4] GBA_BSS(fprog_lap_ins);     /* ...and instructions, as instr_where */
static uint8_t  fprog_sure GBA_BSS(fprog_sure);              /* the same cost timed twice */
static uint64_t fprog_t GBA_BSS(fprog_t);                    /* the last arrival: when (0: none), */
static uint64_t fprog_slice GBA_BSS(fprog_slice);            /* in which slice, */
static uint64_t fprog_ins[4] GBA_BSS(fprog_ins);             /* the instruction counts then, */
static uint32_t fprog_rem GBA_BSS(fprog_rem), fprog_dest GBA_BSS(fprog_dest), fprog_src GBA_BSS(fprog_src);   /* and where */
static uint64_t fprog_bytes GBA_BSS(fprog_bytes);            /* bytes programmed here (stats) */

/* gba.h mix_pc (the music mixer's stub lives in gba_mix.c): here, next to
 * fprog_pc, so the interpreter's loop tests it as a plain load */
static uint32_t mix_pc GBA_BSS(mix_pc);
void gba_set_mix_pc(uint32_t pc) { mix_pc = pc & ~1u; }
uint32_t gba_get_mix_pc(void) { return mix_pc; }

void gba_set_fprog_pc(uint32_t pc) {
	fprog_pc = pc & ~1u;
	fprog_lap = 0;
	fprog_sure = 0;
	fprog_t = 0;
}
uint32_t gba_get_fprog_pc(void) { return fprog_pc; }
uint64_t gba_fprog_bytes(void) { return fprog_bytes; }

/* the loop head and ProgramByte (0xBA before it) in US Emerald, and its literals */
static const uint16_t fprog_head_code[11] = { 0x8830, 0x2800, 0xD007, 0x1C38, 0x1C21, 0xF7FF,
                                              0xFF9C, 0x0400, 0x0C05, 0x2D00, 0xD0EF };
static const uint16_t fprog_byte_code[22] = { 0xB510, 0x4C0A, 0x22AA, 0x7022, 0x4B09, 0x2255, 0x701A, 0x22A0,
                                              0x7022, 0x7802, 0x700A, 0x4B07, 0x7802, 0x681B, 0x2001, 0xF005,
                                              0xF823, 0x0400, 0x0C00, 0xBC10, 0xBC02, 0x4708 };
#define FPROG_COUNT   0x03007858u   /* gFlashNumRemainingBytes */
#define FPROG_WAITFN  0x03007848u   /* WaitForFlashWrite, the pointer ProgramByte calls */
#define FPROG_WAIT_MX 0x082E1DFDu   /* ...= WaitForFlashWrite_Common (the MX chip's), Thumb */

static int fprog_code_ok(gba_t *g) {
	const uint32_t pc = fprog_pc, pb = fprog_pc - 0xBAu;
	for (int i = 0; i < 11; ++i)
		if (gba_read16(g, pc + 2u * (uint32_t) i) != fprog_head_code[i]) return 0;
	for (int i = 0; i < 22; ++i)
		if (gba_read16(g, pb + 2u * (uint32_t) i) != fprog_byte_code[i]) return 0;
	return gba_read32(g, pb + 0x2Cu) == 0x0E005555u && gba_read32(g, pb + 0x30u) == 0x0E002AAAu &&
	       gba_read32(g, pb + 0x34u) == FPROG_WAITFN && gba_read32(g, FPROG_WAITFN) == FPROG_WAIT_MX;
}

/* 1: it programmed bytes (the interpreter goes back to the checkpoint, where
 * the slice ends or an IRQ is taken); 0: the real loop runs from here */
static int fprog(gba_t *g) {
	const uint32_t rem = gba_read16(g, FPROG_COUNT), dest = R[4], src = R[7];
	const gba_flash_t *f = &g->flash_ctl;
	if (R[6] != FPROG_COUNT || (dest >> 24) != 0x0Eu || (dest & 0xFFFu) + rem != 0x1000u || f->state ||
	    f->id_mode || f->erase_armed || !fprog_code_ok(g)) {
		fprog_t = 0;
		return 0;
	}
	int32_t done = g->slice_len - g->run_budget;
	uint64_t now = g->cycles + (uint64_t) done;
	/* one byte on from the last arrival (a real iteration ran), or the same
	 * place (bytes were done here, then the slice ended or an IRQ ran) */
	const int next = fprog_t && rem + 1u == fprog_rem && dest == fprog_dest + 1u && src == fprog_src + 1u;
	const int same = fprog_t && rem == fprog_rem && dest == fprog_dest && src == fprog_src;
	if (next && fprog_slice == g->cycles) {   /* a whole real iteration in this slice: its cost */
		const uint32_t lap = (uint32_t) (now - fprog_t);
		uint32_t ins[4];
		int eq = lap == fprog_lap;
		for (int k = 0; k < 4; ++k) {
			ins[k] = (uint32_t) (g->instr_where[k] - fprog_ins[k]);
			eq = eq && ins[k] == fprog_lap_ins[k];
		}
		if (eq) {
			fprog_sure = 1;
		} else {
			fprog_lap = lap;
			for (int k = 0; k < 4; ++k) fprog_lap_ins[k] = ins[k];
			fprog_sure = 0;
		}
	}
	int did = 0;
	if ((next || same) && fprog_sure && fprog_lap && rem > 1u && g->run_budget > 0 && !gba_irq_pending(g) &&
	    !g->insn_hook) {
		/* to the slice's end, the last one past it; never the sector's last byte */
		uint32_t n = ((uint32_t) g->run_budget + fprog_lap - 1u) / fprog_lap;
		if (n > rem - 1u) n = rem - 1u;
		for (uint32_t i = 0; i < n; ++i) {
			const uint8_t v = gba_read8(g, src + i);
			gba_flash_write(g, 0x0E005555u, 0xAA);
			gba_flash_write(g, 0x0E002AAAu, 0x55);
			gba_flash_write(g, 0x0E005555u, 0xA0);
			gba_flash_write(g, dest + i, v);
		}
		gba_write16(g, FPROG_COUNT, (uint16_t) (rem - n));
		R[4] = dest + n;
		R[7] = src + n;
		g->run_budget -= (int32_t) (n * fprog_lap);
		for (int k = 0; k < 4; ++k) {
			g->instr_where[k] += (uint64_t) n * fprog_lap_ins[k];
			g->instructions += (uint64_t) n * fprog_lap_ins[k];
		}
		fprog_bytes += n;
		done = g->slice_len - g->run_budget;
		now = g->cycles + (uint64_t) done;
		did = 1;
	}
	fprog_t = now;   /* this arrival: when, in which slice, the counts, where */
	fprog_slice = g->cycles;
	for (int k = 0; k < 4; ++k) fprog_ins[k] = g->instr_where[k];
	fprog_rem = did ? gba_read16(g, FPROG_COUNT) : rem;
	fprog_dest = R[4];
	fprog_src = R[7];
	return did;
}

/* ---------------------------------------------------------------- flash read loop */
/* gba.h, fread: Emerald's ReadFlash copies ReadFlash_Core onto the stack and
 * calls it to read the save chip a byte at a time,
 *     head: ldrb r0, [r4]; strb r0, [r1]; adds r4, #1; adds r1, #1;
 *           subs r3, #1; cmp r3, r2; bne head        (r2 = -1, r3 = bytes left - 1)
 * -- the whole 128 KB chip at boot and again on CONTINUE. Code on the stack is
 * never translated, so the interpreter ran ~2.6M instructions over ~20 frames:
 * on the device one frame took 153 ms (run 33's worst-frame split: all
 * interpreter) and the game dropped to 8 fps.
 *
 * Exact, as twait: the loop changes nothing but r0, r1, r3, r4, the flags and
 * the bytes it copies (through gba_read8 / gba_write8, as the interpreter's
 * own ldrb/strb). The interpreter's costs are fixed per instruction, so one
 * lap timed between two arrivals in the same slice is every lap's cost. Laps
 * are done here only while the budget stays above 0 at the head (so every
 * check the interpreter would make between them passes), never the last one
 * (the loop's exit), and only with no IRQ pending (nothing raises one inside a
 * slice). The stack address varies, so the head is found by the code's bytes
 * when native code jumps into it (gba_fread_probe, from the runtime's MISS
 * exit). Plain statics, not GBA_BSS: the state slice is full. */
static uint32_t fread_pc;                    /* the loop head on the stack (0: none) */
static uint32_t fread_t, fread_slice;        /* the last arrival: when, in which slice (low 32 bits) */
static uint32_t fread_r3, fread_key;         /* ...r3 + 1 then (0: no arrival yet), and r3 + r4 (constant along the loop) */
static uint8_t  fread_off;                   /* host: the real loop throughout */
static uint32_t fread_lap;                   /* a lap's cycles (0: not timed yet) */
static uint64_t fread_bytes;                 /* bytes copied here (stats) */
uint32_t gba_resume_pc;                      /* gba.h */
uint64_t gba_fread_bytes(void) { return fread_bytes; }

static const uint16_t fread_entry_code[7] = { 0xB510, 0x1C04, 0x1E53, 0x2A00, 0xD008, 0x2201, 0x4252 };
static const uint16_t fread_head_code[7] = { 0x7820, 0x7008, 0x3401, 0x3101, 0x3B01, 0x4293, 0xD1F8 };

void gba_fread_probe(gba_t *g, uint32_t pc) {
	if ((pc >> 24) != 3u || (pc & 1u)) return;
	for (int i = 0; i < 7; ++i)
		if (gba_read16(g, pc + 2u * (uint32_t) i) != fread_entry_code[i]) return;
	for (int i = 0; i < 7; ++i)
		if (gba_read16(g, pc + 0xEu + 2u * (uint32_t) i) != fread_head_code[i]) return;
	if (fread_off) return;
	fread_pc = pc + 0xEu;
	fread_r3 = 0;
	fread_lap = 0;
}

void gba_set_fread_on(int on) {   /* host: 0 = the real loop throughout (GBA_HOST_NO_FREAD) */
	fread_off = !on;
	fread_pc = 0;
}

/* n bytes from the save chip to dst, as n ldrb/strb pairs would; the last
 * byte. In read mode into EWRAM: straight from the chip's bank, page by page
 * (gba_flash_read and the EWRAM write have no side effects there). */
static uint8_t fread_copy(gba_t *g, uint32_t src, uint32_t dst, uint32_t n) {
	const uint32_t sr = src >> 24;
	if ((sr == 0xEu || sr == 0xFu) && (src + n - 1u) >> 24 == sr && (dst >> 24) == 2u &&
	    (dst + n - 1u) >> 24 == 2u && !g->flash_ctl.id_mode) {
		const uint8_t *bank = g->flash + (uint32_t) g->flash_ctl.bank * 0x10000u;
		uint8_t v = 0;
		while (n) {
			const uint32_t so = src & 0xFFFFu;   /* the chip's window wraps every 64 KB */
			uint32_t k = 0x10000u - so, room = GBA_EWRAM_PAGE - (dst & (GBA_EWRAM_PAGE - 1u));
			if (k > room) k = room;
			if (k > n) k = n;
			memcpy(gba_ewram_at(g, dst), bank + so, k);
			v = bank[so + k - 1u];
			src += k;
			dst += k;
			n -= k;
		}
		return v;
	}
	uint8_t v = 0;
	for (uint32_t i = 0; i < n; ++i) {
		v = gba_read8(g, src + i);
		gba_write8(g, dst + i, v);
	}
	return v;
}

static void fread_loop(gba_t *g) {
	for (int i = 0; i < 7; ++i) {   /* (the stack copy may have been overwritten since) */
		if (gba_read16(g, fread_pc + 2u * (uint32_t) i) != fread_head_code[i]) {
			fread_pc = 0;
			return;
		}
	}
	const int32_t done = g->slice_len - g->run_budget;
	uint32_t now = (uint32_t) (g->cycles + (uint64_t) done);
	if (fread_slice == (uint32_t) g->cycles && R[3] + 2u == fread_r3 && R[3] + R[4] == fread_key)
		fread_lap = now - fread_t;   /* one real lap, all in this slice */
	if (fread_lap && R[2] == 0xFFFFFFFFu && R[3] < 0x80000000u && R[3] && g->run_budget > 0 && !gba_irq_pending(g) &&
	    !g->insn_hook) {
		uint32_t n = ((uint32_t) g->run_budget - 1u) / fread_lap;   /* the budget stays > 0 at the head */
		if (n > R[3]) n = R[3];   /* never the last lap: the loop's exit runs for real */
		if (n) {
			const uint32_t src = R[4], dst = R[1];
			R[0] = fread_copy(g, src, dst, n);
			R[4] = src + n;
			R[1] = dst + n;
			const uint32_t r3 = R[3] - n, res = r3 + 1u;   /* the last cmp r3, r2 (r2 = -1) */
			R[3] = r3;
			uint32_t f = (res & PSR_N) | (res ? 0 : PSR_Z);   /* C: r3 >= 0xFFFFFFFF never (r3 < 2^31) */
			if ((r3 ^ 0xFFFFFFFFu) & (r3 ^ res) & 0x80000000u) f |= PSR_V;
			CPU.cpsr = (CPU.cpsr & ~(PSR_N | PSR_Z | PSR_C | PSR_V)) | f;
			g->run_budget -= (int32_t) (n * fread_lap);
			g->instructions += 7ull * n;
			g->instr_where[1] += 7ull * n;   /* Thumb RAM */
			fread_bytes += n;
			now = (uint32_t) (g->cycles + (uint64_t) (g->slice_len - g->run_budget));
		}
	}
	fread_t = now;
	fread_slice = (uint32_t) g->cycles;
	fread_r3 = R[3] + 1u;
	fread_key = R[3] + R[4];
}

/* gba.h: the native code's MRS/MSR (the SYSREG helper only sends those): what
 * step_arm does for them -- its prologue, then arm_psr. Not step_arm itself: a
 * second caller made the compiler move step_arm's ARM handlers out of the
 * interpreter's SRAM loop into flash. Flash. */
int __attribute__((noinline)) gba_cpu_step_arm(gba_t *g, uint32_t pc) {
	const uint32_t op = gba_read32(g, pc);
	R[15] = pc + 8;
	CPU.next_pc = pc + 4;
	if (!cond_pass(CPU.cpsr, op >> 28)) return 1;
	return arm_psr(g, op);
}

/* ---------------------------------------------------------------- the IRQ path */
/* gba.h, irq_pc. Per IRQ the real path is our BIOS stub (gba_bios.c: push
 * r0-r3, r12, lr; call [0x03007FFC]; pop; subs pc, lr, #4) and Emerald's
 * IntrMain (src/crt0.s):
 *   read IE|IF and IME, push SPSR, IME, IE|IF, r3, lr; IME = 0; find the
 *   first pending bit in its priority order (IME = 1 again unless it's
 *   VCount); IF = that bit; IE = what may nest (serial, timer 3, VCount,
 *   HBlank, the RFU's timer, the game pak) and isn't it; SYS mode with IRQs
 *   on; push lr; call gIntrTable[k] with lr = IntrMain_RetAddr.
 *   At RetAddr: pop lr; IRQ mode with IRQs off; pop; IE and IME back; SPSR
 *   back; return into the BIOS stub.
 * Here each part is done in C: the same registers, banks, CPSR (flags too),
 * stack words and I/O writes, and each instruction charged the interpreter's
 * cost (which native code charges too). Only a checkpoint can stop a run
 * (budget spent, an IRQ): every BIOS instruction (outside the translated
 * code), IntrMain's entry, the handler's entry, RetAddr, and the code
 * returned to. Between two of them it's done in one go; at each it stops
 * when the interpreter would, the machine as the real code leaves it there,
 * and the next slice carries on from that checkpoint, here again. The
 * handler runs as before (native). IntrMain's code is checked against the
 * ROM once a frame. The real code runs instead with a debugging hook, the
 * vector or IntrMain not as expected, a stack outside IWRAM, nothing pending
 * but the game pak (IntrMain spins), or RetAddr in another mode.
 * tools/gba_host/run_tests.sh checks it against the real code
 * (GBA_HOST_NO_IRQ=1): the same state hashes and pictures every frame. */
static uint32_t irq_pc GBA_BSS(irq_pc);     /* IntrMain_Buffer (0: off) */
static uint32_t irq_ok GBA_BSS(irq_ok);     /* g->frame + 1 when IntrMain was last found intact */
static uint32_t irq_n GBA_BSS(irq_n);       /* IRQs taken here (stats) */
static uint32_t idle_ok GBA_BSS(idle_ok);   /* the idle_pc whose lap is the expected one */
static uint32_t idle_n GBA_BSS(idle_n);     /* idle laps done here (stats) */
#ifdef GBA_HOST
static uint8_t fast_off;                    /* bit 0: the IRQ path, bit 1: the idle lap (the real code) */
void gba_set_irq_on(int on) { fast_off = (uint8_t) (~on & 3); }
#else
#define fast_off 0
void gba_set_irq_on(int on) { (void) on; }
#endif
void gba_set_irq_pc(uint32_t pc) {
	irq_pc = pc & ~3u;
	irq_ok = 0;
}
uint32_t gba_get_irq_pc(void) { return irq_pc; }
uint32_t gba_irq_fast_n(void) { return irq_n; }
uint32_t gba_idle_laps(void) { return idle_n; }

#define IRQ_ROM 0x08000248u   /* IntrMain in US Emerald's ROM (copied to irq_pc) */
#define IRQ_LEN 0x15Cu        /* its code and literal pool */

static inline uint32_t iw32(const gba_t *g, uint32_t a) {
	uint32_t v;
	memcpy(&v, g->iwram + (a & 0x7FFCu), 4);
	return v;
}
static inline void iw32_set(gba_t *g, uint32_t a, uint32_t v) { memcpy(g->iwram + (a & 0x7FFCu), &v, 4); }

/* none of the n instructions from pc is a checkpoint (in checkpoint mode;
 * the plain interpreter stops at every instruction, so it runs the real code) */
static int no_ckpt(const gba_t *g, uint32_t pc, uint32_t n, int thumb) {
	if (!g->n_ckpt_seg) return 0;
	for (uint32_t i = 0; i < n; ++i)
		if (gba_cpu_is_checkpoint(g, pc + (thumb ? 2u : 4u) * i, thumb)) return 0;
	return 1;
}

/* IntrMain in IWRAM is the ROM's, and only its entry and RetAddr are
 * checkpoints on the path taken here: up to the VCount test, then the tests
 * and FoundIntr (the game pak's spin, a checkpoint, is never reached), and
 * RetAddr's instructions (flash: once a frame) */
static int __attribute__((noinline)) irq_code_ok(gba_t *g) {
	const gba_rom_map_t *m = g->rom_map;
	const uint32_t off = irq_pc & 0x7FFFu;
	if ((fast_off & 1) || (irq_pc >> 24) != 3u || off + IRQ_LEN > GBA_IWRAM_SIZE ||
	    m->len[0] < IRQ_ROM - 0x08000000u + IRQ_LEN || memcmp(g->iwram + off, m->ptr[0] + (IRQ_ROM - 0x08000000u), IRQ_LEN) ||
	    !no_ckpt(g, irq_pc + 4u, 0x34u, 0) || !no_ckpt(g, irq_pc + 0xD8u, 0x15u, 0) ||
	    !no_ckpt(g, irq_pc + GBA_IRQ_RET_OFF + 4u, 9u, 0))
		return 0;
	irq_ok = g->frame + 1u;
	return 1;
}

/* IntrMain from its entry to the call into the handler (no checkpoint in
 * between). 0: not taken here (nothing changed) */
static inline __attribute__((always_inline)) int intr_main(gba_t *g, uint32_t *pc) {
	const uint32_t sp = R[13] - 20u, ssp = CPU.bank_r13[0] - 4u;   /* IRQ stack, SYS stack */
	const uint32_t ie = gba_io16(g, REG_IE), iff = gba_io16(g, REG_IF), hit = ie & iff;
	const uint32_t stw = ld32_rot(g, ld32_rot(g, irq_pc + 0x154u)) + 10u;   /* &gSTWIStatus->timer */
	if ((CPU.cpsr & 0x1Fu) != MODE_IRQ || (sp >> 24) != 3u || (ssp >> 24) != 3u || ((stw >> 24) & ~3u) ||
	    (stw >> 24) == 1u)
		return 0;   /* (that byte from BIOS, EWRAM or IWRAM only: no I/O read) */
	/* the first pending bit in its order: VCount, serial, timer 3, HBlank,
	 * VBlank, timers 0-2, DMA 0-3, keypad (4 bits each) */
	uint32_t ord_lo = 0x54301672u, ord_hi = 0xCBA98u, k = 0;
	while (!((hit >> (ord_lo & 15u)) & 1u)) {
		if (++k == 13) return 0;   /* nothing, or only the game pak: IntrMain spins */
		ord_lo = (ord_lo >> 4) | (ord_hi << 28);
		ord_hi >>= 4;
	}
	const uint32_t bit = 1u << (ord_lo & 15u), r2 = ie | iff << 16;
	/* ldr r2, [r3] (IE|IF); ldrh r1, [r3, #8] (IME); mrs r0, spsr; stmfd sp!, {r0-r3, lr} */
	iw32_set(g, sp, CPU.spsr);
	iw32_set(g, sp + 4u, gba_io16(g, REG_IME));
	iw32_set(g, sp + 8u, r2);
	iw32_set(g, sp + 12u, 0x04000200u);
	iw32_set(g, sp + 16u, R[14]);
	R[13] = sp;
	/* IME = 0, = 1 again past the VCount test; IF = the bit (acknowledged) */
	gba_io16_set(g, REG_IME, k ? 1u : 0u);
	gba_io16_set(g, REG_IF, (uint16_t) (iff & ~bit));
	/* IE = (8 << the RFU's timer | game pak | serial, timer 3, VCount, HBlank) & IE without the bit */
	const uint32_t t = gba_read8(g, stw), r2n = r2 & ~bit;
	const uint32_t r1 = ((t < 32u ? 8u << t : 0u) | 0x20C6u) & r2n;
	gba_io16_set(g, REG_IE, (uint16_t) r1);
	/* the last ANDS: N, Z clear; C cleared by the tests with a rotated immediate (DMA 0 on) */
	uint32_t cpsr = CPU.cpsr & ~(PSR_N | PSR_Z);
	if (k >= 8u) cpsr &= ~PSR_C;
	const uint32_t r3 = (cpsr & ~0xDFu) | MODE_SYS;
	CPU.cpsr = cpsr;
	write_cpsr(g, r3);   /* mrs r3, cpsr; bic; orr; msr cpsr_fc, r3: SYS mode, IRQs on */
	/* ldr r1, =gIntrTable; add r1, r12; ldr r0, [r1]; stmfd sp!, {lr}; adr lr, RetAddr; bx r0 */
	const uint32_t tab = ld32_rot(g, irq_pc + 0x158u) + 4u * k, h = ld32_rot(g, tab);
	iw32_set(g, ssp, R[14]);
	R[13] = ssp;
	R[14] = irq_pc + GBA_IRQ_RET_OFF;
	R[0] = h;
	R[1] = tab;
	R[2] = r2n;
	R[3] = r3;
	R[12] = 4u * k;
	if (h & 1u) {
		CPU.cpsr |= PSR_T;
		*pc = h & ~1u;
	} else {
		*pc = h & ~3u;
	}
	g->run_budget -= (int32_t) (k ? 65u + 3u * k : 62u);
	return 1;
}

/* IntrMain_RetAddr to its return into the BIOS stub (no checkpoint in
 * between). 0: not taken here (nothing changed) */
static inline __attribute__((always_inline)) int intr_ret(gba_t *g, uint32_t *pc) {
	const uint32_t ssp = R[13], isp = CPU.bank_r13[2];   /* SYS stack, IRQ stack */
	if ((CPU.cpsr & 0x1Fu) != MODE_SYS || (ssp >> 24) != 3u || (isp >> 24) != 3u || iw32(g, isp + 12u) != 0x04000200u)
		return 0;
	R[14] = iw32(g, ssp);   /* ldmfd sp!, {lr} */
	R[13] = ssp + 4u;
	write_cpsr(g, (CPU.cpsr & ~0xDFu) | PSR_I | MODE_IRQ);   /* mrs r3, cpsr; bic; orr; msr: IRQ mode, IRQs off */
	R[0] = iw32(g, isp);    /* ldmia sp!, {r0-r3, lr} */
	R[1] = iw32(g, isp + 4u);
	R[2] = iw32(g, isp + 8u);
	R[3] = 0x04000200u;
	R[14] = iw32(g, isp + 16u);
	R[13] = isp + 20u;
	gba_io16_set(g, REG_IE, (uint16_t) R[2]);    /* strh r2, [r3] */
	gba_io16_set(g, REG_IME, (uint16_t) R[1]);   /* strh r1, [r3, #8] */
	CPU.spsr = (CPU.spsr & 0x00FFFF00u) | (R[0] & 0xFF0000FFu);   /* msr spsr_fc, r0 */
	if (R[14] & 1u) {   /* bx lr */
		CPU.cpsr |= PSR_T;
		*pc = R[14] & ~1u;
	} else {
		*pc = R[14] & ~3u;
	}
	if (g->native_skip_pc == irq_pc + GBA_IRQ_RET_OFF) g->native_skip_pc = 0;   /* (native code handed it over) */
	g->run_budget -= 22;
	return 1;
}

/* the IRQ path from pc, one of its checkpoints (the interpreter's budget and
 * IRQ checks there passed), to its next stop. 0: not taken here */
static int GBA_HOT(irq_fast)(gba_t *g, uint32_t pc) {
	if (g->insn_hook || (irq_ok != g->frame + 1u && !irq_code_ok(g))) return 0;
	const uint32_t pc0 = pc;
	for (;;) {
		switch (pc) {
		case 0x18u:   /* b 0x128 */
			CPU.last_bios_fetch = 0xEA000042u;
			g->run_budget -= 3;
			pc = 0x128u;
			break;
		case 0x128u: {   /* stmfd sp!, {r0-r3, r12, lr} */
			const uint32_t sp = R[13] - 24u;
			if ((sp >> 24) != 3u) goto out;
			iw32_set(g, sp, R[0]);
			iw32_set(g, sp + 4u, R[1]);
			iw32_set(g, sp + 8u, R[2]);
			iw32_set(g, sp + 12u, R[3]);
			iw32_set(g, sp + 16u, R[12]);
			iw32_set(g, sp + 20u, R[14]);
			R[13] = sp;
			CPU.last_bios_fetch = 0xE92D500Fu;
			g->run_budget -= 8;
			pc = 0x12Cu;
			break;
		}
		case 0x12Cu:   /* mov r0, #0x04000000 */
			R[0] = 0x04000000u;
			CPU.last_bios_fetch = 0xE3A00301u;
			g->run_budget -= 1;
			pc = 0x130u;
			break;
		case 0x130u:   /* add lr, pc, #0 */
			R[14] = 0x138u;
			CPU.last_bios_fetch = 0xE28FE000u;
			g->run_budget -= 1;
			pc = 0x134u;
			break;
		case 0x134u:   /* ldr pc, [r0, #-4]: the game's vector */
			pc = ld32_rot(g, R[0] - 4u) & ~3u;
			CPU.last_bios_fetch = 0xE510F004u;
			g->run_budget -= 5;
			if (pc != irq_pc) goto out;   /* elsewhere: the real code there */
			break;
		case 0x138u: {   /* ldmfd sp!, {r0-r3, r12, lr} */
			const uint32_t sp = R[13];
			if ((sp >> 24) != 3u) goto out;
			R[0] = iw32(g, sp);
			R[1] = iw32(g, sp + 4u);
			R[2] = iw32(g, sp + 8u);
			R[3] = iw32(g, sp + 12u);
			R[12] = iw32(g, sp + 16u);
			R[14] = iw32(g, sp + 20u);
			R[13] = sp + 24u;
			CPU.last_bios_fetch = 0xE8BD500Fu;
			g->run_budget -= 8;
			pc = 0x13Cu;
			break;
		}
		case 0x13Cu: {   /* subs pc, lr, #4: back where the IRQ stopped */
			const uint32_t r = R[14] - 4u;
			write_cpsr(g, CPU.spsr);
			pc = r & ((CPU.cpsr & PSR_T) ? ~1u : ~3u);
			CPU.last_bios_fetch = 0xE25EF004u;
			g->run_budget -= 3;
			goto out;
		}
		default:
			if (pc == irq_pc) {
				if (intr_main(g, &pc)) ++irq_n;
				goto out;   /* at the handler (or IntrMain's own code) */
			}
			if (pc == irq_pc + GBA_IRQ_RET_OFF && intr_ret(g, &pc)) break;
			goto out;
		}
		if (g->run_budget <= 0 || !(CPU.cpsr & PSR_I)) goto out;   /* a checkpoint: stop as the interpreter would */
	}
out:
	CPU.next_pc = pc;
	return pc != pc0;
}

/* gba.h idle_pc: the lap after a wake, which Emerald's WaitForVBlank runs
 * before it halts again (after every HBlank IRQ in a battle transition):
 *   ldrh r1, [r2, #28]; adds r0, r3, #0; ands r0, r1; cmp r0, #0; beq <head>
 * When it loops back (r3 & gMain.intrCheck == 0), here: its registers,
 * flags and cost (no checkpoint inside it). Else the real code runs. */
static int __attribute__((noinline)) idle_code_ok(gba_t *g, uint32_t pc) {
	static const uint16_t lap[5] = { 0x8B91, 0x1C18, 0x4008, 0x2800, 0xD0FA };
	if ((fast_off & 2) || !no_ckpt(g, pc + 2u, 4u, 1)) return 0;
	for (uint32_t i = 0; i < 5; ++i)
		if (gba_read16(g, pc + 2u * i) != lap[i]) return 0;
	idle_ok = pc;
	return 1;
}

static int GBA_HOT(idle_lap)(gba_t *g, uint32_t pc) {
	if (g->insn_hook || (idle_ok != pc && !idle_code_ok(g, pc))) return 0;
	const uint32_t v = ld16_rot(g, R[2] + 28u);
	if (R[3] & v) return 0;
	R[0] = 0;
	R[1] = v;
	CPU.cpsr = (CPU.cpsr & 0x0FFFFFFFu) | PSR_Z | PSR_C;
	g->run_budget -= 9;   /* 3 + 1 + 1 + 1 + 3 */
	++idle_n;
	return 1;
}

/* The interpreter's stubs (twait_pc, fprog_pc, mix_pc, fread_pc). Flash, not
 * GBA_HOT: rare next to the instructions around them. 1 = go back to the
 * checkpoint. */
static int __attribute__((noinline)) cpu_stub(gba_t *g, uint32_t pc) {
	if (pc == g->twait_pc) {
		twait(g);
		return 0;
	}
	if (pc == fread_pc) {
		fread_loop(g);
		return 0;
	}
	if (pc == mix_pc) return gba_mix_stub(g);   /* the music mixer (gba_mix.c) */
	return fprog(g);
}

int32_t GBA_HOT(gba_cpu_run)(gba_t *g, int32_t cycles) {
	(void) cycles;
	for (;;) {
		uint32_t pc = CPU.next_pc;
		int thumb = !!(CPU.cpsr & PSR_T);
		if (!g->n_ckpt_seg || gba_cpu_is_checkpoint(g, pc, thumb)) {
			if (g->run_budget <= 0 || CPU.halted) {
				break;
			}
			if (!(CPU.cpsr & PSR_I) && gba_irq_pending(g)) {
				take_irq(g);
				continue;
			}
			if (pc == g->idle_pc && !gba_irq_pending(g)) {
				/* Idle loop: nothing can change until an IRQ, so halt until one.
				 * After the wake the loop body must run once to see what the IRQ
				 * changed, so only every other arrival at the loop head halts. */
				if (!g->idle_waited) {
					g->idle_waited = 1;
					CPU.halted = 1;
					++g->idle_skips;
					break;
				}
				g->idle_waited = 0;
				if (idle_lap(g, pc)) continue;   /* that lap, back at the head */
			} else if (pc && (pc == g->twait_pc || pc == fprog_pc || pc == mix_pc || pc == fread_pc) && thumb) {
				if (cpu_stub(g, pc)) continue;   /* the loops run here, never native */
			} else if (!thumb && irq_pc && (pc - 0x18u < 0x128u || pc == irq_pc || pc == irq_pc + GBA_IRQ_RET_OFF) &&
			           irq_fast(g, pc)) {
				continue;   /* the IRQ path, to its next checkpoint */
			} else if (g->native_ready && g->native_ready(g, pc | (thumb ? 1u : 0u))) {
				g->want_native = 1;
				break;
			}
		} else if (pc == gba_resume_pc) {   /* right after an INTERP stub: back to native code (gba.h) */
			gba_resume_pc = 0;
			if (g->native_ready && g->native_ready(g, pc | (thumb ? 1u : 0u))) {
				g->want_native = 1;
				break;
			}
		}
		int c = thumb ? step_thumb(g, pc) : step_arm(g, pc);
		g->run_budget -= c;
		++g->instructions;
		++g->instr_where[(thumb ? 0 : 2) + ((pc >> 24) == 8 ? 0 : 1)];
		if (g->insn_hook) {
			g->insn_hook(g, pc | (thumb ? 1u : 0u), c);
		}
	}
	return g->slice_len - g->run_budget;
}

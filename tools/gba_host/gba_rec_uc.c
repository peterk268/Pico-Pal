/* tools/gba_host: run the recompiler's Thumb-2 output in Unicorn's Cortex-M33.
 *
 * Test-only (Unicorn is never shipped). The bytes executed here are the bytes
 * the device will run; only the helpers differ: here they are Unicorn hooks
 * into the same gba_read/gba_write/BIOS code the interpreter uses, on the
 * device they will be assembly.
 *
 * Execution alternates: the interpreter (checkpoint mode) runs until it
 * reaches a checkpoint that has native code, native code runs until it exits
 * (budget/event at a checkpoint, an interpreter hand-off, a dispatch miss or a
 * SWI that changes control flow), and so on.
 */
#include "gba_rec_uc.h"
#include "../../cores/gba/gba_rec.h"
#include "../../cores/gba/gba_recipe.h"
#include "../../cores/gba/gba_rt.h"
#include "../../cores/gba/gba_pp.h"
#include "../../cores/gba/gba_emerald.h"
#include "out/gba_rt_blob.h"   /* gba_rt_m33.S assembled by build.sh */

extern int gba_host_patched;   /* gba_host.c: the ROM carries gba_em_patches (--tall): in the image's key */

#include <unicorn/unicorn.h>
#include <stdio.h>
#include <time.h>
#include <stdlib.h>
#include <string.h>

#define HOST_CODE 0x10000000u   /* hook mode only */
#define HELPERS   0x0FFF0000u   /* hook mode: slots; --rt: the assembly blob */
#define CTX_ADDR  0x0FFE0000u
#define HSTACK    0x0FF00000u
/* --rt only: host memory mapped by pointer (normal-memory regions of the M33 map) */
#define GT_ADDR   0x20000000u   /* the gba_t */
#define ROMV_ADDR 0x60000000u   /* the ROM's stored chunks, packed (as on the device) */
#define ZERO_ADDR 0x68000000u   /* the page of 0x00 the chunks' zero tails read */
#define FF_ADDR   0x68100000u   /* the page of 0xFF the chunks' 0xFF tails read */
#define EW_ADDR   0x21000000u   /* EWRAM (outside the gba_t, as on the device) */
#define VR_ADDR   0x22000000u   /* VRAM, likewise */
/* the image runs where the device's flash slot is (XIP + 4.75 MB), so a
 * host-built .pp is byte-identical to what the device would run */
#define GBA_PP_BASE 0x104C0000u

enum { EX_NONE, EX_CKPT, EX_MISS, EX_INTERP, EX_SWI };

static uc_engine *uc;
static gba_rec_t rec;

/* GBA_REC_TRACE=from,to: log "C pc|T time" at every translated checkpoint in
 * frames [from, to], in both modes; the recompiled run then leaves native
 * code at every checkpoint so it sees them all. Diff the two logs. */
static int trace_on;
static uint32_t trace_from, trace_to;

static int tracing(const gba_t *g) {
	return trace_on && g->frame >= trace_from && g->frame <= trace_to;
}
static void trace_ckpt(const gba_t *g, uint32_t pc_t) {
	printf("C %08x %llu", pc_t, (unsigned long long) (g->cycles + (uint64_t) (g->slice_len - g->run_budget)));
	if (getenv("GBA_REC_TRACE_X")) printf(" cyc %llu len %d bud %d debt %d stall %u vc %u lc %u", (unsigned long long) g->cycles, g->slice_len, g->run_budget, g->cycle_debt, g->dma_stall, g->vcount, g->line_cycle);
	printf("\n");
}
static gba_recipe_t recipe;
static gba_t *G;
static int native_on;

static struct {
	int reason;
	uint32_t pc;
	int thumb;
	uint32_t flags;
} ex;

static struct {
	uint64_t entries, exits[5], helper_calls;
	uint32_t miss_pc[256], miss_n[256];
	int n_miss;
} st;

static uint32_t rd(int reg) {
	uint32_t v;
	uc_reg_read(uc, reg, &v);
	return v;
}
static void wr(int reg, uint32_t v) { uc_reg_write(uc, reg, &v); }

static const int low_regs[8] = { UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3,
                                 UC_ARM_REG_R4, UC_ARM_REG_R5, UC_ARM_REG_R6, UC_ARM_REG_R7 };

static void ctx_read(gba_rec_ctx_t *c) { uc_mem_read(uc, CTX_ADDR, c, sizeof(*c)); }
static void ctx_write(const gba_rec_ctx_t *c) { uc_mem_write(uc, CTX_ADDR, c, sizeof(*c)); }

static uint32_t read_flags(void) { return rd(UC_ARM_REG_APSR) & 0xF0000000u; }

/* Unicorn registers -> gba_t (everything the generated code owns) */
static void state_in(void) {
	gba_rec_ctx_t c;
	for (int i = 0; i < 8; ++i) G->cpu.r[i] = rd(low_regs[i]);
	G->cpu.r[13] = rd(UC_ARM_REG_R8);
	ctx_read(&c);
	for (int i = 0; i < 5; ++i) G->cpu.r[8 + i] = c.r8_12[i];
	G->cpu.r[14] = c.lr;
	G->run_budget = (int32_t) rd(UC_ARM_REG_R9);
}

/* gba_t -> Unicorn registers */
static void state_out(void) {
	gba_rec_ctx_t c;
	ctx_read(&c);
	for (int i = 0; i < 8; ++i) wr(low_regs[i], G->cpu.r[i]);
	wr(UC_ARM_REG_R8, G->cpu.r[13]);
	for (int i = 0; i < 5; ++i) c.r8_12[i] = G->cpu.r[8 + i];
	c.lr = G->cpu.r[14];
	ctx_write(&c);
	wr(UC_ARM_REG_R9, (uint32_t) G->run_budget);
}

static void check_event(void) {
	if (G->cpu.halted || (!(G->cpu.cpsr & PSR_I) && gba_irq_pending(G))) {
		uint32_t one = 1;
		uc_mem_write(uc, CTX_ADDR + REC_CTX_EVENT, &one, 4);
	}
}

static void stop(int reason, uint32_t pc, int thumb, uint32_t flags) {
	ex.reason = reason;
	ex.pc = pc;
	ex.thumb = thumb;
	ex.flags = flags;
	uc_emu_stop(uc);
}

static void note_miss(uint32_t pc) {
	for (int i = 0; i < st.n_miss; ++i) {
		if (st.miss_pc[i] == pc) { ++st.miss_n[i]; return; }
	}
	if (st.n_miss < 256) {
		st.miss_pc[st.n_miss] = pc;
		st.miss_n[st.n_miss++] = 1;
	}
}

static uint32_t mem32(uint32_t a) {
	uint32_t v;
	uc_mem_read(uc, a, &v, 4);
	return v;
}
static uint16_t mem16(uint32_t a) {
	uint16_t v;
	uc_mem_read(uc, a, &v, 2);
	return v;
}

/* jump to guest target|T, or leave native code if it isn't an allowed entry */
static void do_dispatch(uint32_t a) {
	uint32_t t = a & ~1u;
	int thumb = a & 1;
	if (!thumb) t &= ~3u;
	uint32_t host = gba_rec_is_allowed(&rec, t | (uint32_t) thumb) ? gba_rec_lookup(&rec, t | (uint32_t) thumb) : 0;
	if (host) {
		wr(UC_ARM_REG_PC, host | 1);
		return;
	}
	/* a refused target inside translated code = a recipe gap (BIOS etc. is expected) */
	if (gba_rec_lookup(&rec, t | (uint32_t) thumb)) note_miss(t | (uint32_t) thumb);
	stop(EX_MISS, t, thumb, read_flags());
}

static void hook(uc_engine *u, uint64_t addr, uint32_t size, void *user) {
	(void) u;
	(void) size;
	(void) user;
	uint32_t off = (uint32_t) (addr - HELPERS);
	int h = (int) (off / REC_HELPER_STRIDE);
	int32_t back = (int32_t) (REC_HELPER_STRIDE - 4 - off % REC_HELPER_STRIDE) / 4;   /* slots below the helper */
	int32_t k = back <= REC_FOLD_MAX ? back : -(back - 32);   /* = gba_rec_helper_entry */
	if (k) wr(UC_ARM_REG_R9, rd(UC_ARM_REG_R9) - (uint32_t) k);  /* cycles folded into this entry */
	uint32_t a = rd(UC_ARM_REG_R12);
	uint32_t site = rd(UC_ARM_REG_LR) & ~1u;  /* inline data after the BL, for those that have it */
	int based = h >= REC_H_BASED && h < REC_H_BASED + 6 * 9;
	if (based) { /* BL; .hword offset: address = r<b> + offset, return past it */
		static const int generic[6] = { REC_H_LD8, REC_H_LD16R, REC_H_LD32R, REC_H_ST8, REC_H_ST16, REC_H_ST32 };
		int b = (h - REC_H_BASED) % 9;
		a = rd(b == 8 ? UC_ARM_REG_R8 : low_regs[b]) + mem16(site);
		h = generic[(h - REC_H_BASED) / 9];
		wr(UC_ARM_REG_LR, (site + 2) | 1);   /* the slot's bx lr returns past the offset */
	}
	int io = (a >> 24) == 4;
	++st.helper_calls;
	switch (h) {
	case REC_H_CHECK: {
		uint32_t pc_t = mem32(site);
		gba_rec_ctx_t c;
		ctx_read(&c);
		if ((int32_t) rd(UC_ARM_REG_R9) <= 0 || c.event) {
			stop(EX_CKPT, pc_t & ~1u, pc_t & 1, read_flags());
		} else {
			wr(UC_ARM_REG_PC, (site + 4) | 1);
		}
		return;
	}
	case REC_H_CALL: {
		uint32_t lr = mem32(site);
		uc_mem_write(uc, CTX_ADDR + REC_CTX_LR, &lr, 4);
		wr(UC_ARM_REG_PC, (site + 4) | 1);
		return;
	}
	case REC_H_PUSH: case REC_H_POP: case REC_H_POPPC: {
		uint32_t list = mem16(site);
		uint32_t n = (uint32_t) __builtin_popcount(list & 0x1FF);
		uint32_t sp = rd(UC_ARM_REG_R8);
		G->run_budget = (int32_t) rd(UC_ARM_REG_R9);
		if (h == REC_H_PUSH) {
			uint32_t p = sp - 4 * n;
			wr(UC_ARM_REG_R8, p);
			for (int reg = 0; reg < 8; ++reg) {
				if (list & (1u << reg)) { gba_write32(G, p & ~3u, rd(low_regs[reg])); p += 4; }
			}
			if (list & 0x100) gba_write32(G, p & ~3u, mem32(CTX_ADDR + REC_CTX_LR));
			wr(UC_ARM_REG_R9, (uint32_t) G->run_budget);
			check_event();
			wr(UC_ARM_REG_PC, (site + 2) | 1);
			return;
		}
		uint32_t p = sp;
		for (int reg = 0; reg < 8; ++reg) {
			if (list & (1u << reg)) { wr(low_regs[reg], gba_read32(G, p & ~3u)); p += 4; }
		}
		if (h == REC_H_POP) {
			wr(UC_ARM_REG_R8, p);
			wr(UC_ARM_REG_PC, (site + 2) | 1);
			return;
		}
		uint32_t target = gba_read32(G, p & ~3u);
		wr(UC_ARM_REG_R8, p + 4);
		do_dispatch(target | 1);  /* pop {pc} stays in Thumb on ARMv4T */
		return;
	}
	default:
		break;
	}
	if (h <= REC_H_ST32 && io) {
		G->run_budget = (int32_t) rd(UC_ARM_REG_R9);
	}
	switch (h) {
	case REC_H_LD8: wr(UC_ARM_REG_R12, gba_read8(G, a)); break;
	case REC_H_LD16R: wr(UC_ARM_REG_R12, gba_ld16_rot(G, a)); break;
	case REC_H_LDS8: wr(UC_ARM_REG_R12, (uint32_t) (int32_t) (int8_t) gba_read8(G, a)); break;
	case REC_H_LDS16: wr(UC_ARM_REG_R12, gba_ld16_signed(G, a)); break;
	case REC_H_LD32R: wr(UC_ARM_REG_R12, gba_ld32_rot(G, a)); break;
	case REC_H_LD32A: wr(UC_ARM_REG_R12, gba_read32(G, a & ~3u)); break;
	case REC_H_ST8: gba_write8(G, a, (uint8_t) rd(UC_ARM_REG_R11)); break;
	case REC_H_ST16: gba_write16(G, a & ~1u, (uint16_t) rd(UC_ARM_REG_R11)); break;
	case REC_H_ST32: gba_write32(G, a & ~3u, rd(UC_ARM_REG_R11)); break;
	case REC_H_SWI: {
		uint32_t next = rd(UC_ARM_REG_R11) & ~1u;
		state_in();
		G->cpu.cpsr = (G->cpu.cpsr & 0x0FFFFFFFu & ~PSR_T) | read_flags() | ((rd(UC_ARM_REG_R11) & 1u) ? PSR_T : 0u);   /* (the call site's state, as gba_rt.c) */
		G->cpu.next_pc = next;
		int extra = gba_bios_swi(G, a, 1);
		G->run_budget -= extra;
		state_out();
		/* IntrWait rewinds to re-run itself, Halt halts, SoftReset jumps to ARM
		 * code: anything but "continue after the SWI" goes back to the runtime */
		if (G->cpu.next_pc != next || G->cpu.halted || !(G->cpu.cpsr & PSR_T)) {
			stop(EX_SWI, G->cpu.next_pc, !!(G->cpu.cpsr & PSR_T), G->cpu.cpsr & 0xF0000000u);
			return;
		}
		check_event();
		return;
	}
	case REC_H_DISPATCH:
		do_dispatch(a);
		return;
	case REC_H_EXIT:
		stop(EX_CKPT, a & ~1u, a & 1, rd(UC_ARM_REG_R11) & 0xF0000000u);
		return;
	case REC_H_INTERP:
		stop(EX_INTERP, a & ~1u, a & 1, read_flags());
		return;
	case REC_H_SYSREG:   /* an ARM MRS/MSR at guest pc a: as gba_rt.c REC_OP_SYSREG */
		state_in();
		G->cpu.cpsr = (G->cpu.cpsr & 0x0FFFFFFFu & ~PSR_T) | read_flags();
		G->run_budget -= gba_cpu_step_arm(G, a);
		state_out();
		wr(UC_ARM_REG_APSR_NZCVQ, G->cpu.cpsr & 0xF0000000u);
		check_event();
		return;
	default:
		fprintf(stderr, "rec: bad helper %d\n", h);
		stop(EX_INTERP, G->cpu.next_pc, 1, read_flags());
		return;
	}
	if (h >= REC_H_ST8 || io) {
		if (io) wr(UC_ARM_REG_R9, (uint32_t) G->run_budget);
		check_event();
	}
}

static void enter_native(gba_t *g, uint32_t pc_t) {
	uint32_t pc = pc_t & ~1u;
	if (getenv("GBA_REC_TRACE_ENTRY") && g->frame < 2)   /* (debug: every native entry, no forced exits) */
		printf("E %08x %llu\n", pc_t, (unsigned long long) (g->cycles + (uint64_t) (g->slice_len - g->run_budget)));
	uint32_t host = gba_rec_lookup(&rec, pc_t);
	gba_rec_ctx_t c;
	memset(&c, 0, sizeof(c));
	for (int i = 0; i < 5; ++i) c.r8_12[i] = g->cpu.r[8 + i];
	c.lr = g->cpu.r[14];
	ctx_write(&c);
	for (int i = 0; i < 8; ++i) wr(low_regs[i], g->cpu.r[i]);
	wr(UC_ARM_REG_R8, g->cpu.r[13]);
	wr(UC_ARM_REG_R9, (uint32_t) g->run_budget);
	wr(UC_ARM_REG_R10, CTX_ADDR);
	wr(UC_ARM_REG_APSR_NZCVQ, g->cpu.cpsr & 0xF0000000u);
	if (tracing(g)) {
		/* leave at the next checkpoint; enter past this one's check code (36 bytes) */
		uint32_t one = 1;
		uc_mem_write(uc, CTX_ADDR + REC_CTX_EVENT, &one, 4);
		if (gba_cpu_is_checkpoint(g, pc, pc_t & 1)) host += REC_CHECK_SIZE;
	}
	ex.reason = EX_NONE;
	++st.entries;
	uc_err e = uc_emu_start(uc, host | 1, 0, 0, 0);
	if (e != UC_ERR_OK || ex.reason == EX_NONE) {
		fprintf(stderr, "rec: native run failed at guest %08x (host pc %08x): %s\n", pc, rd(UC_ARM_REG_PC), uc_strerror(e));
		exit(1);
	}
	state_in();
	g->cpu.next_pc = ex.pc;
	g->cpu.cpsr = (g->cpu.cpsr & 0x0FFFFFFFu & ~PSR_T) | (ex.flags & 0xF0000000u) | (ex.thumb ? PSR_T : 0);
	++st.exits[ex.reason];
	if (ex.reason == EX_INTERP) {
		g->native_skip_pc = ex.pc;  /* in gba_t so save states stay exact */
		if (!getenv("GBA_HOST_NO_RESUME")) gba_resume_pc = ex.pc + (ex.thumb ? 2u : 4u);
	}
}

/* pc_t: guest pc with bit 0 = Thumb */
static int native_ready(gba_t *g, uint32_t pc_t) {
	if (g->native_skip_pc && (pc_t & ~1u) == g->native_skip_pc) {
		g->native_skip_pc = 0;
		return 0;
	}
	int ok = (pc_t & ~1u) != rec.idle_pc && (pc_t & ~1u) != rec.twait_pc && (pc_t & ~1u) != rec.fprog_pc &&
	         (pc_t & ~1u) != rec.mix_pc && gba_rec_lookup(&rec, pc_t) != 0;
	if (ok && tracing(g)) trace_ckpt(g, pc_t);
	return ok;
}

/* GBA_INSN_TRACE=from,to (cycle times): every interpreted instruction */
static uint64_t itrace_from, itrace_to;
static void insn_trace(gba_t *g, uint32_t pc_t, int cost) {
	uint64_t t = g->cycles + (uint64_t) (g->slice_len - g->run_budget);
	if (t >= itrace_from && t <= itrace_to) printf("I %08x %d %llu\n", pc_t, cost, (unsigned long long) t);
}

/* reference run with tracing: log the same checkpoints, never go native */
static int trace_only_ready(gba_t *g, uint32_t pc_t) {
	if (tracing(g) && (pc_t & ~1u) != rec.idle_pc && (pc_t & ~1u) != rec.twait_pc &&
	    (pc_t & ~1u) != rec.fprog_pc && (pc_t & ~1u) != rec.mix_pc && gba_rec_lookup(&rec, pc_t))
		trace_ckpt(g, pc_t);
	return 0;
}

static int32_t rec_run(gba_t *g, int32_t cycles) {
	for (;;) {
		g->want_native = 0;
		gba_cpu_run(g, cycles);
		if (!g->want_native) break;
		enter_native(g, g->cpu.next_pc | ((g->cpu.cpsr & PSR_T) ? 1u : 0u));
	}
	return g->slice_len - g->run_budget;
}

static void attach_segments(gba_t *g) {
	g->n_ckpt_seg = rec.nseg;
	for (int i = 0; i < rec.nseg; ++i) {
		g->ckpt_seg[i].lo = rec.seg[i].lo;
		g->ckpt_seg[i].hi = rec.seg[i].hi;
		g->ckpt_seg[i].bits = rec.seg[i].ckpt;
	}
}

static void print_line(const char *line) { fprintf(stderr, "%s\n", line); }

/* ---------------------------------------------------------------- --rt mode
 * The device runtime itself: gba_rt.c (C) + the gba_rt_m33.S blob, run from a
 * .pp image (gba_pp.h) mapped at its flash-slot address. Guest memory, the
 * context and the image are host memory mapped into Unicorn by pointer, so
 * the C side and the assembly share them as on the device. Only the C call
 * behind ctx->slow is a hook. */
static gba_rt_t rt;
static gba_rec_ctx_t *rt_ctx;
static uint8_t *rt_img;

static uint32_t blob_off(int i) {   /* entry i of the built-in blob's table */
	uint32_t v;
	memcpy(&v, gba_rt_blob_bin + 4 * i, 4);
	return v;
}

static uint64_t slow_hist[16][17];   /* [op][region] (region 16 = >= 0x10) */
static uint32_t io_hist[0x400 / 2][2];   /* I/O accesses by register: [reg][load/store] */
static uint32_t hot_io = 0x10C, hot_site[64], hot_n[64];   /* call sites of one I/O register */
static int n_hot;

/* guest pc|T of the instruction whose code contains host address h (only
 * when this run translated: not with --pp) */
static uint32_t guest_of_host(uint32_t h) {
	uint32_t best = 0, best_pc = 0;
	for (int si = 0; si < rec.nseg; ++si) {
		const gba_rec_seg_t *sg = &rec.seg[si];
		for (uint32_t i = 0; i < (sg->hi - sg->lo) >> 1; ++i) {
			uint32_t m = sg->map[i];
			if (m && rec.host_base + m - 1 <= h && rec.host_base + m - 1 > best) {
				best = rec.host_base + m - 1;
				best_pc = (sg->lo + 2 * i) | ((sg->thumb[i >> 3] >> (i & 7)) & 1);
			}
		}
	}
	return best_pc;
}

static void slow_hook(uc_engine *u, uint64_t addr, uint32_t size, void *user) {
	(void) u; (void) addr; (void) size; (void) user;
	uint32_t op = rd(UC_ARM_REG_R1), a = rd(UC_ARM_REG_R2);
	uint32_t reg = a >> 24;
	if (op < 16) ++slow_hist[op][op >= REC_OP_SWI ? 0 : reg > 15 ? 16 : reg];
	if (op <= REC_OP_ST32 && reg == 4 && (a & 0xFFFFFF) < 0x400) ++io_hist[(a & 0x3FF) >> 1][op >= REC_OP_ST8];
	if (op <= REC_OP_ST32 && reg == 4 && (a & 0x3FF) == hot_io && getenv("GBA_RT_SLOW_HIST")) {
		uint32_t site = mem32(rd(UC_ARM_REG_SP) + 4);   /* slow_call's frame: the generated code's return */
		int i;
		for (i = 0; i < n_hot && hot_site[i] != site; ++i) {}
		if (i == n_hot && n_hot < 64) hot_site[n_hot++] = site;
		if (i < 64) ++hot_n[i];
	}
	wr(UC_ARM_REG_R0, gba_rt_slow(rt_ctx, op, a, rd(UC_ARM_REG_R3)));
}

static uint64_t m33_count;   /* M33 instructions Unicorn ran (GBA_HOST_FRAME_PROF only) */
static void m33_count_hook(uc_engine *u, uint64_t addr, uint32_t size, void *user) {
	(void) u; (void) addr; (void) size; (void) user;
	++m33_count;
}

static uint64_t uc_ns;   /* host time inside Unicorn (GBA_HOST_FRAME_PROF: the rest is the C runtime) */
static uint64_t uc_now_ns(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t) ts.tv_sec * 1000000000u + (uint64_t) ts.tv_nsec;
}

static void uc_exec(gba_rec_ctx_t *c, uint32_t host_pc) {
	(void) c;
	const uint64_t t0 = uc_now_ns();
	uint32_t stop = gba_rt_entry(rt.pp, rt.img, GBA_RT_STOP);
	wr(UC_ARM_REG_R0, CTX_ADDR);
	wr(UC_ARM_REG_R1, host_pc);
	wr(UC_ARM_REG_SP, HSTACK + 0x8000);
	wr(UC_ARM_REG_LR, stop | 1);
	uc_err e = uc_emu_start(uc, gba_rt_entry(rt.pp, rt.img, GBA_RT_ENTER) | 1, stop, 0, 0);
	if (e != UC_ERR_OK || (rd(UC_ARM_REG_PC) & ~1u) != stop) {
		fprintf(stderr, "rt: native run failed (host pc %08x, host sp %08x): %s\n", rd(UC_ARM_REG_PC),
		        rd(UC_ARM_REG_SP), uc_strerror(e));
		exit(1);
	}
	if (rd(UC_ARM_REG_SP) != HSTACK + 0x8000) {
		fprintf(stderr, "rt: host stack unbalanced (%08x)\n", rd(UC_ARM_REG_SP));
		exit(1);
	}
	uc_ns += uc_now_ns() - t0;
}

static void *map_ptr(uint32_t addr, size_t size, void *p) {
	size = (size + 0x3FFF) & ~(size_t) 0x3FFF;
	if (!p) {
		if (posix_memalign(&p, 0x4000, size)) return NULL;
		memset(p, 0, size);
	}
	uc_err e = uc_mem_map_ptr(uc, addr, size, UC_PROT_ALL, p);
	if (e) {
		fprintf(stderr, "uc_mem_map_ptr %08x: %s\n", addr, uc_strerror(e));
		return NULL;
	}
	return p;
}

static uint8_t *read_all(const char *path, uint32_t *len) {
	FILE *f = fopen(path, "rb");
	if (!f) return NULL;
	fseek(f, 0, SEEK_END);
	long n = ftell(f);
	fseek(f, 0, SEEK_SET);
	uint8_t *b = malloc((size_t) n + 1);
	if (!b || fread(b, 1, (size_t) n, f) != (size_t) n) {
		fclose(f);
		free(b);
		return NULL;
	}
	fclose(f);
	*len = (uint32_t) n;
	return b;
}

/* img: a checked image (host copy). Maps it at its base and starts gba_rt. */
static int rt_setup(gba_t *g, const uint8_t *rom, uint32_t rom_size, const uint8_t *img_src, uint32_t img_len) {
	const gba_pp_hdr_t *pp = gba_pp_check(img_src, img_len, 1);
	if (!pp) {
		fprintf(stderr, "rt: not a valid .pp image\n");
		return -1;
	}
	if (pp->blob_crc != gba_pp_crc32(0, gba_rt_blob_bin, gba_rt_blob_bin_len)) {
		fprintf(stderr, "rt: the image was made for other helpers (gba_rt_m33.S changed): rebuild it\n");
		return -1;
	}
	/* the ROM as the device stores it: each 1 MB chunk without its fill tail,
	 * packed; the C core reads the same bytes through the same map */
	static gba_rom_map_t map;
	uint32_t zero_len = gba_rt_rom_layout(rom, rom_size, map.len, map.fill), packed = 0;
	if (zero_len != pp->zero_len || memcmp(map.len, pp->rom_len, sizeof(map.len)) ||
	    memcmp(map.fill, pp->rom_fill, sizeof(map.fill))) {
		fprintf(stderr, "rt: the image was made for another ROM\n");
		return -1;
	}
	rt_img = map_ptr(pp->base, pp->total_size, NULL);
	if (!rt_img) return -1;
	memcpy(rt_img, img_src, pp->total_size);
	pp = (const gba_pp_hdr_t *) (const void *) rt_img;
	rt_ctx = map_ptr(CTX_ADDR, sizeof(gba_rec_ctx_t), NULL);
	for (int c = 0; c < 16; ++c) packed += (map.len[c] + 15) & ~15u;
	uint8_t *view = map_ptr(ROMV_ADDR, packed ? packed : 1, NULL);
	const int need_ff = gba_rt_rom_needs_fill(map.len, map.fill, 0xFF);
	gba_rt_addrs_t a = { .ctx = CTX_ADDR, .g = GT_ADDR, .vram = VR_ADDR, .zero = zero_len ? ZERO_ADDR : 0,
	                     .ff = need_ff ? FF_ADDR : 0, .slow = gba_rt_entry(pp, rt_img, GBA_RT_SLOW_TRAP) | 1 };
	/* EWRAM: one block mapped at EW_ADDR, its pages in whatever order gba_host put them */
	uint8_t *ew_block = g->ewram[0];
	for (int i = 1; i < GBA_EWRAM_PAGES; ++i) if (g->ewram[i] < ew_block) ew_block = g->ewram[i];
	for (int i = 0; i < GBA_EWRAM_PAGES; ++i) a.ewram[i] = EW_ADDR + (uint32_t) (g->ewram[i] - ew_block);
	uint32_t at = 0;
	for (int c = 0; c < 16 && view; ++c) {
		if (!map.len[c]) continue;
		memcpy(view + at, rom + (uint32_t) c * GBA_ROM_CHUNK, map.len[c]);
		map.ptr[c] = view + at;
		a.rom_chunk[c] = ROMV_ADDR + at;
		at += (map.len[c] + 15) & ~15u;
	}
	gba_set_rom_map(g, &map);
	/* gba_host allocates the gba_t page aligned, rounded up to 16 KB */
	if (!rt_ctx || !view || !map_ptr(GT_ADDR, sizeof(gba_t), g) || !map_ptr(EW_ADDR, GBA_EWRAM_SIZE, ew_block) ||
	    !map_ptr(VR_ADDR, GBA_VRAM_SIZE, g->vram)) return -1;
	if (zero_len && !map_ptr(ZERO_ADDR, zero_len, NULL)) return -1;
	if (need_ff) {
		uint8_t *ff = map_ptr(FF_ADDR, GBA_RT_ROM_PAGE, NULL);
		if (!ff) return -1;
		memset(ff, 0xFF, GBA_RT_ROM_PAGE);
	}
	fprintf(stderr, "rt: image %u KB at %08x: helpers %u B, code %u KB, dispatch %u allowed + %u checkpoint entries "
	        "in %u slots (%u KB)\n", pp->total_size / 1024, pp->base, pp->blob_len, pp->code_len / 1024, pp->n_allowed,
	        pp->n_ckpt_only, pp->disp_slots, pp->disp_slots * 8 / 1024);
	fprintf(stderr, "rt: ROM stored as %u KB in chunks of whole 64 KB pages (flat %u KB), zero page %u KB, "
	        "0xFF page %u KB\n", packed / 1024, rom_size / 1024, zero_len / 1024, need_ff ? GBA_RT_ROM_PAGE / 1024 : 0);
	gba_rt_init(&rt, g, rt_img, rt_ctx, &a, uc_exec);
	uc_hook hh;
	uint32_t trap = gba_rt_entry(pp, rt_img, GBA_RT_SLOW_TRAP);
	uc_hook_add(uc, &hh, UC_HOOK_CODE, (void *) slow_hook, NULL, trap, trap);
	if (getenv("GBA_HOST_FRAME_PROF")) uc_hook_add(uc, &hh, UC_HOOK_CODE, (void *) m33_count_hook, NULL, 1, 0);
	return 0;
}

/* GBA_HOST_FRAME_PROF: totals since the start, for per-frame deltas (gba_host.c) */
void gba_rec_uc_counts(gba_rec_uc_counts_t *c) {
	memset(c, 0, sizeof *c);
	if (native_on != 2) return;
	c->entries = rt.st.entries;
	c->interp = rt.st.exits[REC_EX_INTERP];
	c->miss = rt.st.exits[REC_EX_MISS];
	c->swi = rt.st.exits[REC_EX_SWI];
	c->slow = rt.st.slow;
	c->m33 = m33_count;
	c->uc_ns = uc_ns;
}

static int open_unicorn(void) {
	uc_err e = uc_open(UC_ARCH_ARM, UC_MODE_THUMB | UC_MODE_MCLASS, &uc);
	if (e) {
		fprintf(stderr, "uc_open: %s\n", uc_strerror(e));
		return -1;
	}
	uc_ctl_set_cpu_model(uc, UC_CPU_ARM_CORTEX_M33);
	uc_mem_map(uc, HSTACK, 0x10000, UC_PROT_ALL);
	wr(UC_ARM_REG_SP, HSTACK + 0x8000);
	return 0;
}

/* --pp-stream: the device's way (gba_load.h gba_translate), with a file for
 * the flash slot */
static int file_write(void *arg, uint32_t at, const uint8_t *p, uint32_t n) {
	FILE *f = arg;
	return fseek(f, (long) at, SEEK_SET) || fwrite(p, 1, n, f) != n;
}
static void free_prefix(void *arg) { free(arg); }

int gba_rec_uc_pp_stream(const uint8_t *rom, uint32_t rom_size, const char *recipe_path, const char *out_path) {
	uint32_t n;
	uint8_t *blob = read_all(recipe_path, &n);
	gba_recipe_t rc;
	if (!blob || gba_recipe_parse(&rc, blob, n)) {
		fprintf(stderr, "bad recipe %s\n", recipe_path);
		return -1;
	}
	gba_pp_in_t in;
	memset(&in, 0, sizeof in);
	in.base = GBA_PP_BASE;
	in.blob = gba_rt_blob_bin;
	in.blob_len = gba_rt_blob_bin_len;
	memcpy(in.rom_sha1, rc.sha1, 20);   /* (the device: the file's own, checked equal to it) */
	in.recipe_crc = gba_pp_crc32(0, blob, n);
	if (gba_host_patched) in.recipe_crc = gba_pp_crc32(in.recipe_crc, (const uint8_t *) gba_em_patches, sizeof gba_em_patches);
	free(blob);
	in.idle_pc = GBA_EM_IDLE_PC;
	in.twait_pc = GBA_EM_TWAIT_PC;
	in.fprog_pc = GBA_EM_FPROG_PC;
	in.mix_pc = GBA_EM_MIX_PC;
	in.irq_pc = GBA_EM_IRQ_PC;
	/* the layout from pieces of changing sizes (the device's are its reads),
	 * which must give gba_rt_rom_layout's answer */
	gba_rt_layout_t lt;
	gba_rt_layout_init(&lt);
	for (uint32_t at = 0, k = 0; at < rom_size; ++k) {
		static const uint32_t sizes[] = { 1, 4095, 4096, 65537, 3, 262144, 77777 };
		uint32_t m = sizes[k % 7] < rom_size - at ? sizes[k % 7] : rom_size - at;
		gba_rt_layout_feed(&lt, rom + at, m);
		at += m;
	}
	uint32_t zl_ref[16];
	uint8_t fl_ref[16];
	uint32_t zero_ref = gba_rt_rom_layout(rom, rom_size, zl_ref, fl_ref);
	in.zero_len = gba_rt_layout_end(&lt, in.rom_len, in.rom_fill);
	if (in.zero_len != zero_ref || memcmp(in.rom_len, zl_ref, sizeof zl_ref) || memcmp(in.rom_fill, fl_ref, sizeof fl_ref)) {
		fprintf(stderr, "pp-stream: the streamed ROM layout differs from gba_rt_rom_layout\n");
		return -1;
	}
	/* only the prefix the translator reads, in a buffer of its own: a read
	 * past it gives 0, which the image comparison would show */
	uint32_t need = gba_rec_rom_need(&rc);
	if (need > rom_size) need = rom_size;
	uint8_t *prefix = malloc(need);
	if (!prefix) return -1;
	memcpy(prefix, rom, need);
	FILE *f = fopen(out_path, "wb");
	if (!f) {
		fprintf(stderr, "cannot write %s\n", out_path);
		free(prefix);
		return -1;
	}
	gba_pp_out_t o = { .write = file_write, .arg = f };
	gba_pp_hdr_t h;
	uint8_t head[GBA_PP_HDR];
	int r = gba_pp_translate(&rc, prefix, need, &in, &o, free_prefix, prefix, &h);
	if (!r) {
		memset(head, 0, sizeof head);
		memcpy(head, &h, sizeof h);
		r = file_write(f, 0, head, sizeof head);
	}
	r |= fclose(f) != 0;
	gba_recipe_free(&rc);
	if (r) {
		fprintf(stderr, "pp-stream: translation failed\n");
		return -1;
	}
	fprintf(stderr, "pp-stream: wrote %s (%u KB, CRC %08x) from the ROM's first %u KB\n", out_path,
	        (unsigned) (h.total_size / 1024), (unsigned) h.crc, (unsigned) (need / 1024));
	return 0;
}

int gba_rec_uc_setup(gba_t *g, const uint8_t *rom, uint32_t rom_size, const char *recipe_path, int native,
                     const char *pp_in, const char *pp_out) {
	G = g;
	native_on = native;
	if (pp_in) { /* run a saved image: no recipe, no translation */
		uint32_t len;
		uint8_t *img = read_all(pp_in, &len);
		if (!img) {
			fprintf(stderr, "cannot read %s\n", pp_in);
			return -1;
		}
		native_on = 2;
		int r = open_unicorn() || rt_setup(g, rom, rom_size, img, len);
		free(img);
		return r ? -1 : 0;
	}
	uint32_t n;
	uint8_t *blob = read_all(recipe_path, &n);
	if (!blob) {
		fprintf(stderr, "cannot open recipe %s\n", recipe_path);
		return -1;
	}
	if (gba_recipe_parse(&recipe, blob, n)) {
		fprintf(stderr, "bad recipe %s\n", recipe_path);
		return -1;
	}
	uint32_t recipe_crc = gba_pp_crc32(0, blob, n);
	if (gba_host_patched) recipe_crc = gba_pp_crc32(recipe_crc, (const uint8_t *) gba_em_patches, sizeof gba_em_patches);
	free(blob);
	memset(&rec, 0, sizeof(rec));
	rec.rom = rom;
	rec.rom_size = rom_size;
	rec.rc = &recipe;
	if (native == 2) { /* link for the image: helpers in its blob, code after them */
		uint32_t blob_at = GBA_PP_BASE + GBA_PP_HDR;
		rec.host_base = GBA_PP_BASE + gba_pp_code_off(gba_rt_blob_bin_len);
		for (int h = 0; h < REC_H_COUNT; ++h) rec.helper[h] = blob_at + blob_off(h);
	} else {
		rec.host_base = HOST_CODE;
		for (int h = 0; h < REC_H_COUNT; ++h) rec.helper[h] = HELPERS + REC_HELPER_STRIDE * (uint32_t) (h + 1) - 4;
	}
	rec.idle_pc = g->idle_pc;
	rec.twait_pc = g->twait_pc;
	rec.fprog_pc = gba_get_fprog_pc();
	rec.mix_pc = gba_get_mix_pc();
	rec.irq_ret_pc = gba_get_irq_pc() ? gba_get_irq_pc() + GBA_IRQ_RET_OFF : 0;
	if (gba_rec_translate(&rec)) {
		fprintf(stderr, "translation failed\n");
		return -1;
	}
	fprintf(stderr, "rec: %d segments, %u instructions (%u ARM, %u Thumb copied verbatim), %u blocks, "
	        "%u checkpoints, %u interpreter stubs, %u dispatch stubs, %u KB of Thumb-2\n", rec.nseg, rec.n_insn,
	        rec.n_arm, rec.n_verbatim, rec.n_blocks, rec.n_ckpt, rec.n_interp, rec.n_stub, rec.size / 1024);
	if (getenv("GBA_REC_SIZES")) gba_rec_size_report(&rec, print_line);
	const char *tr = getenv("GBA_REC_TRACE");
	if (tr && sscanf(tr, "%u,%u", &trace_from, &trace_to) == 2) {
		trace_on = 1;
	}
	const char *it = getenv("GBA_INSN_TRACE");
	if (it && sscanf(it, "%llu,%llu", (unsigned long long *) &itrace_from, (unsigned long long *) &itrace_to) == 2) {
		g->insn_hook = insn_trace;
	}
	if (native == 2) {
		uint32_t len, zl[16];
		uint8_t fl[16];
		uint32_t zero_len = gba_rt_rom_layout(rom, rom_size, zl, fl);
		uint8_t *img = gba_pp_build(&rec, gba_rt_blob_bin, gba_rt_blob_bin_len, GBA_PP_BASE, recipe.sha1, recipe_crc,
		                            zl, fl, zero_len, &len);
		if (!img) {
			fprintf(stderr, "rt: image build failed\n");
			return -1;
		}
		if (pp_out) {
			FILE *f = fopen(pp_out, "wb");
			if (!f || fwrite(img, 1, len, f) != len) {
				fprintf(stderr, "cannot write %s\n", pp_out);
				return -1;
			}
			fclose(f);
			fprintf(stderr, "rt: wrote %s (%u KB)\n", pp_out, len / 1024);
		}
		int r = open_unicorn() || rt_setup(g, rom, rom_size, img, len);
		free(img);
		return r ? -1 : 0;
	}
	attach_segments(g);
	if (!native) {
		if (trace_on) g->native_ready = trace_only_ready;
		return 0;  /* checkpoint-mode interpreter only: the reference run */
	}
	if (open_unicorn()) return -1;
	uint32_t code_len = (rec.size + 0xFFFF) & ~0xFFFFu;
	uc_mem_map(uc, HOST_CODE, code_len, UC_PROT_ALL);
	uc_mem_write(uc, HOST_CODE, rec.code, rec.size);
	uc_mem_map(uc, HELPERS, 0x10000, UC_PROT_ALL);
	uint16_t slot[2] = { 0x4770, 0xBF00 };  /* bx lr; nop */
	for (uint32_t o = 0; o < REC_HELPER_STRIDE * REC_H_COUNT; o += 4) uc_mem_write(uc, HELPERS + o, slot, 4);
	uc_mem_map(uc, CTX_ADDR, 0x10000, UC_PROT_ALL);
	uc_hook hh;
	uc_hook_add(uc, &hh, UC_HOOK_CODE, (void *) hook, NULL, HELPERS, HELPERS + REC_HELPER_STRIDE * REC_H_COUNT - 1);
	g->native_ready = native_ready;
	g->cpu_run = rec_run;
	return 0;
}

void gba_rec_uc_report(void) {
	if (!native_on) return;
	if (native_on == 2) {
		printf("native (rt): %llu entries, exits: checkpoint %llu, interp %llu, miss %llu, swi %llu; %llu slow calls "
		       "(+ %llu I/O on gba_rt_slow's fast paths)\n",
		       (unsigned long long) rt.st.entries, (unsigned long long) rt.st.exits[REC_EX_CKPT],
		       (unsigned long long) rt.st.exits[REC_EX_INTERP], (unsigned long long) rt.st.exits[REC_EX_MISS],
		       (unsigned long long) rt.st.exits[REC_EX_SWI], (unsigned long long) rt.st.slow,
		       (unsigned long long) rt.st.tpeek);
		for (int i = 0; i < rt.n_miss; ++i) printf("  recipe miss %08x x%u\n", rt.miss_pc[i], rt.miss_n[i]);
		if (getenv("GBA_RT_SLOW_HIST")) {
			static const char *ops[] = { "ld8", "ld16r", "lds8", "lds16", "ld32r", "ld32a", "st8", "st16", "st32",
			                             "swi", "push", "pop", "poppc" };
			for (int op = 0; op <= REC_OP_POPPC; ++op) {
				for (int r = 0; r < 17; ++r) {
					if (slow_hist[op][r]) printf("  slow %-6s region %2x: %llu\n", ops[op], r, (unsigned long long) slow_hist[op][r]);
				}
			}
			for (int i = 0; i < n_hot; ++i) {
				if (hot_n[i] > 1000) printf("  io %03x read at guest %08x: %u\n", hot_io, guest_of_host(hot_site[i] & ~1u), hot_n[i]);
			}
			for (int i = 0; i < 0x200; ++i) {
				if (io_hist[i][0] + io_hist[i][1] > 1000) printf("  io %03x: %u loads, %u stores\n", i * 2, io_hist[i][0], io_hist[i][1]);
			}
		}
		return;
	}
	printf("native: %llu entries, exits: checkpoint %llu, interp %llu, miss %llu, swi %llu; %llu helper calls\n",
	       (unsigned long long) st.entries, (unsigned long long) st.exits[EX_CKPT],
	       (unsigned long long) st.exits[EX_INTERP], (unsigned long long) st.exits[EX_MISS],
	       (unsigned long long) st.exits[EX_SWI], (unsigned long long) st.helper_calls);
	if (st.n_miss) {
		printf("recipe misses (translated targets the dispatcher refused; bit 0 = Thumb):\n");
		for (int i = 0; i < st.n_miss; ++i) printf("  %08x x%u\n", st.miss_pc[i], st.miss_n[i]);
	}
}

/* Re-apply the per-run hooks after gba_reset() (which clears them). */
void gba_rec_uc_attach(gba_t *g) {
	if (native_on == 2) {
		gba_rt_attach(&rt, g);
		return;
	}
	attach_segments(g);
	if (native_on) {
		g->native_ready = native_ready;
		g->cpu_run = rec_run;
	}
}

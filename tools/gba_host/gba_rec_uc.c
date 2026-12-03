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

/* GBA_HOST_XIP=LAYOUT[:N]: the device's XIP cache (16 KB, 2-way, 8-byte
 * lines, LRU; write-allocate, write-back for PSRAM) under native code, which
 * is what the device's "native" bucket's misses are. LAYOUT = where the ROM's
 * chunks 0-F are, as the device's load log prints it (P/X = PSRAM, C/F =
 * flash, . = none); N = EWRAM pages in SRAM (the first N of gba_ewram_hot,
 * default 3). Code, helpers and the dispatch hash are flash (the image's
 * slot); the gba_t, context, VRAM and the host stack are SRAM. Only the M33
 * code Unicorn runs is modelled: the C runtime between native runs evicts
 * lines too on the device, so these are a floor. Per frame in
 * GBA_HOST_FRAME_PROF's line; GBA_HOST_XIP_TOP=FROM,TO: the misses of frames
 * FROM..TO by code (guest function) / ROM page / EWRAM page at the end. */
enum { XC_CODE, XC_BLOB, XC_HASH, XC_IMG, XC_ROMP, XC_ROMF, XC_EW, XC_FILL, XC_N };
#define XIP_SETS 1024u
static uint32_t xip_tag[XIP_SETS][2];   /* (device address >> 3) + 1, 0 = empty */
static uint8_t xip_dirty[XIP_SETS][2], xip_lru[XIP_SETS];   /* lru = the way to evict next */
static uint64_t xip_acc, xip_miss[XC_N], xip_wmiss, xip_wb;
static int xip_on, xip_top_on;
static unsigned long xip_top_from, xip_top_to;
static uint32_t xip_rom_dev[16];   /* device address of chunk c's first byte; 0 = SRAM (never) */
static uint32_t xip_rom_host[16], xip_rom_len[16];
static uint32_t xip_ew_dev[GBA_EWRAM_PAGES];   /* 0 = SRAM */
static uint32_t xip_ew_host[GBA_EWRAM_PAGES];
static uint32_t xip_last_line;   /* the last code line fetched (a straight run hits it) */
/* GBA_HOST_XIP_TOP: misses by host code 64-byte block, ROM 4 KB page, EWRAM page */
#define XT_CODE_N (1u << 17)   /* 8 MB of image / 64 */
static uint32_t *xt_code, xt_rom[16 * 256], xt_ew[GBA_EWRAM_PAGES];
static uint32_t xt_hash, xt_blob;
static gba_t *xip_g;

/* GBA_HOST_XIP_PIN=N,F[,blob]: at frame F pin the N image lines (any, or
 * the helper blob's only) that missed most so far, one per set at most, in
 * the way the hardware picks for the address (bit 13: xip_cache.h "selected
 * by address modulo XIP_CACHE_SIZE"); a pinned way never misses or evicts */
static uint32_t *xip_line_miss;   /* per image line (image offset >> 3) */
static uint8_t xip_pinned[XIP_SETS];   /* way + 1 pinned, 0 = none */
static uint32_t xip_pin_n, xip_pin_frame, xip_pin_done, xip_pin_blob_only;

/* the image lines touched this frame (distinct): the frame's flash footprint */
static uint32_t *xip_stamp, xip_foot;
static void xip_touch(uint32_t dev, int cat, int write, uint32_t host_for_top) {
	const uint32_t line = (dev >> 3) + 1u, set = (dev >> 3) & (XIP_SETS - 1u);
	++xip_acc;
	if (xip_stamp && dev >= rt.pp->base && dev - rt.pp->base < rt.pp->total_size) {
		uint32_t *st = &xip_stamp[(dev - rt.pp->base) >> 3];
		if (*st != xip_g->frame + 1u) { *st = xip_g->frame + 1u; ++xip_foot; }
	}
	int w = xip_tag[set][0] == line ? 0 : xip_tag[set][1] == line ? 1 : -1;
	if (w < 0) {
		w = xip_lru[set];
		if (xip_pinned[set]) w = 2 - xip_pinned[set];   /* the other way */
		if (xip_line_miss && dev >= rt.pp->base && dev - rt.pp->base < rt.pp->total_size) ++xip_line_miss[(dev - rt.pp->base) >> 3];
		if (xip_dirty[set][w]) ++xip_wb;
		xip_tag[set][w] = line;
		xip_dirty[set][w] = 0;
		++xip_miss[cat];
		if (write) ++xip_wmiss;
		if (xip_top_on && xip_g->frame >= xip_top_from && xip_g->frame <= xip_top_to) {
			switch (cat) {
			case XC_CODE: if (xt_code) ++xt_code[((host_for_top - GBA_PP_BASE) >> 6) & (XT_CODE_N - 1u)]; break;
			case XC_BLOB: ++xt_blob; break;
			case XC_HASH: ++xt_hash; break;
			case XC_ROMP: case XC_ROMF: ++xt_rom[(host_for_top >> 12) & (16u * 256u - 1u)]; break;
			case XC_EW: ++xt_ew[host_for_top & 63u]; break;
			default: break;
			}
		}
	}
	xip_lru[set] = (uint8_t) (w ^ 1);
	if (write) xip_dirty[set][w] = 1;
}

static int xip_img_cat(uint32_t a) {
	const gba_pp_hdr_t *pp = rt.pp;
	const uint32_t off = a - pp->base;
	if (off >= pp->blob_off && off < pp->blob_off + pp->blob_len) return XC_BLOB;
	if (off >= pp->code_off && off < pp->code_off + pp->code_len) return XC_CODE;
	if (off >= pp->disp_off && off < pp->disp_off + pp->disp_slots * 8u) return XC_HASH;
	return XC_IMG;
}

static int xip_pin_cmp_v(const void *x, const void *y) {
	uint32_t a = xip_line_miss[*(const uint32_t *) x], b = xip_line_miss[*(const uint32_t *) y];
	return a < b ? 1 : a > b ? -1 : 0;
}
static void xip_do_pin(void) {
	const gba_pp_hdr_t *pp = rt.pp;
	const uint32_t nl = pp->total_size >> 3;
	uint32_t *idx = malloc(nl * 4), n = 0;
	for (uint32_t i = 0; i < nl; ++i) {
		if (!xip_line_miss[i]) continue;
		if (xip_pin_blob_only && xip_img_cat(pp->base + i * 8u) != XC_BLOB) continue;
		idx[n++] = i;
	}
	qsort(idx, n, 4, xip_pin_cmp_v);
	uint32_t pinned = 0, bytes_blob = 0;
	uint64_t covered = 0, total = 0;
	for (uint32_t i = 0; i < nl; ++i) total += xip_line_miss[i];
	for (uint32_t k = 0; k < n && pinned < xip_pin_n; ++k) {
		const uint32_t dev = pp->base + idx[k] * 8u, set = (dev >> 3) & (XIP_SETS - 1u), way = (dev >> 13) & 1u;
		if (xip_pinned[set]) continue;
		xip_pinned[set] = (uint8_t) (way + 1u);
		xip_tag[set][way] = (dev >> 3) + 1u;
		if (xip_dirty[set][way]) ++xip_wb;
		xip_dirty[set][way] = 0;
		covered += xip_line_miss[idx[k]];
		if (xip_img_cat(dev) == XC_BLOB) bytes_blob += 8;
		++pinned;
	}
	fprintf(stderr, "xip pin at frame %u: %u lines (%u B of them helpers), %.1f%% of the image's misses so far\n",
	        xip_pin_frame, pinned, bytes_blob, total ? 100.0 * (double) covered / (double) total : 0.0);
	free(idx);
	xip_pin_done = 1;
}

static void xip_code_hook(uc_engine *u, uint64_t addr, uint32_t size, void *user) {
	(void) u; (void) user;
	if (xip_pin_n && !xip_pin_done && xip_g->frame >= xip_pin_frame) xip_do_pin();
	const uint32_t a = (uint32_t) addr, last = (a + size - 1u) >> 3;
	for (uint32_t l = a >> 3; l <= last; ++l) {
		if (l == xip_last_line) continue;
		xip_last_line = l;
		xip_touch(l << 3, xip_img_cat(l << 3), 0, l << 3);
	}
}

static void xip_mem_hook(uc_engine *u, uc_mem_type type, uint64_t addr, int size, int64_t value, void *user) {
	(void) u; (void) value; (void) user;
	const uint32_t a = (uint32_t) addr, write = type == UC_MEM_WRITE;
	for (uint32_t l = a >> 3; l <= (a + (uint32_t) size - 1u) >> 3; ++l) {
		const uint32_t h = l << 3;
		if (h >= rt.pp->base && h - rt.pp->base < rt.pp->total_size) {
			xip_touch(h, xip_img_cat(h), 0, h);
		} else if (h >= ROMV_ADDR && h < ZERO_ADDR) {
			for (int c = 0; c < 16; ++c) {
				if (xip_rom_len[c] && h >= xip_rom_host[c] && h - xip_rom_host[c] < xip_rom_len[c]) {
					const uint32_t dev = xip_rom_dev[c] + (h - xip_rom_host[c]);
					xip_touch(dev, (dev >> 24) == 0x11 ? XC_ROMP : XC_ROMF, (int) write,
					          ((uint32_t) c << 20 | (h - xip_rom_host[c])) );
					break;
				}
			}
		} else if (h >= ZERO_ADDR && h < ZERO_ADDR + 0x00200000u) {
			xip_touch(0x11700000u + (h - ZERO_ADDR), XC_FILL, (int) write, 0);
		} else if (h >= EW_ADDR && h < EW_ADDR + GBA_EWRAM_SIZE) {
			for (int i = 0; i < GBA_EWRAM_PAGES; ++i) {
				if (h - xip_ew_host[i] < GBA_EWRAM_PAGE) {
					if (xip_ew_dev[i]) xip_touch(xip_ew_dev[i] + (h - xip_ew_host[i]), XC_EW, (int) write, (uint32_t) i);
					break;
				}
			}
		}
	}
}

static int xt_cmp_idx(const void *x, const void *y, const uint32_t *v) {
	uint32_t a = v[*(const uint32_t *) x], b = v[*(const uint32_t *) y];
	return a < b ? 1 : a > b ? -1 : 0;
}
static const uint32_t *xt_sort_v;
static int xt_cmp(const void *x, const void *y) { return xt_cmp_idx(x, y, xt_sort_v); }

/* the guest entry point (dispatch hash key) whose code starts at or before host h */
static uint32_t *xr_host, *xr_pc, xr_n;
static int xr_cmp(const void *x, const void *y) {
	uint32_t a = xr_host[*(const uint32_t *) x], b = xr_host[*(const uint32_t *) y];
	return a < b ? -1 : a > b;
}
static void xr_build(void) {
	const gba_pp_hdr_t *pp = rt.pp;
	const uint32_t *t = (const uint32_t *) (const void *) (rt_img + pp->disp_off);
	uint32_t n = 0;
	for (uint32_t i = 0; i < pp->disp_slots; ++i) if (t[2 * i] && t[2 * i + 1]) ++n;
	uint32_t *idx = malloc(n * 4), *hh = malloc(n * 4), *pc = malloc(n * 4);
	xr_host = malloc(n * 4);
	xr_pc = malloc(n * 4);
	n = 0;
	for (uint32_t i = 0; i < pp->disp_slots; ++i) {
		if (!t[2 * i] || !t[2 * i + 1]) continue;
		hh[n] = t[2 * i + 1] & ~1u;
		pc[n] = t[2 * i] & ~GBA_PP_CKPT_ONLY;
		idx[n] = n;
		++n;
	}
	uint32_t *sv = xr_host;
	xr_host = hh;
	qsort(idx, n, 4, xr_cmp);
	for (uint32_t i = 0; i < n; ++i) { sv[i] = hh[idx[i]]; xr_pc[i] = pc[idx[i]]; }
	xr_host = sv;
	xr_n = n;
	free(idx); free(hh); free(pc);
}
static uint32_t xr_guest(uint32_t h) {
	uint32_t lo = 0, hi = xr_n;
	while (hi - lo > 1) {
		uint32_t m = (lo + hi) / 2;
		if (xr_host[m] <= h) lo = m; else hi = m;
	}
	return xr_n && xr_host[lo] <= h ? xr_pc[lo] : 0;
}

static void xip_top_report(void) {
	if (!xip_top_on) return;
	printf("xip misses, frames %lu-%lu: blob %u, hash %u\n", xip_top_from, xip_top_to, xt_blob, xt_hash);
	/* code: by guest entry point (summed over its 64-byte blocks) */
	xr_build();
	enum { NE = 1 << 16 };
	static uint32_t epc[NE], en[NE];
	uint32_t ne = 0;
	uint64_t code_total = 0;
	for (uint32_t b = 0; xt_code && b < XT_CODE_N; ++b) {
		if (!xt_code[b]) continue;
		code_total += xt_code[b];
		uint32_t pc = xr_guest(GBA_PP_BASE + (b << 6));
		uint32_t i;
		for (i = 0; i < ne && epc[i] != pc; ++i) {}
		if (i == ne && ne < NE) { epc[ne] = pc; en[ne] = 0; ++ne; }
		if (i < NE) en[i] += xt_code[b];
	}
	static uint32_t idx[NE];
	for (uint32_t i = 0; i < ne; ++i) idx[i] = i;
	xt_sort_v = en;
	qsort(idx, ne, 4, xt_cmp);
	printf("  code %llu in %u entry points; top:\n", (unsigned long long) code_total, ne);
	for (uint32_t i = 0; i < ne && i < 60; ++i) printf("  code %08x %u\n", epc[idx[i]], en[idx[i]]);
	static uint32_t ridx[16 * 256];
	for (uint32_t i = 0; i < 16 * 256; ++i) ridx[i] = i;
	xt_sort_v = xt_rom;
	qsort(ridx, 16 * 256, 4, xt_cmp);
	for (uint32_t i = 0; i < 30 && xt_rom[ridx[i]]; ++i)
		printf("  rom %08x %c %u\n", 0x08000000u + (ridx[i] << 12), (xip_rom_dev[ridx[i] >> 8] >> 24) == 0x11 ? 'P' : 'F', xt_rom[ridx[i]]);
	for (int i = 0; i < GBA_EWRAM_PAGES; ++i) if (xt_ew[i]) printf("  ew page %2d (%08x) %u\n", i, 0x02000000u + (uint32_t) i * GBA_EWRAM_PAGE, xt_ew[i]);
}

/* gba_rt_init has run: the device addresses, and the hooks */
static void xip_setup(gba_t *g, const gba_pp_hdr_t *pp, const gba_rom_map_t *map, const uint32_t rom_view[16],
                      const uint32_t ew_host[GBA_EWRAM_PAGES]) {
	const char *spec = getenv("GBA_HOST_XIP");
	if (!spec) return;
	char lay[17] = "PPPPPXCCCC.PCCX.";
	int n_sram = 3;
	if (strlen(spec) >= 16) { memcpy(lay, spec, 16); if (spec[16] == ':') n_sram = atoi(spec + 17); }
	static const uint8_t hot[GBA_EWRAM_PAGES] = {
		33, 55, 32,  2,  3, 59, 36,  0, 58,  1, 15, 56, 57, 38, 16, 60,
		37,  4, 34,  7, 50,  5,  6, 28,  8,  9, 14, 10, 39, 40, 48, 47,
		46, 45, 44, 43, 42, 41, 49, 51, 12, 11, 17, 22, 18, 13, 54, 53,
		52, 20, 19, 21, 29, 35, 63, 62, 61, 31, 30, 27, 26, 25, 24, 23,
	};   /* gba_core.h gba_ewram_hot */
	/* PSRAM: the 1.75 MB explicit heap first, then the main pool (the
	 * allocators' own placement isn't modelled: only the low 13 bits matter
	 * to the cache's sets) */
	uint32_t psram = 0x11000040u, flash = (pp->base + pp->total_size + 0xFFFFu) & ~0xFFFFu;
	for (int k = 0; k < GBA_EWRAM_PAGES; ++k) {
		const int i = hot[k];
		xip_ew_host[i] = ew_host[i];
		if (k < n_sram) xip_ew_dev[i] = 0;
		else { xip_ew_dev[i] = psram; psram += GBA_EWRAM_PAGE + 16u; }
	}
	for (int c = 0; c < 16; ++c) {
		xip_rom_host[c] = rom_view[c];
		xip_rom_len[c] = map->len[c];
		if (!map->len[c]) continue;
		if (lay[c] == 'P' || lay[c] == 'X') { xip_rom_dev[c] = psram; psram += (map->len[c] + 0x47u) & ~7u; }
		else { xip_rom_dev[c] = flash; flash += (map->len[c] + 0xFFFFu) & ~0xFFFFu; }
	}
	xip_g = g;
	xip_on = 1;
	xip_stamp = calloc(pp->total_size >> 3, 4);
	const char *pin = getenv("GBA_HOST_XIP_PIN");
	if (pin && sscanf(pin, "%u,%u", &xip_pin_n, &xip_pin_frame) == 2) {
		xip_pin_blob_only = strstr(pin, "blob") != NULL;
		xip_line_miss = calloc(pp->total_size >> 3, 4);
	}
	const char *top = getenv("GBA_HOST_XIP_TOP");
	if (top && sscanf(top, "%lu,%lu", &xip_top_from, &xip_top_to) == 2) {
		xip_top_on = 1;
		xt_code = calloc(XT_CODE_N, 4);
	}
	uc_hook hh;
	uc_hook_add(uc, &hh, UC_HOOK_CODE, (void *) xip_code_hook, NULL, pp->base, pp->base + pp->total_size - 1u);
	uc_hook_add(uc, &hh, UC_HOOK_MEM_READ | UC_HOOK_MEM_WRITE, (void *) xip_mem_hook, NULL, pp->base,
	            pp->base + pp->total_size - 1u);
	uc_hook_add(uc, &hh, UC_HOOK_MEM_READ | UC_HOOK_MEM_WRITE, (void *) xip_mem_hook, NULL, ROMV_ADDR, 0x681FFFFFu);
	uc_hook_add(uc, &hh, UC_HOOK_MEM_READ | UC_HOOK_MEM_WRITE, (void *) xip_mem_hook, NULL, EW_ADDR,
	            EW_ADDR + GBA_EWRAM_SIZE - 1u);
	fprintf(stderr, "xip model: chunks %s, EWRAM %d pages in SRAM\n", lay, n_sram);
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
	xip_setup(g, pp, &map, a.rom_chunk, a.ewram);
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
	c->xip = xip_on;
	c->xacc = xip_acc;
	memcpy(c->xmiss, xip_miss, sizeof c->xmiss);
	c->xwmiss = xip_wmiss;
	c->xwb = xip_wb;
	c->xfoot = xip_foot;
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
		xip_top_report();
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

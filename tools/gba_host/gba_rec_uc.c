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

#include <unicorn/unicorn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define HOST_CODE 0x10000000u
#define HELPERS   0x0FFF0000u
#define CTX_ADDR  0x0FFE0000u
#define HSTACK    0x0FF00000u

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
	printf("C %08x %llu\n", pc_t, (unsigned long long) (g->cycles + (uint64_t) (g->slice_len - g->run_budget)));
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
	uint32_t k = (off % REC_HELPER_STRIDE) / 4;
	if (k) wr(UC_ARM_REG_R9, rd(UC_ARM_REG_R9) - k);  /* cycles folded into this entry */
	uint32_t a = rd(UC_ARM_REG_R12);
	int io = (a >> 24) == 4;
	uint32_t site = rd(UC_ARM_REG_LR) & ~1u;  /* inline data after the BL, for those that have it */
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
		G->cpu.cpsr = (G->cpu.cpsr & 0x0FFFFFFFu) | read_flags();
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
	}
}

/* pc_t: guest pc with bit 0 = Thumb */
static int native_ready(gba_t *g, uint32_t pc_t) {
	if (g->native_skip_pc && (pc_t & ~1u) == g->native_skip_pc) {
		g->native_skip_pc = 0;
		return 0;
	}
	int ok = (pc_t & ~1u) != rec.idle_pc && gba_rec_lookup(&rec, pc_t) != 0;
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
	if (tracing(g) && (pc_t & ~1u) != rec.idle_pc && gba_rec_lookup(&rec, pc_t)) trace_ckpt(g, pc_t);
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

int gba_rec_uc_setup(gba_t *g, const uint8_t *rom, uint32_t rom_size, const char *recipe_path, int native) {
	FILE *f = fopen(recipe_path, "rb");
	if (!f) {
		fprintf(stderr, "cannot open recipe %s\n", recipe_path);
		return -1;
	}
	fseek(f, 0, SEEK_END);
	long n = ftell(f);
	fseek(f, 0, SEEK_SET);
	uint8_t *blob = malloc((size_t) n);
	if (fread(blob, 1, (size_t) n, f) != (size_t) n) {
		fclose(f);
		return -1;
	}
	fclose(f);
	if (gba_recipe_parse(&recipe, blob, (uint32_t) n)) {
		fprintf(stderr, "bad recipe %s\n", recipe_path);
		return -1;
	}
	free(blob);
	memset(&rec, 0, sizeof(rec));
	rec.rom = rom;
	rec.rom_size = rom_size;
	rec.rc = &recipe;
	rec.host_base = HOST_CODE;
	for (int h = 0; h < REC_H_COUNT; ++h) rec.helper[h] = HELPERS + REC_HELPER_STRIDE * (uint32_t) h;
	rec.idle_pc = g->idle_pc;
	if (gba_rec_translate(&rec)) {
		fprintf(stderr, "translation failed\n");
		return -1;
	}
	fprintf(stderr, "rec: %d segments, %u instructions (%u ARM, %u Thumb copied verbatim), %u blocks, "
	        "%u checkpoints, %u interpreter stubs, %u dispatch stubs, %u KB of Thumb-2\n", rec.nseg, rec.n_insn,
	        rec.n_arm, rec.n_verbatim, rec.n_blocks, rec.n_ckpt, rec.n_interp, rec.n_stub, rec.size / 1024);
	if (getenv("GBA_REC_SIZES")) gba_rec_size_report(&rec, print_line);
	G = g;
	attach_segments(g);
	native_on = native;
	const char *tr = getenv("GBA_REC_TRACE");
	if (tr && sscanf(tr, "%u,%u", &trace_from, &trace_to) == 2) {
		trace_on = 1;
	}
	const char *it = getenv("GBA_INSN_TRACE");
	if (it && sscanf(it, "%llu,%llu", (unsigned long long *) &itrace_from, (unsigned long long *) &itrace_to) == 2) {
		g->insn_hook = insn_trace;
	}
	if (!native) {
		if (trace_on) g->native_ready = trace_only_ready;
		return 0;  /* checkpoint-mode interpreter only: the reference run */
	}
	uc_err e = uc_open(UC_ARCH_ARM, UC_MODE_THUMB | UC_MODE_MCLASS, &uc);
	if (e) {
		fprintf(stderr, "uc_open: %s\n", uc_strerror(e));
		return -1;
	}
	uc_ctl_set_cpu_model(uc, UC_CPU_ARM_CORTEX_M33);
	uint32_t code_len = (rec.size + 0xFFFF) & ~0xFFFFu;
	uc_mem_map(uc, HOST_CODE, code_len, UC_PROT_ALL);
	uc_mem_write(uc, HOST_CODE, rec.code, rec.size);
	uc_mem_map(uc, HELPERS, 0x10000, UC_PROT_ALL);
	uint16_t slot[2] = { 0x4770, 0xBF00 };  /* bx lr; nop */
	for (uint32_t o = 0; o < REC_HELPER_STRIDE * REC_H_COUNT; o += 4) uc_mem_write(uc, HELPERS + o, slot, 4);
	uc_mem_map(uc, CTX_ADDR, 0x10000, UC_PROT_ALL);
	uc_mem_map(uc, HSTACK, 0x10000, UC_PROT_ALL);
	wr(UC_ARM_REG_SP, HSTACK + 0x8000);
	uc_hook hh;
	uc_hook_add(uc, &hh, UC_HOOK_CODE, (void *) hook, NULL, HELPERS, HELPERS + REC_HELPER_STRIDE * REC_H_COUNT - 1);
	g->native_ready = native_ready;
	g->cpu_run = rec_run;
	return 0;
}

void gba_rec_uc_report(void) {
	if (!native_on) return;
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
	attach_segments(g);
	if (native_on) {
		g->native_ready = native_ready;
		g->cpu_run = rec_run;
	}
}

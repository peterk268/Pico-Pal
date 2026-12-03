/* Host side of the M33 PPU cost model: loads harness.bin at 0x20000000 into
 * Unicorn (Cortex-M33), copies each snapshot in, renders one frame and counts
 * instructions, per function (symbols from `nm -S`). In-house code (GPLv3).
 * usage: runner harness.bin syms.txt SETUP FRAME FB SNAP... */
#include <unicorn/unicorn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RAM    0x20000000u
#define RAMSZ  0x00400000u      /* code + bss + stack */
#define SNAP   0x30000000u
#define SNAPSZ 0x00080000u
#define STOP   0x203FFF00u      /* return address that ends a call (never code) */
#define FB_PX  (240 * 160)

typedef struct { uint32_t lo, hi; char name[64]; uint64_t n; } sym_t;
static sym_t syms[512];
static int nsyms;
static uint64_t count;
/* PPU_M33_HOT=function: also count each instruction of that function, and
 * print the busiest ones (addresses to look up in the disassembly) */
static uint32_t hot_lo, hot_hi;
static uint64_t *hot_n;

static void on_code(uc_engine *uc, uint64_t addr, uint32_t size, void *u) {
	(void) uc; (void) size; (void) u;
	++count;
	if (hot_n && addr >= hot_lo && addr < hot_hi) ++hot_n[(addr - hot_lo) / 2];
	for (int i = 0; i < nsyms; ++i) {
		if (addr >= syms[i].lo && addr < syms[i].hi) { ++syms[i].n; return; }
	}
}

static void hot_report(void) {
	if (!hot_n) return;
	const uint32_t n = (hot_hi - hot_lo) / 2;
	printf("    busiest instructions of %s (address: count):\n", getenv("PPU_M33_HOT"));
	for (int k = 0; k < 40; ++k) {
		uint32_t best = 0;
		for (uint32_t i = 1; i < n; ++i) if (hot_n[i] > hot_n[best]) best = i;
		if (!hot_n[best]) break;
		printf("      %08x: %llu\n", hot_lo + 2 * best, (unsigned long long) hot_n[best]);
		hot_n[best] = 0;
	}
	memset(hot_n, 0, n * sizeof(uint64_t));
}

static uint8_t *readf(const char *p, size_t *n) {
	FILE *f = fopen(p, "rb");
	if (!f) return NULL;
	fseek(f, 0, SEEK_END);
	*n = (size_t) ftell(f);
	fseek(f, 0, SEEK_SET);
	uint8_t *b = malloc(*n);
	if (fread(b, 1, *n, f) != *n) { fclose(f); free(b); return NULL; }
	fclose(f);
	return b;
}

static int call(uc_engine *uc, uint32_t fn, uint32_t arg) {
	uint32_t sp = RAM + RAMSZ - 0x1000, lr = STOP | 1, r0 = arg;
	uc_reg_write(uc, UC_ARM_REG_SP, &sp);
	uc_reg_write(uc, UC_ARM_REG_LR, &lr);
	uc_reg_write(uc, UC_ARM_REG_R0, &r0);
	uc_err e = uc_emu_start(uc, fn | 1, STOP, 0, 0);
	if (e) { fprintf(stderr, "emu error %s in call %08x\n", uc_strerror(e), fn); return 1; }
	return 0;
}

int main(int argc, char **argv) {
	if (argc < 7) { fprintf(stderr, "usage: %s harness.bin syms.txt SETUP FRAME FB SNAP...\n", argv[0]); return 2; }
	size_t n;
	uint8_t *bin = readf(argv[1], &n);
	if (!bin) return 1;
	FILE *sf = fopen(argv[2], "r");
	char line[256];
	while (sf && fgets(line, sizeof line, sf) && nsyms < 512) {
		unsigned lo, sz;
		char t, name[64];
		if (sscanf(line, "%x %x %c %63s", &lo, &sz, &t, name) == 4 && (t == 't' || t == 'T') && sz) {
			syms[nsyms].lo = lo & ~1u;
			syms[nsyms].hi = (lo & ~1u) + sz;
			snprintf(syms[nsyms].name, 64, "%s", name);
			++nsyms;
		}
	}
	if (sf) fclose(sf);
	const char *hot = getenv("PPU_M33_HOT");
	for (int i = 0; hot && i < nsyms; ++i) {
		if (!strcmp(syms[i].name, hot)) {
			hot_lo = syms[i].lo;
			hot_hi = syms[i].hi;
			hot_n = calloc((hot_hi - hot_lo) / 2 + 1, sizeof(uint64_t));
		}
	}
	uint32_t setup = (uint32_t) strtoul(argv[3], 0, 16), frame = (uint32_t) strtoul(argv[4], 0, 16);
	uint32_t fbfn = (uint32_t) strtoul(argv[5], 0, 16);
	/* optional (run_cap.sh): HARNESS_YIELDS / HARNESS_ROWS = harness_yields / harness_rows' addresses */
	const uint32_t yields_fn = getenv("HARNESS_YIELDS") ? (uint32_t) strtoul(getenv("HARNESS_YIELDS"), 0, 16) : 0;
	const uint32_t rows_fn = getenv("HARNESS_ROWS") ? (uint32_t) strtoul(getenv("HARNESS_ROWS"), 0, 16) : 0;
	uc_engine *uc;
	if (uc_open(UC_ARCH_ARM, UC_MODE_THUMB | UC_MODE_MCLASS, &uc)) return 1;
	uc_ctl_set_cpu_model(uc, UC_CPU_ARM_CORTEX_M33);
	uc_mem_map(uc, RAM, RAMSZ, UC_PROT_ALL);
	uc_mem_map(uc, SNAP, SNAPSZ, UC_PROT_READ | UC_PROT_WRITE);
	uc_mem_write(uc, RAM, bin, n);
	uint64_t total = 0;
	int frames = 0;
	for (int i = 6; i < argc; ++i) {
		size_t sn;
		uint8_t *snap = readf(argv[i], &sn);
		if (!snap || sn > SNAPSZ) { fprintf(stderr, "bad snapshot %s\n", argv[i]); return 1; }
		uc_mem_write(uc, SNAP, snap, sn);
		free(snap);
		if (call(uc, setup, SNAP)) return 1;
		for (int s = 0; s < nsyms; ++s) syms[s].n = 0;
		count = 0;
		uc_hook h;
		uc_hook_add(uc, &h, UC_HOOK_CODE, on_code, NULL, RAM, RAM + RAMSZ - 1);
		int bad = call(uc, frame, 0);
		uc_hook_del(uc, h);
		if (bad) return 1;
		if (getenv("PPU_M33_FB")) {   /* the picture, raw, next to the snapshot */
			/* PPU_M33_FB_BYTES: its size when it isn't a GBA frame (RGB555,
			 * FB_PX pixels), e.g. tools/gba_host/scale's 320x213 RGB565 */
			uint32_t fbp;
			const char *nb = getenv("PPU_M33_FB_BYTES");
			size_t bytes = nb ? strtoul(nb, NULL, 0) : FB_PX * 2;
			uint8_t *px = malloc(bytes);
			if (!px) return 1;
			call(uc, fbfn, 0);
			uc_reg_read(uc, UC_ARM_REG_R0, &fbp);
			uc_mem_read(uc, fbp, px, bytes);
			char out[1024];
			snprintf(out, sizeof out, "%s.m33.raw", argv[i]);
			FILE *o = fopen(out, "wb");
			if (o) { fwrite(px, 1, bytes, o); fclose(o); }
			free(px);
		}
		printf("%s: %.3f M instructions (%.1f ms at 340 MHz if 1 IPC)\n", argv[i], count / 1e6, count / 340e3);
		for (int s = 0; s < nsyms; ++s) {
			if (syms[s].n * 100 >= count)
				printf("    %-28s %6.2f M  %4.1f%%\n", syms[s].name, syms[s].n / 1e6, 100.0 * syms[s].n / count);
		}
		hot_report();
		if (yields_fn) {   /* harness_cap.c: the PPU's yields this frame (device: a scanline try each) */
			uint32_t yv, rv = 160;
			call(uc, yields_fn, 0);
			uc_reg_read(uc, UC_ARM_REG_R0, &yv);
			if (rows_fn) {
				call(uc, rows_fn, 0);
				uc_reg_read(uc, UC_ARM_REG_R0, &rv);
			}
			printf("    %u rows, %u yields to the scanout (%.1f a row)\n", rv, yv, yv / (double) (rv ? rv : 1));
		}
		total += count;
		++frames;
	}
	if (frames > 1) printf("average: %.2f M instructions/frame\n", total / 1e6 / frames);
	uc_close(uc);
	return 0;
}

/*
 * z80_test.c -- the GG/SMS core's Z80 (ext/z80) on its own, against the
 * standard CPU test suites. RP2350-GBC, GPLv3. Part of the GG test gate
 * (tools/gg_host/run_tests.sh); built by tools/gg_host/build.sh z80_test.
 *
 *   z80_test --cpm <prog.com|prog.cim>
 *       CP/M program at $0100 with a BDOS stub (functions 2 and 9) on a flat
 *       64 KB: prelim.com, zexdoc.cim, zexall.cim (Frank Cringle's exercisers).
 *       Prints the program's output; exit 0 only if it ran to the end with no
 *       "ERROR" in it.
 *   z80_test --fuse <tests.in> <tests.expected> [-v]
 *       Fuse's per-instruction suite: registers, I, R, IFF1/2, IM, HALT,
 *       T-states and every memory byte each instruction changes. Ports read
 *       back the high byte of the port address, as Fuse's harness does.
 *       Prints one line per unexpected difference and a summary; -k file
 *       lists known differences (one test name per line) that do not fail
 *       the run; -v prints those too. Exit 0 only if nothing unexpected.
 *
 * No VDP, no interrupts: the CPU and its cycle table only. The SMS-level
 * versions of the exercisers (zexdoc.sms / zexall.sms) run through gg_host.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../ext/z80/z80.h"

static uint8_t mem[0x10000];
uint8_t *cpu_readmap[8];
static z80 cpu;
static uint16_t instr_pc;   /* PC at the start of the instruction (port high byte) */

void cpu_writemem16(int address, int data) { mem[address & 0xFFFF] = (uint8_t)data; }

/* Fuse convention: IN returns the high byte of the 16-bit port address. The
 * core passes only the low byte, so take the high byte from where the CPU puts
 * it: A for IN A,(n) ($DB), B for the ED forms. */
int cpu_readport(int port)
{
	(void)port;
	return mem[instr_pc] == 0xDB ? cpu.a : cpu.b;
}
void cpu_writeport(int port, int data) { (void)port; (void)data; }

static void map_flat(void)
{
	for (int i = 0; i < 8; i++) cpu_readmap[i] = &mem[i << 13];
}

static void step(void)
{
	instr_pc = cpu.pc;
	z80_step(&cpu);
}

/* ---- CP/M --------------------------------------------------------------- */
static int run_cpm(const char *path)
{
	FILE *f = fopen(path, "rb");
	if (!f) { perror(path); return 1; }
	const size_t n = fread(mem + 0x100, 1, sizeof(mem) - 0x100, f);
	fclose(f);
	if (!n) { fprintf(stderr, "%s: empty\n", path); return 1; }
	map_flat();
	z80_init(&cpu);
	cpu.pc = 0x100;
	cpu.sp = 0xF000;
	mem[0x0000] = 0x76;                    /* warm boot: HALT = the end */
	mem[0x0005] = 0xC9;                    /* BDOS: RET (trapped below) */
	mem[0x0006] = 0x00; mem[0x0007] = 0xF0;  /* top of the TPA, the programs' SP */

	char out[1 << 16];
	size_t o = 0;
	unsigned long long instrs = 0;
	for (;;) {
		if (cpu.pc == 0x0000) break;
		if (cpu.pc == 0x0005) {
			if (cpu.c == 2) {
				putchar(cpu.e); if (o < sizeof(out) - 1) out[o++] = (char)cpu.e;
			} else if (cpu.c == 9) {
				for (uint16_t a = (uint16_t)((cpu.d << 8) | cpu.e); mem[a] != '$'; a++) {
					putchar(mem[a]); if (o < sizeof(out) - 1) out[o++] = (char)mem[a];
				}
			}
			fflush(stdout);
		}
		step();
		instrs++;
		if (cpu.halted) break;
	}
	out[o] = 0;
	const int err = strstr(out, "ERROR") != NULL || strstr(out, "rror") != NULL;
	printf("\n%s: %llu instructions, %lu T-states -> %s\n", path, instrs, cpu.cyc,
	       err ? "FAIL" : "PASS");
	return err ? 2 : 0;
}

/* ---- Fuse --------------------------------------------------------------- */
typedef struct {
	char name[32];
	unsigned af, bc, de, hl, af_, bc_, de_, hl_, ix, iy, sp, pc;
	unsigned i, r, iff1, iff2, im, halted, tstates;
} fuse_regs_t;

static uint8_t get_f(const z80 *z)
{
	return (uint8_t)(z->sf << 7 | z->zf << 6 | z->yf << 5 | z->hf << 4 |
	                 z->xf << 3 | z->pf << 2 | z->nf << 1 | z->cf);
}
static void set_f(z80 *z, uint8_t f)
{
	z->sf = f >> 7 & 1; z->zf = f >> 6 & 1; z->yf = f >> 5 & 1; z->hf = f >> 4 & 1;
	z->xf = f >> 3 & 1; z->pf = f >> 2 & 1; z->nf = f >> 1 & 1; z->cf = f & 1;
}

/* Next non-blank line; NULL at EOF. */
static char *next_line(FILE *f, char *buf, int n)
{
	while (fgets(buf, n, f)) {
		const char *p = buf;
		while (*p == ' ' || *p == '\t') p++;
		if (*p && *p != '\n' && *p != '\r') return buf;
	}
	return NULL;
}

static int read_regs(FILE *f, char *line, int n, fuse_regs_t *r, int *nonblank_name)
{
	(void)nonblank_name;
	if (!next_line(f, line, n)) return 0;
	if (sscanf(line, "%x %x %x %x %x %x %x %x %x %x %x %x", &r->af, &r->bc, &r->de, &r->hl,
	           &r->af_, &r->bc_, &r->de_, &r->hl_, &r->ix, &r->iy, &r->sp, &r->pc) != 12) return 0;
	if (!next_line(f, line, n)) return 0;
	return sscanf(line, "%x %x %u %u %u %u %u", &r->i, &r->r, &r->iff1, &r->iff2, &r->im,
	              &r->halted, &r->tstates) == 7;
}

/* Known differences: one test name per line (first word), '#' comments. */
static int is_listed(const char *list, const char *name)
{
	const size_t n = strlen(name);
	for (const char *p = list; (p = strstr(p, name)) != NULL; p += n)
		if ((p == list || p[-1] == '\n') && (p[n] == ' ' || p[n] == '\t' || p[n] == '\n' || p[n] == 0))
			return 1;
	return 0;
}

static int run_fuse(const char *in_path, const char *exp_path, int verbose, const char *known_path)
{
	static char known_buf[16384];
	const char *known = NULL;
	int nknown = 0;
	if (known_path) {
		FILE *k = fopen(known_path, "r");
		if (!k) { perror(known_path); return 1; }
		known_buf[fread(known_buf, 1, sizeof known_buf - 1, k)] = 0;
		fclose(k);
		known = known_buf;
	}
	FILE *fi = fopen(in_path, "r"), *fe = fopen(exp_path, "r");
	if (!fi || !fe) { perror(fi ? exp_path : in_path); return 1; }
	map_flat();
	char line[512];
	int total = 0, bad = 0, bad_xy = 0;
	while (next_line(fi, line, sizeof line)) {
		fuse_regs_t in = {0}, ex = {0};
		sscanf(line, "%31s", in.name);
		if (!read_regs(fi, line, sizeof line, &in, NULL)) break;
		memset(mem, 0, sizeof mem);
		/* Memory blocks: "addr b b b ... -1", the list ends with "-1". */
		for (;;) {
			if (!next_line(fi, line, sizeof line)) break;
			char *p = line;
			long a = strtol(p, &p, 16);
			if (a < 0) break;
			for (;;) {
				long v = strtol(p, &p, 16);
				if (v < 0) break;
				mem[a++ & 0xFFFF] = (uint8_t)v;
			}
		}
		static uint8_t before[0x10000];
		memcpy(before, mem, sizeof mem);

		z80_init(&cpu);
		cpu.a = in.af >> 8; set_f(&cpu, in.af & 0xFF);
		cpu.b = in.bc >> 8; cpu.c = in.bc & 0xFF;
		cpu.d = in.de >> 8; cpu.e = in.de & 0xFF;
		cpu.h = in.hl >> 8; cpu.l = in.hl & 0xFF;
		cpu.a_ = in.af_ >> 8; cpu.f_ = in.af_ & 0xFF;
		cpu.b_ = in.bc_ >> 8; cpu.c_ = in.bc_ & 0xFF;
		cpu.d_ = in.de_ >> 8; cpu.e_ = in.de_ & 0xFF;
		cpu.h_ = in.hl_ >> 8; cpu.l_ = in.hl_ & 0xFF;
		cpu.ix = in.ix; cpu.iy = in.iy; cpu.sp = in.sp; cpu.pc = in.pc;
		cpu.i = in.i; cpu.r = in.r; cpu.iff1 = in.iff1; cpu.iff2 = in.iff2;
		cpu.interrupt_mode = in.im; cpu.halted = in.halted;
		while (cpu.cyc < in.tstates) step();

		/* Expected: name, event lines (indented), registers, memory changes. */
		if (!next_line(fe, line, sizeof line)) break;
		sscanf(line, "%31s", ex.name);
		do {
			if (!next_line(fe, line, sizeof line)) break;
		} while (line[0] == ' ' || line[0] == '\t');
		/* `line` now holds the register line. */
		if (sscanf(line, "%x %x %x %x %x %x %x %x %x %x %x %x", &ex.af, &ex.bc, &ex.de, &ex.hl,
		           &ex.af_, &ex.bc_, &ex.de_, &ex.hl_, &ex.ix, &ex.iy, &ex.sp, &ex.pc) != 12) {
			fprintf(stderr, "parse error at expected %s\n", ex.name);
			return 1;
		}
		next_line(fe, line, sizeof line);
		sscanf(line, "%x %x %u %u %u %u %u", &ex.i, &ex.r, &ex.iff1, &ex.iff2, &ex.im,
		       &ex.halted, &ex.tstates);
		/* Memory changes until a blank line. */
		static uint8_t want[0x10000];
		memcpy(want, before, sizeof want);
		long fpos;
		for (;;) {
			fpos = ftell(fe);
			if (!fgets(line, sizeof line, fe)) break;
			if (line[0] == '\n' || line[0] == '\r') break;
			char *p = line;
			long a = strtol(p, &p, 16);
			if (a < 0) continue;
			for (;;) {
				long v = strtol(p, &p, 16);
				if (v < 0) break;
				want[a++ & 0xFFFF] = (uint8_t)v;
			}
		}
		(void)fpos;
		if (strcmp(in.name, ex.name) != 0) {
			fprintf(stderr, "test files out of step: %s vs %s\n", in.name, ex.name);
			return 1;
		}

		const unsigned af = (unsigned)cpu.a << 8 | get_f(&cpu);
		const unsigned got[12] = { af, (unsigned)cpu.b << 8 | cpu.c, (unsigned)cpu.d << 8 | cpu.e,
			(unsigned)cpu.h << 8 | cpu.l, (unsigned)cpu.a_ << 8 | cpu.f_,
			(unsigned)cpu.b_ << 8 | cpu.c_, (unsigned)cpu.d_ << 8 | cpu.e_,
			(unsigned)cpu.h_ << 8 | cpu.l_, cpu.ix, cpu.iy, cpu.sp, cpu.pc };
		const unsigned exp[12] = { ex.af, ex.bc, ex.de, ex.hl, ex.af_, ex.bc_, ex.de_, ex.hl_,
			ex.ix, ex.iy, ex.sp, ex.pc };
		static const char *names[12] = { "AF", "BC", "DE", "HL", "AF'", "BC'", "DE'", "HL'",
			"IX", "IY", "SP", "PC" };
		char diff[1024];
		int d = 0, only_xy = 1;
		for (int k = 0; k < 12; k++)
			if (got[k] != exp[k]) {
				d += snprintf(diff + d, sizeof diff - d, " %s %04x/%04x", names[k], got[k], exp[k]);
				if (k != 0 || ((got[k] ^ exp[k]) & ~0x28u)) only_xy = 0;
			}
		if (cpu.i != ex.i) { d += snprintf(diff + d, sizeof diff - d, " I %02x/%02x", cpu.i, ex.i); only_xy = 0; }
		if (cpu.r != ex.r) { d += snprintf(diff + d, sizeof diff - d, " R %02x/%02x", cpu.r, ex.r); only_xy = 0; }
		if (cpu.iff1 != ex.iff1 || cpu.iff2 != ex.iff2) { d += snprintf(diff + d, sizeof diff - d, " IFF %u%u/%u%u", cpu.iff1, cpu.iff2, ex.iff1, ex.iff2); only_xy = 0; }
		if (cpu.interrupt_mode != ex.im) { d += snprintf(diff + d, sizeof diff - d, " IM %u/%u", cpu.interrupt_mode, ex.im); only_xy = 0; }
		if (cpu.halted != ex.halted) { d += snprintf(diff + d, sizeof diff - d, " HALT %u/%u", cpu.halted, ex.halted); only_xy = 0; }
		if (cpu.cyc != ex.tstates) { d += snprintf(diff + d, sizeof diff - d, " T %lu/%u", cpu.cyc, ex.tstates); only_xy = 0; }
		for (int a = 0; a < 0x10000; a++)
			if (mem[a] != want[a]) {
				if (d < (int)sizeof diff - 40) d += snprintf(diff + d, sizeof diff - d, " [%04x] %02x/%02x", a, mem[a], want[a]);
				only_xy = 0;
			}
		total++;
		const int is_known = known && strstr(known, in.name) &&
		                     is_listed(known, in.name);
		if (d && is_known) {
			nknown++;
			if (verbose) printf("  %-10s(known)%s\n", in.name, diff);
		} else if (d) {
			if (only_xy) bad_xy++;
			bad++;
			printf("  %-10s%s%s\n", in.name, only_xy ? " (F bits 3/5 only)" : "", diff);
		} else if (is_known) {
			printf("  NOW MATCHES: %s (take it off the known list)\n", in.name);
		}
	}
	fclose(fi);
	fclose(fe);
	printf("fuse: %d/%d match; %d known differences; %d unexpected (%d of them only in the undocumented F bits 3/5)\n",
	       total - bad - nknown, total, nknown, bad, bad_xy);
	return bad ? 2 : 0;
}

int main(int argc, char **argv)
{
	if (argc >= 3 && strcmp(argv[1], "--cpm") == 0) return run_cpm(argv[2]);
	if (argc >= 4 && strcmp(argv[1], "--fuse") == 0) {
		int verbose = 0;
		const char *known = NULL;
		for (int i = 4; i < argc; i++) {
			if (strcmp(argv[i], "-v") == 0) verbose = 1;
			else if (strcmp(argv[i], "-k") == 0 && i + 1 < argc) known = argv[++i];
		}
		return run_fuse(argv[2], argv[3], verbose, known);
	}
	fprintf(stderr, "usage: %s --cpm prog.com | --fuse tests.in tests.expected [-v] [-k known.txt]\n", argv[0]);
	return 1;
}

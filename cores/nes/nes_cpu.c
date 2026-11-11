/*
 * nes_cpu.c -- the NES's 6502 (2A03, no decimal mode). RP2350-GBC, GPLv3.
 *
 * Instruction semantics and cycle counts follow agnes (MIT, Copyright (c) 2022
 * Krzysztof Gabis, ext/agnes) and the NESdev wiki (unofficial opcodes); the
 * structure is ours, rewritten for speed: one switch instead of a
 * function-pointer table, registers in locals, ROM / RAM / zero page read
 * directly (nes_map page tables), I/O out of line.
 *
 * Time is kept in PPU dots (CPU cycles x 3) so the frame loop can stop the CPU
 * at any dot of a line. An instruction's cycles are added when it ends, but
 * every I/O access is made at ITS cycle: the access helpers take the cycle
 * within the instruction (0 = the opcode fetch) and set nes.cyc3 to that time,
 * so the PPU, APU and mapper see when the read or write really happens.
 *
 * Bus behaviour games and test ROMs can see, on I/O addresses only (RAM and ROM
 * do not care): read-modify-write instructions write the old value, then the
 * new one (MMC1 ignores the second -- how games reset it with INC $FFFF);
 * indexed reads that cross a page, indexed stores and indexed RMW make a dummy
 * read of the un-carried address first. Interrupts: CLI / SEI / PLP change I
 * after the poll, so one more instruction runs after CLI before a pending IRQ
 * is taken, and an IRQ pending at SEI is still taken. All unofficial opcodes
 * are implemented (the unstable SHA / SHX / SHY / TAS / XAA / LXA with their
 * common console behaviour); the 12 KIL opcodes jam the CPU as on hardware
 * (counted in nes_cpu_bad_ops). Verified by tools/nes_host/run_tests.sh
 * (nestest's log to the cycle, blargg's instr / timing / interrupt tests).
 *
 * Code-slice budget (SRAM): only the ROM/RAM fast paths are inlined into the
 * opcode cases; I/O, non-ROM instruction fetches and interrupt entry are out
 * of line, and the unofficial opcodes run from flash (cpu_unofficial).
 */
#include "nes_internal.h"

uint32_t nes_cpu_bad_ops;   /* KIL opcodes executed (debug) */

/* One instruction after CLI (or PLP clearing I) runs before a pending IRQ.
   Survives a return from nes_cpu_run mid-way (not saved: one instruction). */
static uint8_t irq_skip NES_BSS(nes_cpu_irq_skip);

void nes_cpu_reset(void)
{
	nes.sp = 0xFD;
	nes.fi = 1;
	nes.fc = nes.fd = nes.fv = 0;
	nes.zv = 1; nes.nv = 0;
	nes.nmi_pending = 0;
	nes.irq = 0;
	irq_skip = 0;
	nes.pc = (uint16_t)(nes_read(0xFFFC) | (nes_read(0xFFFD) << 8));
}

/* I/O accesses, out of line (inlined into 256 opcode cases they made the
   loop 40 KB): t is the access's own dot. Reads never move the clock; a
   write can ($4014 OAM DMA stalls the CPU) -- the new time comes back. */
static uint8_t __attribute__((noinline)) NES_HOT(io_rd)(uint16_t a, int32_t t)
{
	nes.cyc3 = t;
	return nes_read_io(a);
}

static int32_t __attribute__((noinline)) NES_HOT(io_wr)(uint16_t a, uint8_t v, int32_t t)
{
	nes.cyc3 = t;
	nes_write_io(a, v);
	return nes.cyc3 - t;
}

/* Read-modify-write on I/O: the old value written back, then the new one a
   cycle later (MMC1 ignores the second). */
static int32_t __attribute__((noinline)) NES_HOT(io_rmw)(uint16_t a, uint8_t old, uint8_t v, int32_t t)
{
	nes.cyc3 = t;
	nes_write_io(a, old);
	nes.cyc3 += 3;
	nes_write_io(a, v);
	return nes.cyc3 - t - 3;
}

/* o3: the access's cycle within the instruction, x3 (dots). */
static inline __attribute__((always_inline)) uint8_t cpu_rd(uint16_t a, int32_t *cyc, int32_t o3)
{
	if (a >= 0x8000) return nes_map.prg[(a >> 13) & 3][a & 0x1FFF];
	if (a < 0x2000) return nes.ram[a & 0x7FF];
	return io_rd(a, *cyc + o3);   /* I/O and $6000-$7FFF */
}

static inline __attribute__((always_inline)) void cpu_wr(uint16_t a, uint8_t v, int32_t *cyc, int32_t o3)
{
	if (a < 0x2000) { nes.ram[a & 0x7FF] = v; return; }
	*cyc += io_wr(a, v, *cyc + o3);   /* OAM DMA stalls the CPU */
}

static inline __attribute__((always_inline)) void cpu_wr_rmw(uint16_t a, uint8_t old, uint8_t v, int32_t *cyc, int32_t o3)
{
	if (a < 0x2000) { nes.ram[a & 0x7FF] = v; return; }
	*cyc += io_rmw(a, old, v, *cyc + o3);
}

/* Instruction bytes: from ROM almost always; RAM / WRAM / I/O out of line. */
static uint8_t __attribute__((noinline)) NES_HOT(fetch_slow)(uint16_t a, int32_t t)
{
	if (a < 0x2000) return nes.ram[a & 0x7FF];
	return io_rd(a, t);
}

static inline __attribute__((always_inline)) uint8_t cpu_fetch(uint16_t a, int32_t cyc, int32_t o3)
{
	if (a >= 0x8000) return nes_map.prg[(a >> 13) & 3][a & 0x1FFF];
	return fetch_slow(a, cyc + o3);
}

/* I/O registers a dummy access can disturb: PPU $2000-$3FFF, APU/pads $4000-$401F. */
#define IS_IO(a) ((uint16_t)((a) - 0x2000) < 0x2020)

/* Interrupt entry (NMI / IRQ), 7 cycles, P pushed with B clear; on the
   machine state in `nes` (nes_cpu_run stores its registers first). */
static void __attribute__((noinline)) NES_HOT(cpu_interrupt)(uint16_t vec)
{
	uint8_t sp = nes.sp;
	nes.ram[0x100 | sp--] = (uint8_t)(nes.pc >> 8);
	nes.ram[0x100 | sp--] = (uint8_t)nes.pc;
	nes.ram[0x100 | sp--] = (uint8_t)((nes.nv & 0x80) | (nes.fv << 6) | 0x20 | (nes.fd << 3) |
	                                  (nes.fi << 2) | (nes.zv == 0 ? 2 : 0) | nes.fc);
	nes.sp = sp;
	nes.fi = 1;
	nes.pc = (uint16_t)(nes_read(vec) | (nes_read((uint16_t)(vec + 1)) << 8));
	nes.cyc3 += 3 * 7;
}

static void cpu_unofficial(uint8_t op, int32_t until);

void NES_HOT(nes_cpu_run)(int32_t until)
{
	uint8_t *const ram = nes.ram;
	uint16_t pc = nes.pc;
	uint8_t a = nes.a, x = nes.x, y = nes.y, sp = nes.sp;
	uint8_t fc = nes.fc, fi = nes.fi, fd = nes.fd, fv = nes.fv, zv = nes.zv, nv = nes.nv;
	int32_t cyc = nes.cyc3;
	uint16_t addr, base;
	uint8_t v;

#define C(n)          (cyc += 3 * (n))
#define RD(ad, o)     cpu_rd((ad), &cyc, 3 * (o))
#define WR(ad, d, o)  cpu_wr((ad), (d), &cyc, 3 * (o))
#define DUMMY(ad, o)  do { const uint16_t _d = (ad); if (IS_IO(_d)) (void)io_rd(_d, cyc + 3 * (o)); } while (0)
#define FETCH(o)      cpu_fetch(pc++, cyc, 3 * (o))
#define PUSH(d)       (ram[0x100 | sp--] = (d))
#define POP()         (ram[0x100 | ++sp])
#define SETZN(r)      (zv = nv = (r))
#define PACKP(b)  (uint8_t)(((nv) & 0x80) | ((fv) << 6) | 0x20 | ((b) << 4) | ((fd) << 3) | \
                            ((fi) << 2) | ((zv) == 0 ? 2 : 0) | (fc))
#define UNPACKP(p) do { const uint8_t _p = (p); fc = _p & 1; zv = (_p & 2) ? 0 : 1; \
                        fi = (_p >> 2) & 1; fd = (_p >> 3) & 1; fv = (_p >> 6) & 1; nv = _p & 0x80; } while (0)
#define PAGE_FIX(b, ad) (uint16_t)(((b) & 0xFF00) | ((ad) & 0x00FF))   /* address before the carry */

/* Effective addresses (operand bytes are cycles 1 and 2). */
#define M_ZP     addr = FETCH(1)
#define M_ZPX    addr = (uint8_t)(FETCH(1) + x)
#define M_ZPY    addr = (uint8_t)(FETCH(1) + y)
#define M_ABS    do { addr = FETCH(1); addr |= (uint16_t)(FETCH(2) << 8); } while (0)
#define M_ABI(r) do { M_ABS; base = addr; addr = (uint16_t)(base + (r)); } while (0)
#define M_IZX    do { const uint8_t z = (uint8_t)(FETCH(1) + x); \
                      addr = (uint16_t)(ram[z] | (ram[(uint8_t)(z + 1)] << 8)); } while (0)
#define M_IZY    do { const uint8_t z = FETCH(1); base = (uint16_t)(ram[z] | (ram[(uint8_t)(z + 1)] << 8)); \
                      addr = (uint16_t)(base + y); } while (0)

/* Reads into v. Indexed: the page-cross cycle and its dummy read. */
#define R_ABS    do { M_ABS; v = RD(addr, 3); } while (0)
#define R_ABI(r) do { M_ABI(r); if ((base ^ addr) & 0x100) { DUMMY(PAGE_FIX(base, addr), 3); v = RD(addr, 4); C(1); } \
                      else v = RD(addr, 3); } while (0)
#define R_IZX    do { M_IZX; v = RD(addr, 5); } while (0)
#define R_IZY    do { M_IZY; if ((base ^ addr) & 0x100) { DUMMY(PAGE_FIX(base, addr), 4); v = RD(addr, 5); C(1); } \
                      else v = RD(addr, 4); } while (0)

/* Operations on v (and a). */
#define OP_ORA  SETZN(a |= v)
#define OP_AND  SETZN(a &= v)
#define OP_EOR  SETZN(a ^= v)
#define OP_LDA  SETZN(a = v)
#define OP_ADC  do { const unsigned r = a + v + fc; fv = ((~(a ^ v) & (a ^ r)) & 0x80) ? 1 : 0; \
                     fc = r > 0xFF; a = (uint8_t)r; SETZN(a); } while (0)
#define OP_SBC  do { v ^= 0xFF; OP_ADC; } while (0)
#define OP_CMP_R(r) do { fc = (r) >= v; SETZN((uint8_t)((r) - v)); } while (0)
#define OP_CMP  OP_CMP_R(a)
#define OP_LAX  SETZN(a = x = v)

/* The 8-mode read group (ORA AND EOR ADC LDA CMP SBC): opcode base | mode. */
#define GROUP_READ(base_, OP) \
	case (base_) | 0x09: v = FETCH(1); OP; C(2); break; \
	case (base_) | 0x05: M_ZP;  v = ram[addr]; OP; C(3); break; \
	case (base_) | 0x15: M_ZPX; v = ram[addr]; OP; C(4); break; \
	case (base_) | 0x0D: R_ABS;    OP; C(4); break; \
	case (base_) | 0x1D: R_ABI(x); OP; C(4); break; \
	case (base_) | 0x19: R_ABI(y); OP; C(4); break; \
	case (base_) | 0x01: R_IZX;    OP; C(6); break; \
	case (base_) | 0x11: R_IZY;    OP; C(5); break;

/* Read-modify-write on memory: v in, v out. On I/O the old value is written
   back first (cycle before the new one). */
#define RMW_MEM(rd_o, OP) do { v = RD(addr, rd_o); const uint8_t _old = v; OP; \
		cpu_wr_rmw(addr, _old, v, &cyc, 3 * ((rd_o) + 1)); } while (0)
#define RMW_IDX(r, OP) do { M_ABI(r); DUMMY(PAGE_FIX(base, addr), 3); RMW_MEM(4, OP); } while (0)

/* Official RMW (ASL ROL LSR ROR DEC INC): zp, zp,X, abs, abs,X. */
#define GROUP_RMW(base_, OP) \
	case (base_) | 0x06: M_ZP;  v = ram[addr]; OP; ram[addr] = v; C(5); break; \
	case (base_) | 0x16: M_ZPX; v = ram[addr]; OP; ram[addr] = v; C(6); break; \
	case (base_) | 0x0E: M_ABS; RMW_MEM(3, OP); C(6); break; \
	case (base_) | 0x1E: RMW_IDX(x, OP); C(7); break;

/* Unofficial RMW + ALU (SLO RLA SRE RRA DCP ISC): 7 modes, opcode base | mode. */
#define GROUP_RMW_U(base_, OP) \
	case (base_) | 0x07: M_ZP;  v = ram[addr]; OP; ram[addr] = v; C(5); break; \
	case (base_) | 0x17: M_ZPX; v = ram[addr]; OP; ram[addr] = v; C(6); break; \
	case (base_) | 0x0F: M_ABS; RMW_MEM(3, OP); C(6); break; \
	case (base_) | 0x1F: RMW_IDX(x, OP); C(7); break; \
	case (base_) | 0x1B: RMW_IDX(y, OP); C(7); break; \
	case (base_) | 0x03: M_IZX; RMW_MEM(5, OP); C(8); break; \
	case (base_) | 0x13: M_IZY; DUMMY(PAGE_FIX(base, addr), 4); RMW_MEM(5, OP); C(8); break;

#define OP_ASL  do { fc = v >> 7; v <<= 1; SETZN(v); } while (0)
#define OP_LSR  do { fc = v & 1; v >>= 1; SETZN(v); } while (0)
#define OP_ROL  do { const uint8_t c0 = fc; fc = v >> 7; v = (uint8_t)((v << 1) | c0); SETZN(v); } while (0)
#define OP_ROR  do { const uint8_t c0 = fc; fc = v & 1; v = (uint8_t)((v >> 1) | (c0 << 7)); SETZN(v); } while (0)
#define OP_INC  do { v++; SETZN(v); } while (0)
#define OP_DEC  do { v--; SETZN(v); } while (0)
#define OP_SLO  do { OP_ASL; OP_ORA; } while (0)
#define OP_RLA  do { OP_ROL; OP_AND; } while (0)
#define OP_SRE  do { OP_LSR; OP_EOR; } while (0)
#define OP_RRA  do { OP_ROR; OP_ADC; } while (0)
#define OP_DCP  do { v--; OP_CMP; } while (0)
#define OP_ISC  do { v++; { uint8_t w = v; OP_SBC; v = w; } } while (0)

/* SHA / SHX / SHY / TAS: store r & (high byte of the base + 1); a page
   cross puts that value on the high address lines. */
#define STORE_HI(r, idx) do { M_ABI(idx); DUMMY(PAGE_FIX(base, addr), 3); \
		const uint8_t _val = (uint8_t)((r) & ((base >> 8) + 1)); \
		if ((base ^ addr) & 0x100) addr = (uint16_t)((_val << 8) | (addr & 0xFF)); \
		WR(addr, _val, 4); C(5); } while (0)

#define BRANCH(cond) do { \
		if (cond) { const int8_t rel = (int8_t)FETCH(1); const uint16_t to = (uint16_t)(pc + rel); \
		            C(((pc ^ to) & 0xFF00) ? 4 : 3); pc = to; } \
		else { pc++; C(2); } } while (0)

/* The registers live in locals; out-of-line code works on `nes`. */
#define SAVE() do { nes.pc = pc; nes.a = a; nes.x = x; nes.y = y; nes.sp = sp; nes.fc = fc; nes.fi = fi; \
		nes.fd = fd; nes.fv = fv; nes.zv = zv; nes.nv = nv; nes.cyc3 = cyc; } while (0)
#define LOAD() do { pc = nes.pc; a = nes.a; x = nes.x; y = nes.y; sp = nes.sp; fc = nes.fc; fi = nes.fi; \
		fd = nes.fd; fv = nes.fv; zv = nes.zv; nv = nes.nv; cyc = nes.cyc3; } while (0)
#define INTERRUPT(vec) do { SAVE(); cpu_interrupt(vec); LOAD(); } while (0)

	while (cyc < until) {
		/* Interrupts at instruction boundaries: NMI (edge, from the PPU), then
		   IRQ (level: mapper, APU frame counter, DMC) unless masked. */
		if (nes.nmi_pending || (nes.irq && !fi)) {
			if (irq_skip) {
				irq_skip = 0;
			} else if (nes.nmi_pending == 2) {   /* raised late in the last instruction */
				nes.nmi_pending = 1;
			} else {
				const bool nmi = nes.nmi_pending;
				nes.nmi_pending = 0;
				INTERRUPT(nmi ? 0xFFFA : 0xFFFE);
				continue;
			}
		}

		const uint8_t op = FETCH(0);
		switch (op) {
		GROUP_READ(0x00, OP_ORA)
		GROUP_READ(0x20, OP_AND)
		GROUP_READ(0x40, OP_EOR)
		GROUP_READ(0x60, OP_ADC)
		GROUP_READ(0xA0, OP_LDA)
		GROUP_READ(0xC0, OP_CMP)
		GROUP_READ(0xE0, OP_SBC)

		/* STA */
		case 0x85: M_ZP;  ram[addr] = a; C(3); break;
		case 0x95: M_ZPX; ram[addr] = a; C(4); break;
		case 0x8D: M_ABS;    WR(addr, a, 3); C(4); break;
		case 0x9D: M_ABI(x); DUMMY(PAGE_FIX(base, addr), 3); WR(addr, a, 4); C(5); break;
		case 0x99: M_ABI(y); DUMMY(PAGE_FIX(base, addr), 3); WR(addr, a, 4); C(5); break;
		case 0x81: M_IZX;    WR(addr, a, 5); C(6); break;
		case 0x91: M_IZY;    DUMMY(PAGE_FIX(base, addr), 4); WR(addr, a, 5); C(6); break;
		/* STX / STY */
		case 0x86: M_ZP;  ram[addr] = x; C(3); break;
		case 0x96: M_ZPY; ram[addr] = x; C(4); break;
		case 0x8E: M_ABS; WR(addr, x, 3); C(4); break;
		case 0x84: M_ZP;  ram[addr] = y; C(3); break;
		case 0x94: M_ZPX; ram[addr] = y; C(4); break;
		case 0x8C: M_ABS; WR(addr, y, 3); C(4); break;
		/* LDX */
		case 0xA2: v = FETCH(1); SETZN(x = v); C(2); break;
		case 0xA6: M_ZP;  SETZN(x = ram[addr]); C(3); break;
		case 0xB6: M_ZPY; SETZN(x = ram[addr]); C(4); break;
		case 0xAE: R_ABS;    SETZN(x = v); C(4); break;
		case 0xBE: R_ABI(y); SETZN(x = v); C(4); break;
		/* LDY */
		case 0xA0: v = FETCH(1); SETZN(y = v); C(2); break;
		case 0xA4: M_ZP;  SETZN(y = ram[addr]); C(3); break;
		case 0xB4: M_ZPX; SETZN(y = ram[addr]); C(4); break;
		case 0xAC: R_ABS;    SETZN(y = v); C(4); break;
		case 0xBC: R_ABI(x); SETZN(y = v); C(4); break;
		/* CPX / CPY */
		case 0xE0: v = FETCH(1); OP_CMP_R(x); C(2); break;
		case 0xE4: M_ZP;  v = ram[addr]; OP_CMP_R(x); C(3); break;
		case 0xEC: R_ABS; OP_CMP_R(x); C(4); break;
		case 0xC0: v = FETCH(1); OP_CMP_R(y); C(2); break;
		case 0xC4: M_ZP;  v = ram[addr]; OP_CMP_R(y); C(3); break;
		case 0xCC: R_ABS; OP_CMP_R(y); C(4); break;
		/* BIT */
		case 0x24: M_ZP;  v = ram[addr]; zv = a & v; nv = v; fv = (v >> 6) & 1; C(3); break;
		case 0x2C: R_ABS; zv = a & v; nv = v; fv = (v >> 6) & 1; C(4); break;

		/* Shifts on A */
		case 0x0A: v = a; OP_ASL; a = v; C(2); break;
		case 0x2A: v = a; OP_ROL; a = v; C(2); break;
		case 0x4A: v = a; OP_LSR; a = v; C(2); break;
		case 0x6A: v = a; OP_ROR; a = v; C(2); break;
		GROUP_RMW(0x00, OP_ASL)
		GROUP_RMW(0x20, OP_ROL)
		GROUP_RMW(0x40, OP_LSR)
		GROUP_RMW(0x60, OP_ROR)
		GROUP_RMW(0xC0, OP_DEC)
		GROUP_RMW(0xE0, OP_INC)

		/* Register ops */
		case 0xE8: SETZN(++x); C(2); break;
		case 0xC8: SETZN(++y); C(2); break;
		case 0xCA: SETZN(--x); C(2); break;
		case 0x88: SETZN(--y); C(2); break;
		case 0xAA: SETZN(x = a); C(2); break;
		case 0xA8: SETZN(y = a); C(2); break;
		case 0x8A: SETZN(a = x); C(2); break;
		case 0x98: SETZN(a = y); C(2); break;
		case 0xBA: SETZN(x = sp); C(2); break;
		case 0x9A: sp = x; C(2); break;

		/* Flags. CLI / SEI change I after this instruction's interrupt poll. */
		case 0x18: fc = 0; C(2); break;
		case 0x38: fc = 1; C(2); break;
		case 0x58:
			if (fi && nes.irq) irq_skip = 1;   /* one more instruction first */
			fi = 0; C(2); break;
		case 0x78:
			if (!fi && nes.irq) { fi = 1; C(2); INTERRUPT(0xFFFE); break; }   /* polled before I was set */
			fi = 1; C(2); break;
		case 0xB8: fv = 0; C(2); break;
		case 0xD8: fd = 0; C(2); break;
		case 0xF8: fd = 1; C(2); break;

		/* Branches */
		case 0x10: BRANCH(!(nv & 0x80)); break;
		case 0x30: BRANCH(nv & 0x80); break;
		case 0x50: BRANCH(!fv); break;
		case 0x70: BRANCH(fv); break;
		case 0x90: BRANCH(!fc); break;
		case 0xB0: BRANCH(fc); break;
		case 0xD0: BRANCH(zv != 0); break;
		case 0xF0: BRANCH(zv == 0); break;

		/* Jumps, calls, stack */
		case 0x4C: M_ABS; pc = addr; C(3); break;
		case 0x6C: { M_ABS;   /* the page-wrap bug: $xxFF reads its high byte from $xx00 */
			const uint8_t lo = RD(addr, 3);
			const uint8_t hi = RD((uint16_t)((addr & 0xFF00) | ((addr + 1) & 0x00FF)), 4);
			pc = (uint16_t)(lo | (hi << 8)); C(5); break; }
		case 0x20: { M_ABS; const uint16_t ret = (uint16_t)(pc - 1);
			PUSH(ret >> 8); PUSH(ret & 0xFF); pc = addr; C(6); break; }
		case 0x60: { const uint8_t lo = POP(); const uint8_t hi = POP();
			pc = (uint16_t)((lo | (hi << 8)) + 1); C(6); break; }
		case 0x40: { UNPACKP(POP()); const uint8_t lo = POP(); const uint8_t hi = POP();
			pc = (uint16_t)(lo | (hi << 8)); C(6); break; }
		case 0x00: { pc++; PUSH(pc >> 8); PUSH(pc & 0xFF); PUSH(PACKP(1)); fi = 1;
			pc = (uint16_t)(RD(0xFFFE, 5) | (RD(0xFFFF, 6) << 8)); C(7); break; }
		case 0x48: PUSH(a); C(3); break;
		case 0x08: PUSH(PACKP(1)); C(3); break;
		case 0x68: SETZN(a = POP()); C(4); break;
		case 0x28: {   /* PLP: like CLI / SEI, the new I counts from the next poll */
			const uint8_t was = fi;
			UNPACKP(POP()); C(4);
			if (nes.irq) {
				if (was && !fi) irq_skip = 1;
				else if (!was && fi) INTERRUPT(0xFFFE);
			}
			break; }

		/* NOPs (official and unofficial); the memory forms still read. */
		case 0xEA: case 0x1A: case 0x3A: case 0x5A: case 0x7A: case 0xDA: case 0xFA: C(2); break;
		case 0x80: case 0x82: case 0x89: case 0xC2: case 0xE2: pc++; C(2); break;
		case 0x04: case 0x44: case 0x64: pc++; C(3); break;
		case 0x14: case 0x34: case 0x54: case 0x74: case 0xD4: case 0xF4: pc++; C(4); break;
		case 0x0C: R_ABS; C(4); break;
		case 0x1C: case 0x3C: case 0x5C: case 0x7C: case 0xDC: case 0xFC: R_ABI(x); C(4); break;

		default:   /* unofficial: out of line, in flash (games barely use them) */
			SAVE();
			cpu_unofficial(op, until);
			LOAD();
			break;
		}
	}
	SAVE();
}

/* The unofficial opcodes (and the 12 KIL / JAM ones, which stop the CPU):
   rare in games, so out of the SRAM-resident loop. Same macros, on locals
   loaded from `nes`; the opcode byte was already fetched. */
static void __attribute__((noinline)) cpu_unofficial(uint8_t op, int32_t until)
{
	uint8_t *const ram = nes.ram;
	uint16_t pc, addr, base;
	uint8_t a, x, y, sp, fc, fi, fd, fv, zv, nv, v;
	int32_t cyc;
	LOAD();
	switch (op) {
		GROUP_RMW_U(0x00, OP_SLO)
		GROUP_RMW_U(0x20, OP_RLA)
		GROUP_RMW_U(0x40, OP_SRE)
		GROUP_RMW_U(0x60, OP_RRA)
		GROUP_RMW_U(0xC0, OP_DCP)
		GROUP_RMW_U(0xE0, OP_ISC)
		/* LAX */
		case 0xA7: M_ZP;  v = ram[addr]; OP_LAX; C(3); break;
		case 0xB7: M_ZPY; v = ram[addr]; OP_LAX; C(4); break;
		case 0xAF: R_ABS;    OP_LAX; C(4); break;
		case 0xBF: R_ABI(y); OP_LAX; C(4); break;
		case 0xA3: R_IZX;    OP_LAX; C(6); break;
		case 0xB3: R_IZY;    OP_LAX; C(5); break;
		/* SAX */
		case 0x87: M_ZP;  ram[addr] = a & x; C(3); break;
		case 0x97: M_ZPY; ram[addr] = a & x; C(4); break;
		case 0x8F: M_ABS; WR(addr, a & x, 3); C(4); break;
		case 0x83: M_IZX; WR(addr, a & x, 5); C(6); break;
		/* Immediates */
		case 0xEB: v = FETCH(1); OP_SBC; C(2); break;
		case 0x0B: case 0x2B: v = FETCH(1); OP_AND; fc = a >> 7; C(2); break;          /* ANC */
		case 0x4B: v = FETCH(1); a &= v; v = a; OP_LSR; a = v; C(2); break;            /* ALR */
		case 0x6B: v = FETCH(1); a &= v; a = (uint8_t)((a >> 1) | (fc << 7)); SETZN(a); /* ARR */
			fc = (a >> 6) & 1; fv = ((a >> 6) ^ (a >> 5)) & 1; C(2); break;
		case 0xCB: { v = FETCH(1); const uint8_t ax = a & x;                           /* AXS */
			fc = ax >= v; SETZN(x = (uint8_t)(ax - v)); C(2); break; }
		case 0x8B: v = FETCH(1); SETZN(a = (uint8_t)((a | 0xEE) & x & v)); C(2); break;   /* XAA */
		case 0xAB: v = FETCH(1); SETZN(a = x = v); C(2); break;   /* LXA (magic $FF) */
		/* Unstable stores and LAS */
		case 0x9C: STORE_HI(y, x); break;                                              /* SHY abs,X */
		case 0x9E: STORE_HI(x, y); break;                                              /* SHX abs,Y */
		case 0x9F: STORE_HI(a & x, y); break;                                          /* SHA abs,Y */
		case 0x9B: sp = a & x; STORE_HI(sp, y); break;                                 /* TAS abs,Y */
		case 0x93: { M_IZY; DUMMY(PAGE_FIX(base, addr), 4);                            /* SHA (z),Y */
			const uint8_t val = (uint8_t)(a & x & ((base >> 8) + 1));
			if ((base ^ addr) & 0x100) addr = (uint16_t)((val << 8) | (addr & 0xFF));
			WR(addr, val, 5); C(6); break; }
		case 0xBB: R_ABI(y); SETZN(a = x = sp = (uint8_t)(v & sp)); C(4); break;      /* LAS */

	default:   /* KIL / JAM ($02 $12 ... $F2): the CPU stops. */
		nes_cpu_bad_ops++;
		pc--;
		cyc = until;
		break;
	}
	SAVE();
}

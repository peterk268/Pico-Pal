/*
 * nes_cpu.c -- the NES's 6502 (2A03, no decimal mode). RP2350-GBC, GPLv3.
 *
 * Instruction semantics and cycle counts follow agnes (MIT, Copyright (c) 2022
 * Krzysztof Gabis, ext/agnes); the structure is ours, rewritten for speed: one
 * switch instead of a function-pointer table, registers in locals, ROM / RAM /
 * zero page read directly (nes_map page tables), I/O out of line with the clock
 * synced so the APU and DMA see the right cycle. Official opcodes plus the
 * unofficial NOPs and SBC #$EB; any other unofficial opcode runs as a 2-cycle
 * NOP (counted in nes_cpu_bad_ops).
 *
 * Time is kept in PPU dots (CPU cycles x 3) so the frame loop can stop the CPU
 * at any dot of a line.
 */
#include "nes_internal.h"

uint32_t nes_cpu_bad_ops;   /* unsupported opcodes executed (debug) */

void nes_cpu_reset(void)
{
	nes.sp = 0xFD;
	nes.fi = 1;
	nes.fc = nes.fd = nes.fv = 0;
	nes.zv = 1; nes.nv = 0;
	nes.nmi_pending = 0;
	nes.irq = 0;
	nes.pc = (uint16_t)(nes_read(0xFFFC) | (nes_read(0xFFFD) << 8));
}

static inline __attribute__((always_inline)) uint8_t cpu_rd(uint16_t a, int32_t *cyc)
{
	if (a >= 0x8000) return nes_map.prg[(a >> 13) & 3][a & 0x1FFF];
	if (a < 0x2000) return nes.ram[a & 0x7FF];
	nes.cyc3 = *cyc;
	const uint8_t v = nes_read_io(a);
	*cyc = nes.cyc3;
	return v;
}

static inline __attribute__((always_inline)) void cpu_wr(uint16_t a, uint8_t v, int32_t *cyc)
{
	if (a < 0x2000) { nes.ram[a & 0x7FF] = v; return; }
	nes.cyc3 = *cyc;
	nes_write_io(a, v);
	*cyc = nes.cyc3;   /* OAM DMA stalls the CPU */
}

void NES_HOT(nes_cpu_run)(int32_t until)
{
	uint8_t *const ram = nes.ram;
	uint16_t pc = nes.pc;
	uint8_t a = nes.a, x = nes.x, y = nes.y, sp = nes.sp;
	uint8_t fc = nes.fc, fi = nes.fi, fd = nes.fd, fv = nes.fv, zv = nes.zv, nv = nes.nv;
	int32_t cyc = nes.cyc3;
	uint16_t addr;
	uint8_t v;

#define C(n)      (cyc += 3 * (n))
#define RD(ad)    cpu_rd((ad), &cyc)
#define WR(ad, d) cpu_wr((ad), (d), &cyc)
#define FETCH()   RD(pc++)
#define PUSH(d)   (ram[0x100 | sp--] = (d))
#define POP()     (ram[0x100 | ++sp])
#define SETZN(r)  (zv = nv = (r))
#define PACKP(b)  (uint8_t)(((nv) & 0x80) | ((fv) << 6) | 0x20 | ((b) << 4) | ((fd) << 3) | \
                            ((fi) << 2) | ((zv) == 0 ? 2 : 0) | (fc))
#define UNPACKP(p) do { const uint8_t _p = (p); fc = _p & 1; zv = (_p & 2) ? 0 : 1; \
                        fi = (_p >> 2) & 1; fd = (_p >> 3) & 1; fv = (_p >> 6) & 1; nv = _p & 0x80; } while (0)

/* Effective addresses. _R variants add the page-cross cycle reads take. */
#define M_ZP     addr = FETCH()
#define M_ZPX    addr = (uint8_t)(FETCH() + x)
#define M_ZPY    addr = (uint8_t)(FETCH() + y)
#define M_ABS    do { addr = FETCH(); addr |= (uint16_t)(FETCH() << 8); } while (0)
#define M_ABX_W  do { M_ABS; addr = (uint16_t)(addr + x); } while (0)
#define M_ABY_W  do { M_ABS; addr = (uint16_t)(addr + y); } while (0)
#define M_ABX_R  do { M_ABS; if (((addr & 0xFF) + x) > 0xFF) C(1); addr = (uint16_t)(addr + x); } while (0)
#define M_ABY_R  do { M_ABS; if (((addr & 0xFF) + y) > 0xFF) C(1); addr = (uint16_t)(addr + y); } while (0)
#define M_IZX    do { const uint8_t z = (uint8_t)(FETCH() + x); \
                      addr = (uint16_t)(ram[z] | (ram[(uint8_t)(z + 1)] << 8)); } while (0)
#define M_IZY_W  do { const uint8_t z = FETCH(); \
                      addr = (uint16_t)((ram[z] | (ram[(uint8_t)(z + 1)] << 8)) + y); } while (0)
#define M_IZY_R  do { const uint8_t z = FETCH(); addr = (uint16_t)(ram[z] | (ram[(uint8_t)(z + 1)] << 8)); \
                      if (((addr & 0xFF) + y) > 0xFF) C(1); addr = (uint16_t)(addr + y); } while (0)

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

/* The 8-mode read group (ORA AND EOR ADC LDA CMP SBC): opcode base | mode. */
#define GROUP_READ(base, OP) \
	case (base) | 0x09: v = FETCH(); OP; C(2); break; \
	case (base) | 0x05: M_ZP;  v = ram[addr]; OP; C(3); break; \
	case (base) | 0x15: M_ZPX; v = ram[addr]; OP; C(4); break; \
	case (base) | 0x0D: M_ABS;   v = RD(addr); OP; C(4); break; \
	case (base) | 0x1D: M_ABX_R; v = RD(addr); OP; C(4); break; \
	case (base) | 0x19: M_ABY_R; v = RD(addr); OP; C(4); break; \
	case (base) | 0x01: M_IZX;   v = RD(addr); OP; C(6); break; \
	case (base) | 0x11: M_IZY_R; v = RD(addr); OP; C(5); break;

/* Read-modify-write on memory (ASL ROL LSR ROR / INC DEC): v in, v out. */
#define GROUP_RMW(base, OP) \
	case (base) | 0x06: M_ZP;    v = ram[addr]; OP; ram[addr] = v; C(5); break; \
	case (base) | 0x16: M_ZPX;   v = ram[addr]; OP; ram[addr] = v; C(6); break; \
	case (base) | 0x0E: M_ABS;   v = RD(addr); OP; WR(addr, v); C(6); break; \
	case (base) | 0x1E: M_ABX_W; v = RD(addr); OP; WR(addr, v); C(7); break;

#define OP_ASL  do { fc = v >> 7; v <<= 1; SETZN(v); } while (0)
#define OP_LSR  do { fc = v & 1; v >>= 1; SETZN(v); } while (0)
#define OP_ROL  do { const uint8_t c0 = fc; fc = v >> 7; v = (uint8_t)((v << 1) | c0); SETZN(v); } while (0)
#define OP_ROR  do { const uint8_t c0 = fc; fc = v & 1; v = (uint8_t)((v >> 1) | (c0 << 7)); SETZN(v); } while (0)
#define OP_INC  do { v++; SETZN(v); } while (0)
#define OP_DEC  do { v--; SETZN(v); } while (0)

#define BRANCH(cond) do { \
		if (cond) { const int8_t rel = (int8_t)FETCH(); const uint16_t to = (uint16_t)(pc + rel); \
		            C(((pc ^ to) & 0xFF00) ? 4 : 3); pc = to; } \
		else { pc++; C(2); } } while (0)

	while (cyc < until) {
		/* Interrupts at instruction boundaries: NMI (edge, from the PPU), then
		   IRQ (level: mapper, APU frame counter, DMC) unless masked. */
		if (nes.nmi_pending || (nes.irq && !fi)) {
			const bool nmi = nes.nmi_pending;
			nes.nmi_pending = 0;
			PUSH(pc >> 8); PUSH(pc & 0xFF); PUSH(PACKP(0));
			fi = 1;
			const uint16_t vec = nmi ? 0xFFFA : 0xFFFE;
			pc = (uint16_t)(RD(vec) | (RD(vec + 1) << 8));
			C(7);
			continue;
		}

		const uint8_t op = FETCH();
		switch (op) {
		GROUP_READ(0x00, OP_ORA)
		GROUP_READ(0x20, OP_AND)
		GROUP_READ(0x40, OP_EOR)
		GROUP_READ(0x60, OP_ADC)
		GROUP_READ(0xA0, OP_LDA)
		GROUP_READ(0xC0, OP_CMP)
		GROUP_READ(0xE0, OP_SBC)
		case 0xEB: v = FETCH(); OP_SBC; C(2); break;   /* unofficial SBC #imm */

		/* STA */
		case 0x85: M_ZP;  ram[addr] = a; C(3); break;
		case 0x95: M_ZPX; ram[addr] = a; C(4); break;
		case 0x8D: M_ABS;   WR(addr, a); C(4); break;
		case 0x9D: M_ABX_W; WR(addr, a); C(5); break;
		case 0x99: M_ABY_W; WR(addr, a); C(5); break;
		case 0x81: M_IZX;   WR(addr, a); C(6); break;
		case 0x91: M_IZY_W; WR(addr, a); C(6); break;
		/* STX / STY */
		case 0x86: M_ZP;  ram[addr] = x; C(3); break;
		case 0x96: M_ZPY; ram[addr] = x; C(4); break;
		case 0x8E: M_ABS; WR(addr, x); C(4); break;
		case 0x84: M_ZP;  ram[addr] = y; C(3); break;
		case 0x94: M_ZPX; ram[addr] = y; C(4); break;
		case 0x8C: M_ABS; WR(addr, y); C(4); break;
		/* LDX */
		case 0xA2: v = FETCH(); SETZN(x = v); C(2); break;
		case 0xA6: M_ZP;  SETZN(x = ram[addr]); C(3); break;
		case 0xB6: M_ZPY; SETZN(x = ram[addr]); C(4); break;
		case 0xAE: M_ABS;   SETZN(x = RD(addr)); C(4); break;
		case 0xBE: M_ABY_R; SETZN(x = RD(addr)); C(4); break;
		/* LDY */
		case 0xA0: v = FETCH(); SETZN(y = v); C(2); break;
		case 0xA4: M_ZP;  SETZN(y = ram[addr]); C(3); break;
		case 0xB4: M_ZPX; SETZN(y = ram[addr]); C(4); break;
		case 0xAC: M_ABS;   SETZN(y = RD(addr)); C(4); break;
		case 0xBC: M_ABX_R; SETZN(y = RD(addr)); C(4); break;
		/* CPX / CPY */
		case 0xE0: v = FETCH(); OP_CMP_R(x); C(2); break;
		case 0xE4: M_ZP;  v = ram[addr]; OP_CMP_R(x); C(3); break;
		case 0xEC: M_ABS; v = RD(addr);  OP_CMP_R(x); C(4); break;
		case 0xC0: v = FETCH(); OP_CMP_R(y); C(2); break;
		case 0xC4: M_ZP;  v = ram[addr]; OP_CMP_R(y); C(3); break;
		case 0xCC: M_ABS; v = RD(addr);  OP_CMP_R(y); C(4); break;
		/* BIT */
		case 0x24: M_ZP;  v = ram[addr]; zv = a & v; nv = v; fv = (v >> 6) & 1; C(3); break;
		case 0x2C: M_ABS; v = RD(addr);  zv = a & v; nv = v; fv = (v >> 6) & 1; C(4); break;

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

		/* Flags */
		case 0x18: fc = 0; C(2); break;
		case 0x38: fc = 1; C(2); break;
		case 0x58: fi = 0; C(2); break;
		case 0x78: fi = 1; C(2); break;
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
			const uint8_t lo = RD(addr);
			const uint8_t hi = RD((uint16_t)((addr & 0xFF00) | ((addr + 1) & 0x00FF)));
			pc = (uint16_t)(lo | (hi << 8)); C(5); break; }
		case 0x20: { M_ABS; const uint16_t ret = (uint16_t)(pc - 1);
			PUSH(ret >> 8); PUSH(ret & 0xFF); pc = addr; C(6); break; }
		case 0x60: { const uint8_t lo = POP(); const uint8_t hi = POP();
			pc = (uint16_t)((lo | (hi << 8)) + 1); C(6); break; }
		case 0x40: { UNPACKP(POP()); const uint8_t lo = POP(); const uint8_t hi = POP();
			pc = (uint16_t)(lo | (hi << 8)); C(6); break; }
		case 0x00: { pc++; PUSH(pc >> 8); PUSH(pc & 0xFF); PUSH(PACKP(1)); fi = 1;
			pc = (uint16_t)(RD(0xFFFE) | (RD(0xFFFF) << 8)); C(7); break; }
		case 0x48: PUSH(a); C(3); break;
		case 0x08: PUSH(PACKP(1)); C(3); break;
		case 0x68: SETZN(a = POP()); C(4); break;
		case 0x28: UNPACKP(POP()); C(4); break;

		/* NOPs (official and unofficial) */
		case 0xEA: case 0x1A: case 0x3A: case 0x5A: case 0x7A: case 0xDA: case 0xFA: C(2); break;
		case 0x80: case 0x82: case 0x89: case 0xC2: case 0xE2: pc++; C(2); break;
		case 0x04: case 0x44: case 0x64: pc++; C(3); break;
		case 0x14: case 0x34: case 0x54: case 0x74: case 0xD4: case 0xF4: pc++; C(4); break;
		case 0x0C: pc += 2; C(4); break;
		case 0x1C: case 0x3C: case 0x5C: case 0x7C: case 0xDC: case 0xFC: M_ABX_R; C(4); break;

		default:
			nes_cpu_bad_ops++;
			C(2);
			break;
		}
	}

	nes.pc = pc; nes.a = a; nes.x = x; nes.y = y; nes.sp = sp;
	nes.fc = fc; nes.fi = fi; nes.fd = fd; nes.fv = fv; nes.zv = zv; nes.nv = nv;
	nes.cyc3 = cyc;
}

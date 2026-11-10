// superzazu/z80 (MIT, Copyright (c) 2019 Nicolas Allemand), modified for
// RP2350-GBC -- see the note at the top of z80.c.
#ifndef Z80_Z80_H_
#define Z80_Z80_H_

#include <stdint.h>
#include <stdbool.h>

// Memory and I/O come from the SMS Plus hardware code (ext/smsplus/sms.c):
// 8 KB read pages, a write handler for the mapper registers, and the ports.
extern uint8_t *cpu_readmap[8];
void cpu_writemem16(int address, int data);
int  cpu_readport(int port);
void cpu_writeport(int port, int data);

typedef struct z80 z80;
struct z80 {
  unsigned long cyc;     // cycle count (t-states)
  unsigned long run_end; // end of the current z80_run() budget

  uint16_t pc, sp, ix, iy; // special purpose registers
  uint16_t mem_ptr; // "wz" register
  uint8_t a, b, c, d, e, h, l; // main registers
  uint8_t a_, b_, c_, d_, e_, h_, l_, f_; // alternate registers
  uint8_t i, r; // interrupt vector, memory refresh

  // flags: sign, zero, yf, half-carry, xf, parity/overflow, negative, carry
  bool sf : 1, zf : 1, yf : 1, hf : 1, xf : 1, pf : 1, nf : 1, cf : 1;

  uint8_t iff_delay;
  uint8_t interrupt_mode;
  uint8_t int_data;
  bool iff1 : 1, iff2 : 1;
  bool halted : 1;
  bool irq_line : 1, nmi_pending : 1;
};

void z80_init(z80* const z);
void z80_step(z80* const z);
void z80_run(z80* const z, unsigned long cycles);
void z80_gen_nmi(z80* const z);
void z80_set_int(z80* const z, bool level, uint8_t data);

#endif // Z80_Z80_H_

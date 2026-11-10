# ext/agnes — NES emulation library (reference copy)

**What:** [agnes](https://github.com/kgabis/agnes) 0.2.0 by Krzysztof Gabis, a
NES emulator library in C (`agnes.c` / `agnes.h`, amalgamated), taken at commit
`0e4220b` (2025-12-25). **Unmodified.**

**Licence:** MIT (`LICENSE`, and the header of both files). Compatible with this
firmware's GPLv3. Audited 2026-11-10: one author, headers intact, no
third-party code inside.

## How it is used

It is **not built into the firmware.** The NES core in `cores/nes/` is derived
from it and rewritten for this hardware; this copy stays pristine as the
reference that core is checked against (tools/nes_host compares pictures frame
by frame with identical scripted input).

| `cores/nes/` file | From agnes | Ours |
|---|---|---|
| `nes_cpu.c` | 6502 instruction semantics + cycle counts | switch dispatch, registers in locals, page-table memory, time in PPU dots, unofficial NOPs |
| `nes_mapper.c` | NROM / MMC1 / UxROM / MMC3 register behaviour | page-table design, CNROM, bank numbers wrapped to the ROM size (agnes's MMC3 could read past the ROM), MMC1 32 KB mode fix (`bank >> 1`, agnes used `bank & 0xE`), MMC3 counter reload flag |
| `nes_ppu.c` | $2000-$2007 / OAM DMA / v-t-x-w register behaviour | the scanline renderer (agnes stepped every dot: ~8x slower) |
| `nes_system.c` | master palette (`g_colors`) | frame loop, I/O map, load, battery RAM, save states |
| `nes_apu.c` | — (agnes has no sound) | all of it |

Known differences from agnes, both deliberate: with the left 8 pixels hidden
the PPU shows the backdrop colour (agnes paints black); a scroll / CHR-bank
change made in the middle of a visible line applies from the next line (agnes
is dot-exact).

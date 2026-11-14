# ext/smsplus — Master System / Game Gear video and system hardware

**What:** the VDP, renderer, memory map / mapper, I/O ports and frame loop of
**SMS Plus** by Charles MacDonald, as modified by Frank Hoedemakers in
[pico-smsplus](https://github.com/fhoedemakers/pico-smsplus), taken at commit
`5697fe6` (2026-11-08).

**Licence:** SMS Plus is GPL version 2 *or any later version*; pico-smsplus is
GPLv3; this firmware is GPLv3. pico-smsplus had removed the original header from
most of these files; each one now carries a header saying where it came from.

## Taken

`sms.c/h`, `vdp.c/h`, `render.c/h`, `lut.h` (64 KB sprite/priority table, `const`
in flash), `loadrom.c/h`, `types.h`, `system.h`.

## Not taken (see docs/multi-core-roadmap.md §8)

| File | Why | Replacement |
|---|---|---|
| `z80.c` / `z80.h` / `cpuintrf.h` / `osd_cpu.h` | MAME 2000 Z80: "freeware for non-commercial purposes", terms changeable retroactively | `ext/z80/` (superzazu/z80, MIT, modified) behind the MAME-style API in `smsplus_port.h`, implemented in `cores/gg/gg_system.c` |
| `sn76496.c/h` | MAME-derived, licence header stripped | `cores/gg/gg_psg.c` (ours) |
| `tms.c/h` | SG-1000 / TMS9918 modes; header says "GPL v2" without "or later" | stubs (backdrop) in `cores/gg/gg_system.c`; resolve before SG-1000 |
| `emu2413/`, YM2413 code in `system.c` | FM unit of the Japanese Master System only | none |
| `system.c` | pico-smsplus's platform glue (FatFs states, FM, MAME cores) | `cores/gg/gg_system.c` (ours) |

## Local changes

- `shared.h` rewritten; new `smsplus_port.h` lists everything the code expects
  from the platform and where it comes from.
- `sms.h`: `smsBufferLine` is one `extern` buffer (it was a `static` in the
  header, so every file had its own copy); the unused `screenBufferLine`,
  `palette444`, `screenCropX` statics removed.
- `system.h`: FatFs (`ff.h`) and the FatFs save-state prototypes removed.
- `in_ram()` now places code in the GG core's slice of the game-only RAM region
  (`.game_core_gg`, see linker_custom.ld). In pico-smsplus's RP2350 build it
  expanded to nothing (all code ran from flash). Additionally tagged as hot:
  the VDP port handlers, `cpu_writemem16`, `cpu_readport/writeport`,
  `read_port_dc`, `sms_mapper_w`, `render_bg_gg`.
- `vdp` (16.5 KB, VRAM) moved to the GG state slice (`.game_bss_gg`).
- `z80_ICount` (read by `vdp_hcounter_r`) is computed from our CPU on demand.
- `shared.h`: `LSB_FIRST` defined (upstream passed it on the command line;
  without it every background name-table entry is byte-swapped).
- `vdp.h` / `sms.c`: 228 CPU cycles per line (`CYCLES_PER_LINE`), the hardware
  figure; upstream used 227, 262 cycles a frame short.
- `shared.h`: `CACHEDTILES` is a variable (`gg_cache_tiles`): the glue sizes
  the tile cache to the free space it finds (cores/gg/gg_system.c).
- `render.c` `render_reset()`: also frees every cache slot. Upstream cleared
  the index first, so the used flags of a previous run stayed set, and after a
  reset or state load `getCache()`'s overflow path could spin forever.
- `sms.c` `sms_reset()`: no longer clears cart RAM (the console's reset doesn't;
  Restart Game must keep the battery save). The glue clears it on ROM load.
- Test gate fixes 2026-11-14 (tools/gg_host/run_tests.sh; FluBBa's VDPTEST,
  ZEXALL's Mode 4 probe, sverx's SMS Test Suite):
  - `vdp.c`: a data-port write also loads the read buffer; the first control
    byte already sets the address's low byte (Mode 4 only).
  - `vdp.h` / `vdp.c`: the line-interrupt pending flag is `vdp.line_irq`
    (in what was tail padding: same sizeof, old states load). Upstream kept it
    in status bit 6, which is SPRITE OVERFLOW on the chip, so every status
    read with a line interrupt pending showed a phantom overflow.
  - `render.c` `render_obj()`: the ninth sprite on a line sets overflow; zoomed
    sprites take pattern row (line - y) / 2 (upstream took the tile from the
    unhalved line: wrong lower half, and a zoomed 8x16 sprite read past its
    cache slot).
  - `render.c` `render_sprite_flags()` (new, in flash): collision / overflow
    for active lines that are not drawn -- skipped frames (`sms.c`), Game Gear
    lines outside the window, display off. Upstream only set them while
    drawing, so frame skip changed the emulation (ZEXALL's Mode 4 probe failed
    under turbo / battery save).
  - `render.c`: tile cache overflow is counted (`gg_cache_evictions`), not
    printed.

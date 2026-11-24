# Adding an emulator core — the playbook

How the Game Gear core was added (November 2026), written so the next system
(Master System, NES, …) can be added the same way without rediscovering
anything. Background and decisions: [multi-core-roadmap.md](multi-core-roadmap.md).
The Game Gear files are the worked example throughout.

**The order is the method.** Each step has a gate; don't start the next one
until it passes.

| # | Step | Gate |
|---|---|---|
| 1 | Licence audit of every file you'd take | Nothing non-commercial, GPL-2.0-only or of unclear origin ships |
| 2 | Memory budget | Core code ≤ GB's, core state ≤ GB's (or a plan for the gap) |
| 3 | Vendor the hardware code + write the port header | Each vendored file compiles alone against the port header |
| 4 | Write the in-house parts (CPU / sound / glue) | Compiles; the parts we own are ours |
| 5 | Host harness on the PC | Correct pictures, clean audio, save states round-trip bit-identically |
| 6 | Device benchmark | Average frame well under 16 735 µs, worst frame under it too |
| 7 | Integrate into the front end | Builds; layout and entry-point checks pass |
| 8 | Device test list | Every feature on the new system **and** GB unchanged |
| 9 | Paperwork | NOTICE, vendoring README, roadmap, campaign table |

---

## 0. What a core plugs into

| Piece | File | Role |
|---|---|---|
| Interface | [emu_core.h](../emu_core.h) | `emu_core_t` vtable, the system table (`emu_sys_t`, SD folder, `emu_sys_from_path`), front-end buttons (`emu_btn`), frame size (`EMU_FB_W/H`) |
| Adapter | `<sys>_core.h` in the repo root ([gb_core.h](../gb_core.h), [gg_core.h](../gg_core.h)) | Implements the vtable for one core; lives in main.c's translation unit so it can use gpu.h / sd.h / audio.h directly |
| Core glue | `cores/<sys>/` ([cores/gg](../cores/gg)) | Our own C: the platform side of the vendored code, our CPU shim, our sound chip, the C API (`gg_api.h`) the adapter calls |
| Vendored code | `ext/<name>/` ([ext/smsplus](../ext/smsplus), [ext/z80](../ext/z80)) | Third-party hardware emulation, with a README recording provenance and every local change |
| Memory | [linker_custom.ld](../linker_custom.ld) | The core's hot code and state get their own slices of the game-only RAM region, overlaid with every other core's |
| Selection | `emu_select_core()` in [main.c](../main.c) | Picks `g_core` from `g_emu_sys` (set by `load_cart_rom_file()` from the ROM's extension) and copies that core's slice in if it isn't resident |
| Session | main.c, after `restart_rom:` | One `if (g_emu_sys == …)` branch per core for setup; everything after it (auto-state, `.sav`, the frame loop, saves, exit) is shared and goes through `g_core` |

The front end never touches a core's internals. If it needs something, add a
vtable entry (with a comment saying what it means for every core) — see the
entries GG added: `load_battery / save_battery / save_state / load_state /
clock_sync / session_end`.

---

## 1. Licence audit

The firmware is **GPLv3** (the Apache-2.0 parts — ALAC, esp-serial-flasher,
FatFs_SPI — rule out GPLv2). It is a product that will be sold.

- **OK:** GPL-2.0-*or-later*, GPLv3, LGPL-3, MIT, zlib, BSD, Apache-2.0, public domain.
- **Not OK:** anything "non-commercial", GPL-2.0-*only*, or a file whose header
  was stripped and whose origin you can't trace.
- **Read every file's header**, not the repo's LICENSE. pico-smsplus's repo is
  GPLv3, but its `z80.c` is MAME's 2000 "freeware for non-commercial purposes"
  core and its `sn76496.c` is MAME-derived with the header stripped. Both had
  to be replaced. MAME was relicensed in 2016; **copies older than that carry
  the old non-commercial terms.**
- Genesis Plus GX and PicoDrive are non-commercial: never usable here.
- Record the verdict per file in the vendoring README (see
  [ext/smsplus/README.md](../ext/smsplus/README.md)) and add the component to
  [NOTICE.md](../NOTICE.md) **the same day** it's vendored.

Replacing a part is usually small: the GG's CPU is
[superzazu/z80](https://github.com/superzazu/z80) (MIT) behind a shim, and
the sound chip is our own (~200 lines).

## 2. Memory budget

GBC gameplay leaves only ~4.7 KB of SRAM free, because the emulator's hot code
sits in SRAM on purpose (the ROM is in PSRAM, which shares the QMI bus and XIP
cache with flash; code left in flash would fight the ROM for it). The
**game-only RAM region** holds, in order: shared games-path code (the ROM
loader), then one core's code slice, then one core's state slice. Every core's
slices are linked at the same addresses; only the running core's is copied in.
So the region costs the **largest** core, not the sum.

- **Budget:** code ≤ `SIZEOF(.game_core_gb)` (44.8 KB), state ≤
  `SIZEOF(.game_bss_gb)` (58.2 KB). Going over grows the region — and shrinks
  GB gameplay's heap — by the excess. Check with
  `arm-none-eabi-objdump -h build/RP2350_GBC.elf | grep game`.
- **Big constant tables → flash** (`const`). SMS Plus's 64 KB priority table
  (`lut.h`) is in flash; the GG still runs at 31 % of its frame budget.
- **Use the gaps (RP2350-specific trick).** While a smaller core runs, the
  parts of the region that GB's bigger slices own are free. The GG glue puts
  its tile cache there at load time — index after GG's code, store after GG's
  state — sized to what fits (`alloc_buffers()` in
  [gg_system.c](../cores/gg/gg_system.c)): 463 of 512 tiles, zero heap.
- **Cart RAM → heap**, where a GB session's cart RAM would have been.
- **Zero-initialised globals → the state slice** (`GG_BSS(name)`), not `.bss`:
  `.bss` costs every app always. The whole GG core added 96 B to `.bss`.
- Never put a big array as `static` in a header: every file that includes it
  gets its own copy (pico-smsplus's `sms.h` had four).

## 3. Vendor the hardware code

Take only the files that emulate hardware. Leave behind the original
platform's glue (FatFs, its own CPU/sound cores, its UI); rewrite it in
`cores/<sys>/`.

1. Copy into `ext/<name>/`; prepend a provenance header to each file
   (original authors, licence, where it was taken from and at which commit,
   "modified for RP2350-GBC").
2. **Rewrite its `shared.h`** to include only what's kept, plus a new
   **`<name>_port.h`** that lists every symbol the vendored code expects from
   the platform and where this project provides it
   ([smsplus_port.h](../ext/smsplus/smsplus_port.h)). That file is the
   contract — when something fails to link, it's the first place to look.
3. **Copy the upstream build flags.** Upstream defined `LSB_FIRST` on its
   command line; without it every background tile was byte-swapped. Grep the
   original CMakeLists/Makefile for `-D` and put each one in `shared.h` with a
   comment.
4. Placement macros in the port header:
   `in_ram(name)` → `.game_core_<sys>.<name>` (hot code) and
   `<SYS>_BSS(name)` → `.game_bss_<sys>.<name>` (big zeroed state), with an
   `#ifdef <SYS>_HOST` branch that expands to nothing for the PC build.
5. Tag **everything per-pixel, per-line or per-memory-access** with
   `in_ram()`, not just what upstream tagged (pico-smsplus's RP2350 build
   tagged nothing). After integration, `region_scan.py` and
   `objdump --disassemble=<fn>` show what still calls into flash.
6. Gate: `arm-none-eabi-gcc -mcpu=cortex-m33 -mthumb -O2 -std=gnu11
   -fsyntax-only -Wall file.c` on each vendored `.c`, against the port header.

## 4. The in-house parts

**CPU** (GG: ext/z80, superzazu/z80 modified):
- Memory reads straight from the page table
  (`cpu_readmap[addr >> 13][addr & 0x1FFF]`), writes through the system's
  write handler — no per-byte function pointers.
- **Interrupt semantics match the hardware:** the SMS/GG VDP *holds* /INT, so
  the IRQ is a level (`irq_line`), not an edge that clears when taken. NMI
  stays an edge.
- **Cycle budget carries over:** `run_end += cycles`, not `run_end = cyc +
  cycles`, or an instruction that overruns a line is forgiven and the CPU runs
  ~2 % fast. `run_end` is part of the CPU state and must be **saved, not reset,**
  in save states (resetting it made a state replay diverge after 300 frames).
- HALT fast-forward: skip the remaining NOPs in one step (same cycles, same R).
- **Cycles per line = the hardware figure** (SMS/GG: 228, not upstream's 227).

**Sound chip** (GG: [gg_psg.c](../cores/gg/gg_psg.c)):
- Box-filter the output (average the chip ticks inside each sample).
- **DC blocker** (one-pole high-pass ~35 Hz): a channel parked at a constant
  level otherwise leaves an offset of thousands that clicks on start/stop.
- `set_synth(false)` for battery save: **register writes still land**, only
  synthesis stops and the output is silence. Skipping the writes too freezes
  the chip in a stale state (the GB battery-save APU-freeze bug).
- `set_rate()` that keeps the chip state (turbo renders half-frames at twice
  the chip time per sample).
- A state accessor for save states.

**Glue** (GG: [gg_system.c](../cores/gg/gg_system.c), API in
[gg_api.h](../cores/gg/gg_api.h)): the globals the vendored code expects, the
CPU shim, palette conversion at full precision (GG: all 12 bits — upstream
dropped to 9), the line callback, load/unload/reset, turbo audio, cart RAM
access, save-state streaming (`gg_state_save(write_fn)` / `gg_state_load(buf)`;
the payload starts with each block's size so a changed build refuses a file
instead of misreading it), and a debug hook for lag measurement. Keep the API
header free of the vendored code's types so main.c can include it.

## 5. Host harness (do this before touching the device)

[tools/gg_host](../tools/gg_host) builds the core natively on the PC
(`-DGG_HOST`, `malloc` instead of the region) and runs it headless with a
scripted button sequence. For a new system, copy it.

| Check | How | Pass |
|---|---|---|
| Picture | screenshots at chosen frames → `tools/core_dev/ppm_sheet.py dir out.png` → look at it | Logos, title, gameplay all correct |
| If the picture is wrong | Render the frame straight from VRAM yourself (no caches) next to the core's output | Tells "core state wrong" (CPU/VDP) from "renderer wrong" in one step — that's how `LSB_FIRST` was found |
| Audio | WAV of every frame; per-second RMS, peak, clipped count, DC | No clipping; DC ≈ 0; silence only where the game is silent |
| Save states | `--state-test`: save at frame 1500, play 300, load, replay the same 300 with the same input; hash picture + audio | **Bit-identical** |
| Turbo audio | `--turbo-test`: half-frames, buffer taken every other frame; compare the step size at the half-buffer seams to the average step | Seams look like any other sample |
| Lag (game slowdown) | Record the CPU's PC when the frame interrupt fires; the most common PC is the game's wait loop; frames that land elsewhere are lag frames | Same rate as a reference core on the same input |
| Reference core | A **test-only** build of a known-good core (even a non-commercial one — it never ships) in a scratch directory, same harness, same input | Close agreement (GG: 18.5 % vs MAME's 17.4 % lag) |

Detecting lag with HALT does **not** work for games that poll a flag in a loop
(the Sonic games do); the PC-at-frame-interrupt method works for both.

## 6. Device benchmark

Pattern: [gg_bench.h](../gg_bench.h).
- Behind a `settings.h` flag that defaults to 0, plus a runtime trigger:
  **hold RIGHT at power-on.** Never SELECT — holding SELECT at power-on enters
  the bootloader.
- Load the core's slice yourself (the bench runs before `load_game_ram()`).
- **Print every 5 s, not once:** serial is USB CDC on the RP2350 and
  reconnects after boot, so a one-shot print is lost.
- Report: emulated frame avg and max (µs, out of 16 735), uncapped fps (hold
  SELECT while playing), game lag frames.
- GG result: avg 5.3 ms (31 %), worst 7.8 ms, ~188 fps uncapped (GBC ~94).
  The emulator is CPU-bound; frame time scales with clock.

## 7. Integrate

Work through this list; each line is a place GG had to touch.

- [ ] **`emu_core.h`:** add `EMU_SYS_<X>` + its SD folder; teach
      `emu_sys_from_path()` the extension.
- [ ] **Adapter `<sys>_core.h`:** every vtable entry. Semantics to keep:
  - `run_frame` — honour frame skip (draw every other frame) and call
    `fb_publish_frame()` only on drawn frames.
  - `set_frame_skip(on)` — turbo *and* battery save; for turbo audio switch to
    half-frames so the buffer played every other frame holds both.
  - `audio_render` = synthesis on + hand over `AUDIO_SAMPLES` (738) stereo
    samples (every core uses the same frame — the I2S drain paces core0, and
    738 keeps the panel lock); `audio_drain` = synthesis off, writes kept.
  - `uses_motion` — true only if the game reads the accelerometer itself.
  - Saves: same files and conventions as GB (`build_save_path_from_flash()`,
    which follows `emu_dir()`; LCD shut down around SD work and restarted
    unless `hold_sd_busy`; `FIL` and path buffers on the heap — these run from
    the in-game menu on a deep 8 KB stack). `.sav` only if the game used its
    cart RAM. Save-state header: the shared `save_state_header_t` with the
    core's own magic.
  - `session_end` frees what the session allocated; `clock_sync` NULL unless
    the cart has a clock.
  - Optional, NULL unless needed (GBA uses all three, gba_core.h):
    `audio_play` (play the frame on the DAC yourself instead of the loop's
    one-buffer `i2s_dma_write`: a queue for a core with slow frames),
    `ui_begin` / `ui_end` (the shell is about to draw its UI over the game:
    give it `lvgl_fb`, `lv_buf1` and `black_fb` back if the session took
    their memory).
  - Front-end-side video hand-off (GG: `gg_line_out`) in the core's code slice,
    with its palette cache going through `cgb_wash_rgb565()` so wash-out and
    night warmth apply.
  - A picture core1 has to build between scanlines (GBA: core1 draws the
    PPU's lines, scales them and flips its own frames) uses gpu.h's
    **external picture** (`fb_ext_t`, `fb_ext_begin` / `fb_ext_end`) instead of
    a frame hand-off: `render_loop` gives core1's loop to it while it's up
    and takes it back for SD work, freezes and the menu. It calls
    `crt_refresh_begin` / `crt_strobe` for the CRT backlight, and the frame
    view reads its frame through `view_row`. Worked example:
    [gba_video.h](../gba_video.h), [gba-emerald.md](gba-emerald.md) §17
    phase 3.
- [ ] **Linker:** `.game_core_<x>` at `__game_core_start__` and `.game_bss_<x>`
      at `__game_bss_start__` (`> RAM AT> FLASH` / `(NOLOAD) > RAM`), add both
      to the `MAX()`es, add the code section to the top-level `NOCROSSREFS(...)`
      (it is a syntax error inside `SECTIONS`). Export
      `__game_core_<x>_start/end/source__` and `__game_bss_<x>_start/end__`.
- [ ] **CMake:** the vendored and `cores/<sys>/` `.c` files.
- [ ] **main.c:** the core in `emu_select_core()`; a session branch after
      `restart_rom:` (fresh load vs Restart Game, which keeps cart RAM;
      re-assert frame skip on a restart in turbo / battery save).
- [ ] **Audit every use of the previous cores' state** reachable while the new
      core runs (`grep -n "&gb\b\|\bgb\.[a-z]"` across the front end). The cores'
      state slices share addresses: front-end code touching `gb` during a GG game
      reads or corrupts GG's state. Route it through the vtable or guard it with
      `g_emu_sys`.
- [ ] **Picker:** the scan in `rom_prefetch_run()` (sd.h) — accept the
      extension and scan the system's folder. One combined alphabetical list
      (decided; no tabs).
- [ ] **Archive:** add the system's folder + `Archive` sub-folder to
      `arc_games` (archive.h) and its extension to the archive/home routing.
- [ ] **Photos:** the extension in the ROM-name list (photo_viewer.h).
- [ ] **Menu:** hide rows that only mean something on other systems (Color
      Palette is gated on `g_emu_sys == EMU_SYS_GB`); recount `IG_MENU_MAX`
      only if a row is added (exact count).

## 8. Verify

**On the build:**
- `arm-none-eabi-objdump -h build/RP2350_GBC.elf | grep -E "game|bss|heap"`:
  **`.bss` must start exactly at `__game_ram_end__`.** The RAM region's cursor
  follows the *last* section placed, which is the last core's (smaller) state
  slice — `.tbss` and `.bss` carry explicit addresses for this; check it
  every time a slice is added.
- Region size before/after (`__game_ram_end__ - __game_ram_start__`).
- `tools/core_dev/region_scan.py build/RP2350_GBC.elf`: the entry veneers
  should be the known ones plus the new core's, called only from its adapter.
- For refactors that must not change behaviour:
  `tools/core_dev/fn_compare.py before.elf after.elf --diff` — every remaining
  difference should be an inlining or layout choice you can explain.

**On the device (new system):** launch from the picker; sound on speaker,
headphones and BT; turbo on/off (continuous sped-up audio); battery save
on/off (silent, sound back on exit — with the volume knob low too); save and
load a state; Restart Game; screenshot; CRT modes; Exit & Save then START =
Resume; power off mid-game then boot holding START; a game with a battery save
(`.sav`); Archive the game and restore it.

**On the device (GB regression):** a GB/GBC game with save, load state, turbo,
battery save, power-off save; a Gen 2 game (RTC); **GB → new system → GB in one
session** (the slice swap).

## 9. Paperwork

- [NOTICE.md](../NOTICE.md) table row; vendoring README; roadmap status.
- Campaign: the "Plays" row of
  [comparison-table.md](campaign/comparison-table.md) and the trademark
  footer/rules in [campaign/README.md](campaign/README.md) (name the system
  only to state compatibility; no characters or screenshots of its games).

---

## Gotchas we actually hit (Game Gear, Nov 2026)

| Symptom | Cause | Fix / rule |
|---|---|---|
| Background tiles scrambled, sprites fine | Upstream's `-DLSB_FIRST` not carried over → name-table bytes swapped | Copy every upstream `-D` into `shared.h` |
| `.bss` inside the game region | Linker region cursor continues from the last-placed (smaller) overlay section | Explicit addresses on `.tbss` / `.bss`; check `objdump -h` |
| `ld: syntax error` | `NOCROSSREFS` inside `SECTIONS` | Top-level command, end of the script |
| New core's slice came out empty, GB's doubled (GBA, Nov 2026) | GB's patterns `*(.game_core_gb*)` also matched `.game_core_gba.*` | Patterns are `.name .name.*`, never `.name*`; check `objdump -h` after adding a slice |
| `junk at end of line` in the assembler | Section macro stringified `void name` | Return type outside the macro: `void Z80_HOT(name)(...)` |
| Save state replay diverged after N frames | Load reset the CPU's cycle carry (`run_end = cyc`) | Restore it from the file |
| Possible hang after reset / state load | `render_reset()` cleared the tile index but not the "slot used" flags | Clear the used flags too (vendored fix) |
| Restart Game would wipe the battery save | `sms_reset()` cleared cart RAM | Clear only on ROM load |
| PSG clicks | DC offset from parked channels | DC blocker |
| Archive lost a folder | `archive_mask` was 8 bits; NES/Archive is bit 8 | Widen the mask with the folder list |
| Harness build blocked by a privacy hook | parent-directory include path inside an inline heredoc | Write files with the editor; pass `-I` for the core dir |
| Exit & Save hung in the picker (watchdog, `HANG stage=DISPATCH`); plain Exit fine | `save_battery` returned early with no cart RAM, so it never restarted the LCD the held auto-state + backdrop had shut down | Every save call with `hold_sd_busy` false leaves the LCD **running**, even when it writes nothing |
| Lag counter said 100 % | Game polls instead of HALTing | PC-at-frame-interrupt method |
| "Slowdown" in Sonic | The game's own lag frames (reference core agrees) | Measure before "fixing" |
| CPU 0.4 % short per frame | 227 vs the hardware's 228 cycles/line | Use hardware figures |
| Bench trigger rebooted into the bootloader | SELECT held at power-on | RIGHT |
| Bench numbers missing | USB CDC reconnects after boot | Print periodically |
| Shell commands misbehaving (zsh) | `$VAR` lists don't word-split; `==` in strings | `${=VAR}` or literal lists; avoid `==` |
| A privacy hook blocked a command | `../../`-style include strings in an inline script resolved outside the project | Put scripts in files, pass paths as arguments |

Not caused by the core, but found on the way and fixed in the shared audio
code: leaving battery save could leave audio muted because the **volume pot is
powered by the same LDO the mode cuts** — use `audio_volume_resync()` after any
audio-rail rise; and Battery Saving keeps the DAC **off** for every core
(decided: power is the point).

---

## Next systems — starting notes

**Master System** (DONE 2026-11-10, HW-validated; roadmap §9 Phase 3a/3b):
- `sms_core` in gg_core.h = the GG core with `game_gear=false`, sharing its code
  slice. Only the picture (`sms_line_out` → indexed frames), PAUSE (= START)
  and the session start differ.
- **Any system wider than 160 uses the indexed-frame API in gpu.h** — this is
  what NES plugs into:
  `fb_idx_begin()` at session start (false = can't), per drawn frame
  `fb_idx_frame_begin(h)` on the first line → write `fb_idx_row(f, y)` bytes
  (`bank << 5 | colour`) and fill `f->lut[bank*32 ..]` → `fb_idx_publish()`
  after the frame; `fb_idx_end()` in `session_end`. 256 wide, ≤ 240 rows,
  ≤ 32 colours per bank, 8 banks per frame. Screenshots/backdrop follow
  automatically through `fb_view_*`.
- SMS-mode Game Gear games could now use the same path (not done).
- Test ROM: Sonic the Hedgehog (`.sms`, repo root, gitignored). Mid-frame
  palette banks not yet exercised (Labyrinth Zone's water line would).
- `tms.c` (SG-1000 / legacy TMS9918 modes) says "GPL v2" without "or later":
  resolve or rewrite before SG-1000 or MSX-conversion games.
- PAUSE is an NMI (`gg_set_input(..., pause)`); map it to START. Two buttons.
- Optional FM (YM2413, Japanese consoles): emu2413 is MIT if ever wanted.

**NES** (DONE 2026-11-10, HW-validated): `cores/nes/` + `nes_core.h`,
reference `ext/agnes/` (MIT), harness `tools/nes_host/`.
- The reference-core check paid off: run the pristine upstream core and ours
  with the same scripted input and diff the pictures frame by frame
  (ext/agnes/README.md). Differences left are explainable, not bugs.
- A per-dot reference core is ~8x too slow here: draw whole lines and stop the
  CPU only at the dots it can observe (sprite-0 hit, MMC3 clock, vblank).
- Check the slice for flash calls after building: a 64-bit division in
  `emit_sample` (44 100 calls/s) pulled `__aeabi_ldivmod` from flash.
- Core: audit before choosing. pico-infonesPlus (InfoNES) runs on RP2040/RP2350
  — check every file's licence, and expect to write the APU ourselves as with
  the PSG.
- Memory: 2 KB RAM + 2 KB VRAM + up to 8 KB CHR-RAM + mapper state fits the
  state slice easily; mapper code is the code-slice risk.
- Saves: `.sav` = PRG-RAM for battery carts; states as for GG.
- **Test gate** (added 2026-11-11 after an SMB3 hang): `tools/nes_host/run_tests.sh`
  runs nestest, blargg's test ROMs and Holy Mapperel from NES/tests plus a
  state check on every game. Run it after ANY change to cores/nes; a hang
  report gets a host repro first (`nes_host <rom> --script`: input + RAM pokes).
  Do the same for the next core: find its CPU log test and test-ROM set first.
- **Code-slice budget bites through inlining**, not features: always-inline
  I/O paths copied into 256 opcode cases took the CPU from 22 to 40 KB. Inline
  only the ROM/RAM fast path, put I/O out of line, and put rare code (the
  unofficial opcodes, MMC5 / FME-7 bank logic) in flash -- check
  `arm-none-eabi-objdump -h` against the GB slice after every core change.
- Never change `nes_state_t`'s size (a `_Static_assert` guards it): old save
  states must keep loading. New mapper state goes in `nes_x`, saved only for
  those mappers.

---

## Game Gear file map (the worked example)

| File | What |
|---|---|
| [emu_core.h](../emu_core.h) | `EMU_SYS_GG`, `"GG"` folder, `.gg` extension, the vtable entries GG added |
| [gg_core.h](../gg_core.h) | The adapter: video hand-off, input map, frame skip, audio modes, `.sav`, states, session start |
| [cores/gg/gg_api.h](../cores/gg/gg_api.h) | C API the adapter calls |
| [cores/gg/gg_system.c](../cores/gg/gg_system.c) | Glue: globals, CPU shim, palette, tile cache placement, reset, turbo audio, cart RAM, states |
| [cores/gg/gg_psg.c](../cores/gg/gg_psg.c) | Our SN76489 |
| [ext/smsplus/](../ext/smsplus) | Vendored SMS Plus VDP / renderer / memory map (+ README) |
| [ext/z80/](../ext/z80) | Our Z80 (superzazu/z80, MIT, modified) |
| [gg_bench.h](../gg_bench.h) | Device benchmark |
| [tools/gg_host/](../tools/gg_host) | PC harness |
| [tools/core_dev/](../tools/core_dev) | `fn_compare.py`, `region_scan.py`, `ppm_sheet.py` |
| [linker_custom.ld](../linker_custom.ld) | `.game_core_gg` / `.game_bss_gg`, `NOCROSSREFS`, explicit `.tbss`/`.bss` |

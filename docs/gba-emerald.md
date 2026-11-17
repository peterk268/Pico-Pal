# Pokémon Emerald on the Pico Pal: parked plan

Written 2026-11-11. **ACTIVE again since 2026-11-17 (chosen over SNES).** E0 is
done (see §6); E1 is next. Companion doc: `docs/gba-dumping.md` (cartridge
side, phases P0–P3).

---

## 0. Decisions already made (don't relitigate)

- **Pokémon Emerald only.** No general GBA emulator.
- **Yoshi's Island (Super Mario Advance 3) dropped.** No decompilation exists,
  so it could only run through a full GBA emulator, and it's a CPU-heavy game.
  The user may revisit it through a future SNES core instead.
- **As legal as possible.** The firmware ships **no Nintendo-derived code or
  data**. Every byte of the game comes from the user's own ROM file or their own
  cartridge. That rules out shipping a build of the pret decompilation (see §1).
- **Everything happens on the Pico Pal.** No PC step for the user.
- **PSRAM-first storage.** Put as much of the ROM data as fits in PSRAM. Code
  stays in flash (house rule: no executing from PSRAM).
- **Play Cartridge for a real Emerald cart is wanted**, as well as a ROM file on
  SD.

---

## 1. Prior art: mattdeeds/pokeemerald-rp2350

https://github.com/mattdeeds/pokeemerald-rp2350 (Show HN, 2026-08-06)

- **What it is:** a **source port**. It compiles the pret pokeemerald
  decompilation (C) for Cortex-M33. It never reads a `.gba`. The README says no
  ROM is needed.
- **Hardware:** WeAct RP2350B, 16 MB QSPI flash (a hard minimum), 252 MHz,
  1.15 V. PSRAM unused.
- **Size:** the README says the image is 11.7 MB. PORTING.md's section sizes add
  up to 13.3 MB:

  | Section | Size |
  |---|---|
  | Code (`.text`) | 1.97 MB |
  | Graphics, maps, tables (`.rodata`) | 9.58 MB |
  | Event scripts | 1.06 MB |
  | Music and samples | 0.68 MB |

  The whole image runs in place from flash.
- **SRAM:** about 378 KB, covering EWRAM 250 KB, IWRAM 30 KB, VRAM 96 KB and
  palette/OAM 2 KB.
- **Cores:**
  - Core0 runs the game logic, about 0.3 ms per frame.
  - Core1 runs a software PPU into a full 240×160 RGB565 frame, about 12 ms per
    frame typical. The OBJ-window intro cinematic takes 20–25 ms.
- **Output:** 640×480p60 over HSTX.
- **Audio:** m4a rewritten in C, 13440 Hz over I2S. Mixing is tied to the frame
  rate.
- **Saves:** 128 KB in the last flash sectors, using `flash_safe_execute`.
- **Gaps:**
  - The cartridge clock is dead (time reads zero).
  - DPCM and reverse instruments are stubbed out.
  - No link, RFU or multiboot.
  - Mystery Gift download doesn't work.
- **Licence:** the `rp2350/` directory is **MIT**. The rest is the pret
  decompilation, which carries **no licence**. That second part is why we don't
  ship it: it is a reconstruction of Nintendo's code. Projects like Ship of
  Harkinian do ship decomp code and pull assets from the ROM, but that model has
  drawn DMCA takedowns.

**Reusable for us (MIT):**
- `rp2350/ppu.c`: modes 0–4, affine, sprites, windows, blending. Per-scanline
  window masks, 8-pixel tile spans.
- `rp2350/bios.c`: SWI HLE (CpuSet, LZ77UnComp, BgAffineSet, Div, Sqrt…). It has
  a known ObjAffineSet stride bug that was fixed by hand.

**Not reusable:** their m4a C rewrite (`rp2350/m4a_1.c`). It is derived from
Nintendo's SDK sound engine, so we'd recompile the ROM's own m4a instead.

---

## 2. The approach: on-device static recompile of the user's ROM (the `.pp` file)

### What the firmware ships
1. **The recompiler**: GBA ARM/Thumb (ARMv4T) to Cortex-M33 Thumb-2.
2. **An Emerald "recipe"**: addresses and flags only, no code or data. It lists:
   - every function entry and whether it's ARM or Thumb,
   - jump-table targets,
   - code that the game copies into IWRAM, with its ROM source range,
   - the functions to replace with HLE (BIOS calls).

   It is built once on a PC, using the decomp's symbol map as a guide. Function
   addresses are facts about the ROM, not expression. (Not legal advice;
   confirm before shipping.)
3. **Our own runtime**: `ppu.c`, `bios.c`, the GBA I/O emulation, saves and the
   clock.

### What happens on the Pico Pal
1. **The user provides the ROM**, either as a `.gba` on SD or a dump of their own
   cart (§4).
2. **Verify the ROM.** SHA1 must equal clean US Emerald. Anything else is refused.
   Recipes for other regions can be added later.
3. **First launch only:** recompile using the recipe, then write the native code
   into a **reserved flash slot**. Also write it to SD as a `.pp` so the slot can
   be reinstalled. Estimate: 1–2 minutes behind a progress bar. One-time flash
   writes are fine for wear.
4. **Every launch:** check the slot against the `.pp` hash. Load the ROM data into
   PSRAM, about 7.5 MB at the SD limit of about 2.4 MB/s, so about 3 s. Then
   jump into the translated code.

### Why this is tractable when a general GBA recompiler isn't
The hard part of static recompilation is finding all the code: indirect jumps,
jump tables, code copied to RAM. Here it is solved **once, offline, for one known
ROM**, and shipped as the recipe. The device only does a mechanical
per-instruction translation. Old (ARMv4T) Thumb code maps almost one-to-one onto
Thumb-2, and it uses mostly r0–r7, which leaves host r8–r12 free as scratch.

### Translation costs to design around
- **Every load and store needs GBA address translation.** The GBA's regions
  (EWRAM 0x02, IWRAM 0x03, I/O 0x04, VRAM 0x06, ROM 0x08, save 0x0E) don't exist
  at those addresses on the RP2350. That means a top-byte table lookup of about
  3–5 instructions per access, and I/O writes call a handler. This is the main
  runtime overhead.
- **The guest stack lives in IWRAM.** SP holds a GBA address, so it has to be
  mapped too.
- **ARM to Thumb interworking.** The M33 has no ARM state, so ARM-mode guest code
  (m4a mixer, IRQ handler) is translated to Thumb-2. BX/BLX targets go through
  the recipe's dispatch table.
- **PC-relative literal loads and branches** must be relocated.
- **Interrupts** (VBlank, HBlank, timers, DMA) are taken at block boundaries.
  Emerald is frame-driven through VBlankIntrWait.
- **Mid-frame effects:** HBlank IRQ and HBlank DMA effects (battle intros,
  weather) need per-scanline register capture for the frame-at-once PPU.

### Performance estimate (unmeasured)
- **Game logic:** native is 0.3 ms per frame. Recompiled, maybe 5–10× slower,
  so 1.5–3 ms.
- **PPU:** about 12 ms at 252 MHz, so about 9 ms at our 340 MHz.
- **m4a mixing:** about 1–2 ms.
- **Total:** about 12–14 ms of a 16.7 ms frame, so it **could all run on core0**
  and leave core1 on scanout. That sidesteps the "core1 is busy" problem.
- The intro cinematic will probably drop frames.

### Storage budget

| Item | Size |
|---|---|
| Flash total | 16 MB |
| Firmware | ~4.5 MB |
| **Free flash** | **~11.5 MB** |
| PSRAM free while the game runs | ~7.5 MB |
| Translated code (estimate from E0: guest Thumb is 1.69 MB; a native M33 compile of the same C is 1.68 MB, before address-translation bloat) | ~3–5 MB |
| ROM content, trailing 0xFF and two internal 0x00 gaps dropped (E0, measured) | 12.66 MB |
| of which non-code data (E0, measured) | 10.76 MB |

- **Layout:** PSRAM holds the first ~7.5 MB of ROM data. Flash holds the code and
  the overflow. The ROM-address mapping is a single compare to pick the PSRAM or
  flash base.
- Both PSRAM and flash sit behind the shared QMI cache. ROM data is only touched
  when the game copies or decompresses it into VRAM/EWRAM, or reads scripts, so
  it is not on the hot path.
- **SRAM:** games mode has about 337 KB of heap, against the 378 KB Emerald
  needs. Move EWRAM (256 KB) to PSRAM. The game logic is light enough to take
  it. VRAM, palette, OAM and IWRAM stay in SRAM.
- **Display:** 240×160 into the native 320 output mode.
- **Idea (2026-11-14): fill the whole 320×288 output natively.** Because we run
  recompiled native code rather than emulating, we can patch the game itself to
  draw a bigger view. The alternative is letterboxing 240×160, which leaves
  about 58% of the screen black. The overworld would show **20×18 tiles instead
  of 15×10**, or 2.4× the map. The patches ship as part of the recipe (address +
  replacement, like an IPS patch), so the legal model doesn't change. Open
  questions:
  - GBA text BGs wrap at 256 px (32 tiles), and 320×288 overflows them in
    **both** directions. That means switching to 512×512 BG maps (screen size
    3), which triples BG VRAM per layer. The overworld's metatile streaming into
    the BG ring buffer, the camera bounds and the sprite culling all assume a
    240×160 viewport, so all of them need patching.
  - The view becomes much taller: 10:9 instead of 3:2. The overworld is fine,
    because maps have border metatiles. Menus, battles and the bag are drawn for
    240×160. Centre them on a backdrop at first, and widen them one by one
    later. Battles could instead be scaled up 1.33× to 320×213. The width
    sets that limit: 320 / 240 = 1.33.
  - The PPU has **2.4× the pixels** (92,160 vs 38,400). Scaling the reference's
    ~12 ms at 252 MHz gives ~9 ms at 340 MHz for 240×160, and about **21 ms for
    320×288**. That's well over the 16.7 ms frame budget on core1. It needs a
    faster PPU, or rendering split across cores. One fallback is 320×288 for the
    overworld (mostly 2 BG layers + sprites, the cheap case) and 240×160 for
    heavy scenes.
  - Frame memory: a 320×288 RGB565 frame is 180 KB. GBA blending produces
    arbitrary 15-bit colours, so the 8-bit indexed path SMS/NES use doesn't
    apply. **It fits in SRAM.** Emerald doesn't run the GB core, so the 103 KB
    game-RAM block is donated, giving about 432 KB of heap. (The full 520 KB
    isn't available; firmware statics, stacks and scanvideo/audio buffers keep
    about 88 KB.) Native code doesn't remove the GBA RAM itself, because that's
    the game's own memory. With EWRAM in PSRAM:
    VRAM ~102 (96 + extra 512×512 screenblocks) + IWRAM/pal/OAM 34 + frame 180
    = **~316 KB**, which leaves about 115 KB. Only **one** frame fits; double
    buffering would need about 496 KB. So the renderer has to stay ahead of the
    scanout on a single buffer to avoid tearing.
  - **Hot code in SRAM.** Spend part of the ~115 KB spare on the hottest
    functions. The GB core already does this with `.game_code`. It matters more
    here, because EWRAM and ROM data in PSRAM share the 16 KB QMI/XIP cache with
    flash code, and the two evict each other. Candidates, in order:
    1. The PPU's scanline and sprite inner loops on core1. These decide whether
       320×288 makes 16.7 ms.
    2. The m4a mixer.
    3. LZ77/CpuSet/memcpy helpers.
    4. The hottest recompiled game functions.
    Pick them by profiling the `tools/gba_host` build, not by guessing. Budget
    about 32–64 KB, which leaves headroom for line buffers and audio.
  - Do it after E4: get a correct 240×160 game first, then widen it.

Recompressing the ROM won't help much: most Emerald graphics are already LZ77.

---

## 3. GBA hardware still to emulate

- DMA (immediate, VBlank, HBlank, sound FIFO).
- Timers.
- IRQ controller.
- Key input.
- DirectSound FIFO plus PSG channels, resampled into our I2S path. Pace it with
  the existing 738-samples-per-frame scheme.
- The flash save chip's command protocol at 0x0E000000 (128 KB, Macronix or
  Sanyo IDs).
- The **S-3511 RTC** behind the cart GPIO port (ROM 0x080000C4/C6/C8).
  - Emulate it from **our** RTC as a metronome, the same model as
    `docs/cart-saves-rtc.md`.
  - Never jam absolute time.
  - The register values belong to the game and its save.
  - This gives a working in-game clock (berries, tides) even when the real
    cart's clock battery is dead. The source port can't do that.

---

## 4. Play Cartridge with a real Emerald cart

Same shape as GB Play Cartridge (`cart_app.h`, `cart_run_job`), with no
parallel layer. It depends on `docs/gba-dumping.md`, which waits on **real v6
hardware** passing P0.

1. **Probe.** The GBA header says game code `BPEE`. Look the cart up in
   `/settings/carts.bin`.
2. **First time:**
   - P1 dump, ~16 MB at an estimated 0.5–1 MB/s, so about 15–30 s.
   - SHA1 check.
   - §2 recompile.
   - One progress screen covers all of it.
3. **Each launch:**
   - P2 save read (128 KB flash chip).
   - P3 clock read, read-only. Never write the cart clock.
   - Load the data into PSRAM and play.
4. **Write-back on every save path** (switch-off, sleep, low battery). This is
   P2b, writing the cart's flash chip. Skip the write when the save CRC is
   unchanged, as GB does.

Running straight off the cart isn't possible. The cart bus goes through the ESP
at dump speeds, far too slow to execute from, so the one-time dump is required.

The ROM-file path and the cartridge path meet at the SHA1 check. After that
they're identical.

---

## 5. Phases when this is picked back up

The emulation track can start any time on a PC. The cartridge track waits for v6.

| Phase | Work | Gate |
|---|---|---|
| E0 | Measure: build pokeemerald-rp2350 and the pret decomp, then record the section sizes and the used ROM extent (where the trailing padding starts) | Real numbers for §2's storage table. **DONE 2026-11-17 (§6)** |
| E1 | Recipe generator on PC: decomp symbol map to function/mode/jump-table/IWRAM-copy list for the US Emerald SHA1 | Covers every executed PC in a reference-emulator trace. **Built 2026-11-17 (§8); PASS on scripted traces, needs human-played traces (battle etc.)** |
| E2 | Host prototype `tools/gba_host` (like `tools/gg_host`): recompiler + I/O + `ppu.c` + `bios.c`, headless screenshots/WAV | Title, intro, overworld and a battle match a reference emulator |
| E3 | Device recompile-to-flash-slot + `.pp` on SD + PSRAM loader | Boots to the title on hardware |
| E4 | Full game on device: saves (flash protocol to SD `.sav`), RTC from our clock, audio | Save/reload round-trip; berries grow |
| C1 | Play Cartridge integration (needs `gba-dumping.md` P1/P2/P3 done) | Dump to SHA1 match to play to write-back verified on a different-content test |

**ROM provided 2026-11-17:** `Pokemon - Emerald Version.gba` in the repo root
(gitignored). SHA1 `f3ae088181bf583e55daf962a92bb46f4f1d07b7`, which is clean
US Emerald (`BPEE`, the same hash as pret's `rom.sha1`).

---

## 6. E0 results (measured 2026-11-17)

### Reference builds (local only, never committed)
Everything lives in `GBA/ref/` (gitignored):

| Tree | Build | Result |
|---|---|---|
| `agbcc/` | `sh build.sh` from the tree root, then `sh install.sh <abs path to pokeemerald>` | agbcc, old_agbcc, agbcc_arm, libgcc.a, libc.a |
| `pokeemerald/` (pret) | `make tools` then `make compare` | **`pokeemerald.gba: OK`** (byte-identical to the user's ROM) |
| `pokeemerald-rp2350/` | `make tools`, `make -k modern` (assets only), `rp2350/gen_sound_assets.sh`, `rp2350/build_objs.sh`, cmake + `ninja emerald` | `emerald.elf` / 12.3 MB `.bin` |

macOS build gotchas:
- Put `/opt/homebrew/bin` first in PATH. The `/usr/local` libpng and
  pkg-config are x86_64 and fail to link on arm64. Homebrew's arm64 `libpng` and
  `pkgconf` are installed.
- System `arm-none-eabi` 13.2 is enough for pret. Use
  `~/.pico-sdk/toolchain/14_2_Rel1` for the rp2350 port, with
  `PICO_SDK_PATH=~/.pico-sdk/sdk/2.2.0`.
- The rp2350 fork's own GBA `make modern` fails on `main.c`
  (`WasmRunFrame` is undeclared, and GCC 14 makes that an error). Use `make -k`;
  the assets are all generated anyway.
- `midi.cfg` is missing `.mid` on the `mus_rg_encounter_gym_leader` key, so
  `gen_sound_assets.sh` skips it. Run `mid2agb` by hand with
  `-E -R50 -G_rg_encounter_boy -V090`.
- Don't flash that `emerald.uf2` to a Pico Pal. It's built for a WeAct
  RP2350B with HSTX video.

### ROM layout (from the matching `pokeemerald.elf`)

| Section | GBA address | Size |
|---|---|---|
| `.text` (Thumb + ARM code, literal pools) | 0x08000000 | 1,947,260 |
| `script_data` | 0x081DB67C | 1,062,644 |
| `lib_text` | 0x082DED70 | 42,944 |
| `.rodata` | 0x082E9530 | 6,368,012 |
| `song_data` | 0x088FC03C | 684,052 |
| `lib_rodata` | 0x089A3050 | 1,056 |
| `multiboot_data` | 0x089A3470 | 191,700 |
| *zero gap* | 0x089D2144 | *1,236,668* |
| `anim_mon_front_pic_data` | 0x08B00000 | 625,448 |
| *zero gap* | 0x08B98B28 | *423,128* |
| `gfx_data` | 0x08C00000 | 2,346,852 |
| *trailing 0xFF* | 0x08E3CF64 | *1,843,356* |

- **The used extent ends at 0x08E3CF64 (14.24 MB).** Dropping the two 0x00
  gaps leaves **12.66 MB of real content**. Of that, 10.76 MB is non-code
  data. The loader can map these gaps to a shared zero page, and the
  ROM-address mapping then needs a 3-way range check.
- **Code:** 15,856 typed functions, all in ROM, none linked at RAM addresses.
  - By mapping symbols, **1.69 MB is Thumb, only 4.2 KB is ARM** (16 regions:
    m4a `SoundMainRAM_*`, the SIO32/RFU interrupt code). 298 KB of `.text` is
    literal pools or data.
  - ARM translation is a tiny corner of the work.
  - Code copied to RAM, such as `SoundMainRAM` into IWRAM, is copied from ROM at
    runtime. The recipe has to list those source ranges explicitly, because
    nothing is linked at RAM addresses.
- **The recipe is small:** about 16k entries at about 4 B each is about 64 KB,
  plus jump tables.
- **Game RAM (GBA build):** EWRAM 249,700 B and IWRAM 30,892 B.
- **The native M33 source port, for comparison:** `.text` 1.68 MB (game plus
  SDK plus PPU), `.rodata` 10.05 MB. EWRAM 256 KB and IWRAM 31.7 KB fill SRAM
  completely; the WeAct board has none spare.

### Storage verdict
ROM data is 10.76 MB, plus about 3–5 MB of translated code, which comes to
about 14–16 MB. Against that we have about 7.5 MB of PSRAM plus about 11.5 MB of
free flash. **It fits**, with about 3.3 MB of data overflowing into flash
beside the code.

---

## 7. Other Emerald ports (survey 2026-11-17)

| Project | Approach | Licence | Takeaway for us |
|---|---|---|---|
| [mstan/EmeraldRecomp](https://github.com/mstan/EmeraldRecomp) + [gbarecomp](https://github.com/mstan/gbarecomp) | **Static recomp** of the ROM's ARM/Thumb into C++ on PC (Win/Linux/Android). Symbol metadata `variants/emerald/symbols/emerald_usa.toml` (from pret). The user supplies the ROM and the **real BIOS** (BIOS is recompiled, not HLE'd). Unresolved PCs fall back to an interpreter, then an sljit JIT. `GBARECOMP_STRICT_STATIC=1` fails on the first missed PC. SHA1-gated. AI-assisted (R.A.I.D. community). | PolyForm **Noncommercial** | Closest to §2, but PC-side and not a model for an MCU (C++, JIT, recompiles the BIOS). **Ideas to take:** a strict mode for the E1 gate, and an interpreter fallback for a missed PC instead of a crash. **Code not reusable** if the Pico Pal is sold. |
| [ZallaxDev/emerald-3ds](https://github.com/ZallaxDev/emerald-3ds) | Decomp **source port** (ARM11, Citro3D GPU compositor at 400×240, voxel 3D option). The release ships `emerald3ds.recipe`, not data. A builder makes `emerald3ds.pak` from the user's ROM with ops C (copy ROM range), F (fill), Z (LZ77), R (record remap), L (literal, capped), V (voxel). `tools/release_audit.py --rom` proves the literal pool contains no run of ROM bytes. Supports BPEE/BPES/BPEF/BPEI/BPED/(BPEJ). | CC BY-NC-SA 4.0 | Ships compiled decomp code, so it's not our legal model for code. **Its recipe audit is worth copying:** add a CI check that our recipe and patches contain no ROM byte runs. SD writes on the render thread cost 50–500 ms on hardware, so logging is threaded. |
| [psspssr/pokeemerald-3Ds-dualscreen-thor](https://github.com/psspssr/pokeemerald-3Ds-dualscreen-thor) | The emerald-3ds source plus an Android shim (GLES 3.0 emulating Citro3D, AAudio) for the **AYN Thor**. armv7 only. | MIT shim, CC BY-NC-SA origin | Untested on a real Thor. Its README says the APK includes "matching game data", which is legally murky. Nothing for us. |
| [Goldoire/pokeemerald-dualscreen](https://github.com/Goldoire/pokeemerald-dualscreen) | Decomp source port for dual-screen Android (Thor). The user picks a ROM on first launch (SHA1 f3ae0881…) and it "restores the game data once". | (not read) | Same SHA1 gate as ours. Nothing new. |

None of them is an on-device recompiler, so §2's approach is still novel. All
of them gate on the same SHA1.

---

## 8. E1: the recipe and its gate (built 2026-11-17)

Everything is in `tools/gba_recipe/` and uses the Python standard library only.
`out/` is gitignored.

| File | What it does |
|---|---|
| `gen_recipe.py` | ROM (SHA1-checked) + pret ELF → `out/emerald_usa.recipe` (shippable, 98 KB) + `out/emerald_usa.txt` (report with names, dev only). Also runs the audit. |
| `check_trace.py` | The gate: checks merged mGBA traces against the recipe. |
| `armv4t.py`, `elf32.py` | ARMv4T control-flow classifier; minimal ELF32 reader. |
| `run_gate.sh` | One command: regenerate, rerun the scripted traces, check every trace in `out/traces/`. |
| `trace/build_tracer.sh` | Clones mGBA 0.10.5 into `GBA/ref/mgba`, applies `mgba-0.10.5-pptrace.patch` + `pp_trace.h`, builds the Qt app + libmgba + `out/pp_trace_run`. |
| `trace/play_traced.sh` | Plays Emerald in the patched Qt mGBA. Quitting normally writes a trace to `out/traces/`. |
| `trace/*.script` | Headless input scripts (`smoke`: intro to title; `newgame`: Birch, naming, truck, save, menus, wander). |

**Input.** The pret ELF has to be relinked with `--emit-relocs` so that every
code address stored in data is visible:
`make -W ld_script.ld compare "LDFLAGS=-Map <abs>/pokeemerald.map --emit-relocs"`.
It still produces `pokeemerald.gba: OK`.

**Recipe v1 sections.** All lists are sorted and stored as LEB128 deltas of
`addr|thumb`:
- `CODE`: 26,665 ARM/Thumb ranges, taken from the `$a`/`$t`/`$d` mapping
  symbols. The device translates them linearly, so it never decodes data as
  code. The linear sweep finds 0 undecodable instructions and 0 direct
  branches leaving code of their own mode.
- `FUNC`: 15,856 function entries.
- `FPTR`: 7,605 indirect-call targets, from the ABS32 relocations whose value is
  a code address.
- `JTAB`: 6,611 jump-table targets.
- `XMOD`: 19 code addresses the code computes for itself: `adr rN` + `bx rN`
  mode switches in m4a, `adr lr, IntrMain_RetAddr`, the GameCube-link state
  machine's `adr` + `mov pc`, and returns after ARM `mov lr, pc`.
- `HWEN`: the reset vector.
- `COPY`: copies to a fixed RAM address: IntrMain → IntrMain_Buffer and
  SoundMainRAM → SoundMainRAM_Buffer.
- `PICS`: position-independent routines copied to a RAM address chosen at
  runtime:
  - ReadFlash1, ReadFlash_Core and VerifyFlashSector_Core go into **stack
    buffers**;
  - IntrSIO32 goes into a caller-supplied struct, 0x960 bytes.

  On an indirect jump into RAM outside every COPY, the runtime **compares the
  RAM bytes with these** and runs the matching ROM translation. The checker
  does the same.
- `ZERO`: zero-filled ROM gaps, which the loader maps without storing them.

Return sites after a BL are derived on the device. 15,826 of the 16,553
indirect jumps are returns (agbcc returns with `pop {rN}; bx rN`). That leaves
**727 real indirect jumps**, and the trace verifies their targets.

**Audit (from emerald-3ds).** No 12-byte run of the recipe occurs anywhere in
the ROM. Low-entropy windows (≤ 4 distinct bytes) are skipped, because evenly
spaced entries give periodic deltas that match ROM tables by coincidence.

**Tracer.** `pp_trace.h` hooks mGBA's `ARMStep`/`ThumbStep`. It records:
- a bitmap of executed PCs per mode;
- every non-sequential edge;
- the 16 bytes at the target of each edge into RAM, used for the PIC match.

The headless runner also prints every DMA or CpuSet from ROM code into RAM.
That's how the IntrSIO32 copy was found.

**Gate status 2026-11-17: PASS** on the scripted traces (17.5k frames):
- 616 indirect jumps and 3,950 returns verified;
- 9 PIC copies matched;
- 7.1% of the code and 1,794 of 15,856 functions executed.

Bugs the gate caught on the way, all fixed:
- the Thumb bit missing on jump-table entries;
- the IntrSIO32 copy;
- stack-copied flash routines;
- `adr`-based mode switches;
- IRQ returns into a RAM copy.

**Still needed:** coverage of what the scripts can't reach, at least a wild
battle, a trainer battle, a Pokémon Center, the PC, a shop, Pokédex, party and
summary screens, evolution, and reloading a save.

**Decided 2026-11-17: the user does this coverage on real hardware**, reporting
as they play through. Playing the game through on the handheld is easier than
on a PC emulator. That makes two things **requirements for E2/E3**, not
nice-to-haves:
- **Miss fallback.** An indirect jump to an address the dispatch table doesn't
  know must not crash the game. Run that block in a small ARMv4T interpreter
  (slow but correct) until it returns to known code. This is gbarecomp's
  approach, minus its JIT.
- **Miss log.** Append every miss to `/emerald/misses.txt` on SD, with the
  source PC, the target and the mode. The user sends the file over, the fix goes
  into `gen_recipe.py`, and the next recipe has no fallback there.
  `tools/gba_host` should print the same lines, so the PC harness and the
  device report misses identically.

Optional at any time: play in `trace/play_traced.sh` (Cmd-Q to save the trace),
then `run_gate.sh --no-run`. That checks the same thing before hardware exists.

# Pokémon Emerald on the Pico Pal

Written 2026-11-11. Active 2026-11-17 to 2026-11-18 (chosen over SNES).
Parked 2026-11-18, **un-parked 2026-11-19**: start at §12, the current state.
Parked again after run 12 (§13 = the to-do list); **resumed 2026-11-21** with
the picture's scale (§14, run 13).
**Parked again 2026-11-21 after run 15:** start at §13, "Parked 2026-11-21:
next up".
**2026-11-27: the on-device translator (§18, run 40).** The first launch
makes the image from the user's ROM; `GBA/emerald.pp` is no longer needed.
Companion doc: `docs/gba-dumping.md` (cartridge side, phases P0–P3).
Legal position and how the game runs, in plain English:
[gba-emerald-legal.md](gba-emerald-legal.md).

---

## Parked (2026-11-18): read this first

**The user's reasons:**
- It wasn't converging on 60 fps fast enough to look worth it.
- He never liked the ROM being split between flash and PSRAM.
  - The split is structural, not a bug. The ROM's 12.5 MB of content plus
    4.4 MB of translated code doesn't fit in 8 MB of PSRAM. Flash (16 MB,
    one XIP window) also holds the ~4.5 MB firmware.
  - No layout on this hardware avoids the split. Any restart has to accept
    it, or move the cold ROM chunks to SD.

**Where it stopped.** It runs on hardware: new-game boot, blind, uncapped.

| | Run 1 | Run 3 (on HW) | After PPU pass 2 (model only) |
|---|---|---|---|
| Frame | ~72 ms (~13 fps) | ~31–34 ms (~30 fps) | not measured |
| PPU | ~57 ms | 21–27 ms | ~7–13 ms (2.2–4.4M M33 instructions) |
| Game | ~15 ms | ~10 ms (EWRAM still in PSRAM) | unchanged |

- **Run 3's output:** 8 ROM chunks in PSRAM and 6 in flash. SRAM was down to
  18 KB free once the machine was placed. The `chunks 0-F:` map was cut off by
  the 400-byte info buffer (now 1 KB).
- **The PPU model column** comes from `tools/gba_host/ppu_m33` (below). It
  matched run 3 within ~10%, but it was never confirmed on hardware.
- **To reach 60 fps, still to do:**
  - move the PPU to core1, so a frame costs max(PPU, game) instead of the sum;
    this needs per-line register capture;
  - speed up the game side (EWRAM split into SRAM; flash XIP-cache contention);
  - build the on-device translator, the real app, the sound output path and
    saves.
- **Estimate:** weeks, not days. Every step is shown bit-exact on the PC
  before it goes to hardware.

**Where the work is:**
- **Committed (branch v5, up to `084ddf9`):** phases E0–E3 up to the first
  on-device test, i.e. the recipe generator, interpreter, recompiler, runtime,
  `.pp` image and host tools.
- **In the git stash `gba-emerald PARKED 2026-11-18`** (`git stash list`):
  everything after that commit.
  - The bench run-3 fixes: `gba_memory_t` split, states v3, largest-first ROM
    chunk placement, `GBA_HOT` PPU in SRAM, display buffers freed.
  - **PPU passes 1 and 2:** pixel-identical, about 3× fewer M33 instructions
    than run 3. Details in "PPU pass 1" and "PPU pass 2" below.
  - **The every-frame PPU gate:** `tools/gba_host/ppu_frames.sha1`, plus
    `--fbhash` and `--ppu-time` in gba_host, checked by `run_tests.sh`.
  - **The M33 cost model `tools/gba_host/ppu_m33/`:** gba_ppu.c built for the
    M33 and run in Unicorn on `dump` snapshots. It counts instructions per
    function.
  - `GBA_BENCH` stays 0 in the working tree; the stash holds `gba_bench.h`'s
    changes, not the flag.
- **To resume:** `git stash apply` that entry onto v5. Then run
  `tools/gba_host/run_tests.sh`, which must print ALL PASS (it did at
  parking). Next step: confirm the pass-2 PPU on hardware, then core1.
- **On the device:** the bench wrote the `.pp` image and the ROM chunks into
  flash from 0x104C0000 up. Nothing reads them in normal builds; the Game Boy
  loader (4 MB offset) rewrites its own area on every launch.

**Lessons worth keeping (they apply to any future core):**
- **Bench with the RAM a game session gets.** Run 1 left everything in PSRAM
  and was ~2× slower for that alone.
- **Host timings mislead for the M33.** Use the Unicorn instruction model
  (`ppu_m33/run.sh`); it tracked the device at ~0.8 IPC.
- **Emerald leaves no-op state switched on, and a renderer that trusts it
  pays per pixel:**
  - BLDCNT mode 1 with no targets;
  - a full-screen WIN0 enabling every layer;
  - the BG mosaic bit with a 1-pixel size;
  - 128 OAM entries parked at y=160 instead of disabled.
- **A state hash that skips the frame buffer doesn't test the PPU.** Gate the
  pixels directly.

**Not the reason, but for the record:** mattdeeds/pokeemerald-rp2350 hits
60 fps because it compiles the decompilation natively:
- game logic takes ~0.3 ms;
- all GBA RAM sits in SRAM;
- nothing simulates the hardware;
- its PPU runs on core1, after a 45× optimization pass.

The "ship nothing Nintendo-derived" rule (§0) is what made our route this
much harder.

---

## 0. Decisions already made (don't relitigate)

- **Pokémon Emerald only.** No general GBA emulator.
- **Yoshi's Island (Super Mario Advance 3) dropped.** No decompilation exists,
  so it could only run through a full GBA emulator, and it's a CPU-heavy game.
  The user may revisit it through a future SNES core instead.
- **As legal as possible.** The firmware ships **no Nintendo-derived code or
  data**. Every byte of the game comes from the user's own ROM file or their own
  cartridge. That rules out shipping a build of the pret decompilation (see §1).
  The full reasoning: [gba-emerald-legal.md](gba-emerald-legal.md).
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
   addresses are facts about the ROM, not expression. (Not legal advice; see
   [gba-emerald-legal.md](gba-emerald-legal.md).)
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
| Firmware | ~4.5 MB (v6 with the BT stack; of it, the embedded ESP32 image `esp-link.bin` is ~1.5 MB). The old 2.69 MB `.bin` predates BT |
| **Free flash** | **~11.25 MB** with the Emerald slot at 4.75 MB (0x104C0000) |
| PSRAM free while the game runs | ~7.5 MB |
| Translated code (estimate from E0: guest Thumb is 1.69 MB; a native M33 compile of the same C is 1.68 MB, before address-translation bloat) | ~3–5 MB |
| ROM content, trailing 0xFF and two internal 0x00 gaps dropped (E0, measured) | 12.66 MB |
| of which non-code data (E0, measured) | 10.76 MB |
| **ROM as the device stores it** (§11: 1 MB chunks, each chunk's fill tail dropped) | **12.48 MB**, + a 413 KB zero block |

**Corrected 2026-11-18 (§11):** the "3.3 MB of overflow" below assumed only
non-code data is needed at runtime. It isn't: the code region is also read as
data (switch tables, constants), so all 12.48 MB stored must be addressable.
The real budget is in §11 and is tight.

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
- **Superseded 2026-11-21 (§15, on hold):** the user would rather keep today's
  4:3 scale, so characters don't shrink, and fill the bars with more map: a
  240×216 view, not 1:1. The 1:1 plan below is kept for its notes.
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
| E2 | Host prototype `tools/gba_host` (like `tools/gg_host`): recompiler + I/O + PPU + BIOS HLE, headless screenshots/WAV | Title, intro, overworld and a battle match a reference emulator. **Runtime + interpreter (§9) and recompiler (§10) done 2026-11-17, bit-exact to the interpreter on 17.6k frames; audio, states and battle check still to do** |
| E3 | Device recompile-to-flash-slot + `.pp` on SD + PSRAM loader | Boots to the title on hardware. **Started 2026-11-18 (§11): device helpers in assembly + C runtime + chunked ROM, all bit-exact in the host gate. `.pp` format and the firmware app done (§11, §17). On-device translator built 2026-11-27 (§18): byte-identical on the host, hardware check pending** |
| E4 | Full game on device: saves (flash protocol to SD `.sav`), RTC from our clock, audio. **Front-end integration** per `docs/adding-a-core.md` §7: the `.gba` shows in the ROM picker; a SHA1 check at launch (anything that isn't clean US Emerald gets a clear "not supported" message); a first-launch recompile progress screen, then direct launches; the shared in-game menu through the `g_core` vtable, with system-specific rows hidden; save states taken at the frame boundary (the only point where all guest state is in memory, which is also where the menu opens); Archive; screenshots | Save/reload round-trip; berries grow; state save/load bit-identical |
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
| `gen_recipe.py` | ROM (SHA1-checked) + pret ELF → the recipe (shippable, 98 KB; `run_gate.sh` writes it to `cores/gba/emerald_usa.recipe`, committed) + `out/emerald_usa.txt` (report with names, dev only). Also runs the audit. |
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

---

## 9. E2: the GBA runtime and host harness (started 2026-11-17)

### What exists
All of this is in-house, GPLv3 code. No Nintendo code, and nothing vendored.
- **mattdeeds `ppu.c` was not used.** It is a port of pokeemerald-wasm's
  `app.js`, and that upstream's licence couldn't be confirmed. It also draws a
  whole frame from the final register state, which misses mid-frame effects.
- **mattdeeds `bios.c` was not used.** It is tied to the decomp's own headers.

| File | What |
|---|---|
| `cores/gba/gba.h` | State (one struct, ready for save states), API, register map. |
| `cores/gba/gba_cpu.c` | ARMv4T interpreter (ARM + Thumb). This is the recompiler's reference and the device's miss fallback. |
| `cores/gba/gba_mem.c` | Memory map: VRAM mirroring, 8-bit write rules, GPIO and flash hooks. |
| `cores/gba/gba_io.c` | I/O registers, DMA (immediate, VBlank, HBlank, sound FIFO), timers, IRQs, DirectSound FIFOs, the frame scheduler. Timers sync lazily, and a CPU slice ends at the next timer overflow. |
| `cores/gba/gba_bios.c` | BIOS emulated in C: all 17 SWIs Emerald uses. The BIOS image holds only 6 of our own instructions (the IRQ entry/exit stubs). IntrWait halts and reruns after each IRQ. |
| `cores/gba/gba_ppu.c` | **Scanline** renderer, drawn at each line's HBlank from the live registers, so HBlank effects need no register capture. Text and affine BGs, bitmap modes 3–5, mosaic, normal and affine sprites, semi-transparent sprites, the OBJ window, WIN0/WIN1/outside, alpha blending and fades. |
| `cores/gba/gba_cart.c` | Flash 1M (Macronix C2 09; the game's own library detects 128 KB) and the S-3511A RTC. The RTC follows the host clock plus an offset the game can move (the metronome rule). |
| `tools/gba_host/` | `build.sh`, `gba_host` (runs the same `.script` files as the mGBA runner, plus `peek ADDR N`), `compare_ppm.py` (pixel diff against mGBA, writes diff images), `*.script`. |

### Results (interpreter only, no recompiler yet)
- **The new-game script runs 17,586 frames**, through the intro, title,
  Birch, naming, truck, house, a flash save, the menus and upstairs. Zero
  undefined instructions.
- **Pixel-identical to mGBA** at the save screen (frame 8,338) and at both
  overworld frames (14,422 and 17,586).
- The other screenshots differ by 1–6%. Each one checked is timing phase,
  not a bug: a half-printed text box, the truck shake one pixel apart, our
  instant flash save against mGBA's timed one. mGBA charges ROM wait states,
  so heavy frames lag there and not here. That's why scripts must tolerate a
  few frames of drift: the intro ignores START during a palette fade, on
  real hardware too.
- **Idle loop.** WaitForVBlank busy-polls `gMain.intrCheck` (at 0x080008C6),
  so reaching that address with no IRQ pending counts as a Halt. The loop body
  still runs once after each wake. That cut the guest instructions per frame
  from 159k to the real 41k, and the pictures stay identical. On the device
  this moves into the recipe as an `IDLE` entry.
- **CPU load (scripted run):** **41,378 guest instructions per frame on
  average; the busiest frame is 196,621** (frame 3,101, a scene load).
  Device estimate:
  - **Recompiled**, at about 5 host cycles per guest instruction: 0.6 ms
    average and 2.9 ms worst at 340 MHz.
  - **Interpreter only**, at about 40 host cycles per instruction (unmeasured
    on the M33): ~4.9 ms average, ~23 ms worst. It already fits the average
    budget on core0 with the PPU on core1, and drops a frame on scene loads.
    So the interpreter is a real fallback, and the recompiler is mainly about
    peaks, battery and heat.

### Still to do in E2
1. **Audio.** The DirectSound FIFOs are emulated; next is mixing them with
   the four PSG channels, then a WAV and its RMS/clip/DC checks as for GG.
2. **Save states.** Round-trip bit-identically (`--state-test`, as in
   gg_host).
3. **Battle coverage** in a script, compared against mGBA.
4. ~~The recompiler~~: built, see §10.

---

## 10. E2: the recompiler (built 2026-11-17)

`cores/gba/gba_rec.c` translates guest ARMv4T (Thumb **and** ARM) into
Cortex-M33 Thumb-2. `tools/gba_host/gba_rec_uc.c` runs the output in
**Unicorn's Cortex-M33 model** (test-only, Homebrew `unicorn`), so the bytes
tested on the PC are the bytes the device will run. Only the helpers differ:
here they are Unicorn hooks into the same `gba_read*`/`gba_write*`/BIOS code
the interpreter uses, and on the device they will be assembly.

### How it works
- **Registers.** Guest r0–r7 live in host r0–r7, so **46% of Thumb
  instructions are copied verbatim**: shifts, add/sub, mov/cmp, all 16 ALU
  ops. The 16-bit encodings mean the same thing on the M33. Guest SP is in
  r8, the cycle budget in r9 and the context in r10; r11 and r12 are
  scratch. Guest r8–r12 and LR live in the context. Guest NZCV live in the
  host flags.
- **Constants.** PC-relative loads become MOVW/MOVT constants at translation
  time.
- **Memory.** Every other load and store goes through helpers (`BL`).
- **Branches.**
  - Direct branches are direct host branches.
  - Indirect jumps go through a dispatcher that only enters recipe-allowed
    addresses: entries, return sites, and `adr` targets.
  - Anything else is a **miss**: the interpreter runs it, and it is logged
    when the target was translated code.
- **ARM front end.** Shifted-register operands map one to one (Thumb-2 uses
  the same type/imm5 meanings, including LSR #32 and RRX). Immediates go
  through a modified-immediate encoder that checks the carry rule.
  - ARM conditional execution becomes a Bcc.W around the instruction: 1 cycle
    when skipped, the full cost when executed, exactly as the interpreter.
  - RSC becomes SBC with the operands swapped.
  - MRS/MSR, SWP, long multiply and the S-bit LDM go to INTERP stubs. They
    are rare; IntrMain's mode switches are the main ones.
- **Segments.** One for ROM code, plus one per recipe COPY, translated **at
  its RAM address** from the ROM bytes it is copied from (IntrMain_Buffer, and
  SoundMainRAM_Buffer, the m4a mixer). The PIC flash routines on the stack
  stay on the interpreter.
- **Bit-exact timing.**
  - Every instruction is charged the interpreter's exact cost. Costs are
    flushed into r9 (SUBW, flag-free) right before anything that can see the
    budget: helper calls (timer and DISPSTAT reads), branches and block ends.
  - The budget, IRQs and halts are checked only at **checkpoints**: recipe
    entries, BL targets, loop heads and the idle loop.
  - The interpreter has the same checkpoint mode (`gba_t.ckpt_seg`).
  - So an interpreter run and a recompiled run produce **identical state
    hashes**, every frame.

### Verified
`tools/gba_host/run_tests.sh` is the gate. Run it after ANY change to
cores/gba.
- **Boot:** 40 per-frame hashes identical.
- **New game:** 17,586 frames, 293 hashes, all identical. It covers the intro,
  Birch, naming, the truck, a flash save, the menus and the wander, with the
  ARM mixer running natively.
- **The plain interpreter** is still pixel-identical to mGBA at the save
  screen and both overworld frames.
- **The interpreter now runs 322 of 41,351 guest instructions per frame
  (0.8%):**
  - the BIOS IRQ stub, and the MSRs in IntrMain;
  - the stack-copied flash routines (~160k instructions in the one frame that
    loads the save);
  - misses into code that wasn't translated.
- **Recipe misses: none.**

### Bugs the hash comparison found
- **Cycles charged early.** Charging a whole block's cost at its start made
  a timer read in the middle see too much time spent. Costs are now flushed
  per helper.
- **Reference stopping inside a BL.** The reference could stop between the
  two halves of a Thumb BL, which native code can't. A BL's second half is
  never a checkpoint.
- **Lost overshoot (also affected the plain interpreter).** Overshoot past a
  scheduler slice was being forgiven, so the CPU ran slightly fast. It now
  carries over as `cycle_debt`, the same rule as the GG playbook.

Debug tools:
- `GBA_REC_TRACE=from,to` logs every translated checkpoint with an exact
  cycle time in both modes; diff the two logs.
- `GBA_INSN_TRACE=t0,t1` logs every interpreted instruction with its cost.
- The `dump` script command plus `diff_dump.py` diff the full guest state.

### Numbers and what's next
- **Code size:** 790k guest instructions become **7.2 MB of Thumb-2**, about
  9 bytes per instruction. That fits next to 3.3 MB of ROM overflow in about
  11.5 MB of free flash, but only just. The easy cuts:
  - move each checkpoint's exit path out of line (27k × 36 B ≈ 1 MB, could
    roughly halve);
  - share the helper-call address set-up;
  - drop MOVT when the high half is unchanged.
- **Device speed (estimate):** 41k guest instructions per frame plus about
  8.4k helper calls per frame. At about 20 cycles per helper and a few
  cycles per instruction, that's **roughly 1–1.5 ms per frame on core0 at
  340 MHz**. Measure in E3.
- **E2 is complete** (2026-11-18): battle, code size and states are below.
  E3 has started: see §11.

### Battle (2026-11-18)
`tools/gba_host/battle.script` continues a real battery save in the repo
root. It is gitignored; the user supplied one standing in Route 102 grass
with a Lv50 Salamence. The script paces in the tall grass on the bike until a
wild encounter, then fights with move 1 until the battle ends. Everything
renders correctly: the encounter transition, "Wild ODDISH appeared!", the HP
boxes, the move menu with PP, the attack, and the return to the overworld.
`run_tests.sh` checks it bit-exact, **158 hashes identical**, when the save is
present.
- A pixel comparison against mGBA isn't possible here: wild encounters
  depend on the RNG, and mGBA's slightly different frame timing gives
  different ones.
- **Found on the way:** the battle intro "LZ77-decompresses" the
  *uncompressed* `gTrainerBackPic_Brendan`, whose header is 0. On hardware a
  size-0 decompress is a no-op, and our BIOS now treats it as one silently.

### Code size: 7.2 MB → 4.75 MB (2026-11-18), still bit-exact
| | before | after |
|---|---|---|
| checkpoints | 36 B inline check | `BL check; .word pc` = 8 B |
| push / pop | ~10 B per register | `BL push/pop; .hword list` = 6 B |
| guest BL | MOVW/MOVT + STR + SUBW + B.W = 20 B | `BL call; .word lr; B.W` = 12 B |
| cycle flushes | a 4 B SUBW before each helper call | folded into the helper's entry point |

- **How the folding works:** each foldable helper has 32 entry points, and
  entry *k* subtracts *k* cycles before it starts. The budget a helper sees
  stays exact, and separate flushes fell from 301k to 99k.
- `GBA_REC_SIZES=1` prints the breakdown by kind.
- **What's left is mostly loads/stores** (1.16 MB, 8.9 B each),
  **b<cond>** (585 KB, 14 B) and **BL** (677 KB).
- **Further options if flash gets tight:**
  - literal pools for PC-relative constants (about −200 KB);
  - a "BL helper; .hword original-opcode" form for loads/stores (about
    −380 KB, but the helper has to decode, which is slower);
  - 16-bit branches with two-pass layout.
- **Flash budget:** 4.75 MB of code + 3.3 MB of ROM overflow = 8.05 MB of
  about 11.5 MB free.
- **On the device** the new helpers are cheap: one asm routine per
  push/pop/call instead of one BL per register.

### Sound and save states (2026-11-18)
- **`cores/gba/gba_apu.c`** handles DirectSound A/B plus the four PSG
  channels: square with sweep, square, two-bank wave, noise, and the 512 Hz
  frame sequencer. It outputs **738 stereo samples per frame**, the firmware's
  `AUDIO_SAMPLES`, at about 44.08 kHz.
  - Rendering is driven by time: it syncs to the CPU cycle before every sound
    register write and every FIFO pop.
  - Each sample is box-filtered over its own cycle span, then DC-blocked.
  - `synth = 0` keeps every register write but outputs silence (battery
    save), as the GG playbook requires.
  - All its state is in `gba_t`, so the bit-exactness hash and save states
    cover sound.
- **Against mGBA's audio** for the same script (`PP_WAV=` on `pp_trace_run`,
  `tools/gba_host/compare_wav.py`): **envelope correlation 0.982**, with
  silence in the same seconds and 0 clipped samples. The gain is matched to
  mGBA's level.
- **`cores/gba/gba_state.c`** saves the whole `gba_t` behind a size and
  version header, so a changed layout is refused. Pointers and hooks are kept
  across a load. The runner's skip-once PC moved into `gba_t`.
  - `statetest N` saves, plays N frames, loads and replays them. It is
    **bit-identical at 3 points in both modes**.
  - The harness has `save FILE` and `load FILE` script commands.
- **`run_tests.sh`** now also checks the state round trips (interpreter and
  recompiled) and the sound against mGBA. ALL PASS.
- **The recipe gate** passes on the user's own mGBA play as well: 11.5% of
  the code, every indirect jump verified.

---

## 11. E3: the device runtime (started 2026-11-18)

### What exists, all verified on the host
- **`cores/gba/gba_rt_m33.S`**: the helpers the generated code calls, in
  Cortex-M33 assembly. 3.8 KB, position independent; `gba_rt_table` gives every
  entry as an offset.
  - **Memory:** a guest address picks an entry `{base, mask, split, delta}`
    from tables in the context. Stores use `USAT(a >> 24, 4)` (16 regions);
    loads use `USAT(a >> 20, 8)` (256 entries, 1 MB each, so every ROM chunk
    can live anywhere). host = base + (a & mask), + delta below the split. The
    split covers the VRAM mirror and a ROM chunk's zero tail. mask 0 goes to
    the C slow path: I/O, BIOS, the save chip, cart GPIO stores, and byte
    stores to video memory. About 13 instructions, flag-free.
  - **Cycle folding:** each foldable helper is preceded by 31 `subw r9, #1`,
    so entry *k* = helper − 4*k*. The translator and the hook mode changed to
    match.
  - **Push/pop:** translate SP once, then `IT` + post-increment STR/LDR per
    listed register. The list halfword now carries the register count in
    bits 12–15, because the M33 has no popcount.
  - **CHECK** is flag-free: bit 31 of `(r9 − 1) | event << 31` indexes a
    `TBB`.
  - **DISPATCH:** an open-addressing hash of the allowed entries
    `{pc | T, host | 1}`, slot `(key × 0x9E3779B1 >> 12) & mask`, linear
    probing.
  - **Enter/exit:** `gba_rt_enter(ctx, host_pc)` saves r4–r11, loads the guest
    state from the context and jumps; every exit stores it back and returns.
  - Helpers never touch the context's scratch words: the generated ARM code
    keeps write-back bases there across calls.
- **`cores/gba/gba_rt.c`**: the C side, the same code on the device and in the
  host tests.
  - The slow path `gba_rt_slow(ctx, op, a, v)` uses the same budget sync and
    event rules as the hook runner. Its SWI path spills the whole guest state.
  - It builds the region tables and the dispatch hash.
  - The run loop alternates native code and the checkpoint-mode interpreter.
  - It keeps the ROM's GPIO bytes (0xC4–0xC9, the RTC) live inside ROM chunk 0,
    which must therefore be writable (PSRAM).
  - It logs recipe misses.
- **Chunked ROM (`gba_rom_map_t` in `gba.h`):** 16 chunks of {pointer, stored
  length, fill byte}. The core's ROM reads go through it; `gba_reset` installs
  a flat map, and the device or the `--rt` test installs a packed one.
  - Emerald: chunks 0–8 and C are full. 9, B and D end in zeros; A is empty.
    E is zeros + 17 KB + 0xFF, and F is all 0xFF.
  - Stored: **12.48 MB instead of 14.24 MB flat**. Zero tails map onto one
    413 KB zero block. E and F go through the slow path, which costs nothing:
    the battle run makes **0 slow ROM loads**.
- **`tools/gba_host --rt`** runs the assembled blob in Unicorn.
  - Guest memory (the `gba_t`, page-aligned), the context, the packed ROM and
    the dispatch table are host memory mapped by pointer, so C and assembly
    share them as on the device.
  - Only the C call behind `ctx->slow` is a hook. The host stack is checked
    for balance after every run.
  - `build.sh` assembles the `.S` with the Pico SDK's `arm-none-eabi-gcc`.
  - `GBA_RT_SLOW_HIST=1` prints slow calls by op/region/I-O register, and the
    guest sites of one hot register.
- **`run_tests.sh`** runs boot, newgame and battle bit-exact in **both** `--rec`
  and `--rt`, plus state round trips in all three modes. **ALL PASS.**

### Measured
- **Slow-path C calls:** about **70 per frame** in steady play. That's VCOUNT
  polls, DMA set-up, sound registers and about 4 SWIs per frame. Everything
  else stays on the fast path.
  - The one exception is a burst at boot/Continue: **`AgbRFU_checkID`**
    (0x082E6D6C, the wireless-adapter probe) busy-waits on TM3CNT, 3.5M reads.
    It's bounded by guest time, but on the device it will make those few
    frames slow. Fix later if it shows: an idle-loop special case, or a fast
    path for timer reads.
- **Dispatch hash:** 78,580 allowed entries in 131,072 slots (1 MB, 60% full).
- **Interpreter checkpoint bitmap:** segment 0 spans 0x08000000–0x082E952E,
  which is 1.53M halfwords, so **190 KB** of bits.

### Flash and PSRAM budget, recomputed (firmware ~4.5 MB with BT)
| Needs | MB |
|---|---|
| `.pp` image: code 4.39 + helpers 0.02 + dispatch hash 1.0 + checkpoint bitmaps 0.19 | 5.49 |
| ROM stored in chunks | 12.48 |
| Zero block for chunk tails | 0.41 |
| EWRAM + the 128 KB save array (PSRAM, not SRAM) | 0.38 |
| **Total** | **18.76** |

| Has | MB |
|---|---|
| Flash from the slot at 4.75 MB | 11.25 |
| PSRAM free during a game (8 MB chip; main pool + the 1.75 MB explicit heap, both usable since chunks are placed one by one) | ~7.5–7.9, **unmeasured** |
| **Total** | **~18.75–19.15** |

**It only just fits, with no firmware growth room.** Levers, biggest first:
- **Keep the ESP32 image on SD** instead of embedding it in the RP2350
  firmware. Hash-check it before strap-flashing. That frees ~1.5 MB of flash.
  It's the user's call: it changes the ESP update path.
- **The PSRAM figure:** measure it on hardware first (E3 test app).
- **Literal pools** for PC-relative constants: about −80 KB.

**Code size 4.75 → 4.39 MB (2026-11-18), still bit-exact:**
- **Thumb conditional branches, 14 → 8 B.** `SUBW (pending + 3)` then
  `Bcc.W target`: the taken cost is charged first, and the not-taken path owes
  2 cycles back. Those carry forward as a negative pending into the next flush.
  - A conditional branch no longer ends a block.
  - Foldable helpers gained entries k = −1/−2: two `addw r9, #1` + `b.w`
    before each ladder.
  - Bcc.W reaches ±1 MB, so it's used only for translated Thumb targets in
    the same segment; a range overflow fails the translation.
- **Immediate-offset loads/stores, 10 → 8 B.** `BL h_<kind>_b<n>; .hword
  offset`, with 6 kinds × base r0–r7/SP = 54 helper variants. The base add
  moves into the helper, so it's free.

### The `.pp` image (`cores/gba/gba_pp.{h,c}`, 2026-11-18)
- **Layout:** a 512 B header, the helper blob, the code, the dispatch hash,
  then the checkpoint bitmaps.
  - The blob is position independent and sits **inside** the image, with the
    code BL-ing into it. A firmware rebuild therefore never invalidates a
    recompile. The header's `blob_crc` must match the firmware's helpers;
    otherwise rebuild.
  - The image depends on its run address (`base`, the flash slot) only
    through the code link address and the hash's absolute host addresses.
- **The hash also holds 4,923 checkpoint-only entries** (key bit 31, which
  dispatch never matches). They answer "is there native code here?" for the
  interpreter, so **the runtime needs only the image**, not the translator's
  6 MB per-halfword map.
- **Header fields:** ROM SHA1, recipe CRC, the chunk layout and the zero-block
  size, plus a CRC-32 of the body.
- **The host tool makes one from the user's own ROM:**
  `gba_host ROM SCRIPT --rt RECIPE --pp-out emerald.pp`. It is linked at
  0x104C0000, so it's byte-identical to what the device would run.
  - `--pp FILE` runs a saved image with no recipe and no translator.
  - `run_tests.sh` now checks the image is **deterministic** (built twice,
    `cmp`), then runs boot, newgame, battle and the state round trips **from
    the saved image**. ALL PASS.

### The device benchmark (`gba_bench.h`, 2026-11-18)
This is playbook step 6 ([adding-a-core.md](adding-a-core.md)): `GBA_BENCH`
in settings.h, **default 0**, with **LEFT held at power-on** as the trigger.
RIGHT is the GG bench, and UP/DOWN/A/B/START are fast-boot shortcuts.

**How to run it:**
1. Copy `tools/gba_host/out/emerald.pp` to `GBA/emerald.pp` on the SD card.
   `run_tests.sh` makes it, or: `gba_host ROM tools/gba_host/boot.script --rt
   cores/gba/emerald_usa.recipe --pp-out emerald.pp`.
2. Copy the ROM into `GBA/` too.
3. Set `GBA_BENCH 1`, build, flash, and hold LEFT while switching on.
4. Read the USB serial; it reprints every 5 s.

**What it does:**
- **Writes the image to the flash slot at 0x104C0000.**
  - Only 4 KB sectors that differ are rewritten, so a second run writes
    nothing (0 of 1,406 in ~4 s). The CRC is checked afterwards.
  - It refuses if the image wasn't made for this slot, or if its `blob_crc`
    doesn't match the firmware's own `gba_rt_table..gba_rt_end`.
  - It refuses if `__flash_binary_end` reaches the slot.
  - It refuses if core1 didn't stop. Flash is written only while
    `shutdown_lcd(false, true)` has reset core1, with interrupts off around
    each erase/program, from a 4 KB SRAM staging buffer: the source can't be
    in PSRAM while the QMI is busy.
    - **First hardware run (2026-11-18):** "no 64 KB of SRAM for the flash
      staging buffer". The boot heap had no contiguous 64 KB of SRAM, and
      nothing was written. Now a **static 4 KB buffer** (bench builds only)
      with 4 KB sector erase/program.
- **Frees the display buffers** and leaves the LCD off with core1 reset. It
  then allocates the machine hottest first:
  - `gba_t` (41 KB), the ctx, EWRAM and the frame buffer, in SRAM where they
    fit;
  - VRAM in the game-only region;
  - the save chip and BIOS stub in the main PSRAM pool.

  See "Hardware runs" below.
- **Loads the ROM chunk by chunk:** chunk 0 first, then largest first. Each
  goes to the main PSRAM pool, else the explicit heap, else flash after the
  image. It prints the placement (`chunks 0-F: ...`) and what's left.
- **Reprints every 5 s:** the heap state at start, the heap after freeing the
  display, the image and ROM results, and the timing.
- **Runs frames uncapped, with no picture or sound.** The PPU still draws
  every line into `frame_buf`.
- **Prints:** frame avg/max in µs out of 16,735; the PPU vs game split (the
  `gba_prof_now` hook around `gba_ppu_render_line`); native entries and slow
  calls per frame; and where everything landed.
- Buttons are mapped, but the run is blind.

**Verified on the PC side:**
- A normal build is byte-identical in size (2,685,996 B): `--gc-sections`
  drops the whole GBA core.
- The bench build links (+58 KB).
- The firmware's helper blob is **byte-identical** to the host tool's (17,440
  B), across toolchains 13.3 and 14.2.

**Core changes for the device:**
- **`gba_memory_t`:** EWRAM, the save chip, VRAM, the BIOS and the frame
  buffer live outside `gba_t`. Save states are version 3.
- **A portable `timegm`:** newlib has none.
- **`GBA_HOT`** puts the PPU code in SRAM. The helper blob can't move: the
  generated code BLs to it, and flash can't reach SRAM.

### Hardware runs (2026-11-18)
All runs are blind (no picture or sound), uncapped, from the new-game boot.

**Run 1: it runs, ~72 ms/frame (~13 fps).**
- **Load.** The image write rewrote 1,391 of 1,406 sectors in 84 s. ROM:
  8 chunks (6,997 KB) went to PSRAM and 6 (5,778 KB) to flash, in 89 s. Flash
  was full to within ~120 KB of 16 MB.
- **Timing.** PPU ~57 ms, game ~15 ms. Per frame: 64–177 native entries and
  ~25 slow calls (the first window, at boot, had 2,462: the AgbRFU timer poll).
- **Heap at boot:** SRAM 240 of 301–307 KB used, largest free block **48 KB**;
  PSRAM main pool 6,397 KB, explicit heap 1,789 KB, both empty.
- **Cause: everything was in PSRAM.** That includes `gba_t` with IWRAM (the
  guest stack), VRAM, palette and OAM. The PPU reads VRAM, palette and OAM per
  pixel, and its code ran from flash through the same 16 KB QMI cache, so the
  two thrash.

**The user's feedback: far too slow; the target is 60 fps.** The bench
should give the game the RAM the way a game session does, not run with the
boot/launcher memory still held. The SRAM at boot belongs to the display:
- GB's three frame buffers `fb0`–`fb2`: ~138 KB;
- LVGL's 320×240 frame buffer plus its draw buffer: ~150 KB.

**Fixes since run 1** (in `gba_bench.h` and the core):
- **`gba_memory_t`:** EWRAM, the save chip, VRAM, the BIOS stub and
  `frame_buf` all live outside `gba_t`, set with `gba_set_memory()` before
  `gba_reset()`. `gba_t` is now **41 KB**. Save states are version 3: `gba_t`,
  then EWRAM, the flash save and VRAM. `gba_rt_addrs_t` gained `ewram` and
  `vram`.
- **The bench frees the display buffers** (`fb_deinit`, `black_fb_deinit`,
  `lvgl_free_buffers`) and keeps the LCD off, with core1 still reset from the
  flash phase. Measured: **SRAM 15 KB used of 301, largest free block 225 KB**.
- **SRAM allocation, hottest first:** `gba_t` → ctx → EWRAM → frame buffer.
  **VRAM goes in the idle game-only region** (105 KB of SRAM,
  `__game_ram_start__`).
- **EWRAM still lands in PSRAM:** it needs 256 KB contiguous and the largest
  block is 225 KB.
  - Possible fix: split it over two SRAM holes. The region tables'
    `{split, delta}` already allow two pieces; the C side (`gba_mem.c`,
    `gba_bios.c`, `gba_state.c`, the host hash) would need an `ewram_ptr(off)`.
  - Total SRAM needed would be 41 + 5 + 256 + 96 = 398 KB against
    286 + 105 = 391 KB, so the frame buffer goes to PSRAM and something
    small still has to give.
- **PPU code in SRAM:** the `GBA_HOT(name)` macro in `gba.h` puts a function
  in `.time_critical.gba.<name>` on the device and does nothing on the host.
  It's applied to all of `gba_ppu.c`'s per-line functions. Verified in the
  ELF: `gba_ppu_render_line` and `render_text_bg` / `render_affine_bg` are at
  0x2000xxxx; sprites and windows are inlined. `--gc-sections` drops it from
  builds that never reach the core.
- **4 KB static flash staging buffer** (`gba_stage`, bench builds only). With
  a 64 KB `malloc` the boot heap had no 64 KB of SRAM, which was the very
  first attempt's failure.

**Run 2: "no room for ROM chunk 13" (my placement regression).**
- **What happened:** the save chip and BIOS stub had moved to the explicit
  PSRAM heap, which cost one ROM chunk its place there, so flash overflowed.
- **Fix, built and waiting for run 3:**
  - Save chip and BIOS go back to the main pool.
  - **ROM chunk placement:** chunk 0 first (it must be in PSRAM: writable
    GPIO bytes), then the rest **largest first**, each into the main PSRAM
    pool, else the explicit heap, else flash.
  - The output now prints the placement as `chunks 0-F: PPPPPX...` (P main
    pool, X explicit heap, F flash), plus PSRAM, explicit-heap and flash use
    afterwards.
- **Expected:** main pool 813 KB of machine + 5 × 1 MB + chunk E; the
  explicit heap takes ~2 more; flash takes the rest with ~1 MB to spare.

**State at the handoff (2026-11-18):** `GBA_BENCH` is **1** in settings.h
(left on for the user's runs; set it back to 0 when the bench is done).
`build/RP2350_GBC.uf2` is the run-3 build. Since PPU pass 1 (below) it also
has the faster PPU, so run 3 measures both changes together. Nothing is
committed.

**PPU pass 1 (2026-11-18, host-verified, not on HW yet):** pixel-identical,
and **954 → ~300 µs/frame on the Mac (3.2×)**. Host timings only show
direction (see the reference port's PORTING.md: host benchmarks lie both
ways).
- **Text BGs without mosaic:** one map entry and one 32-bit tile row per
  8-pixel span (`render_text_span`).
- **Affine BGs without mosaic:** stepped by `pa`/`pc`, with no multiply or
  modulo per pixel.
- **Windows:** each window is one interval `[a, b)` filled with `memset`, not
  `in_range` per pixel.
- **Plain sprites** (no affine, no mosaic): clipped to the screen, with the
  row terms hoisted.
- **Compose:** enabled BGs are pre-sorted by (priority, index).
  - Lines where alpha blending can't happen (no second target, or no first
    target in mode 1 and no semi-transparent sprite) take a painter's path:
    BGs drawn back to front, then the sprite on top.
  - **Emerald leaves BLDCNT mode 1 on with no targets for whole scenes.**
    Testing `bmode == 1` alone found no lines to speed up.
- **Halfword/word loads** for VRAM and palette, not byte pairs.
- **New gate:** `gba_host --fbhash FILE` writes one frame-buffer hash per
  frame, and `--ppu-time` prints the host µs per frame spent in the PPU.
  `run_tests.sh` checks every frame of boot, newgame and battle (22,391
  frames) against `tools/gba_host/ppu_frames.sha1`, since the state hashes
  never cover `frame_buf`.
  - The digests come from `--ckpt` runs. The plain interpreter's battle run
    takes a different path from frame 1539, which isn't a PPU difference.
- **What's left on the host, by profile:** the two-layer compose for lines
  that really blend, text spans, then the OBJ scan (128 entries × 160 lines).

**PPU pass 2 (2026-11-18, in the parked stash, pixel-identical, not on HW):**
measured with the M33 cost model, `tools/gba_host/ppu_m33/run.sh` on 5
snapshots (intro ×2, title, overworld, battle).

| Snapshot | Run-3 code (M instructions) | Pass 2 (M instructions) |
|---|---|---|
| Overworld | 5.85 | 2.22 |
| Battle | 5.95 | 2.66 |
| Title | 7.14 | 4.42 |
| Average | 6.2 | 3.0 |

- **Painters:** BGs paint straight into the output row, back to front, onto a
  one- or two-deep layer stack (`top_lp`/`sec_*`). There's no `bg_line`
  round trip except on the mosaic and bitmap paths. Empty tile rows cost
  nothing per pixel, and an h-flip reverses the 4bpp row once.
- **A window mask that's uniform across the line is applied once.**
  `build_windows` returns it, a hidden BG is dropped, and there's no per-pixel
  test. That covers the overworld's full-screen WIN0.
- **The mosaic bit with a horizontal size of 1** takes the painter.
- **Sprites:**
  - a candidate list is rebuilt only when OAM attributes 0–1 change; every
    line checks them against a shadow copy, so mid-frame writes are still
    exact;
  - the vertical test comes first;
  - plain sprites draw in 8-pixel tile spans;
  - only the columns the last line used get cleared. `obj_lo`/`obj_hi` start
    as the whole line: zeroed .bss reads as black priority-0 sprite pixels,
    which was a real bug the gate caught.
- **SWAR alpha blend:** checked equal to the per-channel version on 7.1M
  cases.
- **What's left on the title:** the two-layer paint for 3 BGs (2.9M).

### The road to 60 fps (the user's requirement)
One frame has 16.7 ms. In order:
1. **Run 3 numbers.** Everything except EWRAM is in SRAM, and the PPU code
   runs from SRAM. This shows how much was placement.
2. **The PPU on core1, in parallel with the game on core0.** A frame then
   costs max(PPU, game) instead of their sum. The other cores already split
   scanout like this.
   - It needs scanline-accurate register capture, or per-line handoff, since
     the game changes registers mid-frame (HBlank IRQ/DMA effects).
3. **A faster PPU.** Pass 1 is done (above, 3.2× on the host). The native
   port renders a frame in ~9 ms at 340 MHz on core1 (mattdeeds' ppu.c:
   ~12 ms at 252 MHz, after a 45× pass from 909 ms). Still open:
   - a span path for blended lines;
   - skipping a BG pass when the window mask blocks it on the whole line;
   - RGB565 straight into the display buffer.
4. **EWRAM in SRAM** (split, above), if run 3 shows the game side is
   EWRAM-bound.
5. **The game side.** The native code (4.4 MB) and the helper blob run from
   flash and compete with ROM data in the 16 KB XIP cache. The helpers can't
   move to SRAM: BL from flash can't reach SRAM, since they're 256 MB apart.
   Measure first. A faster interpreter path for IRQ entry/exit is another
   option.

### Space (still tight)
- **The run-1 layout fit with ~120 KB of flash to spare,** with this
  firmware build (2.7 MB) and the slot at 4.75 MB. The real v6 firmware with
  BT is ~4.5 MB, per the user.
- **Planned, not started: a 4-byte dispatch hash entry.** Packed as
  `tag:8 | kind:2 | host_offset/2:22`. The dispatcher verifies the exact
  guest pc from the code itself:
  - kind 1, CHECK sites: the `.word pc` at host+4;
  - kind 2, return sites: the CALL's `.word lr` at host−8;
  - kind 3: checkpoint-only.

  The hash goes 1 MB → 512 KB. Needs `ctx.code_base` (the old `pad` field at
  offset 108), new `h_dispatch` asm (push r0–r4), and `gba_pp_build`/`lookup`
  changes. An entry with neither word fails the build; ARM `mov lr, pc` sites
  may need F_CKPT.
- **The user's idea: cold ROM chunks on SD,** behind a page cache in the slow
  path. That's the fallback if flash runs out. SD reads take ms and the bus is
  shared, so only rarely-read data belongs there. Needs host profiling of
  which ROM chunks are hot.
- **Other levers:**
  - the ESP32 image (`esp-link.bin`, ~1.5 MB) on SD instead of embedded (the
    user's call);
  - literal pools (~−80 KB).

### Still to do in E3
1. ~~`.pp` format~~: done (above).
2. **Device benchmark: running on hardware** (`gba_bench.h`; see "Hardware
   runs" above). The full firmware app comes after it:
   - SHA1 the ROM;
   - copy the `.pp` (made by the host tool for now) into the flash slot at
     0x104C0000;
   - load ROM chunks into PSRAM and flash per the layout;
   - run frames with the PPU on core1;
   - **measure the frame time on hardware** (the user flashes).
3. **On-device translator** (built 2026-11-27: §18). Today's translator keeps a 4-byte host offset per
   guest halfword (6 MB for segment 0) and the code in RAM. On the device:
   - pass 1 lays out sizes and fills a compact map in PSRAM;
   - pass 2 regenerates and streams code to the flash slot.
   - The gate for it: the bytes must equal the host tool's `.pp`. The host build
     is already deterministic.
4. Device memory plan for `gba_t`: EWRAM in PSRAM; IWRAM, VRAM, palette and
   OAM in SRAM. This makes the region bases per-array rather than one struct;
   the tables already allow it.

---

## 12. Un-parked (2026-11-19): SRAM, the profiler, the PPU on core1

**Why it was restarted.** A re-check of the numbers showed that 60 fps
doesn't depend on the ROM layout:
- core1 is mostly idle during a game. The scanline feed costs ~1k of the
  ~8.1k cycles between lines (`gpu.h`, `render_scanline_idx`), and scanvideo
  keeps 8 scanline buffers, so core1 can be away for ~7 lines (~57k cycles).
  A heavy GBA line costs ~34k.
- Run 3 was ~30 fps (PPU 21–27 ms + game ~10 ms), drawing serially on core0.
  The pass-2 PPU models at ~9–11 ms; on core1, a frame costs max(game, PPU).
- The panel's 119.455 Hz is exactly 2× the GBA's 59.7275 Hz (the same as for
  GB), so frames can lock to the display later.

### The host memory profile (scratch tool, 2026-11-19)
New game + the battle, 22.3k frames, plain interpreter. A counting shim around
the six `gba_read*` / `gba_write*` functions (CPU, DMA and BIOS all go through
them), with opcode fetches counted apart.

| Data accesses per frame | |
|---|---|
| IWRAM | ~5,500 (47%) |
| EWRAM | ~2,500 (22%) |
| ROM | ~2,000 (17%) |
| Palette / I/O / VRAM / OAM | ~510 / 400–950 / 400 / 256 |

- **EWRAM is concentrated:**
  - 90% of accesses fall in 4 pages (16 KB): `gSprites`, the palette buffers,
    one `gHeap` page.
  - 99% fall in 25 pages (100 KB) and 99.9% in 44 pages (176 KB).
  - 10 pages were never touched.

  So EWRAM in PSRAM costs at most ~1 ms a frame even if every access missed.
  That can't be run 3's 10 ms game side: the suspect is instruction fetch.
- **Executed code:**
  - 42.4k guest instructions a frame.
  - **51% is the m4a mixer**, the code the game copies into IWRAM
    (`SoundMainRAM_Buffer`). **25% is one ROM page, 0x08006000**
    (`SortSprites` and the text glyph routines).
  - 75% of the ROM code executed lies in 8 pages.
  - About 20 KB of translated code would cover ~3/4 of all execution, plus an
    SRAM copy of the helper blob (~17 KB), since flash code can't BL to SRAM.
- **ROM:** a session reads ~2.3 MB of distinct ROM pages (575 × 4 KB).
- **ROM compressibility:** 12.66 MB as independent 4 KB deflate pages is
  7.1 MB, or ~6 MB without the instruction bytes the translator replaced.
  That's an option for "ROM only in PSRAM", which needs a page cache sized for
  ~2.3 MB of working set. It's parked: it doesn't help fps.

### EWRAM paging and the page-table XLATE
- **`gba_t.ewram` is 64 page pointers** (4 KB pages, `gba_ewram_at()`). The C
  side, states (guest order, version 4), BIOS RegisterRamReset and the host
  hashes and dumps all go through it.
- **The helpers' region entry is now `{ptab, omask, shift | pmask << 8}`:**
  host = `ptab[(a >> shift) & pmask] + (a & omask)`.
  - Every table, loads included, is indexed by `a >> 24`. `ctx` shrank from
    4.7 KB to 2.2 KB, and holds the page tables (`pt_ewram[64]`,
    `pt_rom[256]`, IWRAM/palette/OAM/VRAM).
  - XLATE is still 11 instructions and 4 loads (`LSR` by register uses only
    the low byte, so shift and pmask share a word).
  - The VRAM mirror is a repeated 32 KB page.
  - Push/pop check that their n words stay in one page, else the slow path.
    This also fixes stack runs past the end of IWRAM.
- **ROM pages are 64 KB.** A chunk's stored length is rounded up to whole
  pages, and a tail reads from one shared all-0x00 or all-0xFF 64 KB page.
  - The 413 KB zero block is gone, and chunks E/F no longer take the slow
    path.
  - `.pp` is version 2.
- **The host scrambles EWRAM's pages** inside the block (page i at slot
  (37i + 11) mod 64). Any code that assumes contiguous EWRAM fails the gate on
  the PC, not on the device.
- **The bench places pages hottest first** (`gba_ewram_hot[]`, from the
  profile) into SRAM while SRAM keeps `GBA_SRAM_RESERVE` (12 KB) free; the
  rest go to PSRAM.
  - `sfe_mem_psram_malloc()` is a LOCAL CHANGE to the allocator: main PSRAM
    pool only, never SRAM. It's used for cold EWRAM pages, the fill pages, the
    save chip and the BIOS stub.

### The per-part profiler (`GBA_PROFILE`, on in device builds)
- Exclusive buckets add up to the frame: sched, interp, native, slow, bios,
  dma, apu, ppu, wait.
- Each bucket carries DWT cycles and XIP-cache accesses/hits
  (`XIP_CTR_ACC`/`XIP_CTR_HIT`).
- `GBA_PROF_BEGIN/END` compile to nothing on the host, so the gate is
  unaffected.
- The bench prints, every 5 s, `us/frame` and `XIP misses/frame` per bucket,
  plus how often each bucket was entered.

### PPU on core1 (the deferred PPU, `gba_ppu_defer_t` in `gba.h`)
- **Capture.** core0 captures each visible line at its HBlank: DISPCNT..BLDY
  plus the two affine reference points, 108 B, into a 160-line ring. The
  worker draws from the capture and the live video memory. `gba_ppu.c` reads
  registers only through the capture (`lio16`, `ppl`), so
  `gba_ppu_render_line` = capture + draw.
- **Exactness: video memory core0 writes while lines are pending.**
  - **Visible part of the frame:** the write first waits for the worker to
    catch up.
  - **VBlank to the next frame:** palette/OAM writes go to back copies and
    VRAM writes to a 1024-entry log. The next frame's line 0 waits for the
    worker, then applies them.
  - **Reads:** a VRAM read in that window applies the log first. Palette/OAM
    reads come from the back copies.
  - **Native code:** in deferred mode the region tables send video memory to
    the C path (Emerald's video memory traffic is DMA/BIOS anyway).
  - **States, RegisterRamReset:** sync first.
- **Result:** a frame costs max(game, PPU), because Emerald does all its
  uploads at VBlank.
- **Gate:** `--ppu-defer` in gba_host uses the *laziest* worker (lines drawn
  only when core0 must wait, or at frame end). `run_tests.sh` checks
  `ckpt-defer` and `pp-defer` state hashes against the interpreter, the
  deferred pictures against the at-once pictures, and a state round trip with
  `--pp --ppu-defer`.
- **Bench:** core1 runs `gba_core1_worker` (SRAM). Windows alternate: core0
  for windows 1–3 (the first is the boot burst), then core1, core0, core1...
  The core1 windows also print core1's drawing time per frame, core0's waits,
  and log overflows.
- **Not yet:** the display path (240×160 → 320×213 scaled, one SRAM frame
  buffer, vsync-locked), the sound output, the real app.

### Run 5 on hardware (2026-11-19): the PPU on core1 works, ~90 fps uncapped
Run 4 was skipped; run 5 includes it. Blind, uncapped, new-game boot through
the intro and title. 28 of 64 EWRAM pages in SRAM; SRAM 11 KB largest hole.

| Window | PPU on | Frame avg | Notes |
|---|---|---|---|
| 1 | core0 | 24.4 ms | boot burst: interp 11.2 ms, 1,820 slow calls a frame (AgbRFU) |
| 2, 3 | core0 | 25.9, 26.1 ms | PPU 15.0–15.6 ms (intro), game ~10.7 ms |
| 5, 7 | core0 | 20.2 ms | PPU ~10 ms, game ~10 ms |
| 9 | core0 | 15.9 ms | PPU 5.2 ms |
| **4, 6, 8** | **core1** | **11.5, 10.9, 10.7 ms** | **86–93 fps**; core1 drew 11.5 / 10.2 / 8.0 ms |

- **A frame is now max(game, PPU).** In window 4 core1 was the bottleneck:
  core0 waited ~1.5 ms a frame. The VRAM log never overflowed.
- **Where core0's ~10.5 ms went (steady state):**

  | Part | Time | XIP misses a frame |
  |---|---|---|
  | APU | **4.2 ms** | ~2.9k |
  | native | 2.5–3.2 ms | 5–7.5k |
  | sched | ~1.5 ms | 2.4–3.4k |
  | interp | ~1.0 ms | ~3k |
  | DMA | 0.3 ms | |
  | BIOS, slow | ~0.1 ms each | |

  Hit rate 98–99% of 1.4–1.8M XIP accesses a frame.
- **The XIP counters saturate at 0xFFFFFFFF** after ~30 s, so windows 7–9's
  miss numbers are garbage. The bench now clears them every frame.
- **The APU's cost was arithmetic:** four 64-bit library divisions per output
  sample (two for `sample_end`, two in `emit`), ~4k a frame.

### Run 6 (after run 5)
- **APU:** the same values in 32 bits on the hardware divider
  (`sample_end` < 2^32; `emit`'s sum < 2.3M), and `GBA_HOT`.
- **`GBA_HOT` (SRAM)** on the scheduler and timers (`gba_run_frame`,
  `run_cycles`, `timer_tick`, `fifo_pop`, DMA), the memory map, the
  interpreter (`gba_cpu_run`, 7.6 KB), the runtime glue (`rt_run`,
  `enter_native`, `native_ready`, `gba_rt_slow`) and the deferred-PPU paths.
  ~22 KB, so the bench keeps ~6 fewer EWRAM pages in SRAM.
- **`gba_pp_lookup`:** a 128-entry SRAM cache of answers in front of the 1 MB
  flash hash.
- **Checked:** the 32-bit APU is value-identical to the 64-bit one. A host
  build with the committed `gba_apu.c` and the new one give identical new-game
  state hashes (586, including the APU) and a byte-identical 4.9 MB title WAV.

**Run 6 on hardware (2026-11-19):** the game side is down ~40%; core1's PPU
now sets the frame.

| | Run 5 | Run 6 |
|---|---|---|
| APU | 4.2 ms | 2.2–3.1 ms (compute; misses ~0) |
| native | 2.5–3.2 ms | 1.8–2.4 ms |
| sched | 1.5 ms | 0.84 ms |
| interp | 1.0 ms | 0.34 ms |
| **game total (core0)** | **~10.5 ms** | **~5.6–7.1 ms** |
| XIP misses a frame | ~15–20k | ~3–4k, nearly all native |

- **core1's drawing by scene:** 5.0 / 9.8–10.8 / 13.2 ms, and **17.5 ms** on
  the scene the blind run ends in. That's almost certainly the title (the
  model's heaviest snapshot, 4.4M instructions), so the title runs **57 fps**
  with the PPU on core1.
- **Gameplay is unmeasured on HW** (model: overworld ~8 ms, battle ~10 ms):
  the bench is blind.
- **SRAM:** 23/64 EWRAM pages; 10 KB largest hole. The VRAM log overflowed 3
  times in one window, on a scene change: handled, it syncs.
- **A periodic `malloc(16384)`** fails, SRAM and PSRAM both being full. It
  turned out to be the GBA code after all: the BIOS LZ77 decompressor (see
  run 7).

### Run 7: the picture (`GBA_BENCH_DISPLAY` 1, default)
- **Panel:** the panel comes back on (`start_lcd(false, false)`), and core1
  runs `gba_core1_display`. It fills every free scanline buffer, then draws
  one GBA line. The PPU yields back to the scanout between its parts
  (`gba_ppu_yield`: after each BG layer, every 8 sprites, between phases).
- **Picture:** 240×160 BGR555 → RGB565 two pixels a word, 4:3 to 320×213
  (`a b c d e f → a a b c d d e f`, line `oy*3/4`). It's centred in the
  288-line game window (`g_top_padding`).
- **Pacing:** frames are paced to two panel refreshes (59.73 fps, the
  panel's exact 2×); a late frame re-syncs.
- **Bench:** the PPU is always on core1 here (no alternation). The bench
  prints core1's PPU and scanout time per frame and the late frames.
- **Save:** `GBA/*.sav` (128 KB) is loaded read-only into the flash chip, so
  Continue works. Nothing is written back.
- **Not yet:** sound out, tear-free ordering (the PPU writes the one frame
  buffer the scanout reads), writing saves back, the real app.

**Run 7 on hardware (2026-11-19): it plays.** The intro, Birch's speech, the
starter bag and the first battle (Torchic vs Zigzagoon) all drew correctly
with the buttons working.

- **Garbled map tiles (fixed for run 8).**
  - **Symptom:** the truck's black border and Littleroot's grass and trees
    showed as a repeating mosaic, while the houses were right.
  - **Cause:** the BIOS HLE's `lz77()` / `rl()` `malloc`ed the whole output,
    unchecked. During a game the SRAM's largest hole is ~10 KB and PSRAM is
    full, so the 16 KB primary tilesets got NULL. The decompressor then
    "wrote" into the boot ROM at address 0 (ignored) and copied the boot ROM's
    first 16 KB into the game's heap as the tiles.
  - **The log's three failed sizes are exactly these tilesets:** 16384 =
    `gTilesetTiles_General` (outdoors, the truck border), 16064 =
    `gTilesetTiles_InsideBuilding`, 15360 = `gTilesetTiles_BrendansMaysHouse`.
    The secondary tilesets that drew right (Petalburg 5 KB, the truck 2 KB) fit
    the hole.
  - **The host never saw it:** `malloc` always succeeds there, and every
    PC frame of the truck and Littleroot was correct.
  - **Fix:** the decompressors stream through a static 4 KB window (LZ77 looks
    back at most 4 KB) and allocate nothing. Guest writes are the same, in the
    same order (16-bit pairs, then the odd byte). `run_tests.sh` ALL PASS with
    hashes unchanged, and the `.pp` is unchanged.
  - **Rule:** nothing in `cores/gba` may allocate while a game runs.
- **Timing (picture on, 5 s windows):**

  | Scene | core0 game | core1 PPU + scanout | Frames late |
  |---|---|---|---|
  | Light | 5.1 ms | 10.4 + 4.6 ms | 1 of 300 |
  | Typical | 7–11 ms | ~10 + ~5 ms | 4–17 of ~295 |
  | Heavy | 11–14.5 ms | 10.1–14.6 + 4.2–5.2 ms | 31–73 of 241–285 |

  - **The bottleneck is core1.** core0's "game" time includes up to 8.4 ms a
    frame waiting for it.
  - **The scanout costs core1 ~4–5 ms a frame (~30%).**
  - **The VRAM log overflowed up to 188 times in a window**, during map loads;
    each overflow waits for core1.


**Run 8 on hardware (2026-11-19): the map tiles are right** (the user
confirmed). Two things it showed:

- **The hitch every 5 s was the report itself.**
  - `printf` goes to UART0 as well as USB (`pico_enable_stdio_uart` is on, and
    the board header's default UART is TX = GPIO0).
  - GPIO0 becomes the PSRAM chip select right after `stdio_init_all()`, so
    nothing comes out. The UART still clocks every character at 115200 baud,
    ~87 µs each.
  - A ~1.5 KB report blocked core0 for ~130 ms. That is the one "late" frame
    every calm window had ("1 of 300").
  - The bench now turns the UART stdio driver off. Firmware-wide, every
    `printf` pays the same cost (not changed: `CMakeLists.txt` line 239 is the
    switch).
- **The scanout's 4–13 ms "per frame" included core1's idle polling.** It now
  counts only calls that fill lines.

### Run 9: tear-free picture (`gba_bench.h`)
- **Why it tore:** one frame buffer, written by the PPU while the panel read
  it. The panel's beam overtook the PPU about a third of the way down every
  frame's first refresh.
- **Two frame buffers** (SRAM, 75 KB each). The scanout reads the front one;
  the PPU draws the next frame into the other.
  - The PPU starts a frame only when the back buffer is free.
  - It marks the frame ready after line 159.
- **When the buffers swap:** a ready frame becomes the front when both hold:
  - the current one has been in 2 pictures (the panel's 119.46 Hz is exactly
    2× the GBA's rate);
  - the scanout is between pictures. The picture covers panel lines 44–256 of
    351, so this gap is 138 lines (~3.3 ms) of every 8.37 ms refresh.

  Every picture shows one frame. A frame that isn't ready in time is shown a
  3rd time (a "repeat"), not torn.
- **No race:** the flip, the scanout fill and the PPU all run on core1, in its
  loop and the PPU's yields, never in an IRQ.
- **Pacing:** core0 starts frame n+1 when frame n goes on screen (it waits on
  the flip count). The PPU then draws n+1 while n shows. This replaces the old
  "two refreshes per frame" wait.
- **Memory for the second buffer:**
  - It comes before EWRAM, so EWRAM keeps only ~5 SRAM pages, down from 22.
    Those are the hottest: >90% of EWRAM accesses.
  - The first 2 of those pages sit in the game-only region's tail after VRAM
    (~9 KB nothing uses in the bench).
  - If SRAM has no room for the second buffer, the bench runs single-buffered
    (it tears) and says so.
- **The report** now prints in core0's slack after a frame, says how long the
  last one took, and prints the load summary once a minute.
- **Expect in heavy scenes:** a frame that misses waits for the next gap
  (avg ~1.5 ms). It then shows for 3 refreshes, instead of tearing at ~45–50
  fps.

**Run 9 on hardware (2026-11-19): tear-free, the user is happy with the
picture.**

| Scene | Shown | Repeats per 5 s | core1 (PPU + scanout) |
|---|---|---|---|
| Calm (most windows) | 59.7 fps | 0 | 4.5–10.9 + ~3.0 ms, idle 18–55% |
| Intro | 49.8 fps | ~100 | 14.7–14.9 + 3.5 ms |
| One heavy scene | 39.8 fps | 200 (every frame 3x) | 18.8 + 4.5 ms |

- **The report now prints in ~1.1 ms**, not ~130 ms. It came over USB with the
  UART driver off. The user still wants the UART kept firmware-wide; it is off
  only inside the bench.
- **Two core0-bound windows: 5,728 and 15,232 slow-path calls a frame** (avg
  14.4 / 29.4 ms, 2.97M XIP accesses a frame). Runs 7 and 8 had one too. It is
  a burst of native code going through `gba_rt_slow` and is unidentified:
  - a busy-wait on an I/O register (like AgbRFU's Timer 3 loop at boot), or
  - CPU access to video memory, which goes through C while the PPU is deferred.

  Log the slow path's addresses to tell which.
- **EWRAM's cost in PSRAM:** with 5 SRAM pages, native XIP misses rose to
  8–11k a frame in the later scene (native 3.5–4.5 ms, was ~2).
- **VRAM-log overflows:** 27–179 a window there (core0 waited up to 6.4 ms a
  frame).
- **Flash is nearly full:** the 76 KB of EWRAM pages pushed into PSRAM moved
  ROM chunk 9 to flash. That load rewrote 208 sectors (18.8 s), and flash now
  has 8 KB free. Any more PSRAM use and a ROM chunk has nowhere to go.

### Run 10: sound and frame skip
- **The games loop's audio path** (main.c): each frame's 738 stereo samples go
  to the I2S DMA, and core0 blocks until the previous buffer has played. The
  emulation now runs on the audio clock instead of on display flips.
  - The samples are widened straight into the driver's `dma_buf` (no 6 KB
    staging buffer).
  - The APU's pairs are (right, left) in SOUNDCNT bit order, swapped for the
    DAC.
  - `read_volume()` runs every frame (the wheel, mute, the jack).
- **The rate:** 738 samples at 44.1 kHz is 59.754 fps, 0.043% faster than the
  panel's 59.728. That would mean a frame to drop every ~39 s. The bench asks
  for 44,080 Hz instead: the closest the PIO dividers get, 44,081 Hz, 0.004%
  off. The pitch change is inaudible.
- **Frame skip** (core, `gba_ppu_defer_t.skip_frame`): a frame run with it set
  captures no lines.
  - It stays in VBlank mode throughout (back copies + log), so the worker,
    still on the last drawn frame, never sees it, and core0 doesn't wait.
  - The next drawn frame's line 0 syncs as usual.
  - Gate: `run_tests.sh` `skip-defer` skips every second frame with the
    worker left behind across it. State hashes match the interpreter, and
    every drawn frame matches the recorded pictures.
- **The bench's policy:** skip when core1 still owes more than 40 lines of the
  last frame as a frame starts. Heavy scenes then keep full game speed and
  clean sound and drop pictures. The leftover clock drift becomes one skipped
  frame every few minutes.
- **The display is unchanged:** a finished frame waits for its turn on screen
  (2 pictures, between pictures), and late = repeat.
- **The report adds a `sound:` line:** the rate, frames run per second (the
  audio clock), underruns (the DMA had run dry when core0 came: a gap), and
  the shortest wait for the DMA (core0's slack). The `display:` line adds
  frames not drawn.
- **Still open:** scenes where core0 itself takes more than 16.7 ms (the
  slow-path bursts above) will underrun the sound; frame skip can't help
  there.

**Run 10 on hardware (2026-11-19): sound works.** The user's report: it
"sounds kind of crumply", and seems to come out of only one speaker.

- **Log:** 44,080 Hz, 59.7 fps on the audio clock, 0 underruns, shortest wait
  for the DMA 3.6 ms. In a heavy scene, 121 of 299 frames were not drawn and
  35.3 fps were shown, with the game at full speed.
- **Report fix:** "PPU per frame" was divided by all frames, skipped ones
  included. It now reports per drawn frame; that scene was ~18.6 ms, not
  11.0.

**The crumple: a 60 Hz crackle from a scheduler bug.**
- **Cause:** `run_cycles()` added the DMA stall to `g->cycles` and then
  advanced the timers.
  - A FIFO refill those timers start adds 10 cycles of stall. `left` was
    charged for it, but `g->cycles` never was.
  - Slices end at timer events, so this happens a few times a frame:
    `g->cycles` ran 20–60 cycles a frame short (280,876 instead of 280,896).
  - The APU cuts its frames by `g->cycles`. By frame 600 its frames sat ~37.8k
    cycles (~30 lines) off the real ones.
  - So the last ~100 samples of each frame were rendered ahead of time, with
    the DirectSound latch frozen. The pops at the next frame's start fell
    before the APU's frame opened and were clamped away, so the output jumped.
- **Evidence (host WAV, title script):** the mean step at frame boundaries was
  1,297 against 123 elsewhere; each frame ended in a ~19-sample frozen tail
  (p90 74).
- **The gate missed it.** The mGBA check is an envelope correlation (0.982),
  which can't see clicks, and the hashes are self-consistent.
- **Fix:** `g->cycles` also gets the stall from DMA the post-slice timer
  advance started. The CPU's budget and the timers are unchanged.
- **After the fix:** boundary step 145.4 vs 145.0 elsewhere, frozen tail
  median 1. The gate now checks it: `tools/gba_host/wav_clicks.py` (the step
  across frame boundaries over the step elsewhere) must be at most 1.5. It
  reads 1.00 now and 10.58 with the bug.
- **Gate after the fix:** ALL PASS. Every recorded frame is unchanged, and the
  mGBA envelope correlation rose from 0.982 to 0.986.

**One speaker:** not in the samples.
- Emerald's SOUND option is MONO in both the new game and the user's save, so
  both channels are identical: RMS equal and correlation 1.00 over the whole
  intro and battle scripts.
- The DAC setup is the GB core's (both class-D channels powered, both speaker
  drivers unmuted at the same gain).
- The bench now reads the DAC's routing, mute, volume, class-D power and
  speaker-driver registers back over I2C and prints them with the load
  summary. Open question for the user: do GB games and the music player use
  both speakers?

**Run 11 on hardware (2026-11-19): the sound is good.** Both speakers and the
headphones work. The DAC readback shows L/R powered, unmuted and at equal
volume, and it switches to the headphone drivers when the jack is in.

Two problems were left:
- **Audio "dragging" on CONTINUE:** core0 ran 15–24 ms a frame at
  6,600–11,400 slow calls a frame, with 39 and 53 underruns per window.
- **Small pops while running:** single frames of 18–30 ms in calm windows,
  each 1–2 underruns.

### Run 12: the timer busy loop, and an audio queue
**What CONTINUE is doing.** A slow-path histogram (scratch build, `--pp`, the
CONTINUE script with the user's save):
- **3.53M of 3.64M slow calls are 16-bit reads of TM3CNT_L.** That is
  AgbRFU_checkID looking for a wireless adapter: it starts Timer 3 and polls
  `while (*TM3CNT_L < 32)`, many times over, at boot and on CONTINUE.
- **Each poll took ~340 cycles** on the full path (profiler switches, dispatch,
  timer sync, event check) for ~8 GBA cycles of loop. The loop ran ~2x slower
  than real time.

**The fix: `gba_timer_peek()`, a fast read of a timer's count.**
- It returns `counter + (accum + cycles run so far) / prescale` and advances
  nothing.
- **Why it's exact:** a slice ends at the next timer event, so no overflow can
  be due while the slice has budget, and the next sync lands on the same
  state.
- `gba_rt_slow` uses it for TM0-3CNT_L halfword loads, before the profiler.
  `st.tpeek` counts them, and the report shows "fast timer reads".
- **The first version was not exact.** It also peeked after the slice's budget
  ran out: native code can overshoot its slice, and then the slice's event (a
  sound timer's overflow: FIFO pop, refill DMA and its stall) is due, and the
  full path processes it at the read.
  - That version slipped 5 cycles at frame 10 and healed by frame 20, then
    diverged for good at CONTINUE.
  - Fix: peek only while `budget > 0`, and still run the event check.
- **New gate check:** the battle script hashes every 30 frames and wouldn't
  have seen the slip, so the gate now has `continue` (the user's save, hashes
  every 10 frames, the recorded pictures in `ppu_frames.sha1`).

**The audio queue (bench), for the pops.**
- Four half-frame chunks (2 frames, 33 ms). The DMA plays them back to back,
  restarted from its completion IRQ (DMA_IRQ_3, a shared handler: 0 is
  scanvideo's, 1 the SD driver's).
- core0 waits for room for a frame's two chunks, so it still runs on the audio
  clock, but a slow frame now has 33 ms before the DAC runs dry instead of
  16.7.
- **No new memory, all SRAM:** the driver's `dma_buf` (two chunks), the games
  loop's `stream` (exactly one chunk; idle in the bench), and `gba_stage`
  (idle once the card is read).
- **Cost:** the sound is ~1 frame later relative to the picture.
- **Gate:** ALL PASS with the new `continue` check (127 state hashes in every
  mode, 1,278 frames pixel-identical). Clicks 1.00x, mGBA correlation 0.986.

## 13. Parked (2026-11-19, after run 12): where it stands, what's next

### Parked 2026-11-21 (after run 15): next up
The user parked it again after run 15, on a good result.

**Where it stands (all on hardware):**
- plays from the user's ROM, new game and CONTINUE;
- tear-free picture, area-scaled with no shimmer (§14);
- sound good;
- CONTINUE at 59.4 fps with the timer wait charged lap-free;
- overworld at 59.7 fps, PPU 7.6–8.0 ms;
- intro at 52.5 fps;
- core0 fills ~30–50% of the scanlines in its waits (§15).

**Next up, in this order:**
1. **Win back EWRAM's fourth SRAM page.** **Run 16 (§16): built, about
   2.5 KB back (the rare renderers to flash, the scale switch gone, the
   game-region scrap to the heap); not on hardware yet.** Run 15's +4 KB of SRAM code left
   placement ~1 KB short of `GBA_SRAM_RESERVE` (12 KB) plus a page, so the
   busiest gHeap page now sits in PSRAM (native +0.5 ms in the overworld).
   Free ~1 KB:
   - move the rarely used mosaic and bitmap renderers (`render_text_bg`,
     `render_affine_bg`, `render_bitmap_bg`) out of SRAM;
   - or drop the scaler's nearest and area-across rows plus the SELECT + UP
     switch (area both ways is the keeper);
   - or lower the reserve by 1–2 KB.
2. **Intro to 60 fps.** It still drops frames in bursts (71 repeats, 36 not
   drawn) while core1 is ~30% idle on average. The next PPU target is the bike
   ride's sprites (`render_objs` 0.56M of 1.96M M33 instructions in the
   model: 19 plain sprites, several 64×64). Use `ppu_m33` with
   `PPU_M33_HOT=render_objs`.
3. **Then the rest of this list:** SD save write-back, the real app (GBA as an
   `emu_core`), save states, on-device translation, recipe coverage, Play
   Cartridge (see "After that" below).

**On hold:** the taller overworld view (§15, blocked on SRAM).

**Committed:** runs 13–14 (the scale, core0 scanout) in `4a5dbff`.

**Staged, not committed:** run 15 (the timer wait, the PPU) and this doc:
- `cores/gba`: `gba.h`, `gba_cpu.c`, `gba_ppu.c`, `gba_pp.c`/`.h`,
  `gba_rec.c`/`.h`, `gba_rt.c`, `gba_state.c`;
- `gba_bench.h`;
- `tools/gba_host`: `gba_host.c`, `gba_rec_uc.c`, `ppu_m33/runner.c`.

The gate was ALL PASS on all of it. The `.pp` is version 3; the image for the
card is `build/gba_run15/emerald.pp`.

**Local toggles, unchanged:** `GBA_BENCH 1` (settings.h) and `BOARD_REV_6 0`
(board_rev.h). Set `GBA_BENCH` back to 0 for normal builds.

### Where it stands
- **It plays on the device** from the user's own ROM: a new game, and CONTINUE
  from the user's save (loaded read-only).
- **Picture:** tear-free (two SRAM frame buffers, flipped between pictures).
  Calm scenes run at 59.7 fps. Heavy scenes skip drawing frames but keep the
  game at full speed.
- **Sound:** both speakers and the headphones (user-confirmed, run 11),
  44,080 Hz on the audio clock. The 60 Hz crackle (a scheduler bug) is fixed,
  and the gate now checks for it.
- **Run 12 on hardware (user, 2026-11-19):** the pops are gone (the 33 ms
  audio queue). CONTINUE drags less with the fast timer reads, but still a
  bit.
- **Not committed:** runs 11–12. That's `cores/gba` (`gba.h`, `gba_io.c`,
  `gba_rt.c`, `gba_rt.h`), `gba_bench.h`, `tools/gba_host` (`run_tests.sh`,
  `ppu_frames.sha1`, `wav_clicks.py`) and this doc.
- **Local toggles:** `GBA_BENCH 1` (settings.h) and `BOARD_REV_6 0`
  (board_rev.h). Set `GBA_BENCH` back to 0 for normal builds.

### Still to fix before going beyond audio and video
1. **CONTINUE still drags a bit** (run 12 halved it, by ear). **Run 15 (§15):
   the timer wait is charged lap-free, exactly; not on hardware yet.** Before
   that, the plan was to start with a log of the CONTINUE windows:
   - the first line: slow calls vs fast timer reads per frame;
   - the us/frame split.

   What could be left:
   - **The rest of the slow calls there:** SIO registers and VCOUNT polls,
     ~110k in the host run against 3.5M timer reads.
   - **The native busy loop itself:** each poll still crosses into C.
   - **Interpreter time,** as in the boot burst.

   The real fix may be to let the RFU check's timer wait skip ahead in one
   step (exactly, like the WaitForVBlank idle loop) instead of polling.
2. **PPU speed (core1).** Heavy scenes take 14–19 ms per drawn frame, plus
   ~3 ms of scanout. The intro shows ~50 fps and one scene ~35–40 fps.
   **Run 15 (§15): −31% M33 instructions (front to back, full spans, faster
   fades), pixel-identical; not on hardware yet.**
   - Target: at most ~13 ms everywhere, so nothing is skipped.
   - Start from the cost model (`tools/gba_host/ppu_m33`) on the heavy scenes.
   - The scanout's ~3 ms a frame on core1 is worth a look too.
3. **core0 spikes.** The audio queue hides frames up to ~33 ms, but the causes
   are still there:
   - **VRAM-log overflows** (1,024 entries): up to 179 a window while walking,
     with core0 waiting up to 6.4 ms a frame. Log DMA runs as ranges to fit
     more into the same 8 KB.
   - **Native video-memory access:** while the PPU is deferred, native code
     reaches all video memory through C, a slow call per access.
   - **Map loads:** LZ77 HLE plus large DMAs land in one frame.
4. **SRAM for EWRAM.** Since the second frame buffer, EWRAM has only 5 of 64
   pages in SRAM. In some scenes native XIP misses tripled (native ~2 → ~4 ms).
   - Candidates to free SRAM: the deferred PPU's 8 KB log and 17 KB line ring.
5. **Flash: 8 KB free.** Moving EWRAM to PSRAM pushed ROM chunk 9 into flash,
   so any new PSRAM use leaves a ROM chunk with nowhere to go. Decide before
   adding anything:
   - the ESP32 image in the firmware (~1.5 MB; the user's call),
   - cold ROM chunks on SD, or
   - compressed ROM pages.
6. **Profiler cost.** `GBA_PROFILE` is on in device builds, and each bucket
   switch reads the XIP counters (~80 cycles). Make it lighter, or off for
   play.
7. **Clock drift (minor).** The audio clock vs the panel (0.004%) shows as a
   skipped frame every few minutes. If it's ever noticeable, lock them exactly
   with 738/739 samples a frame.
8. **Flicker when scrolling fast horizontally** (user, 2026-11-19). **Worked on
   in run 13 (§14): an area scale, switchable live.** Suspects:
   - **The 4:3 horizontal scale** (`a b c d e f → a a b c d d e f`): two of
     every six columns are doubled, and as the picture scrolls the doubled
     columns crawl over it, so it shimmers.
   - **Judder** from skipped or repeated frames.

   To tell them apart:
   - Check whether it happens in windows with 0 repeats and 0 skipped frames.
   - If it does, the scaler is the cause. Try a blended or filtered scale, or
     keep the doubled columns fixed to the screen.

### After that: beyond audio and video
- **Saves:** write the flash save back to SD (read-only today), and the cart
  RTC.
- **The real app:** GBA as an `emu_core` in the games loop, with the ROM
  picker, in-game menu, power-off save, resume and battery saver. Bluetooth
  audio then comes with the loop's `audio_render` hook.
- **Save states on the device:** the core already has them.
- **On-device translation:** the first launch builds the `.pp` from the user's
  ROM. Today it is built on the PC.
- **Recipe coverage:** the miss log while the user plays through (the user's
  2026-11-17 decision), fed back to `gen_recipe.py`.
- **Play Cartridge for a real Emerald cart:** needs v6 hardware.
- **A taller overworld view at today's scale:** on hold (the user, 2026-11-21).
  SRAM is the blocker (+53 KB); the trade-offs are in §15.

---

## 14. Resumed (2026-11-21): the picture's scale (run 13)

### Does the planned 320×288 view make this moot? No
The user asked whether the shimmer matters, given the plan to widen the view
to 320×288 like the Emerald 3DS ports.
- **Where the view is widened, yes.** The overworld would draw 1:1, with
  nothing scaled, so nothing shimmers.
- **Everything else stays 240×160:** battles, menus, the bag, the summary, the
  Pokédex, the intro and the title. They're either scaled 4:3 (and need this
  fix) or shown 1:1 in a box (§2 "Idea"). Only the overworld was ever planned
  to widen first.
- **The wide view is far off.** It needs:
  - a PPU that draws 2.4× the pixels (heavy scenes are 14–19 ms today at
    240×160);
  - a 180 KB frame, which only fits single-buffered, so no tear-free flips;
  - patches to the ROM's machine code: map streaming, camera, NPC spawning,
    windows. The 3DS ports are source ports that edit the decompilation's C;
    we can only patch through the recipe.
- **To decide before widening:** at 1:1 the overworld's pixels are 25% smaller
  than today's picture. If battles stay 4:3, the pixel size changes between
  screens.

### The fix: an area scale (`cores/gba/gba_scale.h`)
- **Why nearest shimmers:** `a b c → a a b c` doubles every 3rd column and
  every 3rd line. A 1-pixel feature is 2 output pixels wide on one phase and 1
  on the other two. While the picture scrolls, its width and brightness pulse
  2:1:1. The intro's bike ride (a row of pine trees scrolling fast) is the
  worst case.
- **The area scale** gives each output pixel the source pixels it covers, by
  area: `a b c → a, (a+2b)/3, (2b+c)/3, c`, and the same down the lines.
  - Every source pixel lands on 4/3 of an output pixel whatever its phase, so
    nothing pulses.
  - The price is a slight softness: half the columns (and half the lines) are
    blends.
  - Weights are 11/32 and 21/32. A flat colour comes out exact.
  - Two pixels a word: masks leave 5 spare bits above each colour field for
    the products. MUL/MLA and PKHBT/PKHTB are single instructions.
- **Three modes**, cycled live with **SELECT + UP** in the bench. 1–3 white
  squares above the picture for ~2 s say which.

  | Mode | Squares |
  |---|---|
  | nearest (run 12's look) | 1 |
  | area across, nearest down | 2 |
  | area both ways (**the default**, `GBA_BENCH_SCALE`) | 3 |

  - While SELECT is held, the game sees neither it nor UP.
  - A SELECT not used for the switch reaches the game on release, as a 4-frame
    press.
- **Rows become RGB565 once, right after the PPU draws them** (core1,
  `gba_scale_row_to565`).
  - The scanout reads every row ~2.7 times a frame, and it used to convert it
    each time.
  - The PPU and its gate are unchanged: the conversion is the bench's, after
    `gba_ppu_defer_step`.
  - In the single-buffer fallback, a row the scanout reads while the PPU is
    composing it shows in odd colours for one refresh. It already tears there.
- **GCC needed help** (the constants are hidden from it with an empty `asm`).
  Without that, each multiply by 11 or 21 became 2–3 shift-adds and the masks
  became runs of BICs: ~95 instructions per 6 pixels instead of 40. GCC also
  never emits PKHBT/PKHTB from C, so those are inline asm, with a C fallback
  for the host.

### Checked on the PC: `tools/gba_host/scale/run.sh`
- `run_tests.sh` runs it too (its last check), so the gate covers the scale.
- Frames: the intro's bike ride (4 in a row), the title and the main menu,
  made by `frames.script`.
- **`scale_test` (host):**
  - nearest is identical to plain nearest;
  - area across is within 1 colour step (5-bit units) of a floating-point area
    filter at every pixel, with mean −0.02;
  - area both ways is within 2 steps (two truncating blends), with mean −0.05;
  - flat colours are exact in every mode.
- **Shimmer, a 1-pixel line moved one source pixel at a time:**

  | | Its light varies | Its centre moves per step |
  |---|---|---|
  | nearest | 2.00:1 | 1.00–1.50 px |
  | area | 1.02:1 | 1.26–1.49 px |

  Down the lines, area across behaves like nearest; area both ways matches its
  across numbers.
- **The M33 build's picture is bit-identical to the host's** in every mode,
  which also checks the PKH asm. The harness is `m33_harness.c`, run by
  `ppu_m33/runner.c` (now with `PPU_M33_FB_BYTES`).
- **Cost (M33 instructions, 1 per cycle at 340 MHz):**

  | | Per refresh | Per GBA frame (2 refreshes + row conversion) | vs run 12 |
  |---|---|---|---|
  | run 12 (nearest, converting as it reads) | 0.88 ms | 1.77 ms | — |
  | nearest | 0.31 ms | 1.16 ms | −0.61 ms |
  | area across | 1.01 ms | 2.56 ms | +0.79 ms |
  | area both ways | 1.51 ms | 3.55 ms | +1.78 ms |

  - The row conversion is 0.54 ms of that, once per drawn frame.
  - Run 12's model said 1.77 ms where the device reported ~3.0 ms of scanout
    (black lines, scanvideo overhead and IRQs are outside the model). Expect
    the device's figures to be higher by a similar margin.
- **SRAM:** ~0.7 KB more code in SRAM (the row functions). No buffers: the
  in-between lines blend inside the across pass.

### What run 13 needs from the hardware (`build/gba_run13`)
- **The look:** the intro's bike ride, and walking or biking in the overworld,
  in each mode (SELECT + UP).
- **If area both ways still flickers** in a window with 0 repeats and 0 frames
  skipped, the cause is judder, not the scaler (§13, item 8).
- **The cost**, from the display line. It now prints the mode, "rows to RGB565
  … per drawn frame" next to the PPU, and the scanout per frame. Calm windows
  and the heavy ones (intro, the 40 fps scene) in each mode give the real
  numbers.
- **The load summary's EWRAM pages in SRAM**, in case the extra code cost a
  page.
- **Then decide the default.** Area both ways costs core1 the most, and heavy
  scenes will skip more until the PPU is faster (§13, item 2). The SMS/NES
  5:4 scale (`render_scanline_idx`) has the same kind of shimmer, and the same
  fix would apply.

### Run 13 on hardware (2026-11-21)
- **The user: "the shimmer seems gone, it just looks a bit jaggedy."** Area
  both ways the whole session (no switch in the log).
- **The cost is what made it jaggedy, most likely:** dropped frames, i.e.
  choppy motion. In the overworld after CONTINUE:

  | | Shown | Repeats per 5 s | core1 per frame |
  |---|---|---|---|
  | Run 9, calm windows | 59.7 fps | 0 | PPU 4.5–10.9 + scanout ~3.0 ms |
  | Run 13, overworld | 53–57 fps | 26–70 | PPU 9.6–10.1 + rows 0.73 + scanout 4.6–4.8 ms (idle 12–15%) |

  - A repeat holds a picture 25 ms instead of 17: a hitch in the scroll,
    several times a second.
  - The intro ran at 34–51 fps (PPU 12–15 ms per drawn frame).
- **The display's real cost:** the scanout went from ~3.0 to ~4.7 ms a frame,
  plus 0.73 ms of row conversion: +2.4 ms of core1 a frame. That's 1.35× the
  model's +1.78 ms.
- EWRAM had 4 of 64 pages in SRAM (run 9: 5).
- **Not settled:** whether "jaggedy" also means the still picture. At 4:3 the
  area scale draws a thin line crisp on one phase of the pattern and as two
  soft columns on the next, so edges alternate crisp and soft. The blends are
  in gamma-encoded values, so the soft phase also looks a little darker.

### Run 14 (built): core0 fills scanlines while it waits
- **Idea:** core0 idles ~7 ms a frame, waiting for room in the audio queue
  (~6 ms) and for core1's lines (`ppu_drain`, ~1.5 ms). Both waits now fill
  scanlines instead of spinning, so that share of the scanout leaves core1 at
  no cost to the game.
- **The hook:** `gba_ppu_wait` (gba.h), called by `ppu_drain` while it waits
  for an external worker. It is NULL on the host, so the gate is unchanged.
- **Order:** `gba_scanout_line` takes a line from scanvideo and moves the
  picture state on to it (refresh, picture edges, flips) under one spin lock,
  `gba_scan_lock`, then fills the pixels outside it.
  - scanvideo hands lines out in order and queues finished ones by line
    number, so two cores can fill at once.
  - core1's frame-done flip takes the same lock.
- **A flip right after a line is taken is safe:** it hands that line's buffer
  to the PPU, which starts at row 0 while the line reads its own row (~10 µs;
  the PPU reaches row 159 ~9 ms later).
- **Report:** the display line keeps core1's own scanout (for its idle %) and
  adds the total scanout per frame with core0's share.
- **Expect:** core0 to take ~40–50% of the lines (its idle share of the
  frame), ~2 ms off core1, and the overworld back at 59.7 fps in area both
  ways. The intro needs the PPU itself to get faster (§13, item 2).

### Run 14 on hardware (2026-11-21): smooth again
- **The user: "better now, a lot more smoother".** The keeper is area both
  ways, the default (3 squares).
- **The overworld, area both ways:**

  | | Run 13 | Run 14 |
  |---|---|---|
  | Shown | 53–57 fps | 58.5–59.7 fps |
  | Repeats per 5 s | 26–70 | 0 in most windows, 13 at worst |
  | Scanout per frame (all) | 4.6–4.8 ms, all core1 | 4.5–5.1 ms, 38–45% by core0 |
  | core1's own scanout | 4.6–4.8 ms | 2.5–3.2 ms |
  | core1 idle | 12–15% | 18–24% |

- **The modes in one spot** (each 59.7 fps, 0 repeats): core1 idle 24% in
  area both ways, 28–29% in area across (scanout ~2.7–3.2 ms vs ~4.5 ms, all
  cores). The nearest window was mixed with a switch, so it has no clean
  figure.
- **The intro:** 46.9 fps, up from 34–38 in run 13 (run 9: 49.8). The PPU, at
  13.5 ms per drawn frame, is what's left.
- **CONTINUE is unchanged:** core0-bound, 17.9 ms a frame and 15,078 fast
  timer reads a frame (the wireless-adapter wait). 37.6 fps shown, 86 sound
  underruns (§13, item 1).
- **Load:** unchanged. EWRAM 4 of 64 pages in SRAM, flash 4 KB free. The
  `[ALLOC] ... spilled/FAILED` lines at boot are the allocator wrapper logging
  the loader's PSRAM-first tries for the 1 MB ROM chunks: expected.

---

## 15. Run 15 (2026-11-21): CONTINUE without the drag, and a faster PPU

### The RFU timer wait, charged lap-free (`twait`, gba.h / gba_cpu.c)
- **The loop:** AgbRFU_checkID's `while (TMxCNT_L < 32);` at **0x082E6DCC**,
  three instructions that branch back to themselves. Timer prescaler 1024, so each
  wait is ~2 ms, and it repeats 8 × maxTries times while it looks for a
  wireless adapter (at boot and on CONTINUE).
  - Native code polled it through the slow path: 15k timer reads a frame and
    ~18 ms frames on the device (the run 13/14 CONTINUE windows), with sound
    underruns.
- **The fix:** the loop head is an interpreter stub (like WaitForVBlank's
  `idle_pc`), and at it the interpreter charges in one go every lap that would
  read the same count.
  - Each lap only rewrites r0 and the flags, the same way for the same count.
  - Laps are skipped only inside the slice, with budget to spare, and with no
    IRQ pending.
  - The three opcodes are checked, and r4 must point at a running, non-cascade
    timer.
- **The bug it had first:** a lap measured across a slice boundary included a
  sound-FIFO refill DMA stall (~20 cycles), so laps were charged at the wrong
  cost. Now a lap is only measured between two arrivals in the same slice
  (`twait_slice`).
- **Exact, shown three ways:**
  - `GBA_HOST_NO_TWAIT=1` against on: boot state hashes equal every frame,
    CONTINUE state hashes equal every 10 frames, the same pictures, and the
    same guest instruction count (38,709 a frame);
  - 3.38M laps skipped in the CONTINUE script;
  - the gate: ALL PASS.
- **Plumbing:**
  - `.pp` version 3: the header has `twait_pc`. **The device needs the new
    `emerald.pp` on the card**; the old one is refused.
  - States version 5.
  - The bench prints "timer-wait laps skipped" per frame.

### PPU: −31% M33 instructions, pixel-identical
Cost model (`tools/gba_host/ppu_m33`) on fresh snapshots, M instructions per
frame:

| Snapshot | Before | Full spans + bank | Front to back | + fades, opaque spans | + final pass |
|---|---|---|---|---|---|
| Overworld (the user's save) | 2.58 | 2.19 | 1.93 | 1.75 | **1.74** |
| Overworld, walking | 2.64 | 2.26 | 2.00 | 1.82 | **1.82** |
| Intro forest | 2.61 | 2.14 | 1.75 | 1.68 | **1.68** |
| Intro bike ride | 2.58 | 2.26 | 2.14 | 1.98 | **1.96** |
| Title | 1.57 | 1.51 | 1.58 | 1.50 | **1.11** |
| Average | 2.39 | 2.07 | 1.88 | 1.75 | **1.66** |

1. **Full 8-pixel spans** get their own unrolled loop, with no per-pixel
   length test (GCC had put one between every pixel). Colours are read through
   the tile's palette bank pointer.
2. **Front to back** on lines that can't blend (`paint_bgs_1`).
   - Overdraw was 2.2× in the overworld and 2.65× in the intro forest. The
     bottom layer is fully opaque and mostly hidden.
   - The frontmost opaque pixel wins either way. A pixel is free while its
     `top_lp` still holds the backdrop marker 0x45.
   - An 8-pixel span that's all taken skips its map and tile fetches.
3. **Smaller wins:**
   - no "taken?" checks until some layer on the line has painted (the
     overworld's BG0 is empty);
   - 8 opaque pixels on 8 free ones go in with no tests, the layer bytes 4 at
     a time;
   - SWAR brighten/darken (checked equal on all 65,536 values × evy 0–16).
4. **The final pass is split:** the sprite pass runs over its own columns
   only, and the fade pass skips the per-pixel window test when the window is
   uniform. The title went from 1.50 to 1.11.

- **Verified:** every frame of boot, newgame, battle and CONTINUE (23,669)
  matches `ppu_frames.sha1`; the gate is ALL PASS.
- **Cost:** +3.2 KB of SRAM code (19.1 → 22.4 KB).
- **The tool:** `ppu_m33/runner.c` gained `PPU_M33_HOT=function`, a
  per-instruction histogram of one function.
- **Left for another round:** sprites in the bike ride (19 plain sprites,
  several 64×64: `render_objs` 0.56M) and the per-span skeleton (~19
  instructions for every span of every layer).

### Run 15 on hardware (2026-11-21): both fixes work
The user: "good". The new `.pp` went into flash in 59 s (958 of 1,406
sectors), and the ROM chunks were re-tagged.

| | Run 14 | Run 15 |
|---|---|---|
| CONTINUE | 37.6 fps, 86 sound underruns, core0 17.9 ms a frame, 15k fast timer reads | **59.4 fps, 3 underruns, 9.7 ms**, 20 fast timer reads, 10,344 laps skipped a frame |
| Boot (RFU check) | 38.4 fps, 31 underruns, 1,544 fast timer reads | 39.1 fps, 23 underruns, 10 fast reads (1,456 laps skipped); still interpreter-bound (9.5 ms) |
| Intro | 46.9 fps, PPU 13.5 ms per drawn frame | **52.5 fps, PPU 9.85 ms** (−27%) |
| Overworld | PPU 9.4–10.1 ms, core1 idle 18–24% | **PPU 7.6–8.0 ms** (−20%), idle 27–32%, 59.5–59.7 fps |

- **The model said −31%; the device gave −20 to −27%.**
- **One cost: EWRAM 3 of 64 pages in SRAM (was 4).**
  - The new code took 4 KB of SRAM: the heap went from 257 to 253 KB.
  - Placement keeps `GBA_SRAM_RESERVE` (12 KB) free and found ~15 KB, about
    1 KB short of a fourth page.
  - Page 2, the busiest gHeap page and fourth hottest overall, now lives in
    PSRAM. Overworld native time went from 3.3–3.7 to 3.7–4.3 ms, and XIP
    misses from ~8.1k to 8.9–9.9k a frame.
  - **To win it back,** trim ~1 KB of SRAM code (e.g. the rarely used mosaic
    and bitmap renderers to flash, or the scaler's unused nearest and
    area-across rows), or lower the reserve by 1–2 KB.
- **core0 in the overworld read 10–14 ms a frame** (run 14: 9.4–11.8), mostly
  waiting on VRAM-log syncs: 46–209 log-full events a window, against 21–60.
  - The DMA bucket was up too, so this session probably scrolled the map more.
  - No underruns.
- **The intro still drops frames** (71 repeats, 36 not drawn) with core1 30%
  idle on average: bursts. The bike ride's sprites (`render_objs`) are the
  next PPU target.

### A taller overworld at today's scale: ON HOLD (2026-11-21)
**The user put this on hold: memory is too tight.** Explored, not built.

**The idea (the user's):** keep the 4:3 scale, so characters keep their size,
and fill the black bars above and below with more map: a 240×216 view, which
scales to exactly 320×288. That's 56 more rows, 3.5 metatiles: 13.5 rows of
map instead of 10. The 3DS ports compile the decompilation's C, where a
bigger view is constants plus fixes. We can't ship that code, so we render
more of what the game already draws and patch a few constants through the
recipe.

**Why it's feasible at all.**
- `DrawWholeMapViewInternal` (field_camera.c) keeps a 16×16-metatile ring,
  256×256 px, around the camera.
- The picture is a 240×160 window into it, starting 8 px down
  (`VOFS = yPixelOffset + 8`).
- The 88 rows below that window cover the 56 needed, and the game keeps them
  current as the camera moves.
- So lines 160–215 can be drawn from line 159's registers with no change to
  the game's map code.

**The trade-offs:**

| | What it costs | Notes |
|---|---|---|
| **SRAM (the blocker)** | Two 240×216 frames: 207 KB vs 154 KB now, **+53 KB**; ~10 KB free after run 15 | Options below; none is free |
| core1 time | PPU, scanout and row conversion +35% in the overworld: ~13 ms of 16.7 (estimate after run 15) | Fits, with less headroom for weather and crowds |
| NPCs | Hidden once a sprite's top is at y ≥ 176 (`UpdateObjectEventOffscreen`): they'd vanish in the bottom 40 rows | Patch the constant to 232. Field-effect sprites likely the same. They already spawn far enough down (`TrySpawnObjectEvents` +2 rows) |
| Player position | The extra rows all come below the player, who sits ~28 px above centre | Centring needs the map drawing origin moved (a patch) |
| Message box | Floats 56 px above the bottom | Move its window template (a patch), or live with it |
| Other screens | Battles, menus and the bag stay 240×160, letterboxed | The picture changes height at every battle and menu. The game state picks per frame (main callback == overworld) |
| Raster effects, weather | Lines 160–215 reuse line 159's registers; weather sprites cover 160 rows | Mostly invisible in the overworld; rain and snow would stop short |
| Recipe | Needs a new "patch these bytes" entry; it only lists code today | Legal model unchanged: our bytes at the game's addresses |

**Where the SRAM could come from:**

| Option | Frees / saves | Costs |
|---|---|---|
| EWRAM's 4 SRAM pages to PSRAM | 16 KB | core0 slower: native XIP misses rose 2–3× when EWRAM pages moved before (run 9) |
| Shrink the deferred PPU's VRAM log (8 KB) and line ring (17 KB) | up to 25 KB | core0 waits on core1 more; the log already fills 20–60 times per 5 s in the overworld |
| Double-buffer rows 0–159 only, race the beam on rows 160–215 | needs +27 KB instead of +53 | The bottom band tears when core1 runs late |

No single option covers +53 KB. The cheapest combination that fits is the
shared bottom band (+27 KB) plus EWRAM's pages to PSRAM. That trades core0
speed and some tearing for the view.

**What would un-hold it:** SRAM freed elsewhere. For example, smaller
deferred-PPU buffers once the PPU is fast enough that core0 rarely waits, or
other statics moved out. Or the user accepting the shared-band compromise.

**2026-11-28: the plan to un-hold it is §19** (statics out of SRAM, and a
band pool that needs +15 to +28 KB instead of +53).

---

## 16. Run 16 (2026-11-23): EWRAM's fourth SRAM page back

Next-up item 1 from §13. Run 15 left placement about 1 KB short of a fourth
EWRAM page. Its log ("238 KB used of 253") rounds both numbers down, so the
real free space before page 4 was anywhere above 14 KB, against the 16 KB the
check needs (`GBA_EWRAM_PAGE` + `GBA_SRAM_RESERVE`). Run 16 frees enough to
cover the worst case, without touching the reserve:

| Change | SRAM back |
|---|---|
| `render_text_bg`, `render_affine_bg`, `render_bitmap_bg` (gba_ppu.c) out of SRAM: `noinline`, not `GBA_HOT`. Only BGs with a horizontal mosaic and the bitmap modes use them. They were inlined into `gba_ppu_draw_line` (5.0 → 3.7 KB) | ~1.3 KB |
| The bench's scale switch (SELECT + UP, the 1–3 squares, nearest and area-across rows) removed: area both ways only. SELECT goes straight to the game again | ~0.2 KB |
| The game-region tail's scrap past its last whole EWRAM page (1,064 B after VRAM + 2 pages) handed to the SRAM heap (`sfe_mem_sram_add_region`) before placement, so it counts toward the reserve | ~1.0 KB |

- **Heap start:** 0x2003BCCC → 0x2003B70C (−1,472 B of code) plus the 1 KB
  scrap pool: about 2.5 KB in all. Worst case: just over 14 KB free before
  page 4 in run 15, about 16.5 KB now.
- **Considered, not done:** moving `paint_line` out of the SRAM painters saved
  only ~46 B (the call cost nearly what the inlined loops did). Lowering the
  reserve wasn't needed.
- **`gba_scale.h` is unchanged:** `tools/gba_host/scale` still checks all
  three modes. The device only compiles the area path, so the nearest row
  isn't emitted.
- **The log now prints exact bytes:** "SRAM after the machine: … N B free
  (reserve 12288) … game-region scrap to the heap 1064 B | next EWRAM page
  N B short". This means no more guessing from rounded KB.
- **The `.pp` is unchanged** (version 3; the helper blob and the recompiler
  didn't change). `build/gba_run15/emerald.pp` stays on the card.

**What to look for on hardware (`build/gba_run16`):**
- the info block: "EWRAM 4/64 pages SRAM" (was 3), and the new SRAM line;
- overworld native time back to run 14's 3.3–3.7 ms (run 15: 3.7–4.3), and
  XIP misses back toward ~8.1k a frame (run 15: 8.9–9.9k);
- the mosaic effects still look right: they now run from flash, so they're a
  little slower, but they're rare.

### Run 16 on hardware (2026-11-23): the page is back
- **EWRAM 4/64 pages in SRAM** (run 15: 3). The new log line: "14032 B free
  (reserve 12288) … scrap 1064 B | next EWRAM page 2352 B short". So page 4
  went in with ~1.8 KB to spare, and run 15 had been ~0.8 KB short. A fifth
  page needs another 2.4 KB.
- **The overworld did NOT get faster:** native 4.17 ms, 9.5k XIP misses a
  frame. That's inside run 15's range (3.7–4.3 ms, 8.9–9.9k). The "+0.5 ms
  from page 2 in PSRAM" read in §15 was probably the scene, not the page.
  Native misses are mostly code fetch.
- **The overworld's real core0 cost is now the VRAM log:** 153–222 log-full
  waits a window. That's 2.4–3.4 ms a frame of core0 waiting on core1, plus
  DMA ~1 ms. core0 reached 12.6–13.8 ms of 16.7, yet showed 59.5 fps with 1
  repeat and 0 underruns. That leaves ~3 ms of headroom (§13 "Still to fix"
  item 3).

| Window | fps shown | Notes |
|---|---|---|
| Boot (RFU check) | 39.1 | interpreter 9.5 ms, as run 15 |
| Intro | 55.3 (run 15: 52.5) | PPU 9.08 ms per drawn frame (9.85); 43 repeats, 22 not drawn |
| Title → CONTINUE | 57.6 | 10,377 laps skipped a frame, 4 underruns, 9 not drawn |
| Overworld ×2 | 59.5 | 1 repeat, 0 underruns; PPU 7.3–7.5 ms, core1 idle 34–35% |

---

## 17. GBA as an emulator core (decided 2026-11-23)

**The user's call:** port GBA into the games loop like GG, SMS and NES, not
keep growing the bench. The shell then brings, for free: the ROM picker, the
in-game menu, `.sav` write-back (`save_battery`), save states, power-off save,
Exit & Save → Resume, battery saver, turbo, screenshots, Archive and Bluetooth
audio (`audio_render`). The bench-only save write-back that was started is
dropped. Follow [adding-a-core.md](adding-a-core.md): steps 1, 3–6 are done
(in-house core, host gate, bench). Left: step 2 (the memory plan), 7
(integrate), 8 (verify), 9 (paperwork).

### The memory plan (measured from the run 16 build)
| Part | Where | Size | Budget |
|---|---|---|---|
| GBA hot code (`GBA_HOT`, scale rows, line hand-off) | `.game_core_gba` slice (was `.time_critical`, in SRAM for every app) | ~44.4 KB | GB's code slice 44.8 KB |
| `gba_t` + recompiler ctx + the core's statics (PPU line arrays 6.9 KB, BIOS 4.6 KB, pp 1 KB, io 0.3 KB) | `.game_bss_gba` slice | ~56 KB | GB's state slice 58.2 KB |
| VRAM, two RGB565 frames, deferred-PPU log + line ring | Heap, laid over the shell's display buffers (`fb0`–`fb2` 138 KB + `lvgl_fb` 46 KB + `lv_buf1` 46 KB) for the session | 96 + 154 + ~26 KB | ~283 KB with the free heap |
| EWRAM hot pages | What's left over the reserve, plus the region's shared-code area (4.5 KB: one page) while the game runs | 1–2 pages (bench: 4) | Run 16: page 4 made no measurable difference; pages 1–2 (sprites, palette buffer) may |
| ROM, the rest of EWRAM, save chip, BIOS stub | PSRAM / flash cache, as the bench | — | PSRAM held by the shell (picker list, prefetch) must be freed first |

- **The in-game menu** needs `lvgl_fb` and `lv_buf1` back while it's open. The
  game is paused then, so they borrow the two GBA frames. A frame is redrawn
  when play resumes.
- **Moving the code out of `.time_critical` gives ~43 KB of SRAM back to every
  other app** (it's only there in bench builds today).

### Phases
1. **Slices.** `.game_core_gba` / `.game_bss_gba` in linker_custom.ld (the
   MAX()es, NOCROSSREFS). `GBA_HOT` points at the slice. Big statics go in
   `GBA_BSS`. The bench copies the slice in itself (it runs before
   `load_game_ram()`); VRAM leaves the region. Gate: `objdump -h` within budget,
   `.bss` starts at `__game_ram_end__`, host gate ALL PASS, bench on HW.
2. **Loader.** `EMU_SYS_GBA` / folder `GBA` / `.gba`. The picker lists it.
   Launch: SHA1 = clean US Emerald, else a clear "not supported". The `.pp`
   check / flash-slot write and ROM chunk placement move out of the bench into
   one shared loader (+ the flash cache tag), with a progress screen on the
   slow first launch. The `.pp` still comes from the PC (`GBA/emerald.pp`)
   until the on-device translator exists.
3. **Display.** A GBA mode in core1's `render_loop`: the area 4:3 scale,
   tear-free flips at the panel rate, PPU line steps on core1 between
   scanlines, core0 filling scanlines while it waits. CRT modes, top padding,
   the menu overlay, screenshots and the backdrop via `fb_view_*`.
4. **Adapter `gba_core.h`.** Input (no L/R buttons on the device: unmapped at
   first; Emerald's own "L=A" option covers most uses), audio render / drain
   (battery saver keeps register writes), frame skip, `.sav` = the 128 KB
   flash in `GBA/Saves/<game>/save.sav` (the RTC offset in mGBA's 16-byte
   footer, so the file still works in mGBA), states (gba_state v3, taken at
   the frame boundary with core1's lines drained), `clock_sync` = the real
   wall clock (the bench's fixed time goes), `session_end`.
5. **Verify** (adding-a-core.md §8) + GB/NES regression, then paperwork.

### Phase 1 built (2026-11-23, run 17: `build/gba_run17`, not on hardware yet)
- **linker_custom.ld:** `.game_core_gba` / `.game_bss_gba` beside GB's, GG's
  and NES's, in the MAX()es and NOCROSSREFS. **Gotcha:** GB's patterns were
  `*(.game_core_gb*)` / `*(.game_bss_gb*)`, which also swallow
  `.game_core_gba.*`. The first build put all of GBA into GB's slice (88 KB).
  GB's patterns are now `.game_core_gb .game_core_gb.*` (GB only ever uses
  `.game_core_gb.walnut_cgb`, `.game_bss_gb.gb`, `.game_bss_gb.evq`). Never
  name a core's sections with another core's name as a prefix without
  checking the patterns.
- **`GBA_HOT`** → `.game_core_gba.<name>`. **`GBA_BSS(name)`** (after the
  declarator, as `GG_BSS`) → `.game_bss_gba.<name>`, for the PPU's line
  arrays, the BIOS sine table and LZ77 window, the pp lookup cache and the
  flat ROM map. `obj_lo` / `obj_hi` / `obj_ncand` have initialisers, so they
  stay in `.data`, and the new `gba_ppu_reset()` (called by `gba_reset`) puts
  them back each session.
- **Sizes:** code **43,592 B** (GB 44,824), state **43.6 KB machine + core
  statics = 56,248 B** (GB 58,224). The region is unchanged (107,568 B), GB's
  slices are byte-identical, and `.bss` starts at `__game_ram_end__`. Bench
  builds: `.data` 77 → 32 KB, heap start 0x2003B70C → 0x2002DB44 (+55 KB).
  Normal builds (`GBA_BENCH 0`): the GBA slices are empty, nothing changes.
- **The bench** copies the slices in at the top of `gba_bench_load`. `gba_t`
  and the ctx are statics in the state slice. VRAM is `malloc`'d (must be
  SRAM, else "no 96 KB SRAM block for VRAM"). EWRAM's hottest pages fill the
  region's unused spans first: the shared-code area (4.5 KB = 1 page) and
  GBA's slack in both slices, with each span's remainder going to the heap.
  The SRAM line now also prints "EWRAM pages in unused game-region space N".
- **Checks:** host gate ALL PASS. `region_scan.py`: the GBA entry veneers are
  called only from GBA's own flash code and the bench.
- **On hardware, check:** it boots and plays as run 16 did; EWRAM pages in
  SRAM (run 16: 4); overworld fps / core0 ms unchanged.

### Run 17 on hardware (2026-11-23): horizontal-line glitches = tearing
- **The user saw horizontal lines.** The log said "1 frame (no SRAM for a
  2nd: it tears)", and `calloc(76800) spilled to PSRAM` (the second frame;
  GCC folds malloc + memset into calloc). EWRAM got 23 pages instead, from
  the space the frame didn't take.
- **Cause: fragmentation, not total size.** After freeing the display
  buffers the heap is 295 KB free, but in two holes: ~225 KB and ~70 KB (the
  boot allocations sit between them, and phase 1's extra 55 KB landed in the
  second). VRAM 96 KB + two 77 KB frames = 250 KB fits neither. Before phase
  1, VRAM was in the region, so this never came up.
- **Fix (run 17b, same folder):** each frame is two pieces, rows [0, 81) and
  [81, 160), ~38 KB each. `gba_t.frame_buf_b` / `frame_split` (in the part
  `gba_reset` keeps; kept across state loads), set through `gba_memory_t`.
  Every row access goes through `gba_frame_row()` (always inlined).
  - The split is a multiple of 3, because the area scale reads rows in threes
    (`gba_scale_area_line(d, row_3g, k)`). `gba_scale_line` is unchanged for
    the host checks.
  - Expected packing: VRAM + 3 pieces in the big hole, 1 piece + the deferred
    PPU (27.5 KB) in the other. That leaves ~2 heap EWRAM pages + 1 in the
    region.
  - The log now also says where the deferred PPU and VRAM landed.
- **The host splits the frame too** (81 rows, allocated apart), and hashes and
  writes screenshots row by row (FNV is byte-sequential: same digests). A
  contiguity assumption now fails the gate on the PC, as EWRAM's page
  scramble does. The ppu_m33 harness sets `frame_split = GBA_H`.
- **Also fixed:** the scanout's black lines outside the picture compiled to a
  `memset` call, and `memset` is in flash. core1 scanout reaching XIP is the
  known white-line hazard. A zero GCC can't see keeps the loop inline. The
  scanout and core1 loop now call only SRAM (checked in the disassembly).

**Run 17b on hardware: still tearing in places.** Still "1 frame". Halves
weren't enough: the heap is at least three holes, ~225 + ~54 + ~16 KB. With
VRAM 96 + four ~38 KB halves + the deferred PPU 27.5 KB, the big hole would
have to take 238 KB. In total there is room: ~18 KB over the need, as in run
16. **Run 17c:** `gba_t.frame_rows` is a table of 160 row pointers (it
replaces `frame_buf` and the split). The bench stores each frame as six bands
of 27 rows (~13 KB, a multiple of 3) and allocates largest first: VRAM, the
deferred PPU, then the bands. At 13 KB granularity a hole wastes under 13 KB.
The log probes and prints the holes ("SRAM holes before the machine") and
"frame bands in SRAM n/12". The host frame is six bands too, allocated last
first. **Lesson for the games loop:** after boot the SRAM heap is several
holes, so never ask it for one big frame; give every big buffer a form that
packs.

**Run 17c on hardware (2026-11-24): tear-free, phase 1 PASSES.** The user saw
no tearing. Log: "2 frames (tear-free)", bands 12/12 in SRAM, deferred PPU
and VRAM in SRAM, **EWRAM 4/64** (1 region + 3 heap, same as run 16), 12,676 B
free, next page 3,708 B short.
- **Overworld:** 59.3–59.7 fps, 0–5 repeats; core0 9.7–13.9 ms (the worst
  window: 4.1 ms waiting on VRAM-log syncs, 187 a window); PPU 7.2–7.7 ms;
  core1 idle 30–35%.
- **Intro:** 51.1 fps. **CONTINUE:** 56.5 fps.
- **Sound:** 0 underruns in 6 of 8 windows. 1 in the intro, 3 around
  CONTINUE (as run 15), and 23 in the boot RFU check (interpreter-bound,
  known).
- **The hole probe printed nothing:** TLSF rounds a big request up to its size
  class, so "largest block − 64 B" didn't fit the block and spilled. It now
  asks for 15/16 of it.

### Parked 2026-11-24 (after phase 1)
- **Resume with phase 2** (the loader, above).
- **Not committed** at the time (since committed by the user: 5059404,
  f64b4ee): runs 16–17c. That's linker_custom.ld, `cores/gba`
  (gba.h, gba_ppu.c, gba_io.c, gba_bios.c, gba_pp.c, gba_state.c,
  gba_scale.h), gba_bench.h, `tools/gba_host` (gba_host.c,
  ppu_m33/harness.c), docs/adding-a-core.md and this doc.
- **Host gate:** ALL PASS.
- **Firmware:** `build/gba_run17`. The image on the card is unchanged
  (`.pp` v3, run 15's).
- **Local toggles:** `GBA_BENCH 1`, `BOARD_REV_6 0`.

### Phase 2 built (2026-11-24, run 18: `build/gba_run18`, not on hardware yet)
The loader is shared now, and Emerald launches from the ROM picker. The
adapter (phase 4) doesn't exist yet, so after the load a picker launch hands
over to the bench's loop: picture, sound and buttons as in run 17c, but no
in-game menu and no saves written. The power switch ends it. Everything is
still behind `GBA_BENCH`; phase 4 gives GBA its own flag.

- **`gba_load.h` (new)** has what was in the bench, used by both ways in: the
  slot, the flash cache tag, CRC-32, the flash writes, `gba_load_image()` and
  `gba_load_rom()`. The bench keeps the machine's memory placement, which runs
  between the two (the machine takes its PSRAM before the ROM chunks do).
- **Only the clean US Emerald runs.** The checks, cheapest first:
  - In the picker, `load_cart_rom_file()` → `gba_launch_check()`:
    - the file is 16 MB and its header is `POKEMON EMER` / `BPEE` / `01` /
      version 0;
    - the firmware ends below the slot;
    - `GBA/emerald.pp` is there and is an image for this slot, these helpers
      and the Emerald SHA-1.
    - A refusal stays in the picker with the reason on the bottom bar
      (`g_rom_load_why`): "Emerald (US) only", "No GBA/emerald.pp",
      "emerald.pp: rebuild it", "emerald.pp: other ROM".
  - On the full load, `gba_load_rom()` reads the whole file in order and
    hashes it (SHA-1, in-house, ~1 s for 16 MB). It reads each chunk's stored
    bytes into PSRAM or flash, then the chunk's tail, which must be all fill.
    The tag is written only if the hash is the clean Emerald's.
  - **Tag version 2:** v1 tags were written without the hash check, so the
    first launch on run 18 takes the full path once. Quick launches trust the
    tag (same file name, size and FAT date/time) and hash nothing.
- **The picker:** `.gba` files in `GBA/` join the list (`ROM_PF_SCAN_GBA`,
  after NES). `EMU_SYS_GBA` has the folder `GBA`.
  - A launch looks like any other ROM load: the panel goes dark. The full
    path just stays dark longer (flash is written only with core1 reset, so
    the panel can't show progress).
- **main.c:** right after `restart_rom:`, `g_emu_sys == EMU_SYS_GBA` →
  `gba_bench_play(active_rom_filename)` (never returns). It turns off the
  watchdog, releases the ESP and runs the bench on that file. LEFT at
  power-on still runs the first `.gba` in `GBA/`.
- **From the picker, the bench still takes the game region's shared-code
  area for an EWRAM page.** That area holds `load_cart_rom_file()`, and
  nothing calls it again because the bench never returns. Phase 4's
  `session_end` must copy the shared code back in (`load_game_ram()`'s first
  half) before the picker runs again.
- **Checks:** builds with `GBA_BENCH` 1 and 0 (0: syntax check of main.c).
  `.bss` starts at `__game_ram_end__`. The shared code is 4,896 B (one EWRAM
  page + a scrap, as before). SHA-1 checked on the PC against the ROM
  (f3ae0881…) and the FIPS test vectors. The header check accepts the ROM
  and turns it away with one byte changed. `cores/gba` is untouched (host
  gate not needed).

**Run 18 on hardware: FAILED, every picker launch rebooted.** Run 18 had a
"First launch: 1-2 min / Screen stays dark" note on the picker's bottom bar
with a `sleep_ms(2500)` after it. The picker arms a 2 s watchdog for its
whole session, so the pause rebooted the device before the load began. No
load ever finished, so no tag was written, and the note came back on every
launch. The note also collided with the bar's layout. **Run 19
(`build/gba_run19`):** note, pause and `gba_setup_cached()` removed.
Rule: anything that blocks inside the picker must feed the watchdog.

**Run 19 on hardware (2026-11-24): loads and plays, but TEARS.**
- **The load:** the full path took 52.4 s, with 693 sectors rewritten and
  the SHA-1 clean. The tag was written. Chunks `PPPPPXFFFF.PFFX.`; 4 KB of
  flash left free.
- **Memory:** "1 frame (no SRAM for a 2nd: it tears)", EWRAM 10/64 pages in
  SRAM. SRAM holes before the machine: 225 + 17 + 14 + 2 KB, against 17c's
  ~225 + 54 + 16. After the display buffers were freed, 62 KB was still in
  use, against 15 KB on the power-on path.
- **The 47 KB is the picker's background.** `lvgl_set_last_exit_bg_from_sd`
  puts the last game's screen (160×144 RGB565 = 46,080 B) in SRAM, as
  `g_bg_pix`, and keeps it when a game starts.
- **The fit:** the display needs VRAM 96 KB (one block) + the deferred PPU
  27 KB + two frames of 6 bands (75 KB each) = ~273 KB. 258 KB of holes
  can't hold that; ~303 KB can, whether or not the freed block merges with
  the 225 KB hole.
- The log's "frame bands in SRAM 12/12" was misleading: with one frame, it
  counted frame 0's bands twice.

**Run 20 (`build/gba_run20`):**
- `gba_bench_play` frees the picker's background before the load. It nulls
  `g_bg_img`/`g_bg_fade` first, because LVGL never draws again and the
  object can be stale.
- The band count only counts distinct bands.
- START-resume of a refused `.gba` shows the reason, as A does.

**Bottom bar check (run 20):** I measured the messages with the bar's font
(Nunito Sans Medium 10, kerning applied). The bar's content area is 134 px;
the left label starts at x = 18.
- Widths: "Emerald (US) only" 86 px, "No GBA/emerald.pp" 95,
  "emerald.pp: rebuild it" 101, "emerald.pp: other ROM" 111,
  "Firmware too big for GBA" 121 (ends at x ≈ 139 < 160).
- The right label is empty with every one of them.
- The page dots (5 px, centred on the rule) reach 2 px below it; the
  tallest glyph starts 4 px below it. No overlap.
- Run 18's note collided because its left (~95 px) and right (~85 px)
  labels overlapped each other.

**On hardware (run 20), check:**
1. Launch from the picker. Run 19 already wrote the tag, so this should be
   the quick path: "SHA-1 skipped (tag)".
2. **Tearing:** the status line says "2 frames (tear-free)". "heap after
   freeing the display buffers" is ~17 KB used (run 19: 62). "SRAM holes"
   look like 17c's (~225 + 54 + 16), and EWRAM is about 4/64 pages in SRAM.
3. A `.gba` that isn't Emerald (or a renamed file) stays in the picker with
   "Emerald (US) only".
4. Power-cycle and launch again: still quick.
5. LEFT at power-on still works.

**Run 20 on hardware (2026-11-24): PHASE 2 PASSES.** A launch from the picker
loads and plays with no tearing (the user confirmed).

### Parked 2026-11-24 (after phase 2)
- **Resume with phase 3:** a GBA mode in core1's `render_loop`.
- **Then phase 4:** the `gba_core.h` adapter. Its `session_end` must copy the
  shared code back in before the picker runs again. The picker's background
  must also stay freed (or be reloaded afterwards) in any GBA session.
- **Rules learned in phase 2:**
  - Anything that blocks in the picker feeds its 2 s watchdog.
  - Any new way into the core gets its heap checked against the last good
    run, with the fit arithmetic done, before it goes to hardware.
  - No on-screen text the user hasn't approved.
- **First-launch wait: no note now (decided 2026-11-24).** The full load
  (~52 s, dark) runs only when the ROM file or the `.pp` changes. For now
  the `.pp` comes from the PC, so whoever copies it knows a load is coming.
  - The wait gets its screen when the on-device translator does (E4: "a
    first-launch recompile progress screen"). The screen covers the whole
    first launch: translating, writing the image, writing the ROM chunks.
  - It must stay lit with live progress. A static "takes a while" line
    before a dark panel doesn't help.
  - **The design problem:** flash is written only with core1 reset
    (`shutdown_lcd(.., true)`), and that is why the panel goes dark. To keep
    it lit, either:
    - (a) core1's scanout and everything it calls, IRQs included, run from
      SRAM only, with core1 held off flash for each sector write
      (`flash_safe_execute` / multicore lockout); or
    - (b) core1 is restarted between batches of writes to redraw the
      progress, which flickers and costs time per batch.
    - Prefer (a). The bench's scanout is already SRAM-only (checked in the
      disassembly, run 17); the progress drawing would have to be too.
  - Any text on it is shown to the user before it's built.
- **Firmware:** `build/gba_run20`. The flash tag on the device is v2, written
  by run 19.
- **Not committed:** the run 19/20 changes (gba_bench.h, gba_load.h, sd.h,
  this doc). `GBA_BENCH 1` and `BOARD_REV_6 0` are still local toggles.

### Phase 3 built (2026-11-24, run 21: `build/gba_run21`, not on hardware yet)
The GBA picture now runs on the shell's core1. The bench no longer launches
its own core1 loop: it starts the panel with `start_lcd(false, true)`, as
any session does, and core1's `render_loop` hands its loop to the GBA picture.
(Runs 19/20 were committed by the user since: 414af15, ff21c85, 832ea07.)

- **gpu.h, the external picture (`fb_ext_t`).** A system whose picture core1
  builds between scanlines registers `core1_run`, `view_row` and its size
  with `fb_ext_begin()`. While `fb_ext` is set and the menu is shut,
  `render_loop` calls `core1_run()` at the top of its loop. `core1_run()`
  returns:
  - at once (`fb_ext_stop()`) for SD work, a display freeze or
    `fb_ext_end()`. `render_loop` then parks as usual;
  - for the menu (`show_gui`), once every captured line is drawn. So a save
    state taken from the menu (`gba_ppu_sync`) never waits on core1.
  - Back in `render_loop`, the rest of that refresh is black
    (`ext_resync`), so the menu's first refresh starts at the panel's top.
  - `fb_view_*` (screenshots, the picker backdrop) read the GBA frame through
    `view_row`: 240×160 RGB565.
  - `fb_ext_end()` waits until core1 is out (bounded, 50 ms), so the session
    can free its frames.
- **CRT modes.** `render_loop`'s backlight code is now two helpers that both
  paths call: `crt_refresh_begin(gain)` once a refresh and `crt_strobe(line,
  gain)` at each BFI phase. GB, SMS and NES behaviour is unchanged. Each
  helper has one PWM write, so GCC at -O3 has no tails to duplicate (two
  writes each made them 484 B; now 400 B).
  - The GBA scanout calls them under its lock. BFI and phosphor strobe as on
    GB. Scanlines dim every other picture line to `SMS_SCANLINE_DIM_PCT`
    (50%), as SMS and NES do, with the same backlight boost
    (`CRT_DIM_MASK_GAIN`, 1.125×).
  - The scanout tracks the BFI phase, not the exact line, so a late line
    that skips a phase's first line still switches it.
  - **Don't put these helpers at -Os.** `__attribute__((optimize("Os")))`
    halved them, but GCC then called `lcd_set_pwm_direct` and
    `crt_compensated_brightness` through veneers into flash, from core1.
- **gba_video.h (new).** The bench's display code (bands, flips, scanout,
  core1 loop), moved. It is in GBA's code slice instead of `.time_critical`,
  so no other app pays for it.
  - Its state is one struct (`gba_vid`, in GBA's state slice). As separate
    statics, each one cost a literal and a load in every function, and the
    slice came out 160 B over GB's.
  - Coming in and going out take no lock. Every reason core1 leaves is
    something core0 does between frames, never while it fills lines.
  - `GBA_BENCH_DISPLAY` 0 is gone (the blind mode that alternated the PPU
    between cores, runs 5–6).
- **The bench:** `gba_video_begin()`, then `show_gui` off, then
  `start_lcd(false, true)`. `lvgl_setup()` turns `show_gui` on at boot, and
  only `restart_rom` clears it, so LEFT at power-on needs the bench to clear
  it. A picker launch keeps `emu_active` on (it's a game session: CRT modes
  apply). LEFT at power-on turns it off, as before.

**Sizes against run 20:**

| | Run 20 | Run 21 |
|---|---|---|
| GBA code slice (budget: GB's 44,824) | 43,576 | **44,824: at the budget, 0 B left** |
| GBA state slice (GB's 58,224) | 56,248 | 57,584 |
| `.data` (holds `.time_critical`) | 32,040 | 31,160 |
| `.bss` | 48,932 | 47,616 |
| Game region | 107,944 | 107,944 (unchanged: GB sessions lose nothing) |

- `.bss` starts at `__game_ram_end__`.
- **SRAM heap in a GBA session: 364 B less than run 20.** The main heap is
  2,196 B bigger; the slices' leftovers that the bench adds to the heap are
  2,560 B smaller.
  - The frames are placed before those leftovers are added, so they have
    ~2.2 KB more room than in run 20.
  - EWRAM pages come after the leftovers. Run 17c's last heap page cleared
    its threshold by 388 B. So EWRAM may now show 3/64 instead of 4/64. Run
    16 measured no fps difference from page 4.
- core1's GBA path calls only SRAM (checked in the disassembly). The two
  exceptions were already in run 20: `gba_ppu_draw_line`'s text, affine and
  bitmap BG renderers (in flash since run 16), and `render_loop`'s wait while
  parked.
- Builds with `GBA_BENCH` 1 and 0. `cores/gba` untouched, so the host gate
  isn't needed.

**On hardware (run 21), check:**
1. Picker launch plays as run 20 did: "2 frames (tear-free)", no tearing,
   overworld ~59.5 fps, core1 idle ~30%, no underruns in the overworld.
2. The log's EWRAM count (4/64 expected, 3/64 possible: see above) and "SRAM
   after the machine".
3. CRT modes. Set one in a GB game's menu (the setting is saved), then launch
   Emerald. BFI and phosphor should strobe as on GB. With scanlines, every
   other line is dimmed and the backlight is a little brighter.
4. Settings > Display Offset still moves the picture.
5. LEFT at power-on still works (no CRT effects there).
- Not testable until phase 4 (no menu yet): the menu overlay, screenshots,
  the backdrop.

**For phase 4 (learned here):**
- **No GBA_HOT bytes are left.** Anything hot the adapter adds needs a trim
  elsewhere first. Otherwise the region grows, and GB gameplay loses that
  much heap.
- **A GBA session frees fb0–fb2, `lvgl_fb`, `lv_buf1` and `black_fb`.** The
  menu (`show_gui`) draws from `lvgl_fb`, with `black_fb` above and below.
  The adapter's menu entry must allocate both (borrowing the GBA frames'
  bands) and give them back on exit.
- **`fb_clear_front()` touches `front_fb`.** GBA's `session_end` must call
  `fb_ext_end()` and restore the shell's buffers before anything else runs.
- **Call `gba_ppu_sync()` before any SD work in a session**, while core1
  still draws: core1 parks at once for SD.
- **Night warmth and wash-out don't reach the GBA picture yet.** GB and GG
  pass their palettes through `cgb_wash_rgb565()`. GBA converts each row to
  RGB565 in `gba_scale_row_to565`, so warmth would have to be applied there,
  per pixel.
- **Local toggles:** `GBA_BENCH 1` and `BOARD_REV_6 0`.

**Run 21 on hardware (2026-11-24): the picture works through `render_loop`.**
The user confirmed it plays. The log:
- Quick path (tag): 4.2 s. SRAM holes before the machine: 225 + 48 + 19 +
  14 + 2 KB. Deferred PPU, VRAM and all 12 frame bands in SRAM: "2 frames
  (tear-free)".
- **EWRAM 3/64** (1 page in the region, 2 in the heap). Run 17c had 4/64.
  13,760 B were free after the machine, and the next page was 2,624 B
  short. That gap is bigger than run 21's 364 B alone; the picker path holds
  more than 17c's power-on path. Run 20's count was never recorded.
- **Overworld:** 59.5 fps shown, 1 repeat, 0 underruns. core0 11.0 ms, PPU
  7.3 ms, core1 idle 35%. Scanout 5.1 ms a frame, 41% of it by core0. That
  matches 17c (59.3–59.7 fps, core0 9.7–13.9 ms, PPU 7.2–7.7 ms, idle
  30–35%), so the lost EWRAM page costs nothing measurable, as in run 16.
- **CONTINUE:** 56.7 fps shown, 15 frames not drawn, 1 underrun (17c: 56.5
  fps, 3 underruns).
- **Boot RFU check:** 38.7 fps, 22 underruns (known: interpreter-bound).
- **Not in the log, so not confirmed:** CRT modes, Display Offset, LEFT at
  power-on.
- **Next:** phase 4, the `gba_core.h` adapter (see "For phase 4" above).

### Phase 4 built (2026-11-24, run 22: `build/gba_run22`, not on hardware yet)
Emerald is a games-loop system now: the picker launches it into main.c's
loop like GB, GG, SMS and NES, with the shared menu, saves, states,
screenshots, Exit & Save → Resume, Restart Game, sleep and power-off. The
bench (LEFT at power-on) still exists, on the same code, for measurements.

**Files**
- **`gba_core.h` (new): the adapter.** It also holds what the bench and a
  session share, moved out of gba_bench.h:
  - `gba_machine_load()` / `gba_machine_free()`: the machine's memory,
    placed as in run 21;
  - the sound's 4-chunk DMA queue;
  - the clock.
- **`emu_core.h`:** three optional vtable entries, NULL for every other
  core:
  - `audio_play()`: the core plays the frame on the DAC itself (GBA: its
    queue);
  - `ui_begin()` / `ui_end()`: around any shell UI drawn over the game.
- **`settings.h`:** `ENABLE_GBA` (lists `.gba` in the picker) and
  `GBA_TIMING` (a line every 5 s). Both follow `GBA_BENCH`, so committed
  builds have no GBA.
- **The core (`cores/gba`):**
  - `gba_state_save_stream` / `gba_state_load_stream`: a state is ~520 KB,
    more than any buffer the device has. The buffer versions go through the
    same code.
  - `gba_rtc_footer_save` / `_load`: mGBA's 16-byte RTC footer.
  - **Host gate: ALL PASS** (states: 3 round trips bit-identical in all 4
    modes).

**How each part works**
- **The session:**
  - *Start:* free the picker's background; load (gba_load.h quick or full
    path); place the machine; sound queue at 44,080 Hz; picture on core1;
    `start_lcd(false, true)`.
  - *End:* park core1; `fb_ext_end`; sound back to the loop's path at
    44.1 kHz; free everything; copy the games path's shared code back (an
    EWRAM page sat on it); `fb_init()`.
  - A failed start cleans up after itself and returns to the picker.
  - The state slice is zeroed at every load, because a second Emerald
    session reuses the resident slice.
- **No region scraps go to the heap in a session.** The heap can't give a
  region back, and the next core copies its slices there. Only the bench
  still adds them.
- **Saves:** `GBA/Saves/<game>/save.sav` = the 128 KB flash chip plus
  mGBA's footer.
  - With no `save.sav` yet, `GBA/<rom>.sav` (mGBA's name, where the bench
    read it) is imported once.
  - mGBA's footer stamps local time against a UTC latch, which would offset
    the RTC by the PC's time zone. So an imported save's clock runs on the
    system clock (offset 0).
  - Written only when the game wrote the chip (`flash_ctl.dirty`). A `.sav`
    that fails to read part way locks writes for the session, so the card's
    copy is never overwritten with half of it.
- **States:** streamed to and from `stateN.sta` (header `GBA1` v1,
  532,928 B payload).
  - Load checks magic, version, payload size and file size first.
  - A read that fails part way leaves the machine half old, half new. It
    resets and reloads the `.sav`.
  - After a load the chip is marked dirty, so the next save writes the
    state's save.
- **The deferred PPU and SD work:** every adapter entry point syncs before
  its SD work. If core1 is parked anyway (sd_busy, the UI, a freeze), core0's
  wait hook (`gba_video_c0_wait`) draws the pending lines itself. A sync can
  never wait on a core1 that is gone.
- **The UI over the game** (menu, idle check-in, low-battery screen):
  `ui_begin` syncs, copies VRAM to PSRAM (`psram_malloc`, 96 KB) and points
  `g->vram` at the copy. `lvgl_fb`, `lv_buf1` and `black_fb` then use VRAM's
  SRAM block (46 + 46 KB + 320 B).
  - Both frames stay, so screenshots and the Exit & Save backdrop work from
    the menu.
  - A state saved or loaded from the menu uses the copy.
  - `ui_end` (after `show_gui` goes off, 100 µs for core1's last line)
    copies VRAM back.
- **Sound:** `audio_play` = the bench's queue (four half-frame chunks:
  `dma_buf` ×2, `stream`, `gba_stage`), waiting for room while filling
  scanlines.
  - If no room appears for 100 ms, the queue starts over (sleep, I2S
    restart).
  - BT: the loop renders into `stream` and sends, as for every core.
- **Turbo:** draws every other frame and runs as fast as core0 goes
  (~1.7× estimated). **It is silent:** two frames take ~20 ms, so 16.7 ms of
  turbo sound would run the DAC dry every time.
- **Battery Saving: hidden for GBA** (menu row; START+A does nothing). At
  180 MHz Emerald runs at ~80% speed and shows 30 fps.
- **Input:** A B START SELECT D-pad; no L/R.
- **RTC:** the system clock plus the game's offset. It is read over I2C at
  start and on the shell's 20 s tick, and counted on `time_us_64` between
  (`gba_host_unix_time`). Unreadable clock: 2026-01-01.
- **`fb_clear_front()`** returns early under `fb_ext`.
- **Archive:** `GBA` and `GBA/Archive` (`ARC_MAX_DIRS` 9 → 11). Moving a
  ROM keeps its flash cache: `f_rename` keeps the name, size and date the
  tag checks.
- **Photos:** `.gba` names for the screenshot banner.
- **main.c:** the loop's 32-bit audio copy (`gb_stream_int32`, 5.9 KB) is
  freed at every session end. A GB game played before Emerald used to keep
  it.

**Sizes and heap**
- GBA code slice 44,824/44,824 (unchanged since run 21); state slice
  57,984/58,224. `gba_map` and `gba_ew_page` moved into the state slice's
  slack instead of `.bss`.
- Region unchanged (107,944); `.bss` at `__game_ram_end__`; `.bss` +12 B
  vs run 21.
- core1's GBA path is unchanged and all SRAM. New region entries: the core0
  fallback's calls (`gba_ppu_defer_step`, `gba_scale_row_to565`).
- Builds with GBA_BENCH 1, with both flags 0, and with `ENABLE_GBA` 1 +
  `GBA_BENCH` 0.
- **Heap vs run 21 (picker):** main heap −28 B; region scraps no longer
  added, −~1,400 B.
  - The frames are placed before either, so tear-free as in run 21.
  - EWRAM: run 21's last heap page cleared its threshold by ~1,470 B, so
    run 22 keeps 3/64 by ~44 B, or drops to 2/64. Pages 1–3 are sprites,
    the palette buffer and a heap page.
- **PSRAM:** + the 96 KB VRAM copy (explicit heap; ~500 KB were free after
  the ROM's chunks).

**On hardware (run 22), check:**
1. **Launch from the picker:** quick path, plays, no tearing, sound. The log
   says `.sav loaded: GBA/Pokemon - Emerald Version.sav (clock from the
   system (mGBA save))`. CONTINUE shows your save.
2. **`[GBA]` lines every 5 s:** overworld ~59.5 fps, 0 underruns. Also check
   the load lines' EWRAM count and "frames".
3. **Menu (SELECT+START):** opens over the game. B returns with the picture
   intact. CRT and brightness changes apply live.
4. **Saves:** save in Emerald, then the menu's Save Game. Log: `.sav
   written: …/GBA/Saves/<game>/save.sav`. Relaunch: it loads from there.
5. **States:** Save State and Load State (menu and START+LEFT/RIGHT). The log
   gives each write's time.
6. **Screenshots** (START+B, the menu): the Photos app shows them with the
   title.
7. **Exit & Save:** the picker shows the backdrop, and START resumes.
   **Restart Game:** boots fresh, and CONTINUE is still there.
8. **Turbo (SELECT+A):** silent and faster. Off: sound back. Battery
   Saving: no row, and START+A does nothing.
9. **Sleep** (the menu row, idle, pocket) and **power off mid-game**, then
   boot holding START.
10. **GB regression:** GB game → Emerald → GB game in one boot (slice
    swap, heap), with save, state and turbo.

**Not done / open:**
- **Emerald's in-game SAVE only reaches the card at Save Game, Exit &
  Save, sleep or power-off.** It is not written when the game saves. A
  128 KB write would blank the panel ~0.1–0.3 s and pop the sound right
  after the game's own save, so there is no autosave as GB has. A crash
  before one of those loses that in-game save.
- **Night warmth and wash-out** still don't reach the GBA picture. (Done in
  run 25.)
- **BT:** core0 doesn't fill scanlines while BT paces the loop (it sleeps),
  so the picture may show more repeats. (Done in run 26.)
- **A save from mGBA copied straight into `Saves/<game>/save.sav`** (not
  imported) keeps mGBA's time-zone offset.
- **Local toggles:** `GBA_BENCH 1` and `BOARD_REV_6 0`.

**Run 22 on hardware (2026-11-24): everything works except one crash.**
The user tested launch, play, menu, Save Game, Save/Load State (~0.9 s for
the 533 KB file), screenshot, Exit & Save → resume (backdrop and state
right), and GB → Emerald → GB in one boot. EWRAM 3/64; overworld 59.4 fps,
0 underruns.
- **One Exit & Save rebooted the device.** The next run's Exit & Save was
  fine. The log stopped after `Emulation Ended`. `/settings/boot_log.txt`
  had the answer: `FAULT stage=DISPATCH pc=0x20000208 core=1`, which is
  `render_scanline`'s first read of its source row.
- **Cause: a race in `render_loop`.** The loop checks `show_gui` at its top
  (true: stay on the shell's path), takes a scanline buffer, then reads
  `show_gui` again for the line's source. If the menu closed in between, it
  read `front_fb->data[y]`, and `front_fb` is NULL in a GBA session. Below
  row ~102 that address is the bootrom and reads garbage; from there on it is
  unmapped, so a bus fault on core1. The window is one line per menu close,
  so it is rare. The `.sav` folder had nothing to do with it.
- **Fix (run 23, `build/gba_run23`):** the line's source is one pointer.
  With no game frame (`fb` NULL) and no UI, the line is black, and the next
  goes to `core1_run()`. `render_loop` +44 B. To win that back, the
  adapter's session-only statics moved into the state slice's slack
  (58,064/58,224). Net: the SRAM heap is +32 B against run 22, where EWRAM's
  3rd SRAM page had cleared its threshold by 60 B.
- **Also fixed:** `fb_deinit()` now clears core1's `freed_fb` mailbox. After a
  GBA session it pointed at freed memory, and a GB game's first
  `fb_publish_frame` would have written a state word there.
- **Lesson:** a value core1 decides on must be read once per line. A second
  read can disagree with the first, and in a GBA session one of the two
  answers points at a NULL `front_fb`.

**Emerald's in-game SAVE runs at ~22 fps with crackle for ~4 s (run 22
log: frame avg 25.8 ms, max 65 ms, 66 underruns).** Measured on the PC
(`--pp`, the device's image: Continue, START → SAVE → YES → YES, against
the same frames standing still):
- **Slow calls 1,253,602 vs 155,305** (+1.1 M). That is Emerald's
  flash driver, per byte of the ~56 KB it writes:
  - 4 flash writes (AA, 55, A0, data: `st8` region E +230 k);
  - ~12 I/O accesses: timer 2 for the timeout (0x108/0x10A), IE (0x200),
    IF (0x202), IME (0x208).
  - All of them are C (slow path) on the device: ~0.6 µs each.
- **Misses 57,446 vs 74**, one per byte: the per-byte poll/verify runs from
  a copy in RAM, which isn't in the recipe, so it goes to the interpreter
  (Thumb RAM +480 k instructions).
- Together that is ~1–1.5 s of extra core0 time, spread over the save's
  frames, so they run slower than real time and the sound runs dry.
- **The fix, if wanted:** an HLE stub for the flash driver's program-byte or
  program-sector routine, as `twait` was for CONTINUE (run 15). It writes
  the bytes straight into `g->flash` and charges the cycles the routine
  would take. It would be checked bit-exact against the interpreter on the
  host save script (state hashes after the save). Adding the RAM poll
  routine's ROM source to the recipe would remove the misses alone.
  - Either way it needs a new `emerald.pp`: one ~1 min first launch.

### Run 24 (2026-11-25): the in-game SAVE at full speed (`fprog`, `build/gba_run24`)
Built on run 23 (the `render_loop` race fix). Needs a new **`emerald.pp`
(v4)**. The picker says "emerald.pp: rebuild it" until it's on the card, and
the first launch then rewrites the flash slot (~1 min, dark).

**The stub (`cores/gba/gba_cpu.c`, `fprog`; gba.h `fprog_pc` = `0x082E212E`).**
- It sits at the head of `ProgramFlashSector_MX`'s byte loop. After the
  first byte, each iteration leaves the machine as the one before did. Only
  the byte, `src` (r7), `dest` (r4) and `gFlashNumRemainingBytes` move on.
- **Timing a lap:** two arrivals one byte apart in the same slice, so no
  event, IRQ or DMA stall falls inside. The cost (cycles, and instructions by
  kind) has to be measured twice.
- **Then:** the following iterations up to the slice's end are done in C.
  - Each byte goes through the chip's own command sequence
    (`gba_flash_write` AA 55 A0 + byte).
  - Each one is charged the measured cost.
  - The last runs past the slice's end, as native blocks do (`cycle_debt`).
- **Always real:** each sector's first iterations (until timed) and its last
  byte.
- **It checks the code first:** the loop head's and `ProgramByte`'s
  halfwords, their literals, `WaitForFlashWrite` = the MX routine, and that
  r6 points at the count. Anything else and the real loop runs.
- **Not exact like `twait`.** An event or IRQ due mid-iteration lands up to
  one iteration late, at the head. r1–r3/r12 (dead there) keep the last real
  iteration's values.
- **Where it lives:** the stub's state is core statics (`GBA_BSS`), not
  `gba_t`, so existing save states keep loading. It is in flash: one call per
  slice during a save. `twait` moved out of `GBA_HOT` too, behind the same
  check (`cpu_stub`), since it is called once per batch of laps.

**Checked on the PC** (Continue, START → SAVE → YES → YES, then walk; stub
against `GBA_HOST_NO_FPROG=1`, the real loop):
- The stub programs 57,311 of the 57,344 bytes. The **save chip is
  byte-identical**.
- **All 2,178 frames are pixel-identical**, through the save and after it.
- After the save, registers, EWRAM, I/O, VRAM and the cycle count are
  identical. The only difference: **87 bytes of IWRAM at
  0x03007BC0–0x03007CDB, all below SP (0x03007DF4)**, stale stack no code
  reads.
- **On the device's path (`--pp`):** slow calls **1,241,917 → 152,828** and
  recompiler misses **57,446 → 135**. That is what the same frames cost
  standing still (155k / 74). Run 22 on hardware saved at ~22 fps, 66
  underruns.
- **The gate:** `tools/gba_host/save.script` is checked in every mode like
  the other scripts (cross-mode hashes plus a new `ppu_frames.sha1` entry).
  The `fprog` check runs it against the real loop: same save chip, same
  pictures, and more than 50k bytes done by the stub. The harness gained a
  `savout FILE` command, which writes the save chip out.

**Sizes:** GBA code slice 44,824 → **44,104** (720 B free again; `twait`
left it). State slice 58,064 → 58,168 of 58,224. Region and session heap
unchanged from run 23.

**On hardware (run 24), check:**
1. Copy the new `emerald.pp` to `GBA/` (built by `run_tests.sh` into
   `tools/gba_host/out/emerald.pp`, or by the command in gba_bench.h).
   Launch: the first one is the slow, dark rewrite.
2. In Emerald, SAVE from the start menu. The `[GBA]` line over the save
   should stay near 59.5 fps with 0 underruns (run 22: 36 fps shown, 66
   underruns). No crackle.
3. Exit, relaunch, CONTINUE: the save is there. Save states made before this
   run still load.

**Run 24 on hardware (2026-11-25): the in-game SAVE works and is fast.** The
user: "it held the save and got faster".
- **First launch with the v4 `.pp`:** image 1,007 of 1,406 sectors rewritten
  in 62 s, then the ROM's chunks in 12.8 s (SHA-1 checked, tag written).
  Later launches take the quick path again (~5 s).
- **Overworld:** 59.5–59.7 fps, 0 underruns, frame avg 7–8 ms.
- **The save** (between `.sav` loads) no longer shows as a slow stretch: no
  run-22-style 22 fps / 66 underruns window. Windows with 40–50 ms frames
  and a few underruns are still there, as before. They are most likely map
  and area loads (the bench measured 18–30 ms), not the save.
- Exit & Save → state (917 ms, 533 KB) and backdrop, power-off, resume: all
  fine.

### Run 25 (2026-11-25): night warmth and wash-out on the GBA picture (`build/gba_run25`)
Built on run 24. **No new `emerald.pp`**: the v4 file on the card stays.

**Why it needed its own path.** GB, GG, SMS and NES get wash-out and night
warmth for free: `gpu.h` `washed_desaturate_level` is applied to their
palettes (`cgb_wash_rgb565`, `fb_idx_put_line`), so the pixels cost nothing.
GBA has no palette to bake into: the PPU writes BGR555 rows straight, with
blending and fades already done. So the tint goes into the row conversion
core1 already does (`gba_scale_row_to565`), per pixel, and only while one of
them is on.

**The code.**
- `cores/gba/gba_scale.h`: `gba_scale_tint_word(wash, warmth)` packs the
  settings into one word (`kg | wq << 8`; 0 = nothing on), and
  `gba_scale_row_to565_tint` converts a row with it.
  - **Wash-out:** `c' = (c (256 − 3 kg) + (r + g + b) kg) / 256` per channel,
    `kg = 256 L / 765`. That is gpu.h's mix toward grey; full wash = grey,
    and a grey stays itself.
  - **Warmth:** red + `wq`, blue − `wq`, clamped (`USAT`). `wq` is gpu.h's
    `warmth / 4` on the 8-bit channel, in 5-bit units.
  - **Warmth alone** (the usual night: wash-out 0) takes a packed path, two
    pixels a word, with `UQADD16` / `UQSUB16`. It is bit-identical to the
    per-pixel sums.
- `gba_video.h`: `gba_vid.tint`, set by core0 at the start of each frame
  (`gba_video_tint`, from `gba_core_run_frame`), read by every conversion
  (`gba_video_to565`: core1's, and core0's when core1 is parked). A change
  from the menu or `night_profile_tick` shows from the next drawn frame. Rows
  drawn mid-frame across a change can split that one frame.
- **Screenshots** were already right: `sd.h` runs every `fb_view_row` pixel
  through `unwarm_rgb565`, so the PNG drops the warmth and keeps the
  wash-out, as on GB.
- The LEFT bench never calls `gba_video_tint`, so it stays untinted.

**Checked on the PC** (`tools/gba_host/scale/run.sh`, part of
`run_tests.sh`: ALL PASS):
- Every BGR555 colour at every wash level (0–255) and warmth (0–255):
  - the warmth-only path equals the per-pixel sums;
  - tint 0 equals the plain conversion;
  - the word is 0 only when nothing would change;
  - it is within **R 1/31, G 2/63, B 1/31** of gpu.h's GB math.
- The M33 build (Unicorn harness, `-DTINT=`) makes the same tinted pictures
  as the host build, bit for bit, at warmth 96 and at wash 128 + warmth 96.
- **Cost on core1 per drawn frame** (Unicorn instruction counts at 340 MHz):
  plain conversion 0.54 ms; **warmth only +0.54 ms**; **wash-out + warmth
  +2.01 ms**. Run 21 measured core1 35% idle (~5.8 ms a frame), so either
  fits. Both off = no change from run 24.

**Sizes:** GBA code slice 44,104 → **44,368** (456 B under GB's 44,824:
region unchanged). State slice unchanged (58,168; `tint` fit in padding).

**On hardware (run 25), check:**
1. Night Mode **On**, Night Warmth around the middle. Launch Emerald: the
   picture is warmer than by day (whites go cream, blues dull). Compare with
   a GB game at the same setting: about the same shift.
2. In the in-game menu, move **Night Warmth** and **Wash Out**. Back in the
   game, the next frame shows the change. Wash Out at max = grey.
3. The `[GBA]` line with warmth on: overworld still ~59.5 fps, 0 underruns.
   With wash-out on too, the same (core1 does +2 ms).
4. Screenshot at night: the PNG has no warm cast.
5. Night Mode **Off** (or Auto by day): the picture is as in run 24.

**Run 25 on hardware (2026-11-25): works.** The user: "its good". Night
warmth and wash-out show on the Emerald picture.

**Decided 2026-11-25: the in-game SAVE reaching the card only at Save Game,
Exit & Save, sleep or power-off stays as it is.** The user: the other cores
work the same way, and a crash in between is very unlikely (none seen in a
year of play). Not an open item any more.

### Run 26 (2026-11-25): Battery Saving and BT pacing for GBA (`build/gba_run26`)
Built on run 25. Same `emerald.pp` (v4). The user (2026-11-25): GBA should
have every feature the other systems have, **Battery Saving especially**,
"even if gameplay is slowed down".

**Battery Saving is on for GBA.**
- The menu row is back and START+A works. Both were blocked for GBA
  (`in_game_menu.h` `ig_set_mode_powersave`, `ig_build_menu_items`).
- It works exactly as it does for the other systems:
  - the clock drops to `POWERSAVE_CLOCK_KHZ` (180 MHz);
  - the button LED goes off and the audio rail is cut
    (`extreme_powersave_enter`);
  - the loop calls `audio_drain` instead of `audio_play`;
  - the loop is capped at 60 fps;
  - frame skip is on.
- **What it means for Emerald:** about **80% speed**, no sound, and every
  other frame drawn. The scanout refresh halves with the clock (~60 Hz) and
  each frame stays up for 2 refreshes, so about 24 drawn fps. No CRT effects
  (`crt_effects_on` is off in battery save).
- **Why nothing else had to change:**
  - `underclock_cpu` re-derives PSRAM timing, the I2S divider (it keeps
    `sample_freq`, so GBA's 44,080 Hz) and the PWM.
  - Frame skip with synth off is the path turbo already takes, tested on
    hardware ("Off: sound back").
  - The APU keeps updating its registers while silent (`synth = 0`).
  - The GBA DAC queue runs dry on its own when the rail goes, and restarts
    on the first `audio_play` after. If the I2S restart left it stuck, its
    100 ms watchdog starts the queue over.
  - Core1 draws only from SRAM (VRAM, palette, OAM, frames), so the clock
    switch never has it reading PSRAM between the clock change and
    `sfe_psram_update_timing`.

**The loop's pacing waits go through the core (`emu_core.h` `idle_until`).**
- BT streaming (paced by the ESP's ring) and battery save (the fps cap) used
  to `sleep_us`. Meanwhile core1 alone fed the scanout.
- GBA now spins `gba_video_c0_wait` until the deadline, as its own DAC wait
  does, so core1 has that time for the PPU. With BT, the picture should
  show no more repeats than on the speaker.
- Other cores: NULL, still `sleep_us`. In battery save Emerald is behind the
  cap anyway, so it hardly waits.

**BT audio itself already worked for GBA** (`audio_render` hands the loop
the samples; the loop sends them). **Turbo over BT is silent**, as turbo on
the speaker is (synth off). GB and GG send pitched-up sound there.

**Sizes:** GBA code slice unchanged (44,368: the hook is core0 flash code).

**On hardware (run 26), check:**
1. In Emerald's in-game menu, **Battery Saving** is there. On: slower
   (~80%), silent, button LED off, the picture choppier but whole, no CRT
   effects. Off: speed, sound, LED and CRT effects back, with no long
   silence.
2. **START+A** toggles it in game.
3. While in battery save: Save Game, Save/Load State, a screenshot, Sleep
   and wake, Exit & Save. Then a GB game (its battery save still works).
4. **BT headphones** with Emerald: sound plays, and the `[GBA]` line's
   "late" count looks like it does on the speaker. Turbo over BT is silent.

**Run 26 on hardware (2026-11-25): Battery Saving works.** The user: "it
feels good and boy is it efficient". From the `[GBA]` lines at 180 MHz
(PSRAM SCK 60 MHz, divider 3):
- **Light scenes run at full speed:** 301 frames in 5 s (the 60 fps cap),
  frame avg ~13.0 ms, max ~15 ms. 30 shown fps (every other frame), 16–17
  late.
- **Busier stretches:** 265–277 frames in 5 s (~53–55 fps, ~90% speed),
  avg 17–18 ms, 26–27 shown fps.
- **Worst window:** 180 frames (36 fps, 60%), avg 27 ms. Two windows around
  the toggle read 8–21 fps; those are the clock switch and the menu.
- **0 underruns** throughout (silent anyway).
- **After turning it off:** back to 59.7 fps, 0 late, 0 undrawn, avg
  ~10 ms. Save Game, Save State (867 ms) and Exit & Save were fine after.
- So the 80% estimate was pessimistic: most play is at full speed.

BT (step 4) still to test, on the bodged boards.

**Run 26 over BT (2026-11-25, bodged v6 board, `BOARD_REV_6 1`).**
- **First launch on a board that never had Emerald:** image 1,391 of 1,406
  sectors in 78 s, then the ROM's chunks (1,472 sectors) plus SHA-1, 90 s.
  Black throughout, as expected. Later launches take the quick path.
- **BT works.** Turbo over BT is silent.
- **The picture drops frames over BT** (the speaker drops none):
  - Littleroot overworld: 55–59 fps shown at a full 60 run, 3–24 frames in
    5 s not drawn.
  - Right after the truck (Littleroot, the opening): 33–42 fps shown,
    76–133 not drawn.
  - The house: 54–58 fps.
- **The user hears some popping** in the opening, and it is stable in the
  house.
- **Why the frames drop:** the ring's deadline (`bt_ring_status_seen`)
  follows the ring's level, which the sink drains in bursts. Frame starts
  jitter by several ms either way. GB draws on core0, so for GB that is
  only slight judder. GBA's core1 needs ~12 ms a frame and runs a frame
  behind, so two close starts put it over `GBA_SKIP_BACKLOG` and a frame
  isn't drawn.
- **Underruns read 0 over BT:** they count the DAC queue, which BT
  bypasses.

### Run 27 (2026-11-25): smoothed BT pacing for GBA (`build/gba_run27`, `BOARD_REV_6 1`)
- **`emu_core.h` `idle_until(deadline, ring)`:** main.c now calls it after
  every BT send, even when the deadline has passed, with `ring = true`. The
  battery-save timer still calls it only for a wait, with `ring = false`.
  GB, GG and NES are untouched (NULL hook: `sleep_us` as before).
- **GBA keeps its own beat:** `gba_bt_next`, one frame of audio
  (`GBA_BT_FRAME_US` = 16,735 µs) a frame. Each frame it moves 1/8 of the
  way toward the ring's deadline.
  - It re-seeds from the ring's deadline when more than 50 ms off: the
    first send, after the menu, after a stall.
  - The ring's 139 ms target easily covers the slower correction.
  - Frame starts should come ~16.7 ms apart, and core1 keeps up.
- **Diagnostic:** the `[GBA]` line ends in `| BT ring min N ms` while BT
  streams: the ring's lowest estimated fill in that window.
  - **0 ms would mean the sink ran dry:** a pop from our side.
  - **Pops with a healthy minimum** (tens of ms or more) are on the ESP or
    radio side, which GB would hear too.
- **Sizes:** GBA code slice unchanged; state slice 58,176 of 58,224.

**On hardware (run 27), check:**
1. Over BT, Littleroot and the house: "undrawn" near 0 and shown near
   59.5, as on the speaker.
2. The opening after the truck: compare with run 26's 33–42 fps.
3. The `BT ring min` values, and whether the popping still happens. If it
   does, does a GB game over the same headphones pop too?
4. Speaker play (no BT) unchanged: 59.5, 0 late.

**Run 27 on hardware (2026-11-25): the BT picture is fixed.** The user: "told
u it was mostly fine".
- **Over BT:** 58.1–59.5 fps shown, 0–8 frames not drawn and 0–14 late per
  5 s. Run 26 had 3–133 not drawn.
- **Speaker:** 59.3–59.5 fps, 0–1 not drawn, as before.
- **`BT ring min`: 12–117 ms. The ring never ran dry,** so the
  pops/poor sound don't come from our side starving the sink.
- **But the low readings (12–25 ms, in busier stretches) are far below the
  139 ms target.** The smoothing only sees the ring's deadline. Below
  target, that deadline is just "now" (`bt_ring_status_seen` clamps the wait
  at 0), so the beat catches up only ~0.75 ms a frame. Possible fix: steer
  `gba_bt_next` by the measured fill (`s_bt_free_est`) instead, so a low ring
  pulls the beat forward hard.
- **Next (user):** the BT audio itself sounds poor. Look into that.

### Run 28 (2026-11-25): an 8 kHz low-pass on GBA sound (`build/gba_run28`, `BOARD_REV_6 1`)
**The complaint:** Emerald sounds "low bitrate" on the speaker, wired
headphones and BT alike. GB over the same BT headphones sounds great.

**The cause:** Emerald's m4a engine mixes its music in software at
**13,379 Hz, 8-bit**. The FIFO holds each sample until the next, and every
step leaves images of the music above 6.7 kHz.
- Measured on the host render (`gba_host … title.script --wav`, intro +
  Birch, 27.7 s): the energy above 6.7 kHz is **flat at ~−23.5 dB a band
  all the way to 22 kHz**. Real content would roll off; this is images
  and noise.
- A real GBA's speaker and output stage softened it. A good DAC and
  headphones play it as a ringing, metallic layer.
- **Over BT it costs twice:** SBC spends its bits on that layer. An SBC
  round trip (ffmpeg, 328 kbps) gave 35.5 dB SNR below 7 kHz as sent,
  42.7 dB with the images filtered.
- The APU's own resolution is not the problem: it is at least as fine as
  the GBA's 9-bit output.

**The pick:** the user compared four renders (as today; 4th-order
Butterworth low-pass at 10 / 8 / 6.5 kHz) and chose **8 kHz**: "going back
to A just sounds very ringy and high harmonics".

| Render | 6.7–10 kHz | 10–13.4 kHz | 13.4–22 kHz |
|---|---|---|---|
| As today | −23.5 dB | −23.4 dB | −24.2 dB |
| **8 kHz (chosen)** | **−27.5 dB** | **−40.6 dB** | **−60.1 dB** |

Below 6.7 kHz the change is 0.0 dB. The samples hold nothing higher than
that anyway.

**The code (`gba_core.h`, "the tone"):**
- `gba_lp`: two float biquads a channel (transposed direct form II),
  designed at `GBA_AUDIO_HZ` = 44,080. Response: −0.7 dB at 6.7 kHz,
  −3 dB at 8 kHz, −27.5 dB at 13.4 kHz.
- Applied in `gba_audio_fill` (the DAC queue) and `gba_core_audio_render`
  (BT), so both paths sound the same.
- **Output only:** `apu.buf`, the machine, save states and the host gate
  are untouched. Old `.sta` files load as before.
- State: 32 B in GBA's state slice (58,208 of 58,224, **16 B left**). Code
  slice unchanged (the filter is core0 flash code, all FPU, ~0.13 ms a
  frame).

**Not fixed, by design:** the 8-bit, 13 kHz grain inside the music. That is
how Emerald mixes. The known fix is a "high-quality mixer": patch the
m4a engine to mix at 26,758 or 31,536 Hz. It would need a new
`emerald.pp`, more core0 time and a check of the PCM buffer sizes, so it
is left for later.

**On hardware (run 28), check:**
1. Speaker, wired headphones and BT: the ringing / metallic top is gone,
   and it sounds like the C file.
2. Nothing else changed: `[GBA]` line fps and underruns as in run 27.
3. Turbo stays silent and Battery Saving stays silent. Sound comes back
   after both.

**Run 28 on hardware:** "a bit better". The user asked what other emulators
do to clean up GBA audio.

### Run 29 (2026-11-25): Emerald's music from an MP2K HLE mixer (`build/gba_run29`, `BOARD_REV_6 1`)
**What other emulators do** (researched 2026-11-25):
- NanoBoyAdvance's "MP2K HLE" mixes the engine's channels itself, in
  float, with sinc or cosine resampling and interpolated envelopes.
- Some mGBA builds list "MP2k audio mixing, for higher quality sound than
  hardware".
- jsgroth's GBA audio post replaces the hardware's nearest-neighbour FIFO
  playback with cubic or windowed-sinc interpolation.
- ROM hacks swap in ipatix's HQ mixer.

The user chose the HLE route.

**The real cause, found on the way:** Emerald's mixer (`SoundMainRAM`,
pokeemerald `src/m4a_1.s`) adds `floor(sample × volume / 256)` per
channel into a byte that wraps. Emerald's envelope volumes are small
(1–26 of 255 in the intro), so each instrument gets only a handful of
levels. That, plus the 13,379 Hz hold, is the "low bitrate" sound on every
output.

**How it works (`cores/gba/gba_mp2k.h`, shared by device and host):**
- **The game's own mixer keeps running.** Nothing here writes guest
  memory. `apu.ds_mute` (in what was padding after `synth`, guarded by a
  static assert so `gba_t` and states keep their size) leaves DirectSound
  out of the APU's output. The PSG channels are unchanged.
- **`gba_mp2k_frame` (after each frame) builds a plan for the frame:** it
  reads `SoundInfo` through the pointer at 0x03007FF0 and, per channel,
  what the game mixed this frame.
  - The mixer advances a channel `divFreq × frequency` (2^23 units) per
    13 kHz sample, `pcmSamplesPerVBlank` times a frame. A channel that kept
    playing therefore ends exactly that far from where it ended last frame
    (loops wrap by their length).
  - A new note is one that doesn't continue that way.
  - A one-shot that ran out keeps last frame's pointer.
  - A channel skipped by `maxLines` hasn't moved.
- **`gba_mp2k_render` plays the plan at 44,080 Hz:**
  - cubic Hermite interpolation;
  - volume ramped from last frame's to this one's;
  - float sums (no 8-bit wrap);
  - the engine's reverb rebuilt at the output rate, `(slot P frames old +
    next slot) × (L+R) × reverb / 512`, in a `pcmDmaPeriod`-slot ring.
- **Timing:** the hardware plays a frame's mix from the next VBlank plus
  the FIFO. Measured against the APU's DirectSound: +1 frame + 0.779
  (`MP2K_LAG_PER_MILLE`), so each plan plays across two output frames.
  The residual lag is ±0.5 ms.
- **Not handled:** compressed or reversed samples (Emerald doesn't use
  them), and a note that starts and ends inside one frame.

**Checked on the PC:**
- **`GBA_HOST_MP2K_CHECK=1`:** each frame's plan, run through the game's
  own integer arithmetic (linear interpolation, floor, byte wrap, reverb
  from a snapshot of the old slot), against the `pcmBuffer` slot the game
  just mixed. **99.94% of bytes exact** in title.script (1,655 frames) and
  **99.76%** in battle.script. Now part of `run_tests.sh` (≥ 99.5%).
- **The float render against the APU's DirectSound, below 4 kHz:**
  correlation 0.84–0.96 in most seconds. The rest is the game's own
  quantisation.
- **`run_tests.sh`: ALL PASS.** States, hashes and sound are unchanged
  with `ds_mute` in the APU.
- **The user's pick from A/B renders:** HLE with no low-pass. "4 cut out
  an instrument … I don't want to alter the music that much." So **run
  28's 8 kHz low-pass is removed.**

| Render | 6.7–10 kHz | 10–13.4 kHz | 13.4–22 kHz |
|---|---|---|---|
| Original | −23.5 dB | −23.4 dB | −24.2 dB |
| **HLE (chosen)** | **−26.4 dB** | **−33.6 dB** | **−31.7 dB** |

The HLE's remaining top end is the PSG square waves.

**Device (`gba_core.h`, "the music"):**
- `gba_mp2k_begin` takes ~25 KB of explicit PSRAM: the plans plus 8 frames
  of reverb history. If that fails, the game's own mix plays.
- `gba_mp2k_step` runs after `gba_run_frame`. It renders last frame's plan
  into `apu.buf` (only while `synth`: not in turbo or battery save), then
  reads this frame's. Both the DAC queue and BT take it from there.
- `gba_mp2k_forget` on state load and Restart Game; `gba_mp2k_end` at
  session end.
- **The render loop:**
  - sample-outer, so no mix buffer: up to 12 live channels on the stack,
    ~0.8 KB;
  - one host pointer per sample per frame (`mp2k_rom_span`);
  - incremental positions;
  - no division per sample.
- **Sizes:** GBA code slice 44,376 (+8 B: the `ds_mute` test), state slice
  58,176 of 58,224. All the mixer code is core0 flash.
- **`GBA_TIMING`:** the `[GBA]` line adds `| music N us`, the HLE's
  average cost per frame.

**On hardware (run 29), check:**
1. Emerald on the speaker, wired headphones and BT: it should sound like
   `3_hle.wav`. Music and cries clean, nothing missing, no clicks at note
   starts.
2. `music N us` on the `[GBA]` line: expected well under 1 ms. fps and
   underruns as in run 27/28.
3. Save State → Load State, and Restart Game: no stray sound from before.
4. Turbo and Battery Saving: silent, and the music comes back after.

**Run 29 on hardware:** the intro sounds "nice", but **Pokémon cries were
missing in battle**, and `music` cost **1.3–1.95 ms a frame**. Windows near
1.8 ms showed 19–25 underruns.

### Run 30 (2026-11-25): cries in the HLE, and a faster render (`build/gba_run30`, `BOARD_REV_6 1`)
**Why the cries were gone:** every cry is `voice_directsound_compressed`
(or `_reverse`; pokeemerald `sound/cry_tables.inc`), and run 29 left
`TONEDATA_TYPE_CMP` / `_REV` channels silent. That rested on a wrong
assumption that Emerald doesn't use them. DirectSound was muted, so the
cries vanished.

**Now (`gba_mp2k.h`, from `SoundMainRAM_Unk1` / `_Unk2`):**
- **Compressed samples** are 33-byte blocks of 64 samples: a raw first
  byte, then 4-bit deltas from `gDeltaEncodingTable` `{0,1,4,9,16,25,36,49,
  -64,-49,-36,-25,-16,-9,-4,-1}` summed into a byte that wraps. The
  second byte's high nibble is unused. They are decoded one block at a
  time, cached per channel.
- **Reversed samples** read from the end and never loop.
- **Position:** for these, `currentPointer` is an index (compressed) or
  runs backwards, so they are followed by `count` and `fw` (progress =
  size − count). A compressed one that runs out stores `count` 0.
- **Checked:** the exact check reads samples the same way. battle.script
  **99.76% → 99.98%** of bytes exact (error −30 → −46 dB), newgame.script
  99.99%. Each script has 13 frames of cries; no reversed cries in them,
  so that path follows the engine's assembly but isn't checked.

**The faster render:**
- `MP2K_BLOCK` = 64 output samples at a time: the reverb into two stack
  accumulators, then each channel over the whole block with its state in
  registers.
- A straight-from-memory cubic loop for plain forward samples away from
  their ends. Everything else (edges, loops, compressed, reversed) goes
  through `mp2k_at`.
- No division per sample.
- Output for the intro is unchanged from the A/B pick (≤ 1 LSB).

**`run_tests.sh`: ALL PASS.**

**On hardware (run 30), check:**
1. A wild battle: the Pokémon's cry when it appears and when it faints.
   Also a trainer battle.
2. `music N us` on the `[GBA]` line, against run 29's 1.3–1.95 ms. Do the
   underruns in busy windows go away?
3. The music still sounds as in run 29.

**Run 30 on hardware:** cries play in battle. But `music` is **1.4–2.07 ms a
frame** in a trainer battle, no better than run 29. Those windows show 38–80
underruns. The transition into a trainer battle stalled the game (max frame
151 ms, display down to 8 fps), but `music` averaged 376 us in that window,
so the HLE didn't cause it.

### Run 31 (2026-11-25): HLE audit, smaller reverb, silent channels skipped (`build/gba_run31`, `BOARD_REV_6 0` as in the working tree)
**Audit of runs 29–30, from run 30's disassembly:**
- **The fast loop is already tight:** about 45 instructions per channel per
  output sample, all single-precision FPU, no library calls. So 1.5–2 ms is
  what the design costs (738 samples × ~10 channels × a cubic), not a
  compiler problem.
- **Core0 mixes everything twice.** The game's own m4a mixer still runs.
  The profile in §"Executed code" puts it at 51% of all guest instructions,
  and its output is now muted. Stopping it is the big win, but the HLE would
  then have to advance each channel's `currentPointer`/`count`/`fw` and
  clear `status` at a one-shot's end, as the mixer does. That writes guest
  memory, and the host's state hashes would then differ with the HLE on.
  **Not done; it's the next step if run 31 isn't enough.**
- **The reverb history was 23.6 KB of floats in PSRAM** (8 frames at the
  output rate), with 3 accesses per output sample (~9 KB a frame through
  the XIP cache that the game's flash code also uses).
- **Silent channels were rendered:** on, but at volume 0 on both sides.
- `mp2k_part`'s stack frame is **2.3 KB** (each channel carries a 64-byte
  decode block since run 30), not the ~0.8 KB run 29 wrote down. It fits
  the 8 KB core0 stack.
- Channels the HLE can't follow are silent, because DirectSound is muted:
  samples outside ROM, one-shots shorter than a frame, and reversed samples
  (that path has still not been played by any script).

**Changed (`gba_mp2k.h`):**
- **Reverb history at the engine's rate**, as the engine keeps it
  (`pcmBuffer`):
  - one int16 per 13 kHz sample (`MP2K_REV_ONE` = 64 units per sample
    unit), in a ring of `pcmDmaPeriod × pcmSamplesPerVBlank` (Emerald 7 ×
    224);
  - **3.1 KB** (`MP2K_REV_CAP` 1584, the `pcmBuffer` length), ~1.3 KB
    touched a frame;
  - each history sample is the mean of the output samples within half an
    engine sample of it. It's stored one sample late, so reads (linear
    interpolation at `i × spv / out_spf`) only ever see the old contents,
    as the engine's do.
  - The whole HLE is now ~5 KB of explicit PSRAM (was ~25 KB).
- **Channels whose volume is 0 on both sides all frame are skipped.**
- **Against run 30's render** (`--mp2k`, title and battle): −34 dB overall,
  **−45 dB below 1 kHz**, −21 to −23 dB above 3 kHz. The difference is the
  reverb tail now limited to the engine's 6.7 kHz band, as on a real GBA.
  Per-frame click energy is the same as run 30's (at the plan seam 2.54× vs
  2.57× the mean: note onsets, in both).
- A first try that read the history half a sample back was −29 dB below
  1 kHz: the feedback compounds a half-sample shift every 7 frames.

**`run_tests.sh`: ALL PASS** (mp2k title 99.94%, battle 99.98%).

**On hardware (run 31), check:**
1. `music N us` in a trainer battle, against run 30's 1.4–2.07 ms, and the
   underruns in those windows.
2. The music and cries sound as in run 30, reverb included (it should be
   very slightly darker).
3. Does the trainer-battle transition still stall? It isn't the HLE (run
   30: 376 us in that window).

**Run 31 on hardware:** "seems good". `music` in quiet windows is 1.1–1.3 ms
(run 30: 1.37–1.52 ms) and 1.6–1.8 ms in battle (run 30: 1.9–2.07 ms),
about 0.2–0.3 ms less. The steady overworld frame is 8.2 ms (run 30:
8.6 ms). One busy battle window still had 62 underruns. The transition
stall is unchanged (max 151 ms, `music` 280 us in that window).

### Run 32 (2026-11-25): the game's own mixer stubbed (`build/gba_run32`, `.pp` v5, `BOARD_REV_6 0`)
**Why:** with the HLE playing the music, the game's mixer (`SoundMainRAM`,
copied to IWRAM at `SoundMainRAM_Buffer` = 0x03001AA8) still ran every
frame. That's about half of all guest instructions, and its output was
muted.

**How (`cores/gba/gba_mix.c`, gba.h `mix_pc`):**
- **An interpreter stub at `SoundMainRAM_Buffer`, like `fprog`.** The `.pp`
  (now **v5**) carries `mix_pc`: the native code exits there, and the
  interpreter calls `gba_mix_stub`. It acts only while `mix_on` (the HLE
  allocated: `gba_mp2k_begin`). Otherwise the real code runs, interpreting
  only a few instructions before it's back to native code.
- **`gba_mix_model` does what `SoundMainRAM` does to the channels, without
  mixing:**
  - the envelope (attack, decay, sustain, release, pseudo-echo) and the
    status flags;
  - each channel's `currentPointer`, `count`, `fw` and `xpi`, advanced
    sample by sample through the same paths (fixed, interpolated,
    `_Unk1`'s compressed and/or reversed, loops, run-outs). It follows the
    asm's quirks: a plain one-shot that runs out keeps its old pointer; a
    compressed one stores `count` 0.
  - `pcmBuffer` and the DPCM decode buffer are left alone. Only the sound
    DMA reads them, and DirectSound is muted.
- **It charges the game the mixer's own time.** The model adds up the
  interpreter's cost of every instruction the real code would run (the
  native code charges the same). The stub charges that a slice at a time,
  with `r6` = 'MIX0' and `r7` = cycles left, so events and IRQs land when
  they would have and a save state mid-charge is exact. Then it runs the
  epilogue (`ident` back, registers popped, `bx` to `m4aSoundMain`). The
  game's timing doesn't move.
- **Guards:** the IWRAM code must equal the ROM's `SoundMainRAM`
  (0x082DF0E0, 0x704 B) byte for byte; `maxLines` must be 0 (Emerald's
  `gMaxLines`, so there are no `VCOUNT` checks); `maxChans` ≤ 12.

**Checked on the PC (`run_tests.sh`, ALL PASS):**
- **`GBA_HOST_MIX_CHECK=1`:** at every entry the model runs on a copy, then
  the real mixer runs. Channels and cycles must match exactly.
  - title 1,654 runs and battle 4,763 runs (13 with a compressed cry):
    **all exact**;
  - **fuzzed** (`GBA_HOST_MIX_FUZZ=1`: channels scrambled before each run,
    reverb flipped between runs), newgame: 17,584 runs, 1,526 with
    compressed and 16,910 with reversed/special samples, **all exact**.
- **With the stub on, through the device image:** boot, battle, continue
  and save are **pixel-identical** to the recorded PPU output on every
  frame, and an in-game SAVE writes the same save chip. newgame (17,586
  frames) was also identical, checked by hand.
- **`--mp2k` WAVs bit-identical to run 31** (title, battle).
- **Work saved:** interpreter guest instructions per frame in battle fall
  from 46.4k to 24.6k (−47%). The host's device-image run takes 42% less
  time.
- **Sizes:** GBA code slice 44,416 (GB's 44,824 still sets the region);
  state slice 58,200 of 58,224. The stub and model are core0 flash.

**On hardware (run 32), check:**
1. **Copy `build/gba_run32/emerald.pp` to the card as `GBA/emerald.pp`**
   (v5; the old one says "emerald.pp: rebuild it"). The first launch
   rewrites the flash slot.
2. The `[GBA]` line: `avg` frame time against run 31's (battle 9.6–12.4 ms),
   and the underruns in a trainer battle. `stub N` should equal the frames
   run.
3. Music, cries, saving and Load State as in run 31.

**Run 32 on hardware:** "seems good". It played through wild battles; the new
`emerald.pp` flashed (46 of 1,406 sectors rewritten). `stub N` equals the
frames run in every window, turbo included, so the game's mixer never ran.
- Overworld `avg` is 8.3 ms (run 31: 8.2). Battle windows are 9.3–10.5 ms
  (run 31: 9.6–12.4), but the sessions played different content, so the
  saving isn't measurable from these windows.
- Battle underruns are 23 / 17 / 6 (run 31: 62 / 11 / 18; run 30: 38–80).
- The battle-transition stall is unchanged (max 154 ms, `music` 285 us in
  that window).

### Run 33 (2026-11-25): finding the battle-transition stall (`build/gba_run33`, same `.pp` v5)
**The question:** going into a battle, one frame takes 151–154 ms (runs 30–32),
and in run 30 the display fell to 8 fps. The music isn't it (~280 us).

**On the PC, the stall isn't there.** `gba_host` now has
`GBA_HOST_FRAME_PROF=1`: one line per frame with the guest instructions
interpreted, the runtime's exits and slow calls, the M33 instructions Unicorn
ran (`--pp`/`--rt`), idle halts, BIOS calls, the video mode and mosaic, and with
`--ppu-defer` core0's waits for the worker and full VRAM logs.
- `battle.script` with `--pp --mp2k --ppu-defer`: the wild transition (Slice:
  an HBlank IRQ every line, 147 halts a frame) is frames 1536–1574, at ~0.4M M33
  instructions, 13.5k interpreted and 1.35k slow calls a frame. The battle's
  setup (1575–1577) peaks at 1.37M M33 + 12.7k interpreted. Most frames are
  0.1–0.3M; the worst in the whole run are boot (2.3M) and CONTINUE. Even
  slowed down several times, that is 10–25 ms, not 150.
- **Every base transition, tried:** the wild-normal entry of
  `sBattleTransitionTable_Wild` (ROM 0x54FE88) patched to each of the 12 base
  effects (Blur … Angled Wipes, the trainer ones included) in a scratch ROM, the
  same encounter replayed. At most 9–10 extra waits for the worker in a
  frame, a few full VRAM logs, the same instruction peaks. None use mosaic at
  the frame's end in this scene. Nothing near a stall.

**So it's something the PC can't model:** XIP misses on cold code (the
battle's setup runs a lot of the 4.4 MB of translated code in flash, behind a
16 KB cache, plus ROM data in PSRAM), or core0 really waiting for core1 (a
mid-frame video write waits for every captured line, and core1 won't start a
frame while the last one still waits its turn on screen).

**Run 33 = a measurement on the device (`gba_core.h`, `GBA_TIMING` +
`GBA_PROFILE`):** the core's profile buckets (scheduler, interpreter, native,
slow path, BIOS, DMA, APU, PPU capture, wait-for-core1), cleared every frame,
with the XIP counters. The window's worst frame keeps its split; when it's over
33 ms, the report prints one more line:

    [GBA] worst N us: sched us/misses interp ... native ... slow ... bios ... dma ... apu ... ppu ... wait ... (us/misses) | music N | waits N over N[ | not drawn]

The split lives in PSRAM for the session (a 4-byte pointer in the GBA state
slice, which had padding for it): `.bss` and both GBA slices are the same size
as run 32's, so the EWRAM pages land as before. The buckets already ran in every
device build; the new costs are a 144-byte memset a frame and the line when a
frame stalls.

**On hardware (run 33), check:**
1. Flash `build/gba_run33/RP2350_GBC.uf2`. The card's `emerald.pp` (v5) stays.
2. Walk into a trainer battle (and a wild one). Send the `[GBA] worst` lines
   and the `[GBA]` line before each.
3. Reading it: big `native` misses = cold code in flash; big `wait` = core0
   held by core1; big `bios`/`dma` = the copies/decompression.

**Run 33 on hardware (2026-11-25):** the stall is **not** a battle transition.
- The 153 ms frame is in the session's **first** window (54 → 8 → 11 fps about
  4 s after launch): `interp 148300 us / 4704 misses`, everything else small,
  `wait 0`. That's pure interpreter work, not code fetch from flash, and not
  core1. The second window's 67 ms frame is the same (interp 56 ms).
- Battle windows' worst frames are 45–50 ms: `native` 17–26 ms with 20–33k
  misses (cold code in flash), `dma` 16–24 ms or `bios` 15–25 ms in some, `wait`
  ~0. The trainer-battle window: 52 fps, 57–64 underruns, worst 48 ms with
  `interp` 13 ms.

**What the interpreter runs:**
1. **Boot and CONTINUE: the save chip, read a byte at a time.** The PC
   (`GBA_HOST_FRAME_PROF`, now with each frame's host C time and where the
   interpreted instructions were) shows boot frames ~175–195 at ~135k
   interpreted instructions each, all Thumb at 0x03007D4E–0x03007D84: the
   stack copy of `ReadFlash_Core` (ROM 0x082E1AB0), a 7-instruction byte loop.
   The recipe leaves stack code to the interpreter (§9). On the device that is
   ~1.1 us an instruction: the 148 ms.
2. **HBlank-IRQ scenes (the battle transitions): IntrMain.** With the user's
   state at a trainer (`state1.sta`; `tools/gba_host/state_conv` converts a
   device state for `gba_host`, since a state is the raw `gba_t` and pointers
   are 4 bytes there, 8 here), the Pokéballs-trail transition runs ~50 frames
   of 148 HBlank IRQs each. `GBA_HOST_PC_HIST=FROM,TO` (interpreted pcs) shows
   ~58 ARM instructions interpreted per IRQ: our BIOS IRQ stub (0x18,
   0x128–0x13C) and IntrMain_Buffer after its first `mrs r0, SPSR`. MRS/MSR
   are INTERP stubs, and after one the interpreter runs to the next
   checkpoint: the IRQ scan, FoundIntr, the return path. 13.5k instructions a
   frame, ~13 ms on the device.

### Run 34 (2026-11-25): the save-chip read in C (`build/gba_run34`, same `.pp` v5)
**`fread` (gba_cpu.c), exact like `twait`.** At the loop head, once a lap
has been timed between two arrivals in the same slice, the laps that keep the
budget above 0 at the head (never the last, never with an IRQ pending) are done
in C. The interpreter's costs are fixed per instruction, so one timed lap is
every lap's cost. Bytes go through `gba_read8`/`gba_write8`, or with the chip
in read mode into EWRAM straight from its bank, page by page. Registers and
flags are left as the last `cmp r3, r2` would leave them, and the instruction
counts are charged.
- **No new `.pp`:** the stack address changes, so the head is found by the
  code's bytes. The runtime's MISS exit into IWRAM (native `ReadFlash` jumping
  to the stack copy) calls `gba_fread_probe`, which checks the 14 halfwords
  of entry + loop.
- **Gate:** new `PASS fread` line. CONTINUE on the device image with and
  without it (`GBA_HOST_NO_FREAD=1`): 286,257 bytes by the stub, 127 state
  hashes and 1,278 frames identical. Every other line still passes.
- **PC cost:** the worst boot frame's C time is 1,744 → 196 us (a normal
  frame is ~100–170). Over the boot + CONTINUE reads, 35.3 → 10.7 ms in total.
- **Sizes:** GBA code slice 44,456 (+40; GB's 44,824 sets the region), state
  slice unchanged (the stub's statics are plain `.bss`: +32 B, ~60 B left
  above the SRAM reserve, so EWRAM should stay at 3 SRAM pages).

**On hardware (run 34), check:**
1. Flash `build/gba_run34/RP2350_GBC.uf2`; `emerald.pp` stays.
2. Launch and CONTINUE: no 8 fps second, and no `[GBA] worst` line from
   `interp` in the first windows.
3. The load line still says `EWRAM 3/64 pages SRAM`.

**Next: the IRQ path (item 2).** Options:
- native resume right after an INTERP stub (translator: block start + a
  dispatch entry after each MRS/MSR; the interpreter hands back at that pc
  without adding a checkpoint, so timing is unchanged; new `.pp`);
- or MRS/MSR native through a helper (banked SP/LR swap);
- or an exact IRQ-entry/exit stub for the BIOS stub + IntrMain, like the
  mixer's.

**Run 34 on hardware (2026-11-25):** the boot stall is gone. The first window
after launch is 59.5 fps (run 33: 38 fps, a 153 ms frame); its one 75 ms frame
is the game clearing memory once (`bios` 30 + `slow` 22 + `native` 20 ms), before
the first picture. Still slow:
- title/CONTINUE (46 fps, 67 frames not drawn): worst frame `dma` 19.6 +
  **`wait` 18.7 ms**;
- map loads: `dma` 23.9 + `native` 17.7 ms (20k misses);
- trainer battle (46 fps, 57 underruns): `interp` 13.4 + `native` 26.7 ms (36k
  misses).
EWRAM still 3/64 SRAM pages (12,344 B free vs the 12,288 reserve).

### Run 35 (2026-11-25): DMA as blocks, and native code after INTERP stubs (`build/gba_run35`, **`.pp` v6**)
**1. DMA (gba_io.c `dma_block`, gba_video_write_block).** `GBA_HOST_FRAME_PROF`
now lists each frame's DMAs. The big ones are Emerald clearing VRAM: 98,304 B in
one fill (~49k halfword units), or 24 × 4 KB on CONTINUE. Map loads are several
4 KB copies into VRAM a frame. One unit at a time each costs a read and a write
call. From VBlank on, each VRAM write is a log entry, so a big one overflowed
the log (1,024 entries) into a sync: core0 waiting until core1 has drawn the
whole last frame, which itself may wait its turn on screen (the 18.7 ms).
- A DMA of ≥16 units, between plain memory, is done as blocks:
  - sources EWRAM, IWRAM or ROM (stored bytes only: not the GPIO port, a
    chunk's fill tail, or past the end), incrementing or fixed (a fill);
  - destinations EWRAM, IWRAM or VRAM, incrementing.
  - RAM to the same RAM only if the ranges can't overlap. Anything else
    (I/O, palette, OAM, the save chip, decrementing) is refused before
    anything is touched, and the unit loop runs.
- VRAM writes keep the deferred PPU's rules, now for a block at once
  (`gba_video_write_block`):
  - mid-frame: drain, then straight in;
  - from VBlank, straight in if the worker is done and nothing is logged;
  - else **one range entry** (two log slots): a fill carries its value, and a
    copy's bytes go to a **stage** (`gba_ppu_defer_t.stage`). The device
    gives it 64 KB of PSRAM per session (`GBA_DEFER_STAGE`); none = single
    writes as before. `gba_ppu_sync` applies ranges in order with the single
    entries.
- PC: CONTINUE's full-log overflows 11 → 2. Hashes and pictures are
  identical (with and without the stage: `GBA_HOST_NO_STAGE=1`).

**2. Resume after INTERP stubs (gba.h `gba_resume_pc`).** With the user's
trainer state, `GBA_HOST_PC_HIST` showed ~58 ARM instructions interpreted per
HBlank IRQ (148 a frame): after IntrMain's first `mrs` (an INTERP stub), the
interpreter ran on to the next checkpoint.
- The translator already makes the instruction after any INTERP stub a block
  start. Those points are now **indexed in the image (`.pp` v6)** as
  checkpoint-only keys, so the dispatcher for indirect jumps never takes
  them.
- The runner sets `gba_resume_pc` = the next instruction. Arriving there (not
  a checkpoint), the interpreter asks `native_ready` and hands over. No
  checkpoint is added, so the budget and IRQ checks stay where they were.
  Host `--rec` has it too (`GBA_HOST_NO_RESUME=1` turns it off there).
- **Bug it exposed (fixed):** the SWI slow path took the Thumb bit from
  `g->cpu.cpsr`, which keeps the state native code was *entered* in. Native
  ARM code that `bx`-es into Thumb and then calls a SWI (crt0 → AgbMain →
  RegisterRamReset) handed the interpreter a Thumb return address as ARM:
  garbage from frame 1. The SWI call site passes `next | T`, and both runners
  now take T from there. Latent until now: ARM → Thumb branches only ever ran
  interpreted (crt0, IntrMain).
- Trainer transition (`state1.sta`, frames 16278–16329), per frame:
  13,559 → **3,690** interpreted instructions (left per IRQ: the BIOS stub's
  8 and the 5 MRS/MSR themselves), native entries 590 → 1,774, M33
  instructions 399k → 650k. On the device that should be ~13 → ~4 ms of
  interpreter plus ~2 ms of extra entries.

**Gate:** ALL PASS (CONTINUE: 127 hashes identical to the reference in `--rec`
and `--pp`). Debug-only host options added on the way: `GBA_REC_TRACE_X=1`
(scheduler fields on checkpoint trace lines) and `GBA_REC_TRACE_ENTRY=1`
(every native entry in frames 0–1, no forced exits). `GBA_REC_TRACE` forces
an exit at every checkpoint, which can hide bugs that need long native runs:
it hid this one.

**Sizes:** GBA code slice 44,696 (+240; 128 B left under GB's 44,824);
`gba_ppu_defer_t` +12 B (SRAM heap), `.bss` +4: ~40 B left above the SRAM
reserve.

**On hardware (run 35), check:**
1. **Copy `build/gba_run35/emerald.pp` to the card as `GBA/emerald.pp` (v6)**
   and flash `build/gba_run35/RP2350_GBC.uf2`. The first launch rewrites the
   flash slot (~1 min dark).
2. The load line: still `EWRAM 3/64 pages SRAM`.
3. Title → CONTINUE, a map change, the trainer battle (`state1.sta`): the
   `[GBA]` lines (fps, undrawn, underruns) and the `[GBA] worst` lines
   (`dma`, `wait` and `interp` should be small).

**Run 35 on hardware (2026-11-25):** title, CONTINUE and map changes are clean:
no worst frame over 33 ms (run 34: `dma` 20–24 + `wait` 18.7 ms). EWRAM still 3/64
SRAM (12,332 B free vs 12,288). The trainer transition **still drops frames**:
51.4 fps, 57 underruns, FPS 55 → 36 for about a second. Its worst frame is 49 ms,
now `native` 30 ms / 44.6k misses (cold code at the battle's start) +
`interp` 7 ms (was 13.4) + `sched` 4.2 ms. The worst line is one frame, and the
transition's typical frame isn't visible. On the PC a transition frame is
1,774 native entries, 1,379 interpreter exits, 2,746 slow calls and 3.7k
interpreted instructions (per HBlank IRQ: ~12 round trips between native code
and the interpreter, ~18 slow calls).

### Run 36 (2026-11-25): the slow frames' average (`build/gba_run36`, `.pp` v6 unchanged)
`gba_core.h` only: frames over 16 ms (`GBA_SLOW_FRAME_US`) sum their buckets
and the runtime's counts (native entries, interpreter exits, misses, slow calls)
into the PSRAM struct. A window with ≥5 of them prints

    [GBA] N slow frames, avg U us: sched us/misses ... | each: E native entries, I interp exits, M misses, S slow calls

so the cost of an IRQ round trip and a slow call on the device can be read
against the PC's counts. Same sizes as run 35.

**Run 36 on hardware (2026-11-25), the trainer transition:** 64 slow frames,
**avg 26.7 ms**: `native` 8.8 (20.5k misses), `interp` 5.8, `apu` 3.4, `sched` 3.3,
`slow` 1.6, `bios` 0.9, `wait` 0.8, `dma` 0.3, music ~1.6. Each frame: 1,566 native
entries, 1,216 interpreter exits, 202 MISS exits, 2,429 slow calls. Every HBlank
IRQ still bounced between native code and the interpreter ~8 times (the BIOS stub,
IntrMain's five MRS/MSR, the return), and on the device each bounce costs a few
µs: `interp` + most of `sched`.

### Run 37 (2026-11-25): MRS/MSR inside native code (`build/gba_run37`, **`.pp` v7**)
**A `SYSREG` helper (gba_rec.h).** The translator emits `mov r12, pc` + a call
for ARM MRS/MSR (register and immediate forms) instead of an INTERP stub.
`h_sysreg` (gba_rt_m33.S) is a SLOW call: `slow_call` spills every guest
register, SP, the budget and the flags into the context and reloads them all,
so the C side may switch modes. `rt_slow` `REC_OP_SYSREG` runs
`gba_cpu_step_arm` (the interpreter's prologue + `arm_psr`: its banking, SPSR and
cost), with T forced to 0 (native ARM code is running; `g`'s T bit is stale),
then `check_event` (a cleared I bit lets a pending IRQ in at the next
checkpoint). The host `--rec` runner has the same hook. Exact as before: the
interpreter's step and cost, the same checkpoints.
- The wrapper is not `step_arm` itself: a second caller made the compiler
  move step_arm's ARM handlers (`arm_data_proc`, `arm_block`, `arm_single`,
  `arm_halfword`) out of `gba_cpu_run`'s SRAM copy into flash (the GBA slice
  shrank 3.4 KB: the tell). Only `arm_psr` (272 B) is shared in flash now. **Check
  with `nm` after touching gba_cpu.c that nothing of the interpreter left SRAM.**
- Trainer transition per frame (PC): interpreter exits 1,379 → **2**, native
  entries 1,774 → **397**, interpreted instructions 3,690 → 2,314 (our BIOS stub,
  7 a IRQ, and the idle loop), slow calls 2,746 → 4,123 (the MRS/MSR, each a
  slow call instead of two exits and two entries).
- Testing note: **zsh doesn't word-split `$var`.** `$mode` holding
  `--rec <path>` reached gba_host as one unknown argument, so the run was the plain
  interpreter, which "differed". Spell the arguments out.

**Sizes:** GBA code slice 44,680 (144 B left); `.bss`, state slice and heap
as run 35.

**On hardware (run 37):** copy `build/gba_run37/emerald.pp` (v7) to
`GBA/emerald.pp`, flash the uf2. Trainer battle from `state1.sta`: the slow-frame
line's `interp`, `sched`, entries and exits should drop. What's left is
`native` misses + `apu` + music, and the BIOS stub (next if needed: translate
it, or HLE the IRQ entry/return).

**Run 37 on hardware (2026-11-25):** works. The trainer transition's slow frames
are **24.7 ms** (run 36: 26.7): `native` 9.0 (20.7k misses), `interp` 3.9, `apu` 3.4,
`slow` 3.4, `sched` 1.6, `bios` 0.9, `wait` 0.5, music ~1.7. Each frame: 359 native
entries, **2** interpreter exits, 3,737 slow calls. Still 48 fps and 57 underruns
for ~1 s. Device costs read off runs 36 → 37: a native ↔ interpreter round trip
≈ 4.5 µs, a slow call ≈ 1.3 µs (~440 cycles). The profiler's own bucket switches
(DWT + two XIP counter reads each, ~4,000 a frame here) are part of that.

### Parked 2026-11-25 (after run 37): next up
Runs 33–37 were committed by the user in 45e3a15. All host-gated: the gate
on run 37's final code is ALL PASS (62).
1. **Measure without the profiler:** `build/gba_run38` = run 37 with
   `GBA_PROFILE 0` (no worst / slow-frame lines, only the `[GBA]` line; same
   `.pp` v7). Same trainer test. If the transition is near 60 fps, the profiler
   was the gap. gba.h's default is back to 1.
2. **The rest of the IRQ path,** if still needed: per HBlank IRQ our BIOS stub
   (7 interpreted instructions, one entry and one MISS exit) and ~25 slow calls
   (5 SYSREG, I/O). An exact C fast path for the BIOS entry/return, and/or
   cheaper slow calls (the profiler, slow_call's full spill for SYSREG).
3. `native` misses (~20k a transition frame, ~9 ms): ~~cold code~~. See
   "Diagnosis 2026-11-27" below: the helper blob runs from flash and the IRQ
   path thrashes the cache.
4. Older items: intro to 60 fps (core1 PPU), on-device translation, recipe
   miss log, Play Cartridge (v6).

**User decision (2026-11-25): the C fast path for the IRQ (item 2) is the fix
to do next**, ahead of run 38's profiler-off check. Parked for usage, not
started.

### Diagnosis 2026-11-27: the trainer transition is IRQ dispatch overhead (host, no code changed)
The "cold code" reading above (item 3) was wrong. A transition runs the same
code for ~64 frames, so it would be warm after the first. **The drop is the cost
of taking an interrupt on every scanline:** on the device, ~60 µs per interrupt
((24.7 − ~11 ms) / 229). A real GBA scanline is 73 µs.

**The scene.** The user's swimmer battle (`state1.sta`) uses **Swirl**. It
turns on the HBlank IRQ, which fires on all 228 lines (VBlank lines included).
With the VBlank IRQ that's **229 interrupts a frame**, not 148 as written
above. The transition is frames 16386–16442 of the run below (56 frames at
~4,100 slow calls each; a normal frame has ~70).

**Guest instructions a frame, transition vs normal overworld** (plain
interpreter, PC histogram, the mixer at `SoundMainRAM_Buffer` left out since
the device stubs it): 50.2k vs 24.9k. The extra:

| Guest code | Extra instr/frame | Per IRQ |
|---|---|---|
| `IntrMain` (ARM, IWRAM 0x03002750) | 12,276 | ~54 |
| `HBlankIntr` | 4,319 | ~19 |
| our BIOS IRQ stub (interpreted) | 1,591 | ~7 |
| `HBlankCB_Swirl` (the effect itself) | 3,637 | ~16 |
| `SetSinWave` + `Sin` (main loop, once a frame) | 5,678 | — |

~72% of the extra work is **dispatching** the interrupt. The effect is 16
instructions a line.

**Slow calls per IRQ: ~18** (`GBA_RT_SLOW_HIST`, the transition's range
minus the frames before it): IE stored twice, IF once, IME three times, IE /
IME / VCOUNT loaded, BG1/2/3HOFS (0x014/0x018/0x01C) stored by the swirl
callback, and `IntrMain`'s 5 MRS/MSR (SYSREG).

**M33 instructions a frame** (`--rt`, every Unicorn instruction attributed to
its host address, then to a guest pc or a helper):

| | Normal | Transition |
|---|---|---|
| Total | 162k | 599k |
| Helper blob | 125k | **500k (83%)** |
| Translated game code | 37k | 99k |

The helpers' extra: `slow_call` (spill + reload of all guest state) **+114k**,
the I/O load/store helpers ~+140k (`h_st16` +36k, `h_st32` +20k, `h_ld32a`
+20k, `h_ld32r` +18k, `h_ld16r` +15k, ...), `h_dispatch` (indirect jumps)
+31k, `h_sysreg` +14k, `h_check` +10k. Not counted: the C each slow call runs
on the device.

**Where that code lives on the device:**
- **The helper blob runs from flash:** the image slot (translated code calls
  `pp->base + blob_off + ...`; the firmware's own copy, `gba_rt_table` at
  0x1020C068, is in flash too). 17 KB, bigger than the whole 16 KB XIP cache
  it shares with translated code and the PSRAM data (61 of 64 EWRAM pages).
  This is where the ~20k misses a transition frame come from.
- Part of the slow-call C is in flash too: `gba_io_write16` (1.9 KB),
  `gba_io_read16`, `gba_io_write8`, `gba_irq_pending` (runs in `check_event`
  after **every** slow call, and at every interpreter checkpoint),
  `gba_cpu_set_mode` (IRQ entry, mode-switching MSR), `gba_cpu_step_arm` +
  `arm_psr` (SYSREG). Only `gba_cpu_run`, `gba_rt_slow`/`rt_slow` and the
  `gba_read*/write*` front ends are SRAM.
- The interpreted BIOS stub has no checkpoint bits, so each of its
  instructions asks `native_ready` → `gba_pp_lookup`, which probes the 1 MB
  dispatch table in flash. That's several probes per IRQ, plus a native entry
  and a MISS exit.

**What the fix has to cover** (user's choice: the C fast path):
1. **C HLE of the BIOS stub + `IntrMain`:** IRQ entry, the IE/IF scan, IME
   handling, the mode switches, the call to the handler, the return. Charge
   `IntrMain`'s exact cycles, like `gba_mix_model` does for the mixer (host
   check: model vs real, state hashes identical). This removes the
   interpreter round trip, the 5 SYSREG calls and ~9 I/O slow calls per IRQ:
   most of the ~60 µs. Its C must be in SRAM (GBA_HOT), and the code slice has
   144 B left, so something has to move out.
2. **Stores to side-effect-free I/O registers without a slow call** (BG
   scroll, blend, window...): a fast path in the store helpers. This helps
   every scene, not just transitions. Check the deferred PPU's capture rules
   first (line captures read the registers).
3. Structural, later: the helpers in SRAM. Translated code reaches them with
   direct branches, which can't reach SRAM from the flash slot, so it needs
   another call form and a new `.pp`.

**How it was measured** (reproducible, no project change):
- Host state: `sh tools/gba_host/state_conv/run.sh state1.sta OUT.state`.
  Script: `load OUT.state` / `hold - 20` / `tap B 4 40` (one B isn't enough: a
  "DAD's advice" box) / `hold LEFT 150` / `hold - 100` / `tap A 1 50`
  (the swimmer's line; the transition starts at frame 16386) / `hold - 56`.
- Per-frame counts: `GBA_HOST_FRAME_PROF=1 ... --pp tools/gba_host/out/emerald.pp
  --mp2k --ppu-defer`. Slow calls by op/register: `GBA_RT_SLOW_HIST=1`
  (it doesn't list SYSREG).
- Guest functions: `GBA_HOST_PC_HIST=from,to` with the plain interpreter.
  The stock tool prints only the top 60 pcs, all mixer here; a scratch copy
  printed them all, symbolised with `GBA/ref/pokeemerald/pokeemerald.elf`.
- M33 by guest pc / helper: a scratch copy of `gba_rec_uc.c` whose
  `m33_count_hook` counts per host address in a frame range of its own (`M33P`),
  with `--rt cores/gba/emerald_usa.recipe`, mapped back through
  `rec.seg[].map` and the `gba_rt_m33.o` symbols. **Don't take M33 counts in
  frames where `PC_HIST` is on:** its `insn_hook` turns fast paths off
  (frame 16320: 136k → 293k).

Tools added in runs 33–37: `GBA_HOST_FRAME_PROF`, `GBA_HOST_PC_HIST`,
`tools/gba_host/state_conv` (device `.sta` → host state; the user's trainer
state is `state1.sta` in the repo root: load, B to dismiss, walk LEFT),
`GBA_HOST_NO_FREAD` / `NO_STAGE` / `NO_RESUME`, `GBA_REC_TRACE_ENTRY`.

### Run 39 (2026-11-27): the IRQ path in C (`build/gba_run39`, **`.pp` v8**)
The fix the diagnosis above lists as item 1 (the user's choice), plus two
cheaper parts of the same per-IRQ cost.

**1. The BIOS stub and IntrMain in C (gba_cpu.c `irq_fast`, gba.h `irq_pc`).**
- It sits in the interpreter's checkpoint branch, for the BIOS stub's pcs
  (0x18, 0x128–0x13C), IntrMain's entry (`irq_pc` = IntrMain_Buffer,
  0x03002750) and IntrMain_RetAddr (`irq_pc` + 0x12C). After `take_irq` the
  next checkpoint is 0x18, so every IRQ goes through it.
- **Exact by construction.** Only a checkpoint can stop the real code: each
  BIOS instruction (outside the translated code), IntrMain's entry, the
  handler's entry, RetAddr, and the code returned to. Between two of them the C
  does what the instructions do, in one go:
  - the registers, the banked SP/LR/SPSR and the CPSR, flags included (the last
    `ands` leaves C cleared from the DMA 0 test on);
  - the words pushed on the IRQ and SYS stacks;
  - IME, IF and IE, each as `gba_io_write16` would write it.

  Each instruction is charged its interpreter cost, which is what native code
  charges too: BIOS entry 18 cycles, IntrMain 62 (VCount) or 65 + 3k (k = the
  bit's place in its order), RetAddr 22, BIOS return 11. At each checkpoint it
  stops where the interpreter would, out of budget or with an IRQ pending. The
  next slice carries on from that checkpoint, in C again.
- **Checks:** IntrMain's code and literal pool in IWRAM must equal the ROM's
  (0x08000248, 0x15C bytes), checked once a frame. Only its entry and RetAddr
  may be checkpoints on that path, so the plain interpreter, where every
  instruction is one, runs the real code. The real code also runs when there's:
  - a debugging hook;
  - the vector pointing elsewhere;
  - a stack outside IWRAM;
  - nothing or only the game pak pending (IntrMain spins);
  - RetAddr reached in a mode other than SYS.
- **The handler still runs native,** as before.
- **`.pp` v8:** the translator makes IntrMain_RetAddr an interpreter stub, so
  the handler's return exits there into the C, instead of running IntrMain's
  tail natively (5 slow calls) and missing at 0x138. RetAddr was already a
  checkpoint, so no checkpoint moved. Header field `irq_pc`; `gba_core.h` sets
  it each session.

**2. The idle loop's lap after each wake (gba_cpu.c `idle_lap`).**
WaitForVBlank runs its 5-instruction lap once after every wake before halting
again. In the swirl that's after ~148 HBlank IRQs a frame, each time
interpreted. When the lap loops back (`r3 & gMain.intrCheck` = 0), the C now
sets r0, r1 and the flags and charges 9 cycles. No checkpoint is inside the
lap, so this is exact too.

**3. Plain PPU registers and VCOUNT without the slow path's C (gba_rt.c).**
This is the diagnosis's item 2 in a cheap form. The access still goes through
the helper's `slow_call` (skipping that needs a new helper blob). At its top,
`gba_rt_slow` now handles these two cases itself, without the profiler,
`rt_slow` or the I/O functions in flash:
- a 16/32-bit store to a PPU register that is plain memory: 0x000–0x057 except
  DISPSTAT, VCOUNT and the BG2/BG3 reference points;
- a VCOUNT read.

The swirl callback does both on every line: it reads VCOUNT and writes
BG1–3HOFS. They're counted with the fast timer reads (`tpeek`, the bench's
"fast I/O").

**SRAM:**
- The ARM half of the interpreter (`step_arm` and its handlers, `shifter`:
  3.5 KB) moved to flash. With the IRQ path in C, Emerald interprets almost no
  ARM code: the BIOS stub was ~1,600 ARM instructions a frame in the swirl, and
  now none. The Thumb interpreter stays in `gba_cpu_run` (SRAM).
- `gba_cpu_set_mode` (4 mode switches per IRQ) and `gba_irq_pending` (after
  every slow call) moved into SRAM.
- **GBA code slice 44,680 → 43,472** (1,352 B under GB's 44,824).
- State slice 58,216 (+16 for the statics; 8 B left).
- `.bss` and the heap's start are unchanged from run 37, so EWRAM should still
  get 3 SRAM pages.

**Checked on the PC:**
- **The trainer swirl** (`state1.sta`, new `tools/gba_host/trainer.script`):
  551 frames through the device image. Every frame's state hash matches the
  checkpoint interpreter running the real code (`GBA_HOST_NO_IRQ=1
  GBA_HOST_NO_IDLELAP=1`). 13,904 IRQs and 8,310 laps went through the C.
- **Per transition frame** (frames 16387–16441, `--pp --mp2k --ppu-defer`):

  | | Run 37 | Run 39 |
  |---|---|---|
  | M33 instructions | 598k | **337k** |
  | Slow calls | 4,140 | **21** (+ ~890 on the fast I/O path) |
  | Interpreted instructions | 2,329 | **13** |
  | MISS exits (BIOS return) | 229 | **0** |
  | Interpreter exits | 3 | 232 (the RetAddr hand-over) |
  | Native entries | 367 | 342 |

  The interpreter exits replace the MISS exits one for one, so the round trips
  per IRQ are as before.
- **Gate:** ALL PASS (64). New `irq` lines: battle (4,765 frames, 18,645 IRQs
  in C), continue (1,278 frames) and trainer (551 frames, when `state1.sta` is
  in the repo root). Each matches the checkpoint interpreter running the real
  code, frame by frame, in state hashes and pictures.

**On hardware (run 39), check:**
1. **Copy `build/gba_run39/emerald.pp` to the card as `GBA/emerald.pp` (v8)**
   and flash `build/gba_run39/RP2350_GBC.uf2`. The old image is refused
   ("emerald.pp: rebuild it"). The first launch rewrites the flash slot (~1 min
   dark).
2. The load line: still `EWRAM 3/64 pages SRAM`.
3. The trainer battle from `state1.sta`: the `[GBA]` line's fps and underruns
   while the swirl runs (run 37: 48 fps, 57 underruns), and the slow-frame
   line, if any frame is still over 16 ms (run 37: 24.7 ms average; `interp`
   3.9, `slow` 3.4, `native` 9.0 with 20.7k misses).
4. Any other IRQ-heavy scene (the wild battle's Slice transition, menus): it
   plays as before. Save, Load State and CONTINUE work as in run 37.

**Run 39 on hardware (2026-11-27):** works. The trainer battle's Swirl
transition is smooth: the panel counter dipped to 58 once (run 37: 48 fps for
~1 s). The new `emerald.pp` flashed: 293 of 1,406 sectors rewritten. EWRAM is
still 3/64 SRAM pages (12,332 B free).
- **The swirl's frames no longer reach the slow-frame line** (>16 ms). In
  run 37 every transition frame did, at 24.7 ms average with ~2 interpreter
  exits each. Now the battle's window lists 8 slow frames, avg 26.6 ms, and
  each has 34 interpreter exits and 42 slow calls. A swirl frame would show
  ~230 exits (the RetAddr hand-overs), so these are the battle's setup after
  it:
  - `native` 6.3 ms with 9.3k misses;
  - `wait` (on core1) 7.6;
  - `bios` 4.9;
  - `apu` 3.3.

  The window's worst frame is 35.9 ms: `native` 25.2 ms with 30.8k misses,
  cold code at the battle's start (run 35: 30 ms / 44.6k). That window shows
  53.0 fps, 31 frames not drawn, 3 underruns.
- **Two early windows show 48.7 and 53.3 fps,** with 53 and 31 frames not
  drawn, while core0 averages 7.8–8.1 ms (max 10.2 / 18.9). Those frames are
  lost on core1 (PPU / scanout), not in the game. The scene isn't in the log;
  probably the intro, which has been ~50–55 fps since run 15 (§13, "intro to
  60 fps").
- The session's first window has the one-time memory clear (worst 75.6 ms:
  `bios` 29.6, `slow` 21.5, `native` 21.1), as since run 34.

---

## 18. The on-device translator (2026-11-27, run 40: `build/gba_run40`)

The user asked to start it ("Emerald: start the on-device translator"). The
first launch now makes the `.pp` image on the Pico Pal, from the user's own
ROM and the recipe in the firmware. `GBA/emerald.pp` on the card is no longer
read. The bytes are the PC's: the host gate checks the device's way against
`--pp-out`.

### What changed
- **The translator is bounded (cores/gba/gba_rec.c).** It's one translator
  for the host and the device, in three passes:
  - **A** decodes each segment into one flag byte per halfword, as before.
  - **B** runs the emitter with its bytes thrown away. It records the code
    offset of every block start in a compact table: a bit per halfword
    (`bmap`), a running count per 256 halfwords (`brank`) and one word per
    block (`boff`, 117,317 for Emerald).
  - **C** emits for real. Direct branches are encoded on the spot from B's
    offsets, since every branch target is a block start (`analyse` marks
    them). The dispatch stubs, one per branch to code that wasn't translated
    (48), come after all the code, in the same order as before.

  No encoding's size depends on a branch target, so B and C agree; this is
  checked at every block start. The 6 MB per-halfword map and the 3.6 MB
  fixup list are gone. The code goes to a growing buffer (host tools, which
  also get the full map they use for debugging) or out in 4 KB pieces
  through an 8 KB window (`gba_rec_t.out`, the device). Patches only reach
  back inside the instruction being emitted, which the window always holds.
  The size statistics are host-only (`GBA_HOST`), so they cost the device no
  SRAM.
- **The image is a stream (cores/gba/gba_pp.c).** `gba_pp_translate` writes
  the blob, the code as it is translated, the dispatch hash and the
  checkpoint bitmaps in image order. The caller writes the header last.
  `gba_pp_build` (host) is the same stream into memory. The hash entries and
  bitmaps come from `gba_rec_bits` (REC_B_*), which works without the full
  map. The CRC-32 uses a 16-entry table in flash (same values, ~4× the
  bitwise loop).
- **The ROM layout is streamed (gba_rt.c `gba_rt_layout_*`).** The header's
  `rom_len` / `rom_fill` / `zero_len` come from one in-order read, equal to
  `gba_rt_rom_layout` on the whole ROM.
- **The Emerald addresses (cores/gba/gba_emerald.h).** The idle loop, timer
  wait, flash program loop, mixer and IntrMain addresses were literals in
  `gba_host.c`. They're now shared, so the host and the device make the same
  image.
- **The recipe is in the firmware.** CMakeLists.txt embeds
  `cores/gba/emerald_usa.recipe` (98,430 B) as `build/gba_recipe_data.h` at
  configure time. If it's missing, an `ENABLE_GBA` build stops with an
  `#error`. **Committed since 2026-11-27** (the user's decision, after legal
  research: addresses and flags only, no game bytes), so any clone builds
  Emerald. `tools/gba_recipe/run_gate.sh` regenerates it in place; the dev
  report with the decomp's names (`out/emerald_usa.txt`) stays gitignored.

### On the device (gba_load.h)
`gba_load_image(rom_path)`, step 1 of `gba_machine_load`, runs before
anything else takes PSRAM:
1. **The slot already holds this firmware's image:** used as it is. The
   header records every input the image depends on: `GBA_PP_VERSION`, base,
   the blob's CRC and length, the recipe's CRC, the ROM's SHA-1 and the five
   addresses. If they match and the slot's bytes match the header's CRC,
   translating again would write the same bytes. Nothing is read off the
   card.
2. **Otherwise `gba_translate`:**
   - Parse the recipe (from flash).
   - Read the ROM once, in order, in 32 KB pieces. This gives its SHA-1, its
     chunk layout, and its code prefix (`gba_rec_rom_need`: 2,984 KB) in
     PSRAM. If it isn't the clean Emerald, the load fails and flash is
     untouched.
   - Translate, streaming into the slot through `gba_stage`, sector by
     sector, with skip-if-same (`gba_flash_block`).
   - Sector 0 (the header and the blob's first 3.5 KB) is written last.
   - Check the CRC from flash.
   - **PSRAM peak** ~5.7 MB of the 6.4 MB main pool: prefix 2.9 + flags 1.5
     + block table 0.7 + recipe 0.5 MB. The prefix is freed before the 1 MB
     hash is allocated. Everything is freed before the machine is placed.
3. **`GBA_RETRANSLATE` (settings.h, default 0):** 1 translates at every
   launch even when the slot is valid. Used as the hardware check: an
   identical image rewrites 0 sectors.

- **The picker:** `gba_launch_check` no longer looks for `GBA/emerald.pp`.
  The texts "No GBA/emerald.pp", "emerald.pp: rebuild it" and "emerald.pp:
  other ROM" are gone. No new on-screen text.
- **Cost:**
  - Flash: +24 KB of code, +99 KB of rodata (recipe). The firmware still ends
    at 2.85 MB.
  - SRAM: `.bss` +4 B (the translator's context pointer). The game slices are
    unchanged (GBA code 43,472, state 58,216).
  - Stack: the deepest new path is about +1.3 KB under `gba_machine_load`.
    The large locals (FIL, SHA-1, header, recipe) are on the heap.
- **Still dark while it runs,** like the full load (§17, "Parked after
  phase 2"). The progress screen comes next (below).

### Checked on the PC
- **Full mode** (`--pp-out`, the refactored translator): byte-identical to
  the run-39 image (5,621 KB, CRC `09f27a89`, 117,317 blocks, 48 stubs).
- **The device's way** (`gba_host ROM - --pp-stream RECIPE FILE`):
  - only the ROM's first 2,984 KB, in a buffer of its own;
  - the code through the 8 KB window;
  - the layout fed in pieces of 1 to 262,144 bytes, checked against
    `gba_rt_rom_layout`;
  - a file standing in for the slot, the header last.

  The image is byte-identical. It takes 0.11 s on the PC.
- **Sanitizers:** both modes are clean under ASan and UBSan. UBSan found
  `sx(..) << 12` / `<< 2` (left shift of a negative value) in the BL and B
  target arithmetic. That was already in the old code. It's now `* 4096` /
  `* 4`, the same values.
- **`run_tests.sh`:** a new line, `PASS stream`, compares the two images.

### On hardware (run 40), check
1. Flash `build/gba_run40/RP2350_GBC.uf2`. It is built with
   `GBA_RETRANSLATE 1`. The slot still holds run 39's PC image, so the
   device translates anyway.
2. Launch Emerald. Panel dark for longer than a cached launch: ~7 s reading
   the ROM, plus the translation.
3. The log (`[GBA] ...`):
   `image translated (RETRANSLATE): 5621 KB, CRC 09f27a89, 0/1406 sectors rewritten`.
   **0 rewritten = the device made the PC's bytes.** Note the two times
   (read+SHA-1, translate+flash) and the PSRAM before.
4. The game plays as in run 39.
5. Then `build/gba_run40/normal/RP2350_GBC.uf2` (`GBA_RETRANSLATE 0`): the
   log says `image: 5621 KB in flash, this firmware's (CRC 09f27a89 ...)`,
   with no card read for the image.

### Run 40 on hardware (2026-11-27): the device makes the PC's bytes
**`GBA_RETRANSLATE` build: PASS.** The log line was
`image translated (RETRANSLATE): 5621 KB, CRC 09f27a89, 0/1406 sectors rewritten`.
- **Times:** read + SHA-1 10,023 ms for 16 MB (~1.6 MB/s); translate + flash
  compare 5,983 ms.
- **Memory:** the allocator's spill log shows the planned buffers:
  - recipe CODE list 319,980 B, prefix 3,055,616, flags 1,526,424, `bmap`
    190,808, `boff` 468,236;
  - the 1 MB hash landed at the prefix's address, so the prefix was freed
    first;
  - "PSRAM 3296 KB used before" is the prefix plus the recipe.
- **After the load:** SRAM after the machine 12,328 B free (run 39: 12,332;
  −4 B = the context pointer), EWRAM still 3/64 SRAM pages.
- **Play:** as run 39. The worst frame, 75.6 ms, is the one-time memory clear
  with the same split as run 39. One window at 46.9 fps with core0 ~8 ms is
  the known core1-bound one.
- This launch's ROM load took the full path (`0 from the flash cache … tag
  written`, 12,764 ms, 0 sectors rewritten), although run 39 should have left
  a valid tag. The cause is below.

**Normal build (`GBA_RETRANSLATE 0`): the image half passes.** The log line
was `image: 5621 KB in flash, this firmware's (CRC 09f27a89, checked in 421
ms)`, with no translation and no card read. The ROM again took the full path
(`0 from the flash cache`, "checked in 0 ms": the tag's header fields failed
before any chunk CRC), 12,743 ms.

**Why the tag never survived: flashing firmware erases it.** Every UF2 the
build makes carries picotool's RP2350-E10 workaround block, an absolute-family
block (`0xe48bff57`) at **0x10FFFF00**, inside the last flash sector. That
sector was `GBA_TAG_OFF`. So every firmware flash erased the tag, and the next
launch re-read and re-hashed the whole ROM (~12.7 s). It had happened after
every flash since the tag existed. Launches without a reflash in between were
cached.

### Run 41 (`build/gba_run41`): the tag below the slot
- `GBA_TAG_OFF` is now `GBA_SLOT_OFF - 4 KB` (0x4BF000), the sector just
  below the slot. Nothing writes there: the Game Boy loader's flash path is
  compiled out (`ROM_FLASH 0`), and the firmware ends at 2.85 MB.
- The last sector stays unused (`GBA_USE_END` = 16 MB − 4 KB). The image and
  the ROM chunks stop there, as before, so no ROM space is lost.
- The firmware guard now checks against the tag's sector: a firmware that
  reaches 0x4BF000 is refused before anything is written.

**On hardware, check:**
1. Flash `build/gba_run41/RP2350_GBC.uf2` and launch. Expect the full ROM path
   once (the new tag sector has no tag yet).
2. Back out and launch again: `6 from the flash cache`, a few seconds.
3. Reflash the same UF2 and launch: **still `6 from the flash cache`.** The
   tag survives a firmware flash.

**Run 41 on hardware (2026-11-27): works.**
- **First launch:** full path once, 12,809 ms. "checked in 53 ms" is the
  erase of the new tag sector. Tag written.
- **The next two launches:** `6 from the flash cache, checked in 422 ms;
  SHA-1 skipped (tag); tag unchanged`, 4,249 ms (was 12.7 s). The image is
  still `this firmware's` (421 ms).
- **A cached launch's load is now ~4.7 s:** image check 0.42 s, ROM
  4.25 s (the PSRAM chunks read off the card plus the CRCs of the flash
  chunks).
- **The tag survives a reflash:** the user reflashed the same UF2 right
  before the third launch, which was cached.

### Next
- **The first-launch screen** (§17, "Parked after phase 2"): lit, with live
  progress. It covers reading the ROM, translating, writing the image and
  writing the ROM chunks. Design (a): core1's scanout from SRAM only, held off
  flash during each sector write. **Its text goes to the user before it's
  built.**
- A first launch reads the ROM twice: the translator, then `gba_load_rom`'s
  full path, with its own SHA-1. One read could serve both.
- The five addresses could move into the recipe (an `IDLE`-style section).
  That means a new recipe and a new `recipe_crc`.

### Run 42 (`build/gba_run42`): the setup screen
The text is the user's (2026-11-27), chosen from three mockups: the minimal
layout plus the "once" line, no step names.

```
    Setting up Emerald          (yellow 0xFFD24A, as the Co-Processor update screen)
  This happens only once.       (white)
  [##########..........]        (the cart app's bar, 116 x 6: track 0x404040, fill 0x9AD0FF)
           48%                  (white)
     Do not power off.          (white)
```

- **When it shows:** `gba_setup_needed` (gba_load.h), before anything is
  placed, finds setup work for the launch: the slot has no image for this
  firmware (or `GBA_RETRANSLATE`), or the tag doesn't name this ROM file and
  image (the ROM's full path). A cached launch is unchanged: dark, ~4.7 s. The
  slot check it does is kept for `gba_load_image`, so the 0.42 s CRC runs
  once.
- **One bar for the whole job.** Each step's share is roughly its time on a
  first launch: ROM read 15%, translation 40%, ROM copy 45%. A ROM-only setup
  gives the ROM copy 100%.
  - **ROM read:** bytes read.
  - **Translation:** passes A and B 10% each (`gba_rec_t.progress`, every
    512 code ranges), then the image's sectors streamed against the size the
    slot's last image had.
  - **ROM copy:** position in the file (`gba_load_rom`'s chunk reads, sector
    writes and tail checks).

  It redraws when the percentage changes, at most ~10 times a second
  (`lv_refr_now`).
- **Lit while flash is written.** The panel and core1 stay up
  (`gba_setup_live`), and core0 erases and programs with only its own
  interrupts off. Checked in the disassembly:
  - `render_loop`, `render_scanline`, `crt_refresh_begin`, the scanline
    begin/end calls and the three feed IRQs (`isr_irq15`/`16`/`10`, on core1
    with `SCANVIDEO_FEED_IRQ_ON_CORE1 1`) are in SRAM;
  - none of them branch into flash, and their two indirect calls go through
    `_scanline_repeat_count_fn`, which is the SRAM default;
  - scanvideo copies its timing into RAM at setup.

  The only flash code core1 can enter is the doorbell ISR. `set_sd_busy` and
  `core1_wake` ring it, and neither runs during setup; `gba_setup_show` waits
  30 ms after `start_lcd` for the one ring it does. `crt_strobe` reads
  `phosphor_levels` from flash, but only during gameplay CRT effects
  (`show_gui` is on here).
- **The hand-over.** The machine needs the display's SRAM, so before it is
  placed the screen goes off (`shutdown_lcd(.., true)`) and the display
  buffers are freed, as before. After placement the screen comes back with
  LVGL's buffers in VRAM's 96 KB block and VRAM in its PSRAM copy, the
  in-game menu's borrowing (`gba_core_ui_begin`). Then the ROM copy, then
  `gba_setup_end` gives the block back. **The panel blinks off once** at the
  hand-over. Avoiding it would need the GRAM hold (`display_freeze`), which
  the user rules out.
- **SRAM:** `.bss` +24 B over run 41 (the hooks' pointers and flags, and the
  picker's pending reason). SRAM after the machine is ~12,304 B, above the
  12,288 B reserve; EWRAM still 3 pages. The screen's own state (with LVGL's
  draw-buffer record) is `psram_malloc`'d, so the machine is placed as
  without the screen.
- **Stack:** the deepest redraw is about 5.4 KB from `main` (the
  translator's emit pass into LVGL's bar drawing), 2.6 KB under the 8 KB
  core0 stack.
- **Failure → the picker's bar** (the user's choice): "Not a clean dump"
  (SHA-1 or a dirty tail), "SD read failed", else "Setup failed"
  (`gba_fail_short` → `g_rom_session_why`, shown on the picker's row when it
  comes back, cleared once the cursor moves). Only for a launch that did
  setup work; others stay log-only, as before.
- **Toggles (settings.h):**
  - `GBA_SETUP_SCREEN` 1 (0 = the old dark load);
  - `GBA_SETUP_TEST` 0. With 1, every launch erases the image's sectors 1–64
    (256 KB) first, so the screen comes up and the translation really writes
    those 64 sectors with the panel lit. An identical image otherwise
    rewrites nothing.
- **Host:** both image paths are still byte-identical; the progress hook is
  NULL there. `run_tests.sh`: ALL PASS (65).

**On hardware, check:**
1. `build/gba_run42/RP2350_GBC.uf2` (`GBA_SETUP_TEST 1`). Launch Emerald:
   ~3 s dark (the 64 erases, panel off), then the setup screen.
   - The bar climbs through the ROM read (~10 s) and the translation (~6 s +
     64 real sector writes), with **no glitches, flicker or white lines**
     while sectors are written.
   - One blink, then the screen again for the ROM step (cached, ~4 s), 100%,
     then the game.
   - Log: `image translated (new): 5621 KB, CRC 09f27a89, 64/1406 sectors
     rewritten`, and `6 from the flash cache`.
2. `build/gba_run42/normal/RP2350_GBC.uf2`: no screen; a cached launch as in
   run 41.

**Run 42 on hardware (2026-11-27): hung, panel dark.** The log stopped at
`[GBA] starting`, with none of the translator's allocation lines.
- **Cause:** `lvgl_flush_cb` (gpu.h) starts with `scanvideo_wait_for_vblank()`.
  `gba_setup_build` drew the first frame (`lv_refr_now`) before `start_lcd`,
  while the video engine was stopped and core1 reset. No vblank ever comes,
  so core0 waits forever.
- The 64 test erases had already run, so the slot's image is invalid. The
  next launch translates anyway.

### Run 43 (`build/gba_run43`): the first draw after the panel is up
`gba_setup_build` only creates the objects; `lvgl_fb` stays black.
`gba_setup_show` draws the first frame after `start_lcd` and the 30 ms wait,
with the engine running. Every other draw comes from the progress hook, which
is set only after that. **Rule: never refresh LVGL while the panel's engine is
stopped (after `shutdown_lcd`): its flush waits for a vblank.**

On hardware: the run 42 checks, with `build/gba_run43/RP2350_GBC.uf2`
(`GBA_SETUP_TEST 1`), then `build/gba_run43/normal/RP2350_GBC.uf2`.

**Run 43 on hardware (2026-11-27): works, and looks good (the user).** Test
build:
- `image translated (new): 5621 KB, CRC 09f27a89, 64/1406 sectors
  rewritten`: the PC's bytes again, with the screen lit while 64 sectors
  were erased and programmed.
- **Times:** read + SHA-1 10,260 ms; translate + flash 10,120 ms (run 40,
  nothing written: 5,983). So ~65 ms per rewritten sector, redraws
  included.
- **A first-ever install would rewrite all 1,406 image sectors (~90 s) plus
  ~1,470 sectors of ROM chunks**, so 3–4 minutes in all. Erasing changed runs
  in 64 KB blocks instead of 4 KB sectors would cut that a lot (not done).
- **ROM step:** `6 from the flash cache`, 4,292 ms.
- **SRAM after the machine:** 12,304 B free, as predicted (+24 B `.bss`).
  The holes before the machine are exactly run 41's (225 + 48 + 19 + 14 + 2
  KB), and EWRAM still gets 3 pages.
- **The recipe's lists spill to PSRAM now** (the display buffers are still
  allocated while it's parsed). "PSRAM 3475 KB used before" (run 40: 3,296).
  Harmless.

### Run 44 (`build/gba_run44`): 64 KB block erases
The user asked for it after run 43's ~65 ms per rewritten sector, which put
a full rewrite at 3–4 minutes.
- **The block writer (gba_load.h `gba_fw_*`).** The image's sectors and the
  ROM's flash chunks go through it in address order. Each 64 KB block's
  sectors are gathered in a PSRAM buffer (`psram_malloc`, 68 KB, asked for at
  the first write, after the ROM's placement), compared with flash, then
  written:
  - **the whole block given and 6 or more sectors changed:** one 64 KB erase
    (~150 ms), then all 16 sectors programmed, the unchanged ones with their
    own bytes;
  - **else:** each changed sector on its own (4 KB erase + program), as
    `gba_flash_block` always did.

  Break-even: 16 programs (~8 ms each) + one block erase vs ~53 ms per
  sector, so about 6 sectors.
- **Every programmed sector is read back and compared** (it wasn't before).
  For the ROM chunks this matters: their tag CRC is computed from flash and
  never compared with the card. A bad read-back fails the load before the tag
  is written.
- **Safety:** a whole-block erase only covers sectors the stream itself
  gives.
  - The slot's first block stays sector by sector, because its sector 0 (the
    header) is held back and written last.
  - The ROM chunks start 4 KB-aligned after the image, so their first and
    last blocks are partial (sector path).
  - Neither the tag (below the slot) nor flash's last sector is ever part of
    a whole block.
- **The ROM's tag CRCs are computed after the last block is out** (a chunk's
  last block can still be in the buffer when the chunk ends). Read errors on
  the way to flash now say "ROM read failed" instead of "no room".
- **The image line** says "(N blocks whole)", and the ROM line "N sectors
  rewritten, N blocks whole". `gba_load_image`'s "checked in" now reports
  the slot check's real time (gba_setup_needed ran it; run 43 printed 0 ms).
- **`GBA_SETUP_TEST 2`:** erases the image's header and the ROM's tag, and
  makes the block writer rewrite every sector, unchanged ones included: the
  time of a full rewrite over old data (a new image format), at every launch.
  `GBA_SETUP_TEST 1` (64 sectors) stays.
- **SRAM:** `.bss` unchanged from run 43 (47,612).

**Expected for the `GBA_SETUP_TEST 2` launch:**
- Image: 1,406/1,406 rewritten, 86 blocks whole (blocks 1–86; the first and
  the last go sector by sector). ~26 s of writes, was ~91 s.
- ROM: ~1,472 sectors, ~91 blocks whole, ~26 s of writes, was ~95 s, plus the
  full path's 12.8 s.
- All in ~80 s, was 3–4 min.

**On hardware, check:**
1. `build/gba_run44/RP2350_GBC.uf2` (`GBA_SETUP_TEST 2`), one launch: the
   times and counts above; the panel lit throughout except the one blink;
   then the game plays.
2. `build/gba_run44/normal/RP2350_GBC.uf2`: no screen; cached; the image
   line's "checked in" ~420 ms.

**Run 44 on hardware (2026-11-27): works.** The `GBA_SETUP_TEST 2` launch
(full rewrite):
- **Image:** `1406/1406 sectors rewritten (86 blocks whole)`, CRC
  `09f27a89`. Translate + flash 41,453 ms. Run 40's 5,983 ms was with no
  writes, so ~35.5 s of writes: ~25 ms per sector, was ~65. A whole block
  costs ~390 ms (16 sector programs + read-back are about half of it).
- **ROM:** `1472 sectors rewritten, 91 blocks whole`, full path 48,589 ms
  (12.8 s without writes), so ~36 s of writes: ~24 ms per sector.
- **All:** ~100 s (10.2 + 41.5 + 48.6), was ~3.6 min (estimated from run
  43's 65 ms per sector). Writes are ~2.6× faster. The rest is the flash
  chip's own erase and program time, plus the ROM read twice. A single read
  saves only ~8 s: the second read has to stay, to fill the chunks after
  the machine is placed. Only the translator's full read could go, if the
  chunk layout were known in advance and the header waited for the second
  read's SHA-1.
- **Read-back:** every sector matched. SRAM after the machine 12,304 B, holes
  as before; the game plays.
- **Normal build:** `image: 5621 KB in flash, this firmware's (CRC 09f27a89,
  checked in 404 ms)` (the real time now), ROM from the flash cache 4,248 ms,
  no screen, a save state loaded, plays.

---

## 19. Room for the taller view (2026-11-28)
The user asked for SRAM work to un-hold §15's taller overworld (240×216,
scaled to 320×288). Two parts: free SRAM no GBA session needs, and need less
of it for the frames.

### Where SRAM could come from (survey of the run 44 build)
| Where | Size | Decision |
|---|---|---|
| Scratch X + Y banks (`0x20080000`, 8 KB, empty since HDMI was shelved) | 8 KB | **No: HDMI is coming back** and `pico_hdmi` puts its ISR code there |
| Helix AAC trig tables (`.time_critical.data`, every app) | 12.7 KB | **Yes:** run 45 |
| dr_wav's `g_drwav_conv_buf` (`.bss`, every app) | 4 KB | **Yes:** run 45 |
| `gba_stage` (`gba_load.h`) as an EWRAM page | 4 KB | **Dropped:** it isn't idle in a session. It's the audio queue's 4th chunk (`gba_audio_start`, 2,952 B at 32-bit). The survey missed that |
| LVGL pool (`lv_conf.h`, peak 6.8 KB in the in-game menu) | 16 → 10 KB | **Kept at 16 KB** as a lever for later (user: 10 KB if it's needed) |

Not worth it: EWRAM pages to PSRAM (2–3× more native XIP misses, run 9), a
smaller deferred-PPU log or line ring (more core0 waits), VRAM in PSRAM.

### Needing less: one band pool instead of two frames (planned, not built)
Rows 160–215 of the taller picture are drawn from line 159's registers, so
by the time core1 reaches them every capture of the frame is in. The next
frame's bottom rows can therefore go into the shown frame's top rows once
the last pass of it has scanned them: rows 0–53 are free ~72 lines into
that pass (~2 ms). core1 then has ~10 ms to draw ~54 rows that take ~3 ms.
- Frames today: 2 × 160 rows = 153,600 B. Two full 216-row frames: +53.8 KB.
- Pool with all 162 rows of the next frame spare (14 bands of 27): +27.8 KB.
- Pool with 135 spare (13 bands): +14.9 KB; core1 draws 81 rows late, not 54.
- Tear-free if core1 takes a shown row only when it can still finish before
  the next pass reaches it; otherwise that refresh repeats the frame, as a
  late frame does today. The spare count can follow the SRAM free at session
  start.

### Run 45 (`build/gba_run45`): the AAC tables and the WAV buffer to the heap
- **AAC (`ext/aac`):** `cos4sin4tab`, `cos1sin1tab`, `twidTabOdd` and
  `twidTabEven` are in flash. `aac_shim.c` copies them into one SRAM block
  while any decoder is open (`AACTrigTabsUse`, a count of open decoders) and
  `dct4.c`/`fft.c` read them through `*P` pointers. Not SRAM (or none):
  they're read from flash, and `[AAC] no 12712 B SRAM block` is printed.
  The small tables (offsets, `bitrevtab`) stay in SRAM.
- **WAV (`inc/dr_wav.h`):** the 4 KB conversion buffer is taken at the first
  conversion that needs it (the 16-bit PCM fast paths never do) and freed
  when the last reader closes (`convUser` in `drwav`, a reader count).
  Out of memory: the conversion reads 0 frames.
- **Sizes:** `.data` −12,472 B, `.bss` −4,300 B; the heap starts 16,772 B
  lower (vs run 44, which also lacks the photos commit). The GBA runtime
  blob is byte-identical, so the cached image stays valid (no setup screen).
- **Expected in a GBA session:** the freed SRAM goes to EWRAM pages for now
  (the frames don't grow yet), so ~7/64 instead of 3/64, ~12 KB free after.

**On hardware, check:**
1. GBA launch: the "SRAM holes before the machine" and "SRAM after the
   machine" lines, and the EWRAM page count. Plays as before.
2. Music: an AAC `.m4a`, decode time as before, no `[AAC] no ... SRAM
   block` line; an ALAC `.m4a` unaffected.
3. Music: a 16-bit `.wav` (fast path, no buffer) and a 24-bit `.wav` (takes
   the buffer); an alarm sound if one is a WAV.

**Run 45 on hardware (2026-11-28): works as predicted.**
- **GBA:** SRAM holes before the machine 225 + 48 + **36** + 14 + 2 + 2 KB
  (run 43: 225 + 48 + 19 + 14 + 2): the freed 16.4 KB joined the 19 KB hole.
  After the machine 12,676 B free, **EWRAM 7/64** (was 3/64: 1 region page +
  6 heap pages now), next page 3,708 B short. Frame bands 12/12 SRAM, tear-free.
  Image cached (406 ms), ROM from the flash cache (4,249 ms). Windows: 59.7,
  49.1 (52 undrawn with core0 at avg 7.8 / max 10.7 ms = core1-bound, like
  run 39's intro windows), 59.5, 57.0 fps.
- **AAC `.m4a`** (44.1 kHz stereo): no `[AAC] no ... SRAM block` line, so
  the tables got SRAM; max decode 7.4–19.1 ms of a 70 ms budget.
- **WAV:** the file played was 16-bit stereo (27,553,870 B / 6,888,448
  frames = 4 B a frame), the fast path that never takes the buffer. **The
  buffer path (24-bit / float / ADPCM WAV) is still untested.**
- MP3 unaffected (pData, pcmA, pcmB all SRAM).

**For run 46 (the band pool):** the 6 heap EWRAM pages (24,576 B) plus 388 B
above the reserve = ~24.9 KB the frames can take first. The 13-band pool
(+14,880 B) fits and leaves 2 heap pages, i.e. EWRAM back at 3/64 as in runs
21–44. The 14-band pool (+27,840 B) doesn't fit without the LVGL lever, and
would leave EWRAM at 1/64.

### Run 46 (`build/gba_run46`): the band pool, 216-row frames
The user picked 13 bands (2026-11-28: "ok lets do it"). The picture still
shows rows 0–159; rows 160–215 are drawn but not shown, so this run tests the
pool's flips and core1's cost of the taller frame, not the view.
- **The pool (`gba_video.h`, "the frames"):** frames of 216 rows (8 bands of
  27) share 13 bands (14 only if 2 EWRAM heap pages still fit after it). The
  frame being drawn takes the 5 bands the shown one doesn't hold (rows
  0–134), then the shown one's top 3 bands (its rows 0–80) for its rows
  135–215. Those it writes only (a) once every line of the frame is
  captured, and (b) in the shown frame's last pass once the scanout is 8
  lines past the band (36 lines a band), or between pictures after that
  pass, or once it is itself on screen. The first such write commits: the
  next picture edge flips to it, finished or not. Core1 then draws the rest
  ahead of the scanout; a line that reads an undrawn row counts as a tear.
- **Rows 160–215:** drawn from line 159's capture (affine reference points
  stepped by PB/PD a row) before line 159 is marked drawn, so core0 can't
  apply the next frame's video writes under them. `cores/gba` is untouched
  (host gate unaffected); the front end calls `gba_ppu_draw_line` itself.
- **The cost to expect:** core0's next frame waits for those late rows, and
  they can't start before the shown frame's last pass reaches ~oy 44. So
  core0's next frame starts ≥ ~14 ms after a flip instead of ~7–10. Heavy
  frames have less room before a repeat (lines 0–159 within ~15 ms of core0
  work instead of ~26). The overworld (7–11 ms) should be fine.
- **Memory:** row tables (2 × 216 pointers) moved from the state slice to
  the heap: state slice 57,048 B (1,176 free, was 8). Code slice 44,424 B
  (400 under GB's budget; -O3 fully unrolled the band loops, now kept
  rolled). Every new core1 function calls only SRAM code (checked in the
  disassembly). Runtime blob byte-identical: no setup screen.
- **For the taller view later:** sprites with y ≥ 160 are treated as
  wrapped (`render_objs`: `sy - 256`, and the candidate filter drops them),
  and the window tests wrap at 160 (`in_range(..., 160)`). Both need a tall
  mode before rows 160–215 can show NPCs and windows correctly.
- **Report (5 s line):** `| draw D wait W us | shown unfinished U, tears T`:
  core1's drawing per shown frame (rows + RGB565, minus the scanlines it fed
  meanwhile), core0's wait for core1 per frame, frames flipped before their
  last rows were drawn, picture lines that showed an undrawn row.
- **A/B:** `build/gba_run46/below0` = the same with rows 160–215 not drawn
  (`GBA_DRAW_BELOW 0`): the difference in `draw` is their core1 cost.

**On hardware, check:**
1. Launch log: `frame pool 13 bands (135 spare rows, 81 drawn after line 159
   is in)`, EWRAM 3/64, `frames 240x216 in 13 bands`.
2. Overworld, intro, a battle: fps vs run 45 (59.5–59.7 overworld), `tears
   0`, no glitches in the picture's bottom ~25 rows (rows 135–159 are the
   late ones).
3. `draw` and `wait` with run 46 vs `below0`.
4. In-game menu open/close, an in-game save, Restart Game: picture comes
   back clean (core0 draws while core1 is away, then core1 flips at its
   first picture edge).

**Run 46 on hardware (2026-11-28): rebooted after a wild Pokémon's Roar
ended the battle.** Before that it played: tears 0 in every window,
overworld 59.3–59.5 fps with `draw` 10.4–11.3 ms and `wait` 3–33 us, intro and
battle windows 45.9–48.6 fps with `draw` 12.7–15.6 ms, and "shown unfinished"
46–216 frames a window. The launch log was as predicted: 13 bands, 135 spare
rows, EWRAM 3/64, 12,456 B free.

**Cause (from the code; the boot log's reason not seen yet): a deadlock.**
core1 holds rows 135–159 until line 159 is captured. A write to video
memory mid-frame makes core0 wait (`gba_video_write`'s `ppu_drain`) until
every line captured so far is drawn. A write while core0 is between lines
135 and 158 means each core waits for the other; the watchdog then resets.
Emerald "hardly ever" writes mid-frame, but map loads (leaving a battle)
decompress into VRAM from the main loop, which runs into the visible lines.

### Run 47 (`build/gba_run47`, `/below0`): the deadlock fix
- `gba_video_c0_wait` (core0's wait hook, only `ppu_drain` calls it) stores
  the `cap_seq` it waits on in `gba_vid.c0_wait_cap`. core1 treats
  `c0_wait_cap == cap` like "line 159 is in" and draws on (the beam rule
  still applies, and that wait is bounded). The rest of such a frame may come
  late; that shows as tears.
- Sizes: code slice 44,448 B (376 under GB), state slice 57,056 B.
- `build/gba_run46/RP2350_GBC.uf2` was overwritten with this build by
  mistake; `gba_run46/below0` is still run 46's.

**On hardware, check:** run 46's list, plus leaving battles (Roar, running,
winning) and doors/warps, which load maps. `/settings/boot_log.txt` would say
whether run 46's reset was the watchdog (this deadlock) or a FAULT.

**Run 46's reset was the watchdog:** the boot log has `2026-11-28 13:18:04
HANG stage=DISPATCH (21)`, not a FAULT. That fits the deadlock.

### 13 or 14 bands (2026-11-28)
The user asked whether to rethink the 13 bands after the deadlock, and
offered the LVGL pool down to 9 KB for 14 bands plus EWRAM's pages.
- **14 bands are the sounder design.** With 162 spare rows every real line
  (0–159) lands in a spare band and is drawn the moment it is captured, as
  before run 46. Only the 54 rows below wait for the scanout, and they are
  drawn after line 159 is in by definition, so core1 never waits on core0:
  the deadlock class can't happen, and heavy frames lose less (54 late rows,
  not 81, and no real line held back). 13 bands work with run 47's fix, but
  depend on it.
- **The 14th band costs 12,960 B.** Run 46 left 168 B above the 12 KB reserve
  and 2 EWRAM heap pages (8 KB). LVGL 16 → 9 KB gives 7,168 B: 14 bands fit,
  but EWRAM falls to 1/64. Keeping 3/64 needs ~5.6 KB more: the VRAM log
  halved (4 KB) plus the reserve 12 → 10 KB (2 KB), 520 B to spare.
- **None of the three cuts has a current number.** The 6.8 KB LVGL peak is
  from 2026-06-10 (before Photos, the Settings app, the Music library); 16 KB
  also covered two screens fading together, and running out halts
  (`LV_ASSERT_HANDLER while(1)`, then the watchdog). VRAM-log overflows were
  27–188 a window before run 35 and aren't printed since; with the pool,
  core1 finishes a frame later, so more VBlank writes are logged. What the
  12 KB reserve really covers was never measured.
- **Decided ("lets do it"): measure first (run 48), then 14 bands (run 49).**

### Run 48 (`build/gba_run48`): measurements on run 47
- **LVGL pool:** `LV_MEM_PEAK_DEBUG 1` (gpu.h), now printing each new LOW of
  free memory: `[lvmem] low: F of 16384 B free = needs N | biggest free B,
  max_used M, K blocks, frag P%`. N includes TLSF's control block and every
  header, unlike `max_used`: a smaller pool must hold N plus a margin.
- **VRAM log:** `| log L/1024 over O`: the fullest the log got this window
  (taken as each frame starts, i.e. what the last VBlank logged) and its
  overflows.
- **The reserve:** `sfe_pico_alloc.c` now counts SRAM in use as blocks come
  and go (`sfe_mem_sram_in_use`, `sfe_mem_sram_peak`, `_peak_reset`; no
  walk). The session resets the peak once set up; `| sram +S` and a
  `[GBA] session: SRAM peak +S B` line at the end show how far the session
  dipped into the 12 KB it leaves free.
- Otherwise run 47 (13 bands, the deadlock fix, rows 160–215 drawn).

**On hardware:** keep the serial log open from boot. Walk every screen
(home with wallpaper + idle fade, Music lists and Now Playing, Photos, every
Settings page, alarm, steps, cart apps, ROM picker), with the screen fades
between them. Then play Emerald: walk, doors, a battle and leave it, open
the in-game menu, save in game, take a screenshot, a save state, then quit
to the picker. The last `[lvmem] low` line is the LVGL number; `log`, `over`
and `sram +` come from the GBA windows and the session line.

**Run 48 on hardware (2026-11-28): the numbers.**
- **LVGL pool: stays 16 KB.** `needs` (16,384 minus the lowest free) per
  screen: home ~6.4–6.5 KB, two other screens ~9.0–9.2 KB, G-meter 10.4 KB
  (frag 14%), **Music Now Playing 12.9 KB (303 blocks)**. 9 KB would halt. The
  user dropped the idea ("some went as high as 12KB").
- **VRAM log: stays 1,024.** Fullest per window: 200–714, and **1024/1024
  once** (a battle window). Overflows: 2 in the boot window, 2 in one other.
  Halving it would overflow often, and each overflow waits for core1.
- **The 12 KB reserve is 3× what's used:** session peak **+4,040 B** over the
  set-up use (an in-game save, a screenshot and a save state); play alone
  +1,584 B.
- **Run 47's fix held:** no hang through battles. The escape hatch fired once:
  **39 tears in the boot window** (CONTINUE: core0 waited on core1
  mid-frame). Every other window had 0.
- `draw` (216 rows): overworld 8.9–9.4 ms, battle windows 13.8–15.2 ms at
  48–56 fps (core1-bound). The taller view needs rows 160–215 only in the
  overworld, so battles can skip them.
- Separately, one window had 15 underruns at 55.8 fps: 43 slow frames
  averaging 27 ms, worst 52.7 ms with **36 ms in the interpreter**. That's a
  scene running uncached/untranslated code, not the pool. Not looked into yet.

**What that leaves for the 14th band (12,960 B):** the reserve cut to 6 KB
gives 6,144 B. The rest comes out of EWRAM's 2 heap pages, so EWRAM goes to
1/64 (7,672 B free after 14 bands, under 6 KB + a page). **Packing:** with
27-row bands the 14th finds no 13 KB hole (the leftovers are ~11, 10 and 9
KB), so bands must be smaller: 9 rows (4,320 B, 42 of them) for the same
total.

### The scratch banks (2026-11-28)
The user asked why 8 KB of scratch was kept for HDMI and whether it still
had to be.
- pico-sdk puts the cores' stacks there by default; this firmware moved them
  into main SRAM (8 KB each, `linker_custom.ld`), so SRAM8/SRAM9 were left
  empty. `pico_hdmi` marks its HSTX DMA/IRQ handlers `__scratch_x` (off the
  striped banks the HSTX DMA streams from).
- **What HDMI actually puts there:** the stashed HDMI sources
  (`stash@{13}`, compiled with this build's flags) have **2,004 B of
  `.scratch_x`** (868 + 1,012 + 124) and nothing in scratch Y. Today both
  sections are 0 B and nothing touches the banks at runtime.
- **Decided: the GBA session uses them** as two EWRAM pages (one per bank),
  past whatever the linker put there. With HDMI's ~2 KB back in scratch X,
  that bank has no whole page left and gives none, automatically. HDMI's
  code could also move to main SRAM (`__not_in_flash_func`, as the DPI
  scanout's is) if the page is wanted.

### Run 49 (`build/gba_run49`): 14 bands' worth, scratch EWRAM, 6 KB reserve
- **Pool:** bands of 9 rows (4,320 B); 42 of them = 24 for the shown frame +
  18 spare (162 rows). Every real line goes into a spare band; only rows
  162–215 (drawn from line 159 once it's in) wait for the scanout. The
  14th-band EWRAM rule is gone. Masks are 64-bit (checked: no libgcc call in
  the hot code).
- **EWRAM:** spans 4 and 5 are the scratch banks: 1 region page + 2 scratch
  pages = 3/64 with no heap page. Scratch scraps never go to the heap.
- **`GBA_SRAM_RESERVE` 12 → 6 KB** (run 48: +4,040 B at most).
- `LV_MEM_PEAK_DEBUG` back to 0. Run 48's `log`/`over`/`sram +` stay in the
  report.
- Sizes: code slice 44,624 B (200 under GB), state slice 57,216 B. Runtime
  blob unchanged (no setup screen).
- **Expected:** `frame pool 42 bands (162 spare rows, 54 drawn after line
  159 is in)`, `EWRAM pages in unused game-region space 1 + scratch banks
  2`, EWRAM 3/64, ~7.4 KB free after the machine. Packing (from run 48's
  holes): 23 bands next to VRAM and the deferred PPU, 11 in the 48 KB hole,
  8 in the 36 KB one.

**On hardware, check:** the launch lines above; tears 0 everywhere
(including the boot window, where run 48 had 39); `wait` and fps vs run 48
in the same scenes; leaving battles, doors, the in-game menu, a save, a
screenshot, a save state; `sram +` under 6 KB.

**Run 49 on hardware (2026-11-28): works.**
- Launch as predicted: `frame pool 42 bands (162 spare rows, 54 drawn after
  line 159 is in)`, EWRAM pages 1 region + 2 scratch = 3/64, **7,572 B free**
  after the machine (reserve 6,144; predicted ~7.4 KB), holes as run 48.
- **Tears 0 in every window**, the boot window included (run 48: 39). No hang.
  In-game save, save state write + load, screenshot: fine.
- `sram +4,040 B` peak, as run 48: under the 6 KB reserve.
- VRAM log: 0 in the first windows (run 48: 330–386 there): frames finish
  sooner now that no real line waits. Later 512–714, 1 overflow at boot.
- fps: overworld 59.1–59.5 (`wait` 0–1.3 ms); the intro window 48.8 with
  `draw` 14.6 ms (core1-bound, as in runs 39–48); one 53.6 fps window (15
  slow frames, `wait` 4.2 ms in them).
- Back in the picker: SRAM free 84 KB, largest hole 45 KB, the same as run
  45's. The session leaks nothing.
- The GBC game played afterwards: its save state's 83 KB buffer spilling to
  PSRAM is the GB path as always (plain malloc, never fits a GB session's SRAM).

**Memory side of the taller view: done.** Left for the view itself: the
picture at 288 lines in the overworld (letterboxed elsewhere, and rows
160–215 skipped there, which also gives battles their core1 time back), the
PPU's tall mode for sprites and windows (y ≥ 160 wraps today), and the
recipe patches (NPC cull 232, player centring, message box).

## 20. The taller picture itself (run 50, 2026-11-28)
The user: "lets do it, could u also do the title screen and the screen with
continue and new game?"

### Which screens (host renders: `gba_host --tall`)
`gMain.callback2` (`0x030022C4`) says which screen is up. Rendered on the PC
with each screen's extra rows:
- **Overworld (`CB2_Overworld` `0x08085E5C`):** the 56 rows below show real
  map (the game's 256 px ring is kept current below the view). All 56 below:
  the ring holds only 8 px above the view, so rows above would show the map's
  far side. The player sits ~1/3 down (centring needs the ring's origin moved:
  a patch). The field message box floats with 56 rows of map under it.
- **Battle transitions (`CB2_OverworldBasic` `0x08085E50`, set only by
  `battle_transition.c`):** must stay tall, or the picture would drop to 160
  while the field is still up (the wild-battle flash starts under it). Palette
  flashes and fades cover all rows; the slice / swirl effects (per-line, over
  lines 0-159) don't reach rows 160-215, which copy line 159 for ~1 s.
- **Main menu (`CB2_MainMenu` `0x0802F6B0`):** backdrop colour around the
  boxes. 27 rows above + 29 below centres them; the rows above are drawn from
  line 0's registers.
- **Title screen (MainCB2 `0x080AAB2C`): stays 160, letterboxed.** Its art
  ends at line 160: below it there's black with stray cloud tiles, and with
  rows above, grey cloud bands. Nothing to extend into.
- Everything else (battles, bag, party, intro) stays 160, letterboxed. The
  picture changes height across fades to black (title ↔ menu ↔ field ↔
  battle).

### The core (`cores/gba`, host gate ALL PASS)
- `gba_ppu_line_t.y` is now `int16_t` plus `tall_top` / `tall_bot` (the
  frame's extent; same 108 B). `gba_ppu_tall` (set by the caller between
  frames) is copied into every capture, so core1 draws a frame as it was set.
- `gba_ppu_draw_extra(g, c, r)`: row r outside 0-159 from capture c, affine
  reference points stepped `r - c->y` lines. Immediate mode and
  `gba_ppu_defer_step` draw a tall frame's extras themselves (host).
- Sprites: candidate rule `sy < bot || sy - 256 + bh > top` (plain frames: as
  before), so sprites stand in rows 160+. Windows: `in_range_v` stretches a
  window reaching the bottom (b ≥ 160) to `tall_bot` and one from the top
  (a == 0) up to `tall_top`. `gba_frame_row` takes a signed row.
- `gba_emerald.h`: the callback addresses and `gba_em_tall(g)` (shared by the
  device and `gba_host --tall`).
- `tools/gba_host`: `--tall` (per-frame extent, 216-row shots),
  `GBA_HOST_SHOT_EVERY=N:prefix`, `GBA_HOST_CB2=1` (logs callback2 changes).

### The device (`gba_video.h`, `gba_core.h`)
- core0 sets `gba_ppu_tall = gba_em_tall(g)` before each frame
  (`GBA_TALL_VIEW` 0 = plain everywhere).
- Each frame slot keeps its extent: rows above, picture height and offset
  (216 rows: 288 lines from the window's top; 160: 213 lines, 37 down).
- **Pool layout per frame:** the bands holding real lines take the 18 spare
  bands; the rest ("late": rows above, then below) take the front's bands top
  first (the order the scanout frees them). `late_j[k]` records which front
  band each reuses; `gba_pool_may_write` checks that band's end (12 (j+1) +
  8 picture lines, in the front's own picture) in its last pass. Plain frames
  never touch theirs.
- **Late rows:** after line 159, the rows above (from line 0's capture,
  still in the ring: core0 can't capture the next frame's line 0 first) then
  the rows below. `rows_done` counts in drawing order (`gba_row_order`) for
  the tear check.
- **Scanout:** the picture window is the game window's 288 lines; the front's
  own geometry decides where its picture is (a plain one letterboxed). At a
  begin-edge flip between geometries the new front takes over from that line
  (plain→tall at a screen change: its top 37 lines stay black for one
  refresh, under a fade).
- `gba_pool_frame_begin` moved to flash (once a frame): the slice was 352 B
  over GB's budget. Code slice 44,480 B (344 under), state slice 57,248 B.
  `gba_ppu_draw_extra` copies the capture word by word with a barrier (-O3
  had turned the loop back into a flash `memcpy` call); every new core1
  call is SRAM. Runtime blob unchanged: no setup screen.

### Run 50 (`build/gba_run50`)
**On hardware, check:** the overworld fills the screen (and the start menu,
message box, NPCs); the main menu fills it with its boxes centred; the title
stays letterboxed; screen changes (title → menu → field → battle and back);
tears 0; fps in the overworld vs run 49 (the scanout now draws 288 lines for
tall frames, not 213: ~35% more scanout work); screenshots stay 240×160.

**Not done yet (next):** the player's centring and NPC culling at y ≥ 176
(patches to the game), the message box's place, the transitions' bottom rows,
and weather sprites (rain/snow cover 160 rows).

### Run 50 on hardware (2026-11-28) and the user's notes
- The view works ("yea i see it nice"). **A glitch:** "some parts of the top
  get duped at the bottom of the screen if i move to a certain spot".
- **39.3 fps windows** (100 frames undrawn of 298, `draw` ~18 ms): core1-bound
  on a still screen, most likely the main menu (14.5 ms at 160 rows in run 49,
  ×1.35 for 216). Not looked into yet.
- The user wants the letterbox bars of 160-row screens filled with a
  Gaussian-blurred ambient spill (eye strain from the hard black edge), the
  bars sliding off (up and down) when the overworld comes back ("or a fade
  in?"), and is fine with the title's black/cloud rows ("idk we'll see").
- Asked to check how emerald-3ds does it: a source port with its own
  compositor. Its field view is computed at runtime (`CtrFieldView`), the
  object spawn/cull window is widened to it, "the tilemap's ring follows the
  picture rather than the camera", and the title, menus and battles are
  "composed centred with margins from their own art" (still pictures
  edge-extend and fade to black). All of it C source changes; ideas only
  (CC BY-NC-SA).

### The duplicated top: sprites, not the map
- **The map ring is fine:** 16 metatile rows; whichever way the camera last
  moved, 72-88 px below the 160-line view stay current (the ring's 16th row is
  the previous top after a move down, the next bottom after a move up), so
  the 56 extra rows always show the right map, mid-step too.
- **Sprites:** OAM y is 8 bits. The game hides an object once its bottom is
  above y -16, so a 32-tall NPC leaving the top sits at OAM y 208-239 for a
  while; run 50's rule drew OAM y below 216 under line 160, so the top of a
  sprite that had just left the screen showed again at the bottom.
- **The fix, two parts:**
  1. **Game patches** (`gba_emerald.h` `gba_em_patches`, one Thumb halfword
     each, in place): `UpdateObjectEventOffscreen` (objects) and
     `UpdateObjectEventSpriteInvisibility` (field effects: grass, ripples,
     footprints...) hide a sprite at y ≥ 216 (was 176: NPCs now show in the
     whole bottom strip) and once its bottom is above y -8 (was -16): a
     32-tall sprite above the screen reads OAM y 216+, never 160-215.
     `cmp r0,#215` at `0x080965F0` / `0x08097AA6`, `movs r1,#8`
     at `0x080965F8` / `0x08097AAE`. The spawn window already reaches
     `pos.y + 16` (enough).
  2. **One place per sprite in a tall frame** (`gba_ppu.c`): OAM y below
     `tall_bot - 8` (`GBA_PPU_TALL_SLACK`) is below line 160, the rest above
     line 0; no second wrapped test. The slack covers the game hiding a
     sprite a frame late (host: one frame at OAM y 214 left after the
     patches). Plain frames keep the hardware's two tests.
- Host (`--tall` applies the patches; `GBA_HOST_NO_PATCH=1` without;
  `GBA_HOST_OAM_LOW=1` logs OAM y 160-255): walking down past an NPC,
  unpatched: sprites at OAM y 204-214 for 8 frames; patched: one frame at
  214. Interpreter vs the translated image with the patches: 158 state
  hashes identical (battle script). Gate (patches off): ALL PASS.

### The patch mechanism
- Applied, each halfword checked against the clean ROM first (all or
  nothing), to: the translator's copy of the code before translating
  (`gba_translate`, after the SHA-1), and the ROM in RAM after it loads (the
  first MB is always a PSRAM chunk; a patch in a flash chunk is reported and
  left out). `gba_image_inputs` folds the table's CRC into the image key, so a
  change retranslates once; the ROM cache tag follows the image, so that
  launch also takes the ROM's full path once.
- `GBA_TALL_VIEW` moved to `settings.h` (`gba_load.h` needs it). 0 = no
  taller picture and an unpatched game.
- Our bytes at the game's addresses, like the recipe; the patch table holds
  only Thumb immediates.

### The ambient bars and the reveal (the user's)
- A letterboxed (160-row) picture's bars show its top / bottom 9 rows'
  colours: 40 columns, blurred 1-2-1, drifting to their mean and dimming
  (quadratic, ~53% next to the picture → ~6% at the bar's far end) with
  distance, spread across 320 pixels linearly (`gba_video_bar`, SRAM,
  ~200 B). The colours are taken once a frame after line 159
  (`gba_video_ambient`, flash).
- **Reveal:** a tall picture after a letterboxed one starts with the bars
  over its edges; they shrink by (left/30)² over 30 refreshes (~250 ms), a
  slide off up and down. (A cross-fade would need two pictures at once.)
- Cost: a bar line is ~8 µs (estimate) against ~0.5 µs for black: ~1 ms
  more scanout a GBA frame on letterboxed screens. Not measured.
- Slice: `gba_ppu_render_line` (bench only), `gba_video_late` and
  `gba_video_frame_done` (once a frame) moved to flash for room. Code slice
  44,728 B (96 under GB's), state slice 57,576 B.

### Run 51 (`build/gba_run51`)
**On hardware, check:** the first launch shows "Setting up Emerald" once
(new image key: patches; then the ROM's full path); no sprites duplicated at
the bottom (walk so NPCs leave the top); NPCs walking in the bottom strip
stay visible; the bars on the title / battles / bag; the reveal when coming
back to the field (from a battle, the bag, the menu) and title → main menu;
fps in battles (the bars' scanout cost) vs run 50.

**Next:** the player's centring (a bigger job: the map ring's two top rows
need new code, not an immediate; options in this section's notes), the
message box, the main menu's draw cost (39 fps), transition effects in the
bottom rows, weather sprites.

## Parked 2026-11-28 (after run 51): read this first
The user parked it ("its glitching really bad ... get a new window with fresh
context to fix all of this as its been getting messy"). **Run 50 is
committed (`2a7180a`, "pokemerald taller overworld view phase 1"). Run 51 is
NOT: it's the working tree** (`cores/gba/gba.h`, `gba_emerald.h`,
`gba_ppu.c`, `gba_core.h`, `gba_load.h`, `gba_video.h`, `settings.h`,
`tools/gba_host/gba_host.c`, `gba_rec_uc.c`, this doc). `GBA_TALL_VIEW 0` in
`settings.h` turns the whole taller picture and the game patches off.

### Run 51 on hardware (2026-11-28)
- Setup ran once as expected: image retranslated, 3/1406 sectors rewritten;
  ROM full path, tag written.
- The overworld: 58.9-59.5 fps, `tears 0`.
- **Bad windows: 35.3-39.3 fps, `draw` 16.5-18.4 ms (core1-bound), and the
  tears are there: 21, 726, 12, 83, 155 a window.** The user: "dma red screen
  glitches every now and then" and "bottom of screen is still glitching a
  bit with sprites from other places". Which screen those windows were isn't
  known (the main menu was 39 fps in run 50; ask, or log the screen per
  window).

### Leads, most likely first
1. **The bottom glitch is probably the tears, not OAM.** A tear = a frame
   flipped before its late rows were drawn (`on_front`). Those rows sit in
   bands that held the previous front's TOP rows, so until core1 gets there
   the bottom of the picture shows the old frame's top: "sprites from other
   places". It happens when core1 can't finish (draw ~18 ms). Fixes to weigh:
   (a) in `gba_scanout_line`, when the row isn't drawn yet (the tear test
   already knows), draw a bar / black line instead of the stale band;
   (b) commit only if the late rows can still be done before the next pass
   reaches them, else let the front repeat (it is intact until the commit);
   (c) cut core1's load in those scenes.
2. **The red flashes:** suspect the scanout missing its deadlines (scanvideo's
   missed-line handling), now that letterboxed screens draw ambient bar lines
   (~8 µs each, an estimate, never measured) while core1 is at ~18 ms a frame.
   Check: does it happen with the bars off (`gba_video_bar` → black)? Measure
   a bar line on the device. Could also be stale/garbage rows from (1).
3. **Sprites the game parks below the screen with x on screen** (invisible on
   a 160-line GBA, now drawn under line 160): log with
   `gba_host --tall` + `GBA_HOST_OAM_LOW=1` in the scene; patch where they're
   parked if any.
4. **What draws 16-18 ms a frame:** the main menu was 14.5 ms at 160 rows
   (run 49) before any of this. Profile the PPU there (windows + colour
   effects per pixel?) with `tools/gba_host/ppu_m33`.

### Still to do after the glitches
Player centring (needs new code: the ring's rows above the view; immediates
can't do the South / East / West slices and the whole-map draw), the message
box, transition effects in the bottom rows, weather sprites, a fade option
for the reveal.

## 21. Run 52 (2026-11-28): the player centred, and the glitches' causes
The user, after run 51 was committed (`a03142e`, "phase 2 some fixes and
blur"): "continue the fixes for the taller overworld stuff and do more of the
patches".

### The bottom glitch was the map ring, not (only) sprites
- **§20's ring analysis missed the camera's pan.** The game scrolls the
  field BGs to `yPixelOffset + 8 + sVerticalCameraPan`, and the pan is 32
  (`InstallCameraPanAheadCallback` / `SetCameraPanning`: `vertical + 32`), so
  BG VOFS reads 40 at rest (host peek: `sVerticalCameraPan` `0x03000e2a` =
  `0x0020`, BG1VOFS = `0x28`). The 160-line view starts 40 px into the
  ring's 256, not 8. Ring rows 0-14 are always current. Row 15 is the next
  row below after a step up, but after a step down it is the row ABOVE row
  0 (the old top). So the 96 spare px split 40 above / 56 below or 56 / 40,
  by the last step's direction.
- **Run 50-51's 56 rows all below therefore showed a stale map row in the
  bottom 16 rows after every step down.** That was the run 50 report ("some
  parts of the top get duped at the bottom of the screen if i move to a
  certain spot"): the row 15 metatiles up, drawn at the bottom. Host check:
  consecutive per-frame shots (`GBA_HOST_SHOT_EVERY=1`), each matched to the
  last at the camera's shift: run 51's layout flags 12-16 bottom rows on every
  move down (15 pairs in a 700-frame walk), and the centred one flags none
  (walking and biking, all four directions; only the message box sliding in
  and fades differ).
- **The fix is the centring itself:** 28 rows above, 160, 28 below
  (`gba_em_tall`, `GBA_EM_TALL_ABOVE_FIELD`). Both sides need ≤ 28 of the
  ≥ 40 always current. **No camera code changes.** The ring-shift work §20
  planned isn't needed.

### The culling patches, for the centred extent (`gba_em_patches`)
- The PPU reads OAM y below 180 (`188 - GBA_PPU_TALL_SLACK`) as below line
  160, the rest as above.
- `UpdateObjectEventOffscreen`: `cmp r0, #179` (top at y ≥ 180: off)
  and `movs r1, #36` (bottom above -36: off). A 32-tall sprite still
  shown above then has its top ≥ -68 = OAM y 188.
- `UpdateObjectEventSpriteInvisibility` tests top + height/4, not the bottom:
  `cmp #179`, `movs #60` (the same line for a 32-tall sprite).
- The spawn window (`TrySpawnObjectEvents`: map rows `pos.y .. pos.y + 16`)
  already covers the centred view (its top is at `pos.y + 0.75` at rest,
  `pos.y - 0.25` at worst while stepping): no patch.
- Known limit: a 64-tall object 77-100 px above the view reads OAM y 156-179
  and is drawn below. Only scripted sprites are that tall (Kyogre / Groudon /
  Rayquaza scenes, the ship).
- The patch table changed, so its CRC changes the image key: the first launch
  shows "Setting up Emerald" once (retranslation, then the ROM's full path).

### The band pool: late rows only at the bottom (`gba_video.h`)
- Run 51 put the rows above (main menu: 27) in the front's bands, drawn after
  line 159 but read FIRST by the scanout, so they tore whenever core1 came late.
  Run 51's tears (21-726 a window, at 35-39 fps) were most likely the main
  menu (the only screen with rows above).
- Now a frame's rows 0-161 take the spare bands (rows above, drawn right after
  line 0 from its capture, then the real lines), and rows 162-215 (real lines
  134-159 and the 28 below) take the front's top bands. They are drawn in
  order once line 159 is in, and read last (row 162 at picture line 216, ~5 ms
  after the picture starts). Real lines 134-159 wait for line 159 again (as in
  runs 46-48), with run 47's escape (`c0_wait_cap`) for core0's mid-frame
  drains.
- **Commit with time left (`gba_pool_in_time`, flash):** the first shared
  write (= the commit) now also needs time for the rest before the scanout
  reaches it. The check: lines to where the new front's row `rows_done` is
  first read (including a plain→tall flip at a picture's end, where the new
  front's bottom shows at once), compared with core1's measured time per row
  (`row_us`: rows above / below timed in `gba_video_rows`, smoothed per frame,
  60 µs to start) × 1.25 + 16 lines. Not in time → the front repeats.
  The escape skips the check (it must go on).
- **A line that would read a row not drawn yet** (a tear) shows the last whole
  group's bottom row again instead of the band's old content (the previous
  picture's top). Still counted as `tears`.
- `gba_video_late` → `gba_video_rows` (flash; above and below), the shared
  band's check → `gba_pool_shared_ok` (flash; only rows in the front's bands
  get there), `gba_row_order` gone (rows from 162 on are drawn in order).
- core0 keeps a frame plain if its rows above don't fit in the spare bands
  (a short pool; `gba_core.h`).

### The red flashes: scanvideo's missing-line colour
- scanvideo fills a scanline nobody generated in time with
  `PICO_SCANVIDEO_MISSING_SCANLINE_COLOR` (default `RGB8(0,0,255)`, i.e. bits
  11-15 with this build's pixel shifts). This panel shows those bits as **red**.
  So the red flashes are lines the scanout missed. The 8 scanline buffers last
  ~190 µs.
- Run 51 added `gba_video_ambient`, which averaged 18 rows × 240 pixels in one
  go, in flash, on core1, once a frame. That is ~150 µs at best, more with
  core0 thrashing the XIP cache, so it overran the buffers. Now it samples 3
  rows per edge (0, 4, 8 / 151, 155, 159) and feeds the scanout after each
  row. Not measured on the device: check that the red flashes are gone.

### The main menu: 160 rows, solid bars
- Its rows past the 160 were all backdrop (host: rows 0-27 and 187-215 one
  colour), as are its GBA lines 0 and 159. `gba_video_ambient` now flags an
  edge whose line is one colour, and the scanout fills that bar with the colour,
  undimmed. So the menu looks as it did tall, with a quarter less for core1
  to draw (run 50-51: 39 fps, `draw` ~18 ms).
- Any letterboxed screen with a one-colour edge line gets the same: fades to
  black or white, plain backdrops.

### Sizes
Code slice 44,720 B (104 under GB's; run 51 44,728), state slice 57,592 B.
No new allocations: the session's heap is run 49-51's.

### Run 52 (`build/gba_run52`)
**On hardware, check:**
- First launch: "Setting up Emerald" once (new patch table).
- Overworld: the player in the middle; walk/bike/run down, then stop. The
  bottom must show the right map (no repeated top rows). NPCs leaving at the
  top go out smoothly, and ones entering at the bottom show in the last ~28
  rows (the bottom 8 pop in).
- Main menu: looks as before (backdrop around the boxes). Its fps (was 39).
- Red flashes: gone?
- `tears` in every window (expected 0 or close; any are now a repeated row,
  not other content).
- Battle → field: the reveal and the transition.
- fps in the overworld as run 51 (58.9-59.5); `late` may rise a little (the
  time check prefers a repeat to a tear).

**Still to do:** the message box (now 28 rows of map below it, not 56), the
battle transitions' rows above/below (per-line effects reuse line 0's /
159's registers), weather sprites (rain/snow cover 160 rows).

### Run 52 on hardware (2026-11-28)
- The overworld at 59 fps with `tears 0` most of the time; the view centred
  ("cool"); "a bit cleaner".
- **A hang leaving the Pokédex for the overworld** (boot log `HANG
  stage=DISPATCH`, the watchdog).
- **Bars flipping between blur and solid:** the intro's bike scene (its sky
  at line 0), the Pokédex (its bobbing ▲/▼ arrows cross lines 0 / 159).
- "some dma glitch lines" (colour not said). Windows at 37-38 fps in tall
  frames (`draw` ~18 ms) with `shown unfinished` 99-168 and `tears` 56-85.

### The host simulator (`tools/gba_host/video_sim`, `video_sim.sh`)
The user asked for this kind of thing to be tested on the host first.
`video_sim.c` compiles `gba_video.h` unchanged with stubs for the shell and
Pico pieces, and runs core1's real loop against a virtual clock:
- The panel: 351 lines × 23.85 µs, 8 scanline buffers; a line not filled in
  time counts as red.
- core0: frames on the audio clock with a 0.1% drift, so each run sweeps every
  phase between the two clocks; the frame-start drain (`gba_ppu_sync`);
  optional mid-frame drains; scanlines filled while it waits.
- Costs: each PPU row (split by three yields), each scanline, each empty poll,
  and the flash helpers (`GBA_VIDEO_SIM_COST`, nothing on the device).
- Every drawn row carries a marker (frame id, row). So stale content (a tear
  showing another frame), repeated rows, red lines, fps and hangs are checked
  independently of `gba_video.h`'s own counters.
- Scenarios: light / heavy overworld, mid-frame writes, Pokédex ↔ overworld,
  a stall (3 frames at 700 µs a row), the intro.
- `--ambient PREFIX` runs host shots through the bars' logic and counts how
  often each bar changes its look.

### What it found
1. **The hang:** core0 waits at every frame start until core1 has drawn the
   previous frame. Run 52's commit time check (`gba_pool_in_time`) could
   refuse forever: a few slow frames pushed `row_us` past every window, so no
   frame finished to bring it back down. `spike` reproduced it ("core0 has
   waited 0.5 s", the front shown 65 times). **Fix:** the check only
   delays, it never blocks. After the front's 3rd showing (one repeat) it
   commits regardless, and one frame's average counts for at most 250 µs.
2. **A race since run 46-47, the "other content at the bottom":** core1
   tests `on_front` without the lock, then takes it in
   `gba_pool_shared_ok`. A flip by the other core's scanout in between clears
   `committed`, and `shared_ok` set it again. The NEXT frame then inherited
   it and was flipped before any of its rows were drawn. Run 51 showed the
   previous picture's top there; run 52 its repeated rows ("tears"). `heavy`
   had 141 repeated rows in 20 s. **Fix:** an already-shown frame writes but
   never commits. Since then every realistic scenario has 0 tears, 0 stale
   lines and 0 red lines (`spike` too, apart from red lines from its own 700 µs
   rows).
3. With the race fixed, the time check matters little: without it, the same
   fps and tears 0 except a few at Pokédex→overworld hidden under the reveal.
   Kept (bounded); `GBA_POOL_TIME_CHECK 0` turns it off.
4. **Bars:** the run 52 rule (the edge line exactly one colour, that frame)
   changed look 10 / 18 times in 45 s of intro and 31 / 83 times in a
   Pokédex session (top / bottom). Now it is solid if one colour covers ≥ 7/8 of the line
   (`GBA_SOLID_COVER` 210/240), after 8 such frames in a row, back to the blur
   after 30 without, with each change a 16-frame cross-fade
   (`gba_video_bar` blends the 40 columns toward the solid colour). Result:
   3 / 5 and 7 / 7 changes, all at scene cuts. Inside the Pokédex and the
   bike scene the bars hold steady (both solid).

### Run 53 (`build/gba_run53`)
Run 52 plus the three fixes. Code slice 44,776 B (48 under GB's), state slice
57,608 B. `video_sim.sh` PASS; host gate ALL PASS (cores/gba unchanged since
run 52's).

**On hardware, check:** Pokédex → overworld and back (no hang); battles, bag
and menus in and out; the bike scene and the Pokédex (bars steady); the
title's top bar (now solid too, its line is mostly one colour); `tears` in the
heavy windows (expected 0); any red lines left (their colour and where).

### Run 53 on hardware (2026-11-28)
- No hang. Bars steady.
- Overworld mostly 59 fps with `tears 0`. The heavy overworld scene stays
  core1-bound at 37-39.5 fps (`draw` ~18 ms).
- **Red lines "mostly in the overworld", sometimes white tearing lines.** The
  user also asked: solid only if BOTH bars can be ("looks weird if top is
  solid and bottom is blur").

### Why red and white: flash code with the scan lock held
- `spin_lock_blocking` masks interrupts on the calling core, and scanvideo's
  feed IRQ is on core1 (`SCANVIDEO_FEED_IRQ_ON_CORE1 1`). Code under
  `gba_scan_lock` that runs from flash can wait on an XIP cache miss behind
  core0's flash (native code) and PSRAM (EWRAM, ROM) traffic, with the feed
  IRQ held off. The scanline DMA then runs dry (white), or the line is
  skipped (red).
- Which code: `gba_video_frame_done` (moved to flash in run 51, the run the
  red flashes started) and run 52's commit check (`gba_pool_shared_ok` +
  `gba_pool_in_time`, called for each late row). Only tall frames have late
  rows, so the overworld was hit most.
- Everything else under the lock was already RAM (`crt_*`, `gba_pic_edge`,
  scanvideo's begin/end, the audio ISR).
- scanvideo hands out the line the panel needs next (`next_scanline_id`), so a
  gap in the line numbers the scanout takes is a red line. Lines started but
  finished late aren't counted.

### Run 54 (`build/gba_run54`)
- The locked parts in SRAM: `gba_pool_commit` (the commit, with the
  on_front guard) and `gba_frame_done_locked`. The time check now runs before
  the lock: unlocked reads, so the estimate may be a few lines off.
- Room: `gba_apu_end_frame` (836 B: core0, once a frame) moved to flash.
  Code slice 44,328 B, 496 under GB's.
- `missed lines M` in the 5 s report: the red lines that window.
- Bars: one state for both. Solid only while BOTH edge lines are one colour;
  each bar keeps its own colour.
- video_sim: a flash helper (`GBA_VIDEO_SIM_COST`) running with the scan lock
  held now stops the run (exit 4), so this class of bug fails on the host.
  The simulator and `gba_video.h` agree on missed lines (97 = 97 in `spike`).

**On hardware, check:** red lines in the overworld (`missed lines` should be
0 or near it); white lines (not counted: say if they're still there); the
bars switch together; the heavy overworld scene's fps (unchanged; core1's
PPU time is the next lever).

**Room left for next:** 496 B. Candidates: `gba_video_rows` + the
shared-band check (420 B, the late-row loop, unlocked) and the PPU's per-row
`memset` calls (flash veneers, ~10 a row).

## Parked 2026-11-28 (after run 54): read this first
The user: "park but still getting glitch lines esp when exiting rooms".
**Run 52 is committed (`eb2380d`, "10:9 pokemerald patches"). Runs 53-54 are
staged, not committed:** `gba_video.h`, `gba_core.h`, `cores/gba/gba_apu.c`,
`tools/gba_host/video_sim.c` / `video_sim.sh`, this doc. `GBA_TALL_VIEW 0` in
`settings.h` still turns the taller picture and the game patches off.

### Run 54 on hardware (2026-11-28)
- Normal overworld: 59 fps, `missed lines` 0-3 a window, `tears` 0.
- **Red lines are left at map loads** ("esp when exiting rooms"). The
  windows that hold one: `missed lines` 74, 105, 119, 123, 224. The same
  windows have slow frames (avg 20-24 ms, a worst of 34 ms), 2-6 sound
  underruns, the VRAM log at 700-968/1024, and native/bios/dma time up
  (map data decompressed and copied).
- The heavy overworld scene: still 36-39 fps, `draw` ~18 ms (core1-bound).
  Sometimes `tears` 2-61 there.
- White lines: not mentioned separately this time.

### Leads for the map-load red lines, most likely first
1. **core1 in flash while core0 hammers flash/PSRAM.** A map load is
   core0's heaviest QMI traffic: decompression, big copies, a full log.
   core1 still runs flash code then, with interrupts on but slow on cache
   misses: `gba_pool_frame_begin` (594 B), `gba_video_ambient` (728 B), the
   late-row loop `gba_video_rows` + `gba_pool_shared_ok` (420 B), and ~10
   flash `memset` calls a PPU row (the `__memset_veneer` in
   `gba_ppu_draw_line` / `build_windows`). Room in the code slice: 496 B.
   Before moving more to SRAM, **measure:** a byte core1 sets per phase
   (flash helper / PPU row / idle), with `missed` broken down by it in the
   report. That says which one it is.
2. **The picture's geometry changes at a warp.** CB2 leaves CB2_Overworld for
   the load (plain), then comes back (tall, with the reveal). Check the
   plain↔tall flips and the reveal on the device and in `video_sim` (add a
   "warp" scenario: tall → plain behind a fade with core0's mid-frame drains
   → tall).
3. **core0's own scanline filling during the load.** core0 fills lines only
   while it waits; during the load it mostly doesn't wait, so core1 carries
   the scanout alone.

### Still to do after that
The heavy overworld scene's PPU time (`tools/gba_host/ppu_m33` on a save
there: what is 85 µs a row?), the message box (28 rows of map below it),
battle transitions' rows above / below, weather sprites, the reveal's fade
option.

## 22. Run 55 (2026-11-30): the map-load red lines, found on the host
The user: "continue pokeemerald work fixing glitching.. pls try and find the
problem first on the host side ... its highly probable that its a dma issue or
something holding us up in the core0/1 video out? or ram issues with psram
contending dma that video needs".

### What a red line is (scanvideo, `build/_deps/pico_extras-src`)
- Each active line's PIO IRQ (on core1) takes the head of the *generated*
  list: lines a core has begun **and** ended. If the head isn't that line, the
  panel gets the missing-line buffer (red here). 8 buffers: at most ~7 lines
  (~167 µs) can be queued ahead.
- So a red line needs one of: both cores not taking a line for > ~167 µs (a
  gap in the numbers handed out: the report's `missed lines`), or one line
  taken in time but filled for > ~167 µs (red, but no gap: not counted).

### What was ruled out
- **DMA.** The scanline DMA reads SRAM (scanvideo's buffers). The only other
  DMA in a session is the sound queue, whose four chunks are all SRAM
  (`gba_core.h` `gba_aq`). No hardware DMA in `cores/gba` (GBA DMA is memcpy
  on core0). HDMI's `bus_ctrl_hw->priority` code isn't linked. So no DMA
  read-master contention (the July white-line mechanism) can happen.
- **PSRAM data on core1.** The capture ring (`gba_defer`, 27.6 KB), VRAM, the
  frame bands, `gba_t` (pal/OAM) and the scanline buffers are all SRAM.
- **Locks.** scanvideo uses spin locks 2-5, the SDK 9-23, `gba_scan_lock` one
  of 24-31: no sharing. SDK 2.2's software spin locks (RP2350-E2) spin on
  `ldaexb` without WFE. Nothing under `gba_scan_lock` is flash (run 54).
- **Core1's own scanout and IRQs.** The three feed IRQs, `render_loop`,
  `crt_*`, scanvideo's begin/end and the vector table are RAM; no other IRQ is
  enabled on core1 in a session (the doorbell only rings for SD work).
- **The game.** gba_host walked from the save into Mauville's Pokémon Center
  and out (tools: `peek` of `gSaveBlock1Ptr`/`gMapHeader` for the map's
  warps). The exit: `CB2_Overworld` → 3 load callbacks for 15 frames (plain
  160) → back; the load frames carry a 96 KB VRAM fill, 4 KB tile DMAs, 38
  CpuSets and 2 LZ77s, with mid-frame writes. Nothing the video logic
  mishandles: the `warp` scenario below runs clean with free flash.

### The cause: flash code on core1, starved at map loads
- Everything core1 runs per line was SRAM, but **once a frame it ran ~2 KB
  from flash**: `gba_pool_frame_begin` (run 50), `gba_video_ambient` and
  `gba_video_frame_done` (run 51), `gba_video_rows`, `gba_pool_shared_ok`,
  `gba_pool_in_time` (run 52), all moved there for the code slice's budget,
  plus newlib `memset` (3 for ambient's arrays, ~6 a PPU row) and three const tables
  (`obj_hs`/`obj_w` per sprite, `phosphor_levels` under the scan lock in CRT
  phosphor mode). §18's design rule had been "the only flash code core1 can
  enter is the doorbell ISR". The red flashes started in run 51, and every
  run since that took flash code off core1 reduced them.
- At a map load core0 streams PSRAM back-to-back: the stage copies are
  PSRAM→PSRAM (`stage` is `psram_malloc`, 61 of 64 EWRAM pages are PSRAM),
  so each 8-byte line is a read miss + a write-allocate fill + a dirty
  eviction. The XIP cache (16 KB, 8-byte lines, 2-way) turns over in ~2 ms
  (run 34's map load: `native` 17.7 ms with 20k misses, ~0.85 µs each), so
  core1's once-a-frame flash code is cold every frame, and each of its lines
  waits behind core0's QMI traffic. Ambient's head (3 memsets + both
  solid-colour scans, ~40 lines) and `frame_begin` (75 lines) ran with no
  scanline fed.
- Normal play hides it: the helpers stay cached, and core0 fills scanlines
  while it waits for room in the sound queue. In the load frames (20-34 ms)
  core0 never waits, so core1 feeds alone.
- **The host model (`video_sim warp`, the real `gba_video.h`):** a cold flash
  line costing core1 `SIM_MISS_US` while core0 streams, run 54's layout
  (`SIM_RUN54=1`, line counts from the ELF), 12% of core1 in its feed IRQs:

  | a cold line costs core1 | longest stretch without a line | red lines, one room exit |
  |---|---|---|
  | 1.5 µs | 158 µs | 0 |
  | 2 µs | 200 µs | 7 |
  | 3 µs | 286 µs | 77 |
  | 5 µs | 456 µs | 271 |

  The device's windows with a map load had 74-224. Normal overworld: 46 µs
  either way.
- Likely also the white lines: an IRQ can't be taken until core1's
  outstanding load finishes, and the PIO IRQ has ~4.5 µs to start the line's
  DMA (scanvideo's comment), so a stalled flash fetch shifts lines.

### Run 55 (`build/gba_run55`): core1 never touches flash
- **Into the code slice (SRAM):** `gba_pool_frame_begin`, `gba_video_ambient`,
  `gba_video_solid_col`, `gba_video_rows`, `gba_pool_shared_ok`,
  `gba_pool_in_time`, `gba_video_frame_done` (the once-a-frame ones `-Os`:
  ambient 832 → 604 B, frame_begin 594 → 498). Ambient's arrays are zeroed by
  hand and `solid_col`'s 5 places worked out (no memset, no table).
- **PPU (`gba_ppu.c`):** `ppu_fill` (SRAM, same bytes as memset, asm barrier so
  GCC can't turn it back into a call) for the 9 memsets; `obj_hs`/`obj_w` in
  the slice. **`gpu.h`:** `phosphor_levels` in `.data` by section name (not
  const isn't enough: LTO saw nothing writes it and put it in `.rodata`).
- **Room, from core0 functions that run at most ~30 times a frame** (gba_host
  call counts with `-finstrument-functions` and the `.pp` image, overworld /
  room exit): `dma_run` (984 B, 32/31), `gba_cpu_set_mode` (236 B, 8/8),
  `gba_write8` (260 B, 3.5/0.6), `gba_ppu_sync` (222 B, 1/1) moved to flash.
  The interpreter stays (49k instructions a frame at a room exit, 116k max).
- Code slice 44,696 B (128 under GB's), state slice 57,632 B. The region is
  unchanged: no app loses heap, the GBA session keeps its EWRAM pages.
- Only the BG mosaic/bitmap renderers are left in flash (a BG mosaic size
  over 1 or a bitmap mode: not the overworld, not a room exit).
- **`tools/gba_host/core1_flash_check.py`** walks everything core1 can reach
  in a session in the built ELF and fails on flash code or a flash data load.
  Run 54's ELF: 10 flash functions + 3 tables. This one: PASS. `video_sim.sh`
  runs it when `build/RP2350_GBC.elf` exists.
- **Report additions** (the 5 s line): `c1 gap G us PARTS` = core1's longest
  stretch between tries for a scanline this window, with the loop parts in it
  (L loop, R a row, B frame begin, A ambient, a/b rows above/below, D frame
  done); `fill max c0 X c1 Y us` = each core's longest fill of one line (the
  red lines `missed` can't count).
- Host: gate ALL PASS (`ppu_fill` and the moves are pixel- and
  state-identical); `video_sim.sh` PASS; `warp` with `SIM_MISS_US` 1.5-5:
  0 red, longest stretch 47 µs.

**On hardware, check:** room exits (into and out of buildings), battles in
and out, the bike in the overworld:
- `missed lines` in the windows with a map load (run 54: 74-224): expected 0.
- `c1 gap`: expected well under 170 µs everywhere (host: ~40-60 µs). If red
  lines remain with a small `c1 gap`, look at `fill max c0` (core0 interrupted
  mid-line), then at the IRQ side.
- White lines: gone too?
- `draw` and fps in the heavy overworld scene (core1 now fills with
  `ppu_fill`, not newlib memset), and core0's slow frames at map loads
  (`dma_run` etc. are flash now).

### Run 55 on hardware (2026-11-30)
The user: "white lines gone, nice and going in and out is quick.. battles is
decent it dropped to 58 i think entering but didnt drop when exiting".
- **`missed lines 0` in every window**, including map loads (VRAM log
  974-1024, 5-29 slow frames, underruns). White lines gone too: the same cause.
- `c1 gap` 47-109 µs (139 once, the launch window, `L`), against ~167 µs of
  buffers. `fill max`: core1 13-14 µs; core0 up to 85 µs (its own IRQs
  mid-line; no gap reached the panel).
- Open: long stretches at 38-39 fps shown with `draw` 17.8-18.5 ms (core1's
  PPU, as run 54's heavy scene), some with `tears` 12-381 (repeated rows).
  The `FPS: 60` lines are the loop's, not the picture's.

## 23. Run 56 (2026-11-30): the tall overworld's sprites
The user, after run 55: battles and "right after flying to a new town then
moving around" ran ~38-40 fps (`draw` 17-18.5 ms). "yea just do host testing
as much as possible."

### Measuring it on the host
- **The user's own states** (`state1.sta`: a battle; `town.sta`: Fly to
  Rustboro started), converted with `tools/gba_host/state_conv` and replayed
  with gba_host (`--pp` too: the same callbacks and extents as the device).
- **Core1's real per-row work, per frame** (now in the repo):
  `GBA_HOST_CAPDUMP_EVERY=N:PREFIX gba_host ROM SCRIPT --ppu-defer [--tall]`
  writes a frame's 160 line captures + palette, OAM, VRAM (`PREFIX_<frame>.cap`);
  `tools/gba_host/ppu_m33/run_cap.sh FILE.cap...` runs `gba_ppu_draw_line` /
  `gba_ppu_draw_extra` and the RGB565 conversion on them for the M33 in Unicorn
  (`harness_cap.c`), tall rows included, and prints instructions per function,
  rows, and the PPU's yields to the scanout. The static-snapshot model
  (`ppu_m33/run.sh`) gives the same totals for plain frames but can't do tall
  ones or per-line register changes.
- **The battle is fine:** 2.63 M instructions a frame; the device ran its end
  of the log at 59 fps, `draw` 9-10 ms (~1.2-1.3 cycles an instruction, as run
  6's calibration). The 38-40 fps windows were the town: tall frames, late
  flips on nearly every frame (only 216-row frames can late-flip; plain
  battles show `shown unfinished 0`). The user's state file was written at the
  END of that log (the battle), which first made it look like the battle.

### The cause: 123 parked sprites on every row
- A tall Rustboro frame: 3.74 M instructions, `render_objs` 1.49 M (40%); the
  route the same (3.75 M). The same route drawn 160 rows: sprites 0.26 M.
- OAM: **123 of 128 entries parked at (x 304, y 160)**, Emerald's unused
  sprites. A plain frame's candidate list drops them by y (160 = below the
  picture: 4 candidates); in a tall frame y 160 is inside the picture, so all
  **128** were candidates on every one of 216 rows.
- Each row then also yielded to the scanout every 8 candidates: **4,752 yields
  a frame** (1,120 in a battle). On the device each one takes the scan lock
  and scanvideo's with interrupts off, and `draw` doesn't subtract a try that
  finds the queue full: cost the instruction model doesn't see.

### Run 56 (`build/gba_run56`)
- **`obj_cand_build`** (`gba_ppu.c`, the candidate list on its own, `-Os`: it
  runs about once a frame): an entry entirely off the screen sideways (x 240-511
  with its box -- doubled for double-size -- not reaching column 0) isn't a
  candidate. Both drawing paths already clipped such a sprite to nothing and
  the PPU models no per-line sprite-cycle limit, so it's exact.
- **`ppu_fill`** four words a step (run 55's two cost ~1% of a frame more than
  newlib's memset; now equal), `noclone` GCC-only (clang warned).
- **Model:** tall overworld frames 3.74 → **2.52 M** instructions (−33%;
  sprites 1.49 → 0.30 M), yields 4,752 → **1,296** a frame; battles 2.66 →
  2.62 M.
- **Pixel-identical:** every frame of the Rustboro Fly (900) and the Route
  117 → Mauville → Pokémon Center walk (2,372), tall, against run 55's PPU;
  the host gate (plain frames). Code slice 44,744 B (80 under GB's);
  `core1_flash_check.py` PASS.

**On hardware, check:** Rustboro and other towns walking around (run 55:
38-40 fps, `draw` ~17.5 ms; expected ~59 fps with `draw` around 10-11 ms and
`shown unfinished` near 0); battles unchanged (~59 fps in the menu); `missed
lines` still 0, `c1 gap` still well under 170 µs.

### Run 56 on hardware (2026-11-30)
Rustboro from the user's state, walking around: **58.7-59.3 fps, `draw`
10.6-10.9 ms** (run 55: 38-40 fps, ~17.5 ms), `tears 0`, `missed lines 0`,
`c1 gap` 61-75 µs. `shown unfinished` 103-228 a window: frames go up before
their last rows are drawn and core1 finishes them ahead of the scanout, as
designed (`tears 0`), not the "near 0" §23 guessed. Session SRAM peak +2,032 B
(a state load) of the 6 KB reserve.

## 24. Run 57 (2026-12-01): empty layers and the sprite cache
The user, after run 56: "anything else like this that could get us
substantial improvements" -- then "yes lets do it" to the two core1 items.

### Found on the host (`ppu_m33/run_cap.sh`, a span-counting host build)
- **Empty BG layers, walked span by span.** Per frame: Rustboro's BG0 (the
  text window) paints nothing on any of its 216 rows (6,480 spans, each a map
  and a tile fetch); BG1 88% empty spans. The user's battle: BG1 and BG2 paint
  nothing on all 160 rows. Most of those lines have an all-zero map row.
- **The sprite cache checked on every row.** `render_objs` compared all 128
  OAM first words against a shadow per row to see OAM changes: 83% of the
  function on a tall frame (~0.25 M instructions), ~25% in a battle.

### Run 57 (`build/gba_run57`)
- **`text_line_empty`** (`gba_ppu.c`): a text BG whose map row for the line is
  all zero entries (all 32, or 64 when 512 wide; out at the first one in use)
  with tile 0's row empty is left off the line in `gba_ppu_draw_line`. Exact:
  an empty layer changes nothing in either painter, the windows or the blend;
  the row is worked out as `paint_layer` / `paint_text` do (scroll, vertical
  mosaic, a 512-tall map's lower half). `-Os` (code slice), early out.
- **`gba_ppu_oam_gen`** (`gba.h`): bumped by every writer of `g->oam` --
  `gba_ppu_sync`'s back-copy copy, mid-frame video writes (any region: rare),
  the non-deferred write path, the BIOS RAM reset, a state load -- and
  `render_objs` rebuilds its candidates only when it changed: one word a row
  instead of 128. With the deferred PPU every such write happens with the
  worker drained. The shadow array is gone (512 B of state slice). The M33
  harnesses bump it per snapshot (a stale list otherwise: an early experiment
  read 4.21 M for the send-out frame that way; the real figure is 4.44 M).
- **Room:** `gba_timer_peek` to flash (core0; 0 calls a frame in the field, ~110
  at a map load). `lio16` always inlined: with an `-Os` caller GCC put a copy
  of it in flash -- `core1_flash_check.py` caught it.
- **M33 model (instructions a frame):** Rustboro 2.53 → **2.19 M (−13%)**,
  Route 117 2.55 → 2.20 M (−14%), the user's battle 2.63 → **2.03 M (−23%)**,
  a battle send-out with alpha blending 4.88 → 4.44 M (−9%). Yields to the
  scanout: tall 1,296 → 1,120 a frame, battle 1,120 → 648.
- **Pixel-identical** against HEAD's PPU: every tall frame of the Rustboro Fly
  (900) and the Route 117 → Mauville → Pokémon Center walk (2,372); the user's
  battle (600); the wild battle with its blended send-out, deferred and drawn
  at once (4,765 each); the room-exit walk drawn at once (2,372).
- Code slice 44,480 B (344 under GB's), state slice smaller by the shadow's
  512 B; `core1_flash_check.py` PASS; video_sim all scenarios PASS.

**On hardware, check:** the overworld's `draw` (run 56: ~10.7 ms in
Rustboro; expect ~9.5), battles' `draw` (run 56: 9-10 ms in the menu; expect
~7.5-8) and the dips during battle animations (run 55: 53-54 fps windows);
`missed lines` 0, `c1 gap` as before; sprites appearing / disappearing (a
missed OAM change would show as a sprite a frame late or stuck).

### Run 57 on hardware (2026-12-01)
Rustboro from the user's state: **`draw` 8.1-9.3 ms** (run 56: 10.6-10.9;
run 55: ~17.5), 58.6-59.3 fps, `tears 0`, `missed lines 0`, `c1 gap` 66-80
µs. The slow frames left are core0's at map edges: avg 23-24 ms, of which
`native` ~11 ms (16k XIP misses), `bios` ~4 ms, `apu` 2.3-3.4 ms; the worst
(34-36 ms) are `native` 23-26 ms with 29-31k misses.

## 25. Run 58 (2026-12-01): the BIOS copies and decompressors
The user, after run 57: "nice lets do it" (the next item, the BIOS).

### What the BIOS moves (gba_host, a scratch SWI log)
- The Fly arrival in Rustboro: ~115 KB through the BIOS in ~30 frames -- LZ77
  ROM→EWRAM 31.6 KB (2 calls), CpuSet fills to EWRAM 22.7 KB, CpuFastSet fills
  21 KB, the game's 1 KB CpuSet to OAM every frame, CpuSet ROM→EWRAM 8.2 KB.
  The Mauville Pokémon Center exit: ~100 KB, the same mix.
- Every unit went through `gba_read8` / `gba_write16` (a call and a region
  switch; from flash, via a veneer, on the device).
- Run 57's device log puts the BIOS at ~4 ms of a 23-24 ms slow frame, most of
  it XIP misses (EWRAM pages in PSRAM): the fast path can't remove those. The
  worst frames (34-36 ms) are `native` 23-26 ms / ~30k misses, not the BIOS.

### Run 58 (`build/gba_run58`)
- `gba_bios.c`: LZ77 / RL read their stream and write their output, and
  CpuSet / CpuFastSet copy and fill, through pointers wherever the address is
  plain memory -- ROM past the GPIO bytes inside the stored ROM, EWRAM, IWRAM
  -- a span at a time (to a ROM chunk's end, an EWRAM page's, the IWRAM
  mirror's). Same values, same order, same units (halfwords at the same even
  addresses; odd destinations byte by byte; CpuSet unit by unit ascending, so
  an overlap copies as before). Video memory, I/O, the save chip, open bus and
  a chunk's fill keep the old path; a CpuSet whose end isn't plain memory (the
  OAM copy) runs the old loop throughout -- a first cut looked a span up per
  unit there and made CpuSet 10% slower on the host.
- **Bit-exact:** whole-machine state hashes (RAM, VRAM, I/O, save chip, CPU,
  APU) identical to HEAD's core on boot (every frame), new game (293 over
  17.6k frames), the wild battle (deferred and not), the Mauville walk, the
  Rustboro Fly (`.pp` image and interpreter), the user's battle. (Compare such
  runs back to back: a baseline recorded earlier in the day didn't match its
  own binary later -- the inputs' conditions had changed.)
- **Host time** (a ratio only; the device's cost is mostly PSRAM misses):
  LZ77 to RAM 1.7×, CpuFastSet 3.7-5.5×, CpuSet ~1.0-1.1× (its volume is the
  OAM copy). Estimated on the device: ~5 ms of BIOS compute at a Fly arrival
  down to ~1 ms; the misses stay.
- Core0 code in flash, so the code slice is unchanged (44,480 B);
  `core1_flash_check.py` PASS.

**On hardware, check:** Fly arrivals and room exits: the `[GBA] worst` /
`slow frames` lines' `bios` share (run 57: ~4 ms in slow frames, up to 15-22 ms
in an arrival frame) and `underruns` in those windows.

### Run 58 on hardware (2026-12-01)
- `bios` in the slow frames' average: 1.5-3 ms (run 57: ~4). The worst
  frames are still `native` 22.9-26.5 ms with 28.7-31.7k XIP misses (Fly
  arrival, battle start).
- Host gate: 44 PASS, 0 FAIL.

## 26. Where core0's XIP misses come from (2026-12-01, host only, no firmware change)

### The model (`GBA_HOST_XIP`, tools/gba_host/gba_rec_uc.c)
The device's XIP cache (16 KB, 2-way, 8-byte lines, LRU, write-back for
PSRAM) under the native code Unicorn runs (`--pp`): instruction fetches from
the image (code, helper blob), data reads of the image (dispatch hash), ROM
chunks (P/X = PSRAM, C/F = flash, from the load log's `chunks 0-F:`) and
EWRAM pages (the first N of `gba_ewram_hot` in SRAM, the rest PSRAM). The C
runtime between native runs isn't modelled, so on the device the counts are
somewhat higher.
- `GBA_HOST_XIP=PPPPPXCCCC.PCCX.:3` adds `| xip misses/accesses` per kind,
  write misses, write-backs and `foot` (distinct image lines this frame) to
  `GBA_HOST_FRAME_PROF`'s line.
- `GBA_HOST_XIP_TOP=FROM,TO` prints those frames' misses by guest entry point
  (from the dispatch hash), ROM 4 KB page and EWRAM page. `g->frame` = the fp
  label - 1. Symbols: `arm-none-eabi-nm -n GBA/ref/pokeemerald/pokeemerald.elf`.
- `GBA_HOST_XIP_PIN=N,F[,blob]` simulates pinning the N most-missed lines at
  frame F.

**It matches the device:** the Fly arrival's worst frame models at 30.4k
misses (device 31.7k), the battle start at 27.4k (device 28.7k).

### The worst frames: `MoveSaveBlocks_ResetHeap`, ~108 KB of PSRAM memcpy
Every warp (`overworld.c` ResetMirageTowerAndSaveBlockPtrs), every battle
start (`CB2_InitBattle`) and the CONTINUE load run it. It copies SaveBlock2,
SaveBlock1 and PokemonStorage (~54 KB) into `gHeap`, moves the pointers by
a random 0-124 bytes, and copies them back: six struct copies through libc
`memcpy`, in translated code.
- EWRAM pages 0-12 (`gHeap`) and 36-49 (the save blocks) miss exactly 1024
  times each: every line, twice. Town Fly frame: 26.9k of 30.4k misses are
  EWRAM, 13.4k of them write misses, plus 13k write-backs. Battle start: 24.3k
  of 27.4k.
- Every one of these runs on a black screen (after the fade / transition), so
  it's one late frame, not a visible stutter.
- **Possible fix, not built:** an exact C stand-in (an interpreter stub, like
  `mix_pc`) that reads each save block once through an SRAM bounce buffer,
  writes the heap copy, then shifts the block in place while its lines are
  still cached. That's ~14k fills instead of ~27k, and none of `memcpy`'s
  per-word XLATE. Estimated ~26 → ~15 ms of native time in that frame: it
  stays one frame over, on a black screen. Low value.

### Every other frame: capacity misses of a 43 KB flash footprint
- Rustboro walking (600 frames): 6.9k misses/frame (code 4.7k, helpers 1.6k,
  dispatch hash 0.4k, ROM 0.2k, EWRAM ~0). The frame touches **5,393 distinct
  image lines (43 KB)** against a 16 KB cache, so each line is fetched ~1.25
  times a frame: near the floor for that footprint.
- The battle transition: 5.5-7.5k/frame; in the battle 12-15k (code 9-10k,
  helpers ~3k, hash ~0.8k).
- Spread thin: the top guest functions are the sprite/OAM code
  (`AddSubspritesToOamBuffer` ~180 misses/frame, `UpdateObjectEventOffscreen`,
  `CgbSound` ...). No hot spot.
- **Pinning doesn't help:** pinning 128-1024 of the most-missed lines (helpers
  only, or any) raised the misses 5-15% (7.2-8.0k vs 6.9k/frame). The cache is
  capacity-bound, so every pinned way costs more than it saves.
- What would help is a smaller footprint, and that's structural: denser
  translated code, or hot code in SRAM (flash code can't BL to SRAM, ±16 MB).
  The dispatch hash's ~0.4-0.9k misses/frame could go with an SRAM lookup
  cache in `h_dispatch`. That changes the helper blob, so every user would
  re-translate, all for ~0.2-0.4 ms/frame.

## 27. Run 59 (2026-12-01): a deeper sound queue
The user: "gba clicks and pops in audio.. could be underruns".

### Why
- The DAC queue held 2 frames (4 half-frame chunks of widened 32-bit words,
  33 ms). Runs 57-58 on hardware still have core0 frames of 23-24 ms at map
  edges and 34-36 ms at warps / battle starts (§24-§26): one 36 ms frame, or
  a few 24 ms ones in a row, runs it dry.
- Dry = the I2S PIO stalls on its empty FIFO (autopull), the DAC's clocks
  stop: a pop. Restarting on one frame while core0 was still slow ran dry
  again a frame later: a crackle.

### Run 59 (`build/gba_run59`, `gba_core.h` only, no `cores/gba` change)
- Chunks are whole frames of packed 16-bit stereo (left low, right high,
  2,952 B). On 32-bit I2S the DMA moves halfwords (`DMA_SIZE_16`, restored to
  32 at session end); the bus repeats each in both halves of the FIFO word
  (`s << 16 | s`, the low half below the 16-bit sample's LSB). The same SRAM
  (dma_buf 2 + `stream` 1 + `gba_stage` 1) now holds **4 frames, 67 ms**.
- `GBA_AQ_DEPTH` 4 (frames queued at most = the sound's lag behind the
  picture, +33 ms vs before; 3 = 50 ms if the lag shows). Survives a single
  frame up to ~67 ms or ~7 of 24 ms in a row.
- `GBA_AQ_REFILL` 2: after running dry, plays again only once 2 frames are
  queued, so a slow stretch is one gap, not one per frame.
- core1_flash_check PASS; `gba_aq_isr` in SRAM.

**On hardware, check:** L/R still right (the halfword DMA is new), no hiss or
distortion; `underruns` in the `[GBA]` lines at warps, battle starts, Fly
arrivals and map edges (before: up to 15-62 a window); whether the extra lag
shows (menu beeps vs button presses).

### Run 59 on hardware (2026-12-01)
`0 underruns` in every window, including a 76 ms frame at launch and 34-35 ms
worst frames (`bios` 24 ms / `native` 26 ms). User: "somewhat cleaned, still
hearing a few clicks here and there"; no lag noticed. So the clicks left are
not dropouts.

## 28. Run 60 (2026-12-01): cut notes fade out
### Found on the host (`--mp2k --wav`, a scratch click finder)
Isolated steps (the 2nd difference > 12x its local RMS and > 300) in title,
battle and newgame renders: almost none at our frame boundaries, but 44 of
76 (battle) and 53 of 138 (newgame) at output sample **573-574** of a frame
= `738 * 779 / 1000`, where `gba_mp2k_render` moves from the older plan to
the newest. A channel the engine stops (envelope down to 0, or taken for a
new note) has no segment in the new plan, so its sound ended on its last
level in one sample. (The game's own mixer does the same; its 8-bit steps
hide it.)

### Run 60 (`build/gba_run60`, `cores/gba/gba_mp2k.h`)
- After a plan is read, every channel of the last plan that played at a
  non-zero end level and isn't continued gets a **tail**: the same sample from
  where the last plan's render ended, ramped from that level to 0 over
  `MP2K_FADE` (128 samples, ~2.9 ms), in its own slot if free, else any free
  slot (none: cut, as before). `seg.fade` = the ramp length; `mp2k_part`
  renders a tail only up to it.
- Tails end at volume 0 (`v1`), so the `mp2k check` (the game's mixed bytes
  from `v1`) can't see them.
- Renders: at 572-576, battle 44 -> 0, newgame 53 -> 3; all events battle 76
  -> 35, newgame 138 -> 90, title 10 -> 9. What's left is spread over the
  frame: instrument attacks (checked one repeating battle hit at +584: a
  smooth fast oscillation, not a step).

**On hardware, check:** clicks in music, especially fast passages and
battle music; nothing smeared (a cut note now rings ~3 ms longer); `music`
us per window about as before.

### Run 60 on hardware (2026-12-01)
User: "it sounds perfect now". The clicks were the HLE's note cuts.

## 29. Overworld zoom (2026-12-01)
The in-game menu's **Zoom** (More Options, GBA only, shown only while 10:9
View is on): OFF / 1.5x / 2x, persisted in system.bin `game_flags` bits 1-2
(`SETTINGS_GAME_GBA_ZOOM`). The 10:9 View's bars stay blur-only with 10:9 View
off (no solid bars there, the same day).

- **What it shows.** Tall (overworld) frames only, centred on the player:
  2x = GBA columns 40-199, rows 30-173 of the 216, every pixel 2x2; 1.5x =
  columns 14-227, rows 10-201, area-scaled (`a b -> a, (a+b)/2, b` across and
  down, so nothing shimmers while scrolling, like the plain 4:3). Between
  scales the scanout eases (nearest-neighbour), out in ~10 refreshes, in in
  ~25. `gba_video.h` (`gba_zoom_refresh`, `gba_zoom_rows`,
  `gba_video_zoom_line`); the frames, the pool and the PPU are unchanged
  (core1 still draws all 216 rows).
- **Pool safety.** At every scale, row 90 is read at window line 120, the
  same as at 4:3: rows below it are read no earlier, and rows above it no later.
  So `gba_pool_in_time` and the release of the front's top bands hold
  unchanged. `video_sim zoom` checks this (it eases none/1.5x/2x every 25 frames,
  under heavy load with mid-frame writes): 0 red, 0 stale, 0 tears.
- **Windows.** Message boxes and the Start menu reach the screen's edges, so
  the zoom is out while one is up. `gba_em_window_up` tests whether BG0's map
  has any tile other than 0; in the field, cleared entries are `0xE000`
  (palette 14), not 0. `gba_host` logs it with `GBA_HOST_WIN=1`. The zoom goes back in only after
  90 frames with none (1.5 s): on HW it zoomed in leaving a building, out for
  the town-name popup (~30 frames after the map is back), and in again.
- **Ease alignment.** The ease's first column is piecewise (`GBA_ZOOM_X0`) so
  it lands on the area path's column 14. A straight centred ease ended at
  13.33 and the picture jumped left when the area path took over (HW report).
- Code slice +504 B (45,512; GB's is 44,824).

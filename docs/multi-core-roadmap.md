# Multi-core emulation roadmap (Game Gear first)

> **Adding the next system?** Follow [adding-a-core.md](adding-a-core.md): the
> step-by-step playbook distilled from the Game Gear work, with its checks,
> tools and every gotcha hit.

Status: Phase 0, Game Gear and Phases 3a/3b (native 320 output + Master
System) built; see §9. Originally a plan, Written 2026-11-10 from a read of the current tree
(main.c games loop, gpu.h, in_game_menu.h, sd.h save/state/screenshot paths,
global.h clocks, linker game-RAM region).

Goal: add Sega Game Gear, and refactor the shared code so that each later core
gets the full feature set (screenshots, save states, CRT modes, turbo, battery
save, auto-resume, power-off save, BT audio, idle/pocket sleep, gestures)
without porting each feature again.

---

## 0. Decisions (2026-11-10)

- **Licence:** no preference beyond "open source". Use **GPLv3** (corrected
  2026-11-10; was GPL-2.0-or-later). The tree already ships Apache-2.0 code
  (ALAC, esp-serial-flasher, FatFs_SPI), which is GPLv3-compatible but NOT
  GPLv2-compatible, so GPLv3 was the only workable choice anyway. SMS Plus is
  "GPL v2 or later" and fits under it. Write it into NOTICE.md when the first
  core is vendored.
- **Order:** Phase 0 → Game Gear → native 320×288 prototype → Master System.
- **Launcher:** one Games icon, and **one combined, alphabetical ROM list**
  (changed 2026-11-10: no per-system tabs -- like music, all games in one
  place; revisit if many more cores arrive). The extension shows the system.
- **SD layout mirrors GBC exactly, with `GBC` → `GG`:**
  `GG/<rom>.gg`, `GG/Saves/<game>/` holding the `.sav`, the states and
  `screenshotN.png`, and `GG/last_exit.rgb565`. Anything that scans `GBC/Saves`
  (Photos, the random-screenshot background) must also scan `GG/Saves`.
- **Buttons:** GG 1 = B, GG 2 = A, Start = Start.
- **First game / first benchmark:** Sonic the Hedgehog (GG). It's a good
  benchmark anyway: fast scrolling, so it stresses both CPU and renderer.

## 1. Verdict

**Game Gear is very feasible. It is the best possible second core for this
hardware.**

- **Same screen.** The GG's visible area is **160×144**, which is exactly
  `LCD_WIDTH × LCD_HEIGHT`. The whole video path works unchanged: triple-buffered
  RGB565 `framebuffer_t`, core1 `render_loop`, 2× hardware/line-doubled scale,
  top padding, and all CRT modes (scanlines need 2× vertical, which GG gets).
  Every other candidate system needs new video work. GG needs none.
- **Light CPU load.** Z80 @ 3.58 MHz plus an SN76489 PSG. GBC double-speed is an
  8.4 MHz SM83 with a more complex PPU and APU. GBC already holds 60 fps at
  340 MHz with ~94 fps turbo headroom (Shantae), and the emulator is proven
  CPU-bound, not PSRAM-bound.
- **Proven on this chip.** pico-smsplus (SMS Plus ported to RP2040/RP2350) reports
  it "runs decently well, especially on the Pico 2/RP2350", and that is *while
  also generating HDMI in software*, which we don't pay for.
- **SMS and SG-1000 come almost free.** It's the same core. Only the video
  (256×192) is different (§6).

**The work is mostly refactoring, not emulation.** The GB core is used in only a
few places:

| File | refs to `gb` / `struct gb_s` |
|---|---|
| main.c (games loop) | 98 |
| sd.h (save / state / sav) | 13 |
| in_game_menu.h | 11 |
| gen2_clock.h | 11 (GB-only feature, stays GB-only) |
| gb.h | 9 |
| gpu.h | 3 |
| rtc.h / global.h / others | ≤3 each |

Most of the 98 in main.c are `gb.direct.joypad_bits.*` (input, hotkeys, tilt
overlay, idle detection), and that is the main thing to abstract.

---

## 2. The core interface (`emu_core.h`)

One vtable per core. The front end (main loop, menu, sd.h, gpu.h) only ever talks
to `g_core`.

```c
typedef enum { EMU_SYS_GB = 0, EMU_SYS_GG, EMU_SYS_SMS, /* ... */ } emu_sys_t;

// Front-end button bitmask, ACTIVE-HIGH (1 = pressed) -- opposite of joypad_bits.
enum { EMU_UP=1<<0, EMU_DOWN=1<<1, EMU_LEFT=1<<2, EMU_RIGHT=1<<3,
       EMU_A=1<<4, EMU_B=1<<5, EMU_START=1<<6, EMU_SELECT=1<<7 };

typedef struct emu_core {
    emu_sys_t   sys;
    const char *name;            // "Game Gear"
    const char *dir;             // SD folder: "GBC", "GG", "SMS"
    const char *const *exts;     // {".gg", NULL}
    uint16_t    fb_w, fb_h;      // 160x144 for GB/GG
    uint8_t     video_mode;      // which scanvideo mode it needs (§6); 0 = 160-wide

    bool   (*load)(const uint8_t *rom, size_t size);  // rom = flat PSRAM image
    void   (*reset)(void);                            // Restart Game
    void   (*run_frame)(bool render);                 // render=false: turbo / power-save skip
    void   (*set_input)(uint16_t emu_buttons);

    // Audio: always AUDIO_SAMPLES stereo frames per call (see §4 pacing)
    void   (*audio_render)(int16_t *stereo);
    void   (*audio_drain)(void);        // power-save: apply reg writes, no synthesis
    void   (*audio_extend_window)(void);// turbo: fold skipped frame into next buffer
    void   (*audio_reset_window)(void);

    // Battery save (.sav)
    uint8_t *(*sram)(size_t *size);     // NULL/0 = cart has none
    // Save states
    uint32_t state_magic, state_version;
    size_t   state_size;
    bool   (*state_save)(void *dst);
    bool   (*state_load)(const void *src, uint32_t version, size_t size); // MUST rebuild derived state

    // Optional
    int    (*menu_rows)(ig_menu_item_t *out, int max); // core-only rows (GB palette, ...)
    void   (*wall_clock_tick)(void);                   // GB: gb_rtc_wall_apply + gen2_clock_poll
    void   (*on_exit)(void);                           // free / flush core-private state
} emu_core_t;

extern const emu_core_t *g_core;
```

Video output stays a callback into the front end: the core writes one line of
RGB565 into `emu_line_ptr(line)` and calls `emu_frame_done()` after the last
line. That is `lcd_draw_line()` split in two: the palette loop stays in the GB
adapter, and the "publish READY / rotate buffers" tail becomes `fb_publish_frame()`
in gpu.h.

**Lesson already learned, written into the contract:** `state_load` must
re-derive everything that the core normally computes as a side effect of
register writes (see project memory: DMG palette, CGB fixPalette, the APU). For
GG that means the RGB565 palette cache built from CRAM, the VDP's decoded
register state, and PSG channel state. The same applies to `audio_drain`:
skipping audio must not freeze the sound chip state (the battery-save
APU-freeze bug).

---

## 3. Feature carry-over

Most features are already core-agnostic in what they do. They just reach through
`gb.` to do it.

| Feature | Where it lives | After refactor | GG | Notes |
|---|---|---|---|---|
| CRT scanlines / BFI / phosphor / both | gpu.h core1 | free | ✅ | guard `gb_active` → `emu_active` |
| Wash-out / night warmth | palette caches | per-core palette build | ✅ | GG has 32 CRAM entries (12-bit), same pattern as CGB `refresh_cgb_palette_cache` |
| Screenshots (indexed PNG) | sd.h, reads `front_fb` | free | ✅ | GG ≤ 32 colours on screen → indexed PNG is ideal. Folder per system |
| Last-exit backdrop | sd.h | free | ✅ | key per system |
| Save states (slots + auto state0) | sd.h | header gets core id | ✅ | `.sta` header: per-core magic + version; reject other cores' states |
| Battery saves + SRAM autosave shadow | sd.h | generic over `(ptr,size)` | ✅ | GG Sega mapper: up to 32 KB |
| Power-off save / battery-die resume | main.c | generic | ✅ | resume pointer must store **system + path** |
| Auto Load State / Start = Resume | main.c / picker | generic | ✅ | |
| Restart Game | main.c | `g_core->reset()` | ✅ | |
| Turbo | frame skip + audio merge | `run_frame(false)` + `audio_extend_window` | ✅ | PSG merge is trivial (no event queue) |
| Battery save | clock + skip + drain | **per-core power profile** (§5) | ✅ better than GB | GG may hold 60 fps **with audio** at the battery-save clock |
| Hotkeys (SELECT/START combos) | main.c | read front-end buttons | ✅ | GG has no SELECT, so SELECT combos never collide with the game |
| Idle check-in / pocket sleep / twist menu / camera gesture | main.c | read front-end buttons | ✅ | |
| Tilt D-pad | main.c overlay | overlay the front-end mask | ✅ | |
| Brightness / button LEDs / night profile | front end | free | ✅ | |
| BT audio, volume, mono, EQ, DRC | audio.h | consumes PCM | ✅ | |
| Archive / hide apps | sd.h | per-system folder | ✅ | |
| DMG palettes | GB | GB `menu_rows` | n/a | |
| MBC7 tilt, cart RTC, Gen 2 clock | GB | GB adapter | n/a | |
| Play Cartridge / cart dumper | GB slot | GB only | ❌ | GG carts use a different connector |
| Mystery Gift / Pokéwalker IR | GB | GB only | ❌ | |

---

## 4. Timing and audio pacing

Core0 is paced by the **I2S drain**, and the panel is locked at 2× the GB rate
(119.455 Hz, 20 MHz dotclk). The GG runs at 3579545 / (228×262) = **59.922 Hz**.

- **Recommendation: emit the same `AUDIO_SAMPLES` (738) per GG frame.** The GG
  then runs at 59.756 Hz, 0.28% slow (about 5 cents flat, inaudible), and stays
  locked to the panel exactly as GB is today.
- Emitting the "correct" 736 samples would run the GG at true speed, but the
  panel would then drop a frame **every ~5 s**. That is much worse than GB's one
  drop every ~35 s.
- PAL SMS games (50 Hz) are out of scope. Run them at 60 like most handhelds do.

---

## 5. Battery-save tuning (per-core power profile)

Today: `POWERSAVE_CLOCK_KHZ` 180 MHz + frame skip + audio off (+ IOX_AUDIO_EN cut
in extreme mode). That is one fixed profile tuned for GBC. Make it per core:

```c
typedef struct { uint32_t clock_khz; bool frame_skip; bool audio; } emu_power_profile_t;
```

In battery save the panel already drops to a ~10 MHz dotclk (~60 Hz, the
ILI9488's DOTCLK minimum), so the display side is settled. **The remaining
question per core is purely CPU: what is the lowest clock that still holds
60 fps, and with or without audio?**

Constraints on any new battery-save clock (same rule as for 340 MHz: compute all
of them before trying one):
- DOTCLK must not fall below the panel's 10 MHz minimum. Scope it at any new clock.
- PSRAM SCK = `sys / ceil(sys / 70 MHz)` must stay on a proven divider.
- SD SPI = `clk_peri / (2 × postdiv)`. It only matters for in-game saves, but
  slower saves stretch the power-off window.

Because the emulator is proven CPU-bound, frame cost scales roughly linearly
with the clock. **How to tune each core:**

1. Add a `EMU_BENCH` flag. It prints the worst and p95 **core0 busy µs per frame**
   (frame start → just before `i2s_dma_write` blocks) over 10 s, at 340 MHz.
2. Required clock ≈ `340 × busy_p95 / (16 735 µs × 0.85)` (15% margin).
3. If that is at or below the current 180 MHz battery-save clock, the profile is
   **{180, no skip, audio ON}**: battery save with no visible or audible
   compromise. If it's above, keep the GB-style **{180, skip, audio drain}**.
   Going below 180 is only worth it if the bench leaves a big margin and the
   constraints above check out.
4. Validate on the heaviest titles, then check current draw against the
   `project_sleep_current_budget` numbers.

Expected outcome (to be measured, not promised): GG lands in the first case. GBC
can't today, which is why its battery save skips frames and cuts audio.

---

## 6. Systems beyond Game Gear

### Video is the gating constraint

Today's mode is 160 wide with the PIO doubling each pixel (`xscale = 2`), so it
can never show more than 160 source pixels across. scanvideo is single-shot per
boot, so the mode can't change at runtime either.

### Proposal: one native 320×288 output mode for everything

Set the mode **once, at boot, for every app**: 320 wide, `xscale = 1`. Core1
does all scaling per scanline in `render_scanline` / `render_loop`.

- **GBC, GG and the whole UI look exactly as they do now.** Core1 pixel-doubles
  the 160×144 frame (and `lvgl_fb`) to 320×288 in software. That is the same
  output the PIO produces today. This is the key difference from the 2026-05
  native-320 attempt, which was rejected because it replaced the
  *launcher surface* (padding, oversized selector). Here the launcher and every
  LVGL screen stay 160×144. Only the scaler moves from PIO to core1.
- **No reboot between systems.** One mode fits every core, so the reboot +
  launch-record scheme isn't needed.
- **Framebuffers stay at the core's native resolution.** A 320×288 RGB565 buffer
  is 184 KB, so one wouldn't even fit beside GBC, never mind three. Instead each
  core keeps its native-size frame and core1 scales it on the fly into the
  320-pixel line buffer. Only the scanvideo line buffers grow (640 B each).
- **8-bit indexed frames for palette systems.** SMS/NES/PCE have ≤ 64 colours on
  screen. Store 1 byte per pixel and have core1 expand through a 256-entry
  RGB565 LUT while it scales. It already touches every pixel, so the lookup is
  nearly free and the frame is half the size.

**Scaling per system into the 320×320 panel (288 lines for GB, as today):**

| System | Native | Scale | Output | Notes |
|---|---|---|---|---|
| GBC / GG / UI | 160×144 | 2× / 2× | 320×288 | identical to today; CRT scanlines OK |
| NGPC | 160×152 | 2× / 2× | 320×304 | panel has 320 lines, fits; scanlines OK |
| SMS / SG-1000 | 256×192 | 1.25× / 1.25× | 320×240 | square pixels, letterboxed |
| NES | 256×240 | 1.25× / 1.2× | 320×288 | fills the GB area; close to NES 8:7 aspect |
| PCE | 256×224–242 | 1.25× / ~1.2× | 320×~280 | |
| Lynx | 160×102 | 2× / 2× | 320×204 | |
| WonderSwan | 224×144 | 1× / 2× or 1.25×/1.25× | — | neither is great |

Non-integer scales have slightly uneven pixels, so also offer "1× sharp,
bordered". CRT scanlines need exactly 2× vertical, so 1.25× modes get only
BFI/phosphor (backlight-based).

**RAM and double buffering.** The budget is what GBC already spends on frames
(3 × 45 KB ≈ 135 KB):

| Frame | Size | ×3 (triple) | ×2 (double) |
|---|---|---|---|
| 160×144 RGB565 (GB/GG) | 45 KB | 135 KB ✅ (today) | 90 KB |
| 256×192 8-bit (SMS) | 48 KB | 144 KB ⚠️ just over | 96 KB ✅ |
| 256×240 8-bit (NES) | 60 KB | 180 KB ❌ | 120 KB ✅ |

So SMS and NES need **double buffering**. Today's triple buffer lets core0 always
have a free buffer. With two buffers, core0 has to wait for the swap at vsync if
it finishes a frame early: at most one 120 Hz panel period (~8.4 ms). Core0 is
paced by I2S anyway, so this should only add jitter, not lose frames. Measure it.

**Risks to validate before committing (this phase is a prototype first):**
- Core1 now writes 320 px per line instead of 160 for **every** app, and the
  scanline DMA moves twice the bytes per line. The white-line glitches were a
  DMA/IRQ-latency budget problem (`project_dma_priority_whitelines`,
  `project_scanvideo_feed_irq_core1`), so test this against the worst cases:
  GBC heavy scrolling, music decode, SD writes.
- `render_scanline` must stay RAM-resident and memcpy-free (XIP thrash).
- Settings → display offset (`g_top_padding`) has to keep working with the new
  vertical sizes.

### Candidates

| System | Visible res | Fit on this panel | CPU | Core / licence | Verdict |
|---|---|---|---|---|---|
| **Game Gear** | 160×144 | **exact, zero video work** | Z80 3.58 MHz | SMS Plus (GPL family, see §8) | **Tier 1: do first** |
| **Master System** | 256×192 | 5:4 → 320×240 exact | same core | same | **Tier 1b**: free emulation, needs §6 video |
| SG-1000 | 256×192 | as SMS | same core | same | bonus with SMS |
| **NES** | 256×224 | 5:4 → 320×280 | 6502 1.79 MHz + PPU | InfoNES (pico-infonesPlus runs on RP2040/RP2350; verify licence) | **Tier 2**: biggest library, reuses SMS video work; SRAM is the risk (60 KB/indexed buffer) |
| Neo Geo Pocket Color | 160×152 | width exact, 8 more lines (304 ≤ 320) | TLCS-900H 6.1 MHz + Z80 | RACE (GPL-2) | Tier 2 experimental: fits the screen, CPU unknown on M33 |
| PC Engine | 256×224–242 | 5:4 | HuC6280 7.16 MHz | pce-go/HuExpress (retro-go, runs on ESP32) | Tier 3 |
| Atari Lynx | 160×102 | fits width | 65C02 + blitter | Handy (zlib) | Tier 3 niche |
| Pokémon mini | 96×64 | 2×–3× | S1C88 | PokeMini (GPL-3) | Tier 3 fun: uses our **IMU (shake) and IR** |
| WonderSwan | 224×144 | poor (1× is small, no clean scale) | V30MZ | Oswan/Mednafen | Tier 3 |
| Mega Drive | 320×224 | fits 1× | 68000 + Z80 + YM2612 FM | Genesis Plus GX = **non-commercial licence** | **No**: licence blocks a sold product; FM synth also very heavy |
| GBA | 240×160 | — | ARM7TDMI | — | **No**: M33 can't execute ARM-mode code (no fast path), and 384 KB of RAM > our SRAM |
| SNES | 256×224 | — | 65816 + PPU + SPC700 | — | No |

---

## 7. Memory plan (the real engineering risk)

GBC gameplay runs at **317/342 KB SRAM with a ~5 KB hole**. That is not
emulator state bloat. **A large share of SRAM is code**: the ROM lives in PSRAM,
and PSRAM shares the QMI bus and XIP cache with flash. Any emulator code left in
flash would fight the ROM fetches for that bus and cache, and XIP misses would
slow every instruction. So the hot path (CPU step, PPU, APU, `render_scanline`,
the loader) was moved into SRAM on purpose.

**Every new core needs the same treatment.** Its interpreter loop and renderer
have to run from SRAM too, or it pays the same XIP penalty with its ROM also in
PSRAM. That is why the overlay below matters: without it, each core's hot code
would sit in SRAM *permanently* and squeeze GBC further.

The saving grace is the **game-RAM region** (`.game_code` + `.game_bss`, ~105 KB,
copied in by `load_game_ram()`, donated to the heap for non-game apps).

- **Make it a linker `OVERLAY`:** `.game_code_gb` / `.game_code_gg` (and `_bss_`)
  share one VMA with different LMAs. `load_game_ram(core)` copies only the running
  core's hot code and zeroes its bss. The region is sized to the **largest** core,
  not the sum, so GBC loses nothing.
- **The GG core's fixed state is small:** 8 KB RAM + 16 KB VRAM + 64 B CRAM + Z80
  and VDP registers. Cart RAM (≤ 32 KB) can go in PSRAM because the game touches
  it rarely. That is the same reasoning as the 64/128 KB GB cart-RAM path.
- **Watch the renderer tables.** SMS Plus, as written for PCs, uses large lookup
  tables and a tile cache (on the order of 100+ KB). pico-smsplus must have
  trimmed these to run on RP2040. **Read how it did that before vendoring**
  rather than rediscovering it.
- ROM goes in PSRAM like today (GG ≤ 1 MB). SMS Plus already maps ROM through a
  page-pointer table, so it gets the equivalent of our `rom_base` fast path for
  free.
- Rules from `project_game_ram_donation` still apply: anything in the overlay is
  reachable **only** from the games loop. Re-run the veneer/literal scan after
  tagging.

---

## 8. Licensing (check before vendoring anything)

The firmware is **GPLv3** (§0), with no licence exceptions (NOTICE.md). The
RPSL Helix AAC decoder, which needed one and conflicted with SMS Plus, was
replaced by FAAD2 (GPL-2.0-or-later) on 2026-12-04. Anything GPL-2.0-*or-later*,
LGPL, MIT, zlib, BSD or Apache-2.0 fits; GPL-2.0-*only*, anything non-commercial
and anything GPL-incompatible (RPSL, the FDK-AAC licence) does not.

**Audit of pico-smsplus (fhoedemakers, commit 5697fe6, 2026-11-08), done 2026-11-10:**

| Part | Files | Licence | Verdict |
|---|---|---|---|
| Wrapper + its edits | repo LICENSE | GPLv3 | ✅ fine under GPLv3 |
| SMS Plus core (Charles MacDonald) | `system.c` (header intact); `sms.c`, `vdp.c`, `render.c`, `loadrom.c` (headers stripped, same origin) | GPL-2.0-or-later | ✅ use; restore the header on vendoring |
| TMS9918 modes | `tms.c` ("from SMS Plus GX … GPL v2") | v2 — "or later" not stated | ⚠️ not needed for GG; resolve before SG-1000 |
| **Z80 CPU** | `z80.c` (Juergen Buchmueller, MAME 2000) | **"freeware for non-commercial purposes"**, retroactively changeable | ❌ **replace** |
| **SN76489 PSG** | `sn76496.c` (MAME-derived, header stripped) | unclear, old MAME | ❌ **replace** |
| YM2413 FM | `emu2413/` (Okazaki 2020) | MIT | ✅ but not needed (Japanese SMS FM unit only) |

**Replacements:**
- **Z80 → [superzazu/z80](https://github.com/superzazu/z80)** (MIT, C99,
  1.8k lines, passes zexdoc/zexall, IM 0/1/2 + NMI). Its per-access
  function-pointer callbacks are slower than walnut's inlined fetch; add the
  same kind of direct ROM page-table fast path (MIT allows it). Fallback:
  floooh/chips `z80.h` (zlib), the older *instruction-stepped* tag. The
  current version is cycle-stepped and much slower.
- **PSG → our own SN76489**: 3 tone channels + LFSR noise + the GG stereo
  register (port 0x06). Small, documented chip; writing it ourselves also gives
  `audio_drain` / turbo-window behaviour that matches the interface.
- Not chosen: redcode/Z80 (LGPL-3.0; fine legally but heavier than needed).

**Memory (good news):** pico-smsplus has already removed SMS Plus's big PC-era
buffers. The 64 KB priority table (`lut.h`) is `const` in flash and there is no
pattern cache, so the state is about 16 KB VRAM + 8 KB RAM + registers, with
cart RAM behind a pointer (→ PSRAM). Open question for the bench: does a
flash-resident `lut` cost speed here, where it shares the XIP cache with ROM
fetches?

- **Genesis Plus GX and PicoDrive are non-commercial.** They are excluded for a
  product being sold.
- Add every new component to NOTICE.md's table on the day it's vendored.

---

## 9. Phases

Every phase ends with a GBC regression pass: Shantae turbo ≈ 94 fps,
save/load state, battery save write-on-power-off, battery-die resume, Play
Cartridge, screenshot, CRT modes, BT audio.

**Phase 0: groundwork, GBC only, zero behaviour change.** This is the
"make the next core easy" phase. **DONE 2026-11-10** except saves (5b/5c),
moved to Phase 1. Each step was checked against the previous build: same
instructions function by function apart from inlining choices, and SRAM
unchanged except where noted.
1. ✅ `emu_core.h` (interface + front-end state) and `gb_core.h` (GB adapter).
   `gb.h` is back to walnut's own callbacks.
2. ✅ Input: one active-high `emu_btn` mask (`uint8_t`, `JOYPAD_*` bit order).
   Hotkeys, idle, tilt overlay and gestures use it; `set_input()` feeds the core.
3. ✅ Video: `emu_fb_line()` + `fb_publish_frame()` in gpu.h; GB palette
   conversion (`lcd_draw_line`) in gb_core.h; `gb_active` → `emu_active`;
   `EMU_FB_W/H` for front-end uses.
4. ✅ Audio: `audio_init / render / drain / extend_window / reset_window`.
   Frame: `frame_begin / run_frame / set_frame_skip`.
5. ✅ Paths (5a): system table in emu_core.h; `build_save_path()` and the
   last-exit backdrop use `emu_dir()`. No resume-record change needed: a ROM
   path's extension already says which system it is.
   ➡️ `.sav` + save states (5b/5c) **moved to Phase 1**: GB's format has
   GB-only parts (MBC3 clock tail, clock-only carts, Play Cartridge's folder
   override, `save_state_matches_sav`), so design the interface once SMS Plus
   gives a second real layout. GB saves stay on their proven path until then.
6. ✅ Linker overlay: `.game_code` (shared: ROM loader) + `.game_core_gb` +
   `.game_bss_gb`; core slices linked at a common address; `load_game_ram()`
   copies `g_core`'s slice. +24 B SRAM (veneer groups). HW-validated.
7. ✅ Menu: Color Palette gated on `g_emu_sys == EMU_SYS_GB`; Tilt D-Pad and
   the tilt overlay use `g_core->uses_motion()` (GB: MBC7). Per-core power
   profile moves to Phase 1 with the GG bench (§5).

**Phase 1: Game Gear bring-up.** Benchmark **PASSED 2026-11-10** (device,
340 MHz, Sonic Triple Trouble gameplay): emulated frame avg ~5.3 ms of the
16.7 ms budget (31%), worst 7.8 ms (a tile-cache overflow frame), uncapped
~188 fps (GBC: ~94). Triple Trouble drops ~18% of frames in busy stretches:
the game's own slowdown, confirmed by running MAME's Z80 on the same input
(17.4%, same wait loop and stretches). Battery save: 5.3 ms x 340/180 =
~10 ms per frame at 180 MHz, so GG can keep audio and every frame there.
Built: ext/smsplus (vendored), ext/z80 (ours, from superzazu), cores/gg (PSG,
glue), gg_bench.h, tools/gg_host (headless PC build: screenshots + WAV,
`--state-test`, `--turbo-test`). Fixed on the way: LSB_FIRST (byte-swapped
background tiles), PSG DC offset, 227 -> 228 cycles per line.

**Integrated 2026-11-10 (built, host-tested, NOT yet device-tested):**
- `g_core` is chosen per ROM (`emu_select_core`, main.c) from `g_emu_sys`,
  which `load_cart_rom_file()` sets from the extension; a core's RAM slice is
  copied in only when the core changes.
- `emu_core_t` gained `load_battery / save_battery / save_state / load_state`,
  `clock_sync` (GB RTC tick; NULL for GG) and `session_end`. GB's are the old
  sd.h functions; the in-game menu helpers, power-off, low battery and exit
  all go through them. The GB setup block in main.c is unchanged (in an else).
- gg_core.h: full adapter. Audio: turbo renders half-frames at double chip
  time so the buffer played every other frame holds both (continuous
  fast-forward); battery save stops PSG synthesis but keeps register writes.
  Saves: GG/Saves/<game>/save.sav (32 KB, only if the game used its cart RAM)
  and stateN.sta ('GGS1' header + a payload that refuses a mismatched build;
  derived state rebuilt on load). Host round-trip: bit-identical 300 frames.
- Tile cache placed in the region's GB-sized gaps while GG runs (463 tiles,
  no heap); cart RAM is heap, where a GB session's cart RAM would be.
- Picker: one list from root + GBC/ + GG/; backdrop follows the resume game.
- Archive: GG games archive to GG/Archive, restore to GG/ (done 2026-11-10).
- Not yet: SMS-mode GG games (needs Phase 3 video).
- **Decided 2026-11-10: Battery Saving keeps the DAC OFF for every core**, even
  one fast enough to keep sound -- cutting the audio rail is the point of the
  mode (it saves a lot of power). No per-core audio-on battery-save profile.
- ~~Decided 2026-11-10: staying with Game Gear for now.~~ Reversed the same
  day: Master System built on the native 320 mode (Phase 3a/3b below).
1. Licence audit (§8), then vendor the core under `ext/`.
2. `EMU_BENCH` headless run: frame cost at 340 MHz on the heaviest GG titles.
   Go/no-go point.
3. Video + input + audio (PSG with GG stereo, 738 samples/frame), then `.sav`,
   then states (designing the save interface against GB + GG, Phase 0 5b/5c),
   then turbo, then the power profile (§5).
3a. Move the core slice load (`load_game_ram`) to after the ROM is chosen,
   reloading when the system changes; set `g_emu_sys` from the ROM's
   extension; add `.game_core_gg` / `.game_bss_gg` + NOCROSSREFS.
4. Picker: `.gg` in `GG/`. Mapping: GG Start = START, GG 1 = B, GG 2 = A.
5. Test order: Sonic the Hedgehog first (go/no-go bench + first playable). Then
   the other Sonic titles (heavier scrolling), a battery-save game to test `.sav`
   (one of the RPGs, e.g. a Shining Force GG title; confirm it actually has SRAM),
   and a GG game that runs in SMS mode.

**Phase 2: GG polish.** GG games that run in SMS-mode (VDP 256×192, which real GG
hardware downscales), the GG battery-save profile (§5), launcher icon or a
"Games" system switcher.

**Phases 3a + 3b DONE 2026-11-10: HW-validated** (GBC + every UI unchanged on the
320 mode, Sonic SMS plays at 60 fps, Exit & Save / Resume on GG + SMS after the
`save_battery` LCD fix).
User un-held the Master System (and wants NES next), choosing the native
320-wide mode over downscaling SMS to 160×144.
- 3a: `NATIVE_320_OUTPUT` (settings.h, default 1; 0 = the old 160-wide mode,
  where SMS refuses to start). Mode 320 wide, xscale 1 for every app; core1's
  `render_scanline` doubles every 160-wide surface (game, UI, black) in an
  inline word loop. The PIO divider depends only on `clock_freq`, so pixel
  timing is unchanged; scanline buffers need 162 of their 180 words.
- 3b: **indexed frames** in gpu.h (`fb_idx_*`): 256-byte rows, byte =
  palette bank << 5 | colour, a 256-entry RGB565 LUT per frame (8 banks of
  32, the core moves to the next bank on a mid-frame palette change). Core1
  scales 5:4 across (`render_scanline_idx`, a b c d → a b c d d) and by the
  same ratio down, centred in the 288-line window (SMS 192 → 240, 224 → 280,
  NES 240 → 288). CRT scanlines for them are a fixed mask at the panel's line
  pitch, every other line DIMMED (`SMS_SCANLINE_DIM_PCT`, 50%; HW-approved) --
  black GB-style lines can't work at 1.25x, and alternating-parity black lines
  blurred to a flat dim on this panel (rejected). BFI/phosphor as on GB.
  **Zero extra RAM:** two buffers laid over the three idle GB framebuffers
  (buffer k = LUT + 178 rows in fb<k>, 90 more in half k of fb2), so the RGB
  buffers keep their addresses for the apps that alias/free them.
  `fb_idx_begin/end` switch modes with core1's acknowledgement (`fb_mode_seen`)
  and a black-out flag (`fb_blank`); `fb_idx_frame_begin` waits (bounded) for
  core1 to release the other buffer.
- SMS: `EMU_SYS_SMS`, folder `SMS/`, `.sms`; `sms_core` in gg_core.h shares the
  GG code slice and everything but input (PAUSE = START), the frame hand-off
  (`sms_line_out` → indexed frames) and session start (`gg_load(…, false)` +
  `fb_idx_begin`). The 224-line mode shows all 224 lines (render.c no longer
  crops to 212). Screenshots save the native 256×192/224 picture; the picker
  backdrop is scaled to 160 wide at its aspect and letterboxed. Picker scan,
  Archive and Photos know `.sms`.
- Host: tools/gg_host runs `.sms` (or `GG_HOST_FORCE_SMS=1`), writing the
  native frame and a `panelNNNNN.ppm` model of core1's 320×288 output. GG and
  forced-SMS state tests are bit-identical; Sonic the Hedgehog (SMS) checked on
  the host (picture, audio, states) and the device.

**NES DONE 2026-11-10: HW-validated** (user: "its perfect"; all five test games).
- Licence audit: InfoNES / pico-infonesPlus (GPLv2 in forks, "or later"
  unconfirmed) and nofrendo (GPLv2 / LGPL claims conflict) rejected; **agnes
  (MIT)** chosen and kept pristine in ext/agnes as the reference.
- cores/nes: 6502 + mappers (NROM, MMC1, UxROM, CNROM, MMC3) derived from
  agnes; scanline PPU, 2A03 APU (5 channels, box-filtered, catch-up on writes)
  and glue ours. ~8x faster than agnes on the host (~110 us/frame vs ~900;
  GG ratio suggests ~7 ms on the device -- to be measured, NES_TIMING).
- Picture: 256x224 (8 overscan lines cropped top/bottom) as indexed frames,
  5:4 -> 320x280; palette banks via the shared fb_idx_put_line (SMS uses it too).
- Host: 5 games correct; SMB3 matches agnes frame for frame over 2400 frames
  except 2 pixels at a mid-line MMC3 split and the left-8 backdrop (ours is the
  hardware behaviour); states bit-identical; audio clean; turbo seams clean.
- Memory: code slice 34 KB (GB 44.8), state 27.7 KB (GB 58.2) -- no growth.

**NES hardening 2026-11-11 (host-verified; NOT yet on HW).** Trigger: SMB3
froze on GAME OVER -> END (`$841D: LDA $2002 / BPL` with NMI on: the NMI was
always taken first and its handler's $2002 read ate the vblank flag).
- Test gate: `tools/nes_host/run_tests.sh` (~40 s): nestest against
  Nintendulator's log (8991 instructions, cycles included), 98 blargg protocol
  tests that must PASS (tests_pass.txt), 97 screen-only tests by picture hash
  (tests_screens.txt: old blargg, sprite hit, MMC3 IRQ, Holy Mapperel, MMC5),
  and a save/play/load/replay check on every game in NES/. Known failures with
  reasons: tests_known_fail.txt. ROMs in NES/tests (git-ignored, fetched:
  christopherpow/nes-test-roms + pinobatch/holy-mapperel 0.02). Baseline before
  this work: 41 protocol passes.
- CPU: every I/O access at its own cycle; all unofficial opcodes (cold, in
  flash); RMW writes old then new (MMC1 `INC $FFFF` reset); dummy reads on I/O;
  CLI / SEI / PLP interrupt latency; NMI one instruction late when enabled in
  vblank or raised in an instruction's last cycle.
- PPU: vblank set / sprite-0 / vblank clear are events a $2002 read (or a $2000
  write) inside the straddling instruction sees at its own dot, with the
  read-suppression race; odd-frame dot skip; open bus driven by reads; power-up
  palette; sprite evaluation (overflow) whenever rendering is on.
- APU: frame-counter IRQ on cycles 29828-29830, $4017 3/4-cycle delay, power /
  reset lead; the frame loop stops exactly on frame / DMC / FME-7 IRQs.
- Mappers: MMC1 ignores consecutive-cycle writes, SUROM 512 KB; MMC3 clocked
  by $2006 / $2007 A12 rises too, dot-exact (incl. the pre-render extra clock
  with BG at $1000). New: MMC5 (5; PRG/CHR modes, A/B sets, ExRAM modes, fill,
  scanline IRQ, multiplier; no split/sound), AxROM (7), MMC2 (9, Punch-Out!!),
  MMC4 (10), Color Dreams (11), BNROM/NINA-001 (34), GxROM (66), FME-7 (69, no
  5B sound), Camerica (71), TxSROM (118), UNROM-7408 (180), Namco 108 (206).
  Holy Mapperel: every supported board detected with correct sizes; remaining
  detail codes are WRAM-disable / MMC6 read-only, left out on purpose.
- Saves: nes_state_t unchanged (22872 bytes, _Static_assert) -- old states
  load; FME-7 / MMC5 append their registers (MMC5 + 16 KB of its 32 KB WRAM).
  .sav is chunked (nes_sram_chunk): MMC5 32 KB, everything else 8 KB as before.
- Memory: code slice 40.3 KB, state 44.5 KB -- both still under GB's, heap
  start unchanged. Host speed 109.6 us/frame (SMB3) vs 112.0 before.

**GG / SMS test gate 2026-11-14 (host-verified; NOT yet on HW).** The NES
gate's twin: `tools/gg_host/run_tests.sh` (~1.5 min; `--quick` skips the long
CPU runs). Test files in GG/tests (git-ignored; sources in
tools/gg_host/tests/README.md).
- Z80 alone (`tools/gg_host/z80_test.c`): prelim, ZEXDOC + ZEXALL under CP/M
  (all OK), Fuse's 1335 per-instruction tests (registers, T-states, memory;
  5 known harness-convention differences in fuse_known.txt).
- ZEXDOC + ZEXALL 0.20 as SMS ROMs through the whole console: PASS.
- Screen hashes (tests_screens.txt): FluBBa's VDPTEST pages, V counter, port,
  paging, SMS Test Suite, sound / palette tests. Known failures + reasons:
  tests_known_fail.txt (the VDP is line-based: H counter, IRQ dot timing).
- Every game: state replay, drawn-vs-skipped equivalence (`--skip-test`: the
  whole machine every 100 frames + audio), hang sweep.
- Stress, ASan + UBSan: every game and test ROM under random input with
  random save / load / reset / turbo / frame skip (`--fuzz`), plus random-byte
  ROMs in GG and SMS mode.
Fixed on the way: OTDR 5 T-states short per repeat; ED 4E/6E not IM 0; block
I/O flags; PSG DC blocker int32 overflow (a full-scale pop on a >32767 step;
Sonic Chaos does it); VDP data write loads the read buffer, first control byte
sets the low address; the line-IRQ flag leaked into status bit 6 (= sprite
overflow); no sprite overflow at all; zoomed sprites drew the wrong lower half;
collision / overflow were only computed on DRAWN lines, so frame skip (turbo,
battery save) and the Game Gear's off-window lines changed the emulation.
VDPTEST: data 14->18/18, sprite 12->15/19, misc 7/16 (unchanged). All three
games bit-identical to before over 4000 frames. GG code slice +288 B (tile
cache index + used flags still fit the code gap, 432 B spare);
render_sprite_flags lives in flash. Host tile cache = the device's 462.

**Phase 3a: native 320×288 output prototype (GBC only).** Switch the boot mode to
320 wide / `xscale = 1` and move the 2× doubling to core1. Pass condition: GBC and
every UI screen look identical, there are no white lines under the worst-case
loads in §6, and frame rate is unchanged. If it fails, the fallback is the
per-boot mode switch (reboot with a `__uninitialized_ram` launch record).

**Phase 3b: SMS + SG-1000.** Indexed framebuffers, double buffering, 5:4 scaler.
That infrastructure is what NES/PCE need too.

**Phase 4: next core, decided by data.** NES (largest library, reuses Phase 3)
or NGPC (fits the 160-wide pipeline, CPU unknown). Choose from Phase 1/3 bench
numbers and SRAM headroom.

---

## 10. Open questions

- Frame cost of SMS Plus on this board at 340 MHz (Phase 1 step 2).
- Does SMS Plus's renderer fit the overlay as-is, or does it need pico-smsplus's
  trimming?
- Does core1 have the headroom to pixel-double every line in software (Phase 3a)?
- Does double buffering add visible jitter for SMS/NES, or is the I2S pacing enough?

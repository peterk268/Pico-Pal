// Walnut-CGB emulator settings
#define ENABLE_LCD	1
#define ENABLE_RTC 0
#define ENABLE_SOUND	1
// Power-on chime: three gated sine tones (~139ms) fired with the homescreen
// reveal, from inside run_launcher() so the held-button quick-launches skip it.
// PCM table is inc/startup_chime.h; level knob is STARTUP_CHIME_GAIN_Q8 in
// audio.h. Costs ~12KB of flash when on, and no RAM -- it plays as ONE DMA
// transfer out of i2s_config.dma_buf, which main.c sizes to PCM_FRAME_COUNT at
// boot for exactly this reason. That is also why the chime's LENGTH is capped:
// audio.h static-asserts it fits, so a longer chime fails the build.
// This is the BUILD switch (0 compiles the table and the row out entirely). The
// user-facing on/off is g_startup_chime, a Settings-app-only toggle persisted in
// system.bin; the launcher checks it right before firing the chime.
#define ENABLE_STARTUP_SOUND 1

// Frames per audio DMA buffer for the MP3/alarm feeders -- and the ceiling on
// the power-on chime, which must fit one transfer. Defined here rather than in
// mp3.h because audio.h needs it and is included first (mp3.h defers to this).
#define PCM_FRAME_COUNT 6144 // 16384 takes too long to load next
#define ENABLE_SDCARD	1
#define ENABLE_ROM_SELECTOR	1
// Pretend the ROM picker has this many pages, so the page dots in the bottom
// separator can be seen at counts the card doesn't actually hold. LEFT/RIGHT
// then walk the dots through all of them (the ROM list still pages over the
// real files and just stops at its own end). 0 = off, use the real count.
// Worth a look at 2, 12 (the widest strip) and 13+ (the strip starts sliding).
#define ROM_PAGE_DOTS_TEST 0
// In-game "camera" screenshot: turn the device from portrait to landscape and
// press A within 1s. Transition-armed, one shot per turn (see imu.h).
#define ENABLE_CAMERA_GESTURE 1
#define ENABLE_SAVE_ON_POWER_OFF 1
#define ENABLE_AUTO_SAVE 0
#define ENABLE_BOOTROM 0

// ---------------------------------------------------------------------------
// Fast battery-save (.sav) auto-save — crash insurance during gameplay.
//
// Deliberately SEPARATE from ENABLE_AUTO_SAVE above: that one is the heavy
// periodic snapshot (.sav + full save state + 46KB exit screen, ~130KB, panel
// torn down). This one writes ONLY the 512B sectors of cart RAM the game
// actually changed, in place, with the display live and core1 still rendering.
// Both can be on at once; they don't share state.
//
// Trigger is the MBC RAM-enable gate closing (write of !=0x0A to 0000-1FFF
// after a write of 0x0A) — on real hardware games MUST disable cart RAM when
// they finish saving or the battery save corrupts on power-down, so that
// falling edge is the game telling us "the save is committed". Games that use
// SRAM as scratch RAM (leaving the gate open and scribbling) never produce the
// edge, so they don't trigger a flush; the quiesce/stale timers below are the
// fallback that eventually persists them anyway.
#define ENABLE_SRAM_AUTOSAVE 0
// How often the dirty bit is sampled, in frames. SameBoy uses 15 (~0.25s at
// 60fps) and detects "the game stopped writing" across two of these windows.
#define SRAM_AUTOSAVE_SAMPLE_FRAMES 15
// Floor between flushes. Measured on hardware, a flush costs 26-82ms almost
// regardless of payload, so this is the knob that decides how often you can
// drop a frame. Desktop emulators need no such limit — mGBA mmaps the file and
// RetroArch writes on a background thread; ours blocks the emulation loop.
#define SRAM_AUTOSAVE_MIN_GAP_MS   30000
// Hard ceiling: flush even if the game never stops writing, and the ONLY
// trigger for a game that keeps changing its save data continuously (Super
// Mario Land 2 does — measured, every flush there fires as "stale"). This is
// the real bound on "how much can a crash cost me", and it is also exactly how
// often such a game drops a frame, so it is the annoyance/insurance dial:
//   60000  = lose at most 1 min, hitch every 1 min
//   300000 = lose at most 5 min, hitch every 5 min  (default: still nothing
//            like the hour you were worried about, 5x fewer interruptions)
// Well-behaved games that go quiet after saving never reach this at all — they
// flush within ~0.5s of the save via the writes-stopped edge.
#define SRAM_AUTOSAVE_MAX_STALE_MS 300000
// Print per-flush timing + sector count (use to tune the budget on hardware).
#define SRAM_AUTOSAVE_DEBUG 0
// Escape hatch: 1 restores the classic shutdown_lcd/start_lcd teardown around
// the flush (panel blanks for the write). Only needed if running SD with the
// video engine live turns out to glitch scanout after all — the flush is short
// and the render path is SRAM-resident, but this is the untested part.
#define SRAM_AUTOSAVE_LCD_TEARDOWN 0
// MBC3 cartridge clock (docs/cart-dumping.md §7.3.1). The 48-byte RTC tail is
// always read and written — that is a plain round-trip fix, and without it a
// save imported from a desktop emulator or dumped off a real cartridge loses
// its clock the first time this console saves.
//
// This flag controls only the SECOND half: whether loading a save also adds the
// real time that passed while the console was off, the way the clock in a real
// cartridge keeps running. That is what makes Pokémon Gold/Silver/Crystal daily
// events work across a power cycle. It is applied FORWARD ONLY and only when
// both the console RTC and the save's timestamp are known — those games punish
// a clock that moves backwards, so an unset RTC skips the correction rather
// than guessing. 0 restores the clock exactly as saved (frozen while off).
#define GB_RTC_APPLY_ELAPSED 1
// Which physical board this build targets. BOARD_REV_6 is the master switch,
// BOARD_V6_MOCKUP picks the bench mockup vs the real v6 under it, and every
// other board flag (ENABLE_ESP, BOARD_HAS_ACCESSORY, BOARD_HAS_OTG, ...) is
// derived from those two — see board_rev.h, which is also included by
// settings_esp_link.h so the esp_link.c translation unit gets the same answers.
// Set them there (or -DBOARD_REV_6=1 / -DBOARD_V6_MOCKUP=0); do not redefine
// the derived flags here, or the two translation units will disagree.
#include "board_rev.h"

// ENABLE_ESP is the single master for the ESP32 co-processor: the link feature
// (esp_link.c) only exists on this board, so turn it on with the board. Must be
// set BEFORE settings_esp_link.h so its #ifndef default (0) doesn't win.
#if ENABLE_ESP
#define ESP_LINK_ENABLE 1
#endif
#include "settings_esp_link.h"
#define WALNUT_GB_HIGH_LCD_ACCURACY 0
#define WALNUT_FULL_GBC_SUPPORT 1
// Place hot emulation functions in SRAM to avoid XIP flash cache misses.
// They go in the game-only RAM region (linker_custom.ld), NOT the always-copied
// .time_critical: crt0 leaves it alone, the games path copies it in
// (load_game_ram in main.c) and every other app gets the RAM as heap instead.
// Anything tagged this way must be reachable ONLY from the games loop.
//   PGB_HOT            the GB core's own slice (.game_core_gb), overlaid with
//                      every other core's -- only the running core's is loaded.
//   GAME_RAM_FUNC(fn)  SHARED games-path code (.game_code), e.g. the ROM loader,
//                      which every core uses and which runs before the core is known.
#define PGB_HOT __attribute__((hot, section(".game_core_gb.walnut_cgb")))
#define GAME_RAM_FUNC(name) __attribute__((section(".game_code." #name))) name
/* Use DMA for all drawing to LCD. Benefits aren't fully realised at the moment
 * due to busy loops waiting for DMA completion. */
#define USE_DMA		0

/**
 * Reducing VSYNC calculation to lower multiple.
 * When setting a clock IRQ to DMG_CLOCK_FREQ_REDUCED, count to
 * SCREEN_REFRESH_CYCLES_REDUCED to obtain the time required each VSYNC.
 * DMG_CLOCK_FREQ_REDUCED = 2^18, and SCREEN_REFRESH_CYCLES_REDUCED = 4389.
 * Currently unused.
 */
#define VSYNC_REDUCTION_FACTOR 16u
#define SCREEN_REFRESH_CYCLES_REDUCED (SCREEN_REFRESH_CYCLES/VSYNC_REDUCTION_FACTOR)
#define DMG_CLOCK_FREQ_REDUCED (DMG_CLOCK_FREQ/VSYNC_REDUCTION_FACTOR)

#define GBC_MAIN_APP 0

// Service the scanvideo PIO/DMA scanline feed IRQ on CORE1 instead of CORE0.
// The feed IRQ defaults to whichever core ran scanvideo_setup()/timing_enable()
// (core0). core0 does heavy XIP/PSRAM bursts (ROM load, PNG inflate, playlist
// qsort) and a Cortex-M33 can't take an IRQ until the in-flight load retires, so
// those bursts stall the feed past the scanline deadline -> DMA underrun -> white
// glitch line. core1 only ever touches the SRAM framebuffer, so owning the feed IRQ
// there keeps the scanout glitch-free while core0 hammers PSRAM (enables a live
// loading screen, no display teardown for SD ops).
// REQUIRES the matching peterk268/pico-extras change: scanvideo_feed_irq_enable()
// + the NVIC-management guard in scanvideo_timing_enable(). Keep 0 until the fork
// is updated and re-fetched.
#define SCANVIDEO_FEED_IRQ_ON_CORE1 1

#define DISPLAY_SCALE 2
// Native 320-wide output (roadmap Phase 3a). 1: the DPI mode is 320 pixels wide
// with xscale 1 for EVERY app, and core1 doubles the 160-wide game frame / UI
// surface itself (render_scanline) -- the same picture the PIO's xscale 2 gives,
// but the scan-out can now also show frames wider than 160 (Master System, NES:
// 8-bit indexed frames scaled 5:4 by core1, gpu.h "INDEXED FRAMES"). Costs core1
// ~1k cycles per line and doubles the scanline DMA (320 -> 640 B per line).
// 0: the old 160-wide mode (no SMS / NES picture: their sessions refuse to start).
#ifndef NATIVE_320_OUTPUT
#define NATIVE_320_OUTPUT 1
#endif
// Native 320x288 screens: the screen draws a full 320x288 LVGL surface that
// core1 scans out 1:1 (gpu.h "HI-RES UI SURFACE"), so pictures -- a GBA/NES
// screenshot is 240x160 / 256x240 -- show at their real detail instead of
// squeezed into 160x144. The layout is the old one at exactly 2x, and the text
// is the SAME 10px face with every pixel doubled (ui_font_10x2 in gpu.h), so it
// looks exactly as it did. No extra SRAM: the surface is laid over the three GB
// framebuffers + lvgl_fb (4 x 72 rows) and lv_buf1 is its 72-row draw buffer.
// Every other screen stays 160x144. Both need NATIVE_320_OUTPUT.
//
// HOME_HIRES: the home screen. 0 (default): 160x144 as always, and wallpapers
//   stay <=160x144 (46KB) so boot reads them as fast as before. 1: 320x288 --
//   tried 2026-11-27 and turned off for the boot time it added (+20-80 ms: a
//   wallpaper up to 184KB, enlarged, and a 4x first frame).
// PHOTOS_HIRES: the Photos app. 1 (default): pictures at 320x288.
#ifndef HOME_HIRES
#define HOME_HIRES 0
#endif
#ifndef PHOTOS_HIRES
#define PHOTOS_HIRES 1
#endif
// The surface machinery itself: built when any screen uses it.
#define UI_HIRES (HOME_HIRES || PHOTOS_HIRES)
#if UI_HIRES && !NATIVE_320_OUTPUT
#error "HOME_HIRES / PHOTOS_HIRES need NATIVE_320_OUTPUT (the 320-wide scan-out)"
#endif
// CRT scanlines for indexed frames (Master System, scaled 1.25x down the panel).
// GB-style scanlines (black every other line) need exact 2x vertical: at 1.25x
// a game line is only 1.25 panel lines tall, too fine to carry a lit + dark
// line, and blacking lines would delete game lines. So indexed frames get a
// fixed MASK at the panel's own line pitch (the same pitch as the GB scanlines):
// every other panel line is drawn DIMMED to this percentage instead of black.
// Flat areas get even lines and nothing is lost; thin horizontal detail can
// pulse slightly while scrolling. 0 = SMS ignores Scanlines (Both = BFI only).
// (Tried and rejected 2026-11-10: black lines alternating parity every refresh
// -- the panel's ~30 ms LC response blurred them into a flat, dimmer picture.)
#ifndef SMS_SCANLINE_DIM_PCT
#define SMS_SCANLINE_DIM_PCT 50
#endif
#define USE_IPS_LCD 1
#define ENABLE_FRAME_DEBUGGING 0
#define ENABLE_FPS_MONITORING 1
// Game Gear core benchmark (gg_bench.h, roadmap Phase 1 go/no-go): with 1,
// holding RIGHT at power-on plays the first GG/*.gg and prints frame timing
// every 5 s. Debug only -- back to 0 once the numbers are in.
#ifndef GG_BENCH
#define GG_BENCH 0
#endif
// Emerald benchmark (gba_bench.h, docs/gba-emerald.md section 11): with 1,
// holding LEFT at power-on puts the recompiled image in the flash slot and
// GBA/*.gba into PSRAM/flash, then plays the game outside the games loop and
// prints frame timing every 5 s. Writes flash from 4.75 MB up. Debug only --
// 0 in normal builds.
#ifndef GBA_BENCH
#define GBA_BENCH 1
#endif
// Pokemon Emerald (US) in the games loop (gba_core.h, docs/gba-emerald.md
// §17): .gba files in GBA/ show in the ROM picker. The first launch
// translates the recompiled image from the ROM (§18) and writes it, and the
// ROM chunks PSRAM can't hold, to flash from 4.75 MB up. The recipe it
// needs is cores/gba/emerald_usa.recipe (committed). Follows GBA_BENCH
// until GBA ships.
#ifndef ENABLE_GBA
#define ENABLE_GBA GBA_BENCH
#endif
// GBA taller picture (docs/gba-emerald.md §19-21): 1 = 240x216 on the
// overworld, the player centred (gba_emerald.h gba_em_tall), with the game's
// culling patches (gba_em_patches) in the translated image and the ROM. 0 =
// the GBA's 160 lines everywhere, letterboxed, the game unpatched (a change
// retranslates the image once: its key includes the patches).
#ifndef GBA_TALL_VIEW
#define GBA_TALL_VIEW 1
#endif
// GBA image check (gba_load.h): 1 translates the image again at every
// launch, even when the slot already holds this firmware's; an identical
// image rewrites 0 sectors (the log line says). Debug only -- 0 normally.
#ifndef GBA_RETRANSLATE
#define GBA_RETRANSLATE 0
#endif
// GBA setup screen (gba_core.h, docs/gba-emerald.md §18): a launch that
// translates the image or copies the ROM into flash shows "Setting up
// Emerald" with a bar, lit while flash is written. 0 = the old dark load.
#ifndef GBA_SETUP_SCREEN
#define GBA_SETUP_SCREEN 1
#endif
// Setup screen test (gba_load.h): 1 erases 64 sectors (256 KB) of the image
// at every launch, so the setup screen comes up and really rewrites them
// with the panel lit (an identical image otherwise rewrites nothing). 2
// erases the image's header and the ROM's tag and rewrites every sector of
// both, even unchanged ones: the time of a full rewrite (a new image
// format), every launch. Debug only -- 0 normally.
#ifndef GBA_SETUP_TEST
#define GBA_SETUP_TEST 0
#endif
// GBA timing (gba_core.h): 1 prints the frames shown, late and not drawn, the
// emulated-frame time and the sound's underruns every 5 s while Emerald runs
// in the games loop. Debug only; follows GBA_BENCH.
#ifndef GBA_TIMING
#define GBA_TIMING GBA_BENCH
#endif
// NES frame timing (nes_core.h): 1 prints the emulated-frame time, avg and max
// in us out of the 16 735 us a frame has, every 300 frames while a NES game
// runs. Debug only; 0 in normal builds.
#ifndef NES_TIMING
#define NES_TIMING 0
#endif
// Battery-save exit audio diagnostic (audio.h audio_path_dump): one line per
// snapshot of the whole output path when leaving Battery Saving (at once,
// +0.3 s, +1.5 s). ON while chasing "audio didn't come back until toggled
// again" -- back to 0 once it's found.
#ifndef AUDIO_EXIT_DIAG
#define AUDIO_EXIT_DIAG 0
#endif
/* Log LCD ON/OFF transitions and draw_line call counts to serial.
 * Useful for diagnosing black screen issues (e.g. with GB Studio games). */
#define DEBUG_LCD_STATE 0
// Log VRAM writes, DMA register setup, KEY1/STOP (double-speed), and MBC5 PC on bank writes.
#define DEBUG_VRAM_DMA 0

// BFI strobe frequency. Must be 120 or 240 (must divide evenly into 120fps).
// 120Hz = 1 cycle/frame (160 scanlines/phase), 240Hz = 2 cycles/frame (80 scanlines/phase).
// 144Hz causes per-frame brightness variation (1.2 cycles/frame) and is not supported.
#define BFI_HZ 240
// Set to 1 to expose the Phosphor CRT mode in the menu.
// Phosphor requires interpolated sub-frames to look authentic; on 60fps content it
// just dims the same frame repeatedly and looks worse than hard BFI.
#define ENABLE_CRT_PHOSPHOR 0

// Set to 1 for vanilla audio: PRB 11, 256×Fs MCLK, no DSP features.
// Set to 0 for full DSP: PRB 25, 384×Fs MCLK, DRC, EQ, 3D.
#define VANILLA_AUDIO 0

#if VANILLA_AUDIO
#define ENABLE_EQ  0
#define ENABLE_DRC 0
#else
#define ENABLE_EQ  1
#define ENABLE_DRC 1
#endif

// Set to 1 to printf a readback of the DAC coefficient RAM state after every
// apply_eq_preset(): page 8 reg 1 (adaptive D2 / in-use buffer D1 / switch D0)
// plus the first coeff bytes written vs read back. Diagnoses why an EQ preset
// is inaudible: adaptive mode not enabled, writes not landing, or the buffer
// switch never occurring (D1 should alternate on successive EQ changes).
// (The 2026-07-10 "Bass+/Treble+ = flat" bug turned out to be none of these:
// PRB 25 routes biquad A to the 3D difference path, see DAC_L_EQ_BASE in audio.h.)
#define EQ_DEBUG_READBACK 0

// Set to 1 to printf the achieved I2S sample rate at the start of every song
// (i2s_debug_print_clocks): reads the LIVE PIO divider register and prints sys clock,
// int+frac divisor, whether it's FRACTIONAL, and the pitch error vs the target rate.
// Use it to verify a clock/divider change on real hardware. See I2S_INTEGER_LOCKED_CLOCKS
// in ext/i2s/i2s.c (fractional@340MHz gives ±0.005% at both rates, HW-validated 2026-07-11).
#define I2S_PRINT_CLOCK_ON_PLAY 0

// Inline-remote (TRRS headset) buttons — MUSIC ONLY. Needs the jack's mic
// contact wired to the DAC's VOL/MICDET pin (11) with MICBIAS (pin 12) on the
// same node; setup_dac() powers MICBIAS and arms the detect block. The DAC only
// reports "a button was pressed" (P0 R44 D5), so which key it was is resolved by
// briefly handing volume control to the pin and reading the 7-bit SAR — see
// hs_button_poll() in audio.h for why that costs a ~2ms DAC mute per press.
#define ENABLE_HEADSET_BUTTONS 1

// Set to 1 to printf the raw 7-bit SAR value for every headset button press
// ("[HS] sar=NN"). Use it to calibrate HS_SAR_* windows in audio.h: click each
// key several times and take the range averages. Also prints presses that fall
// outside every window, which is how you spot the wrong polarity (see the
// HS_SAR_* comment block) or a remote whose keys the DAC never flags at all.
#define HS_BUTTON_DEBUG 0

// What a solo SELECT does in the music player (combos are unaffected either way).
//   1 = tap opens the music menu, hold (SELECT_HOLD_JUMP_MS in mp3.h) jumps the
//       list back to the playing track. Repeat mode is edited from the menu's
//       "Repeat" row, which is where a once-a-year setting belongs.
//   0 = the original mapping: a tap cycles repeat OFF -> ONE -> INFINITE, and
//       the menu is reachable only via SELECT+START or the twist-flick gesture.
// The Settings app's Hotkeys screen follows this flag.
#define MP3_SELECT_OPENS_MENU 1

// Set to 1 to enable the music SELECT+A hotkey that swaps the DAC processing
// block (PRB 25/11 <-> PRB 1) for a live EQ-on/off A/B comparison. When 0 the
// combo does nothing and the row is hidden from the Settings app hotkeys list.
#define ENABLE_EQ_BLOCK_AB_HOTKEY 0

// 1 = 32-bit I2S word length (full-precision FLAC/24-bit WAV, ~+74KB SRAM)
// 0 = 16-bit I2S (legacy path)
// NOTE: This is mirrored as a compile definition in CMakeLists.txt so that
// i2s.h/c can see it without including settings.h. Keep both in sync.
#ifndef USE_I2S_32BIT
#define USE_I2S_32BIT 1
#endif

// 32-bit audio only: where the PCM decode double-buffer lives.
// 0 = SRAM-first (plain malloc; spills to PSRAM only if SRAM can't fit it). The
//     I2S DMA then reads SRAM, so it never contends on the QMI bus -> no white
//     scanline glitch. This is the default.
// 1 = force the PCM buffers into PSRAM (psram_malloc). Frees ~96KB SRAM but the
//     I2S DMA reads PSRAM directly, reintroducing the subtle white-line glitch
//     (mitigated but not eliminated by the scanline-DMA priority bump). Only
//     needed if a future codec/feature genuinely needs that SRAM back.
#ifndef PCM_FORCE_PSRAM
#define PCM_FORCE_PSRAM 0
#endif

// Game (GBC) audio: where gb_stream_int32 (~5.8KB widened int32 APU buffer) lives.
// UNLIKE music's PCM_FORCE_PSRAM, this costs NO glitch either way — the game's
// realtime DMA reads the SRAM dma_buf regardless (copy path). PSRAM just adds a
// pointless round-trip (widen into PSRAM, then i2s_dma_write copies it back to the
// SRAM dma_buf) whose QMI traffic competes with ROM-in-PSRAM fetches.
// 0 = SRAM (default; both copies SRAM-fast, ~5.8KB off the game's ~19KB headroom).
// 1 = PSRAM escape hatch — reclaim ~5.8KB SRAM if gameplay ever runs tight.
// SRAM-reclaim escape hatches, tightest apps first: PCM_FORCE_PSRAM (music, +96KB
// but re-glitches) and GB_AUDIO_FORCE_PSRAM (game, +5.8KB, no downside but a round-trip).
#ifndef GB_AUDIO_FORCE_PSRAM
#define GB_AUDIO_FORCE_PSRAM 0
#endif

// Alarm audio: where the alarm wake-sound + sleep-sound PCM buffer (pcm_buf,
// ~48KB) lives. Like the game, the alarm feeds via the copy path (i2s_dma_write
// into the SRAM dma_buf), so the realtime DMA reads SRAM either way (no white
// lines) — but with pcm_buf in PSRAM the 48KB PSRAM->SRAM copy is the SAME copy
// that crackled 32-bit music before it went direct, so SRAM is the clean default.
// 0 = SRAM (default; copy is SRAM->SRAM, no crackle; ~48KB during the alarm app).
// 1 = PSRAM escape hatch — reclaim ~48KB SRAM if the alarm app ever runs tight.
#ifndef ALARM_AUDIO_FORCE_PSRAM
#define ALARM_AUDIO_FORCE_PSRAM 0
#endif

// dr_mp3 SD read buffer (s_drmp3_pdata, mp3.h) — MP3 tracks only; freed up front
// for WAV/FLAC/M4A (mp3_play_single_track), so this SRAM is MP3-path-only.
//
// Held at upstream 64 KB CAP / 16 KB MIN. We tried 16/4 (2026-07-25) to reclaim
// 48 KB and REVERTED it: audio was fine, including 320 kbps on hardware, but the
// UI stuttered noticeably more often. dr_mp3 refills when dataSize < MIN, reading
// (CAP - dataSize), so CAP-MIN is the working window and sets the refill interval:
//   64/16 -> 48 KB window, one ~24 ms read every ~3 s @128 kbps
//   16/4  -> 12 KB window, one  ~6 ms read every ~750 ms
// Same total blocking, 4x the frequency — and rare-but-larger hitches are visibly
// better than frequent small ones here. The read blocks the UI because decode runs
// on core0 inside the playback loop; core1 is busy with scanvideo, so there is no
// cheap place to move SD I/O to. Read frequency and buffer size are the SAME knob
// in opposite directions, so this is a perceptual tradeoff, not a bug to fix.
//
// 2026-07-31: MOVED TO THE 32/8 MIDDLE GROUND the note below predicted, and for
// exactly the reason it anticipated -- MP3-path SRAM. At 64 KB this buffer could
// no longer be placed: by the time it is asked for, pcmA (48 KB) and s_mp3_state
// (32 KB) have taken the music heap's one big run down to a 55 KB largest hole,
// so a 64 KB request spilled to PSRAM on every MP3 track (observed as
// "realloc(65536) spilled to PSRAM", pData:1110BF04). 32 KB fits that hole with
// room to spare. Note the tradeoff direction is NOT the usual one here: total
// bytes read is unchanged, so halving the window halves the per-refill BLOCKING
// TIME (~24 ms -> ~12 ms) while doubling the frequency, and the max-decode
// number is a per-buffer peak -- the spike should get smaller, not bigger.
// Ratio is held at 1:4, same as 64/16. If the UI hitch regresses, go back to
// 64/16 and reclaim the SRAM elsewhere instead (the 12.6 KB of AAC trig tables
// pinned in .time_critical.data by ext/aac/trigtabs.c is the next candidate).
// A previous 16/4 attempt WAS worse -- that is 4x the read frequency and a
// 12 KB window; do not read this change as license to shrink further.
//
// Constraints if these are ever changed (from inc/dr_mp3.h) — BOTH must move
// together, since shrinking CAP alone makes dataSize < MIN true on every call,
// turning this into a memmove + ~400-byte read per MP3 frame:
//   - CAP needs one frame + 4 B, else drmp3d_match_frame() fails and re-reads.
//     Worst case frame is 1441 B (320 kbps @ 32 kHz).
//   - CAP must clear DRMP3_MAX_FREE_FORMAT_FRAME_SIZE (2304 B), or the realloc grow
//     path (dr_mp3.h ~2833) fires on ordinary files and churns s_drmp3_pdata —
//     exactly the fragmentation this pinned buffer exists to prevent.
//   - the 10-frame sync match (10 × 1441 = 14.4 KB) is where upstream's "16 K"
//     comes from; it degrades gracefully (returns nmatch > 0 when the buffer runs
//     short) and only matters at initial sync / resync, not steady state.
// Bandwidth is never the limit: 40 KB/s at 320 kbps vs ~2 MB/s at 24 MHz SPI.
#ifndef DRMP3_DATA_CHUNK_SIZE
#define DRMP3_DATA_CHUNK_SIZE      (32 * 1024)
#endif
#ifndef DRMP3_MIN_DATA_CHUNK_SIZE
#define DRMP3_MIN_DATA_CHUNK_SIZE  (8 * 1024)
#endif

// Max bytes per single f_read on the MP3 path (mp3_fatfs_read, mp3.h). 0 = off.
//
// Decouples read SIZE from buffer size. dr_mp3 otherwise asks for the whole free
// tail of pData (~48 KB = one ~24 ms blocking read on core0's playback loop).
// The other three codecs read 4 KB at a time and never hitch the UI despite doing
// 10-30x MORE reads and up to 8x more bytes/sec (WAV: 43 reads/s, 176 KB/s vs
// MP3's 0.33 reads/s, 16 KB/s) — so per-read size, not frequency or throughput,
// is what the UI feels. 4 KB matches dr_wav's conv buf and dr_flac's cacheL2.
//
// Safe: only a ZERO return means EOF to dr_mp3 (drmp3__on_read_clamped); a short
// non-zero read leaves dataSize below MIN and it simply refills on the next frame.
// Costs one extra memmove per refill (<=MIN bytes of SRAM, a few us) — negligible.
//
// TESTED 2026-07-25 AND DISABLED (kept as a knob; do not re-enable blindly).
// At 4 KB with 64/16 this made the UI hitch MORE frequent, not less — hitch rate
// tracked read COUNT (0.33 -> 1.3 -> ~4 per sec across 64/16, 16/4, and this),
// so per-read size is not the mechanism. But raw read count isn't either, or WAV
// (43 reads/s) would be unwatchable. Leading hypothesis is now VARIANCE: WAV reads
// in every decode call (uniform per-buffer cost) while MP3 reads in only some
// (spiky). Unconfirmed — measure before acting on it.
#ifndef MP3_READ_CLAMP_BYTES
#define MP3_READ_CLAMP_BYTES       0
#endif

// DIAGNOSTIC, OFF BY DEFAULT — 1 = split each music decode into SD I/O vs decoder
// CPU and print a windowed summary (mp3.h). Added 2026-07-25 while chasing the MP3
// UI hitch; kept (not deleted) because that investigation is PARKED, not closed —
// MP3 peaks at 68 ms of a 70 ms budget vs WAV's 30 ms, so the real fix is UI update
// scheduling, and this is the tool for that work when it happens.
// The summary printf itself blocks UART for a few ms, so turn it OFF for normal use
// and never judge smoothness while it's on — read the numbers only.
#ifndef MP3_IO_PROFILE
#define MP3_IO_PROFILE         0
#endif
#ifndef MP3_IO_PROFILE_WINDOW
#define MP3_IO_PROFILE_WINDOW  16   // decodes per summary line (~2.2 s @44.1 kHz)
#endif

// DIAGNOSTIC, OFF BY DEFAULT — 1 = measure how long ONE controls+LVGL pass
// actually takes, which is the number that should size the music UI reserve.
//
// The reserve (MP3_UI_RESERVE_US below) is checked BEFORE the controls block and
// skips it when less than that remains before the next I2S DMA deadline. What it
// has to cover is NOT decode -- decode runs earlier in the same iteration, and
// once fill_ready is set the next decode cannot start until the DMA rotates, so
// a late UI pass never delays one. It has to cover the time the loop spends away
// from the DMA write, i.e. exactly one controls+LVGL pass. Nobody had measured
// that; 70 ms was a conservative guess from when decode itself was 63-86 ms.
//
// Measured span is "gate passed" -> "back at the top of the playback loop", so a
// continue/goto anywhere in the iteration is still accounted for. lv_timer_handler()
// is timed separately because it is the expensive and variable half -- if the max
// is dominated by LVGL the fix is UI scheduling, if it is the button/IOX half the
// fix is elsewhere.
//
// Read pass max, add margin, set MP3_UI_RESERVE_US to that. The summary printf
// blocks UART for a few ms, so never judge smoothness while this is on.
#ifndef MP3_UI_PASS_PROFILE
#define MP3_UI_PASS_PROFILE   0
#endif
#ifndef MP3_UI_PASS_PROFILE_WINDOW
#define MP3_UI_PASS_PROFILE_WINDOW 64  // UI passes per summary line (~2 s)
#endif

// Reserve, in microseconds, kept free before each I2S DMA deadline for one
// controls+LVGL pass (mp3.h playback loop). Larger = safer audio, choppier UI.
//
// 70 ms -> 50 ms on 2026-07-31, backed by measurement rather than the original
// guess. What this has to cover is ONE controls+LVGL pass -- NOT decode, which
// runs earlier in the same iteration and, once fill_ready is set, cannot be
// delayed by a late UI pass. MP3_UI_PASS_PROFILE measured that pass at a 52 ms
// worst case, which the track-list row recycling in draw_track_list() (mp3.h)
// then cut to ~32 ms by turning a full teardown/rebuild per scroll step into
// nine lv_label_set_text() calls. 50 ms leaves ~18 ms of margin over that.
//
// The UI window per buffer is (PCM_FRAME_COUNT / rate) - this, and decode is
// spent out of that window first:
//     48.0 kHz -> 128.0 ms period -> 78 ms window (was 58 at 70 ms)
//     44.1 kHz -> 139.3 ms period -> 89 ms window (was 69 at 70 ms)
// On a codec whose decode exceeds the window there are ZERO UI passes on that
// buffer. 24-bit FLAC (~78 ms decode) was exactly that case at 70 ms; at 50 ms
// it clears the bar by ~11 ms and gets about one pass, so it stays the worst
// screen to scroll on and always will -- it simply eats most of its own period.
//
// NOTE this is a UI knob, not an audio one: audio only breaks if decode exceeds
// the whole PERIOD (78 vs 139 ms = 61 ms of real margin), so lowering it trades
// UI smoothness against nothing but the risk of overrunning a single pass.
// Re-measure with MP3_UI_PASS_PROFILE before going lower -- do not guess.
#ifndef MP3_UI_RESERVE_US
#define MP3_UI_RESERVE_US  (50 * 1000)
#endif

// How far short of the next I2S DMA hand-off the Music loop's BT service must
// be back (mp3_audio_pump): its UART round trips are capped at that deadline.
// Covers the rest of the pass before the hand-off check, generously. Must
// stay well under MP3_UI_RESERVE_US, which is what admits the service at all.
#ifndef MP3_BT_SERVICE_MARGIN_US
#define MP3_BT_SERVICE_MARGIN_US  (10 * 1000)
#endif

// 1 = link dr_mp3's DSP inner cluster (drmp3d_synth, synth_pair, L3_imdct36,
// L3_imdct12, L3_dct3_9 — tagged DRMP3_HOT in inc/dr_mp3.h) into SRAM instead of
// running it from XIP flash. PLACEMENT ONLY: the float path is untouched and the
// decoded output is bit-identical — this exists because we keep dr_mp3 precisely
// FOR its floating-point accuracy, so every speedup has to be numerically free.
//
// Why it should help: that cluster is a tight FMA loop (drmp3d_synth alone is 64x
// vfma.f32 + 64x vadd.f32 + 83x vldr) and upstream dr_mp3 has ZERO
// __not_in_flash_func, so today every decode also streams instructions over the
// flash bus that the SD card and PSRAM are contending for. Same reasoning as
// PGB_HOT for the emulator and the .time_critical scanout path in gpu.h.
//
// COST: unlike the malloc'd s_drmp3_pdata (MP3-only, freed for other codecs),
// SRAM-resident CODE is linked in permanently at boot and comes off EVERY app's
// free heap. ~3.8KB against measured headroom: MP3 ~47KB, GBC ~23KB, ALAC ~13KB
// (the floor — watch that one). Tagging also perturbs inlining, so the real size
// shifts. Set to 0 to put it back in flash if the SRAM is ever needed elsewhere.
//
// MEASURED ON HARDWARE 2026-07-28 — same track (Take on Me.mp3, 48kHz), same
// build otherwise, cpu-only decodes (no 48KB refill read in either sample):
//     flash-resident cluster:  52981 -> 62953 us
//     SRAM-resident cluster:   39779 -> 39956 us      ~= 36% faster
// Free heap confirms the cost is exactly what the map said: 333504 -> 329648 B
// (3856 B). Peter's verdict on feel: "pretty incredible". Worth every byte.
#ifndef MP3_DECODER_HOT_IN_SRAM
#define MP3_DECODER_HOT_IN_SRAM 0
#endif
#if MP3_DECODER_HOT_IN_SRAM
#define DRMP3_HOT __attribute__((section(".time_critical.drmp3")))
#else
#define DRMP3_HOT
#endif

// 1 = print SRAM/PSRAM heap usage on every battery-timer tick (debug). The
// TLSF allocator wraps malloc/free, so these numbers cover all dynamic memory.
#define PRINT_MEM_STATS 0

#define SKIP_FRAMES 0
// Its not stable unfortunately.. processor ain't fast enough.. yet. I might overclock more
#define ENABLE_120FPS_FASTFORWARD 0
#define UNDERCLOCK_CPU_IN_NORMAL_EMULATION 0
#define SKIP_AUDIO_FRAMES_IN_FRAME_SKIP 1
#define FPS_LIMITER_ENABLED 1

#define ENABLE_BAT_MONITORING 1
// Extreme battery save: shuts off audio amp, stops audio processing, kills button LEDs,
// and fixes LED PWM clkdiv for the 180MHz underclock instead of stepping LCD brightness.
#define ENABLE_EXTREME_BATTERY_SAVE 1
// Power-save GRAM self-refresh hold: at 180MHz the DPI refresh halves to ~60Hz and
// CAN flicker. Latching the panel onto its internal-oscillator GRAM self-refresh
// (DM=0) hides that, but because the glass read is async to the ~60Hz GRAM writes it
// trades the flicker for visible scroll tearing. Kept OFF by default (tearing was
// worse than the flicker in practice); flip to 1 to re-enable if a panel/clock combo
// ever brings the flicker back. See lcd_hold_from_gram() in gpu.h.
#define ENABLE_POWERSAVE_GRAM_HOLD 0
#define BAT_IMMEDIATE_CHECK 1
#define BATTERY_TIMER_INTERVAL_MS 10000
#define BAT_MONITOR_DEBUG 0
// 1: hold SELECT through a battery tick (<=10s) to print the gauge's learned
// Qmax / Ra table / IT status as [GAUGE] lines (read-only). Used to diagnose the
// optimistic FCC (~1.66Ah vs ~1.3Ah). Keep it 0 for normal builds: SELECT-hold is
// a real gesture in Music and games, and each dump is ~40 I2C reads plus printf.
#define BAT_GAUGE_LEARN_DUMP 0
// 1: at boot, write the gauge's Max % Default Qmax = 100 so it can't learn above
// 1500mAh. The first attempt (2026-10-13) didn't take: its unvalidated reads gave
// a wrong checksum, which the gauge rejects. Those same reads produced "1 0 0 0..."
// dumps. Writes now use the checksum-validated bq_df_read_block().
#define BAT_GAUGE_QMAX_CEILING 1
#define BAT_HAS_PERCENT_ISSUES 0
// 1: Time & Battery shows an estimated time -- "2:41 left" while discharging, and
// while charging "1:12 to 80%" until the pack passes 80% then "0:35 to full".
// 0: show the signed current in mA instead. Either way the second figure is the
// remaining/full capacity pair the estimate is derived from.
#define SHOW_BAT_RATE_AS_TIME_REMAINING 1
// Below this much current (either direction) the capacity/current division runs
// away to hours that mean nothing, so the page shows "--:--" instead.
#define BAT_ETA_MIN_mA 5
// Charge-ETA model (bat_charge_eta_s in sd.h). The BQ25616 is CC-CV: constant ICHG
// until the pack reaches VREG (VSET floating = 4.20V, SLUSDF7A 9.3.5), then the
// current decays roughly exponentially, so remaining/current reads 2-3x short for
// the whole CV tail. The model is cell = OCV(SoC) + R, with R fitted live from the
// gauge's voltage vs the OCV table at the present current, integrated forward to
// the target. ICHG is resistor-set to ~1.45A = ~1C on the 1500mAh pack (rated 0.75A
// standard, 1.5A max), so CV starts around 60% and the 80% target already sits in
// the taper. The model reads the live current, never ICHG, so a USB port's input
// limit or system load slowing the charge is followed automatically.
// The charger holds its regulation point fixed, and BAT_CHG_PATH_mOHM of BATFET +
// sense + wiring sits between it and where the gauge measures, so the gauge's
// voltage CREEPS UP as the CV current falls (4184mV @677mA -> 4204mV @143mA on
// the 2026-10-10 log). V + I x 38mR read 4209-4210mV for the whole charge.
#define BAT_CV_PIN_mV         4209
#define BAT_CHG_PATH_mOHM     38
// Fitted-R clamps and the fallback when V <= OCV (table vs cell mismatch).
#define BAT_CHG_R_MIN_mOHM    50
#define BAT_CHG_R_MAX_mOHM    800   // real pack fits ~400mR at 1C (2026-10-10 log)
// "Full" is when the GAUGE says 100%, not when the charger stops: OpConfigC
// SOCHold99 (default on) holds 99% until Flags()[FC], which needs AverageCurrent
// under Design Capacity / (0.1h x Taper Rate 100) = 1500/10 = 150mA for two
// consecutive 40s windows (SLUUCD5B 7.4.2.3.10). The charger's own ITERM (5% of
// ICHG) is lower, so the gauge always declares full first.
#define BAT_FULL_TAPER_mA     150
#define BAT_FULL_QUAL_S       95   // log: 150mA crossed ~15:45:30, 100% at 15:47:07
// 1: Time & Battery page shows a rolling average of the last CURRENT_HIST_LEN
// DISCHARGE readings, i.e. what the board has actually been drawing over the last
// ~100s rather than whatever the gauge caught on one read. Falls back to the live
// value until CURRENT_HIST_MIN samples exist, and always shows the live value while
// CHARGING so the charge current can be watched react. See the ring-buffer block at
// the top of battery.h. 0: always show the instantaneous reading.
#define AVG_CURRENT_DRAW 1

// Keep drflac decoder state in a persistent SRAM buffer (never freed).
// 0 = use normal malloc/free (freed each track, saves ~64KB SRAM between tracks)
// 1 = persistent SRAM pinning (allocated once, never freed)
#define DRFLAC_PERSISTENT_SRAM 0

#define ENABLE_PSRAM 1
#define ROM_FLASH 0
// DEBUG_PSRAM=1 byte-verifies the whole ROM in PSRAM against the SD file after every
// load and prints the first mismatch offset. It is the ONLY reliable test of a PSRAM
// timing change -- "does the game boot" is not, because corruption in a rarely-taken
// bank can lurk for minutes.
// FIXED 2026-09-14: this flag used to CRASH (64 KB verify_buf on an 8 KB stack, see sd.h)
// -- it was dead for as long as the stacks have been 8 KB, and enabling it looked exactly
// like PSRAM corruption. It now works; leave it at 0 for normal builds because it re-reads
// the whole ROM from SD, roughly doubling load time.
#define DEBUG_PSRAM 0

// TEST HOOK -- leave at 0 for any real build.
//
// 1 = load_cart_rom_file() always truncates: the read loop stops early as if the
// card had gone away mid-load, WITHOUT an f_read error. That is the nastier of
// the two failure shapes -- it used to fall straight through to "ROM loaded
// successfully" / "COMPLETE" and boot a hole (game audio, black screen, INVALID
// OPCODE at 007C), because nothing compared total_bytes against rom_size.
//
// Exists because the real fault is intermittent and currently not reproducing,
// so a normal successful load exercises none of the abort path. With this on you
// should see, on EVERY launch: the "ROM load FAILED: got N of M bytes (short
// read)" line, sd_bus_recover() taking the card through init, the panel coming
// back, and the picker sitting there with "SD read failed / A: Retry" -- and
// Retry hits it again. If instead a game boots, the guard is not working.
#define ROM_LOAD_FAULT_INJECT 0

// Where the injected truncation lands, as a percentage of the ROM. 50 = stop
// halfway. Any value 0..99 always fires (the loop reaches it for every ROM
// size); 100 or more would never trigger and defeats the hook.
#define ROM_LOAD_FAULT_AT_PCT 50

// NOTE: the SRAM staging that fixes the RX FIFO overruns (ror=1) is NOT tunable
// from here -- it lives in the SD driver as `spi_rx_bounce` (512 bytes, one
// sector) in ext/FatFs_SPI/sd_driver/spi.c, so it covers every SD read rather
// than just ROM loads.
//
// MEASURED AND REJECTED (2026-08-06), don't redo these without new evidence:
// pinning crc16()/m_Crc16Table in RAM (568 B of SRAM), and a programmed-I/O fast
// path for the driver's many 1-byte token/CRC transfers. Together they moved a
// 2 MB ROM load from 1201 ms to 1194 ms -- noise.
// NOTE while reading that result: spi_transfer() is ALREADY RAM-resident and
// always was -- the vendored spi.h declares it __not_in_flash_func -- so XIP
// fetch of the transfer path was never a factor to begin with.
// That leaves the ~120 us/sector of non-SPI time unexplained. Prime suspects are
// the card's own inter-block latency (CMD18 multi-block page fetches, which no
// host-side change can touch) and the staging memcpy. Use SD_PROFILE in
// ext/FatFs_SPI/sd_driver/spi.h to find out before optimizing here again.

#define WATCHDOG_TIMEOUT_MS 2000
#define WATCHDOG_STARTUP_TIMEOUT_MS 750

#define LED_PHASE_OUT_PWR_DOWN 0
#define TIE_PWR_LED_TO_LCD 1

// I2C Troubles with 5.1K pull up fixed by using 1k
#define I2C_HAS_TROUBLES 0

#define SHOW_PICS_IN_MENU 0

// Home/launcher background image. When enabled the launcher shows a dimmed
// picture (translucent bars + white text), preferring /homescreen/bg.png on the
// SD card and falling back to the embedded wallpaper.png default when the card
// has none. 1 = enable the picture background; 0 = always use the plain white
// launcher background. (A runtime white-theme toggle is planned for settings.)
#define LAUNCHER_ENABLE_BG 1

// 1: in Photos, press SELECT to time a full-size decode of the JPEG on screen
// (jpg_bench_file in jpeg.h) -- the "can MJPEG video keep up" number. Prints
// [jpgbench] lines over serial and toasts the per-frame ms / fps. Keep it 0 for
// normal builds.
#define JPG_BENCH 0

#include <malloc.h>


uint32_t _getTotalHeap()
{
    extern char __StackLimit, __bss_end__;
    return &__StackLimit - &__bss_end__;
}
uint32_t getFreeHeap()
{
    struct mallinfo m = mallinfo();
    return _getTotalHeap() - m.uordblks;
}

void print_memory_usage() {
    struct mallinfo info = mallinfo();

    printf("Total allocated: %d bytes\n", info.uordblks);
    printf("Total free: %d bytes\n", info.fordblks);
    printf("Total heap size: %d bytes\n", info.arena);
    printf("Largest free block: %d bytes\n", info.ordblks);
    printf("Total Heap: %d bytes\n", _getTotalHeap());
    printf("Free Heap: %d bytes\n", getFreeHeap());

}

// pico-sdk's HardFault vector is the WEAK symbol `isr_hardfault` (the CMSIS name
// `HardFault_Handler` is NEVER linked on this SDK, so a handler by that name is
// dead code and faults fall through to the default that just hangs -> silent
// watchdog reboot). Defining a strong `isr_hardfault` actually installs it, on
// BOTH cores (they share one RAM vector table). `naked` keeps the compiler from
// emitting a prologue that would disturb the exception frame before we capture SP.
//
// `used` on the C handler below is REQUIRED: with LTO (-flto) the compiler can't
// see the inline-asm `B hardfault_handler_c` reference, so it would drop the
// handler as dead code -> "undefined reference to hardfault_handler_c" at link.
// 1 = after dumping a fault, HOLD forever (feed the watchdog) so the crash
//     report stays on UART/screen for debugging. Device must be power-cycled.
// 0 = after dumping, release the power hold and watchdog_reboot() so a fault
//     self-recovers instead of bricking into a frozen, can't-power-off state.
#define HARDFAULT_HOLD 0

#include "boot_stage.h"   // the handler leaves its PC for the next boot's log

void hardfault_handler_c(uint32_t *sp); // fwd decl (referenced from asm)
void release_power(void);               // defined in gpio.h (included later)
void rtc_wake_drop_latch(void);         // defined in rtc.h (included later)

void __attribute__((naked)) isr_hardfault(void) {
    __asm volatile
    (
        "TST lr, #4\n"
        "ITE EQ\n"
        "MRSEQ r0, MSP\n"
        "MRSNE r0, PSP\n"
        "B hardfault_handler_c\n"
    );
}

// MARK: - Debugging to see file and line that caused crash with this command
// arm-none-eabi-addr2line -e RP2350_GBC.elf 0xPCXXXX   (use the PC value below)
// Dependency-free UART dump: write STRAIGHT to the UART FIFO, bypassing printf /
// stdio. printf in a fault context truncates mid-line (the interrupted code can
// leave stdio's lock/buffer in a bad state), so use uart_putc_raw — no stdio, no
// locks, no malloc, no PSRAM. Can only fail if the UART hardware itself is dead.
static void fault_puts(const char *s) { while (*s) uart_putc_raw(uart_default, *s++); }
static void fault_hex(uint32_t v) {
    static const char H[] = "0123456789ABCDEF";
    uart_putc_raw(uart_default, '0'); uart_putc_raw(uart_default, 'x');
    for (int i = 28; i >= 0; i -= 4) uart_putc_raw(uart_default, H[(v >> i) & 0xF]);
}

__attribute__((used, noinline))
void hardfault_handler_c(uint32_t *sp) {
    watchdog_update();

    // Cortex-M33 fault status registers (fixed addrs, always safe to read).
    uint32_t cfsr  = *(volatile uint32_t *)0xE000ED28u; // UsageFault:BusFault:MemManage
    uint32_t hfsr  = *(volatile uint32_t *)0xE000ED2Cu; // HardFault status (FORCED bit etc.)
    uint32_t bfar  = *(volatile uint32_t *)0xE000ED38u; // faulting data addr (BusFault)

    // Decode the exception frame only if SP is in valid RP2350 SRAM.
    uint32_t s  = (uint32_t)sp;
    bool sp_ok  = (s >= 0x20000000u && s <= (0x20082000u - 32u));
    uint32_t pc = sp_ok ? sp[6] : 0xFFFFFFFFu; // faulting instruction
    uint32_t lr = sp_ok ? sp[5] : 0xFFFFFFFFu;

    // PC / BFAR / CFSR first — the three that matter — in case anything still cuts.
    fault_puts("\n[HARDFAULT] core=");
    uart_putc_raw(uart_default, (char)('0' + (get_core_num() & 1)));
    fault_puts(" PC=");   fault_hex(pc);
    fault_puts(" BFAR="); fault_hex(bfar);
    fault_puts(" CFSR="); fault_hex(cfsr);
    fault_puts(" LR=");   fault_hex(lr);
    fault_puts(" SP=");   fault_hex(s);
    fault_puts(" HFSR="); fault_hex(hfsr);
    fault_puts("\n");
    uart_default_tx_wait_blocking();

#if HARDFAULT_HOLD
    // Debug: hold here (feeding the watchdog) so the report stays on screen
    // instead of being lost to a reboot. Power-cycle to recover.
    while (1) { watchdog_update(); }
#else
    // Self-recover: drop the power hold (so a switched-off device can die here)
    // and reboot. Both are register-only ops, safe in a fault context. So is the
    // note for the next boot's /settings/boot_log.txt line.
    boot_stage_note_fault(pc, get_core_num());
    release_power();
    watchdog_reboot(0, 0, 0);
    while (1) { tight_loop_contents(); } // wait for the reboot to land
#endif
}

// --- System settings ---
#define SETTINGS_DIR       "/settings"
#define SYSTEM_FILE_PATH   SETTINGS_DIR "/system.bin"
#define ROM_FILE_PATH      SETTINGS_DIR "/rom.bin"
#define ALARM_FILE_PATH    SETTINGS_DIR "/alarm.bin"
#define MP3_SETTINGS_PATH  SETTINGS_DIR "/mp3.bin"
#define FILENAME_MAX_LEN   256
#define PATH_MAX_LEN 512

bool read_system_settings(uint16_t *lcd_brightness,
                          uint16_t *button_brightness,
                          uint16_t *power_brightness,
                          int8_t  *selected_palette,
                          uint8_t *wash_out_level,
                          char last_filename_raw[FILENAME_MAX_LEN],
                          bool *auto_load_state,
                          uint8_t *out_crt_mode,
                          bool *battery_resume_pending,
                          uint8_t *out_last_used_app);

void save_system_settings(uint16_t lcd_brightness,
                          uint16_t button_brightness,
                          uint16_t power_brightness,
                          int8_t  selected_palette,
                          uint8_t wash_out_level,
                          char last_filename_raw[FILENAME_MAX_LEN],
                          bool auto_load_state,
                          uint8_t in_crt_mode,
                          bool battery_resume_pending,
                          uint8_t last_used_app,
                          bool hold_sd_busy);

// --- ROM settings ---
bool read_rom_settings(char *out_filename,
                       size_t max_len,
                       uint8_t *battery_slot,
                       uint8_t *state_slot,
                       bool unmount);

void save_rom_settings(const char *filename,
                       uint8_t battery_slot,
                       uint8_t state_slot);

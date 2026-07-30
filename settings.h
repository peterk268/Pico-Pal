// Walnut-CGB emulator settings
#define ENABLE_LCD	1
#define ENABLE_RTC 0
#define ENABLE_SOUND	1
#define ENABLE_SDCARD	1
#define ENABLE_ROM_SELECTOR	1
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
// Board variant: 1 = new HW where IOX P16 is the ESP32 boot-mode strap and the
// SD card is hardwired-enabled; 0 = legacy HW where IOX P16 is the SD_nEN
// (active-low SD enable). Kept 0 for backwards compatibility with older boards.
#ifndef ENABLE_ESP
#define ENABLE_ESP 0
#endif

// Board variant: 1 = this board has an accessory on IOX P17, so that pin is a
// real chip-select OUTPUT (IOX_ACCESSORY_nCS). 0 = no accessory, and P17 must
// stay an INPUT.
//
// P17 was originally SD card detect and on most boards it is still wired to the
// socket's CD pin — a mechanical switch to GND that is closed whenever a card is
// seated. Configuring it as an output then drives the IOX high into that short,
// sinking current continuously for no reason. It has also turned up wired to the
// IMU's INT pin on at least one board, where driving it fights the LSM6DSO's own
// output and knocks the IMU off I2C entirely (WHO_AM_I fails -> g_step_ready
// never set -> no step count and no step flash in the top bar, silently).
// Input is the safe default on every board built so far; flip this to 1 only for
// a board that genuinely has an accessory hanging off P17.
#ifndef BOARD_HAS_ACCESSORY
#define BOARD_HAS_ACCESSORY 0
#endif

// ENABLE_ESP is the single master for the ESP32 co-processor: the link feature
// (esp_link.c) only exists on this board, so turn it on with the board. Must be
// set BEFORE settings_esp_link.h so its #ifndef default (0) doesn't win.
#if ENABLE_ESP
#define ESP_LINK_ENABLE 1
#endif
#include "settings_esp_link.h"
#define WALNUT_GB_HIGH_LCD_ACCURACY 0
#define WALNUT_FULL_GBC_SUPPORT 1
// Place hot emulation functions in SRAM to avoid XIP flash cache misses
#define PGB_HOT __attribute__((hot, section(".time_critical.walnut_cgb")))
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
#define USE_IPS_LCD 1
#define ENABLE_FRAME_DEBUGGING 0
#define ENABLE_FPS_MONITORING 1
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
// Not worth re-litigating for SRAM: MP3 already had ~47 KB free, while the tightest
// codec (ALAC, ~13 KB) frees this buffer anyway and gains nothing. If a future
// feature genuinely needs MP3-path SRAM, 32 KB / 8 KB is the middle ground
// (24 KB window, ~1.5 s between reads, ~32 KB reclaimed).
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
#define DRMP3_DATA_CHUNK_SIZE      (64 * 1024)
#endif
#ifndef DRMP3_MIN_DATA_CHUNK_SIZE
#define DRMP3_MIN_DATA_CHUNK_SIZE  (16 * 1024)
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
#define BAT_HAS_PERCENT_ISSUES 0
// 1: show battery rate as percent per hour in settings screen, 0: show signed current in mA.
#define SHOW_BAT_RATE_AS_PERCENT_PER_HOUR 1
// 1: Time & Battery page shows a rolling average of the last CURRENT_HIST_LEN
// current readings (falls back to the live value until CURRENT_HIST_MIN samples
// exist). 0: always show the instantaneous reading.
#define AVG_CURRENT_DRAW 0

// Keep drflac decoder state in a persistent SRAM buffer (never freed).
// 0 = use normal malloc/free (freed each track, saves ~64KB SRAM between tracks)
// 1 = persistent SRAM pinning (allocated once, never freed)
#define DRFLAC_PERSISTENT_SRAM 0

#define ENABLE_PSRAM 1
#define ROM_FLASH 0
#define DEBUG_PSRAM 0

#define WATCHDOG_TIMEOUT_MS 2000

// pause_on_debug argument for every watchdog_enable() in the project.
//
// It sets PAUSE_DBG0 | PAUSE_DBG1 | PAUSE_JTAG (see _watchdog_enable in the
// SDK), which stop the watchdog counting while a core is debug-halted. A core
// in LOCKUP reads as halted — so with this true, a lockup means the watchdog
// NEVER fires and the device is dead until you pull power. That is the one
// state the firmware cannot self-recover from, so it is false by default.
//
// Set to true only if you attach an SWD probe: otherwise the watchdog will
// reset the device ~2s after every breakpoint.
#define WATCHDOG_PAUSE_ON_DEBUG false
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
// 1 = park in the handler (feeding the watchdog) instead of rebooting, so the
// LED beacon latches and you can see the handler was entered. PROVEN 2026-07-30:
// the handler IS entered — the beacon held. Back to 0 for normal operation.
//
// NOTE: whichever value this has, the power hold is released first (below), or
// parking here leaves PWR_HOLD asserted and the physical switch CANNOT turn the
// device off — it has to be recovered by disconnecting the battery.
#define HARDFAULT_HOLD 0

// Diagnostics for "the device just hangs on a crash and the handler seems dead".
// FAULT_VECTOR_DIAG prints VTOR + the live HardFault vector at boot (is our
// handler even installed at runtime?). FAULT_LED_BEACON slams the power LED to
// full as the FIRST thing the handler does — a dependency-free "I got here"
// that is visible even when the UART, USB and the reboot are all dead. Turn
// both off once the fault path is proven.
#define FAULT_VECTOR_DIAG 1
#define FAULT_LED_BEACON  1

// Release the power hold inside the fault handler.
//
// MUST stay 1. PWR_HOLD is OR'd with the physical switch into the 3V3 enable,
// so while the latch is asserted the switch cannot turn the device off. If the
// handler parks (HARDFAULT_HOLD=1) or its reboot fails to land, a still-held
// latch leaves the device stuck ON and unswitchable — recoverable only by
// disconnecting the battery. That is strictly worse than the case turning it
// off was meant to avoid.
#define FAULT_RELEASE_POWER 1

void hardfault_handler_c(uint32_t *sp); // fwd decl (referenced from asm)
void release_power(void);               // defined in gpio.h (included later)
void crash_save_arm(void);              // defined in crash_save.h (included later)
void fault_led_beacon(void);            // defined in leds.h (included later)
void crash_report_store(uint32_t core, uint32_t pc, uint32_t lr, uint32_t sp,
                        uint32_t cfsr, uint32_t hfsr, uint32_t bfar);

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
//
// BOUNDED writes. uart_putc_raw() spins on `while (!uart_is_writable(uart))`,
// so if that UART is not draining — wrong clk_peri, pins repurposed, peripheral
// disabled — the 17th character hangs the fault handler FOREVER. That is not
// theoretical: it eats the reboot and everything after it, which is exactly the
// "crashed, no dump, no reboot, had to power-cycle" symptom. Give up on a
// character rather than take the whole recovery down with it.
#define FAULT_UART_SPIN 200000u   // ~ms at 340MHz, then abandon the character
static void fault_putc(char c) {
    uint32_t guard = FAULT_UART_SPIN;
    while (!uart_is_writable(uart_default) && guard--) tight_loop_contents();
    if (guard) uart_get_hw(uart_default)->dr = (uint32_t)c;
}
static void fault_puts(const char *s) { while (*s) fault_putc(*s++); }
static void fault_hex(uint32_t v) {
    static const char H[] = "0123456789ABCDEF";
    fault_putc('0'); fault_putc('x');
    for (int i = 28; i >= 0; i -= 4) fault_putc(H[(v >> i) & 0xF]);
}

__attribute__((used, noinline))
void hardfault_handler_c(uint32_t *sp) {
    // (1) GUARANTEE the reboot before doing anything that could hang or fault.
    //     watchdog_update() alone only feeds the existing timer — useless if it
    //     was paused or never enabled. Re-arming it here with pause_on_debug =
    //     FALSE means that no matter what happens below (a UART that never
    //     drains, a second fault, an infinite loop), the device resets within
    //     a second instead of sitting there needing a power cycle.
    watchdog_enable(1000, false);

#if FAULT_LED_BEACON
    // (1b) Proof-of-life, before anything else can go wrong. Raw PWM writes to
    //      the power LED: no stdio, no UART, no clocks touched. If the LED does
    //      NOT go to full on a crash, this handler never executed and the fault
    //      never vectored here — which points at the vector table or a CPU
    //      lockup, not at anything below.
    fault_led_beacon();
#endif
    uint32_t cfsr  = *(volatile uint32_t *)0xE000ED28u; // UsageFault:BusFault:MemManage
    uint32_t hfsr  = *(volatile uint32_t *)0xE000ED2Cu; // HardFault status (FORCED bit etc.)
    uint32_t bfar  = *(volatile uint32_t *)0xE000ED38u; // faulting data addr (BusFault)

    // Decode the exception frame only if SP is in valid RP2350 SRAM.
    uint32_t s  = (uint32_t)sp;
    bool sp_ok  = (s >= 0x20000000u && s <= (0x20082000u - 32u));
    uint32_t pc = sp_ok ? sp[6] : 0xFFFFFFFFu; // faulting instruction
    uint32_t lr = sp_ok ? sp[5] : 0xFFFFFFFFu;

    // (2) Stash the report in SRAM that survives the reset, and preserve the
    //     battery save. BOTH happen before any I/O, because I/O is the part
    //     that can hang. The next boot prints this over USB — the UART dump
    //     below goes to physical pins (GPIO0), which is invisible if you are
    //     watching the USB console.
    crash_report_store(get_core_num(), pc, lr, s, cfsr, hfsr, bfar);
    crash_save_arm();    // pure SRAM: CRC cart RAM + describe it. ~3ms/32KB.
    watchdog_update();

    // (2b) Drop the power latch NOW, on every path including HARDFAULT_HOLD.
    //      PWR_HOLD is OR'd with the physical switch into the 3V3 enable, so
    //      while it is asserted the switch cannot power the device down. If the
    //      handler parks or its reboot fails to land, a still-held latch leaves
    //      the device stuck ON and unswitchable — battery-disconnect territory.
    //      One register write, and the reboot below does not depend on it.
#if FAULT_RELEASE_POWER
    release_power();
#endif

    // (3) Now the UART dump. Bounded (see fault_putc) so a dead UART costs us
    //     the report, not the reboot and the save.
    fault_puts("\n[HARDFAULT] core=");
    fault_putc((char)('0' + (get_core_num() & 1)));
    fault_puts(" PC=");   fault_hex(pc);
    fault_puts(" BFAR="); fault_hex(bfar);
    fault_puts(" CFSR="); fault_hex(cfsr);
    fault_puts(" LR=");   fault_hex(lr);
    fault_puts(" SP=");   fault_hex(s);
    fault_puts(" HFSR="); fault_hex(hfsr);
    fault_puts("\n");
    {   // bounded drain — uart_default_tx_wait_blocking() spins forever
        uint32_t guard = FAULT_UART_SPIN;
        while (!(uart_get_hw(uart_default)->fr & UART_UARTFR_TXFE_BITS) && guard--)
            tight_loop_contents();
    }

#if HARDFAULT_HOLD
    // Debug: hold here (feeding the watchdog) so the report stays on screen
    // instead of being lost to a reboot. Power-cycle to recover.
    while (1) { watchdog_update(); }
#else
    // Self-recover: reboot. Register-only, safe in a fault context.
    // (power hold already released above, on every path)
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

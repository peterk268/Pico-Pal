/**
 * minigb_apu is released under the terms listed within the LICENSE file.
 *
 * minigb_apu emulates the audio processing unit (APU) of the Game Boy. This
 * project is based on MiniGBS by Alex Baines: https://github.com/baines/MiniGBS
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define AUDIO_SAMPLE_RATE	44100

#define DMG_CLOCK_FREQ		4194304.0
#define SCREEN_REFRESH_CYCLES	70224.0
#define VERTICAL_SYNC		(DMG_CLOCK_FREQ/SCREEN_REFRESH_CYCLES)

#define AUDIO_SAMPLES		((unsigned)(AUDIO_SAMPLE_RATE / VERTICAL_SYNC))
#define AUDIO_BUFFER_SIZE_BYTES (AUDIO_SAMPLES*4)

/**
 * Fill allocated buffer "data" with "len" number of 32-bit floating point
 * samples (native endian order) in stereo interleaved format.
 */
void audio_callback(void *ptr, int16_t *data, size_t len);

/**
 * Read audio register at given address "addr".
 */
uint8_t audio_read(const uint16_t addr);

/**
 * Write "val" to audio register at given address "addr".
 *
 * "cycle" is the frame-relative time of the write, normalised to the APU's
 * constant 4.19MHz clock (0 .. SCREEN_REFRESH_CYCLES). It lets the synthesis
 * apply each write at the correct moment within the frame instead of coalescing
 * everything at the frame boundary. Callers that do not track timing may pass 0.
 */
void audio_write(const uint16_t addr, const uint8_t val, uint32_t cycle);

/**
 * Initialise audio driver.
 */
void audio_init(void);

/**
 * The game-only static buffer (the accurate engine's write queue), for a
 * non-game app to donate to the heap. NULL/0 when the engine has none.
 */
void audio_game_only_region(void **mem, size_t *bytes);

/**
 * Turbo fast-forward support. audio_extend_window() keeps a skipped frame's
 * events and extends the current output buffer by one GB frame, so the next
 * audio_callback() renders two frames into one buffer (continuous, pitched-up
 * audio) instead of dropping the skipped frame. audio_reset_window() clears any
 * partial window, e.g. when leaving turbo. Normal playback needs neither.
 */
void audio_extend_window(void);
void audio_reset_window(void);

/**
 * Battery-save support: advance the APU by one frame WITHOUT rendering.
 *
 * audio_callback() is the only thing that applies queued register writes and
 * clocks the frame sequencer, so a mode that stops calling it (MODE_POWERSAVE
 * skips the whole audio block in main.c) freezes the live synthesis state while
 * the emulated CPU keeps writing sound registers -- and those writes are then
 * discarded (see the queue reset in audio_write). Resuming from that stale
 * snapshot is silent until the game happens to rewrite NR50/NR51/NR52, because
 * apply_reg() gates every per-channel write on the APU power bit and the
 * renderers gate on the per-channel enables. Exactly the save-state hazard
 * described below, hit once per mode toggle instead of once per load.
 *
 * Call this once per emulated frame in place of audio_callback(). It costs a
 * few hundred cycles -- the per-sample synthesis is what battery save is
 * actually skipping -- and leaves the engine where a rendered frame would have.
 */
void audio_drain_frame(void);

/**
 * RP2350-GBC save-state support.
 *
 * The APU's synthesis state (channel enables, frequency + envelope + length
 * timers, sweep shadow, wave RAM, LFSR, frame-sequencer phase) lives entirely
 * in this file's statics and is NOT reachable through the emulator's hram_io:
 * reads/writes of 0xFF10..0xFF3F are routed straight to audio_read/audio_write.
 * A save state that omits it therefore resumes with the PREVIOUS session's
 * channels still running, and no note re-triggers until the game happens to
 * write a sound register again. These two calls expose the state as an opaque
 * blob so the front-end can serialise it alongside the CPU/PPU state.
 *
 * The blob is a raw struct copy, so it is only valid for the exact build that
 * produced it. `id` tags which synthesis engine wrote it (MINIGB_APU_ACCURATE
 * selects a completely different internal layout), and audio_load_state()
 * refuses anything it does not recognise rather than loading garbage into the
 * channel timers.
 */
#define MINIGB_APU_STATE_BYTES       512

#define MINIGB_APU_STATE_ID_NONE     0u
#define MINIGB_APU_STATE_ID_ACCURATE 0x41555041u   /* 'APUA' */
#define MINIGB_APU_STATE_ID_LEGACY   0x4C555041u   /* 'APUL' */

typedef struct {
	uint32_t id;                             /* MINIGB_APU_STATE_ID_*        */
	uint32_t size;                           /* bytes of blob[] in use       */
	uint8_t  blob[MINIGB_APU_STATE_BYTES];
} minigb_apu_state_t;

/** Capture the current APU state. Never fails; zero-fills unused blob bytes. */
void audio_save_state(minigb_apu_state_t *out);

/**
 * Restore a snapshot taken by audio_save_state(). Returns false (leaving the
 * APU untouched) if the snapshot is absent, was written by the other synthesis
 * engine, or does not match this build's layout — callers should fall back to
 * audio_init() so the APU is at least in a defined state.
 */
bool audio_load_state(const minigb_apu_state_t *in);

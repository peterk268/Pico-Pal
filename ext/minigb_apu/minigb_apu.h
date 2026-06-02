/**
 * minigb_apu is released under the terms listed within the LICENSE file.
 *
 * minigb_apu emulates the audio processing unit (APU) of the Game Boy. This
 * project is based on MiniGBS by Alex Baines: https://github.com/baines/MiniGBS
 */

#pragma once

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
 * Turbo fast-forward support. audio_extend_window() keeps a skipped frame's
 * events and extends the current output buffer by one GB frame, so the next
 * audio_callback() renders two frames into one buffer (continuous, pitched-up
 * audio) instead of dropping the skipped frame. audio_reset_window() clears any
 * partial window, e.g. when leaving turbo. Normal playback needs neither.
 */
void audio_extend_window(void);
void audio_reset_window(void);

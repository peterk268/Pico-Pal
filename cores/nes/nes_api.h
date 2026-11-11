/*
 * nes_api.h -- the NES core as the front end sees it. RP2350-GBC, GPLv3.
 * Implemented in nes_system.c. Free of the core's internal types, so main.c
 * can include it (the twin of cores/gg/gg_api.h).
 */
#ifndef NES_API_H
#define NES_API_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* The picture handed to the front end: 256 wide; the 240 NES lines minus the
 * 8 at the top and bottom a TV hides (overscan), as NTSC consoles were seen. */
#define NES_SCREEN_W     256
#define NES_SCREEN_H     224
#define NES_CROP_TOP     8

#define NES_MAX_AUDIO_SAMPLES 800

/* Pad bits for nes_set_input(): the controller's own order, active-high. */
enum {
	NES_PAD_A = 0x01, NES_PAD_B = 0x02, NES_PAD_SELECT = 0x04, NES_PAD_START = 0x08,
	NES_PAD_UP = 0x10, NES_PAD_DOWN = 0x20, NES_PAD_LEFT = 0x40, NES_PAD_RIGHT = 0x80,
};

/* Start an iNES image already in memory (kept until nes_unload()).
 * samples_per_frame: the front end's audio frame. False: bad header, too
 * short, or a mapper this core does not have (nes_load_error() says which). */
bool nes_load(const uint8_t *rom, size_t size, unsigned samples_per_frame);
const char *nes_load_error(void);
void nes_unload(void);

/* Console reset (Restart Game): battery RAM kept. */
void nes_reset(void);
/* The console's RESET button: RAM, VRAM and mapper registers survive, the CPU
 * restarts from the reset vector (SP - 3, I set), PPU control / mask and the
 * APU's channel enables are cleared. (blargg's multi-part tests ask for it.) */
void nes_soft_reset(void);

/* One frame. render false: nothing drawn (turbo / battery-save frame skip). */
void nes_run_frame(bool render);

void nes_set_input(uint8_t pad);

/* Audio: interleaved stereo int16, samples_per_frame pairs, for the frame just
 * run. Turbo (nes_set_audio_turbo): half-frames at twice the chip time,
 * returned two at a time -- call every other frame, as the GG core does. */
void nes_audio_frame(int16_t *stereo);
void nes_set_audio_turbo(bool on);
void nes_set_audio_synth(bool on);

/* Battery RAM. nes_has_battery(): the cartridge header says it is
 * battery-backed -- only then is there a .sav. The .sav is the chunks
 * nes_sram_chunk(0, 1, ...) back to back until one returns NULL: 8 KB
 * ($6000-$7FFF) on every board but MMC5 (32 KB in three chunks).
 * nes_sram() is chunk 0. */
uint8_t *nes_sram_chunk(unsigned i, size_t *size);
uint8_t *nes_sram(size_t *size);
bool nes_has_battery(void);
bool nes_sram_in_use(void);
void nes_sram_loaded(void);

/* Save states (same contract as gg_api.h). */
typedef bool (*nes_io_fn)(void *ctx, const void *buf, size_t len);
uint32_t nes_state_size(void);
bool nes_state_save(nes_io_fn write, void *ctx);
bool nes_state_load(const void *payload, size_t len);

/* The 32 palette RAM entries as RGB565 (grayscale / emphasis applied), raw:
 * the front end adds wash-out / night warmth. nes_palette_epoch() changes
 * whenever any entry does. */
const uint16_t *nes_palette(void);
uint32_t nes_palette_epoch(void);

/* Implemented by the FRONT END: one line of NES_SCREEN_W palette indices
 * (0..31), line 0..NES_SCREEN_H-1, during nes_run_frame(true). */
void nes_line_out(unsigned line, const uint8_t *idx);

/* Debug: unsupported opcodes executed since load. */
uint32_t nes_debug_bad_ops(void);

#endif /* NES_API_H */

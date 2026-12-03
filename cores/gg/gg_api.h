/*
 * gg_api.h -- the Game Gear / Master System core as the front end sees it.
 * RP2350-GBC, GPLv3. Implemented in gg_system.c over the vendored SMS Plus
 * hardware code (ext/smsplus) and our Z80 (ext/z80) and PSG (gg_psg.c).
 *
 * Deliberately free of SMS Plus types, so main.c can include it without
 * pulling in that code's generic header names (types.h, system.h, ...).
 */
#ifndef GG_API_H
#define GG_API_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Visible Game Gear screen. */
#define GG_SCREEN_W 160
#define GG_SCREEN_H 144

/* Master System picture: 256 wide, 192 lines (224 in the extended mode a few
 * games use; the height can change between frames). */
#define SMS_SCREEN_W     256
#define SMS_SCREEN_MAX_H 224

/* Largest audio frame gg_load() accepts (samples per channel per frame). */
#define GG_MAX_AUDIO_SAMPLES 800

/* Pad bits for gg_set_input(): active-high. */
enum {
	GG_PAD_UP    = 0x01,
	GG_PAD_DOWN  = 0x02,
	GG_PAD_LEFT  = 0x04,
	GG_PAD_RIGHT = 0x08,
	GG_PAD_2     = 0x10,   /* right button */
	GG_PAD_1     = 0x20,   /* left button */
};

/* Start a ROM already in memory. `rom` must stay valid until gg_unload() and
 * be readable up to 16 KB past `size` (a partial last bank is mapped whole).
 * `game_gear` false = Master System. `samples_per_frame` is how many stereo
 * samples gg_audio_frame() produces per frame (the front end's audio frame).
 * Allocates the tile cache (~36 KB) and cart RAM (32 KB) from the heap.
 * Returns false if either allocation fails or the frame size is too big. */
bool gg_load(const uint8_t *rom, size_t size, bool game_gear, unsigned samples_per_frame);
void gg_unload(void);

/* Console reset (Restart Game): cart RAM is kept, as on the hardware. */
void gg_reset(void);

/* Emulate one frame. With render false the VDP still runs (interrupts,
 * collision) but no lines are drawn: turbo / battery-save frame skip. */
void gg_run_frame(bool render);

/* Debug: the CPU's PC when the frame interrupt fired in the frame just run
 * (0xFFFFFFFF if it did not fire). A game that finished its frame is sitting
 * in its wait loop then -- the PC it usually is at -- so a frame that lands
 * anywhere else is one where the GAME ran out of time (slowdown a real Game
 * Gear has too). Used by gg_bench.h and tools/gg_host to count lag frames. */
uint32_t gg_debug_vint_pc(void);
/* Debug: the CPU's PC now (tools/gg_host hang check), and how many times the
 * Mode 4 tile cache has overflowed and evicted since boot (a speed cost). */
uint32_t gg_debug_pc(void);
uint32_t gg_debug_cache_evictions(void);
/* Debug (tools/gg_host): the 8 KB work RAM ($C000-$DFFF), and whether the CPU
 * is HALTed with interrupts off -- dead until an NMI (PAUSE on the SMS). */
uint8_t *gg_debug_ram(void);
bool gg_debug_dead(void);
#ifdef GG_HOST
/* Host only: move the CPU's cycle counter to `wrap_in` T-states before it
 * wraps (keeping the current slice), as on the device after ~20 min of play,
 * where it is 32-bit. The host's is 64-bit and would never get there. */
void gg_debug_cycles_wrap_in(uint64_t wrap_in);
#endif

/* Buttons for the next frame. `start` is the Game Gear START button (port
 * $00); `pause` is the Master System PAUSE button (an NMI). */
void gg_set_input(uint8_t pad, bool start, bool pause);

/* Interleaved stereo int16 for the frame just run: samples_per_frame pairs.
 * In turbo mode (gg_set_audio_turbo) each frame renders half as many samples
 * at twice the chip time each, and this returns the LAST TWO frames back to
 * back: call it every other frame for continuous, pitched-up fast-forward. */
void gg_audio_frame(int16_t *stereo);
void gg_set_audio_turbo(bool on);
/* Battery save: false = keep applying sound-register writes but render
 * silence (no synthesis). */
void gg_set_audio_synth(bool on);

/* Cart RAM (the battery save). gg_sram_in_use(): the game has switched its
 * cart RAM on this session (or a .sav was loaded) -- only then is there a
 * battery save to write. Call gg_sram_loaded() after filling it from a .sav. */
uint8_t *gg_sram(size_t *size);
bool gg_sram_in_use(void);
void gg_sram_loaded(void);

/* Save states. gg_state_save() streams the payload through `write` (false =
 * abort); gg_state_load() takes the whole payload, checks it matches this
 * build's layout, applies it and rebuilds everything derived from it. */
typedef bool (*gg_io_fn)(void *ctx, const void *buf, size_t len);
uint32_t gg_state_size(void);
bool gg_state_save(gg_io_fn write, void *ctx);
bool gg_state_load(const void *payload, size_t len);

/* The 32-entry palette as RGB565 (red in the top bits, as the framebuffer
 * expects), at full precision -- 12-bit on the Game Gear. Raw: the front end
 * applies its own wash-out / night warmth on top. gg_palette_epoch() changes
 * whenever any entry does. */
const uint16_t *gg_palette(void);
uint32_t gg_palette_epoch(void);

/* Implemented by the FRONT END: one visible line of palette indices
 * (0..31, GG_SCREEN_W of them), line 0..GG_SCREEN_H-1. `idx` NULL = a blank
 * line (draw black). Called during gg_run_frame(render=true). */
void gg_line_out(unsigned line, const uint8_t *idx);

/* Implemented by the FRONT END: the Master System's gg_line_out -- one line of
 * SMS_SCREEN_W palette indices (mask with 0x1F; NULL = blank), line
 * 0..height-1, where `height` (192 or 224) is fixed for the frame. */
void sms_line_out(unsigned line, const uint8_t *idx, unsigned height);

#endif /* GG_API_H */

#pragma once
// ================================================================
// Emulator-core interface (docs/multi-core-roadmap.md §2)
//
// The front end (games loop, in-game menu, saves, video) talks to the running
// core only through g_core. Phase 0 grows this one piece at a time with GB as
// the only core; each piece must leave GBC behaviour byte-for-byte unchanged.
// ================================================================

#include <stdint.h>
#include <stdbool.h>

// MARK: - Systems
// What the FRONT END knows about each system, whether or not its core is the
// one running: where its files live on the SD card. GB's folder is "GBC" for
// historical reasons; every other system mirrors its layout exactly:
//   <dir>/<rom>                       ROMs
//   <dir>/Saves/<game>/save.sav       battery save
//   <dir>/Saves/<game>/stateN.sta     save states
//   <dir>/Saves/<game>/screenshotN.png
//   <dir>/last_exit.rgb565            ROM-picker backdrop
// The ROM picker lists every system's ROMs in ONE alphabetical list (the
// extension shows which is which); the system of a ROM is its extension.
// (docs/multi-core-roadmap.md §0.)
typedef enum {
	EMU_SYS_GB = 0,
	EMU_SYS_GG,
	EMU_SYS_SMS,
	EMU_SYS_NES,
	EMU_SYS_GBA,   // Pokemon Emerald (US) only, recompiled (docs/gba-emerald.md §17); listed only in ENABLE_GBA builds
	EMU_SYS_COUNT
} emu_sys_t;

typedef struct {
	const char *dir;   // SD folder, no trailing slash
} emu_sys_info_t;

static const emu_sys_info_t emu_sys_info[EMU_SYS_COUNT] = {
	[EMU_SYS_GB] = { .dir = "GBC" },
	[EMU_SYS_GG] = { .dir = "GG" },
	[EMU_SYS_SMS] = { .dir = "SMS" },
	[EMU_SYS_NES] = { .dir = "NES" },
	[EMU_SYS_GBA] = { .dir = "GBA" },
};

// The system of the game being played (or about to be): set from the ROM's
// file name by load_cart_rom_file(), so every save path built after that
// (build_save_path) lands in the right folder.
static emu_sys_t g_emu_sys = EMU_SYS_GB;

static inline const char *emu_dir(void) { return emu_sys_info[g_emu_sys].dir; }

// ".gg" -> Game Gear, ".sms" -> Master System, ".nes" -> NES, ".gba" -> GBA (any case);
// everything else the picker lists is GB.
static inline emu_sys_t emu_sys_from_path(const char *path)
{
	size_t n = 0;
	while (path && path[n]) n++;
	if (n >= 3 && path[n - 3] == '.' &&
	    (path[n - 2] | 0x20) == 'g' && (path[n - 1] | 0x20) == 'g')
		return EMU_SYS_GG;
	if (n >= 4 && path[n - 4] == '.' && (path[n - 3] | 0x20) == 's' &&
	    (path[n - 2] | 0x20) == 'm' && (path[n - 1] | 0x20) == 's')
		return EMU_SYS_SMS;
	if (n >= 4 && path[n - 4] == '.' && (path[n - 3] | 0x20) == 'n' &&
	    (path[n - 2] | 0x20) == 'e' && (path[n - 1] | 0x20) == 's')
		return EMU_SYS_NES;
	if (n >= 4 && path[n - 4] == '.' && (path[n - 3] | 0x20) == 'g' &&
	    (path[n - 2] | 0x20) == 'b' && (path[n - 1] | 0x20) == 'a')
		return EMU_SYS_GBA;
	return EMU_SYS_GB;
}

// MARK: - Frame size
// The RGB565 game frame (GB, GG) and the size of the triple-buffered
// framebuffer_t that core1 scans out doubled to 320x288 (gpu.h); the UI surface
// (lvgl_fb, DISP_HOR_RES x DISP_VER_RES) is the same size. Wider systems (SMS,
// later NES) hand over 8-bit indexed frames instead (gpu.h INDEXED FRAMES,
// NATIVE_320_OUTPUT).
#define EMU_FB_W 160
#define EMU_FB_H 144

// MARK: - Front-end buttons
// ACTIVE-HIGH (1 = held) -- the opposite of the GB core's joypad byte. The bit
// positions match walnut's JOYPAD_* so the GB adapter is one inverted store;
// every other core maps from these.
enum {
	EMU_BTN_A      = 0x01,
	EMU_BTN_B      = 0x02,
	EMU_BTN_SELECT = 0x04,
	EMU_BTN_START  = 0x08,
	EMU_BTN_RIGHT  = 0x10,
	EMU_BTN_LEFT   = 0x20,
	EMU_BTN_UP     = 0x40,
	EMU_BTN_DOWN   = 0x80,
};

// The REAL buttons only. Synthetic presses (the Tilt D-Pad) are ORed in on the
// way into the core and never stored here, so hotkeys, edge detection, idle
// detection and gestures always see what the player is actually holding.
static uint8_t emu_btn;       // this frame
static uint8_t emu_btn_prev;  // last frame

// True if ANY button in `b` is held.
static inline bool emu_held(uint8_t b)    { return (emu_btn & b) != 0; }
// Rising edge (pressed this frame, not last frame). Use with ONE button.
static inline bool emu_pressed(uint8_t b) { return (emu_btn & b) && !(emu_btn_prev & b); }
// Swallow buttons: treat them as released this frame AND last frame, so no edge
// fires from them and the core doesn't see them -- used after a menu or gesture
// consumed the press. They come back on the next real read (IOX nINT).
static inline void emu_btn_swallow(uint8_t b) { emu_btn &= (uint8_t)~b; emu_btn_prev &= (uint8_t)~b; }

// MARK: - Core vtable
typedef struct emu_core {
	const char *name;

	// This core's slice of the game-only RAM region (linker_custom.ld): hot code
	// copied in from flash, static state zeroed. Every core's slice is linked at
	// the same addresses, so only the running core's can be resident.
	char       *ram_code_start, *ram_code_end;
	const char *ram_code_source;   // its load image in flash
	char       *ram_bss_start, *ram_bss_end;
	// Buttons the game sees for the next frame (active-high EMU_BTN_* mask).
	void (*set_input)(uint8_t buttons);

	// Frame. frame_begin() runs once per frame BEFORE run_frame(), for work that
	// lives outside the CPU loop (GB: the cart's wall clock). run_frame()
	// emulates exactly one video frame. With frame skip on (turbo, battery save)
	// a core draws only every other frame; it is off by default after a load.
	void (*frame_begin)(void);
	void (*run_frame)(void);
	void (*set_frame_skip)(bool on);

	// Audio. Every core renders exactly AUDIO_SAMPLES stereo int16 frames per
	// call into the front end's buffer: core0 is paced by the I2S drain, so all
	// cores share the same 738-sample frame (roadmap §4).
	void (*audio_init)(void);               // new session: sound chip to power-on state
	void (*audio_render)(int16_t *stereo);  // one frame of AUDIO_SAMPLES stereo frames
	// Battery save: apply this frame's sound-register writes WITHOUT synthesis.
	// Skipping audio outright freezes the sound chip's live state and loses
	// every write made meanwhile (the battery-save APU-freeze bug), so every
	// core must implement this.
	void (*audio_drain)(void);
	// Turbo: fold a skipped frame's sound into the next render (continuous,
	// pitched-up fast-forward audio); reset drops that window when turbo ends.
	void (*audio_extend_window)(void);
	void (*audio_reset_window)(void);

	// True if the GAME reads the accelerometer itself (GB: MBC7 carts such as
	// Kirby Tilt 'n' Tumble). The front end then keeps its own motion features
	// out of the way: no Tilt D-Pad, and the camera gesture stays armed.
	bool (*uses_motion)(void);

	// Saves. Every file goes under emu_dir()/Saves/<game>/ (build_save_path).
	// hold_sd_busy: leave the LCD shut down afterwards (power-off / exit paths
	// that do more SD work next), as the GB save functions always have.
	void (*load_battery)(bool hold_sd_busy);          // .sav into cart RAM, if there is one
	void (*save_battery)(bool hold_sd_busy);          // cart RAM to .sav (no-op without one)
	void (*save_state)(int slot, bool hold_sd_busy);  // slot -1 = the current slot, 0 = auto
	bool (*load_state)(int slot, bool hold_sd_busy);  // false = no usable state (nothing changed)

	// Optional (NULL = none): re-read the real-time clock into the game, on the
	// front end's 20 s RTC tick (GB: MBC3 / Gen 2 cart clocks).
	void (*clock_sync)(void);
	// Leaving the game for the picker: free what the session allocated.
	void (*session_end)(void);

	// Optional (NULL = the loop's own path: audio_render into its buffer, then
	// i2s_dma_write): play this frame's sound on the DAC itself, instead of
	// audio_render + i2s_dma_write. GBA queues it (four half-frame chunks) so a
	// slow frame doesn't run the DAC dry, and fills scanlines while it waits
	// for room. Not used while BT streams (the loop renders and sends, as for
	// every core) or in battery save (audio_drain).
	void (*audio_play)(void);
	// Optional (NULL = the shell's display buffers are always there): the shell
	// is about to draw its UI over the game -- the in-game menu, the idle
	// check-in, the low-battery screen -- and needs lvgl_fb, lv_buf1 and
	// black_fb. ui_end, once show_gui is off again, takes them back. GBA frees
	// them for its own frames and lends them its VRAM while the game is paused.
	void (*ui_begin)(void);
	void (*ui_end)(void);
	// Optional (NULL = sleep_us): the loop's metronome has nothing for core0 to
	// do until deadline_us (time_us_32) -- BT streaming (paced by the ESP's
	// ring) or battery save (the fps cap). GBA fills scanlines meanwhile, as
	// it does while it waits on its own DAC queue: core1 then has that time
	// for the picture. ring: the deadline is the BT ring's (gb_bt_audio_push),
	// called after every send even when it has passed. It jitters by several
	// ms with the sink's bursty drain, and the core may smooth it (GBA does:
	// its picture is drawn a frame behind on core1, and two frames started
	// close together make it drop one).
	void (*idle_until)(uint32_t deadline_us, bool ring);
} emu_core_t;

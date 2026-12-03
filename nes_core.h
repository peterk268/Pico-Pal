// ================================================================
// NES core adapter: implements emu_core.h for cores/nes (nes_api.h).
//
// The NES twin of gg_core.h. The picture goes out as indexed frames (gpu.h
// INDEXED FRAMES, scaled 5:4 by core1) through the same palette-bank helper
// the Master System uses (fb_idx_put_line). Saves reuse gg_core.h's SD helpers
// (gg_sd_open / gg_sd_close / gg_fil_write): same files and conventions as GB,
// under NES/Saves/<game>/. Include AFTER gg_core.h.
// ================================================================
#include "cores/nes/nes_api.h"

// Adapter state: in the NES state slice of the game-only RAM region (zeroed
// whenever the NES core is made resident, see emu_select_core in main.c).
#define NES_FB_BSS(n) __attribute__((section(".game_bss_nes." #n)))

#if ENABLE_LCD && NATIVE_320_OUTPUT
static fb_idx_lines_t nes_lines NES_FB_BSS(nes_lines);

// Called by the NES core for each of the 224 shown lines (nes_api.h). In the
// NES core's slice, like gg_line_out / sms_line_out in theirs.
void __attribute__((section(".game_core_nes.nes_line_out")))
nes_line_out(unsigned line, const uint8_t *idx)
{
	fb_idx_put_line(&nes_lines, line, idx, NES_SCREEN_H, nes_palette(), nes_palette_epoch());
}
_Static_assert(NES_SCREEN_H <= FB_IDX_MAX_H && NES_SCREEN_W == FB_IDX_W,
               "the NES picture fits an indexed frame");
#else
void nes_line_out(unsigned line, const uint8_t *idx)
{
	(void)line; (void)idx;   // no NES picture without NATIVE_320_OUTPUT
}
#endif

// ---- Input / frame / audio ---------------------------------------------
static bool nes_fskip  NES_FB_BSS(nes_fskip);    // frame skip on (turbo / battery save)
static bool nes_fphase NES_FB_BSS(nes_fphase);   // draws every other frame

// The NES pad has exactly the handheld's buttons.
static void nes_core_set_input(uint8_t b)
{
	uint8_t pad = 0;
	if (b & EMU_BTN_A)      pad |= NES_PAD_A;
	if (b & EMU_BTN_B)      pad |= NES_PAD_B;
	if (b & EMU_BTN_SELECT) pad |= NES_PAD_SELECT;
	if (b & EMU_BTN_START)  pad |= NES_PAD_START;
	if (b & EMU_BTN_UP)     pad |= NES_PAD_UP;
	if (b & EMU_BTN_DOWN)   pad |= NES_PAD_DOWN;
	if (b & EMU_BTN_LEFT)   pad |= NES_PAD_LEFT;
	if (b & EMU_BTN_RIGHT)  pad |= NES_PAD_RIGHT;
	nes_set_input(pad);
}

static void nes_core_frame_begin(void) { }   // no wall-clock hardware

static void nes_core_run_frame(void)
{
	bool render = true;
	if (nes_fskip) {
		nes_fphase = !nes_fphase;
		render = nes_fphase;
	}
#if NES_TIMING
	const uint32_t t0 = time_us_32();
#endif
#if ENABLE_LCD && NATIVE_320_OUTPUT
	nes_lines.f = NULL;
	nes_run_frame(render);
	fb_idx_lines_end(&nes_lines);
#else
	nes_run_frame(render);
#endif
#if NES_TIMING
	// Includes the wait for core1 to free the other indexed buffer.
	static uint32_t sum, max, n;
	const uint32_t dt = time_us_32() - t0;
	sum += dt;
	if (dt > max) max = dt;
	if (++n == 300) {
		printf("[NES] frame avg %lu us, max %lu us (of 16735), bad ops %lu\n",
		       (unsigned long)(sum / n), (unsigned long)max, (unsigned long)nes_debug_bad_ops());
		sum = max = n = 0;
	}
#endif
}

// Turbo and battery save skip every other frame; turbo audio switches to
// half-frames so the buffer played every other frame holds both (as GG).
static void nes_core_set_frame_skip(bool on)
{
	nes_fskip = on;
	nes_fphase = false;
	nes_set_audio_turbo(on);
}

static void nes_core_audio_init(void) { }   // nes_load() / nes_reset() reset the APU

static void nes_core_audio_render(int16_t *stereo)
{
	nes_set_audio_synth(true);
	nes_audio_frame(stereo);
}

// Battery save: counters, DMC and IRQs keep running, synthesis stops (nes_api.h).
static void nes_core_audio_drain(void)         { nes_set_audio_synth(false); }
static void nes_core_audio_extend_window(void) { }
static void nes_core_audio_reset_window(void)  { }

static bool nes_core_uses_motion(void)         { return false; }

// ---- Saves -------------------------------------------------------------
#define NES_SAVE_STATE_MAGIC   0x3153454Eu   // 'NES1'
#define NES_SAVE_STATE_VERSION 1u

static void nes_core_load_battery(bool hold_sd_busy)
{
	// Same shape as gg_core_load_battery: gg_sd_close always runs, so the LCD
	// comes back (unless hold_sd_busy) whatever happened in between.
	// The .sav is the core's battery RAM chunks back to back (MMC5: three); a
	// shorter file (an 8 KB save from another emulator) fills what it has.
	gg_sd_job_t j;
	if (gg_sd_open(&j, SAVE_BATTERY, -1, FA_READ) && nes_has_battery()) {
		FSIZE_t left = f_size(j.fil);
		unsigned total = 0;
		bool ok = true;
		size_t size = 0;
		uint8_t *chunk;
		for (unsigned i = 0; ok && left && (chunk = nes_sram_chunk(i, &size)) != NULL; i++) {
			UINT want = (UINT)(left < (FSIZE_t)size ? left : (FSIZE_t)size), br = 0;
			ok = f_read(j.fil, chunk, want, &br) == FR_OK && br == want;
			left -= want;
			total += br;
		}
		if (ok && total) {
			nes_sram_loaded();
			printf("I NES .sav loaded (%u bytes)\n", total);
		}
	}
	gg_sd_close(&j, hold_sd_busy);
}

static void nes_core_save_battery(bool hold_sd_busy)
{
	// Only a battery-backed cartridge whose game wrote its RAM has a save.
	// hold_sd_busy false still means the LCD is RUNNING on return (Exit &
	// Save leaves it shut down for this call to restore; docs/adding-a-core.md).
	if (!nes_sram_in_use()) {
		if (!hold_sd_busy) { shutdown_lcd(false, false); start_lcd(false, false); }
		return;
	}
	gg_sd_job_t j;
	if (gg_sd_open(&j, SAVE_BATTERY, -1, FA_CREATE_ALWAYS | FA_WRITE)) {
		bool ok = true;
		size_t size = 0;
		uint8_t *chunk;
		for (unsigned i = 0; ok && (chunk = nes_sram_chunk(i, &size)) != NULL; i++)
			ok = gg_fil_write(j.fil, chunk, size);
		if (ok) printf("I NES .sav written: %s\n", j.path);
		else printf("E NES .sav write failed: %s\n", j.path);
	}
	gg_sd_close(&j, hold_sd_busy);
}

static void nes_core_save_state(int slot, bool hold_sd_busy)
{
	gg_sd_job_t j;
	if (gg_sd_open(&j, SAVE_STATE, slot, FA_CREATE_ALWAYS | FA_WRITE)) {
		save_state_header_t hdr = {
			.magic = NES_SAVE_STATE_MAGIC, .version = NES_SAVE_STATE_VERSION,
			.payload_size = nes_state_size(), .crc32 = 0 };
		if (gg_fil_write(j.fil, &hdr, sizeof(hdr)) && nes_state_save(gg_fil_write, j.fil))
			printf("I NES state written: %s (%lu bytes)\n", j.path, (unsigned long)hdr.payload_size);
		else
			printf("E NES state write failed: %s\n", j.path);
	}
	gg_sd_close(&j, hold_sd_busy);
}

static bool nes_core_load_state(int slot, bool hold_sd_busy)
{
	bool ok = false;
	gg_sd_job_t j;
	uint8_t *payload = NULL;
	if (gg_sd_open(&j, SAVE_STATE, slot, FA_READ)) {
		save_state_header_t hdr;
		UINT br = 0;
		const uint32_t want = nes_state_size();
		if (f_read(j.fil, &hdr, sizeof(hdr), &br) == FR_OK && br == sizeof(hdr) &&
		    hdr.magic == NES_SAVE_STATE_MAGIC && hdr.version == NES_SAVE_STATE_VERSION &&
		    hdr.payload_size == want && (payload = (uint8_t *)malloc(want)) != NULL) {
			uint32_t got = 0;
			while (got < want) {
				UINT chunk = (UINT)((want - got) > 4096 ? 4096 : (want - got));
				if (f_read(j.fil, payload + got, chunk, &br) != FR_OK || br != chunk) break;
				got += chunk;
				watchdog_update();
			}
			// Applied only once the whole payload is in: a short file changes nothing.
			ok = (got == want) && nes_state_load(payload, want);
		}
		printf("%s NES state %s: %s\n", ok ? "I" : "E", ok ? "loaded" : "NOT loaded", j.path);
	}
	free(payload);
	gg_sd_close(&j, hold_sd_busy);
	return ok;
}

// Fresh ROM: hand the image to the core. Restart Game: a console reset that
// keeps the battery RAM. Either way the scan-out goes to indexed frames
// (Restart Game ended them to blank the picture, fb_clear_front).
static bool nes_session_start(bool restarting)
{
	nes_fskip = false;
	nes_fphase = false;
#if ENABLE_LCD && NATIVE_320_OUTPUT
	nes_lines.f = NULL;
	nes_lines.valid = 0;
	if (!fb_idx_begin()) {
		printf("E NES: no indexed framebuffers\n");
		return false;
	}
#else
	printf("E NES needs NATIVE_320_OUTPUT (settings.h)\n");
	return false;
#endif
	if (restarting) {
		nes_reset();
		return true;
	}
	if (!nes_load(rom, g_rom_size, AUDIO_SAMPLES)) {
		printf("E nes_load failed (%lu-byte ROM): %s\n", (unsigned long)g_rom_size, nes_load_error());
		return false;
	}
	return true;
}

static void nes_core_session_end(void)
{
#if ENABLE_LCD && NATIVE_320_OUTPUT
	fb_idx_end();
#endif
	nes_unload();
}

// The NES core's slice of the game-only RAM region (linker_custom.ld).
extern char __game_core_nes_start__[], __game_core_nes_end__[], __game_core_nes_source__[];
extern char __game_bss_nes_start__[], __game_bss_nes_end__[];

static const emu_core_t nes_core = {
	.name = "NES",
	.ram_code_start  = __game_core_nes_start__,
	.ram_code_end    = __game_core_nes_end__,
	.ram_code_source = __game_core_nes_source__,
	.ram_bss_start   = __game_bss_nes_start__,
	.ram_bss_end     = __game_bss_nes_end__,
	.set_input      = nes_core_set_input,
	.frame_begin    = nes_core_frame_begin,
	.run_frame      = nes_core_run_frame,
	.set_frame_skip = nes_core_set_frame_skip,
	.audio_init          = nes_core_audio_init,
	.audio_render        = nes_core_audio_render,
	.audio_drain         = nes_core_audio_drain,
	.audio_extend_window = nes_core_audio_extend_window,
	.audio_reset_window  = nes_core_audio_reset_window,
	.uses_motion  = nes_core_uses_motion,
	.load_battery = nes_core_load_battery,
	.save_battery = nes_core_save_battery,
	.save_state   = nes_core_save_state,
	.load_state   = nes_core_load_state,
	.clock_sync   = NULL,
	.session_end  = nes_core_session_end,
};

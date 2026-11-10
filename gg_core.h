// ================================================================
// Game Gear + Master System core adapter: implements emu_core.h for cores/gg
// (gg_api.h), which runs both systems.
//
// The GG twin of gb_core.h: video hand-off, input, frame skip, audio (incl.
// turbo and battery save), battery saves, save states and the session start.
// docs/multi-core-roadmap.md Phase 1. The Master System (Phase 3b) shares all
// of it except the picture -- 256 wide, handed over as indexed frames that
// core1 scales (gpu.h INDEXED FRAMES) -- the input (PAUSE) and the session
// start: two emu_core_t instances, gg_core and sms_core, over one code slice.
// ================================================================
#include "cores/gg/gg_api.h"

// Adapter state: in the GG state slice of the game-only RAM region (zeroed
// whenever the GG core is made resident, see emu_select_core in main.c).
#define GG_FB_BSS(n) __attribute__((section(".game_bss_gg." #n)))

#if ENABLE_LCD
_Static_assert(GG_SCREEN_W == EMU_FB_W && GG_SCREEN_H == EMU_FB_H,
               "the Game Gear screen is the front end's 160x144 frame");

// The GG palette as the framebuffer sees it: the core's raw RGB565 with the
// same wash-out / night-warmth transform the CGB palette gets (gpu.h),
// rebuilt only when the core's palette or either setting changes. The core
// bumps its palette epoch while it initialises, so the first line rebuilds.
static uint16_t gg_fb_pal[32]   GG_FB_BSS(gg_fb_pal);
static uint32_t gg_fb_pal_epoch GG_FB_BSS(gg_fb_pal_epoch);
static uint8_t  gg_fb_pal_wash  GG_FB_BSS(gg_fb_pal_wash);
static uint8_t  gg_fb_pal_warm  GG_FB_BSS(gg_fb_pal_warm);

// Called by the GG core for each visible line (gg_api.h). Lives in the GG
// core's slice of the game-only RAM region, like GB's lcd_draw_line.
void __attribute__((section(".game_core_gg.gg_line_out")))
gg_line_out(unsigned line, const uint8_t *idx)
{
	uint16_t *dst = emu_fb_line(line);
	if (!idx) {
		memset(dst, 0, EMU_FB_W * sizeof(uint16_t));
		return;
	}

	const uint32_t epoch = gg_palette_epoch();
	if (epoch != gg_fb_pal_epoch || wash_out_level != gg_fb_pal_wash ||
	    active_warmth != gg_fb_pal_warm) {
		const uint16_t *raw = gg_palette();
		for (int i = 0; i < 32; i++) gg_fb_pal[i] = cgb_wash_rgb565(raw[i]);
		gg_fb_pal_epoch = epoch;
		gg_fb_pal_wash  = wash_out_level;
		gg_fb_pal_warm  = active_warmth;
	}

	for (unsigned x = 0; x < EMU_FB_W; x += 8) {
		dst[x + 0] = gg_fb_pal[idx[x + 0] & 0x1F];
		dst[x + 1] = gg_fb_pal[idx[x + 1] & 0x1F];
		dst[x + 2] = gg_fb_pal[idx[x + 2] & 0x1F];
		dst[x + 3] = gg_fb_pal[idx[x + 3] & 0x1F];
		dst[x + 4] = gg_fb_pal[idx[x + 4] & 0x1F];
		dst[x + 5] = gg_fb_pal[idx[x + 5] & 0x1F];
		dst[x + 6] = gg_fb_pal[idx[x + 6] & 0x1F];
		dst[x + 7] = gg_fb_pal[idx[x + 7] & 0x1F];
	}
}

#if NATIVE_320_OUTPUT
// Master System: each line goes into the indexed frame being drawn, with its
// palette bank (gpu.h INDEXED FRAMES). The frame is opened by its first line
// and published by sms_core_run_frame().
static fb_idx_t *sms_fb        GG_FB_BSS(sms_fb);         // frame being drawn (NULL = none open)
static uint8_t   sms_bank      GG_FB_BSS(sms_bank);       // palette bank lines go to now
static uint32_t  sms_bank_epoch GG_FB_BSS(sms_bank_epoch); // gg_palette_epoch() the bank holds

// gg_fb_pal from the core's palette (shared with the GG path's cache keys).
static void __attribute__((noinline, section(".game_core_gg.sms_pal_refresh")))
sms_pal_refresh(uint32_t epoch)
{
	const uint16_t *raw = gg_palette();
	for (int i = 0; i < 32; i++) gg_fb_pal[i] = cgb_wash_rgb565(raw[i]);
	gg_fb_pal_epoch = epoch;
	gg_fb_pal_wash  = wash_out_level;
	gg_fb_pal_warm  = active_warmth;
}

void __attribute__((section(".game_core_gg.sms_line_out")))
sms_line_out(unsigned line, const uint8_t *idx, unsigned height)
{
	const uint32_t epoch = gg_palette_epoch();
	const bool pal_changed = epoch != gg_fb_pal_epoch || wash_out_level != gg_fb_pal_wash ||
	                         active_warmth != gg_fb_pal_warm;
	if (!sms_fb) {
		// First line of a frame: bank 0 holds the palette it starts with.
		sms_fb = fb_idx_frame_begin(height);
		if (pal_changed) sms_pal_refresh(epoch);
		sms_bank = 0;
		memcpy(sms_fb->lut, gg_fb_pal, sizeof(gg_fb_pal));
		sms_bank_epoch = epoch;
	} else if (pal_changed || epoch != sms_bank_epoch) {
		// Palette changed mid-frame (raster effect): the lines from here on
		// get the next bank. Past the 8th change they share the last one.
		if (pal_changed) sms_pal_refresh(epoch);
		if (sms_bank < 7) sms_bank++;
		memcpy(sms_fb->lut + sms_bank * 32u, gg_fb_pal, sizeof(gg_fb_pal));
		sms_bank_epoch = epoch;
	}
	if (line >= sms_fb->src_h) return;

	uint32_t *dst = (uint32_t *)fb_idx_row(sms_fb, line);
	const uint32_t bank = (uint32_t)sms_bank * 0x20202020u;   // bank << 5 in every byte
	if (!idx) {
		for (unsigned i = 0; i < SMS_SCREEN_W / 4; i++) dst[i] = bank;
		return;
	}
	const uint32_t *src = (const uint32_t *)idx;   // smsBufferLine is word-aligned
	for (unsigned i = 0; i < SMS_SCREEN_W / 4; i += 4) {
		dst[i + 0] = (src[i + 0] & 0x1F1F1F1Fu) | bank;
		dst[i + 1] = (src[i + 1] & 0x1F1F1F1Fu) | bank;
		dst[i + 2] = (src[i + 2] & 0x1F1F1F1Fu) | bank;
		dst[i + 3] = (src[i + 3] & 0x1F1F1F1Fu) | bank;
	}
}
_Static_assert(SMS_SCREEN_MAX_H <= FB_IDX_MAX_H && SMS_SCREEN_W == FB_IDX_W,
               "the Master System picture fits an indexed frame");
#else
void sms_line_out(unsigned line, const uint8_t *idx, unsigned height)
{
	(void)line; (void)idx; (void)height;   // no SMS picture without NATIVE_320_OUTPUT
}
#endif
#endif

// ---- Input / frame / audio ---------------------------------------------
static bool gg_fskip  GG_FB_BSS(gg_fskip);    // frame skip on (turbo / battery save)
static bool gg_fphase GG_FB_BSS(gg_fphase);   // draws every other frame

// EMU_BTN_* -> the Game Gear pad: button 1 is the left one (B), 2 the right (A).
static void gg_core_set_input(uint8_t b)
{
	uint8_t pad = 0;
	if (b & EMU_BTN_UP)    pad |= GG_PAD_UP;
	if (b & EMU_BTN_DOWN)  pad |= GG_PAD_DOWN;
	if (b & EMU_BTN_LEFT)  pad |= GG_PAD_LEFT;
	if (b & EMU_BTN_RIGHT) pad |= GG_PAD_RIGHT;
	if (b & EMU_BTN_B)     pad |= GG_PAD_1;
	if (b & EMU_BTN_A)     pad |= GG_PAD_2;
	gg_set_input(pad, (b & EMU_BTN_START) != 0, false);
}

// Master System: same pad; the console's PAUSE button (an NMI) is START.
static void sms_core_set_input(uint8_t b)
{
	uint8_t pad = 0;
	if (b & EMU_BTN_UP)    pad |= GG_PAD_UP;
	if (b & EMU_BTN_DOWN)  pad |= GG_PAD_DOWN;
	if (b & EMU_BTN_LEFT)  pad |= GG_PAD_LEFT;
	if (b & EMU_BTN_RIGHT) pad |= GG_PAD_RIGHT;
	if (b & EMU_BTN_B)     pad |= GG_PAD_1;
	if (b & EMU_BTN_A)     pad |= GG_PAD_2;
	gg_set_input(pad, false, (b & EMU_BTN_START) != 0);
}

static void gg_core_frame_begin(void) { }   // no wall-clock hardware on the GG

static void gg_core_run_frame(void)
{
	bool render = true;
	if (gg_fskip) {
		gg_fphase = !gg_fphase;
		render = gg_fphase;
	}
	gg_run_frame(render);
#if ENABLE_LCD
	if (render) fb_publish_frame();
#endif
}

static void sms_core_run_frame(void)
{
	bool render = true;
	if (gg_fskip) {
		gg_fphase = !gg_fphase;
		render = gg_fphase;
	}
#if ENABLE_LCD && NATIVE_320_OUTPUT
	sms_fb = NULL;
	gg_run_frame(render);
	if (render && sms_fb) fb_idx_publish();
#else
	gg_run_frame(render);
#endif
}

// Turbo and battery save both skip every other frame. Turbo's audio also
// switches to half-frames (gg_set_audio_turbo): the front end plays one buffer
// per two frames there, and it then holds both -- continuous fast-forward
// sound, as GB's merged APU window gives. In battery save the buffer isn't
// played at all (audio_drain), so the mode doesn't matter there.
static void gg_core_set_frame_skip(bool on)
{
	gg_fskip = on;
	gg_fphase = false;
	gg_set_audio_turbo(on);
}

static void gg_core_audio_init(void) { }   // gg_load() / gg_reset() reset the PSG

static void gg_core_audio_render(int16_t *stereo)
{
	gg_set_audio_synth(true);
	gg_audio_frame(stereo);
}

// Battery save: register writes keep landing, synthesis stops (gg_api.h).
static void gg_core_audio_drain(void)          { gg_set_audio_synth(false); }
static void gg_core_audio_extend_window(void)  { }   // half-frames do the merging
static void gg_core_audio_reset_window(void)   { }   // set_frame_skip(false) does it

static bool gg_core_uses_motion(void)          { return false; }

// ---- Saves -------------------------------------------------------------
// Same files and conventions as the GB saves (sd.h): <dir>/Saves/<game>/
// save.sav and stateN.sta via build_save_path_from_flash(), the LCD shut down
// around the SD work and restarted unless hold_sd_busy. The FIL and path are
// heap allocations: these run from the in-game menu, already deep on an 8 KB
// core stack (feedback: big buffers to the heap).
#define GG_SAVE_STATE_MAGIC   0x31534747u   // 'GGS1'
#define GG_SAVE_STATE_VERSION 1u

typedef struct {
	sd_card_t *sd;
	FIL       *fil;
	char      *path;
	bool       mounted, open;
} gg_sd_job_t;

// Shut the LCD down, mount, build the path and open the file.
static bool gg_sd_open(gg_sd_job_t *j, save_type_t type, int slot, BYTE mode)
{
	memset(j, 0, sizeof(*j));
	shutdown_lcd(false, false);
	j->fil  = (FIL *)malloc(sizeof(FIL));
	j->path = (char *)malloc(PATH_MAX_LEN);
	if (!j->fil || !j->path) return false;
	j->sd = sd_get_by_num(0);
	if (f_mount(&j->sd->fatfs, j->sd->pcName, 1) != FR_OK) return false;
	j->mounted = true;
	if (build_save_path_from_flash(type, j->path, PATH_MAX_LEN, slot) != 0) return false;
	FRESULT fr = f_open(j->fil, j->path, mode);
	if (fr != FR_OK) {
		if (fr != FR_NO_FILE) printf("E GG f_open(%s): %s (%d)\n", j->path, FRESULT_str(fr), fr);
		return false;
	}
	j->open = true;
	return true;
}

static void gg_sd_close(gg_sd_job_t *j, bool hold_sd_busy)
{
	if (j->open) f_close(j->fil);
	if (j->mounted) f_unmount(j->sd->pcName);
	free(j->fil);
	free(j->path);
	if (!hold_sd_busy) start_lcd(false, false);
}

// f_write in 4 KB pieces, petting the watchdog (gg_io_fn).
static bool gg_fil_write(void *ctx, const void *buf, size_t len)
{
	FIL *f = (FIL *)ctx;
	const uint8_t *p = (const uint8_t *)buf;
	while (len) {
		UINT chunk = (UINT)(len > 4096 ? 4096 : len), bw = 0;
		if (f_write(f, p, chunk, &bw) != FR_OK || bw != chunk) return false;
		p += chunk;
		len -= chunk;
		watchdog_update();
	}
	return true;
}

static void gg_core_load_battery(bool hold_sd_busy)
{
	gg_sd_job_t j;
	if (gg_sd_open(&j, SAVE_BATTERY, -1, FA_READ)) {
		size_t size = 0;
		uint8_t *sram = gg_sram(&size);
		const FSIZE_t fsz = f_size(j.fil);
		UINT want = (UINT)(fsz < (FSIZE_t)size ? fsz : (FSIZE_t)size), br = 0;
		if (want && f_read(j.fil, sram, want, &br) == FR_OK && br == want) {
			gg_sram_loaded();
			printf("I GG .sav loaded (%u bytes)\n", (unsigned)br);
		}
	}
	gg_sd_close(&j, hold_sd_busy);
}

static void gg_core_save_battery(bool hold_sd_busy)
{
	// Only a game that switched its cart RAM on has a battery save; most GG
	// games have none, and writing 32 KB of zeroes for them would be noise.
	// The LCD contract still holds with nothing to write: hold_sd_busy false
	// means the LCD is RUNNING when this returns, as after every GB save. Exit
	// & Save relies on it -- the auto-state and backdrop before it leave the
	// LCD shut down (hold_sd_busy true) for this call to bring back; returning
	// early left core1 parked into the picker, which hung (watchdog, BOOTLOG
	// "HANG stage=DISPATCH"). shutdown_lcd() is a no-op on a panel already off.
	if (!gg_sram_in_use()) {
		if (!hold_sd_busy) {
			shutdown_lcd(false, false);
			start_lcd(false, false);
		}
		return;
	}
	gg_sd_job_t j;
	if (gg_sd_open(&j, SAVE_BATTERY, -1, FA_CREATE_ALWAYS | FA_WRITE)) {
		size_t size = 0;
		uint8_t *sram = gg_sram(&size);
		if (gg_fil_write(j.fil, sram, size)) printf("I GG .sav written: %s\n", j.path);
		else printf("E GG .sav write failed: %s\n", j.path);
	}
	gg_sd_close(&j, hold_sd_busy);
}

static void gg_core_save_state(int slot, bool hold_sd_busy)
{
	gg_sd_job_t j;
	if (gg_sd_open(&j, SAVE_STATE, slot, FA_CREATE_ALWAYS | FA_WRITE)) {
		save_state_header_t hdr = {
			.magic = GG_SAVE_STATE_MAGIC, .version = GG_SAVE_STATE_VERSION,
			.payload_size = gg_state_size(), .crc32 = 0 };
		if (gg_fil_write(j.fil, &hdr, sizeof(hdr)) && gg_state_save(gg_fil_write, j.fil))
			printf("I GG state written: %s (%lu bytes)\n", j.path, (unsigned long)hdr.payload_size);
		else
			printf("E GG state write failed: %s\n", j.path);
	}
	gg_sd_close(&j, hold_sd_busy);
}

static bool gg_core_load_state(int slot, bool hold_sd_busy)
{
	bool ok = false;
	gg_sd_job_t j;
	uint8_t *payload = NULL;
	if (gg_sd_open(&j, SAVE_STATE, slot, FA_READ)) {
		save_state_header_t hdr;
		UINT br = 0;
		const uint32_t want = gg_state_size();
		if (f_read(j.fil, &hdr, sizeof(hdr), &br) == FR_OK && br == sizeof(hdr) &&
		    hdr.magic == GG_SAVE_STATE_MAGIC && hdr.version == GG_SAVE_STATE_VERSION &&
		    hdr.payload_size == want && (payload = (uint8_t *)malloc(want)) != NULL) {
			uint32_t got = 0;
			while (got < want) {
				UINT chunk = (UINT)((want - got) > 4096 ? 4096 : (want - got));
				if (f_read(j.fil, payload + got, chunk, &br) != FR_OK || br != chunk) break;
				got += chunk;
				watchdog_update();
			}
			// Applied only once the whole payload is in: a short file changes nothing.
			ok = (got == want) && gg_state_load(payload, want);
		}
		printf("%s GG state %s: %s\n", ok ? "I" : "E", ok ? "loaded" : "NOT loaded", j.path);
	}
	free(payload);
	gg_sd_close(&j, hold_sd_busy);
	return ok;
}

// Fresh ROM: hand the image to the core. Restart Game: a console reset that
// keeps the cart RAM (the battery save), as the GB path keeps its cart RAM.
// The Master System also switches the scan-out to indexed frames (Restart Game
// left it there: fb_clear_front() ended it to blank the picture).
static bool gg_session_start(bool restarting, bool game_gear)
{
	gg_fskip = false;
	gg_fphase = false;
	if (!game_gear) {
#if ENABLE_LCD && NATIVE_320_OUTPUT
		sms_fb = NULL;
		if (!fb_idx_begin()) {
			printf("E SMS: no indexed framebuffers\n");
			return false;
		}
#else
		printf("E SMS needs NATIVE_320_OUTPUT (settings.h)\n");
		return false;
#endif
	}
	if (restarting) {
		gg_reset();
		return true;
	}
	if (!gg_load(rom, g_rom_size, game_gear, AUDIO_SAMPLES)) {
		printf("E gg_load failed (%lu-byte ROM)\n", (unsigned long)g_rom_size);
		return false;
	}
	return true;
}

// Leaving the game: free the core's buffers; the Master System also hands the
// scan-out back to the 160x144 RGB frames.
static void sms_core_session_end(void)
{
#if ENABLE_LCD && NATIVE_320_OUTPUT
	fb_idx_end();
#endif
	gg_unload();
}

// The GG core's slice of the game-only RAM region (linker_custom.ld).
extern char __game_core_gg_start__[], __game_core_gg_end__[], __game_core_gg_source__[];
extern char __game_bss_gg_start__[], __game_bss_gg_end__[];

static const emu_core_t gg_core = {
	.name = "Game Gear",
	.ram_code_start  = __game_core_gg_start__,
	.ram_code_end    = __game_core_gg_end__,
	.ram_code_source = __game_core_gg_source__,
	.ram_bss_start   = __game_bss_gg_start__,
	.ram_bss_end     = __game_bss_gg_end__,
	.set_input      = gg_core_set_input,
	.frame_begin    = gg_core_frame_begin,
	.run_frame      = gg_core_run_frame,
	.set_frame_skip = gg_core_set_frame_skip,
	.audio_init          = gg_core_audio_init,
	.audio_render        = gg_core_audio_render,
	.audio_drain         = gg_core_audio_drain,
	.audio_extend_window = gg_core_audio_extend_window,
	.audio_reset_window  = gg_core_audio_reset_window,
	.uses_motion  = gg_core_uses_motion,
	.load_battery = gg_core_load_battery,
	.save_battery = gg_core_save_battery,
	.save_state   = gg_core_save_state,
	.load_state   = gg_core_load_state,
	.clock_sync   = NULL,
	.session_end  = gg_unload,
};

// Master System: the same core and code slice; picture, PAUSE and session differ.
static const emu_core_t sms_core = {
	.name = "Master System",
	.ram_code_start  = __game_core_gg_start__,
	.ram_code_end    = __game_core_gg_end__,
	.ram_code_source = __game_core_gg_source__,
	.ram_bss_start   = __game_bss_gg_start__,
	.ram_bss_end     = __game_bss_gg_end__,
	.set_input      = sms_core_set_input,
	.frame_begin    = gg_core_frame_begin,
	.run_frame      = sms_core_run_frame,
	.set_frame_skip = gg_core_set_frame_skip,
	.audio_init          = gg_core_audio_init,
	.audio_render        = gg_core_audio_render,
	.audio_drain         = gg_core_audio_drain,
	.audio_extend_window = gg_core_audio_extend_window,
	.audio_reset_window  = gg_core_audio_reset_window,
	.uses_motion  = gg_core_uses_motion,
	.load_battery = gg_core_load_battery,
	.save_battery = gg_core_save_battery,
	.save_state   = gg_core_save_state,
	.load_state   = gg_core_load_state,
	.clock_sync   = NULL,
	.session_end  = sms_core_session_end,
};

// ================================================================
// Game Gear benchmark (roadmap Phase 1, step 2: the go/no-go).
//
// GG_BENCH (settings.h) = 1, then HOLD RIGHT while powering on (not SELECT:
// that enters the bootloader). Instead of
// the home screen this loads the first .gg file in GG/ and plays it -- video
// and buttons, no sound yet -- printing per-frame timing every 5 s. (USB
// serial reconnects after boot, so nothing is printed only once.)
//
// The number that matters is "emu" -- one emulated frame: CPU, VDP, line
// rendering into the framebuffer and the PSG -- against the 16735 us a frame
// has (738 samples at 44.1 kHz). "game lag" counts frames where the GAME ran
// out of time (the frame interrupt did not catch it in its wait loop) --
// slowdown a real Game Gear has too, not ours (gg_api.h gg_debug_vint_pc). Hold SELECT while playing to run uncapped
// and see the top speed (the GBC reference is ~94 fps turbo in Shantae).
// Power switch off = off.
// ================================================================
#if GG_BENCH

extern char __game_core_gg_start__[], __game_core_gg_end__[], __game_core_gg_source__[];
extern char __game_bss_gg_start__[], __game_bss_gg_end__[];

// Copy the GG core's code slice in and zero its state slice (load_game_ram()
// does the same for GB). The shared .game_code part (ROM loader) is not used.
static void gg_bench_load_slice(void)
{
	memcpy(__game_core_gg_start__, __game_core_gg_source__,
	       (size_t)(__game_core_gg_end__ - __game_core_gg_start__));
	memset(__game_bss_gg_start__, 0, (size_t)(__game_bss_gg_end__ - __game_bss_gg_start__));
	__dsb();
	__isb();
}

// First *.gg in GG/ into a heap buffer (PSRAM for anything big), with 16 KB of
// 0xFF after it: the core maps a partial last bank whole (gg_api.h).
static uint8_t *gg_bench_load_rom(size_t *size_out, char *name, size_t name_sz)
{
	uint8_t *rom = NULL;
	shutdown_lcd(false, false);
	sd_card_t *pSD = sd_get_by_num(0);
	if (f_mount(&pSD->fatfs, pSD->pcName, 1) == FR_OK) {
		DIR dir;
		FILINFO fno;
		if (f_findfirst(&dir, &fno, "GG", "*.gg") == FR_OK && fno.fname[0]) {
			snprintf(name, name_sz, "%s", fno.fname);
			char path[300];
			snprintf(path, sizeof(path), "GG/%s", fno.fname);
			FIL fil;
			if (f_open(&fil, path, FA_READ) == FR_OK) {
				const size_t size = (size_t)f_size(&fil);
				rom = (uint8_t *)malloc(size + 0x4000);
				UINT br = 0;
				if (rom && f_read(&fil, rom, (UINT)size, &br) == FR_OK && br == size) {
					memset(rom + size, 0xFF, 0x4000);
					*size_out = size;
				} else {
					free(rom);
					rom = NULL;
				}
				f_close(&fil);
			}
		}
		f_closedir(&dir);
		f_unmount(pSD->pcName);
	}
	start_lcd(false, false);
	return rom;
}

static void gg_bench_run(void)
{
	char name[256] = "";
	size_t size = 0;

	gg_bench_load_slice();
	uint8_t *rom = gg_bench_load_rom(&size, name, sizeof(name));
	const bool ok = rom && gg_load(rom, size, true, AUDIO_SAMPLES);

	__atomic_store_n(&emu_active, false, __ATOMIC_RELEASE);   // no CRT effects
	__atomic_store_n(&show_gui, false, __ATOMIC_RELEASE);     // core1 shows the game frames

	static int16_t audio[GG_MAX_AUDIO_SAMPLES * 2] __attribute__((section(".game_bss_gg.bench_audio")));
	uint32_t frames = 0, emu_sum = 0, emu_max = 0, audio_sum = 0, wall_frames = 0, lag = 0;
	uint32_t window_start = time_us_32();
	uint32_t next_frame = window_start;
	uint8_t pad = 0;
	bool start = false;

	while (true) {
		if (!gpio_read(GPIO_SW_OUT)) {          // power switch off
			release_power();
			sleep_ms(100);
			watchdog_reboot(0, 0, 0);
		}

		const uint32_t now = time_us_32();
		if (now - window_start >= 5000000u) {
			if (!ok) {
				printf("[GG bench] %s\n", rom ? "gg_load failed (out of heap for the tile cache / cart RAM?)"
				                               : "no ROM: put a .gg file in the GG/ folder on the SD card");
			} else if (frames) {
				const uint32_t avg = emu_sum / frames;
				printf("[GG bench] %s (%u KB): emu avg %lu us max %lu us of 16735 (%lu%%) -> "
				       "uncapped ~%lu fps | audio %lu us | shown %lu fps | game lag %lu/%lu\n",
				       name, (unsigned)(size / 1024), (unsigned long)avg, (unsigned long)emu_max,
				       (unsigned long)(avg * 100u / 16735u), (unsigned long)(avg ? 1000000u / avg : 0),
				       (unsigned long)(audio_sum / frames),
				       (unsigned long)(wall_frames * 1000000ull / (now - window_start)),
				       (unsigned long)lag, (unsigned long)frames);
			}
			frames = emu_sum = emu_max = audio_sum = wall_frames = lag = 0;
			window_start = now;
		}
		if (!ok) {
			sleep_ms(50);
			continue;
		}

		// Buttons: D-pad and A/B/START on the IOX (re-read on nINT), SELECT direct.
		if (!gpio_read(GPIO_IOX_nINT)) {
			read_io_expander_states(0);
			pad = 0;
			if (!gpio_read(IOX_B_UP))    pad |= GG_PAD_UP;
			if (!gpio_read(IOX_B_DOWN))  pad |= GG_PAD_DOWN;
			if (!gpio_read(IOX_B_LEFT))  pad |= GG_PAD_LEFT;
			if (!gpio_read(IOX_B_RIGHT)) pad |= GG_PAD_RIGHT;
			if (!gpio_read(IOX_B_A))     pad |= GG_PAD_2;   // GG 2 = A (right)
			if (!gpio_read(IOX_B_B))     pad |= GG_PAD_1;   // GG 1 = B (left)
			start = !gpio_read(IOX_B_START);
		}
		const bool uncapped = !gpio_read(GPIO_B_SELECT);
		gg_set_input(pad, start, false);

		const uint32_t t0 = time_us_32();
		gg_run_frame(true);
		fb_publish_frame();
		const uint32_t t1 = time_us_32();
		gg_audio_frame(audio);   // computed (cost measured), not played yet
		const uint32_t t2 = time_us_32();

		// Lag frame: the frame interrupt caught the CPU somewhere other than the
		// game's wait loop -- learned as the PC it is usually caught at.
		{
			static uint32_t cand_pc[8], cand_n[8];
			const uint32_t pc = gg_debug_vint_pc();
			int slot = -1, best = 0;
			for (int i = 0; i < 8; i++) {
				if (cand_n[i] && cand_pc[i] == pc) slot = i;
				if (cand_n[i] > cand_n[best]) best = i;
			}
			if (slot < 0) {   // new PC: take an empty or the least-seen slot
				slot = 0;
				for (int i = 1; i < 8; i++) if (cand_n[i] < cand_n[slot]) slot = i;
				cand_pc[slot] = pc;
				cand_n[slot] = 0;
			}
			cand_n[slot]++;
			const uint32_t idle = cand_pc[best];
			if (cand_n[best] >= 60 && (pc > idle + 16 || pc + 16 < idle)) lag++;
		}

		const uint32_t emu = t1 - t0;
		emu_sum += emu;
		if (emu > emu_max) emu_max = emu;
		audio_sum += t2 - t1;
		frames++;
		wall_frames++;

		// Normal speed: one frame per 738 samples' worth of time.
		next_frame += 16735u;
		const int32_t wait = (int32_t)(next_frame - time_us_32());
		if (uncapped || wait < -100000) next_frame = time_us_32();
		else if (wait > 0) sleep_us((uint32_t)wait);
	}
}

#endif // GG_BENCH

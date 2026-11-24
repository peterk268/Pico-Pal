// ================================================================
// Emerald device benchmark (docs/gba-emerald.md section 11, E3 step 2).
//
// GBA_BENCH (settings.h) = 1, then HOLD LEFT while powering on (RIGHT is the
// GG bench; never SELECT: that enters the bootloader). It needs on the SD card:
//   GBA/emerald.pp   the recompiled image, made on the PC from your own ROM:
//                    tools/gba_host/gba_host ROM tools/gba_host/boot.script \
//                        --rt tools/gba_recipe/out/emerald_usa.recipe --pp-out emerald.pp
//   GBA/<name>.gba   your Pokemon Emerald (US) ROM
//   GBA/*.sav        optional: the first one is loaded (read only) so CONTINUE works
// It plays the first .gba in GBA/ outside the games loop, on the same code as
// a games-loop session (gba_core.h: the machine's memory, the sound's queue;
// gba_video.h: the picture on core1), and prints every 5 s (USB serial
// reconnects after boot): frame timing, the display's and the sound's health,
// the per-part split, where everything landed. Since phase 4 the ROM picker
// launches Emerald into the games loop; this is for measurements only.
// Buttons: A B START SELECT D-pad. Power switch off = off.
// ================================================================

#if GBA_BENCH
#if LIB_PICO_STDIO_UART
#include "pico/stdio_uart.h"   // stdio_uart: switched off in gba_bench_run
#endif

// (gba_load_msg / gba_load_info, gba_load.h: the load's result and details,
// reprinted every 5 s)
static uint32_t gba_bench_us(void) { return time_us_32(); }

// What the DAC is set to, read back over I2C (with the load summary): a silent
// speaker shows as a difference between L and R in power, mute or volume.
static void gba_audio_dump(void)
{
	uint8_t path = 0, mute = 0, vl = 0, vr = 0, cls = 0, spl = 0, spr = 0, al = 0, ar = 0;
	dac_i2c_read(0, 0x3F, &path, 1);   // D7/D6: L/R DAC powered
	dac_i2c_read(0, 0x40, &mute, 1);   // D3/D2: L/R DAC muted
	dac_i2c_read(0, 0x41, &vl, 1);     // digital volume
	dac_i2c_read(0, 0x42, &vr, 1);
	dac_i2c_read(1, 0x20, &cls, 1);    // D7/D6: L/R class-D powered
	dac_i2c_read(1, 0x2A, &spl, 1);    // D2: speaker driver unmuted, D4-D3 gain
	dac_i2c_read(1, 0x2B, &spr, 1);
	dac_i2c_read(1, 0x26, &al, 1);     // D7: routed, D6-D0 attenuation (0 = 0 dB)
	dac_i2c_read(1, 0x27, &ar, 1);
	printf("[GBA bench] DAC: L/R DAC %s/%s, muted %s/%s, digital vol 0x%02x/0x%02x | class-D %s/%s, "
	       "speaker driver %s/%s (0x%02x/0x%02x), speaker analog vol 0x%02x/0x%02x | headphones %s, channels %d (mono %d)\n",
	       path & 0x80 ? "on" : "OFF", path & 0x40 ? "on" : "OFF", mute & 0x08 ? "YES" : "no", mute & 0x04 ? "YES" : "no",
	       vl, vr, cls & 0x80 ? "on" : "OFF", cls & 0x40 ? "on" : "OFF", spl & 0x04 ? "unmuted" : "MUTED",
	       spr & 0x04 ? "unmuted" : "MUTED", spl, spr, al, ar, headphones_present ? "in" : "out", (int)g_channel_mode,
	       (int)g_mono_audio);
}

#if GBA_PROFILE
// Per-part split of the frames in one 5 s window (gba.h GBA_PROF_*): cycles as
// us per frame, XIP-cache misses (flash code + PSRAM/flash data) per frame,
// and how often each part was entered per frame.
static void gba_bench_print_split(uint32_t frames, uint32_t frame_us)
{
	static const char *const names[GBA_PROF_N] = { "sched", "interp", "native", "slow", "bios", "dma", "apu", "ppu",
	                                               "wait" };
	const uint32_t mhz = clock_get_hz(clk_sys) / 1000000u;
	char us[240], miss[240], calls[160];
	int nu = 0, nm = 0, nc = 0;
	uint32_t sum_us = 0, acc = 0, hit = 0;
	for (int b = 0; b < GBA_PROF_N; b++) {
		const gba_prof_bucket_t *p = &gba_prof[b];
		const uint32_t u = p->cyc / mhz / frames;
		sum_us += u;
		acc += p->acc;
		hit += p->hit;
		nu += snprintf(us + nu, sizeof us - nu, "%s %lu, ", names[b], (unsigned long)u);
		nm += snprintf(miss + nm, sizeof miss - nm, "%s %lu, ", names[b], (unsigned long)((p->acc - p->hit) / frames));
		if (b != GBA_PROF_SCHED)
			nc += snprintf(calls + nc, sizeof calls - nc, "%s %lu, ", names[b], (unsigned long)(p->n / frames));
	}
	printf("[GBA bench] us/frame: %s= %lu of %lu measured\n", us, (unsigned long)sum_us, (unsigned long)frame_us);
	printf("[GBA bench] XIP misses/frame: %s| hit rate %lu%% of %lu accesses/frame | entered/frame: %s\n", miss,
	       (unsigned long)(acc ? (uint64_t)hit * 100u / acc : 0), (unsigned long)(acc / frames), calls);
	memset(gba_prof, 0, sizeof gba_prof);
}

// Restart the bucket clocks without charging anything (between frames: the
// bench's own button reads and printing stay out of the split).
static void gba_bench_prof_rebase(void)
{
	gba_prof_cur = GBA_PROF_SCHED;
	gba_prof_c0 = GBA_PROF_REG(PPB_BASE + M33_DWT_CYCCNT_OFFSET);
	// The XIP counters stop at 0xFFFFFFFF instead of wrapping (~30 s at this
	// rate; run 5's later windows read garbage): clear them every frame
	// (writing any value clears)
	GBA_PROF_REG(XIP_CTRL_BASE + XIP_CTR_ACC_OFFSET) = 0;
	GBA_PROF_REG(XIP_CTRL_BASE + XIP_CTR_HIT_OFFSET) = 0;
	gba_prof_a0 = GBA_PROF_REG(XIP_CTRL_BASE + XIP_CTR_ACC_OFFSET);
	gba_prof_h0 = GBA_PROF_REG(XIP_CTRL_BASE + XIP_CTR_HIT_OFFSET);
}
#endif

// The first .gba in GBA/. Never returns; the power switch ends it.
static void gba_bench_run(void)
{
#if LIB_PICO_STDIO_UART
	// printf also goes to UART0, whose TX pin (GPIO0) becomes the PSRAM chip
	// select at boot: nothing comes out, yet every character still blocks ~87 us
	// at 115200 baud -- ~130 ms per 5 s report, a visible freeze. USB only here.
	stdio_set_driver_enabled(&stdio_uart, false);
#endif
	// The bench runs before load_game_ram(): the core's code slice is copied
	// in here (gba_machine_load zeroes the state slice).
	memcpy(__game_core_gba_start__, __game_core_gba_source__,
	       (size_t)(__game_core_gba_end__ - __game_core_gba_start__));
	__dsb();
	__isb();
	gba_clock_read();
	gba_t *g = gba_machine_load(NULL, true);
	if (g) {   // your battery save, the first GBA/*.sav (the 128 KB flash chip), so Continue works. Read only.
		DIR dir;
		FILINFO fno;
		FIL fil;
		if (f_mount(&sd_get_by_num(0)->fatfs, sd_get_by_num(0)->pcName, 1) == FR_OK) {
			if (f_findfirst(&dir, &fno, "GBA", "*.sav") == FR_OK && fno.fname[0]) {
				char path[300];
				snprintf(path, sizeof path, "GBA/%s", fno.fname);
				UINT br = 0;
				if (f_open(&fil, path, FA_READ) == FR_OK) {
					if (f_size(&fil) >= GBA_FLASH_SIZE && f_read(&fil, g->flash, GBA_FLASH_SIZE, &br) == FR_OK &&
					    br == GBA_FLASH_SIZE)
						GBA_INFO("save: %s loaded (read only)\n", fno.fname);
					else
						GBA_INFO("save: %s is smaller than a 128 KB flash save: ignored\n", fno.fname);
					f_close(&fil);
				}
			} else {
				GBA_INFO("save: none in GBA/ (new game only)\n");
			}
			f_closedir(&dir);
			f_unmount(sd_get_by_num(0)->pcName);
		}
	}
	__atomic_store_n(&emu_active, false, __ATOMIC_RELEASE);   // not a game session: no CRT effects
	gba_prof_now = gba_bench_us;
#if GBA_PROFILE
	// the M33's DWT cycle counter clocks the split
	GBA_PROF_REG(PPB_BASE + M33_DEMCR_OFFSET) |= M33_DEMCR_TRCENA_BITS;
	GBA_PROF_REG(PPB_BASE + M33_DWT_CTRL_OFFSET) |= M33_DWT_CTRL_CYCCNTENA_BITS;
	const bool have_cyccnt = !(GBA_PROF_REG(PPB_BASE + M33_DWT_CTRL_OFFSET) & M33_DWT_CTRL_NOCYCCNT_BITS);
	memset(gba_prof, 0, sizeof gba_prof);
#endif

	uint32_t frames = 0, sum = 0, max = 0, ppu = 0, window_start = time_us_32();
	uint64_t entries0 = 0, slow0 = 0, tpeek0 = 0, twait0 = 0;
	uint16_t keys = 0;
	uint32_t waits0 = 0, over0 = 0, core1_0 = 0;
	uint32_t reports = 0, print_us = 0;      // print_us: how long the last report took to print
	// The picture: the panel back on, and core1 the shell's again (main_core1:
	// render_loop), which hands its loop to the GBA picture (gba_video.h) --
	// it feeds the panel and draws the lines, so the PPU stays on core1.
	// Buttons play the game, and the sound is on.
	uint32_t flips0 = 0, repeats0 = 0, scan_in0 = 0, scan_out0 = 0, scan_c00 = 0, skipped0 = 0, late0 = 0, conv0 = 0;
	if (g) {
		gba_audio_start(g);
		gba_set_defer(g, true);
		gba_video_begin(g, gba_defer);
		// The menu is shut, as at the games loop's restart_rom (lvgl_setup
		// turned show_gui on at boot): else render_loop keeps core1 drawing the
		// UI, and core0 waits forever on its first sync for lines nobody draws.
		__atomic_store_n(&show_gui, false, __ATOMIC_RELEASE);
		start_lcd(false, true);                  // panel up; core1 relaunched (the load reset it)
	}

	while (true) {
		if (!gpio_read(GPIO_SW_OUT)) {          // power switch off
			release_power();
			sleep_ms(100);
			watchdog_reboot(0, 0, 0);
		}
		if (!g) {
			if (time_us_32() - window_start >= 5000000u) {
				if (gba_load_info[0]) printf("[GBA bench] %s", gba_load_info);
				printf("[GBA bench] %s\n", gba_load_msg);
				window_start = time_us_32();
			}
			sleep_ms(50);
			continue;
		}
		// Buttons: D-pad and A/B/START on the IOX (re-read on nINT), SELECT direct.
		if (!gpio_read(GPIO_IOX_nINT)) {
			read_io_expander_states(0);
			keys = 0;
			if (!gpio_read(IOX_B_UP))    keys |= GBA_KEY_UP;
			if (!gpio_read(IOX_B_DOWN))  keys |= GBA_KEY_DOWN;
			if (!gpio_read(IOX_B_LEFT))  keys |= GBA_KEY_LEFT;
			if (!gpio_read(IOX_B_RIGHT)) keys |= GBA_KEY_RIGHT;
			if (!gpio_read(IOX_B_A))     keys |= GBA_KEY_A;
			if (!gpio_read(IOX_B_B))     keys |= GBA_KEY_B;
			if (!gpio_read(IOX_B_START)) keys |= GBA_KEY_START;
		}
		g->keys = (uint16_t)(keys | (!gpio_read(GPIO_B_SELECT) ? GBA_KEY_SELECT : 0));

		// frame skip: core1 still owes too much of the last frame for this one
		// to be drawn in time without making core0 (and so the sound) wait
		gba_defer->skip_frame =
		    __atomic_load_n(&gba_defer->cap_seq, __ATOMIC_RELAXED) -
		    __atomic_load_n(&gba_defer->done_seq, __ATOMIC_ACQUIRE) > GBA_SKIP_BACKLOG;
		gba_prof_ppu = 0;
#if GBA_PROFILE
		gba_bench_prof_rebase();
#endif
		const uint32_t t0 = time_us_32();
		gba_run_frame(g);
		const uint32_t dt = time_us_32() - t0;
#if GBA_PROFILE
		(void)gba_prof_switch(GBA_PROF_SCHED);   // the frame's tail
#endif
		sum += dt;
		ppu += gba_prof_ppu;
		if (dt > max) max = dt;
		frames++;
		// the sound: blocks until the last frame's buffer has played (the pace)
		gba_audio_out(g);
		read_volume(&i2s_config);   // the wheel, mute and the headphone jack, as in the games loop

		// The report, every 5 s, in the slack before the next frame (core0
		// would only wait for room in the audio queue there). The long load summary
		// only every 12th report (once a minute).
		const uint32_t win_us = time_us_32() - window_start;
		if (win_us < 5000000u) continue;
		const uint32_t p0 = time_us_32();
		if (gba_load_info[0] && reports % 12 == 0) printf("[GBA bench] %s", gba_load_info);
		if (gba_audio_ok && reports % 12 == 0) gba_audio_dump();
		reports++;
		const uint32_t avg = sum / frames;
		const bool on1 = g->ppu_defer != NULL;
		printf("[GBA bench] === PPU on %s === frame avg %lu us max %lu us of 16735 (%lu%%) -> ~%lu fps uncapped | "
		       "PPU %lu us, game %lu us | per frame: %lu native entries, %lu slow calls, %lu fast timer reads, %lu "
		       "timer-wait laps skipped | %s\n",
		       on1 ? "core1" : "core0", (unsigned long)avg, (unsigned long)max, (unsigned long)(avg * 100u / 16735u),
		       (unsigned long)(avg ? 1000000u / avg : 0), (unsigned long)(ppu / frames),
		       (unsigned long)((sum - ppu) / frames),
		       (unsigned long)((gba_rt.st.entries - entries0) / frames),
		       (unsigned long)((gba_rt.st.slow - slow0) / frames),
		       (unsigned long)((gba_rt.st.tpeek - tpeek0) / frames),
		       (unsigned long)((g->twait_skipped - twait0) / frames), gba_load_msg);
		if (on1) {
			const uint32_t mhz = clock_get_hz(clk_sys) / 1000000u;
			const uint32_t s_in = gba_vid.scan_cyc_in - scan_in0, s_out = gba_vid.scan_cyc_out - scan_out0;
			const uint32_t s_c0 = gba_vid.scan_cyc_c0 - scan_c00;   // core0's share (in its waits)
			const uint32_t ppu_cyc = gba_vid.core1_cyc - core1_0 - s_in;
			const uint32_t shown = gba_vid.flips - flips0;
			const uint32_t not_drawn = gba_defer->skipped - skipped0;
			const uint32_t drawn = frames > not_drawn ? frames - not_drawn : 1;
			const uint32_t conv = gba_vid.conv_cyc - conv0;
			const uint64_t busy = (uint64_t)ppu_cyc + s_in + s_out + conv, all = (uint64_t)win_us * mhz;
			const uint32_t fps10 = (uint32_t)((uint64_t)shown * 10000000u / win_us);
			printf("[GBA bench] display: %lu frames shown in %lu ms = %lu.%lu fps, %lu repeats (a frame shown a 3rd time: "
			       "late), %lu of %lu frames not drawn (frame skip) | core1: PPU %lu us + rows to RGB565 %lu us per drawn "
			       "frame, scanout %lu us per frame, idle %lu%% | scanout %lu us per frame, %lu%% of it by core0 | "
			       "core0 waited for core1 %lu times, VRAM log full %lu times | last report printed in %lu us\n",
			       (unsigned long)shown, (unsigned long)(win_us / 1000), (unsigned long)(fps10 / 10),
			       (unsigned long)(fps10 % 10), (unsigned long)(gba_vid.repeats - repeats0),
			       (unsigned long)not_drawn, (unsigned long)frames,
			       (unsigned long)(ppu_cyc / mhz / drawn), (unsigned long)(conv / mhz / drawn),
			       (unsigned long)((s_in + s_out) / mhz / frames),
			       (unsigned long)(busy < all ? 100u - (uint32_t)(busy * 100u / all) : 0u),
			       (unsigned long)(((uint64_t)s_in + s_out + s_c0) / mhz / frames),
			       (unsigned long)(s_in + s_out + s_c0 ? (uint64_t)s_c0 * 100u / ((uint64_t)s_in + s_out + s_c0) : 0u),
			       (unsigned long)(gba_defer->waits - waits0), (unsigned long)(gba_defer->overflows - over0),
			       (unsigned long)print_us);
			if (gba_audio_ok)
				printf("[GBA bench] sound: %lu Hz, %lu frames run in %lu ms = %lu.%lu fps (the audio clock), %lu underruns "
				       "(the 33 ms queue ran dry: a gap), shortest wait for room %lu us\n",
				       (unsigned long)i2s_config.sample_freq, (unsigned long)frames, (unsigned long)(win_us / 1000),
				       (unsigned long)((uint64_t)frames * 10000000u / win_us / 10),
				       (unsigned long)((uint64_t)frames * 10000000u / win_us % 10),
				       (unsigned long)(gba_audio_late - late0),
				       (unsigned long)(gba_audio_slack_min == UINT32_MAX ? 0 : gba_audio_slack_min));
			else
				printf("[GBA bench] sound: off (dma_buf is %lu words, not %lu)\n", (unsigned long)i2s_config.dma_trans_count,
				       (unsigned long)(g->apu.spf * I2S_DMA_WORDS_PER_FRAME));
		}
#if GBA_PROFILE
		if (have_cyccnt) gba_bench_print_split(frames, avg);
		else printf("[GBA bench] no DWT cycle counter on this core: per-part split unavailable\n");
#endif
		flips0 = gba_vid.flips;
		repeats0 = gba_vid.repeats;
		scan_in0 = gba_vid.scan_cyc_in;
		scan_out0 = gba_vid.scan_cyc_out;
		scan_c00 = gba_vid.scan_cyc_c0;
		conv0 = gba_vid.conv_cyc;
		skipped0 = gba_defer->skipped;
		late0 = gba_audio_late;
		gba_audio_slack_min = UINT32_MAX;
		frames = sum = max = ppu = 0;
		entries0 = gba_rt.st.entries;
		slow0 = gba_rt.st.slow;
		tpeek0 = gba_rt.st.tpeek;
		twait0 = g->twait_skipped;
		waits0 = gba_defer->waits;
		over0 = gba_defer->overflows;
		core1_0 = gba_vid.core1_cyc;
		print_us = time_us_32() - p0;
		window_start = time_us_32();
	}
}


#endif // GBA_BENCH

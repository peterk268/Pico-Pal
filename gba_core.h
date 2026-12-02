#pragma once
// ================================================================
// GBA core adapter: implements emu_core.h for cores/gba -- Pokemon Emerald
// (US) only, recompiled (docs/gba-emerald.md §17, phase 4).
//
// What a session is made of, and where each part lives:
//   gba_load.h   the checks, the recompiled image in the flash slot and the
//                ROM's chunks (PSRAM, then flash), behind a flash cache tag
//   gba_video.h  the picture: core1 draws the PPU's lines, scales them 4:3
//                and flips its own two frames (gpu.h fb_ext)
//   here         the machine's memory (gba_machine_load / _free, shared with
//                the bench), the sound's DMA queue (also shared), the clock,
//                and the vtable: input, frame skip, sound, .sav, states, the
//                UI's buffers, the session's start and end
//
// The shell's display buffers (fb0-fb2, lvgl_fb, lv_buf1, black_fb, ~280 KB)
// are freed for the session: the machine needs that SRAM. The UI the shell
// draws over the game borrows VRAM's block while the game is paused
// (ui_begin / ui_end), and session_end puts the shell's buffers back.
// ================================================================

#include <stdarg.h>

// ---------------------------------------------------------------- the clock
// The core's two host hooks (cores/gba/gba.h). Always defined: the core's
// files are in every build (unreferenced without ENABLE_GBA or GBA_BENCH, so
// the linker drops them).
//
// The cart's RTC runs on the system clock (sd_wall_clock_unix: local time,
// counted as if UTC, as the device has no time zone) plus the offset the game
// set (gba_t.rtc.time_offset, in the .sav's footer). The clock is read over
// I2C at the session's start and on the shell's 20 s tick (clock_sync), and
// counted on time_us_64 in between: the game reads the RTC often.
#define GBA_CLOCK_FALLBACK 1767225600u   // 2026-01-01 00:00: the system clock can't be read
static uint32_t gba_clock_base;          // seconds at gba_clock_us
static uint64_t gba_clock_us;

uint32_t gba_host_unix_time(void)
{
	return gba_clock_base + (uint32_t)((time_us_64() - gba_clock_us) / 1000000u);
}

void gba_host_log(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
}

#if GBA_BENCH && !ENABLE_GBA
#error "the GBA bench (GBA_BENCH) runs on the GBA session's code: it needs ENABLE_GBA"
#endif

#if ENABLE_GBA
static void gba_clock_read(void)
{
	uint32_t t = sd_wall_clock_unix();
	if (!t) t = gba_clock_base ? gba_host_unix_time() : GBA_CLOCK_FALLBACK;   // keep counting
	gba_clock_base = t;
	gba_clock_us = time_us_64();
}
#endif

#if ENABLE_GBA
#include "gba_load.h"        // the checks, the slot, the cache tag, the image + ROM loaders
#include "gba_video.h"       // the picture on core1
#include "cores/gba/gba_mp2k.h"   // Emerald's music mixed at the output rate (MP2K HLE)

// ---------------------------------------------------------------- the machine
// The game-only RAM region (linker_custom.ld): the core's slices, and the
// parts no GBA slice uses, which take EWRAM's hottest pages.
extern char __game_ram_start__[], __game_ram_end__[];
extern char __game_code_start__[], __game_code_end__[], __game_code_source__[];
extern char __game_core_start__[], __game_core_end__[], __game_bss_end__[];
extern char __game_core_gba_start__[], __game_core_gba_end__[], __game_core_gba_source__[];
extern char __game_bss_gba_start__[], __game_bss_gba_end__[];
// The scratch banks' linked contents end here (empty today: their pages go to EWRAM)
extern char __scratch_x_end__[], __scratch_y_end__[];

// The machine's two biggest hot structs, in the core's state slice (GBA_BSS)
static gba_t gba_gs GBA_BSS(gba_gs);
static gba_rec_ctx_t gba_ctx_s GBA_BSS(gba_ctx_s);
static gba_t *gba_g;                         // the running machine; NULL: none
// Session-only state below sits in the state slice's slack (GBA_BSS): no
// .bss for other apps, and the SRAM heap a session has is that much bigger
// (run 22: EWRAM's 3rd SRAM page cleared its threshold by 60 B). Zeroed by
// gba_machine_load, set while it places the machine.
static gba_ppu_defer_t *gba_defer GBA_BSS(gba_defer);   // its deferred PPU (core1 draws)
#define GBA_DEFER_STAGE (64u * 1024u)                        // its stage for DMAs into VRAM (PSRAM)
static gba_rt_t gba_rt;                      // the recompiled code's runtime
static gba_rt_addrs_t gba_rt_addrs;          // kept: switching the PPU between cores rebuilds the region tables
static gba_rom_map_t gba_map GBA_BSS(gba_map);   // (the state slice's slack: no .bss for other apps)
static uint32_t gba_idle_pc GBA_BSS(gba_idle_pc), gba_twait_pc GBA_BSS(gba_twait_pc);   // from the image (.pp): put back after a reset
static void (*gba_enter)(gba_rec_ctx_t *, uint32_t) GBA_BSS(gba_enter);
static void gba_exec(gba_rec_ctx_t *ctx, uint32_t host_pc) { gba_enter(ctx, host_pc); }
// What the machine holds, for gba_machine_free
static uint8_t *gba_vram GBA_BSS(gba_vram), *gba_save GBA_BSS(gba_save), *gba_bios GBA_BSS(gba_bios),
               *gba_zero GBA_BSS(gba_zero), *gba_ff GBA_BSS(gba_ff);
static uint8_t *gba_vram_stash GBA_BSS(gba_vram_stash);   // PSRAM: VRAM while the UI borrows its block (ui_begin)
static uint8_t *gba_ew_page[GBA_EWRAM_PAGES] GBA_BSS(gba_ew_page);
static uint64_t gba_ew_malloced GBA_BSS(gba_ew_malloced);   // bit i: page i is a heap block (else part of the game region)
static bool gba_used_shared_code;            // an EWRAM page sits where the games path's shared code goes
static int gba_ew_sram;                      // EWRAM pages that got SRAM

// EWRAM pages in measured order of use, hottest first (host memory profile:
// new game + a wild battle, 22k frames). 90% of all accesses fall in the
// first 4 (sprites, palette buffers, one heap page), 99% in the first 25,
// 99.9% in the first 44; the last 10 were never touched.
static const uint8_t gba_ewram_hot[GBA_EWRAM_PAGES] = {
	33, 55, 32,  2,  3, 59, 36,  0, 58,  1, 15, 56, 57, 38, 16, 60,
	37,  4, 34,  7, 50,  5,  6, 28,  8,  9, 14, 10, 39, 40, 48, 47,
	46, 45, 44, 43, 42, 41, 49, 51, 12, 11, 17, 22, 18, 13, 54, 53,
	52, 20, 19, 21, 29, 35, 63, 62, 61, 31, 30, 27, 26, 25, 24, 23,
};
// Left free for the firmware (printf, USB, saves...). Was 12 KB; run 48
// measured what a session takes on top of its set-up use: +1,584 B playing,
// +4,040 B after an in-game save, a screenshot and a save state. 6 KB = 1.5x.
#define GBA_SRAM_RESERVE (6u * 1024u)

// The main PSRAM pool (never SRAM), else whatever malloc finds.
static void *gba_psram_alloc(size_t n)
{
	void *p = sfe_mem_psram_malloc(n);
	return p ? p : malloc(n);
}

// Draw on core1 (deferred) or at once on core0. Between frames only: drains
// first, then rebuilds the native code's region tables (video memory goes
// through C while deferred).
static void gba_set_defer(gba_t *g, bool on)
{
	if (on == (g->ppu_defer != NULL)) return;
	gba_ppu_sync(g);
	if (on) {
		gba_defer->vblank = 0;
		gba_defer->log_n = 0;
		gba_defer->stage_used = 0;
	}
	__atomic_store_n(&g->ppu_defer, on ? gba_defer : NULL, __ATOMIC_RELEASE);
	gba_rt_init(&gba_rt, g, (const uint8_t *)(XIP_BASE + GBA_SLOT_OFF), &gba_ctx_s, &gba_rt_addrs, gba_exec);
}

// Back to power-on (Restart Game, a state that failed part way): the save
// chip is wiped too -- the caller reloads the .sav. Call with core1 away from
// the picture (shutdown_lcd): the reset rewinds the deferred PPU under it.
static void gba_machine_reset(void)
{
	gba_t *g = gba_g;
	gba_ppu_sync(g);
	gba_reset(g, NULL, 16u << 20);
	g->idle_pc = gba_idle_pc;
	g->twait_pc = gba_twait_pc;   // the RFU timer wait, charged lap-free (gba.h)
	gba_rt_init(&gba_rt, g, (const uint8_t *)(XIP_BASE + GBA_SLOT_OFF), &gba_ctx_s, &gba_rt_addrs, gba_exec);
	gba_video_clear();
}

static void gba_machine_free(void);

// ---- The setup screen (docs/gba-emerald.md §18) ---------------------------
// Up while a launch does setup work: the image translated from the ROM and/or
// the ROM copied into flash the full way (gba_setup_needed). A cached launch
// stays as it was. The text is the user's (2026-11-27): the title, "This
// happens only once.", the bar and its percentage, "Do not power off."
// It stays lit while flash is written: core1 keeps scanning lvgl_fb (SRAM)
// out of render_loop (SRAM, its feed IRQs on core1), and nothing rings its
// doorbell meanwhile (gba_setup_live). It goes dark for a moment while the
// machine takes the display's SRAM, then comes back in VRAM's block (as the
// in-game menu borrows it, gba_core_ui_begin) for the ROM copy.
typedef struct {
	bool lent;
	uint16_t weight[GBA_STEPS], base[GBA_STEPS];   // each step's share of the bar, in thousandths
	uint16_t shown, drawn;                          // thousandths reached / on the panel
	uint32_t last_us;
	lv_obj_t *bar, *pct;
	lv_disp_draw_buf_t draw_buf;
} gba_setup_t;
// In PSRAM (psram_malloc, on purpose): nothing of the screen in SRAM, so the
// machine is placed exactly as on a launch without it. NULL: no screen.
static gba_setup_t *gba_su;

static lv_obj_t *gba_setup_label(lv_obj_t *parent, const char *text, uint32_t color, int y)
{
	lv_obj_t *l = lv_label_create(parent);
	lv_obj_set_style_text_font(l, UI_FONT_10, 0);
	lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
	lv_label_set_text(l, text);
	lv_obj_align(l, LV_ALIGN_CENTER, 0, y);
	return l;
}

static void gba_setup_draw(void)
{
	const uint32_t now = time_us_32();
	lv_bar_set_value(gba_su->bar, gba_su->shown / 10, LV_ANIM_OFF);
	lv_label_set_text_fmt(gba_su->pct, "%u%%", (unsigned)(gba_su->shown / 10));
	lv_tick_inc((now - gba_su->last_us) / 1000u);
	gba_su->last_us = now;
	gba_su->drawn = gba_su->shown;
	lv_refr_now(NULL);
}

// gba_load.h's progress hook: forward only, ~10 redraws a second at most
static void gba_setup_progress(int step, uint32_t permille)
{
	if (step < 0 || step >= GBA_STEPS) return;
	const uint32_t at = gba_su->base[step] + gba_su->weight[step] * (permille > 1000 ? 1000 : permille) / 1000;
	if (at > gba_su->shown) gba_su->shown = (uint16_t)at;
	if (gba_su->shown / 10 != gba_su->drawn / 10 && (gba_su->shown >= 1000 || time_us_32() - gba_su->last_us >= 100000u))
		gba_setup_draw();
}

// The screen's objects, on lv_buf1 / lvgl_fb (wherever they are now);
// lvgl_fb black until the first draw
static void gba_setup_build(void)
{
	lv_deinit();
	if (lvgl_fb) memset((void *)lvgl_fb, 0, lvgl_fb_bytes);
	lv_init();
	lv_disp_draw_buf_init(&gba_su->draw_buf, lv_buf1, NULL, DISP_HOR_RES * LV_BUF_LINES);
	lv_disp_drv_init(&disp_drv);
	disp_drv.hor_res = DISP_HOR_RES;
	disp_drv.ver_res = DISP_VER_RES;
	disp_drv.flush_cb = lvgl_flush_cb;
	disp_drv.draw_buf = &gba_su->draw_buf;
	lv_disp_drv_register(&disp_drv);
	lv_obj_t *scr = lv_scr_act();
	lv_obj_set_style_bg_color(scr, lv_color_black(), 0);
	lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
	gba_setup_label(scr, "Setting up Emerald", 0xFFD24A, -36);   // (the Co-Processor update screen's colours)
	gba_setup_label(scr, "This happens only once.", 0xFFFFFF, -18);
	gba_su->bar = lv_bar_create(scr);
	lv_obj_set_size(gba_su->bar, DISP_HOR_RES - 44, 6);           // (the cart app's bar)
	lv_obj_align(gba_su->bar, LV_ALIGN_CENTER, 0, 4);
	lv_bar_set_range(gba_su->bar, 0, 100);
	lv_obj_set_style_bg_color(gba_su->bar, lv_color_hex(0x404040), LV_PART_MAIN);
	lv_obj_set_style_bg_color(gba_su->bar, lv_color_hex(0x9AD0FF), LV_PART_INDICATOR);
	lv_obj_set_style_radius(gba_su->bar, 4, LV_PART_MAIN);
	lv_obj_set_style_radius(gba_su->bar, 4, LV_PART_INDICATOR);
	gba_su->pct = gba_setup_label(scr, "", 0xFFFFFF, 18);
	gba_setup_label(scr, "Do not power off.", 0xFFFFFF, 40);
	// (no refresh here: lvgl_flush_cb waits for a vblank, which needs the
	// panel's engine and core1 running -- gba_setup_show draws after start_lcd)
}

// Panel up on the screen, flash writes allowed with core1 running
static void gba_setup_show(void)
{
	gba_setup_build();
	__atomic_store_n(&show_gui, true, __ATOMIC_RELEASE);   // render_loop shows lvgl_fb
	start_lcd(false, true);   // core1 relaunched (shutdown_lcd reset it)
	// core1 past main_core1 and the doorbell ISR that start_lcd's set_sd_busy(false)
	// rang (both run from flash) and into render_loop before any flash write
	sleep_ms(30);
	gba_setup_draw();         // the first frame (the engine is running now)
	gba_setup_live = true;
	gba_progress = gba_setup_progress;
}

// Panel and core1 off the screen's buffers (the setup isn't over)
static void gba_setup_hide(void)
{
	if (!gba_setup_live) return;
	gba_progress = NULL;
	gba_setup_live = false;
	shutdown_lcd(false, true);
	lv_deinit();
	__atomic_store_n(&show_gui, false, __ATOMIC_RELEASE);
}

// translate: the image is to be made too (else only the ROM is copied)
static void gba_setup_begin(bool translate)
{
	gba_su = psram_malloc(sizeof *gba_su);
	if (!gba_su) return;   // (the setup runs dark)
	memset(gba_su, 0, sizeof *gba_su);
	gba_su->last_us = time_us_32();
	// each step's share of the bar, roughly its time on a first launch
	if (translate) {
		gba_su->weight[GBA_STEP_READ] = 150;
		gba_su->weight[GBA_STEP_TRANSLATE] = 400;
		gba_su->weight[GBA_STEP_ROM] = 450;
	} else {
		gba_su->weight[GBA_STEP_ROM] = 1000;
	}
	for (int s = 1; s < GBA_STEPS; s++) gba_su->base[s] = (uint16_t)(gba_su->base[s - 1] + gba_su->weight[s - 1]);
	gba_setup_show();
}

// After the machine is placed: the screen again, in VRAM's block (its bytes
// wait in the PSRAM copy, as for the in-game menu). No copy: the ROM step runs dark.
static void gba_setup_resume(void)
{
	if (!gba_su || !gba_vram || !gba_vram_stash) return;
	memcpy(gba_vram_stash, gba_vram, GBA_VRAM_SIZE);
	lvgl_fb = (uint16_t (*)[DISP_HOR_RES])(void *)gba_vram;
	lv_buf1 = (lv_color_t *)(void *)(gba_vram + lvgl_fb_bytes);
	black_fb = (uint16_t *)(void *)(gba_vram + lvgl_fb_bytes + LVGL_BUF1_BYTES);
	memset(black_fb, 0, EMU_FB_W * sizeof(uint16_t));
	gba_su->lent = true;
	gba_setup_show();
}

// The setup is over (done or failed): core1 reset, VRAM's block back
static void gba_setup_end(void)
{
	if (!gba_su) return;
	gba_setup_hide();
	if (gba_su->lent) {
		lvgl_fb = NULL;
		lv_buf1 = NULL;
		black_fb = NULL;
		memcpy(gba_vram, gba_vram_stash, GBA_VRAM_SIZE);
	}
	psram_free(gba_su);
	gba_su = NULL;
}

// Everything from the SD card (gba_load.h does the image and the ROM), and
// the machine placed in memory. rom_path: "GBA/<name>.gba", or NULL for the
// first .gba in GBA/ (the bench's power-on trigger). Shuts the LCD down with
// core1 reset (flash may be written) and frees the shell's display buffers;
// the caller starts the panel again. NULL + gba_load_msg on failure (what was
// placed stays, for gba_machine_free).
//
// bench: the bench never returns to the games loop, so the region's scraps
// (what's left past whole EWRAM pages) go to the heap for good. In a games-
// loop session they stay unused: the heap can't give a region back, and the
// next session copies its core's slices over them.
// The display stays off (core1 reset) while the machine is placed, so its
// buffers -- GB's three frame buffers and LVGL's full-screen + draw buffers,
// ~288 KB -- go back to the SRAM heap for it.
static void gba_free_display(void)
{
	fb_deinit();
	black_fb_deinit();
	lvgl_free_buffers();
	GBA_INFO("heap after freeing the display buffers: SRAM %lu KB used of %lu, largest free block %lu KB\n",
	         (unsigned long)(sfe_mem_sram_used() / 1024), (unsigned long)(sfe_mem_sram_size() / 1024),
	         (unsigned long)(sfe_mem_sram_max_free_size() / 1024));
}

static gba_t *gba_machine_load(const char *rom_path, bool bench)
{
	static char rom_buf[300];
	gba_t *g = NULL;
	const uint8_t *slot = gba_slot();
	const gba_pp_hdr_t *pp = NULL;
	bool translate = false, setup = false;
	gba_load_info[0] = '\0';
	gba_fail_short = NULL;
	// The core's state slice: zeroed every session (the core keeps no state
	// across sessions; the games loop copies it in only on a core switch)
	memset(__game_bss_gba_start__, 0, (size_t)(__game_bss_gba_end__ - __game_bss_gba_start__));
	__dsb();
	GBA_INFO("heap at start: SRAM %lu KB used of %lu, largest free block %lu KB | PSRAM %lu KB used of %lu, "
	         "explicit %lu KB used of %lu\n",
	         (unsigned long)(sfe_mem_sram_used() / 1024), (unsigned long)(sfe_mem_sram_size() / 1024),
	         (unsigned long)(sfe_mem_sram_max_free_size() / 1024), (unsigned long)(sfe_mem_psram_used() / 1024),
	         (unsigned long)(sfe_mem_psram_size() / 1024), (unsigned long)(psram_explicit_used() / 1024),
	         (unsigned long)(psram_explicit_size() / 1024));

	shutdown_lcd(false, true);   // core1 reset: flash may be written
	sd_card_t *pSD = sd_get_by_num(0);
	if (f_mount(&pSD->fatfs, pSD->pcName, 1) != FR_OK) {
		GBA_FAIL("SD mount failed");
		return NULL;
	}
	if (rom_path) {
		snprintf(rom_buf, sizeof rom_buf, "%s", rom_path);
	} else {
		DIR dir;
		FILINFO fno;
		if (f_findfirst(&dir, &fno, "GBA", "*.gba") != FR_OK || !fno.fname[0]) {
			GBA_FAIL("no .gba in GBA/ on the SD card");
			goto out;
		}
		snprintf(rom_buf, sizeof rom_buf, "GBA/%s", fno.fname);
		f_closedir(&dir);
	}

	// Setup work this launch (the image to translate, or the ROM to copy the
	// full way)? Then the setup screen is up for it (not on the bench).
	setup = !bench && gba_setup_needed(rom_buf, &translate) && GBA_SETUP_SCREEN;
	if (setup) gba_setup_begin(translate);
	else gba_free_display();   // (as before the screen: the image step with the buffers gone)

	// 1. the image in the flash slot: this firmware's, or translated from the
	// ROM now (first launch; before anything else takes PSRAM, which the
	// translator needs ~5.7 MB of)
	pp = gba_load_image(rom_buf);
	if (setup) {   // the machine needs the display's SRAM: the screen off it first
		gba_setup_hide();
		gba_free_display();
	}
	if (!pp) goto out;
	gba_idle_pc = pp->idle_pc;
	gba_twait_pc = pp->twait_pc;
	// the flash program loop (an in-game SAVE's bytes, gba.h): a core static
	// in the state slice, zeroed above, so set here every session
	gba_set_fprog_pc(pp->fprog_pc);
	// the music mixer's entry (gba.h mix_pc): its stub runs while the HLE
	// plays the music (gba_mp2k_begin turns it on)
	gba_set_mix_pc(pp->mix_pc);
	gba_set_mix_on(0);
	// the IRQ path in C (gba.h irq_pc): the BIOS stub and IntrMain around
	// every IRQ handler; the image makes IntrMain_RetAddr hand over to it
	gba_set_irq_pc(pp->irq_pc);

	// 2. the machine, hottest first so it gets the SRAM. gba_t (IWRAM = the
	// guest stack, palette, OAM, I/O) and the context are in the core's state
	// slice. From the heap, largest piece first so the holes pack: VRAM (read
	// per pixel by the PPU), the deferred PPU's buffers, then the frames' bands
	// (the second frame's only in SRAM). Then EWRAM page by page in the
	// measured order of use (gba_ewram_hot): first the game region's parts no
	// GBA slice uses, then the heap while SRAM keeps GBA_SRAM_RESERVE free. The
	// rest of EWRAM and what is touched rarely (save chip, BIOS stub, the ROM's
	// zero / 0xFF pages) go to the main PSRAM pool: the explicit heap is kept
	// for ROM chunks.
	g = &gba_gs;
	// The SRAM holes all that has to fit in, for the log: take the largest
	// free block in turn, note it, then give them all back (they coalesce).
	char holes[64] = "";
	{
		void *probe[6];
		int np = 0;
		while (np < 6) {
			const size_t m = sfe_mem_sram_max_free_size();
			if (m < 2048) break;
			snprintf(holes + strlen(holes), sizeof holes - strlen(holes), "%s%u", np ? " + " : "",
			         (unsigned)(m / 1024));
			// TLSF rounds a big request up to its size class: ask for less
			// than the block, or it won't fit the block it came from (run 17c)
			void *p = malloc(m - m / 16);
			if (!p) break;
			probe[np++] = p;
			if (!gba_in_sram(p)) break;
		}
		while (np > 0) free(probe[--np]);
	}
	gba_vram = malloc(GBA_VRAM_SIZE);
	if (gba_vram && !gba_in_sram(gba_vram)) {   // the PPU reads it per pixel: never PSRAM
		free(gba_vram);
		gba_vram = NULL;
	}
	gba_defer = calloc(1, sizeof(gba_ppu_defer_t));   // core1's line captures + core0's back copies / log
	if (gba_defer) gba_defer->external = 1;
	// The frames' band pool (gba_video.h, the frames) before EWRAM: it must be
	// SRAM (the scanout reads a frame ~2.7 times over), and EWRAM barely
	// notices the pages it costs (90% of EWRAM accesses are in its 4 hottest
	// pages, which the scratch banks now give it anyway).
	const bool frame_ok = gba_pool_alloc(GBA_SRAM_RESERVE);
	gba_memory_t mem;
	memset(&mem, 0, sizeof mem);
	uint64_t seen = 0;
	bool ew_ok = true;
	// The game region's parts no GBA slice uses: the games path's shared code
	// (the ROM loader: gba_machine_free copies it back in), and what the other
	// cores' bigger slices leave after GBA's code and state. Then the two
	// scratch banks (SRAM8/9, 4 KB each: one page each), past whatever the
	// linker put in them -- nothing today; HDMI's ISR code (~2 KB, scratch X)
	// when it is back, and that bank then has no whole page to give. Whole
	// pages from each take the hottest pages first; none of it is heap.
	enum { GBA_SPAN_SCRATCH = 3, GBA_SPANS = 5 };
	struct { uint8_t *lo, *hi; } span[GBA_SPANS] = {
		{ (uint8_t *)__game_ram_start__, (uint8_t *)__game_core_start__ },
		{ (uint8_t *)__game_core_gba_end__, (uint8_t *)__game_core_end__ },
		{ (uint8_t *)__game_bss_gba_end__, (uint8_t *)__game_bss_end__ },
		{ (uint8_t *)__scratch_x_end__, (uint8_t *)SRAM_SCRATCH_Y_BASE },
		{ (uint8_t *)__scratch_y_end__, (uint8_t *)SRAM_END },
	};
	uint32_t scrap_len = 0, ew_short = 0;   // ew_short: bytes the first page that missed SRAM was short of
	int region_pages = 0, scratch_pages = 0;
	for (int s = 0; s < GBA_SPANS; s++) {
		span[s].lo = (uint8_t *)(((uintptr_t)span[s].lo + 31u) & ~(uintptr_t)31u);
		if (span[s].lo >= span[s].hi) {
			span[s].hi = span[s].lo;
			continue;
		}
		const uint32_t len = (uint32_t)(span[s].hi - span[s].lo), rest = len % GBA_EWRAM_PAGE;
		span[s].hi -= rest;   // whole pages only
		// (a scratch bank's scrap never goes to the heap: that would be for good)
		if (bench && s < GBA_SPAN_SCRATCH && rest >= 256u && sfe_mem_sram_add_region(span[s].hi, rest))
			scrap_len += rest;
	}
	gba_used_shared_code = span[0].hi > span[0].lo;
	gba_ew_sram = 0;
	gba_ew_malloced = 0;
	for (int k = 0; k < GBA_EWRAM_PAGES; k++) {
		const int i = gba_ewram_hot[k];
		seen |= 1ull << i;
		uint8_t *p = NULL;
		const uint32_t sram_free = (uint32_t)(sfe_mem_sram_size() - sfe_mem_sram_used());
		int s = 0;
		while (s < GBA_SPANS && span[s].lo == span[s].hi) s++;
		if (s < GBA_SPANS) {
			p = span[s].lo;
			span[s].lo += GBA_EWRAM_PAGE;
			if (s < GBA_SPAN_SCRATCH) region_pages++;
			else scratch_pages++;
		} else {
			if (sram_free >= GBA_EWRAM_PAGE + GBA_SRAM_RESERVE) p = malloc(GBA_EWRAM_PAGE);
			else if (!ew_short) ew_short = GBA_EWRAM_PAGE + GBA_SRAM_RESERVE - sram_free;
			if (!p) p = gba_psram_alloc(GBA_EWRAM_PAGE);
			if (p) gba_ew_malloced |= 1ull << i;
		}
		if (p && gba_in_sram(p)) gba_ew_sram++;
		if (!p) ew_ok = false;
		gba_ew_page[i] = mem.ewram[i] = p;
	}
	gba_save = gba_psram_alloc(GBA_FLASH_SIZE);
	gba_bios = gba_psram_alloc(GBA_BIOS_SIZE);
	gba_zero = pp->zero_len ? gba_psram_alloc(pp->zero_len) : NULL;
	const bool need_ff = gba_rt_rom_needs_fill(pp->rom_len, pp->rom_fill, 0xFF);
	gba_ff = need_ff ? gba_psram_alloc(GBA_RT_ROM_PAGE) : NULL;
	// The UI's borrowing (ui_begin) keeps VRAM here meanwhile: the explicit
	// heap, which the ROM's chunks leave room in (~500 KB)
	if (!bench) gba_vram_stash = psram_malloc(GBA_VRAM_SIZE);
	// A DMA into VRAM after VBlank, staged until the next frame instead of
	// waiting for core1 (gba.h gba_ppu_defer_t.stage): Emerald's tile and map
	// loads are 4 KB copies, several a frame. None: they go as single writes.
	if (gba_defer) {
		gba_defer->stage = (uint8_t *)psram_malloc(GBA_DEFER_STAGE);
		gba_defer->stage_cap = gba_defer->stage ? GBA_DEFER_STAGE : 0;
	}
	if (!gba_vram || !gba_defer || !ew_ok || seen != ~0ull || !gba_save || !gba_bios || !frame_ok ||
	    (pp->zero_len && !gba_zero) || (need_ff && !gba_ff)) {
		snprintf(gba_load_msg, sizeof gba_load_msg, "out of memory for the machine%s",
		         gba_vram ? "" : " (no 96 KB SRAM block for VRAM)");
		g = NULL;
		goto out;
	}
	if (gba_zero) memset(gba_zero, 0x00, pp->zero_len);
	if (gba_ff) memset(gba_ff, 0xFF, GBA_RT_ROM_PAGE);
	memset(g, 0, sizeof(gba_t));

	// 3. the ROM, chunk by chunk: PSRAM while it lasts, then flash after the image
	gba_setup_resume();   // (the screen again, in VRAM's block)
	const bool rom_ok = gba_load_rom(rom_buf, pp, &gba_map);
	gba_setup_end();
	if (!rom_ok) {
		g = NULL;
		goto out;
	}
#if GBA_TALL_VIEW
	// the taller picture's game patches (gba_emerald.h) into the ROM the game
	// runs from too, as they are in the image: the chunks in RAM (the code's
	// first MB is always one); a patch in a flash chunk is left out and said
	for (int c = 0, left = (int)GBA_EM_PATCHES; c < 16; c++) {
		if (gba_map.ptr[c] && gba_map.len[c]) {
			const uint32_t base = 0x08000000u + (uint32_t)c * GBA_ROM_CHUNK;
			const bool ram = gba_rom_where[c] == 'P' || gba_rom_where[c] == 'X';
			const int n = ram ? gba_em_patch_apply((uint8_t *)gba_map.ptr[c], base, gba_map.len[c]) : 0;
			if (n < 0) GBA_INFO("taller picture: patches don't match the ROM in chunk %d\n", c);
			else left -= n;
		}
		if (c == 15 && left > 0) GBA_INFO("taller picture: %d game patch(es) not in a RAM chunk\n", left);
	}
#endif

	// 4. reset and hook up the runtime
	mem.flash = gba_save;
	mem.vram = gba_vram;
	mem.bios = gba_bios;
	mem.frame_rows = gba_vid.rows[0];
	gba_set_memory(g, &mem);
	gba_set_rom_map(g, &gba_map);
	gba_reset(g, NULL, 16u << 20);
	g->idle_pc = gba_idle_pc;
	g->twait_pc = gba_twait_pc;   // the RFU timer wait, charged lap-free (gba.h)
	{
		gba_rt_addrs_t *a = &gba_rt_addrs;
		memset(a, 0, sizeof *a);
		a->ctx = (uint32_t)&gba_ctx_s;
		a->g = (uint32_t)g;
		for (int i = 0; i < GBA_EWRAM_PAGES; i++) a->ewram[i] = (uint32_t)mem.ewram[i];
		a->vram = (uint32_t)gba_vram;
		for (int c = 0; c < 16; c++) a->rom_chunk[c] = (uint32_t)gba_map.ptr[c];
		a->zero = (uint32_t)gba_zero;
		a->ff = (uint32_t)gba_ff;
		a->slow = (uint32_t)gba_rt_slow;
		gba_enter = (void (*)(gba_rec_ctx_t *, uint32_t))(gba_rt_entry(pp, slot, GBA_RT_ENTER) | 1);
		gba_rt_init(&gba_rt, g, slot, &gba_ctx_s, a, gba_exec);
	}
	GBA_INFO("SRAM holes before the machine: %s KB | deferred PPU (%u B) in %s, VRAM in %s, frame pool %u bands"
	         " (%u spare rows, %u drawn after line 159 is in) in SRAM\n",
	         holes, (unsigned)sizeof(gba_ppu_defer_t), gba_in_sram(gba_defer) ? "SRAM" : "PSRAM",
	         gba_in_sram(g->vram) ? "SRAM" : "PSRAM", (unsigned)gba_vid.nbands, (unsigned)(gba_vid.spare * GBA_FB_BAND),
	         (unsigned)(GBA_FB_H - gba_vid.spare * GBA_FB_BAND));
	GBA_INFO("SRAM after the machine: %lu KB used of %lu, %lu B free (reserve %lu), largest free block %lu KB | "
	         "EWRAM pages in unused game-region space %d + scratch banks %d, scraps to the heap %lu B | next EWRAM page %lu B short"
	         " | VRAM stash for the UI %s\n",
	         (unsigned long)(sfe_mem_sram_used() / 1024), (unsigned long)(sfe_mem_sram_size() / 1024),
	         (unsigned long)(sfe_mem_sram_size() - sfe_mem_sram_used()), (unsigned long)GBA_SRAM_RESERVE,
	         (unsigned long)(sfe_mem_sram_max_free_size() / 1024), region_pages, scratch_pages, (unsigned long)scrap_len,
	         (unsigned long)ew_short, bench ? "(bench: none)" : gba_vram_stash ? "in PSRAM" : "MISSING");
	snprintf(gba_load_msg, sizeof gba_load_msg,
	         "%s | gba_t %s (%u B), ctx %s, EWRAM %d/64 pages SRAM (hottest first), frames %ux%u in %u bands SRAM"
	         " | ROM %d chunks PSRAM (%lu KB) + %d flash (%lu KB)",
	         gba_load_st.rom_name, gba_in_sram(g) ? "SRAM" : "PSRAM", (unsigned)sizeof(gba_t),
	         gba_in_sram(&gba_ctx_s) ? "SRAM" : "PSRAM", gba_ew_sram, (unsigned)GBA_W, (unsigned)GBA_FB_H,
	         (unsigned)gba_vid.nbands, gba_load_st.n_psram,
	         (unsigned long)gba_load_st.kb_psram, gba_load_st.n_flash, (unsigned long)gba_load_st.kb_flash);
	gba_g = g;

out:
	gba_setup_end();   // (a load that failed with the screen up)
	// a setup that failed says why on the picker's bar (the user's texts)
	if (!g && setup) g_rom_session_why = gba_fail_short ? gba_fail_short : "Setup failed";
	f_unmount(pSD->pcName);
	return g;
}

// Give back everything gba_machine_load placed (a failed load's part too),
// and the games path's shared code where an EWRAM page sat on it.
static void gba_machine_free(void)
{
	gba_g = NULL;
	gba_rom_free();
	for (int i = 0; i < GBA_EWRAM_PAGES; i++) {
		if (gba_ew_page[i] && (gba_ew_malloced >> i & 1)) free(gba_ew_page[i]);
		gba_ew_page[i] = NULL;
	}
	gba_ew_malloced = 0;
	gba_pool_free();
	if (gba_defer && gba_defer->stage) psram_free(gba_defer->stage);
	free(gba_defer);
	gba_defer = NULL;
	free(gba_vram);
	gba_vram = NULL;
	free(gba_save);
	free(gba_bios);
	free(gba_zero);
	free(gba_ff);
	gba_save = gba_bios = gba_zero = gba_ff = NULL;
	if (gba_vram_stash) psram_free(gba_vram_stash);
	gba_vram_stash = NULL;
	if (gba_used_shared_code) {   // the picker runs the ROM loader from there
		memcpy(__game_code_start__, __game_code_source__, (size_t)(__game_code_end__ - __game_code_start__));
		__dsb();
		__isb();
		gba_used_shared_code = false;
	}
}

// ---------------------------------------------------------------- the sound
// The emulation runs on the audio clock, as every core in the games loop
// does: each frame's 738 stereo samples go to the DAC, and core0 waits for
// room for them. They are packed straight into the queue's chunks (below).
//
// The rate: 738 samples a frame at 44.1 kHz is 59.754 fps, 0.043% faster than
// the panel's 59.728 (one frame every ~39 s to drop). 44,080 Hz is the closest
// the PIO dividers get to 738 x the panel rate (44,081 Hz, 0.004% off; the
// pitch change is inaudible). What drift is left, and any scene core1 can't
// draw in time, is taken up by frame skip (GBA_SKIP_BACKLOG).
#define GBA_AUDIO_HZ     44080u
#define GBA_SKIP_BACKLOG 40u      // lines core1 may still owe when a frame starts, else that frame isn't drawn

// The queue: whole-frame chunks the DMA plays one after another, restarted
// from its completion IRQ, so slow frames (map edges, warps, battle starts:
// 23-36 ms seen) don't run the DAC dry -- with the loop's one buffer
// (i2s_dma_write), anything over 16.7 ms is a gap. A gap is a pop: the I2S
// PIO stalls on its empty FIFO, the DAC's clocks stop.
//
// A chunk holds a frame as packed 16-bit (left low, right high): 2,952 B. On
// 32-bit I2S the DMA moves halfwords and the bus repeats each one in both
// halves of the FIFO word (s << 16 | s: the low half is below the 16-bit
// sample's LSB), so the same SRAM holds twice the sound of widened words.
// No new memory, all SRAM: the driver's dma_buf (two frames on 32-bit I2S),
// the games loop's `stream` (one: GBA renders into it only for BT, when the
// queue is idle) and gba_stage (one, idle once the card is read): 4 frames.
//
// GBA_AQ_DEPTH frames queued at most = the sound's lag behind the picture
// (core0 runs ahead of the DAC by that much): 4 = 67 ms, survives a single
// frame up to ~67 ms or ~7 frames of 24 ms in a row; 3 = 50 ms if the lag
// shows. Run dry, it plays again only once GBA_AQ_REFILL frames are queued:
// starting on one frame while core0 is still slow would gap again a frame
// later (a crackle) instead of once.
#define GBA_AQ_N      4u                                     // chunks at most
#define GBA_AQ_DEPTH  4u                                     // frames queued at most (<= the chunks there are)
#define GBA_AQ_REFILL 2u                                     // frames queued before a dry queue plays again
#define GBA_AQ_BYTES  (AUDIO_SAMPLES * 4u)                   // one chunk: a frame of packed 16-bit stereo
#if USE_I2S_32BIT
#define GBA_AQ_XFERS  (AUDIO_SAMPLES * 2u)                   // halfword transfers
#define GBA_AQ_DSIZE  DMA_SIZE_16
#else
#define GBA_AQ_XFERS  AUDIO_SAMPLES                          // word transfers (the PIO takes a stereo pair a word)
#define GBA_AQ_DSIZE  DMA_SIZE_32
#endif
#define GBA_AQ_IRQ   3u                                                 // DMA_IRQ_3 (0: scanvideo, 1: SD)
#define GBA_AQ_WAIT_MAX_US 100000u   // no room for this long: the DMA stopped (sleep, I2S restarted): start over

static bool gba_audio_ok;
static uint32_t *gba_aq[GBA_AQ_N];
static uint32_t gba_aq_n;                 // chunks this session (what the buffers hold)
static uint32_t gba_aq_depth;             // min(GBA_AQ_DEPTH, gba_aq_n)
static volatile uint32_t gba_aq_head;     // the chunk the DMA plays (or plays next)
static volatile uint32_t gba_aq_count;    // chunks queued, the playing one included
static volatile bool gba_aq_running;      // the DMA is on a chunk
static volatile uint32_t gba_audio_late;  // the queue ran dry (a gap: underrun)
static uint32_t gba_audio_slack_min = UINT32_MAX;   // shortest wait for room (us), for the reports

static void __isr __not_in_flash_func(gba_aq_isr)(void)
{
	const uint ch = i2s_config.dma_channel;
	if (!dma_irqn_get_channel_status(GBA_AQ_IRQ, ch)) return;   // a shared line: not ours
	dma_irqn_acknowledge_channel(GBA_AQ_IRQ, ch);
	gba_aq_head = (gba_aq_head + 1u) % gba_aq_n;
	if (--gba_aq_count) {
		dma_channel_transfer_from_buffer_now(ch, gba_aq[gba_aq_head], GBA_AQ_XFERS);
	} else {
		gba_aq_running = false;
		gba_audio_late++;
	}
}

static void gba_aq_set_dsize(uint ch, enum dma_channel_transfer_size size)
{
	hw_write_masked(&dma_hw->ch[ch].al1_ctrl, (uint32_t)size << DMA_CH0_CTRL_TRIG_DATA_SIZE_LSB,
	                DMA_CH0_CTRL_TRIG_DATA_SIZE_BITS);
}

static void gba_audio_start(const gba_t *g)
{
	const uint32_t dma_bytes = i2s_config.dma_trans_count * 4u;   // dma_buf's size (i2s.c)
	gba_audio_ok = i2s_config.dma_buf != NULL && stream != NULL && g->apu.spf == AUDIO_SAMPLES &&
	               i2s_config.dma_trans_count == g->apu.spf * I2S_DMA_WORDS_PER_FRAME &&
	               dma_bytes >= GBA_AQ_BYTES &&
	               AUDIO_BUFFER_SIZE_BYTES >= GBA_AQ_BYTES && sizeof gba_stage >= GBA_AQ_BYTES;
	if (!gba_audio_ok) return;
	const uint ch = i2s_config.dma_channel;
	dma_channel_wait_for_finish_blocking(ch);   // nothing of the last frame's left in flight
	gba_aq_n = 0;
	for (uint32_t o = 0; o + GBA_AQ_BYTES <= dma_bytes && gba_aq_n < GBA_AQ_N - 2u; o += GBA_AQ_BYTES)
		gba_aq[gba_aq_n++] = (uint32_t *)((uint8_t *)i2s_config.dma_buf + o);
	gba_aq[gba_aq_n++] = (uint32_t *)(void *)stream;
	gba_aq[gba_aq_n++] = (uint32_t *)(void *)gba_stage;
	gba_aq_depth = gba_aq_n < GBA_AQ_DEPTH ? gba_aq_n : GBA_AQ_DEPTH;
	gba_aq_head = gba_aq_count = 0;
	gba_aq_running = false;
	i2s_set_sample_freq(&i2s_config, GBA_AUDIO_HZ, false);
	gba_aq_set_dsize(ch, GBA_AQ_DSIZE);
	hw_set_bits(&dma_hw->ch[ch].al1_ctrl, DMA_CH0_CTRL_TRIG_INCR_READ_BITS);
	dma_irqn_acknowledge_channel(GBA_AQ_IRQ, ch);
	irq_add_shared_handler(DMA_IRQ_0 + GBA_AQ_IRQ, gba_aq_isr, PICO_SHARED_IRQ_HANDLER_DEFAULT_ORDER_PRIORITY);
	dma_irqn_set_channel_enabled(GBA_AQ_IRQ, ch, true);
	irq_set_enabled(DMA_IRQ_0 + GBA_AQ_IRQ, true);   // on core0, which runs this
}

// Back to the loop's own audio path (i2s_dma_write, 44.1 kHz, word transfers).
static void gba_audio_stop(void)
{
	if (!gba_audio_ok) return;
	const uint ch = i2s_config.dma_channel;
	irq_set_enabled(DMA_IRQ_0 + GBA_AQ_IRQ, false);
	dma_irqn_set_channel_enabled(GBA_AQ_IRQ, ch, false);
	irq_remove_handler(DMA_IRQ_0 + GBA_AQ_IRQ, gba_aq_isr);
	dma_channel_abort(ch);
	dma_irqn_acknowledge_channel(GBA_AQ_IRQ, ch);
	gba_aq_set_dsize(ch, DMA_SIZE_32);
	gba_aq_head = gba_aq_count = 0;
	gba_aq_running = false;
	i2s_set_sample_freq(&i2s_config, AUDIO_SAMPLE_RATE, false);
	gba_audio_ok = false;
}

// A frame into a chunk, packed (left low, right high): the APU's pairs are
// (right, left) (SOUNDCNT bit order).
static void gba_audio_fill(uint32_t *d, const int16_t *s, uint32_t n)
{
	for (uint32_t i = 0; i < n; i++)
		d[i] = (uint16_t)s[2 * i + 1] | ((uint32_t)(uint16_t)s[2 * i] << 16);
}

// One frame of sound into the queue: waits for room for it (this paces the
// emulation to the audio clock; the wait fills scanlines, so core1 gets the
// time), starts the DMA if it had run dry and enough is queued again.
static void gba_audio_out(const gba_t *g)
{
	if (!gba_audio_ok) return;
	const uint32_t t0 = time_us_32();
	while (gba_aq_count >= gba_aq_depth) {
		gba_scanout_service();
		if (time_us_32() - t0 > GBA_AQ_WAIT_MAX_US) {   // the DMA isn't moving: start the queue over
			const uint32_t ints = save_and_disable_interrupts();
			dma_channel_abort(i2s_config.dma_channel);
			dma_irqn_acknowledge_channel(GBA_AQ_IRQ, i2s_config.dma_channel);
			gba_aq_head = gba_aq_count = 0;
			gba_aq_running = false;
			restore_interrupts(ints);
			break;
		}
	}
	const uint32_t slack = time_us_32() - t0;
	if (slack < gba_audio_slack_min) gba_audio_slack_min = slack;
	uint32_t ints = save_and_disable_interrupts();
	const uint32_t tail = (gba_aq_head + gba_aq_count) % gba_aq_n;   // head + count: the ISR keeps it
	restore_interrupts(ints);
	gba_audio_fill(gba_aq[tail], g->apu.buf, AUDIO_SAMPLES);
	ints = save_and_disable_interrupts();
	gba_aq_count++;
	if (!gba_aq_running && gba_aq_count >= (GBA_AQ_REFILL < gba_aq_depth ? GBA_AQ_REFILL : gba_aq_depth)) {
		gba_aq_running = true;
		dma_channel_transfer_from_buffer_now(i2s_config.dma_channel, gba_aq[gba_aq_head], GBA_AQ_XFERS);
	}
	restore_interrupts(ints);
}

// ---------------------------------------------------------------- the music
// Emerald's music and cries: the game mixes them itself (the MP2K engine) at
// 13,379 Hz into 8-bit bytes, at volumes so low that each instrument gets a
// handful of levels -- the "low bitrate" sound on every output. gba_mp2k.h
// reads the engine's channels after each frame and mixes them again at the
// output rate in float (cubic interpolation, volume ramps, the engine's
// reverb); the APU leaves its DirectSound out (apu.ds_mute). Output only: the
// game, its saves and states never see it. All of it in PSRAM (~5 KB: the
// plans and the reverb's 7 frames of history at 13 kHz); none of it if that fails, and
// the game's own mix plays. User's pick 2026-11-25 (A/B renders): no low-pass
// on top ("I don't want to alter the music").
static gba_mp2k_t *gba_mp2k GBA_BSS(gba_mp2k);
#if GBA_TIMING
static uint32_t gba_t_mp2k GBA_BSS(gba_t_mp2k);   // us this window
static uint32_t gba_t_mix GBA_BSS(gba_t_mix);     // the mixer stub's runs at the window's start
#endif

static void gba_mp2k_begin(const gba_t *g)
{
	const size_t n = sizeof(gba_mp2k_t) + MP2K_REV_CAP * sizeof(int16_t);
	gba_mp2k_t *m = (gba_mp2k_t *)psram_malloc(n);
	if (!m) {
		printf("W GBA music: no %u B of PSRAM: the game's own mix plays\n", (unsigned)n);
		return;
	}
	memset(m, 0, n);
	m->out_spf = g->apu.spf;
	m->rev = (int16_t *)(m + 1);
	gba_mp2k = m;
	gba_set_mix_on(1);   // the game's own mixer stops mixing (gba_mix.c): the HLE plays the channels
}

static void gba_mp2k_end(void)
{
	gba_set_mix_on(0);
	if (gba_mp2k) psram_free(gba_mp2k);
	gba_mp2k = NULL;
}

// A new timeline (state loaded, game restarted): forget the channels and the
// mix still queued, so nothing from before plays on.
static void gba_mp2k_forget(void)
{
	gba_mp2k_t *m = gba_mp2k;
	if (!m) return;
	memset(m->trk, 0, sizeof m->trk);
	memset(m->plan, 0, sizeof m->plan);
	memset(m->rev, 0, MP2K_REV_CAP * sizeof(int16_t));
}

// After each frame: last frame's mix into this frame's sound (not while the
// sound is off: turbo, battery save), then read this frame's.
static void gba_mp2k_step(gba_t *g)
{
	gba_mp2k_t *m = gba_mp2k;
	if (!m) {
		g->apu.ds_mute = 0;   // (a state may carry it)
		return;
	}
#if GBA_TIMING
	const uint32_t t0 = time_us_32();
#endif
	if (g->apu.synth) gba_mp2k_render(m, g, g->apu.buf, g->apu.spf);
	gba_mp2k_frame(m, g);
#if GBA_TIMING
	gba_t_mp2k += time_us_32() - t0;
#endif
}

// ---------------------------------------------------------------- the adapter
static bool gba_fskip;          // frame skip on (turbo, battery save)
static bool gba_fphase;         // draws every other frame
static bool gba_sav_locked;     // the .sav on the card couldn't be read: never write over it this session
static bool gba_ui_lent;        // the UI has VRAM's block (ui_begin)
static bool gba_session_on;     // a session started (and isn't over): session_end has work
#if GBA_TIMING
static uint32_t gba_t_win GBA_BSS(gba_t_win), gba_t_frames GBA_BSS(gba_t_frames), gba_t_sum GBA_BSS(gba_t_sum),
                gba_t_max GBA_BSS(gba_t_max), gba_t_flips GBA_BSS(gba_t_flips), gba_t_rep GBA_BSS(gba_t_rep),
                gba_t_skip GBA_BSS(gba_t_skip), gba_t_late GBA_BSS(gba_t_late);
// the frame pool (gba_video.h): late flips and tears at the window's start;
// core1's drawing cycles then, and core0's waits for core1 this window
static uint32_t gba_t_lflip GBA_BSS(gba_t_lflip), gba_t_tears GBA_BSS(gba_t_tears), gba_t_missed GBA_BSS(gba_t_missed),
                gba_t_draw GBA_BSS(gba_t_draw), gba_t_wait GBA_BSS(gba_t_wait);
// Run 48's measurements (docs/gba-emerald.md §19): the VRAM log's fullest
// (entries, taken as each frame starts: what the last VBlank logged) and its
// overflows at the window's start; SRAM in use once the session was set up
// (its peak since then = what GBA_SRAM_RESERVE really has to cover)
static uint32_t gba_t_logmax GBA_BSS(gba_t_logmax), gba_t_over GBA_BSS(gba_t_over),
                gba_t_sram0 GBA_BSS(gba_t_sram0);
#if ENABLE_ESP
static uint32_t gba_t_ring_min GBA_BSS(gba_t_ring_min);   // lowest BT ring fill this window + 1 (0: no reading)
#endif
#if GBA_PROFILE
// The window's worst frame, split into the core's profile buckets (gba.h
// GBA_PROF_*: cycles and XIP misses, as the bench splits a window), with
// core0's waits for core1's lines. Printed only when that frame took more
// than GBA_WORST_PRINT_US: the battle-transition stall (runs 30-32: max
// 151-154 ms, not the music) that the PC's cost model can't reproduce.
// In PSRAM for the session (gba_worst_begin/end): SRAM decides how many EWRAM
// pages are fast, and the state slice has 24 B left -- only the pointer is there.
#define GBA_WORST_PRINT_US 33000u
typedef struct {
	uint32_t cyc[GBA_PROF_N], miss[GBA_PROF_N];
	uint32_t mp2k_us, waits, overflows;
	bool skipped;
	// the window's slow frames (over GBA_SLOW_FRAME_US): their buckets and
	// the runtime's counts summed, printed as an average -- what a typical
	// frame of a stretch like a battle transition costs, where the worst
	// frame is one outlier (run 35: the trainer transition still drops frames)
	uint64_t slow_cyc[GBA_PROF_N];
	uint32_t slow_n, slow_us, slow_miss[GBA_PROF_N];
	uint32_t slow_entries, slow_interp, slow_calls, slow_missx;
} gba_worst_t;
#define GBA_SLOW_FRAME_US 16000u
static gba_worst_t *gba_worst GBA_BSS(gba_worst);   // NULL: no PSRAM for it, no split printed

static void gba_worst_begin(void)
{
	gba_worst = (gba_worst_t *)psram_malloc(sizeof(gba_worst_t));
	if (gba_worst) memset(gba_worst, 0, sizeof(gba_worst_t));
	// core0's DWT cycle counter (core1 switches on its own in gba_video_core1)
	GBA_PROF_REG(PPB_BASE + M33_DEMCR_OFFSET) |= M33_DEMCR_TRCENA_BITS;
	GBA_PROF_REG(PPB_BASE + M33_DWT_CTRL_OFFSET) |= M33_DWT_CTRL_CYCCNTENA_BITS;
}

static void gba_worst_end(void)
{
	if (gba_worst) psram_free(gba_worst);
	gba_worst = NULL;
}
#endif
#endif

// No L/R buttons on the device: unmapped (Emerald's own "L=A" option covers most uses).
static void gba_core_set_input(uint8_t b)
{
	uint16_t k = 0;
	if (b & EMU_BTN_A)      k |= GBA_KEY_A;
	if (b & EMU_BTN_B)      k |= GBA_KEY_B;
	if (b & EMU_BTN_SELECT) k |= GBA_KEY_SELECT;
	if (b & EMU_BTN_START)  k |= GBA_KEY_START;
	if (b & EMU_BTN_RIGHT)  k |= GBA_KEY_RIGHT;
	if (b & EMU_BTN_LEFT)   k |= GBA_KEY_LEFT;
	if (b & EMU_BTN_UP)     k |= GBA_KEY_UP;
	if (b & EMU_BTN_DOWN)   k |= GBA_KEY_DOWN;
	gba_g->keys = k;
}

static void gba_core_frame_begin(void) { }   // the RTC reads the clock itself (gba_host_unix_time)

static void gba_core_run_frame(void)
{
	gba_t *g = gba_g;
	bool skip = false;
	gba_video_tint();   // wash-out / night warmth, as set now
	// this frame's extent (gba_emerald.h): 240x216 on the screens with more to
	// show, the GBA's 160 elsewhere; its captures carry it to core1. Plain if
	// its rows above wouldn't all fit in the pool's spare bands (a short pool:
	// they are drawn right after line 0, gba_video.h)
	// (the in-game menu's "10:9 View" OFF: the game's own 160 lines everywhere)
	gba_ppu_tall = GBA_TALL_VIEW && g_gba_tall_view ? gba_em_tall(g) : (gba_ppu_tall_t){ 0, GBA_H };
	if ((uint32_t)-gba_ppu_tall.top > (uint32_t)gba_vid.spare * GBA_FB_BAND) gba_ppu_tall = (gba_ppu_tall_t){ 0, GBA_H };
#if GBA_TALL_VIEW
	// the overworld zoom (the in-game menu's Zoom, gba_video.h): on tall frames
	// with no window up, and back in only GBA_ZOOM_SETTLE frames after one
	{
		uint32_t clear = 0, want = 0;
		if (g_gba_zoom && gba_ppu_tall.top < 0 && !gba_em_window_up(g)) {
			clear = gba_vid.zoom_clear < GBA_ZOOM_SETTLE ? gba_vid.zoom_clear + 1u : GBA_ZOOM_SETTLE;
			if (clear >= GBA_ZOOM_SETTLE) want = g_gba_zoom;
		}
		gba_vid.zoom_clear = (uint8_t)clear;
		gba_vid.zoom_want = (uint8_t)want;
	}
#endif
	if (gba_fskip) {
		gba_fphase = !gba_fphase;
		skip = !gba_fphase;
	}
	// Not drawn: every other frame in turbo, and any frame core1 is too far
	// behind to start in time without making core0 (and so the sound) wait.
	gba_defer->skip_frame =
	    skip || __atomic_load_n(&gba_defer->cap_seq, __ATOMIC_RELAXED) -
	                    __atomic_load_n(&gba_defer->done_seq, __ATOMIC_ACQUIRE) > GBA_SKIP_BACKLOG;
#if GBA_TIMING
#if GBA_PROFILE
	// this frame's buckets from zero (the XIP counters stop at 0xFFFFFFFF
	// instead of wrapping: cleared every frame, as the bench does)
	memset(gba_prof, 0, sizeof gba_prof);
	gba_prof_cur = GBA_PROF_SCHED;
	GBA_PROF_REG(XIP_CTRL_BASE + XIP_CTR_ACC_OFFSET) = 0;
	GBA_PROF_REG(XIP_CTRL_BASE + XIP_CTR_HIT_OFFSET) = 0;
	gba_prof_a0 = GBA_PROF_REG(XIP_CTRL_BASE + XIP_CTR_ACC_OFFSET);
	gba_prof_h0 = GBA_PROF_REG(XIP_CTRL_BASE + XIP_CTR_HIT_OFFSET);
	gba_prof_c0 = GBA_PROF_REG(PPB_BASE + M33_DWT_CYCCNT_OFFSET);
	const uint32_t waits0 = gba_defer->waits, over0 = gba_defer->overflows, mp0 = gba_t_mp2k;
	const uint32_t ent0 = (uint32_t)gba_rt.st.entries, int0 = (uint32_t)gba_rt.st.exits[REC_EX_INTERP],
	               slw0 = (uint32_t)gba_rt.st.slow, mis0 = (uint32_t)gba_rt.st.exits[REC_EX_MISS];
#endif
	if (gba_defer->log_n > gba_t_logmax) gba_t_logmax = gba_defer->log_n;   // (applied at this frame's line 0)
	const uint32_t t0 = time_us_32();
	gba_run_frame(g);
#if GBA_PROFILE
	(void)gba_prof_switch(GBA_PROF_SCHED);   // the frame's tail
	gba_t_wait += gba_prof[GBA_PROF_WAIT].cyc;   // core0 waiting for core1's lines (drawn meanwhile: scanlines)
#endif
	gba_mp2k_step(g);
	const uint32_t dt = time_us_32() - t0;
	gba_t_sum += dt;
	if (dt > gba_t_max) {
		gba_t_max = dt;
#if GBA_PROFILE
		gba_worst_t *const w = gba_worst;
		if (w) {
			for (int b = 0; b < GBA_PROF_N; b++) {
				w->cyc[b] = gba_prof[b].cyc;
				w->miss[b] = gba_prof[b].acc - gba_prof[b].hit;
			}
			w->mp2k_us = gba_t_mp2k - mp0;
			w->waits = gba_defer->waits - waits0;
			w->overflows = gba_defer->overflows - over0;
			w->skipped = gba_defer->skip_frame;
		}
#endif
	}
#if GBA_PROFILE
	if (dt > GBA_SLOW_FRAME_US && gba_worst) {
		gba_worst_t *const w = gba_worst;
		w->slow_n++;
		w->slow_us += dt;
		for (int b = 0; b < GBA_PROF_N; b++) {
			w->slow_cyc[b] += gba_prof[b].cyc;
			w->slow_miss[b] += gba_prof[b].acc - gba_prof[b].hit;
		}
		w->slow_entries += (uint32_t)gba_rt.st.entries - ent0;
		w->slow_interp += (uint32_t)gba_rt.st.exits[REC_EX_INTERP] - int0;
		w->slow_calls += (uint32_t)gba_rt.st.slow - slw0;
		w->slow_missx += (uint32_t)gba_rt.st.exits[REC_EX_MISS] - mis0;
	}
#endif
	gba_t_frames++;
	const uint32_t now = time_us_32();
	if (!gba_t_win) gba_t_win = now;
	if (now - gba_t_win >= 5000000u) {
		const uint32_t ms = (now - gba_t_win) / 1000u, fl = gba_vid.flips - gba_t_flips;
		// (short: in the games loop printf also feeds the dead UART, ~87 us a character)
		printf("[GBA] %lu run, %lu shown %lu.%lu fps, %lu late, %lu undrawn | avg %lu max %lu us | %lu underruns",
		       (unsigned long)gba_t_frames, (unsigned long)fl, (unsigned long)(fl * 1000u / ms),
		       (unsigned long)(fl * 10000u / ms % 10u), (unsigned long)(gba_vid.repeats - gba_t_rep),
		       (unsigned long)(gba_defer->skipped - gba_t_skip), (unsigned long)(gba_t_sum / gba_t_frames),
		       (unsigned long)gba_t_max, (unsigned long)(gba_audio_late - gba_t_late));
#if GBA_PROFILE
		{
			// core1 drawing a shown frame (rows + RGB565, minus the scanlines it fed
			// meanwhile), core0's wait for it a frame, and the pool's late flips / tears
			const uint32_t mhz = clock_get_hz(clk_sys) / 1000000u;
			const uint32_t draw = gba_vid.core1_cyc + gba_vid.conv_cyc - gba_vid.scan_cyc_in;
			printf(" | draw %lu wait %lu us | shown unfinished %lu, tears %lu, missed lines %lu", (unsigned long)((draw - gba_t_draw) / mhz / (fl ? fl : 1u)),
			       (unsigned long)(gba_t_wait / mhz / gba_t_frames), (unsigned long)(gba_vid.late_flips - gba_t_lflip),
			       (unsigned long)(gba_vid.tears - gba_t_tears), (unsigned long)(gba_vid.missed - gba_t_missed));
			gba_t_missed = gba_vid.missed;
			// core1's longest stretch without trying for a line, with the parts of
			// its loop in it (gba_video.h GBA_C1_*), and each core's longest fill
			// of one line: past ~170 us the 8 buffers run dry (red lines)
			{
				static const char c1l[] = "LRBAabD";
				char parts[8];
				int np = 0;
				const uint32_t seen = gba_vid.c1_gap_seen;
				for (int i = 0; i < 7; i++)
					if (seen >> i & 1u) parts[np++] = c1l[i];
				parts[np] = 0;
				printf(" | c1 gap %lu us %s, fill max c0 %lu c1 %lu us", (unsigned long)(gba_vid.c1_gap / mhz), parts,
				       (unsigned long)(gba_vid.fill_max[0] / mhz), (unsigned long)(gba_vid.fill_max[1] / mhz));
				gba_vid.c1_gap = 0;
				gba_vid.fill_max[0] = gba_vid.fill_max[1] = 0;
			}
			gba_t_draw = draw;
			gba_t_wait = 0;
		}
#endif
		gba_t_lflip = gba_vid.late_flips;
		gba_t_tears = gba_vid.tears;
		// the VRAM log's fullest and overflows this window; the session's SRAM peak over its set-up use
		printf(" | log %lu/%u over %lu | sram +%lu", (unsigned long)gba_t_logmax, (unsigned)GBA_PPU_LOG_MAX,
		       (unsigned long)(gba_defer->overflows - gba_t_over),
		       (unsigned long)(sfe_mem_sram_peak() - gba_t_sram0));
		gba_t_logmax = 0;
		gba_t_over = gba_defer->overflows;
		if (gba_mp2k) printf(" | music %lu us", (unsigned long)(gba_t_mp2k / gba_t_frames));   // the HLE mixer, a frame
		// frames the game's own mixer was stubbed (gba_mix.c): every frame while the HLE plays
		if (gba_mp2k) printf(" stub %lu", (unsigned long)(gba_mix_runs() - gba_t_mix));
		gba_t_mix = gba_mix_runs();
		gba_t_mp2k = 0;
#if ENABLE_ESP
		// over BT the DAC queue's underruns don't apply: the ring's lowest fill does
		// (0 ms = the sink ran dry: a pop)
		if (gba_t_ring_min) printf(" | BT ring min %lu ms", (unsigned long)((gba_t_ring_min - 1u) * 1000u / 44100u));
		gba_t_ring_min = 0;
#endif
		printf("\n");
#if GBA_PROFILE
		// the worst frame, when it stalled: us and XIP misses per bucket
		// (sched = the scheduler and everything not in another bucket;
		// wait = core0 waiting for core1's lines, filling scanlines meanwhile)
		const gba_worst_t *const w = gba_worst;
		if (w && gba_t_max >= GBA_WORST_PRINT_US) {
			static const char *const nm[GBA_PROF_N] = { "sched", "interp", "native", "slow", "bios",
			                                            "dma", "apu", "ppu", "wait" };
			const uint32_t mhz = clock_get_hz(clk_sys) / 1000000u;
			printf("[GBA] worst %lu us:", (unsigned long)gba_t_max);
			for (int b = 0; b < GBA_PROF_N; b++)
				printf(" %s %lu/%lu", nm[b], (unsigned long)(w->cyc[b] / mhz), (unsigned long)w->miss[b]);
			printf(" (us/misses) | music %lu | waits %lu over %lu%s\n", (unsigned long)w->mp2k_us,
			       (unsigned long)w->waits, (unsigned long)w->overflows, w->skipped ? " | not drawn" : "");
		}
		// the slow frames' average, when there were a few (a stretch, not one hitch)
		if (gba_worst && gba_worst->slow_n >= 5) {
			gba_worst_t *const s = gba_worst;
			static const char *const nm[GBA_PROF_N] = { "sched", "interp", "native", "slow", "bios",
			                                            "dma", "apu", "ppu", "wait" };
			const uint32_t mhz = clock_get_hz(clk_sys) / 1000000u, n = s->slow_n;
			printf("[GBA] %lu slow frames, avg %lu us:", (unsigned long)n, (unsigned long)(s->slow_us / n));
			for (int b = 0; b < GBA_PROF_N; b++)
				printf(" %s %lu/%lu", nm[b], (unsigned long)(s->slow_cyc[b] / mhz / n), (unsigned long)(s->slow_miss[b] / n));
			printf(" | each: %lu native entries, %lu interp exits, %lu misses, %lu slow calls\n",
			       (unsigned long)(s->slow_entries / n), (unsigned long)(s->slow_interp / n),
			       (unsigned long)(s->slow_missx / n), (unsigned long)(s->slow_calls / n));
		}
		if (gba_worst) {
			gba_worst_t *const s = gba_worst;
			s->slow_n = s->slow_us = s->slow_entries = s->slow_interp = s->slow_calls = s->slow_missx = 0;
			memset(s->slow_cyc, 0, sizeof s->slow_cyc);
			memset(s->slow_miss, 0, sizeof s->slow_miss);
		}
#endif
		gba_t_win = now;
		gba_t_frames = gba_t_sum = gba_t_max = 0;
		gba_t_flips = gba_vid.flips;
		gba_t_rep = gba_vid.repeats;
		gba_t_skip = gba_defer->skipped;
		gba_t_late = gba_audio_late;
	}
#else
	gba_run_frame(g);
	gba_mp2k_step(g);
#endif
}

// Frame skip: turbo and battery save. Draws every other frame, sound off.
// Turbo runs as fast as core0 goes (~1.7x): two frames take ~20 ms, and the
// 16.7 ms of sound they make would run the DAC dry every time (audio_play
// doesn't queue in turbo). Battery save (180 MHz) runs at ~80% speed and is
// silent anyway (the loop calls audio_drain).
static void gba_core_set_frame_skip(bool on)
{
	gba_fskip = on;
	gba_fphase = false;
	if (gba_g) gba_g->apu.synth = !on;
}

static void gba_core_audio_init(void) { }   // gba_reset resets the APU

// BT: this frame's samples for the loop to send, (left, right).
static void gba_core_audio_render(int16_t *stereo)
{
	gba_t *g = gba_g;
	if (!gba_fskip) g->apu.synth = 1;
	const int16_t *s = g->apu.buf;
	for (uint32_t i = 0; i < AUDIO_SAMPLES; i++) {
		stereo[2 * i] = s[2 * i + 1];
		stereo[2 * i + 1] = s[2 * i];
	}
}

// The DAC: the queue (above).
static void gba_core_audio_play(void)
{
	if (gba_fskip) return;   // turbo: silent, and the loop runs flat out
	gba_g->apu.synth = 1;
	gba_audio_out(gba_g);
}

static void gba_core_audio_drain(void)         { gba_g->apu.synth = 0; }
static void gba_core_audio_extend_window(void) { }
static void gba_core_audio_reset_window(void)  { }
static bool gba_core_uses_motion(void)         { return false; }

// The loop's metronome (BT, battery save) waits: fill scanlines meanwhile, as
// gba_audio_out does, instead of sleeping -- core1 gets that time back.
//
// Over BT the deadline comes from the ESP ring's level, which the sink drains
// in bursts: it jitters by several ms either way (run 26 on hardware: 10-130
// frames in 5 s not drawn, 0 on the speaker). Core1 needs ~12 ms a frame, so
// two frames started close together leave it a frame behind and the next isn't
// drawn (GBA_SKIP_BACKLOG). So keep a steady beat of one frame's audio
// (GBA_BT_FRAME_US) and pull it 1/8 of the way toward the ring's deadline each
// frame. The ring's 139 ms target easily covers the slower correction. Far off
// (the first send, after the menu or a long stall): take the ring's.
#define GBA_BT_FRAME_US  16735   // 738 samples at 44.1 kHz: what the sink drains in a frame
#define GBA_BT_RESEED_US 50000
static uint32_t gba_bt_next GBA_BSS(gba_bt_next);   // the smoothed deadline (0: none yet)
static void gba_core_idle_until(uint32_t deadline_us, bool ring)
{
#if ENABLE_ESP
	if (ring) {
		const int32_t err = (int32_t)(deadline_us - (gba_bt_next + GBA_BT_FRAME_US));
		if (!gba_bt_next || err > GBA_BT_RESEED_US || err < -GBA_BT_RESEED_US) gba_bt_next = deadline_us;
		else gba_bt_next += (uint32_t)(GBA_BT_FRAME_US + err / 8);
		deadline_us = gba_bt_next;
#if GBA_TIMING
		const uint32_t fill = ESP_SPI_AUDIO_RING_FRAMES - (s_bt_free_est < ESP_SPI_AUDIO_RING_FRAMES ? s_bt_free_est : ESP_SPI_AUDIO_RING_FRAMES);
		if (!gba_t_ring_min || fill + 1u < gba_t_ring_min) gba_t_ring_min = fill + 1u;
#endif
	}
#else
	(void)ring;
#endif
	while ((int32_t)(deadline_us - time_us_32()) > 0) gba_video_c0_wait();
}

// ---- Saves -------------------------------------------------------------
// GBA/Saves/<game>/save.sav: the 128 KB save chip, then the RTC's 16-byte
// footer as mGBA writes it, so the file moves to and from mGBA as it is.
// With no save.sav yet, the PC's name for it -- GBA/<rom>.sav beside the ROM
// (mGBA's) -- is read instead, once: the next save writes save.sav.
//
// Every entry point here syncs the deferred PPU before its SD work: SD work
// parks core1 (shutdown_lcd) at once, and the core0 that waits for the last
// lines then draws them itself (gba_video.h), but a sync with core1 still on
// the picture is cheaper.
#define GBA_SAVE_STATE_MAGIC   0x31414247u   // 'GBA1'
#define GBA_SAVE_STATE_VERSION 1u

// f_read in 4 KB pieces into PSRAM or SRAM, petting the watchdog.
static bool gba_fil_read(FIL *f, void *buf, size_t len)
{
	uint8_t *p = (uint8_t *)buf;
	while (len) {
		UINT chunk = (UINT)(len > 4096 ? 4096 : len), br = 0;
		if (f_read(f, p, chunk, &br) != FR_OK || br != chunk) return false;
		p += chunk;
		len -= chunk;
		watchdog_update();
	}
	return true;
}
static int gba_state_write_io(void *ctx, void *buf, size_t len) { return gg_fil_write(ctx, buf, len) ? 0 : -1; }
static int gba_state_read_io(void *ctx, void *buf, size_t len) { return gba_fil_read((FIL *)ctx, buf, len) ? 0 : -1; }

static void gba_core_load_battery(bool hold_sd_busy)
{
	gba_t *g = gba_g;
	if (!g) {
		if (!hold_sd_busy) { shutdown_lcd(false, false); start_lcd(false, false); }
		return;
	}
	gba_ppu_sync(g);
	gg_sd_job_t j;
	bool imported = false;
	if (!gg_sd_open(&j, SAVE_BATTERY, -1, FA_READ) && j.mounted && j.fil && j.path && active_rom_filename &&
	    active_rom_filename[0]) {
		// no save.sav: GBA/<rom>.sav, the PC's
		snprintf(j.path, PATH_MAX_LEN, "%s", active_rom_filename);
		char *dot = strrchr(j.path, '.');
		if (dot && strlen(dot) == 4) {
			strcpy(dot, ".sav");
			if (f_open(j.fil, j.path, FA_READ) == FR_OK) {
				j.open = true;
				imported = true;
			}
		}
	}
	if (j.open) {
		const FSIZE_t sz = f_size(j.fil);
		if (sz < GBA_FLASH_SIZE) {
			printf("W GBA %s is %lu B, not a 128 KB flash save: ignored\n", j.path, (unsigned long)sz);
		} else if (!gba_fil_read(j.fil, g->flash, GBA_FLASH_SIZE)) {
			// Part of it read: the game must not run on that, nor may a later
			// save overwrite the file with it.
			memset(g->flash, 0xFF, GBA_FLASH_SIZE);
			gba_sav_locked = true;
			printf("E GBA %s: read failed -- playing without it, and NOT saving over it this session\n", j.path);
		} else {
			uint8_t foot[GBA_RTC_FOOTER_SIZE];
			const char *clock = "no clock in it";
			if (sz >= GBA_FLASH_SIZE + GBA_RTC_FOOTER_SIZE && gba_fil_read(j.fil, foot, sizeof foot) &&
			    gba_rtc_footer_load(g, foot) == 0) {
				clock = "clock from it";
				// mGBA's RTC is the PC's local time, and its footer stamps the
				// latch in UTC: the offset that leaves is the PC's time zone.
				// Imported, the RTC runs on the system clock (local) instead.
				if (imported) {
					g->rtc.time_offset = 0;
					clock = "clock from the system (mGBA save)";
				}
			}
			g->flash_ctl.dirty = 0;
			printf("I GBA .sav loaded: %s (%s)%s\n", j.path, clock, imported ? " -- saves go to Saves/ from now on" : "");
		}
	}
	gg_sd_close(&j, hold_sd_busy);
}

static void gba_core_save_battery(bool hold_sd_busy)
{
	// Only when the game wrote its save chip since the last save. The LCD
	// contract holds with nothing to write (docs/adding-a-core.md).
	gba_t *g = gba_g;
	if (!g || !g->flash_ctl.dirty || gba_sav_locked) {
		if (g && g->flash_ctl.dirty && gba_sav_locked) printf("W GBA .sav NOT written: the one on the card couldn't be read\n");
		if (!hold_sd_busy) { shutdown_lcd(false, false); start_lcd(false, false); }
		return;
	}
	gba_ppu_sync(g);
	gg_sd_job_t j;
	if (gg_sd_open(&j, SAVE_BATTERY, -1, FA_CREATE_ALWAYS | FA_WRITE)) {
		uint8_t foot[GBA_RTC_FOOTER_SIZE];
		gba_rtc_footer_save(g, foot);
		if (gg_fil_write(j.fil, g->flash, GBA_FLASH_SIZE) && gg_fil_write(j.fil, foot, sizeof foot)) {
			// Only the REAL save.sav is caught up. Sleep's write went to
			// sleep.sav (sd.h g_save_to_sleep_backup), which the next real
			// save deletes once it has written save.sav -- clearing dirty here
			// made that save a no-op, so the power-off after a nap threw the
			// in-game save away.
			if (!g_save_to_sleep_backup) g->flash_ctl.dirty = 0;
			printf("I GBA .sav written: %s\n", j.path);
		} else {
			printf("E GBA .sav write failed: %s\n", j.path);
		}
	}
	gg_sd_close(&j, hold_sd_busy);
}

static void gba_core_save_state(int slot, bool hold_sd_busy)
{
	gba_t *g = gba_g;
	if (!g) {
		if (!hold_sd_busy) { shutdown_lcd(false, false); start_lcd(false, false); }
		return;
	}
	gba_ppu_sync(g);
	gg_sd_job_t j;
	if (gg_sd_open(&j, SAVE_STATE, slot, FA_CREATE_ALWAYS | FA_WRITE)) {
		const uint32_t t0 = time_us_32();
		save_state_header_t hdr = {
			.magic = GBA_SAVE_STATE_MAGIC, .version = GBA_SAVE_STATE_VERSION,
			.payload_size = (uint32_t)gba_state_size(), .crc32 = 0 };
		if (gg_fil_write(j.fil, &hdr, sizeof(hdr)) && gba_state_save_stream(g, gba_state_write_io, j.fil) == 0)
			printf("I GBA state written: %s (%lu bytes, %lu ms)\n", j.path, (unsigned long)hdr.payload_size,
			       (unsigned long)((time_us_32() - t0) / 1000));
		else
			printf("E GBA state write failed: %s\n", j.path);
	}
	gg_sd_close(&j, hold_sd_busy);
}

static bool gba_core_load_state(int slot, bool hold_sd_busy)
{
	gba_t *g = gba_g;
	if (!g) {
		if (!hold_sd_busy) { shutdown_lcd(false, false); start_lcd(false, false); }
		return false;
	}
	gba_ppu_sync(g);
	bool ok = false, broken = false;
	gg_sd_job_t j;
	if (gg_sd_open(&j, SAVE_STATE, slot, FA_READ)) {
		save_state_header_t hdr;
		UINT br = 0;
		const uint32_t want = (uint32_t)gba_state_size();
		if (f_read(j.fil, &hdr, sizeof(hdr), &br) == FR_OK && br == sizeof(hdr) &&
		    hdr.magic == GBA_SAVE_STATE_MAGIC && hdr.version == GBA_SAVE_STATE_VERSION &&
		    hdr.payload_size == want && f_size(j.fil) >= sizeof(hdr) + want) {
			// Streamed straight into the machine: the size is checked first,
			// so only a failing card can stop it part way (-2, below).
			const int r = gba_state_load_stream(g, gba_state_read_io, j.fil, want);
			ok = r == 0;
			broken = r == -2;
		}
		printf("%s GBA state %s: %s\n", ok ? "I" : "E", ok ? "loaded" : broken ? "BROKE OFF part way" : "NOT loaded", j.path);
	}
	if (ok) {
		gba_mp2k_forget();
		g->flash_ctl.dirty = 1;   // the save chip is the state's now, not the .sav's: the next save writes it
	} else if (broken) {
		// The machine is half old, half new: start the game again from its .sav
		gg_sd_close(&j, true);
		gba_machine_reset();
		gba_core_load_battery(hold_sd_busy);
		return false;
	}
	gg_sd_close(&j, hold_sd_busy);
	return ok;
}

static void gba_core_clock_sync(void) { gba_clock_read(); }

// ---- The shell's UI over the game -------------------------------------
// The menu, the idle check-in and the low-battery screen draw into lvgl_fb
// and lv_buf1, with black_fb around them -- all freed for the session. While
// the game is paused they borrow VRAM's 96 KB SRAM block (46 + 46 KB + 320 B
// fit), and VRAM waits in PSRAM: g->vram points at that copy meanwhile, so a
// state saved or loaded from the menu reads and writes the right bytes. The
// frames stay: screenshots and the picker's backdrop are made from them.
_Static_assert(lvgl_fb_bytes + LVGL_BUF1_BYTES + EMU_FB_W * sizeof(uint16_t) <= GBA_VRAM_SIZE,
               "the UI's buffers fit in VRAM's block");

static void gba_core_ui_begin(void)
{
	gba_t *g = gba_g;
	if (!g || gba_ui_lent) return;
	// Every captured line drawn, the VRAM log applied: core1 has nothing left
	// to draw from VRAM, and core0 runs no frame while the UI is up.
	gba_ppu_sync(g);
	if (!gba_vram_stash) {   // (no PSRAM for the copy: the UI's buffers from the heap, wherever they fit)
		lvgl_alloc_buffers();
		black_fb_init();
		gba_ui_lent = true;
		return;
	}
	memcpy(gba_vram_stash, gba_vram, GBA_VRAM_SIZE);
	g->vram = gba_vram_stash;
	lvgl_fb = (uint16_t (*)[DISP_HOR_RES])(void *)gba_vram;
	lv_buf1 = (lv_color_t *)(void *)(gba_vram + lvgl_fb_bytes);
	black_fb = (uint16_t *)(void *)(gba_vram + lvgl_fb_bytes + LVGL_BUF1_BYTES);
	memset(black_fb, 0, EMU_FB_W * sizeof(uint16_t));
	gba_ui_lent = true;
}

// After show_gui went off: core1 is back on the frames within a line.
static void gba_core_ui_end(void)
{
	gba_t *g = gba_g;
	if (!g || !gba_ui_lent) return;
	busy_wait_us_32(100);   // let core1 finish the line it may be reading from lvgl_fb
	if (!gba_vram_stash) {
		lvgl_free_buffers();
		black_fb_deinit();
	} else {
		lvgl_fb = NULL;
		lv_buf1 = NULL;
		black_fb = NULL;
		memcpy(gba_vram, gba_vram_stash, GBA_VRAM_SIZE);
		g->vram = gba_vram;
	}
	gba_ui_lent = false;
}

// ---- The session ---------------------------------------------------------
static void gba_core_session_end(void);

// Fresh ROM: the image, the ROM and the machine (~5 s, dark; a launch with
// setup work -- the image to translate, the ROM to copy into flash -- shows
// the setup screen meanwhile and can take a minute or two). Restart Game: a
// console reset, then the .sav the menu just wrote (the reset wipes the save
// chip). false: back to the picker (the reason is in the log).
static bool gba_session_start(bool restarting)
{
	gba_fskip = false;
	gba_fphase = false;
	if (restarting && gba_g) {
		shutdown_lcd(false, false);    // core1 off the picture while the machine resets under it
		gba_machine_reset();
		gba_mp2k_forget();
		gba_core_load_battery(false);  // (starts the LCD again)
		return true;
	}
	watchdog_disable();   // the load takes seconds (a minute or so the first time); nothing here feeds it
	if (!active_rom_filename || !active_rom_filename[0]) return false;
	gba_session_on = true;
	gba_sav_locked = false;
	gba_ui_lent = false;
	// The picker's background (the last game's screen, 46 KB) stays allocated
	// when a game starts -- in SRAM, which the machine needs (run 19: one
	// frame, tearing). LVGL never draws it again, so drop the image object's
	// pointer instead of detaching it: it can be a stale launcher object.
	g_bg_img = NULL;
	g_bg_fade = NULL;
	lvgl_bg_free_current();
	gba_clock_read();
	printf("[GBA] starting %s\n", active_rom_filename);
	gba_t *g = gba_machine_load(active_rom_filename, false);
	if (gba_load_info[0]) printf("[GBA] %s", gba_load_info);
	printf("[GBA] %s\n", gba_load_msg);
	if (!g) {
		gba_core_session_end();   // the shell's buffers back, the panel on
		return false;
	}
	gba_audio_start(g);
	gba_mp2k_begin(g);
	gba_set_defer(g, true);
	gba_ppu_tall = (gba_ppu_tall_t){ 0, GBA_H };   // (each frame sets its own: gba_core_run_frame)
	gba_video_begin(g, gba_defer);
	start_lcd(false, true);   // panel up; core1 relaunched (the load reset it) into the picture
#if GBA_TIMING
	gba_t_win = 0;
	gba_t_flips = gba_vid.flips;
	gba_t_rep = gba_vid.repeats;
	gba_t_skip = gba_defer->skipped;
	gba_t_late = gba_audio_late;
	gba_t_lflip = gba_vid.late_flips;
	gba_t_tears = gba_vid.tears;
	gba_t_missed = gba_vid.missed;
	gba_t_draw = gba_vid.core1_cyc + gba_vid.conv_cyc - gba_vid.scan_cyc_in;
	gba_t_wait = 0;
	gba_t_logmax = 0;
	gba_t_over = gba_defer->overflows;
#if GBA_PROFILE
	gba_worst_begin();
#endif
	// (last: SRAM taken from here on is what the reserve covers -- the menu,
	// saves, screenshots, the clock...)
	gba_t_sram0 = (uint32_t)sfe_mem_sram_in_use();
	sfe_mem_sram_peak_reset();
#endif
	return true;
}

// Back to the picker (or a failed start): the machine's memory back, the
// shell's display buffers as at boot, the panel on.
static void gba_core_session_end(void)
{
	if (!gba_session_on) return;
	gba_ppu_tall = (gba_ppu_tall_t){ 0, GBA_H };   // (the bench and the next session start plain)
#if GBA_TIMING
	printf("[GBA] session: SRAM peak +%lu B over its set-up use (reserve %lu)\n",
	       (unsigned long)(sfe_mem_sram_peak() - gba_t_sram0), (unsigned long)GBA_SRAM_RESERVE);
#endif
	gba_session_on = false;
	shutdown_lcd(false, false);   // core1 parked: off the frames before they go
	if (gba_ui_lent) gba_core_ui_end();
	fb_ext_end();
	gba_video_end();
	gba_audio_stop();
	gba_mp2k_end();
#if GBA_TIMING && GBA_PROFILE
	gba_worst_end();
#endif
	gba_machine_free();
	fb_init();
	start_lcd(false, true);       // (core1 relaunched if a failed load left it reset)
}

// The GBA core's slice of the game-only RAM region (linker_custom.ld).
static const emu_core_t gba_core = {
	.name = "GBA",
	.ram_code_start  = __game_core_gba_start__,
	.ram_code_end    = __game_core_gba_end__,
	.ram_code_source = __game_core_gba_source__,
	.ram_bss_start   = __game_bss_gba_start__,
	.ram_bss_end     = __game_bss_gba_end__,
	.set_input      = gba_core_set_input,
	.frame_begin    = gba_core_frame_begin,
	.run_frame      = gba_core_run_frame,
	.set_frame_skip = gba_core_set_frame_skip,
	.audio_init          = gba_core_audio_init,
	.audio_render        = gba_core_audio_render,
	.audio_drain         = gba_core_audio_drain,
	.audio_extend_window = gba_core_audio_extend_window,
	.audio_reset_window  = gba_core_audio_reset_window,
	.uses_motion  = gba_core_uses_motion,
	.load_battery = gba_core_load_battery,
	.save_battery = gba_core_save_battery,
	.save_state   = gba_core_save_state,
	.load_state   = gba_core_load_state,
	.clock_sync   = gba_core_clock_sync,
	.session_end  = gba_core_session_end,
	.audio_play   = gba_core_audio_play,
	.idle_until   = gba_core_idle_until,
	.ui_begin     = gba_core_ui_begin,
	.ui_end       = gba_core_ui_end,
};
#endif // ENABLE_GBA

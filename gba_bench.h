// ================================================================
// Emerald device benchmark (docs/gba-emerald.md section 11, E3 step 2).
//
// GBA_BENCH (settings.h) = 1, then HOLD LEFT while powering on (RIGHT is the
// GG bench; never SELECT: that enters the bootloader). It needs on the SD card:
//   GBA/emerald.pp   the recompiled image, made on the PC from your own ROM:
//                    tools/gba_host/gba_host ROM tools/gba_host/boot.script \
//                        --rt tools/gba_recipe/out/emerald_usa.recipe --pp-out emerald.pp
//   GBA/<name>.gba   your Pokemon Emerald (US) ROM
// Memory: gba_t (~40 KB: IWRAM, palette, OAM, I/O...) first, so it gets the
// boot heap's SRAM hole; VRAM (96 KB) in the game-only RAM region (no game is
// loaded); EWRAM, the save chip, the frame buffer, the BIOS stub and the ROM
// chunks wherever malloc puts them (PSRAM).
//
// First run: writes the image into the flash slot at 4.75 MB, 4 KB sector by
// sector (about a minute; sectors that already match are skipped), loads the ROM's 1 MB chunks into PSRAM until PSRAM
// is full and the rest into flash after the image (only sectors that differ
// are rewritten). Then it runs the game with no picture and no sound (the PPU
// still draws every line into its own buffer, so its cost counts) as fast as
// it can, and prints every 5 s (USB serial reconnects after boot):
//   frame avg / max in us against the 16 735 a frame has, and the share of it
//   spent drawing (PPU) vs running the game (recompiled code + interpreter);
//   native entries and slow-path C calls per frame; where everything landed.
// Buttons work (A B START SELECT D-pad), blind. Power switch off = off.
// ================================================================

#include <stdarg.h>

// The core's two host hooks (cores/gba/gba.h). Always defined: the core's
// files are in every build (unreferenced unless GBA_BENCH, so the linker
// drops them).
uint32_t gba_host_unix_time(void) { return 1763380800u; }   // 2026-11-17 12:00 UTC, as the PC tool
void gba_host_log(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
}

#if GBA_BENCH
#include "cores/gba/gba.h"
#include "cores/gba/gba_rt.h"
#include "cores/gba/gba_pp.h"
#include "hardware/flash.h"

#define GBA_SLOT_OFF  0x4C0000u                 // = the image's base - XIP_BASE (gba_rec_uc.c GBA_PP_BASE)
#define GBA_FLASH_END (16u << 20)
#define GBA_BLK       0x1000u                   // flash sector (4 KB): erased + programmed at once

// The flash staging buffer must be SRAM (flash is programmed while the QMI,
// which PSRAM also sits behind, is busy) and the boot heap can't be trusted
// to have it: a static, only in bench builds.
static uint8_t gba_stage[GBA_BLK] __attribute__((aligned(4)));
extern char __game_ram_start__[], __game_ram_end__[];   // game-only RAM: idle during the bench

extern const uint32_t gba_rt_table[];           // cores/gba/gba_rt_m33.S
extern const uint8_t gba_rt_end[];
extern char __flash_binary_end;                 // pico SDK linker script: end of the firmware

static char gba_bench_msg[200] = "starting";
static char gba_bench_info[1024];  // heap / image / ROM details, reprinted every 5 s (400 truncated the chunk map)
#define GBA_INFO(...) snprintf(gba_bench_info + strlen(gba_bench_info), sizeof gba_bench_info - strlen(gba_bench_info), __VA_ARGS__)
static uint32_t gba_bench_us(void) { return time_us_32(); }

static bool gba_in_sram(const void *p)
{
	return (uintptr_t)p >= SRAM_BASE && (uintptr_t)p < SRAM_END;
}

// Write one 4 KB sector of flash at off from the SRAM staging buffer, unless
// it already holds exactly that. core1 is reset (shutdown_lcd(.., true)) for
// the whole SD phase, so nothing else runs from flash while it is written.
static bool gba_flash_block(uint32_t off, const uint8_t *stage, uint32_t len)
{
	if (memcmp((const void *)(XIP_BASE + off), stage, len) == 0) return false;
	uint32_t ints = save_and_disable_interrupts();
	flash_range_erase(off, GBA_BLK);   // 4 KB sector
	flash_range_program(off, stage, (len + FLASH_PAGE_SIZE - 1) & ~(FLASH_PAGE_SIZE - 1));
	restore_interrupts(ints);
	return true;
}

// Copy len bytes of the open file at pos into flash at off (sector aligned).
// Returns sectors rewritten, or -1 on a read error.
static int gba_flash_from_file(FIL *fil, uint32_t pos, uint32_t off, uint32_t len, uint8_t *stage)
{
	int written = 0;
	if (f_lseek(fil, pos) != FR_OK) return -1;
	for (uint32_t done = 0; done < len; done += GBA_BLK) {
		uint32_t n = len - done < GBA_BLK ? len - done : GBA_BLK;
		UINT br = 0;
		memset(stage, 0xFF, GBA_BLK);
		if (f_read(fil, stage, n, &br) != FR_OK || br != n) return -1;
		written += gba_flash_block(off + done, stage, n);
	}
	return written;
}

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
#define GBA_SRAM_RESERVE (12u * 1024u)   // left free for the firmware (printf, USB...)
static int gba_ew_sram;                  // EWRAM pages that got SRAM

// The main PSRAM pool (never SRAM), else whatever malloc finds.
static void *gba_psram_alloc(size_t n)
{
	void *p = sfe_mem_psram_malloc(n);
	return p ? p : malloc(n);
}

// Deferred PPU (gba.h): core1 draws the lines core0 captures. The bench
// alternates 5 s windows: PPU on core0 (drawn at once), then on core1.
static gba_ppu_defer_t *gba_bench_defer;
static gba_t *gba_core1_g;
static volatile uint32_t gba_core1_cyc;          // core1 cycles spent drawing (its own DWT)

static void __no_inline_not_in_flash_func(gba_core1_worker)(void)
{
	gba_t *g = gba_core1_g;
#if GBA_PROFILE
	// core1's own DWT cycle counter (each core has one)
	GBA_PROF_REG(PPB_BASE + M33_DEMCR_OFFSET) |= M33_DEMCR_TRCENA_BITS;
	GBA_PROF_REG(PPB_BASE + M33_DWT_CTRL_OFFSET) |= M33_DWT_CTRL_CYCCNTENA_BITS;
	for (;;) {
		const uint32_t t0 = GBA_PROF_REG(PPB_BASE + M33_DWT_CYCCNT_OFFSET);
		if (gba_ppu_defer_step(g))
			gba_core1_cyc += GBA_PROF_REG(PPB_BASE + M33_DWT_CYCCNT_OFFSET) - t0;
	}
#else
	for (;;) gba_ppu_defer_step(g);
#endif
}

// ---------------------------------------------------------------- the picture
// GBA_BENCH_DISPLAY 1: core1 feeds the panel AND draws the lines (the PPU
// stays on core1), frames are paced to two panel refreshes (59.73 fps), and
// the buttons play the game. 240x160 (GBA BGR555) scaled 4:3 to 320x213,
// centred in the 288-line game window the other systems use.
#ifndef GBA_BENCH_DISPLAY
#define GBA_BENCH_DISPLAY 1
#endif
#if GBA_BENCH_DISPLAY
#define GBA_OUT_H   213                                // 160 * 4 / 3
static volatile uint32_t gba_refreshes;               // panel refreshes begun (core1)
static volatile uint32_t gba_scan_cyc_in, gba_scan_cyc_out;   // scanout cycles inside / outside drawing a line
static bool gba_in_draw;

static void __no_inline_not_in_flash_func(gba_fill_scanline)(struct scanvideo_scanline_buffer *b)
{
	const uint32_t line = scanvideo_scanline_number(b->scanline_id);
	if (line == 0) gba_refreshes++;
	uint32_t *d = (uint32_t *)raw_scanline_prepare(b, VGA_MODE.width);   // 320 pixels
	const int32_t oy = (int32_t)line - (int32_t)(g_top_padding + 1) - (FB_WIN_H - GBA_OUT_H) / 2;
	if (oy < 0 || oy >= GBA_OUT_H) {
		for (int i = 0; i < 160; i++) d[i] = 0;
	} else {
		// GBA line oy * 3/4; per 6 source pixels (3 words, 2 a word) 8 out:
		// a b c d e f -> a a b c d d e f. BGR555 -> RGB565 two at a time.
		const uint32_t *s = (const uint32_t *)(gba_core1_g->frame_buf + (((uint32_t)oy * 3u) >> 2) * GBA_W);
#define GBA_565x2(w) ((((w) & 0x001F001Fu) << 11) | (((w) & 0x03E003E0u) << 1) | (((w) & 0x7C007C00u) >> 10))
		for (int i = 0; i < GBA_W / 2; i += 3) {
			const uint32_t w0 = GBA_565x2(s[i]), w1 = GBA_565x2(s[i + 1]), w2 = GBA_565x2(s[i + 2]);
			d[0] = (w0 & 0xFFFFu) * 0x10001u;
			d[1] = (w0 >> 16) | (w1 << 16);
			d[2] = (w1 >> 16) * 0x10001u;
			d[3] = w2;
			d += 4;
		}
#undef GBA_565x2
	}
	raw_scanline_finish(b);
}

// Fill every scanline buffer that is free: before each GBA line and between
// its parts (gba_ppu_yield), so the panel never waits on the PPU.
static void __no_inline_not_in_flash_func(gba_scanout_service)(void)
{
	struct scanvideo_scanline_buffer *b;
#if GBA_PROFILE
	const uint32_t t0 = GBA_PROF_REG(PPB_BASE + M33_DWT_CYCCNT_OFFSET);
#endif
	while ((b = scanvideo_begin_scanline_generation(false)) != NULL) {
		gba_fill_scanline(b);
		scanvideo_end_scanline_generation(b);
	}
#if GBA_PROFILE
	const uint32_t dt = GBA_PROF_REG(PPB_BASE + M33_DWT_CYCCNT_OFFSET) - t0;
	if (gba_in_draw) gba_scan_cyc_in += dt;
	else gba_scan_cyc_out += dt;
#endif
}

static void __no_inline_not_in_flash_func(gba_core1_display)(void)
{
	gba_t *g = gba_core1_g;
	// the scanvideo feed IRQ on this core, as main_core1 does
	scanvideo_feed_irq_enable(true);
	scanvideo_timing_enable(true);
#if GBA_PROFILE
	GBA_PROF_REG(PPB_BASE + M33_DEMCR_OFFSET) |= M33_DEMCR_TRCENA_BITS;
	GBA_PROF_REG(PPB_BASE + M33_DWT_CTRL_OFFSET) |= M33_DWT_CTRL_CYCCNTENA_BITS;
#endif
	for (;;) {
		gba_scanout_service();
#if GBA_PROFILE
		const uint32_t t0 = GBA_PROF_REG(PPB_BASE + M33_DWT_CYCCNT_OFFSET);
		gba_in_draw = true;
		const int drew = gba_ppu_defer_step(g);
		gba_in_draw = false;
		if (drew) gba_core1_cyc += GBA_PROF_REG(PPB_BASE + M33_DWT_CYCCNT_OFFSET) - t0;
#else
		gba_ppu_defer_step(g);
#endif
	}
}
#endif

static gba_rt_t gba_bench_rt;
static gba_rt_addrs_t gba_bench_addrs;
static gba_rec_ctx_t *gba_bench_ctx;
static void (*gba_bench_enter)(gba_rec_ctx_t *, uint32_t);
static void gba_bench_exec(gba_rec_ctx_t *ctx, uint32_t host_pc) { gba_bench_enter(ctx, host_pc); }

// Draw on core1 (deferred) or at once on core0. Between frames only: drains
// first, then rebuilds the native code's region tables (video memory goes
// through C while deferred). The worker's counters stay monotonic.
static void gba_bench_set_defer(gba_t *g, bool on)
{
	if (on == (g->ppu_defer != NULL)) return;
	gba_ppu_sync(g);
	if (on) {
		gba_bench_defer->vblank = 0;
		gba_bench_defer->log_n = 0;
	}
	__atomic_store_n(&g->ppu_defer, on ? gba_bench_defer : NULL, __ATOMIC_RELEASE);
	gba_rt_init(&gba_bench_rt, g, (const uint8_t *)(XIP_BASE + GBA_SLOT_OFF), gba_bench_ctx, &gba_bench_addrs,
	            gba_bench_exec);
}

// Everything from the SD card. NULL + gba_bench_msg on failure.
static gba_t *gba_bench_load(void)
{
	static gba_rom_map_t map;
	static char rom_name[64];
	gba_t *g = NULL;
	const uint8_t *slot = (const uint8_t *)(XIP_BASE + GBA_SLOT_OFF);
	const gba_pp_hdr_t *pp = NULL;
	int img_blocks = 0, rom_blocks = 0, n_psram = 0, n_flash = 0;
	uint32_t kb_psram = 0, kb_flash = 0;
	uint8_t *stage = gba_stage;
	bool lcd_off = false;
	GBA_INFO("heap at start: SRAM %lu KB used of %lu, largest free block %lu KB | PSRAM %lu KB used of %lu, "
	       "explicit %lu KB used of %lu\n",
	       (unsigned long)(sfe_mem_sram_used() / 1024), (unsigned long)(sfe_mem_sram_size() / 1024),
	       (unsigned long)(sfe_mem_sram_max_free_size() / 1024), (unsigned long)(sfe_mem_psram_used() / 1024),
	       (unsigned long)(sfe_mem_psram_size() / 1024), (unsigned long)(psram_explicit_used() / 1024),
	       (unsigned long)(psram_explicit_size() / 1024));

	shutdown_lcd(false, true);
	sd_card_t *pSD = sd_get_by_num(0);
	if ((uintptr_t)&__flash_binary_end > XIP_BASE + GBA_SLOT_OFF) {   // never write over the firmware
		snprintf(gba_bench_msg, sizeof gba_bench_msg, "firmware (%lu KB) reaches the slot at %lu KB: move GBA_SLOT_OFF",
		         (unsigned long)(((uintptr_t)&__flash_binary_end - XIP_BASE) / 1024), (unsigned long)(GBA_SLOT_OFF / 1024));
		goto out_nomount;
	}
	if (!__atomic_load_n(&core1_needs_launch, __ATOMIC_ACQUIRE)) {   // core1 never parked: still running from flash
		snprintf(gba_bench_msg, sizeof gba_bench_msg, "core1 did not stop, so flash can't be written: power-cycle and retry");
		goto out_nomount;
	}
	// Blind bench: the display stays off (core1 stays reset), so its buffers --
	// GB's three frame buffers and LVGL's full-screen + draw buffers, ~288 KB --
	// go back to the SRAM heap for the machine, as a game session would have it.
	lcd_off = true;
	fb_deinit();
	black_fb_deinit();
	lvgl_free_buffers();
	GBA_INFO("heap after freeing the display buffers: SRAM %lu KB used of %lu, largest free block %lu KB\n",
	         (unsigned long)(sfe_mem_sram_used() / 1024), (unsigned long)(sfe_mem_sram_size() / 1024),
	         (unsigned long)(sfe_mem_sram_max_free_size() / 1024));
	if ((size_t)(__game_ram_end__ - __game_ram_start__) < GBA_VRAM_SIZE) {
		snprintf(gba_bench_msg, sizeof gba_bench_msg, "game RAM region too small for VRAM");
		goto out_nomount;
	}
	if (f_mount(&pSD->fatfs, pSD->pcName, 1) != FR_OK) {
		snprintf(gba_bench_msg, sizeof gba_bench_msg, "SD mount failed");
		goto out_nomount;
	}

	// 1. the image into the flash slot
	{
		FIL fil;
		if (f_open(&fil, "GBA/emerald.pp", FA_READ) != FR_OK) {
			snprintf(gba_bench_msg, sizeof gba_bench_msg, "no GBA/emerald.pp on the SD card (see gba_bench.h)");
			goto out;
		}
		gba_pp_hdr_t h;
		UINT br = 0;
		const uint32_t blob_crc = gba_pp_crc32(0, gba_rt_table, (uint32_t)(gba_rt_end - (const uint8_t *)gba_rt_table));
		if (f_read(&fil, &h, sizeof h, &br) != FR_OK || br != sizeof h || h.magic != GBA_PP_MAGIC ||
		    h.version != GBA_PP_VERSION || h.base != XIP_BASE + GBA_SLOT_OFF || h.total_size != f_size(&fil) ||
		    GBA_SLOT_OFF + h.total_size > GBA_FLASH_END) {
			snprintf(gba_bench_msg, sizeof gba_bench_msg, "GBA/emerald.pp is not an image for this slot");
			f_close(&fil);
			goto out;
		}
		if (h.blob_crc != blob_crc) {
			snprintf(gba_bench_msg, sizeof gba_bench_msg, "GBA/emerald.pp was made with other helpers: rebuild it");
			f_close(&fil);
			goto out;
		}
		const uint32_t t0 = time_us_32();
		img_blocks = gba_flash_from_file(&fil, 0, GBA_SLOT_OFF, h.total_size, stage);
		f_close(&fil);
		pp = gba_pp_check(slot, h.total_size, 1);
		if (img_blocks < 0 || !pp) {
			snprintf(gba_bench_msg, sizeof gba_bench_msg, "writing the image failed (%s)", img_blocks < 0 ? "SD read" : "CRC");
			goto out;
		}
		GBA_INFO("image: %u KB, %d of %u sectors rewritten in %lu ms\n", (unsigned)(h.total_size / 1024),
		       img_blocks, (unsigned)((h.total_size + GBA_BLK - 1) / GBA_BLK), (unsigned long)((time_us_32() - t0) / 1000));
	}

	// 2. the machine, hottest first so it gets the SRAM: gba_t (IWRAM = the
	// guest stack, palette, OAM, I/O), the context, the PPU's output, then EWRAM
	// page by page in the measured order of use (gba_ewram_hot) while SRAM keeps
	// GBA_SRAM_RESERVE free. The rest of EWRAM and what is touched rarely (save
	// chip, BIOS stub, the ROM's zero / 0xFF pages) go to the main PSRAM pool:
	// the explicit heap is kept for ROM chunks.
	g = malloc(sizeof(gba_t));
	gba_rec_ctx_t *ctx = malloc(sizeof(gba_rec_ctx_t));
	uint16_t *frame = malloc(GBA_W * GBA_H * sizeof(uint16_t));
	gba_bench_defer = calloc(1, sizeof(gba_ppu_defer_t));   // core1's line captures + core0's back copies / log
	if (gba_bench_defer) gba_bench_defer->external = 1;
	gba_memory_t mem;
	memset(&mem, 0, sizeof mem);
	uint64_t seen = 0;
	bool ew_ok = true;
	for (int k = 0; k < GBA_EWRAM_PAGES; k++) {
		const int i = gba_ewram_hot[k];
		seen |= 1ull << i;
		uint8_t *p = NULL;
		if (sfe_mem_sram_size() - sfe_mem_sram_used() >= GBA_EWRAM_PAGE + GBA_SRAM_RESERVE) p = malloc(GBA_EWRAM_PAGE);
		if (p && gba_in_sram(p)) gba_ew_sram++;
		if (!p) p = gba_psram_alloc(GBA_EWRAM_PAGE);
		if (!p) ew_ok = false;
		mem.ewram[i] = p;
	}
	uint8_t *save = gba_psram_alloc(GBA_FLASH_SIZE), *bios = gba_psram_alloc(GBA_BIOS_SIZE);
	uint8_t *zero = pp->zero_len ? gba_psram_alloc(pp->zero_len) : NULL;
	const bool need_ff = gba_rt_rom_needs_fill(pp->rom_len, pp->rom_fill, 0xFF);
	uint8_t *ff = need_ff ? gba_psram_alloc(GBA_RT_ROM_PAGE) : NULL;
	if (!ctx || !g || !gba_bench_defer || !ew_ok || seen != ~0ull || !save || !bios || !frame || (pp->zero_len && !zero) ||
	    (need_ff && !ff)) {
		snprintf(gba_bench_msg, sizeof gba_bench_msg, "out of memory for the machine");
		g = NULL;
		goto out;
	}
	if (zero) memset(zero, 0x00, pp->zero_len);
	if (ff) memset(ff, 0xFF, GBA_RT_ROM_PAGE);
	memset(g, 0, sizeof(gba_t));

	// 3. the ROM, chunk by chunk: PSRAM while it lasts, then flash after the image
	{
		DIR dir;
		FILINFO fno;
		FIL fil;
		if (f_findfirst(&dir, &fno, "GBA", "*.gba") != FR_OK || !fno.fname[0]) {
			snprintf(gba_bench_msg, sizeof gba_bench_msg, "no .gba in GBA/ on the SD card");
			g = NULL;
			goto out;
		}
		snprintf(rom_name, sizeof rom_name, "%s", fno.fname);
		f_closedir(&dir);
		char path[300];
		snprintf(path, sizeof path, "GBA/%s", rom_name);
		if (f_open(&fil, path, FA_READ) != FR_OK || f_size(&fil) != (16u << 20)) {
			snprintf(gba_bench_msg, sizeof gba_bench_msg, "%s: not a 16 MB ROM", rom_name);
			g = NULL;
			goto out;
		}
		uint32_t flash_at = (GBA_SLOT_OFF + pp->total_size + GBA_BLK - 1) & ~(GBA_BLK - 1);
		const uint32_t t0 = time_us_32();
		// placement order: chunk 0 first (it must be in PSRAM: writable), then
		// the rest largest first, each into the main PSRAM pool, else the
		// explicit heap, else flash -- so the smaller chunks fill the gaps
		uint8_t order[16], n_order = 0;
		char where[17] = "................";   // per chunk: P main pool, X explicit heap, F flash, . empty
		for (uint32_t c = 0; c < 16; c++) {
			map.len[c] = pp->rom_len[c];
			map.fill[c] = pp->rom_fill[c];
			if (map.len[c]) order[n_order++] = (uint8_t)c;
		}
		for (int i = 1; i < n_order; i++) {
			for (int j = i + 1; j < n_order; j++) {
				if (map.len[order[j]] > map.len[order[i]]) { uint8_t t = order[i]; order[i] = order[j]; order[j] = t; }
			}
		}
		for (int k = 0; k < n_order; k++) {
			const uint32_t c = order[k], len = map.len[c];
			uint8_t *p = malloc(len);
			where[c] = 'P';
			if (!p) { p = psram_malloc(len); where[c] = 'X'; }
			if (!p) where[c] = 'F';
			if (p) {
				UINT br = 0;
				if (f_lseek(&fil, c * GBA_ROM_CHUNK) != FR_OK || f_read(&fil, p, len, &br) != FR_OK || br != len) {
					snprintf(gba_bench_msg, sizeof gba_bench_msg, "ROM read failed (chunk %lu)", (unsigned long)c);
					f_close(&fil);
					g = NULL;
					goto out;
				}
				map.ptr[c] = p;
				n_psram++;
				kb_psram += len / 1024;
			} else {
				uint32_t span = (len + GBA_BLK - 1) & ~(GBA_BLK - 1);
				int w = c == 0 || flash_at + span > GBA_FLASH_END ? -1
				      : gba_flash_from_file(&fil, c * GBA_ROM_CHUNK, flash_at, len, stage);
				if (w < 0) {   // chunk 0 must be writable (the cart GPIO bytes live in it)
					snprintf(gba_bench_msg, sizeof gba_bench_msg, "no room for ROM chunk %lu (%lu KB; flash free %lu KB; chunks 0-F: %s)",
					         (unsigned long)c, (unsigned long)(len / 1024), (unsigned long)((GBA_FLASH_END - flash_at) / 1024), where);
					f_close(&fil);
					g = NULL;
					goto out;
				}
				rom_blocks += w;
				map.ptr[c] = (const uint8_t *)(XIP_BASE + flash_at);
				flash_at += span;
				n_flash++;
				kb_flash += len / 1024;
			}
		}
		f_close(&fil);
		GBA_INFO("ROM %s: %d chunks (%lu KB) in PSRAM, %d (%lu KB) in flash (%d sectors rewritten), %lu ms\n"
		         "chunks 0-F: %s (P PSRAM, X explicit heap, F flash) | PSRAM after: %lu of %lu KB, explicit %lu of %lu KB, "
		         "flash free %lu KB\n",
		         rom_name, n_psram, (unsigned long)kb_psram, n_flash, (unsigned long)kb_flash, rom_blocks,
		         (unsigned long)((time_us_32() - t0) / 1000), where,
		         (unsigned long)(sfe_mem_psram_used() / 1024), (unsigned long)(sfe_mem_psram_size() / 1024),
		         (unsigned long)(psram_explicit_used() / 1024), (unsigned long)(psram_explicit_size() / 1024),
		         (unsigned long)((GBA_FLASH_END - flash_at) / 1024));
	}

	// 4. reset and hook up the runtime
	// VRAM (read per pixel by the PPU) in the idle game-only region: SRAM
	mem.flash = save;
	mem.vram = (uint8_t *)__game_ram_start__;
	mem.bios = bios;
	mem.frame_buf = frame;
	gba_set_memory(g, &mem);
	gba_set_rom_map(g, &map);
	gba_reset(g, NULL, 16u << 20);
	g->idle_pc = pp->idle_pc;
	{   // your battery save, GBA/*.sav (the 128 KB flash chip), so Continue works.
		// Read only: nothing is written back to the card.
		DIR dir;
		FILINFO fno;
		FIL fil;
		if (f_findfirst(&dir, &fno, "GBA", "*.sav") == FR_OK && fno.fname[0]) {
			char path[300];
			snprintf(path, sizeof path, "GBA/%s", fno.fname);
			UINT br = 0;
			if (f_open(&fil, path, FA_READ) == FR_OK) {
				// the first 128 KB, as gba_host --sav: mGBA appends a 16-byte RTC footer
				if (f_size(&fil) >= GBA_FLASH_SIZE && f_read(&fil, save, GBA_FLASH_SIZE, &br) == FR_OK && br == GBA_FLASH_SIZE)
					GBA_INFO("save: %s loaded (read only)\n", fno.fname);
				else
					GBA_INFO("save: %s is smaller than a 128 KB flash save: ignored\n", fno.fname);
				f_close(&fil);
			}
		} else {
			GBA_INFO("save: none in GBA/ (new game only)\n");
		}
		f_closedir(&dir);
	}
	{   // kept: switching the PPU between cores rebuilds the region tables
		gba_rt_addrs_t *a = &gba_bench_addrs;
		memset(a, 0, sizeof *a);
		a->ctx = (uint32_t)ctx;
		a->g = (uint32_t)g;
		for (int i = 0; i < GBA_EWRAM_PAGES; i++) a->ewram[i] = (uint32_t)mem.ewram[i];
		a->vram = (uint32_t)__game_ram_start__;
		for (int c = 0; c < 16; c++) a->rom_chunk[c] = (uint32_t)map.ptr[c];
		a->zero = (uint32_t)zero;
		a->ff = (uint32_t)ff;
		a->slow = (uint32_t)gba_rt_slow;
		gba_bench_ctx = ctx;
		gba_bench_enter = (void (*)(gba_rec_ctx_t *, uint32_t))(gba_rt_entry(pp, slot, GBA_RT_ENTER) | 1);
		gba_rt_init(&gba_bench_rt, g, slot, ctx, a, gba_bench_exec);
	}
	gba_core1_g = g;   // core1 starts in gba_bench_run, once the card is unmounted
	GBA_INFO("SRAM after the machine: %lu KB used of %lu, largest free block %lu KB\n",
	         (unsigned long)(sfe_mem_sram_used() / 1024), (unsigned long)(sfe_mem_sram_size() / 1024),
	         (unsigned long)(sfe_mem_sram_max_free_size() / 1024));
	snprintf(gba_bench_msg, sizeof gba_bench_msg,
	         "%s | gba_t %s (%u B), ctx %s, EWRAM %d/64 pages SRAM (hottest first), frame %s | ROM %d chunks PSRAM (%lu KB) + %d flash (%lu KB)",
	         rom_name, gba_in_sram(g) ? "SRAM" : "PSRAM", (unsigned)sizeof(gba_t), gba_in_sram(ctx) ? "SRAM" : "PSRAM",
	         gba_ew_sram, gba_in_sram(g->frame_buf) ? "SRAM" : "PSRAM",
	         n_psram, (unsigned long)kb_psram, n_flash, (unsigned long)kb_flash);

out:
	f_unmount(pSD->pcName);
out_nomount:
	if (!lcd_off) start_lcd(false, true);   // display buffers freed: it stays off
	return g;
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

static void gba_bench_run(void)
{
	gba_t *g = gba_bench_load();
	__atomic_store_n(&emu_active, false, __ATOMIC_RELEASE);
	gba_prof_now = gba_bench_us;
#if GBA_PROFILE
	// the M33's DWT cycle counter clocks the split
	GBA_PROF_REG(PPB_BASE + M33_DEMCR_OFFSET) |= M33_DEMCR_TRCENA_BITS;
	GBA_PROF_REG(PPB_BASE + M33_DWT_CTRL_OFFSET) |= M33_DWT_CTRL_CYCCNTENA_BITS;
	const bool have_cyccnt = !(GBA_PROF_REG(PPB_BASE + M33_DWT_CTRL_OFFSET) & M33_DWT_CTRL_NOCYCCNT_BITS);
	memset(gba_prof, 0, sizeof gba_prof);
#endif

	uint32_t frames = 0, sum = 0, max = 0, ppu = 0, window_start = time_us_32();
	uint64_t entries0 = 0, slow0 = 0;
	uint16_t keys = 0;
	uint32_t window = 0, waits0 = 0, over0 = 0, core1_0 = 0;
#if GBA_BENCH_DISPLAY
	// The picture: the panel back on with core1 as ours -- it feeds the panel
	// and draws the lines -- so the PPU stays on core1 and frames are paced
	// to two panel refreshes. Buttons play the game.
	uint32_t refresh0 = 0, late = 0, scan_in0 = 0, scan_out0 = 0;
	if (g) {
		gba_bench_set_defer(g, true);
		gba_ppu_yield = gba_scanout_service;
		start_lcd(false, false);                 // panel up + timing on; core1 is launched here instead
#if !PICO_SCANVIDEO_ENABLE_DEN_PIN
		gpio_write(GPIO_DPI_DEN, 1);
#endif
		lcd_set_pwm_direct(lcd_led_duty_cycle);  // backlight at the user's level
		core1_needs_launch = false;
		multicore_launch_core1(gba_core1_display);
		refresh0 = gba_refreshes;
	}
#else
	if (g) multicore_launch_core1(gba_core1_worker);   // idles while the PPU draws on core0
#endif

	while (true) {
		if (!gpio_read(GPIO_SW_OUT)) {          // power switch off
			release_power();
			sleep_ms(100);
			watchdog_reboot(0, 0, 0);
		}
		const uint32_t now = time_us_32();
		if (now - window_start >= 5000000u) {
			if (gba_bench_info[0]) printf("[GBA bench] %s", gba_bench_info);
			if (!g || !frames) {
				printf("[GBA bench] %s\n", gba_bench_msg);
			} else {
				const uint32_t avg = sum / frames;
				const bool on1 = g->ppu_defer != NULL;
				printf("[GBA bench] === PPU on %s === frame avg %lu us max %lu us of 16735 (%lu%%) -> ~%lu fps uncapped | "
				       "PPU %lu us, game %lu us | per frame: %lu native entries, %lu slow calls | %s\n",
				       on1 ? "core1" : "core0", (unsigned long)avg, (unsigned long)max, (unsigned long)(avg * 100u / 16735u),
				       (unsigned long)(avg ? 1000000u / avg : 0), (unsigned long)(ppu / frames),
				       (unsigned long)((sum - ppu) / frames),
				       (unsigned long)((gba_bench_rt.st.entries - entries0) / frames),
				       (unsigned long)((gba_bench_rt.st.slow - slow0) / frames), gba_bench_msg);
				if (on1) {
					const uint32_t mhz = clock_get_hz(clk_sys) / 1000000u;
#if GBA_BENCH_DISPLAY
					const uint32_t s_in = gba_scan_cyc_in - scan_in0, s_out = gba_scan_cyc_out - scan_out0;
					printf("[GBA bench] core1: PPU %lu us + scanout %lu us per frame (of 16735) | frames late %lu of %lu | "
					       "core0 waited for core1 %lu times/frame, VRAM log full %lu times\n",
					       (unsigned long)((gba_core1_cyc - core1_0 - s_in) / mhz / frames),
					       (unsigned long)((s_in + s_out) / mhz / frames), (unsigned long)late, (unsigned long)frames,
					       (unsigned long)((gba_bench_defer->waits - waits0) / frames),
					       (unsigned long)(gba_bench_defer->overflows - over0));
#else
					printf("[GBA bench] core1 drew %lu us/frame | core0 waited for it %lu times/frame, VRAM log full %lu times\n",
					       (unsigned long)((gba_core1_cyc - core1_0) / mhz / frames),
					       (unsigned long)((gba_bench_defer->waits - waits0) / frames),
					       (unsigned long)(gba_bench_defer->overflows - over0));
#endif
				}
#if GBA_PROFILE
				if (have_cyccnt) gba_bench_print_split(frames, avg);
				else printf("[GBA bench] no DWT cycle counter on this core: per-part split unavailable\n");
#endif
			}
#if !GBA_BENCH_DISPLAY
			// alternate the PPU's core every window (core0 first: the boot burst)
			if (g) {
				gba_bench_set_defer(g, (++window & 1) != 0 && window > 1);
#if GBA_PROFILE
				memset(gba_prof, 0, sizeof gba_prof);   // the switch's own work stays out of the next window
#endif
			}
#else
			(void)window;
			late = 0;
			scan_in0 = gba_scan_cyc_in;
			scan_out0 = gba_scan_cyc_out;
#endif
			frames = sum = max = ppu = 0;
			entries0 = gba_bench_rt.st.entries;
			slow0 = gba_bench_rt.st.slow;
			if (gba_bench_defer) {
				waits0 = gba_bench_defer->waits;
				over0 = gba_bench_defer->overflows;
			}
			core1_0 = gba_core1_cyc;
			window_start = time_us_32();
		}
		if (!g) {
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
#if GBA_BENCH_DISPLAY
		// 59.73 fps: the panel runs at exactly twice the GBA's rate, so a frame
		// is two refreshes. Late = more than two had already gone by; then
		// re-sync instead of rushing to catch up.
		if ((uint32_t)(gba_refreshes - refresh0) > 2) late++;
		while ((uint32_t)(gba_refreshes - refresh0) < 2) tight_loop_contents();
		refresh0 = gba_refreshes;
#endif
	}
}

#endif // GBA_BENCH

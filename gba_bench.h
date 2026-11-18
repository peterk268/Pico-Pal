// ================================================================
// Emerald device benchmark (docs/gba-emerald.md section 11, E3 step 2).
//
// GBA_BENCH (settings.h) = 1, then HOLD LEFT while powering on (RIGHT is the
// GG bench; never SELECT: that enters the bootloader). It needs on the SD card:
//   GBA/emerald.pp   the recompiled image, made on the PC from your own ROM:
//                    tools/gba_host/gba_host ROM tools/gba_host/boot.script \
//                        --rt tools/gba_recipe/out/emerald_usa.recipe --pp-out emerald.pp
//   GBA/<name>.gba   your Pokemon Emerald (US) ROM
//
// First run: writes the image into the flash slot at 4.75 MB (skipped when the
// slot already holds it), loads the ROM's 1 MB chunks into PSRAM until PSRAM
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
#define GBA_BLK       0x10000u                  // erase block (64 KB)

extern const uint32_t gba_rt_table[];           // cores/gba/gba_rt_m33.S
extern const uint8_t gba_rt_end[];
extern char __flash_binary_end;                 // pico SDK linker script: end of the firmware

static char gba_bench_msg[200] = "starting";
static uint32_t gba_bench_us(void) { return time_us_32(); }

static bool gba_in_sram(const void *p)
{
	return (uintptr_t)p >= SRAM_BASE && (uintptr_t)p < SRAM_END;
}

// Write one 64 KB block of flash at off from the SRAM staging buffer, unless
// it already holds exactly that. core1 is reset (shutdown_lcd(.., true)) for
// the whole SD phase, so nothing else runs from flash while it is written.
static bool gba_flash_block(uint32_t off, const uint8_t *stage, uint32_t len)
{
	if (memcmp((const void *)(XIP_BASE + off), stage, len) == 0) return false;
	uint32_t ints = save_and_disable_interrupts();
	flash_range_erase(off, GBA_BLK);
	flash_range_program(off, stage, (len + FLASH_PAGE_SIZE - 1) & ~(FLASH_PAGE_SIZE - 1));
	restore_interrupts(ints);
	return true;
}

// Copy len bytes of the open file at pos into flash at off (64 KB aligned).
// Returns blocks rewritten, or -1 on a read error.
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

static gba_rt_t gba_bench_rt;
static void (*gba_bench_enter)(gba_rec_ctx_t *, uint32_t);
static void gba_bench_exec(gba_rec_ctx_t *ctx, uint32_t host_pc) { gba_bench_enter(ctx, host_pc); }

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
	uint8_t *stage = malloc(GBA_BLK);   // flash is programmed from SRAM only (QMI busy)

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
	if (!stage || !gba_in_sram(stage)) {
		snprintf(gba_bench_msg, sizeof gba_bench_msg, "no 64 KB of SRAM for the flash staging buffer");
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
		printf("[GBA bench] image: %u KB, %d of %u blocks rewritten in %lu ms\n", (unsigned)(h.total_size / 1024),
		       img_blocks, (unsigned)((h.total_size + GBA_BLK - 1) / GBA_BLK), (unsigned long)((time_us_32() - t0) / 1000));
	}

	// 2. the machine: gba_t (IWRAM, VRAM...) in SRAM if it fits, EWRAM + save chip wherever
	gba_rec_ctx_t *ctx = malloc(sizeof(gba_rec_ctx_t));
	g = malloc(sizeof(gba_t));
	uint8_t *ewram = malloc(GBA_EWRAM_SIZE), *save = malloc(GBA_FLASH_SIZE);
	uint8_t *zero = pp->zero_len ? calloc(1, pp->zero_len) : NULL;
	if (!ctx || !g || !ewram || !save || (pp->zero_len && !zero)) {
		snprintf(gba_bench_msg, sizeof gba_bench_msg, "out of memory for the machine");
		g = NULL;
		goto out;
	}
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
		for (uint32_t c = 0; c < 16; c++) {
			uint32_t len = pp->rom_len[c];
			map.len[c] = len;
			map.fill[c] = pp->rom_fill[c];
			if (!len) continue;
			uint8_t *p = malloc(len);
			if (!p) p = psram_malloc(len);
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
					snprintf(gba_bench_msg, sizeof gba_bench_msg, "no room for ROM chunk %lu", (unsigned long)c);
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
		printf("[GBA bench] ROM %s: %d chunks (%lu KB) in PSRAM, %d (%lu KB) in flash (%d blocks rewritten), %lu ms\n",
		       rom_name, n_psram, (unsigned long)kb_psram, n_flash, (unsigned long)kb_flash, rom_blocks,
		       (unsigned long)((time_us_32() - t0) / 1000));
	}

	// 4. reset and hook up the runtime
	gba_set_memory(g, ewram, save);
	gba_set_rom_map(g, &map);
	gba_reset(g, NULL, 16u << 20);
	g->idle_pc = pp->idle_pc;
	{
		gba_rt_addrs_t a;
		memset(&a, 0, sizeof a);
		a.g = (uint32_t)g;
		a.ewram = (uint32_t)ewram;
		for (int c = 0; c < 16; c++) a.rom_chunk[c] = (uint32_t)map.ptr[c];
		a.zero = (uint32_t)zero;
		a.slow = (uint32_t)gba_rt_slow;
		gba_bench_enter = (void (*)(gba_rec_ctx_t *, uint32_t))(gba_rt_entry(pp, slot, GBA_RT_ENTER) | 1);
		gba_rt_init(&gba_bench_rt, g, slot, ctx, &a, gba_bench_exec);
	}
	snprintf(gba_bench_msg, sizeof gba_bench_msg,
	         "%s | gba_t %s, EWRAM %s | ROM %d chunks PSRAM (%lu KB) + %d flash (%lu KB)",
	         rom_name, gba_in_sram(g) ? "SRAM" : "PSRAM", gba_in_sram(ewram) ? "SRAM" : "PSRAM",
	         n_psram, (unsigned long)kb_psram, n_flash, (unsigned long)kb_flash);

out:
	f_unmount(pSD->pcName);
out_nomount:
	free(stage);
	start_lcd(false, true);
	return g;
}

static void gba_bench_run(void)
{
	gba_t *g = gba_bench_load();
	__atomic_store_n(&emu_active, false, __ATOMIC_RELEASE);
	gba_prof_now = gba_bench_us;

	uint32_t frames = 0, sum = 0, max = 0, ppu = 0, window_start = time_us_32();
	uint64_t entries0 = 0, slow0 = 0;
	uint16_t keys = 0;

	while (true) {
		if (!gpio_read(GPIO_SW_OUT)) {          // power switch off
			release_power();
			sleep_ms(100);
			watchdog_reboot(0, 0, 0);
		}
		const uint32_t now = time_us_32();
		if (now - window_start >= 5000000u) {
			if (!g || !frames) {
				printf("[GBA bench] %s\n", gba_bench_msg);
			} else {
				const uint32_t avg = sum / frames;
				printf("[GBA bench] frame avg %lu us max %lu us of 16735 (%lu%%) -> ~%lu fps uncapped | "
				       "PPU %lu us, game %lu us | per frame: %lu native entries, %lu slow calls | %s\n",
				       (unsigned long)avg, (unsigned long)max, (unsigned long)(avg * 100u / 16735u),
				       (unsigned long)(avg ? 1000000u / avg : 0), (unsigned long)(ppu / frames),
				       (unsigned long)((sum - ppu) / frames),
				       (unsigned long)((gba_bench_rt.st.entries - entries0) / frames),
				       (unsigned long)((gba_bench_rt.st.slow - slow0) / frames), gba_bench_msg);
			}
			frames = sum = max = ppu = 0;
			entries0 = gba_bench_rt.st.entries;
			slow0 = gba_bench_rt.st.slow;
			window_start = now;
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
		const uint32_t t0 = time_us_32();
		gba_run_frame(g);
		const uint32_t dt = time_us_32() - t0;
		sum += dt;
		ppu += gba_prof_ppu;
		if (dt > max) max = dt;
		frames++;
	}
}

#endif // GBA_BENCH

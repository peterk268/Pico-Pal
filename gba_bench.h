// ================================================================
// Emerald device benchmark (docs/gba-emerald.md section 11, E3 step 2).
//
// GBA_BENCH (settings.h) = 1, then HOLD LEFT while powering on (RIGHT is the
// GG bench; never SELECT: that enters the bootloader). It needs on the SD card:
//   GBA/emerald.pp   the recompiled image, made on the PC from your own ROM:
//                    tools/gba_host/gba_host ROM tools/gba_host/boot.script \
//                        --rt tools/gba_recipe/out/emerald_usa.recipe --pp-out emerald.pp
//   GBA/<name>.gba   your Pokemon Emerald (US) ROM
// Memory (docs/gba-emerald.md §17): the core's hot code and gba_t + the
// recompiler context are its slices of the game-only RAM region, copied in
// here; VRAM, the frames and the deferred PPU's buffers come from the SRAM
// heap the display buffers left; the hottest EWRAM pages go into the region's
// unused parts, then SRAM; the rest of EWRAM, the save chip, the BIOS stub
// and the ROM chunks to PSRAM (and flash).
//
// First run: writes the image into the flash slot at 4.75 MB, 4 KB sector by
// sector (about a minute; sectors that already match are skipped), loads the ROM's 1 MB chunks into PSRAM until PSRAM
// is full and the rest into flash after the image (only sectors that differ
// are rewritten), and last a cache tag in flash's last sector. Later runs check
// the image and the tagged chunks in place (CRC, under a second) and read only
// the PSRAM chunks off the card (gba_cache_tag_t). Then it runs the game with no picture and no sound (the PPU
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
#include "cores/gba/gba_scale.h"
#include "hardware/flash.h"
#if LIB_PICO_STDIO_UART
#include "pico/stdio_uart.h"   // stdio_uart: switched off in gba_bench_run
#endif

#define GBA_SLOT_OFF  0x4C0000u                 // = the image's base - XIP_BASE (gba_rec_uc.c GBA_PP_BASE)
#define GBA_FLASH_END (16u << 20)
#define GBA_BLK       0x1000u                   // flash sector (4 KB): erased + programmed at once
#define GBA_TAG_OFF   (GBA_FLASH_END - GBA_BLK) // the flash cache tag: the last sector; ROM chunks stop before it

// Flash cache tag. The image and the ROM chunks that didn't fit in PSRAM stay
// in flash between boots; without this, every boot re-read all of them from
// the SD card (~11 MB) only to find each sector already matched. Written LAST,
// after every chunk it names is in flash, and erased before the full path
// rewrites anything, so a load cut short never leaves a tag that lies. Even
// so each chunk it names is CRC-checked in place before use (fast, from flash).
// Valid only for the exact image (its CRC + size) and the exact ROM file
// (name, size, FAT date + time) it was made with.
#define GBA_TAG_MAGIC   0x47415443u   // "CTAG"
#define GBA_TAG_VERSION 1u
typedef struct {
	uint32_t magic, version;
	uint32_t pp_crc, pp_size;     // the image in the slot the chunks sit behind
	uint32_t rom_size;
	uint16_t rom_date, rom_time;  // FILINFO fdate / ftime
	char rom_name[64];
	uint32_t off[16];             // flash offset of ROM chunk c; 0 = not in flash
	uint32_t len[16];
	uint32_t crc[16];             // CRC-32 of the len bytes at off
	uint32_t flash_end;           // first free offset after the chunks
	uint32_t self_crc;            // CRC-32 of everything above
} gba_cache_tag_t;
_Static_assert(sizeof(gba_cache_tag_t) <= GBA_BLK, "tag must fit a sector");

// CRC-32 (same as gba_pp_crc32, so it can check the image's crc), a table
// per byte instead of bit by bit: the bitwise one takes ~0.6 s for the image.
static uint32_t gba_crc_tab[256];
static uint32_t gba_bench_crc32(uint32_t crc, const void *p, uint32_t len)
{
	if (!gba_crc_tab[1]) {
		for (uint32_t i = 0; i < 256; i++) {
			uint32_t c = i;
			for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1)));
			gba_crc_tab[i] = c;
		}
	}
	const uint8_t *b = p;
	crc = ~crc;
	while (len--) crc = (crc >> 8) ^ gba_crc_tab[(crc ^ *b++) & 0xFF];
	return ~crc;
}

// The flash staging buffer must be SRAM (flash is programmed while the QMI,
// which PSRAM also sits behind, is busy) and the boot heap can't be trusted
// to have it: a static, only in bench builds.
static uint8_t gba_stage[GBA_BLK] __attribute__((aligned(4)));
// The game-only RAM region (linker_custom.ld). The bench runs before
// load_game_ram(), so it copies the GBA core's slices in itself (as
// gg_bench.h does) and gives the parts no GBA slice uses to EWRAM pages.
extern char __game_ram_start__[], __game_ram_end__[];
extern char __game_core_start__[], __game_core_end__[], __game_bss_end__[];
extern char __game_core_gba_start__[], __game_core_gba_end__[], __game_core_gba_source__[];
extern char __game_bss_gba_start__[], __game_bss_gba_end__[];
// The machine's two biggest hot structs, in the core's state slice (GBA_BSS)
static gba_t gba_bench_gs GBA_BSS(gba_bench_gs);
static gba_rec_ctx_t gba_bench_ctx_s GBA_BSS(gba_bench_ctx_s);
// The frames (RGB565 once drawn), as row tables (gba_t.frame_rows): each frame
// is GBA_FB_BANDS bands of GBA_FB_BAND rows, ~13 KB each, so they pack into
// whatever SRAM holes the boot heap leaves -- after freeing the display
// buffers it is ~225 + ~54 + ~16 KB, and neither whole frames (run 17) nor
// halves (run 17b) fitted next to VRAM. A band is a multiple of 3 rows: the
// area scale reads rows in threes (gba_scale_area_line).
#define GBA_FB_BAND  27u
#define GBA_FB_BANDS ((GBA_H + GBA_FB_BAND - 1) / GBA_FB_BAND)
static uint16_t *gba_fb_rows[2][GBA_H];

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
// stays on core1), and the buttons play the game. 240x160 scaled 4:3 to
// 320x213, centred in the 288-line game window the other systems use.
//
// The scale (cores/gba/gba_scale.h): AREA both ways -- each output pixel the
// source pixels it covers, by area, across and down -- which doesn't shimmer
// when the picture scrolls, unlike nearest neighbour's doubled columns. The
// user's pick after run 14 compared all three; the SELECT + UP switch that did
// it is gone (its SRAM code went to EWRAM's fourth page; tools/gba_host/scale
// still checks every mode). core1 turns each row the PPU draws into RGB565 in
// place right away, so the scanout, which reads every row ~2.7 times a frame,
// doesn't convert it each time.
//
// Tear-free: two frame buffers. The scanout reads the front one; the PPU draws
// the next frame into the other, and starts a frame only once that one is
// free. A finished frame becomes the front when the current one has been shown
// twice (the panel's 119.46 Hz is exactly 2x the GBA's 59.73) AND the scanout
// is between pictures -- above or below the picture: 138 of the 351 panel
// lines, ~3.3 ms of every 8.37 ms refresh -- so no picture is ever part old,
// part new. A frame that isn't ready in time is shown a third time (a repeat)
// instead of tearing. core0 runs on the audio clock ("the sound", below); a
// finished frame waits for its turn on screen, and a frame core1 is too far
// behind to start in time isn't drawn (frame skip).
//
// Both cores fill scanlines, never from an IRQ: core1 from its loop and the
// PPU's yields, core0 whenever it would otherwise spin -- waiting for room in
// the audio queue, or for core1's lines (gba_ppu_wait) -- which takes part of
// the scanout off core1 at no cost to the game. A line is taken from scanvideo
// and the picture state moved on to it under one lock (gba_scan_lock), so the
// state sees the lines in order and a flip can't race; the pixels are filled
// outside it, both cores at once.
#ifndef GBA_BENCH_DISPLAY
#define GBA_BENCH_DISPLAY 1
#endif
#if GBA_BENCH_DISPLAY
static volatile uint32_t gba_conv_cyc;                // core1 cycles turning drawn rows into RGB565
// (the frames: gba_fb_rows, above; [0] == [1] when SRAM had room for one:
// it tears, and a row the scanout reads while the PPU composes it shows in
// odd colours)
// The picture state, under gba_scan_lock (both cores fill lines)
static spin_lock_t *gba_scan_lock;
static volatile bool gba_scanout_live;                // core1 has the panel's timing running
static volatile uint8_t gba_front;                    // the one the scanout reads
static volatile bool gba_back_ready;                  // the other holds a finished frame, not yet shown
static uint8_t gba_passes = 2;                        // pictures the front has been in (2: the first frame shows at once)
static bool gba_in_pic;                               // the scanout is inside the picture: no flip now
static uint16_t gba_prev_line;
static volatile uint32_t gba_flips;                   // frames put on screen (core0 paces on this)
static volatile uint32_t gba_repeats;                 // pictures that showed a frame a 3rd+ time (it was late)
// Scanout cycles: core1's inside / outside drawing a line, and core0's
static volatile uint32_t gba_scan_cyc_in, gba_scan_cyc_out, gba_scan_cyc_c0;
static bool gba_in_draw;                              // core1 is inside a PPU step

// The flip and the picture's edges: always under gba_scan_lock
static void __no_inline_not_in_flash_func(gba_flip)(void)
{
	gba_front ^= 1;
	gba_back_ready = false;
	gba_passes = 0;
	__atomic_store_n(&gba_flips, gba_flips + 1, __ATOMIC_RELEASE);
}

// The scanout is about to draw the picture's first line...
static void __no_inline_not_in_flash_func(gba_pic_begin)(void)
{
	gba_in_pic = true;
	if (gba_passes < 2) return;
	if (gba_back_ready) gba_flip();
	else gba_repeats++;
}

// ...and is past its last one.
static void __no_inline_not_in_flash_func(gba_pic_end)(void)
{
	gba_in_pic = false;
	if (gba_passes < 255) gba_passes++;
	if (gba_back_ready && gba_passes >= 2) gba_flip();
}

// One scanline, from either core. The next free buffer is taken and the
// picture state moved on to it under gba_scan_lock: scanvideo hands lines out
// in order, and taking and updating under one lock keeps the state in that
// order with two cores filling. The pixels go in outside the lock. false: no
// buffer free.
static bool __no_inline_not_in_flash_func(gba_scanout_line)(void)
{
	const uint32_t save = spin_lock_blocking(gba_scan_lock);
	struct scanvideo_scanline_buffer *const b = scanvideo_begin_scanline_generation(false);
	if (!b) {
		spin_unlock(gba_scan_lock, save);
		return false;
	}
	const uint32_t line = scanvideo_scanline_number(b->scanline_id);
	if (line < gba_prev_line && gba_in_pic) gba_pic_end();   // a new refresh, the picture's end skipped (late lines)
	gba_prev_line = (uint16_t)line;
	const int32_t oy = (int32_t)line - (int32_t)(g_top_padding + 1) - (FB_WIN_H - GBA_SCALE_OUT_H) / 2;
	const bool pic = oy >= 0 && oy < GBA_SCALE_OUT_H;
	if (pic) {
		if (!gba_in_pic) gba_pic_begin();
	} else if (oy >= GBA_SCALE_OUT_H && gba_in_pic) {
		gba_pic_end();
	}
	// what this line shows, fixed before the lock goes: a flip after it
	// hands the old front to the PPU, which starts at row 0 while this line
	// reads its own row (~10 us; the PPU reaches row 159 ~9 ms later)
	const int front = gba_front;
	spin_unlock(gba_scan_lock, save);

	uint32_t *d = (uint32_t *)raw_scanline_prepare(b, VGA_MODE.width);   // 320 pixels
	if (pic) {
		gba_scale_area_line(d, gba_fb_rows[front][((uint32_t)oy >> 2) * 3u], (uint32_t)oy);
	} else {
		// black, with a zero GCC can't see: a plain zero loop became a call
		// to memset, which is in flash -- and this runs on core1 mid-scanout
		uint32_t z = 0;
		GBA_SCALE_REG(z);
		for (int i = 0; i < 160; i++) d[i] = z;
	}
	raw_scanline_finish(b);
	scanvideo_end_scanline_generation(b);   // (scanvideo queues lines in order, whoever finishes first)
	return true;
}

// Fill every scanline buffer that is free. core1: before each GBA line and
// between its parts (gba_ppu_yield), so the panel never waits on the PPU.
// core0: while it waits (gba_audio_out, gba_ppu_wait). Only calls that filled
// a line count as scanout time (idle polling doesn't).
static void __no_inline_not_in_flash_func(gba_scanout_service)(void)
{
	if (!__atomic_load_n(&gba_scanout_live, __ATOMIC_ACQUIRE)) return;   // core1 hasn't started the panel yet
#if GBA_PROFILE
	const uint32_t t0 = GBA_PROF_REG(PPB_BASE + M33_DWT_CYCCNT_OFFSET);   // this core's own counter
#endif
	if (!gba_scanout_line()) return;
	while (gba_scanout_line()) {
	}
#if GBA_PROFILE
	const uint32_t dt = GBA_PROF_REG(PPB_BASE + M33_DWT_CYCCNT_OFFSET) - t0;
	if (get_core_num() == 0) gba_scan_cyc_c0 += dt;
	else if (gba_in_draw) gba_scan_cyc_in += dt;
	else gba_scan_cyc_out += dt;
#endif
}

static void __no_inline_not_in_flash_func(gba_core1_display)(void)
{
	gba_t *g = gba_core1_g;
	gba_ppu_defer_t *d = gba_bench_defer;
	// the scanvideo feed IRQ on this core, as main_core1 does
	scanvideo_feed_irq_enable(true);
	scanvideo_timing_enable(true);
#if GBA_PROFILE
	GBA_PROF_REG(PPB_BASE + M33_DEMCR_OFFSET) |= M33_DEMCR_TRCENA_BITS;
	GBA_PROF_REG(PPB_BASE + M33_DWT_CTRL_OFFSET) |= M33_DWT_CTRL_CYCCNTENA_BITS;
#endif
	__atomic_store_n(&gba_scanout_live, true, __ATOMIC_RELEASE);   // core0 may fill lines from now on
	for (;;) {
		gba_scanout_service();
		// the next captured line (only this core advances done_seq); a new
		// frame only into a free buffer
		const uint32_t done = d->done_seq;
		if (done == __atomic_load_n(&d->cap_seq, __ATOMIC_ACQUIRE)) continue;
		const uint32_t y = d->line[done % GBA_H].y;
		if (y == 0) {
			if (gba_back_ready) continue;   // the last frame is still waiting for its turn on screen
			// (no flip can happen now: one needs a ready frame, and only this
			// core marks one ready)
			g->frame_rows = gba_fb_rows[gba_front ^ 1];
		}
		// the row the step draws, RGB565 in place once drawn (gba_scale.h)
		uint32_t *const row = (uint32_t *)gba_frame_row(g, y);
#if GBA_PROFILE
		const uint32_t t0 = GBA_PROF_REG(PPB_BASE + M33_DWT_CYCCNT_OFFSET);
		gba_in_draw = true;
		gba_ppu_defer_step(g);
		gba_in_draw = false;
		const uint32_t t1 = GBA_PROF_REG(PPB_BASE + M33_DWT_CYCCNT_OFFSET);
		gba_core1_cyc += t1 - t0;
		gba_scale_row_to565(row);
		gba_conv_cyc += GBA_PROF_REG(PPB_BASE + M33_DWT_CYCCNT_OFFSET) - t1;
#else
		gba_ppu_defer_step(g);
		gba_scale_row_to565(row);
#endif
		if (y == GBA_H - 1) {   // the frame is done: on screen now if the scanout is between pictures
			const uint32_t save = spin_lock_blocking(gba_scan_lock);
			gba_back_ready = true;
			if (!gba_in_pic && gba_passes >= 2) gba_flip();
			spin_unlock(gba_scan_lock, save);
		}
	}
}

// ---------------------------------------------------------------- the sound
// As in the games loop (main.c: render a frame, i2s_dma_write), the emulation
// runs on the audio clock: each frame's 738 stereo samples go to the DAC, and
// core0 waits for room for them. They are widened straight into the queue's
// chunks (below) -- i2s_dma_write's copy without its staging buffer.
//
// The rate: 738 samples a frame at 44.1 kHz is 59.754 fps, 0.043% faster than
// the panel's 59.728 (one frame every ~39 s to drop). 44,080 Hz is the closest
// the PIO dividers get to 738 x the panel rate (44,081 Hz, 0.004% off; the
// pitch change is inaudible). What drift is left, and any scene core1 can't
// draw in time, is taken up by frame skip (GBA_SKIP_BACKLOG).
#define GBA_AUDIO_HZ     44080u
#define GBA_SKIP_BACKLOG 40u      // lines core1 may still owe when a frame starts, else that frame isn't drawn

// The queue: 4 half-frame chunks (2 frames, 33 ms) the DMA plays one after
// another, restarted from its completion IRQ, so a single slow frame (a map
// load, a wait for core1: 18-30 ms seen) no longer runs the DAC dry -- with
// one buffer, anything over 16.7 ms was a gap (a pop). No new memory, all
// SRAM: the driver's dma_buf (two chunks), the games loop's `stream` (one
// chunk exactly; idle here) and gba_stage (idle once the card is read).
#define GBA_AQ_N     4u
#define GBA_AQ_WORDS (AUDIO_SAMPLES * I2S_DMA_WORDS_PER_FRAME / 2u)   // one chunk: half a frame
#define GBA_AQ_IRQ   3u                                                 // DMA_IRQ_3 (0: scanvideo, 1: SD)

static bool gba_audio_ok;
static uint32_t *gba_aq[GBA_AQ_N];
static volatile uint32_t gba_aq_head;     // the chunk the DMA plays (or plays next)
static volatile uint32_t gba_aq_count;    // chunks queued, the playing one included
static volatile bool gba_aq_running;      // the DMA is on a chunk
static volatile uint32_t gba_audio_late;  // the queue ran dry (a gap: underrun)
static uint32_t gba_audio_slack_min = UINT32_MAX;   // shortest wait for room this window (us)

static void __isr __not_in_flash_func(gba_aq_isr)(void)
{
	const uint ch = i2s_config.dma_channel;
	if (!dma_irqn_get_channel_status(GBA_AQ_IRQ, ch)) return;   // a shared line: not ours
	dma_irqn_acknowledge_channel(GBA_AQ_IRQ, ch);
	gba_aq_head = (gba_aq_head + 1u) % GBA_AQ_N;
	if (--gba_aq_count) {
		dma_channel_transfer_from_buffer_now(ch, gba_aq[gba_aq_head], GBA_AQ_WORDS);
	} else {
		gba_aq_running = false;
		gba_audio_late++;
	}
}

static void gba_audio_start(const gba_t *g)
{
	gba_audio_ok = i2s_config.dma_buf != NULL && stream != NULL && (AUDIO_SAMPLES % 2u) == 0 &&
	               i2s_config.dma_trans_count == g->apu.spf * I2S_DMA_WORDS_PER_FRAME &&
	               AUDIO_BUFFER_SIZE_BYTES >= GBA_AQ_WORDS * 4u && sizeof gba_stage >= GBA_AQ_WORDS * 4u;
	if (!gba_audio_ok) return;
	const uint ch = i2s_config.dma_channel;
	dma_channel_wait_for_finish_blocking(ch);   // nothing of the boot's left in flight
	gba_aq[0] = (uint32_t *)i2s_config.dma_buf;
	gba_aq[1] = (uint32_t *)i2s_config.dma_buf + GBA_AQ_WORDS;
	gba_aq[2] = (uint32_t *)(void *)stream;
	gba_aq[3] = (uint32_t *)(void *)gba_stage;
	i2s_set_sample_freq(&i2s_config, GBA_AUDIO_HZ, false);
	dma_irqn_acknowledge_channel(GBA_AQ_IRQ, ch);
	irq_add_shared_handler(DMA_IRQ_0 + GBA_AQ_IRQ, gba_aq_isr, PICO_SHARED_IRQ_HANDLER_DEFAULT_ORDER_PRIORITY);
	dma_irqn_set_channel_enabled(GBA_AQ_IRQ, ch, true);
	irq_set_enabled(DMA_IRQ_0 + GBA_AQ_IRQ, true);   // on core0, which runs this
}

// n stereo samples into a chunk: the APU's pairs are (right, left) (SOUNDCNT
// bit order), the DAC takes (left, right).
static void gba_audio_fill(uint32_t *d, const int16_t *s, uint32_t n)
{
#if I2S_DMA_WORDS_PER_FRAME == 2
	for (uint32_t i = 0; i < n; i++) {   // 32-bit I2S: one word per channel
		d[2 * i] = (uint32_t)((int32_t)s[2 * i + 1] << 16);
		d[2 * i + 1] = (uint32_t)((int32_t)s[2 * i] << 16);
	}
#else
	for (uint32_t i = 0; i < n; i++)     // 16-bit I2S: left in the low half
		d[i] = (uint16_t)s[2 * i + 1] | ((uint32_t)(uint16_t)s[2 * i] << 16);
#endif
}

// One frame of sound into the queue: waits for room for its two chunks (this
// paces the emulation to the audio clock), starts the DMA if it had run dry.
static void gba_audio_out(const gba_t *g)
{
	if (!gba_audio_ok) return;
	const uint32_t t0 = time_us_32();
	while (gba_aq_count > GBA_AQ_N - 2u) gba_scanout_service();   // the wait fills scanlines (core1 gets the time)
	const uint32_t slack = time_us_32() - t0;
	if (slack < gba_audio_slack_min) gba_audio_slack_min = slack;
	uint32_t ints = save_and_disable_interrupts();
	const uint32_t tail = (gba_aq_head + gba_aq_count) % GBA_AQ_N;   // head + count: the ISR keeps it
	restore_interrupts(ints);
	const uint32_t half = AUDIO_SAMPLES / 2u;
	gba_audio_fill(gba_aq[tail], g->apu.buf, half);
	gba_audio_fill(gba_aq[(tail + 1u) % GBA_AQ_N], g->apu.buf + 2u * half, half);
	ints = save_and_disable_interrupts();
	gba_aq_count += 2u;
	if (!gba_aq_running) {
		gba_aq_running = true;
		dma_channel_transfer_from_buffer_now(i2s_config.dma_channel, gba_aq[gba_aq_head], GBA_AQ_WORDS);
	}
	restore_interrupts(ints);
}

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

// Frame f (gba_fb_rows[f]) as GBA_FB_BANDS bands from the heap, black.
// need_sram: a band outside SRAM fails it, and its bands go back. false:
// out of memory (or not SRAM).
static bool gba_frame_alloc(int f, bool need_sram)
{
	for (uint32_t b = 0; b < GBA_FB_BANDS; b++) {
		const uint32_t y0 = b * GBA_FB_BAND, n = GBA_H - y0 < GBA_FB_BAND ? GBA_H - y0 : GBA_FB_BAND;
		uint16_t *band = malloc(n * GBA_W * sizeof(uint16_t));
		if (!band || (need_sram && !gba_in_sram(band))) {
			if (band) free(band);
			while (b > 0) free(gba_fb_rows[f][--b * GBA_FB_BAND]);
			return false;
		}
		memset(band, 0, n * GBA_W * sizeof(uint16_t));
		for (uint32_t r = 0; r < n; r++) gba_fb_rows[f][y0 + r] = band + r * GBA_W;
	}
	return true;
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
	// The core's code and state slices, before any GBA_HOT code runs
	memcpy(__game_core_gba_start__, __game_core_gba_source__,
	       (size_t)(__game_core_gba_end__ - __game_core_gba_start__));
	memset(__game_bss_gba_start__, 0, (size_t)(__game_bss_gba_end__ - __game_bss_gba_start__));
	__dsb();
	__isb();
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
		    GBA_SLOT_OFF + h.total_size > GBA_TAG_OFF) {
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
		// Already in the slot? The same header (it carries the CRC of the
		// rest) and the slot's bytes match that CRC: then nothing is read off
		// the card. Else the old path: read it all, rewrite what differs.
		const bool cached = memcmp(slot, &h, sizeof h) == 0 && gba_pp_check(slot, h.total_size, 0) &&
		                    gba_bench_crc32(0, slot + GBA_PP_HDR, h.total_size - GBA_PP_HDR) == h.crc;
		if (!cached) img_blocks = gba_flash_from_file(&fil, 0, GBA_SLOT_OFF, h.total_size, stage);
		f_close(&fil);
		pp = img_blocks < 0 ? NULL : gba_pp_check(slot, h.total_size, 0);
		if (pp && !cached && gba_bench_crc32(0, slot + GBA_PP_HDR, h.total_size - GBA_PP_HDR) != pp->crc) pp = NULL;
		if (!pp) {
			snprintf(gba_bench_msg, sizeof gba_bench_msg, "writing the image failed (%s)", img_blocks < 0 ? "SD read" : "CRC");
			goto out;
		}
		if (cached)
			GBA_INFO("image: %u KB, cached in flash (CRC checked, no SD read) in %lu ms\n", (unsigned)(h.total_size / 1024),
			         (unsigned long)((time_us_32() - t0) / 1000));
		else
			GBA_INFO("image: %u KB, %d of %u sectors rewritten in %lu ms\n", (unsigned)(h.total_size / 1024),
			         img_blocks, (unsigned)((h.total_size + GBA_BLK - 1) / GBA_BLK), (unsigned long)((time_us_32() - t0) / 1000));
	}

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
	g = &gba_bench_gs;
	gba_rec_ctx_t *ctx = &gba_bench_ctx_s;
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
	uint8_t *vram = malloc(GBA_VRAM_SIZE);
	if (vram && !gba_in_sram(vram)) {   // the PPU reads it per pixel: never PSRAM
		free(vram);
		vram = NULL;
	}
	gba_bench_defer = calloc(1, sizeof(gba_ppu_defer_t));   // core1's line captures + core0's back copies / log
	if (gba_bench_defer) gba_bench_defer->external = 1;
	const bool frame_ok = gba_frame_alloc(0, false);
#if GBA_BENCH_DISPLAY
	// The second frame (tear-free picture) before EWRAM: it must be SRAM (the
	// scanout reads a frame ~2.7 times over), and EWRAM barely notices the
	// pages it costs (90% of EWRAM accesses are in its 4 hottest pages). No
	// room in SRAM: one frame, and the picture tears.
	if (!gba_frame_alloc(1, true)) memcpy(gba_fb_rows[1], gba_fb_rows[0], sizeof gba_fb_rows[0]);
#endif
	gba_memory_t mem;
	memset(&mem, 0, sizeof mem);
	uint64_t seen = 0;
	bool ew_ok = true;
	// The game region's parts no GBA slice uses (SRAM nothing else touches in
	// the bench): the shared games-path code (the ROM loader: never copied in,
	// the bench runs before load_game_ram) and what the other cores' bigger
	// slices leave after GBA's code and state. Whole pages from each take the
	// hottest pages first; each remainder (>= 256 B) goes to the SRAM heap,
	// where it counts toward GBA_SRAM_RESERVE.
	struct { uint8_t *lo, *hi; } span[3] = {
		{ (uint8_t *)__game_ram_start__, (uint8_t *)__game_core_start__ },
		{ (uint8_t *)__game_core_gba_end__, (uint8_t *)__game_core_end__ },
		{ (uint8_t *)__game_bss_gba_end__, (uint8_t *)__game_bss_end__ },
	};
	uint32_t scrap_len = 0, ew_short = 0;   // ew_short: bytes the first page that missed SRAM was short of
	int region_pages = 0;
	for (int s = 0; s < 3; s++) {
		span[s].lo = (uint8_t *)(((uintptr_t)span[s].lo + 31u) & ~(uintptr_t)31u);
		if (span[s].lo >= span[s].hi) {
			span[s].hi = span[s].lo;
			continue;
		}
		const uint32_t len = (uint32_t)(span[s].hi - span[s].lo), rest = len % GBA_EWRAM_PAGE;
		span[s].hi -= rest;   // whole pages only
		if (rest >= 256u && sfe_mem_sram_add_region(span[s].hi, rest)) scrap_len += rest;
	}
	for (int k = 0; k < GBA_EWRAM_PAGES; k++) {
		const int i = gba_ewram_hot[k];
		seen |= 1ull << i;
		uint8_t *p = NULL;
		const uint32_t sram_free = (uint32_t)(sfe_mem_sram_size() - sfe_mem_sram_used());
		int s = 0;
		while (s < 3 && span[s].lo == span[s].hi) s++;
		if (s < 3) {
			p = span[s].lo;
			span[s].lo += GBA_EWRAM_PAGE;
			region_pages++;
		} else if (sram_free >= GBA_EWRAM_PAGE + GBA_SRAM_RESERVE) {
			p = malloc(GBA_EWRAM_PAGE);
		} else if (!ew_short) {
			ew_short = GBA_EWRAM_PAGE + GBA_SRAM_RESERVE - sram_free;
		}
		if (p && gba_in_sram(p)) gba_ew_sram++;
		if (!p) p = gba_psram_alloc(GBA_EWRAM_PAGE);
		if (!p) ew_ok = false;
		mem.ewram[i] = p;
	}
	uint8_t *save = gba_psram_alloc(GBA_FLASH_SIZE), *bios = gba_psram_alloc(GBA_BIOS_SIZE);
	uint8_t *zero = pp->zero_len ? gba_psram_alloc(pp->zero_len) : NULL;
	const bool need_ff = gba_rt_rom_needs_fill(pp->rom_len, pp->rom_fill, 0xFF);
	uint8_t *ff = need_ff ? gba_psram_alloc(GBA_RT_ROM_PAGE) : NULL;
	if (!vram || !gba_bench_defer || !ew_ok || seen != ~0ull || !save || !bios || !frame_ok || (pp->zero_len && !zero) ||
	    (need_ff && !ff)) {
		snprintf(gba_bench_msg, sizeof gba_bench_msg, "out of memory for the machine%s",
		         vram ? "" : " (no 96 KB SRAM block for VRAM)");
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
		// The flash cache tag (gba_cache_tag_t): if it was made for this image
		// and this ROM file and every chunk it names still checks out in
		// flash, those chunks are used where they are, unread. Else it is
		// erased before anything is written, and the full path runs.
		const gba_cache_tag_t *old = (const gba_cache_tag_t *)(XIP_BASE + GBA_TAG_OFF);
		bool cached = old->magic == GBA_TAG_MAGIC && old->version == GBA_TAG_VERSION &&
		              old->self_crc == gba_bench_crc32(0, old, offsetof(gba_cache_tag_t, self_crc)) &&
		              old->pp_crc == pp->crc && old->pp_size == pp->total_size && old->rom_size == fno.fsize &&
		              old->rom_date == fno.fdate && old->rom_time == fno.ftime &&
		              strncmp(old->rom_name, rom_name, sizeof old->rom_name) == 0 && old->flash_end >= flash_at &&
		              old->flash_end <= GBA_TAG_OFF;
		int n_cached = 0;
		for (uint32_t c = 0; cached && c < 16; c++) {
			if (!old->off[c]) continue;
			if (c == 0 || old->len[c] != pp->rom_len[c] || old->off[c] < flash_at ||
			    old->off[c] + old->len[c] > old->flash_end ||
			    gba_bench_crc32(0, (const void *)(XIP_BASE + old->off[c]), old->len[c]) != old->crc[c])
				cached = false;
			n_cached++;
		}
		gba_cache_tag_t tag;
		memset(&tag, 0, sizeof tag);
		if (cached) {
			memcpy(tag.off, old->off, sizeof tag.off);
			memcpy(tag.len, old->len, sizeof tag.len);
			memcpy(tag.crc, old->crc, sizeof tag.crc);
			flash_at = old->flash_end;
		} else {
			n_cached = 0;
			if (old->magic != 0xFFFFFFFFu) {   // not already erased
				uint32_t ints = save_and_disable_interrupts();
				flash_range_erase(GBA_TAG_OFF, GBA_BLK);
				restore_interrupts(ints);
			}
		}
		const uint32_t t_check = time_us_32() - t0;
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
			if (tag.off[c]) {   // in the flash cache, checked above
				map.ptr[c] = (const uint8_t *)(XIP_BASE + tag.off[c]);
				where[c] = 'C';
				n_flash++;
				kb_flash += len / 1024;
				continue;
			}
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
				int w = c == 0 || flash_at + span > GBA_TAG_OFF ? -1
				      : gba_flash_from_file(&fil, c * GBA_ROM_CHUNK, flash_at, len, stage);
				if (w < 0) {   // chunk 0 must be writable (the cart GPIO bytes live in it)
					snprintf(gba_bench_msg, sizeof gba_bench_msg, "no room for ROM chunk %lu (%lu KB; flash free %lu KB; chunks 0-F: %s)",
					         (unsigned long)c, (unsigned long)(len / 1024), (unsigned long)((GBA_TAG_OFF - flash_at) / 1024), where);
					f_close(&fil);
					g = NULL;
					goto out;
				}
				rom_blocks += w;
				map.ptr[c] = (const uint8_t *)(XIP_BASE + flash_at);
				tag.off[c] = flash_at;
				tag.len[c] = len;
				tag.crc[c] = gba_bench_crc32(0, map.ptr[c], len);   // from flash: also checks the write
				flash_at += span;
				n_flash++;
				kb_flash += len / 1024;
			}
		}
		f_close(&fil);
		// every chunk is in place: now the tag (skipped if it already says this)
		tag.magic = GBA_TAG_MAGIC;
		tag.version = GBA_TAG_VERSION;
		tag.pp_crc = pp->crc;
		tag.pp_size = pp->total_size;
		tag.rom_size = fno.fsize;
		tag.rom_date = fno.fdate;
		tag.rom_time = fno.ftime;
		snprintf(tag.rom_name, sizeof tag.rom_name, "%s", rom_name);
		tag.flash_end = flash_at;
		tag.self_crc = gba_bench_crc32(0, &tag, offsetof(gba_cache_tag_t, self_crc));
		memset(stage, 0xFF, GBA_BLK);
		memcpy(stage, &tag, sizeof tag);
		const bool tag_written = gba_flash_block(GBA_TAG_OFF, stage, GBA_BLK);
		GBA_INFO("ROM %s: %d chunks (%lu KB) in PSRAM, %d (%lu KB) in flash (%d from the flash cache, checked in %lu ms; "
		         "%d sectors rewritten; tag %s), %lu ms\n"
		         "chunks 0-F: %s (P PSRAM, X explicit heap, F flash written, C flash cache) | PSRAM after: %lu of %lu KB, "
		         "explicit %lu of %lu KB, flash free %lu KB\n",
		         rom_name, n_psram, (unsigned long)kb_psram, n_flash, (unsigned long)kb_flash, n_cached,
		         (unsigned long)(t_check / 1000), rom_blocks, tag_written ? "written" : "unchanged",
		         (unsigned long)((time_us_32() - t0) / 1000), where,
		         (unsigned long)(sfe_mem_psram_used() / 1024), (unsigned long)(sfe_mem_psram_size() / 1024),
		         (unsigned long)(psram_explicit_used() / 1024), (unsigned long)(psram_explicit_size() / 1024),
		         (unsigned long)((GBA_TAG_OFF - flash_at) / 1024));
	}

	// 4. reset and hook up the runtime
	mem.flash = save;
	mem.vram = vram;
	mem.bios = bios;
	mem.frame_rows = gba_fb_rows[0];
	gba_set_memory(g, &mem);
	gba_set_rom_map(g, &map);
	gba_reset(g, NULL, 16u << 20);
	g->idle_pc = pp->idle_pc;
	g->twait_pc = pp->twait_pc;   // the RFU timer wait, charged lap-free (gba.h)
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
		a->vram = (uint32_t)vram;
		for (int c = 0; c < 16; c++) a->rom_chunk[c] = (uint32_t)map.ptr[c];
		a->zero = (uint32_t)zero;
		a->ff = (uint32_t)ff;
		a->slow = (uint32_t)gba_rt_slow;
		gba_bench_ctx = ctx;
		gba_bench_enter = (void (*)(gba_rec_ctx_t *, uint32_t))(gba_rt_entry(pp, slot, GBA_RT_ENTER) | 1);
		gba_rt_init(&gba_bench_rt, g, slot, ctx, a, gba_bench_exec);
	}
	gba_core1_g = g;   // core1 starts in gba_bench_run, once the card is unmounted
	int bands_sram = 0;   // of both frames' 2 x GBA_FB_BANDS
	for (int f = 0; f < 2; f++)
		for (uint32_t b = 0; b < GBA_FB_BANDS; b++) bands_sram += gba_in_sram(gba_fb_rows[f][b * GBA_FB_BAND]);
	GBA_INFO("SRAM holes before the machine: %s KB | deferred PPU (%u B) in %s, VRAM in %s, frame bands in SRAM %d/%u\n",
	         holes, (unsigned)sizeof(gba_ppu_defer_t), gba_in_sram(gba_bench_defer) ? "SRAM" : "PSRAM",
	         gba_in_sram(g->vram) ? "SRAM" : "PSRAM", bands_sram, (unsigned)(2 * GBA_FB_BANDS));
	GBA_INFO("SRAM after the machine: %lu KB used of %lu, %lu B free (reserve %lu), largest free block %lu KB | "
	         "EWRAM pages in unused game-region space %d, its scraps to the heap %lu B | next EWRAM page %lu B short\n",
	         (unsigned long)(sfe_mem_sram_used() / 1024), (unsigned long)(sfe_mem_sram_size() / 1024),
	         (unsigned long)(sfe_mem_sram_size() - sfe_mem_sram_used()), (unsigned long)GBA_SRAM_RESERVE,
	         (unsigned long)(sfe_mem_sram_max_free_size() / 1024), region_pages, (unsigned long)scrap_len,
	         (unsigned long)ew_short);
#if GBA_BENCH_DISPLAY
	const char *frames_note = gba_fb_rows[1][0] != gba_fb_rows[0][0] ? "2 frames (tear-free)" : "1 frame (no SRAM for a 2nd: it tears)";
#else
	const char *frames_note = "1 frame";
#endif
	snprintf(gba_bench_msg, sizeof gba_bench_msg,
	         "%s | gba_t %s (%u B), ctx %s, EWRAM %d/64 pages SRAM (hottest first), %s %s | ROM %d chunks PSRAM (%lu KB) + %d flash (%lu KB)",
	         rom_name, gba_in_sram(g) ? "SRAM" : "PSRAM", (unsigned)sizeof(gba_t), gba_in_sram(ctx) ? "SRAM" : "PSRAM",
	         gba_ew_sram, frames_note, gba_in_sram(gba_fb_rows[0][0]) ? "SRAM" : "PSRAM",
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
#if LIB_PICO_STDIO_UART
	// printf also goes to UART0, whose TX pin (GPIO0) becomes the PSRAM chip
	// select at boot: nothing comes out, yet every character still blocks ~87 us
	// at 115200 baud -- ~130 ms per 5 s report, a visible freeze. USB only here.
	stdio_set_driver_enabled(&stdio_uart, false);
#endif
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
	uint64_t entries0 = 0, slow0 = 0, tpeek0 = 0, twait0 = 0;
	uint16_t keys = 0;
	uint32_t window = 0, waits0 = 0, over0 = 0, core1_0 = 0;
	uint32_t reports = 0, print_us = 0;      // print_us: how long the last report took to print
#if GBA_BENCH_DISPLAY
	// The picture: the panel back on with core1 as ours -- it feeds the panel
	// and draws the lines -- so the PPU stays on core1. Buttons play the game,
	// and the sound is on.
	uint32_t flips0 = 0, repeats0 = 0, scan_in0 = 0, scan_out0 = 0, scan_c00 = 0, skipped0 = 0, late0 = 0, conv0 = 0;
	if (g) {
		gba_audio_start(g);
		gba_bench_set_defer(g, true);
		gba_scan_lock = spin_lock_init(spin_lock_claim_unused(true));
		gba_ppu_yield = gba_scanout_service;
		gba_ppu_wait = gba_scanout_service;      // core0 fills lines while it waits for core1's
		start_lcd(false, false);                 // panel up + timing on; core1 is launched here instead
#if !PICO_SCANVIDEO_ENABLE_DEN_PIN
		gpio_write(GPIO_DPI_DEN, 1);
#endif
		lcd_set_pwm_direct(lcd_led_duty_cycle);  // backlight at the user's level
		core1_needs_launch = false;
		multicore_launch_core1(gba_core1_display);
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
		if (!g) {
			if (time_us_32() - window_start >= 5000000u) {
				if (gba_bench_info[0]) printf("[GBA bench] %s", gba_bench_info);
				printf("[GBA bench] %s\n", gba_bench_msg);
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

#if GBA_BENCH_DISPLAY
		// frame skip: core1 still owes too much of the last frame for this one
		// to be drawn in time without making core0 (and so the sound) wait
		gba_bench_defer->skip_frame =
		    __atomic_load_n(&gba_bench_defer->cap_seq, __ATOMIC_RELAXED) -
		    __atomic_load_n(&gba_bench_defer->done_seq, __ATOMIC_ACQUIRE) > GBA_SKIP_BACKLOG;
#endif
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
		// the sound: blocks until the last frame's buffer has played (the pace)
		gba_audio_out(g);
		read_volume(&i2s_config);   // the wheel, mute and the headphone jack, as in the games loop
#endif

		// The report, every 5 s, in the slack before the next frame (in display
		// mode core0 would only wait for the flip there). The long load summary
		// only every 12th report (once a minute).
		const uint32_t win_us = time_us_32() - window_start;
		if (win_us < 5000000u) continue;
		const uint32_t p0 = time_us_32();
		if (gba_bench_info[0] && reports % 12 == 0) printf("[GBA bench] %s", gba_bench_info);
#if GBA_BENCH_DISPLAY
		if (gba_audio_ok && reports % 12 == 0) gba_audio_dump();
#endif
		reports++;
		const uint32_t avg = sum / frames;
		const bool on1 = g->ppu_defer != NULL;
		printf("[GBA bench] === PPU on %s === frame avg %lu us max %lu us of 16735 (%lu%%) -> ~%lu fps uncapped | "
		       "PPU %lu us, game %lu us | per frame: %lu native entries, %lu slow calls, %lu fast timer reads, %lu "
		       "timer-wait laps skipped | %s\n",
		       on1 ? "core1" : "core0", (unsigned long)avg, (unsigned long)max, (unsigned long)(avg * 100u / 16735u),
		       (unsigned long)(avg ? 1000000u / avg : 0), (unsigned long)(ppu / frames),
		       (unsigned long)((sum - ppu) / frames),
		       (unsigned long)((gba_bench_rt.st.entries - entries0) / frames),
		       (unsigned long)((gba_bench_rt.st.slow - slow0) / frames),
		       (unsigned long)((gba_bench_rt.st.tpeek - tpeek0) / frames),
		       (unsigned long)((g->twait_skipped - twait0) / frames), gba_bench_msg);
		if (on1) {
			const uint32_t mhz = clock_get_hz(clk_sys) / 1000000u;
#if GBA_BENCH_DISPLAY
			const uint32_t s_in = gba_scan_cyc_in - scan_in0, s_out = gba_scan_cyc_out - scan_out0;
			const uint32_t s_c0 = gba_scan_cyc_c0 - scan_c00;   // core0's share (in its waits)
			const uint32_t ppu_cyc = gba_core1_cyc - core1_0 - s_in;
			const uint32_t shown = gba_flips - flips0;
			const uint32_t not_drawn = gba_bench_defer->skipped - skipped0;
			const uint32_t drawn = frames > not_drawn ? frames - not_drawn : 1;
			const uint32_t conv = gba_conv_cyc - conv0;
			const uint64_t busy = (uint64_t)ppu_cyc + s_in + s_out + conv, all = (uint64_t)win_us * mhz;
			const uint32_t fps10 = (uint32_t)((uint64_t)shown * 10000000u / win_us);
			printf("[GBA bench] display: %lu frames shown in %lu ms = %lu.%lu fps, %lu repeats (a frame shown a 3rd time: "
			       "late), %lu of %lu frames not drawn (frame skip) | core1: PPU %lu us + rows to RGB565 %lu us per drawn "
			       "frame, scanout %lu us per frame, idle %lu%% | scanout %lu us per frame, %lu%% of it by core0 | "
			       "core0 waited for core1 %lu times, VRAM log full %lu times | last report printed in %lu us\n",
			       (unsigned long)shown, (unsigned long)(win_us / 1000), (unsigned long)(fps10 / 10),
			       (unsigned long)(fps10 % 10), (unsigned long)(gba_repeats - repeats0),
			       (unsigned long)not_drawn, (unsigned long)frames,
			       (unsigned long)(ppu_cyc / mhz / drawn), (unsigned long)(conv / mhz / drawn),
			       (unsigned long)((s_in + s_out) / mhz / frames),
			       (unsigned long)(busy < all ? 100u - (uint32_t)(busy * 100u / all) : 0u),
			       (unsigned long)(((uint64_t)s_in + s_out + s_c0) / mhz / frames),
			       (unsigned long)(s_in + s_out + s_c0 ? (uint64_t)s_c0 * 100u / ((uint64_t)s_in + s_out + s_c0) : 0u),
			       (unsigned long)(gba_bench_defer->waits - waits0), (unsigned long)(gba_bench_defer->overflows - over0),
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
#else
			printf("[GBA bench] core1 drew %lu us/frame | core0 waited for it %lu times/frame, VRAM log full %lu times | "
			       "last report printed in %lu us\n",
			       (unsigned long)((gba_core1_cyc - core1_0) / mhz / frames),
			       (unsigned long)((gba_bench_defer->waits - waits0) / frames),
			       (unsigned long)(gba_bench_defer->overflows - over0), (unsigned long)print_us);
#endif
		}
#if GBA_PROFILE
		if (have_cyccnt) gba_bench_print_split(frames, avg);
		else printf("[GBA bench] no DWT cycle counter on this core: per-part split unavailable\n");
#endif
#if !GBA_BENCH_DISPLAY
		// alternate the PPU's core every window (core0 first: the boot burst)
		gba_bench_set_defer(g, (++window & 1) != 0 && window > 1);
#if GBA_PROFILE
		memset(gba_prof, 0, sizeof gba_prof);   // the switch's own work stays out of the next window
#endif
#else
		(void)window;
		flips0 = gba_flips;
		repeats0 = gba_repeats;
		scan_in0 = gba_scan_cyc_in;
		scan_out0 = gba_scan_cyc_out;
		scan_c00 = gba_scan_cyc_c0;
		conv0 = gba_conv_cyc;
		skipped0 = gba_bench_defer->skipped;
		late0 = gba_audio_late;
		gba_audio_slack_min = UINT32_MAX;
#endif
		frames = sum = max = ppu = 0;
		entries0 = gba_bench_rt.st.entries;
		slow0 = gba_bench_rt.st.slow;
		tpeek0 = gba_bench_rt.st.tpeek;
		twait0 = g->twait_skipped;
		waits0 = gba_bench_defer->waits;
		over0 = gba_bench_defer->overflows;
		core1_0 = gba_core1_cyc;
		print_us = time_us_32() - p0;
		window_start = time_us_32();
	}
}

#endif // GBA_BENCH

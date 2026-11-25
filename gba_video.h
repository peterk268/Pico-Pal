#pragma once
// ================================================================
// The GBA picture on the shell's core1 (docs/gba-emerald.md §17, phase 3).
//
// While a GBA game's picture is up and the menu is shut, core1's render_loop
// (gpu.h) hands its loop to gba_video_core1 through the external picture
// (fb_ext). core1 then feeds the panel AND draws the lines core0 captures
// (the deferred PPU stays on core1). 240x160 is scaled 4:3 to 320x213,
// centred in the 288-line game window the other systems use, below the top
// padding (Settings > Display Offset).
//
// The scale (cores/gba/gba_scale.h): AREA both ways -- each output pixel the
// source pixels it covers, by area, across and down -- which doesn't shimmer
// when the picture scrolls, unlike nearest neighbour's doubled columns (the
// user's pick after run 14; tools/gba_host/scale still checks every mode).
// core1 turns each row the PPU draws into RGB565 in place right away, so the
// scanout, which reads every row ~2.7 times a frame, doesn't convert it each
// time.
//
// Tear-free: two frames. The scanout reads the front one; the PPU draws the
// next frame into the other, and starts a frame only once that one is free.
// A finished frame becomes the front when the current one has been shown
// twice (the panel's 119.46 Hz is exactly 2x the GBA's 59.73) AND the scanout
// is between pictures -- above or below the picture: 138 of the 351 panel
// lines, ~3.3 ms of every 8.37 ms refresh -- so no picture is ever part old,
// part new. A frame that isn't ready in time is shown a third time (a repeat)
// instead of tearing. core0 runs on the audio clock; a finished frame waits
// for its turn on screen, and a frame core1 is too far behind to start in
// time isn't drawn (frame skip, the caller's skip_frame).
//
// Both cores fill scanlines, never from an IRQ: core1 from its loop and the
// PPU's yields, core0 whenever it would otherwise spin -- waiting for room in
// the audio queue, or for core1's lines (gba_ppu_wait) -- which takes part of
// the scanout off core1 at no cost to the game. A line is taken from scanvideo
// and the picture state moved on to it under one lock (gba_scan_lock), so the
// state sees the lines in order and a flip can't race; the pixels are filled
// outside it, both cores at once.
//
// CRT modes as on the other systems: BFI and phosphor strobe the backlight
// (gpu.h crt_refresh_begin / crt_strobe, which render_loop also uses), and
// scanlines dim every other line of the picture to SMS_SCANLINE_DIM_PCT, as
// the Master System / NES picture does.
//
// Handing core1 back: at once for SD work, a display freeze or the session's
// end (fb_ext_stop: render_loop parks); for the menu only once every line
// core0 captured is drawn, so nothing core0 does from the menu (a save state:
// gba_ppu_sync) waits on a core1 that has gone. The frames stay as they are.
// core0 only fills lines while core1 is in here (gba_vid.live).
//
// Memory: the code is in GBA's code slice (GBA_HOT) and the row tables in its
// state slice: no SRAM for any other app. The frames come from the SRAM heap
// as bands (gba_frame_alloc), laid where the shell's display buffers were.
// ================================================================

#include "cores/gba/gba.h"
#include "cores/gba/gba_scale.h"

#if !NATIVE_320_OUTPUT
#error "the GBA picture is 320 wide: it needs NATIVE_320_OUTPUT (settings.h) and gpu.h's fb_ext"
#endif

// ---------------------------------------------------------------- the frames
// The frames (RGB565 once drawn), as row tables (gba_t.frame_rows): each frame
// is GBA_FB_BANDS bands of GBA_FB_BAND rows, ~13 KB each, so they pack into
// whatever SRAM holes the boot heap leaves -- after freeing the display
// buffers it is ~225 + ~54 + ~16 KB, and neither whole frames (run 17) nor
// halves (run 17b) fitted next to VRAM. A band is a multiple of 3 rows: the
// area scale reads rows in threes (gba_scale_area_line). [1] == [0] when
// SRAM had room for one frame only: it tears.
#define GBA_FB_BAND  27u
#define GBA_FB_BANDS ((GBA_H + GBA_FB_BAND - 1) / GBA_FB_BAND)

// Everything the picture keeps, in GBA's state slice (zeroed with it when a
// session copies the slice in): one struct, so the hot code reaches all of it
// from one base address -- each separate static cost a literal and a load in
// every function that touched it (run 21: 160 B over the code budget).
typedef struct {
	uint16_t *rows[2][GBA_H];                 // the frames (above)
	gba_t *g;                                 // the machine core1 draws for (gba_video_begin)
	gba_ppu_defer_t *defer;                   // its deferred PPU
	spin_lock_t *lock;                        // gba_scan_lock
	volatile bool live;                       // core1 is in gba_video_core1: core0 may fill lines (core1 sets it)
	// The picture state, under lock (both cores fill lines)
	volatile uint8_t front;                   // the one the scanout reads
	volatile bool back_ready;                 // the other holds a finished frame, not yet shown
	uint8_t passes;                           // pictures the front has been in (2: the first frame shows at once)
	bool in_pic;                              // the scanout is inside the picture: no flip now
	bool in_draw;                             // core1 is inside a PPU step (GBA_PROFILE)
	uint16_t prev_line;                       // the last line taken (0xFFFF: none since core1 came in)
	uint16_t crt_seg;                         // the BFI / phosphor phase the last line was in
	volatile uint32_t tint;                   // wash-out + night warmth for the conversion, 0 = none (gba_video_tint)
	// For the bench's report
	volatile uint32_t flips;                  // frames put on screen
	volatile uint32_t repeats;                // pictures that showed a frame a 3rd+ time (it was late)
	volatile uint32_t core1_cyc;              // core1 cycles drawing lines (GBA_PROFILE, its own DWT)
	volatile uint32_t conv_cyc;               // core1 cycles turning drawn rows into RGB565
	// scanout cycles: core1's inside / outside drawing a line, and core0's
	volatile uint32_t scan_cyc_in, scan_cyc_out, scan_cyc_c0;
} gba_vid_t;
static gba_vid_t gba_vid GBA_BSS(gba_vid);
#define gba_fb_rows gba_vid.rows
// The lock is claimed once a boot and kept (the slice is zeroed every session).
static spin_lock_t *gba_scan_lock;

static bool gba_in_sram(const void *p)
{
	return (uintptr_t)p >= SRAM_BASE && (uintptr_t)p < SRAM_END;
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
			memset(gba_fb_rows[f], 0, sizeof gba_fb_rows[f]);
			return false;
		}
		memset(band, 0, n * GBA_W * sizeof(uint16_t));
		for (uint32_t r = 0; r < n; r++) gba_fb_rows[f][y0 + r] = band + r * GBA_W;
	}
	return true;
}

// ---------------------------------------------------------------- the scanout
// The flip and the picture's edges: always under the lock.
static inline __attribute__((always_inline)) void gba_flip(gba_vid_t *v)
{
	v->front ^= 1;
	v->back_ready = false;
	v->passes = 0;
	__atomic_store_n(&v->flips, v->flips + 1, __ATOMIC_RELEASE);
}

// The scanout is about to draw the picture's first line (begin), or is past
// its last one.
static void __attribute__((noinline)) GBA_HOT(gba_pic_edge)(gba_vid_t *v, bool begin)
{
	v->in_pic = begin;
	if (begin) {
		if (v->passes < 2) return;
		if (!v->back_ready) {
			v->repeats++;
			return;
		}
	} else {
		if (v->passes < 255) v->passes++;
		if (!v->back_ready || v->passes < 2) return;
	}
	gba_flip(v);
}

// CRT scanlines: one 320-pixel line dimmed to SMS_SCANLINE_DIM_PCT percent,
// as the indexed frames' mask (gpu.h). Two pixels a word, each colour field
// times k/32 with gba_scale.h's masks (5 spare bits above every field).
static void __attribute__((noinline)) GBA_HOT(gba_video_dim)(uint32_t *d)
{
	const uint32_t m1 = 0x07E0F81Fu, m2 = 0x07C0F83Fu;
	const uint32_t k = (SMS_SCANLINE_DIM_PCT * 32u + 50u) / 100u;   // 50% -> 16
	for (uint32_t *end = d + GBA_SCALE_OUT_W / 2; d < end; d++) {
		const uint32_t u = *d;
		*d = ((((u & m1) * k) >> 5) & m1) | (((((u >> 5) & m2) * k) >> 5) & m2) << 5;
	}
}

// One scanline, from either core. The next free buffer is taken and the
// picture state moved on to it under gba_scan_lock: scanvideo hands lines out
// in order, and taking and updating under one lock keeps the state in that
// order with two cores filling. The pixels go in outside the lock. false: no
// buffer free (or core1 has handed the panel back).
static bool __attribute__((noinline)) GBA_HOT(gba_scanout_line)(void)
{
	gba_vid_t *const v = &gba_vid;
	spin_lock_t *const lock = v->lock;
	const uint32_t save = spin_lock_blocking(lock);
	struct scanvideo_scanline_buffer *const b = v->live ? scanvideo_begin_scanline_generation(false) : NULL;
	if (!b) {
		spin_unlock(lock, save);
		return false;
	}
	const uint32_t line = scanvideo_scanline_number(b->scanline_id);
	const bool crt = crt_effects_on();
	if (line < v->prev_line) {   // a new refresh
		if (v->in_pic) gba_pic_edge(v, false);   // the picture's end was skipped (late lines)
		crt_refresh_begin(CRT_DIM_MASK_GAIN);
		v->crt_seg = 0xFFFFu;
	}
	v->prev_line = (uint16_t)line;
	// BFI / phosphor: at each phase this refresh enters (a late line can skip
	// the phase's first one)
	const uint32_t seg = line / BFI_SCANLINES_PER_TOGGLE;
	if (seg != v->crt_seg) {
		v->crt_seg = (uint16_t)seg;
		if (crt) crt_strobe(seg * BFI_SCANLINES_PER_TOGGLE, CRT_DIM_MASK_GAIN);
	}
	const int32_t oy = (int32_t)line - (int32_t)(g_top_padding + 1) - (FB_WIN_H - GBA_SCALE_OUT_H) / 2;
	const bool pic = oy >= 0 && oy < GBA_SCALE_OUT_H;
	if (pic) {
		if (!v->in_pic) gba_pic_edge(v, true);
	} else if (oy >= GBA_SCALE_OUT_H && v->in_pic) {
		gba_pic_edge(v, false);
	}
	// what this line shows, fixed before the lock goes: a flip after it
	// hands the old front to the PPU, which starts at row 0 while this line
	// reads its own row (~10 us; the PPU reaches row 159 ~9 ms later)
	const int front = v->front;
	spin_unlock(lock, save);

	uint32_t *d = (uint32_t *)raw_scanline_prepare(b, VGA_MODE.width);   // 320 pixels
	if (pic) {
		gba_scale_area_line(d, v->rows[front][((uint32_t)oy >> 2) * 3u], (uint32_t)oy);
		if (SMS_SCANLINE_DIM_PCT > 0 && crt && (oy & 1) && (crt_mode == CRT_SCANLINES || crt_mode == CRT_BOTH))
			gba_video_dim(d);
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
// core0: while it waits (the audio queue, gba_ppu_wait). Only calls that
// filled a line count as scanout time (idle polling doesn't).
static void __attribute__((noinline)) GBA_HOT(gba_scanout_service)(void)
{
	gba_vid_t *const v = &gba_vid;
	if (!__atomic_load_n(&v->live, __ATOMIC_ACQUIRE)) return;   // core1 isn't feeding the panel
#if GBA_PROFILE
	const uint32_t t0 = GBA_PROF_REG(PPB_BASE + M33_DWT_CYCCNT_OFFSET);   // this core's own counter
#endif
	if (!gba_scanout_line()) return;
	while (gba_scanout_line()) {
	}
#if GBA_PROFILE
	const uint32_t dt = GBA_PROF_REG(PPB_BASE + M33_DWT_CYCCNT_OFFSET) - t0;
	if (get_core_num() == 0) v->scan_cyc_c0 += dt;
	else if (v->in_draw) v->scan_cyc_in += dt;
	else v->scan_cyc_out += dt;
#endif
}

// A drawn row (BGR555) -> RGB565 in place, with the shell's wash-out and
// night warmth if either is on (gba_scale_row_to565_tint; GB and GG bake them
// into their palettes, GBA has none to bake into).
static inline __attribute__((always_inline)) void gba_video_to565(const gba_vid_t *v, uint32_t *row)
{
	const uint32_t t = v->tint;
	if (t) gba_scale_row_to565_tint(row, t);
	else gba_scale_row_to565(row);
}

// core0, each frame: the tint for the rows drawn from now on (gpu.h's
// wash_out_level and active_warmth: the in-game menu and night_profile_tick
// change them).
static void gba_video_tint(void)
{
	gba_vid.tint = gba_scale_tint_word(wash_out_level, active_warmth);
}

// fb_ext's core1_run: render_loop calls it while the picture is up and the
// menu is shut; it returns when core1 must go back (above).
static void __attribute__((noinline)) GBA_HOT(gba_video_core1)(void)
{
	gba_vid_t *const v = &gba_vid;
	gba_t *const g = v->g;
	gba_ppu_defer_t *const d = v->defer;
#if GBA_PROFILE
	GBA_PROF_REG(PPB_BASE + M33_DEMCR_OFFSET) |= M33_DEMCR_TRCENA_BITS;
	GBA_PROF_REG(PPB_BASE + M33_DWT_CTRL_OFFSET) |= M33_DWT_CTRL_CYCCNTENA_BITS;
#endif
	// Where the scanout is in the refresh is unknown until its first line.
	// No lock for coming in or going out: core0 fills lines only while live,
	// and every reason core1 leaves (SD work, a freeze, the menu, the session's
	// end) is something core0 does between frames, never while it fills.
	v->in_pic = false;
	v->prev_line = 0xFFFFu;
	__atomic_store_n(&v->live, true, __ATOMIC_RELEASE);   // core0 may fill lines from now on
	for (;;) {
		gba_scanout_service();
		// the next captured line (only this core advances done_seq); a new
		// frame only into a free buffer
		const uint32_t done = d->done_seq;
		const bool idle = done == __atomic_load_n(&d->cap_seq, __ATOMIC_ACQUIRE);
		if (fb_ext_stop() || (idle && __atomic_load_n(&show_gui, __ATOMIC_ACQUIRE))) break;
		if (idle) continue;
		const uint32_t y = d->line[done % GBA_H].y;
		if (y == 0) {
			if (v->back_ready) continue;   // the last frame is still waiting for its turn on screen
			// (no flip can happen now: one needs a ready frame, and only this
			// core marks one ready)
			g->frame_rows = v->rows[v->front ^ 1];
		}
		// the row the step draws, RGB565 in place once drawn (gba_scale.h)
		uint32_t *const row = (uint32_t *)gba_frame_row(g, y);
#if GBA_PROFILE
		const uint32_t t0 = GBA_PROF_REG(PPB_BASE + M33_DWT_CYCCNT_OFFSET);
		v->in_draw = true;
		gba_ppu_defer_step(g);
		v->in_draw = false;
		const uint32_t t1 = GBA_PROF_REG(PPB_BASE + M33_DWT_CYCCNT_OFFSET);
		v->core1_cyc += t1 - t0;
		gba_video_to565(v, row);
		v->conv_cyc += GBA_PROF_REG(PPB_BASE + M33_DWT_CYCCNT_OFFSET) - t1;
#else
		gba_ppu_defer_step(g);
		gba_video_to565(v, row);
#endif
		if (y == GBA_H - 1) {   // the frame is done: on screen now if the scanout is between pictures
			const uint32_t save = spin_lock_blocking(v->lock);
			v->back_ready = true;
			if (!v->in_pic && v->passes >= 2) gba_flip(v);
			spin_unlock(v->lock, save);
		}
	}
	__atomic_store_n(&v->live, false, __ATOMIC_RELEASE);
}

// fb_ext's view_row: row y of the frame on screen, RGB565 (screenshots, the
// picker backdrop: gpu.h fb_view_row, from core0).
static const uint16_t *gba_video_row(int y) { return gba_vid.rows[gba_vid.front][y]; }

static const fb_ext_t gba_video_ext = {
	.core1_run = gba_video_core1,
	.view_row = gba_video_row,
	.w = GBA_W,
	.h = GBA_H,
};

// core0, while it waits for core1's lines (gba_ppu_wait, from the core's
// gba_ppu_sync and its frame's syncs). core1 on the picture: fill scanlines
// meanwhile. core1 away -- parked for SD work, or showing the UI -- and kept
// away by what core0 itself set (sd_busy, show_gui, a freeze): nothing would
// ever draw the lines, so draw them here, the way core1 does (minus the
// flip: a finished frame waits for core1, and one still waiting is dropped
// for the next). Flash code: core0 only, and rare.
static void gba_video_c0_step(gba_vid_t *v)
{
	gba_t *const g = v->g;
	gba_ppu_defer_t *const d = v->defer;
	const uint32_t done = d->done_seq;
	if (done == __atomic_load_n(&d->cap_seq, __ATOMIC_ACQUIRE)) return;
	const uint32_t y = d->line[done % GBA_H].y;
	if (y == 0) {
		v->back_ready = false;   // nobody shows it while core1 is away
		g->frame_rows = v->rows[v->front ^ 1];
	}
	uint32_t *const row = (uint32_t *)gba_frame_row(g, y);
	gba_ppu_defer_step(g);
	gba_video_to565(v, row);
	if (y == GBA_H - 1) v->back_ready = true;   // shown once core1 is back (gba_pic_edge)
}

static void gba_video_c0_wait(void)
{
	gba_vid_t *const v = &gba_vid;
	if (__atomic_load_n(&v->live, __ATOMIC_ACQUIRE)) {
		gba_scanout_service();
	} else if (__atomic_load_n(&sd_busy, __ATOMIC_ACQUIRE) || __atomic_load_n(&show_gui, __ATOMIC_ACQUIRE) ||
	           __atomic_load_n(&display_frozen, __ATOMIC_ACQUIRE)) {
		gba_video_c0_step(v);
	}   // (else core1 is on its way back in: wait for it)
}

// Both frames black, frame 0 on screen next (Restart Game). With core1 away
// from the picture.
static void gba_video_clear(void)
{
	gba_vid_t *const v = &gba_vid;
	for (int f = 0; f < 2; f++)
		for (uint32_t y = 0; y < GBA_H; y++)
			if (v->rows[f][y]) memset(v->rows[f][y], 0, GBA_W * sizeof(uint16_t));
	v->front = 0;
	v->back_ready = false;
	v->passes = 2;
	if (v->g) v->g->frame_rows = v->rows[0];
}

// core0, before the panel and core1 are (re)started (start_lcd): the picture
// of machine g, drawn by core1 through d (its deferred PPU, external) into
// the frames in gba_fb_rows. Frame 0 shows first, black until the first frame
// is drawn.
static void gba_video_begin(gba_t *g, gba_ppu_defer_t *d)
{
	gba_vid_t *const v = &gba_vid;   // (rows: gba_frame_alloc, before this)
	v->g = g;
	v->defer = d;
	if (!gba_scan_lock) gba_scan_lock = spin_lock_init(spin_lock_claim_unused(true));
	v->lock = gba_scan_lock;
	v->front = 0;
	v->back_ready = false;
	v->passes = 2;
	v->live = false;
	gba_ppu_yield = gba_scanout_service;   // core1 fills lines between the parts of a PPU line...
	gba_ppu_wait = gba_video_c0_wait;      // ...and core0 while it waits for core1's
	fb_ext_begin(&gba_video_ext);
}

// core0, with core1 out of the picture (fb_ext_end): no more hooks.
static void gba_video_end(void)
{
	gba_ppu_yield = NULL;
	gba_ppu_wait = NULL;
	gba_vid.live = false;
}

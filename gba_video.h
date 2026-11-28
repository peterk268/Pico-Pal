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
// Tear-free: two frames, sharing one pool of bands (the frames, below). The
// scanout reads the front one; the PPU draws the next frame into the other,
// and starts a frame only once that one is free. A finished frame becomes the
// front when the current one has been shown twice (the panel's 119.46 Hz is
// exactly 2x the GBA's 59.73) AND the scanout is between pictures -- above or
// below the picture: 138 of the 351 panel lines, ~3.3 ms of every 8.37 ms
// refresh -- so no picture is ever part old, part new. One whose last rows
// need the front's bands goes up at the picture edge after it took them, and
// core1 draws those rows ahead of the scanout. A frame that isn't ready in
// time is shown a third time (a repeat) instead of tearing. core0 runs on the audio clock; a finished frame waits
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
// A frame is GBA_FB_H rows: the GBA's 160 plus the 56 the taller overworld
// will show below them (docs/gba-emerald.md §19), drawn from line 159's
// registers. Run 46 draws them but the picture still shows rows 0-159.
//
// The frames share one pool of bands (GBA_FB_BAND rows each, ~4 KB, so they
// pack into whatever SRAM holes the heap leaves) instead of two whole frames:
// the shown frame holds GBA_FB_BANDS of them and the frame being drawn the
// rest (the spare ones, top rows first) plus the shown frame's top bands,
// which it may only write once the scanout is done with them:
//  - in the shown frame's last pass (its 2nd), once the scanout is past the
//    band (GBA_POOL_MARGIN lines more), or between pictures after that pass,
//    or once the new frame is shown (on_front);
//  - and only once every line of the frame is captured: from then on only
//    core1's own work is left, ~10 ms of window for ~5 ms of rows -- or
//    once core0 waits for core1 to draw what it captured so far (a write to
//    video memory mid-frame: gba_video_write's drain, map loads do it), which
//    would otherwise wait for line 159 forever (run 46: a deadlock, then the
//    watchdog). The rest of that frame may then come late (counted as tears).
// The first such write commits: the next picture edge shows the new frame
// even if its last rows aren't drawn yet (core1 finishes them ahead of the
// scanout; a line that shows a row before it is drawn counts as a tear). No
// commit in time: the frame is shown a 3rd time (a repeat), as before.
// A band is a multiple of 3 rows: the area scale reads rows in threes
// (gba_scale_area_line), and a band's last group ends at picture line
// 12 (j+1) for band j.
//
// 162 spare rows (run 49, the user's pick of the two after run 46): every
// real line (0-159) lands in a spare band and is drawn the moment it is
// captured; only rows 162-215, drawn from line 159 once it is in, wait for
// the scanout, so core1 never waits on core0 (runs 46-48 had 135 spare rows:
// rows 135-159 had to wait for line 159, which deadlocked against core0's
// mid-frame drains until run 47's escape). Bands of 9 rows (4,320 B) so the
// 378 rows pack into the heap's holes: with 27-row bands the 14th found no
// 13 KB hole (run 48). Fewer bands if SRAM is short: fewer spare rows, and
// the escape (c0_wait_cap) keeps it correct.
#define GBA_FB_BAND     9u
#define GBA_FB_H        216u
#define GBA_FB_BANDS    (GBA_FB_H / GBA_FB_BAND)   // 24
#define GBA_POOL_MAX    (GBA_FB_BANDS + 162u / GBA_FB_BAND)   // 42: 162 spare rows
#define GBA_POOL_MARGIN 8     // picture lines past a band before it is written: the other core may still be filling one
#define GBA_DRAW_BELOW  1     // 0: rows 160-215 not drawn (an A/B of their core1 cost)
_Static_assert(GBA_FB_H % GBA_FB_BAND == 0 && GBA_FB_BAND % 3 == 0, "bands: whole groups of 3 rows");
_Static_assert(GBA_POOL_MAX <= 64 && GBA_POOL_MAX >= GBA_FB_BANDS, "band masks are 64 bits");

// Everything the picture keeps, in GBA's state slice (zeroed with it when a
// session copies the slice in): one struct, so the hot code reaches all of it
// from one base address -- each separate static cost a literal and a load in
// every function that touched it (run 21: 160 B over the code budget).
typedef struct {
	uint16_t **rows[2];                       // the two frames' row tables (GBA_FB_H each, heap): rows[f][y]
	uint16_t *band[GBA_POOL_MAX];             // the pool (gba_pool_alloc)
	uint8_t fb[2][GBA_FB_BANDS];              // frame f's bands, top to bottom
	uint8_t nbands, spare;                    // bands in the pool; spare = nbands - GBA_FB_BANDS
	gba_t *g;                                 // the machine core1 draws for (gba_video_begin)
	gba_ppu_defer_t *defer;                   // its deferred PPU
	spin_lock_t *lock;                        // gba_scan_lock
	volatile bool live;                       // core1 is in gba_video_core1: core0 may fill lines (core1 sets it)
	// The picture state, under lock (both cores fill lines)
	volatile uint8_t front;                   // the one the scanout reads
	volatile bool back_ready;                 // the other holds a finished frame, not yet shown
	volatile bool committed;                  // the frame being drawn wrote a band it shares with the front: next edge flips
	volatile bool on_front;                   // ...and was flipped to before its last rows were drawn
	uint8_t passes;                           // pictures the front has been in (2: the first frame shows at once)
	bool in_pic;                              // the scanout is inside the picture: no flip now
	bool in_draw;                             // core1 is inside a PPU step (GBA_PROFILE)
	volatile int16_t scan_oy;                 // the picture line the scanout took last (in_pic)
	volatile uint16_t rows_done;              // rows of the frame being drawn, from the top
	volatile uint32_t c0_wait_cap;            // cap_seq core0 waits on core1 to draw up to (gba_video_c0_wait)
	uint16_t prev_line;                       // the last line taken (0xFFFF: none since core1 came in)
	uint16_t crt_seg;                         // the BFI / phosphor phase the last line was in
	volatile uint32_t tint;                   // wash-out + night warmth for the conversion, 0 = none (gba_video_tint)
	// For the reports
	volatile uint32_t flips;                  // frames put on screen
	volatile uint32_t repeats;                // pictures that showed a frame a 3rd+ time (it was late)
	volatile uint32_t late_flips;             // frames shown before their last rows were drawn (on_front)
	volatile uint32_t tears;                  // picture lines that read a row not drawn yet
	volatile uint32_t core1_cyc;              // core1 cycles drawing lines (GBA_PROFILE, its own DWT)
	volatile uint32_t conv_cyc;               // core1 cycles turning drawn rows into RGB565
	// scanout cycles: core1's inside / outside drawing a line, and core0's
	volatile uint32_t scan_cyc_in, scan_cyc_out, scan_cyc_c0;
} gba_vid_t;
static gba_vid_t gba_vid GBA_BSS(gba_vid);
// The lock is claimed once a boot and kept (the slice is zeroed every session).
static spin_lock_t *gba_scan_lock;

static bool gba_in_sram(const void *p)
{
	return (uintptr_t)p >= SRAM_BASE && (uintptr_t)p < SRAM_END;
}

// Frame f's row table from its band list. (The loops are kept rolled: -O3
// peels constant-count loops whole, hundreds of bytes of the code slice.)
static inline __attribute__((always_inline)) void gba_pool_rows(gba_vid_t *v, int f)
{
	uint16_t **t = v->rows[f];
#pragma GCC unroll 1
	for (uint32_t k = 0; k < GBA_FB_BANDS; k++) {
		uint16_t *p = v->band[v->fb[f][k]];
#pragma GCC unroll 1
		for (uint32_t r = 0; r < GBA_FB_BAND; r++, p += GBA_W) *t++ = p;
	}
}

// The frame about to be drawn (its line 0): into the back slot, the bands the
// front doesn't hold -- the ones the back slot had first, in order, so right
// after a flip the new frame's top lands where the old front's middle was,
// far from the lines a slow scanline may still be reading -- then the front's
// top bands. The row table follows. core1, or core0 while core1 is away.
static void __attribute__((noinline, noclone)) GBA_HOT(gba_pool_frame_begin)(gba_vid_t *v, gba_t *g)
{
	const int f = v->front, b = f ^ 1;
	const uint8_t *const fr = v->fb[f];
	uint8_t *const nb = v->fb[b];
	const uint32_t spare = v->spare;
	uint64_t used = 0;
	uint32_t n = 0;
#pragma GCC unroll 1
	for (uint32_t k = 0; k < GBA_FB_BANDS; k++) used |= 1ull << fr[k];
	// the back slot's own bands the front doesn't hold, in order (in place: n <= k)
#pragma GCC unroll 1
	for (uint32_t k = 0; k < GBA_FB_BANDS; k++) {
		const uint32_t i = nb[k];
		if (n < spare && !(used >> i & 1u)) {
			nb[n++] = (uint8_t)i;
			used |= 1ull << i;
		}
	}
	// (only if the slots ever disagree: any band neither holds)
#pragma GCC unroll 1
	for (uint32_t i = 0; i < v->nbands && n < spare; i++) {
		if (!(used >> i & 1u)) {
			nb[n++] = (uint8_t)i;
			used |= 1ull << i;
		}
	}
#pragma GCC unroll 1
	for (uint32_t k = 0; n < GBA_FB_BANDS; k++) nb[n++] = fr[k];
	gba_pool_rows(v, b);
	v->rows_done = 0;
	g->frame_rows = v->rows[b];
}

// The pool's starting layout: frame 0 on bands 0-7 (shown first), frame 1 as
// if it had been shown before it (its bottom bands the spare ones). Black.
static void gba_pool_layout(gba_vid_t *v)
{
	// frame 1 = frame 0's bands spare..7, then the spare bands 8..nbands-1
	for (uint32_t k = 0; k < GBA_FB_BANDS; k++) {
		v->fb[0][k] = (uint8_t)k;
		v->fb[1][k] = (uint8_t)(k + v->spare);
	}
	for (uint32_t i = 0; i < v->nbands; i++) memset(v->band[i], 0, GBA_FB_BAND * GBA_W * sizeof(uint16_t));
	gba_pool_rows(v, 0);
	gba_pool_rows(v, 1);
}

// The row tables and the pool from the SRAM heap, each band leaving keep_free
// bytes of SRAM free. false: under GBA_FB_BANDS bands in SRAM (nothing kept).
static void gba_pool_free(void);
static bool gba_pool_alloc(uint32_t keep_free)
{
	gba_vid_t *const v = &gba_vid;
	const uint32_t bytes = GBA_FB_BAND * GBA_W * sizeof(uint16_t);
	for (int f = 0; f < 2; f++) {
		v->rows[f] = (uint16_t **)malloc(GBA_FB_H * sizeof(uint16_t *));
		if (!v->rows[f] || !gba_in_sram(v->rows[f])) {
			gba_pool_free();
			return false;
		}
	}
	uint32_t n = 0;
	while (n < GBA_POOL_MAX) {
		const uint32_t sram_free = (uint32_t)(sfe_mem_sram_size() - sfe_mem_sram_used());
		if (sram_free < bytes + keep_free || sfe_mem_sram_max_free_size() < bytes) break;
		uint16_t *p = (uint16_t *)malloc(bytes);
		if (!p) break;
		if (!gba_in_sram(p)) {   // the scanout reads every band ~2.7 times a frame: never PSRAM
			free(p);
			break;
		}
		v->band[n++] = p;
	}
	v->nbands = (uint8_t)n;
	if (n < GBA_FB_BANDS) {
		gba_pool_free();
		return false;
	}
	v->spare = (uint8_t)(n - GBA_FB_BANDS);
	gba_pool_layout(v);
	return true;
}

static void gba_pool_free(void)
{
	gba_vid_t *const v = &gba_vid;
	for (uint32_t i = 0; i < GBA_POOL_MAX; i++) {
		free(v->band[i]);
		v->band[i] = NULL;
	}
	for (int f = 0; f < 2; f++) {
		free(v->rows[f]);
		v->rows[f] = NULL;
	}
	v->nbands = v->spare = 0;
}

// ---------------------------------------------------------------- the scanout
// The flip and the picture's edges: always under the lock.
static inline __attribute__((always_inline)) void gba_flip(gba_vid_t *v)
{
	v->front ^= 1;
	// committed but not finished: core1 draws the rest ahead of the scanout
	if (v->committed && !v->back_ready) {
		v->on_front = true;
		v->late_flips++;
	}
	v->committed = false;
	v->back_ready = false;
	v->passes = 0;
	__atomic_store_n(&v->flips, v->flips + 1, __ATOMIC_RELEASE);
}

// The scanout is about to draw the picture's first line (begin), or is past
// its last one.
static void __attribute__((noinline)) GBA_HOT(gba_pic_edge)(gba_vid_t *v, bool begin)
{
	v->in_pic = begin;
	const bool next = v->back_ready || v->committed;   // a frame to show (committed: whether finished or not)
	if (begin) {
		if (v->passes < 2) return;
		if (!next) {
			v->repeats++;
			return;
		}
	} else {
		if (v->passes < 255) v->passes++;
		if (!next || v->passes < 2) return;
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
		v->scan_oy = (int16_t)oy;
		// the front still being drawn (a late flip): a row not drawn yet shows the old one
		// (line 4g+k reads rows 3g .. 3g+min(k, 2): gba_scale_area_line)
		if (v->on_front && ((uint32_t)oy >> 2) * 3u + ((oy & 3) == 3 ? 2u : (uint32_t)(oy & 3)) >= v->rows_done)
			v->tears++;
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

// May row r of the frame being drawn be written now (the frames, above)?
// all_in: every line of it is captured. The first yes for a band it shares
// with the front commits (under the lock, so the next picture edge sees it).
static bool __attribute__((noinline, noclone)) GBA_HOT(gba_pool_may_write)(gba_vid_t *v, uint32_t r, bool all_in)
{
	const uint32_t b = r / GBA_FB_BAND;
	if (b < v->spare || v->on_front) return true;
	if (!all_in) return false;
	// the front's band b - spare ends at picture line (GBA_FB_BAND * 4/3) (b - spare + 1)
	const int32_t need = (int32_t)((b - v->spare + 1u) * (GBA_FB_BAND * 4u / 3u)) + GBA_POOL_MARGIN;
	const uint32_t save = spin_lock_blocking(v->lock);
	const bool ok = v->on_front || (v->in_pic ? v->passes >= 1 && v->scan_oy >= need : v->passes >= 2);
	if (ok) v->committed = true;
	spin_unlock(v->lock, save);
	return ok;
}

// A row of the frame being drawn from capture ln (its y), RGB565 in place
// once drawn (gba_scale.h). core1.
static void __attribute__((noinline, noclone)) GBA_HOT(gba_video_draw)(gba_vid_t *v, gba_t *g, const gba_ppu_line_t *ln)
{
	uint32_t *const row = (uint32_t *)gba_frame_row(g, ln->y);
#if GBA_PROFILE
	const uint32_t t0 = GBA_PROF_REG(PPB_BASE + M33_DWT_CYCCNT_OFFSET);
	v->in_draw = true;
	gba_ppu_draw_line(g, ln);
	v->in_draw = false;
	const uint32_t t1 = GBA_PROF_REG(PPB_BASE + M33_DWT_CYCCNT_OFFSET);
	v->core1_cyc += t1 - t0;
	gba_video_to565(v, row);
	v->conv_cyc += GBA_PROF_REG(PPB_BASE + M33_DWT_CYCCNT_OFFSET) - t1;
#else
	gba_ppu_draw_line(g, ln);
	gba_video_to565(v, row);
#endif
	v->rows_done = (uint16_t)(ln->y + 1u);
}

#if GBA_DRAW_BELOW
// The rows below the GBA's 160, from line 159's capture: its registers, with
// the affine BGs' reference points carried on a line at a time (as
// gba_ppu_affine_line_step does). Before line 159 is marked drawn, so core0
// can't change video memory under them yet (its next frame waits for it).
static inline __attribute__((always_inline)) void gba_below_steps(const gba_ppu_line_t *ln, int16_t pb[2], int16_t pd[2])
{
	memcpy(&pb[0], ln->io + 0x22, 2);   // BG2PB, BG2PD, BG3PB, BG3PD
	memcpy(&pd[0], ln->io + 0x26, 2);
	memcpy(&pb[1], ln->io + 0x32, 2);
	memcpy(&pd[1], ln->io + 0x36, 2);
}

// core1: each row once gba_pool_may_write lets it. false: core1 must leave
// first (line 159 then stays undrawn, for core0's gba_video_c0_step).
static bool __attribute__((noinline, noclone)) GBA_HOT(gba_video_below)(gba_vid_t *v, gba_t *g, gba_ppu_line_t *e)
{
	int16_t pb[2], pd[2];
	gba_below_steps(e, pb, pd);
#pragma GCC unroll 1
	for (uint32_t r = GBA_H; r < GBA_FB_H; r++) {
		while (!gba_pool_may_write(v, r, true)) {
			gba_scanout_service();
			if (fb_ext_stop()) return false;
		}
		e->ref_x[0] += pb[0];
		e->ref_y[0] += pd[0];
		e->ref_x[1] += pb[1];
		e->ref_y[1] += pd[1];
		e->y = r;
		gba_video_draw(v, g, e);
	}
	return true;
}

// core0, with core1 away (nothing scanned out): straight through. Flash.
static void gba_video_below_c0(gba_vid_t *v, gba_t *g, const gba_ppu_line_t *ln)
{
	gba_ppu_line_t e;
	memcpy(&e, ln, sizeof e);
	int16_t pb[2], pd[2];
	gba_below_steps(&e, pb, pd);
	for (uint32_t r = GBA_H; r < GBA_FB_H; r++) {
		for (int i = 0; i < 2; i++) {
			e.ref_x[i] += pb[i];
			e.ref_y[i] += pd[i];
		}
		e.y = r;
		gba_ppu_draw_line(g, &e);
		gba_video_to565(v, (uint32_t *)gba_frame_row(g, r));
		v->rows_done = (uint16_t)(r + 1u);
	}
}
#endif

// The frame being drawn is whole: shown at once if the scanout is between
// pictures and the front has had its passes; already shown (a late flip):
// nothing more.
static void __attribute__((noinline, noclone)) GBA_HOT(gba_video_frame_done)(gba_vid_t *v)
{
	const uint32_t save = spin_lock_blocking(v->lock);
	if (v->on_front) {
		v->on_front = false;
	} else {
		v->back_ready = true;
		if (!v->in_pic && v->passes >= 2) gba_flip(v);
	}
	spin_unlock(v->lock, save);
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
		const uint32_t done = d->done_seq, cap = __atomic_load_n(&d->cap_seq, __ATOMIC_ACQUIRE);
		const bool idle = done == cap;
		if (fb_ext_stop() || (idle && __atomic_load_n(&show_gui, __ATOMIC_ACQUIRE))) break;
		if (idle) continue;
		const gba_ppu_line_t *const ln = &d->line[done % GBA_H];
		const uint32_t y = ln->y;
		if (y == 0) {
			if (v->back_ready) continue;   // the last frame is still waiting for its turn on screen
			// (no flip can happen now: one needs a ready or committed frame,
			// and only the frame being drawn commits)
			gba_pool_frame_begin(v, g);
		}
		// a row in a band shared with the front: once the scanout is done with
		// it, and the frame's line 159 (159 - y captures on) is in -- or core0
		// waits for this line to be drawn (the frames, above)
		const bool all_in = cap - done > GBA_H - 1u - y || __atomic_load_n(&v->c0_wait_cap, __ATOMIC_RELAXED) == cap;
		if (!gba_pool_may_write(v, y, all_in)) continue;
		gba_video_draw(v, g, ln);
#if GBA_DRAW_BELOW
		if (y == GBA_H - 1) {
			// a copy to step down from (word by word: a struct copy can become a
			// call to memcpy, which is in flash)
			gba_ppu_line_t e;
			_Static_assert(sizeof e % 4 == 0, "capture copy by words");
			const uint32_t *src = (const uint32_t *)ln;
			uint32_t *dst = (uint32_t *)&e;
#pragma GCC unroll 1
			for (uint32_t i = 0; i < sizeof e / 4; i++) dst[i] = src[i];
			if (!gba_video_below(v, g, &e)) break;   // (line 159 left undrawn)
		}
#endif
		__atomic_store_n(&d->done_seq, done + 1, __ATOMIC_RELEASE);
		if (y == GBA_H - 1) gba_video_frame_done(v);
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
	const gba_ppu_line_t *const ln = &d->line[done % GBA_H];
	const uint32_t y = ln->y;
	if (y == 0) {
		v->back_ready = false;   // nobody shows it while core1 is away: the next one instead
		gba_pool_frame_begin(v, g);
	}
	// Nothing is scanned out meanwhile, so any band may be written. One the
	// front shares makes this frame the next shown: core1's first picture
	// edge flips to it (passes 2), finished or not.
	const bool shared = y / GBA_FB_BAND >= v->spare || (GBA_DRAW_BELOW && y == GBA_H - 1);
	if (shared && !v->on_front) {
		v->committed = true;
		v->passes = 2;
	}
	gba_ppu_draw_line(g, ln);
	gba_video_to565(v, (uint32_t *)gba_frame_row(g, y));
	v->rows_done = (uint16_t)(y + 1u);
#if GBA_DRAW_BELOW
	if (y == GBA_H - 1) gba_video_below_c0(v, g, ln);
#endif
	__atomic_store_n(&d->done_seq, done + 1, __ATOMIC_RELEASE);
	if (y == GBA_H - 1) {   // shown once core1 is back (gba_pic_edge)
		if (v->on_front) v->on_front = false;
		else v->back_ready = true;
		v->passes = 2;
	}
}

static void gba_video_c0_wait(void)
{
	gba_vid_t *const v = &gba_vid;
	// what core0 waits for (only ppu_drain calls this): core1 draws up to it
	// even in a band it would otherwise hold for line 159
	__atomic_store_n(&v->c0_wait_cap, v->defer->cap_seq, __ATOMIC_RELAXED);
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
	if (v->nbands) gba_pool_layout(v);   // all black, frame 0 first
	v->front = 0;
	v->back_ready = v->committed = v->on_front = false;
	v->passes = 2;
	v->rows_done = 0;
	if (v->g && v->rows[0]) v->g->frame_rows = v->rows[0];
}

// core0, before the panel and core1 are (re)started (start_lcd): the picture
// of machine g, drawn by core1 through d (its deferred PPU, external) into
// the frames in the pool (gba_pool_alloc). Frame 0 shows first, black until
// the first frame is drawn.
static void gba_video_begin(gba_t *g, gba_ppu_defer_t *d)
{
	gba_vid_t *const v = &gba_vid;   // (the pool: gba_pool_alloc, before this)
	v->g = g;
	v->defer = d;
	if (!gba_scan_lock) gba_scan_lock = spin_lock_init(spin_lock_claim_unused(true));
	v->lock = gba_scan_lock;
	v->front = 0;
	v->back_ready = v->committed = v->on_front = false;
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

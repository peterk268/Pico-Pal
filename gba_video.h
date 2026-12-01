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

// tools/gba_host/video_sim runs this file on the host against a virtual
// clock, and charges the flash helpers' time here; nothing on the device.
#ifndef GBA_VIDEO_SIM_COST
#define GBA_VIDEO_SIM_COST(us) ((void)0)
#endif
// (video_sim checks the rows each zoomed line reads in its place)
#ifndef GBA_VIDEO_ZOOM_LINE
#define GBA_VIDEO_ZOOM_LINE gba_video_zoom_line
#endif

// ---------------------------------------------------------------- the frames
// A frame is the GBA's 160 lines, or -- on the screens with more to show
// (gba_emerald.h gba_em_tall: the overworld) -- GBA_FB_H = 216 rows: rows
// above line 0 drawn from line 0's registers, the 160, and rows below drawn
// from line 159's (docs/gba-emerald.md §19-21). A 216-row frame fills the
// 288-line game window (4:3, as the 160 are scaled); a 160-row one is
// letterboxed in it, with the ambient bars. Each frame's extent comes with
// its captures (gba_ppu_line_t.tall_top / tall_bot), set by core0 per frame.
//
// The frames share one pool of bands (GBA_FB_BAND rows each, ~4 KB, so they
// pack into whatever SRAM holes the heap leaves) instead of two whole frames:
// the shown frame holds GBA_FB_BANDS of them and the frame being drawn the
// rest (the spare ones) for its TOP rows, plus the shown frame's top bands
// for its bottom rows, which it may only write once the scanout is done with
// them:
//  - in the shown frame's last pass (its 2nd), once the scanout is past the
//    band (GBA_POOL_MARGIN lines more), or between pictures after that pass,
//    or once the new frame is shown (on_front);
//  - and only once every line of the frame is captured: from then on only
//    core1's own work is left -- or once core0 waits for core1 to draw what
//    it captured so far (a write to video memory mid-frame: gba_video_write's
//    drain, map loads do it), which would otherwise wait for line 159 forever
//    (run 46: a deadlock, then the watchdog). The rest of that frame may then
//    come late (counted as tears).
// The first such write commits: the next picture edge shows the new frame
// even if its last rows aren't drawn yet (core1 finishes them ahead of the
// scanout). So the first write waits until there is time for the rest
// before the scanout reaches them (gba_pool_in_time: core1's measured time
// a row); none in time: the frame is shown a 3rd time (a repeat), as before.
// A line that would show a row not drawn yet shows the last drawn one again
// instead (counted as a tear) -- never the band's old content, which is the
// previous picture's top (run 51: "sprites from other places" at the bottom).
// A band is a multiple of 3 rows: the area scale reads rows in threes
// (gba_scale_area_line), and a band's last group ends at picture line
// 12 (j+1) for band j.
//
// 162 spare rows (run 49): the frame's rows 0-161 -- the rows above line 0,
// drawn right after it, and the real lines down to 161 - above -- go in
// spare bands, drawn the moment their line is captured. Rows 162-215 (a tall
// frame's last real lines and the rows below) take the front's top bands:
// drawn once line 159 is in, in order, read last by the scanout (row 162 at
// picture line 216, ~5 ms after the picture starts). Run 51 had the rows
// above in the front's bands too, drawn after line 159 but read FIRST: they
// tore whenever core1 came late. A plain frame's 160 rows are all in spare
// bands. Bands of 9 rows (4,320 B) so the 378 rows pack into the heap's
// holes: with 27-row bands the 14th found no 13 KB hole (run 48). Fewer
// bands if SRAM is short: fewer spare rows, and the escape (c0_wait_cap)
// keeps it correct; core0 keeps frames plain if the rows above wouldn't fit
// in the spare bands (gba_core.h).
#define GBA_FB_BAND     9u
#define GBA_FB_H        216u
#define GBA_FB_BANDS    (GBA_FB_H / GBA_FB_BAND)   // 24
#define GBA_POOL_MAX    (GBA_FB_BANDS + 162u / GBA_FB_BAND)   // 42: 162 spare rows
#define GBA_POOL_MARGIN 8     // picture lines past a band before it is written: the other core may still be filling one
#ifndef GBA_TALL_VIEW
#define GBA_TALL_VIEW   1     // (settings.h) 0: every frame the GBA's 160 lines, letterboxed
#endif
#define GBA_PIC_PLAIN   GBA_SCALE_OUT_H                    // 213 lines: a 160-row frame
#define GBA_PIC_TALL    (GBA_FB_H * 4u / 3u)               // 288 lines: a 216-row frame
#define GBA_LATE_NONE   0xFFu                              // gba_vid_t.late_j: a spare band
// The commit's time check (gba_pool_in_time): the panel's line time (351
// lines a refresh at 119.46 Hz), core1's time a row before any is measured,
// and the margin over the measured time for what else core1 does meanwhile.
#define GBA_PANEL_LINES 351u
#define GBA_SCAN_LINES  320u   // ...of which scanvideo generates these
#define GBA_LINE_NS     23850u
#define GBA_ROW_US0     60u
#define GBA_ROW_US_MAX  250u   // a frame's average a row counts for at most this (a stall in one frame: not the next ten)
#ifndef GBA_POOL_TIME_CHECK
#define GBA_POOL_TIME_CHECK 1  // 0: commit as soon as the bands allow (video_sim compares)
#endif
// The ambient bars (the user's, 2026-11-28): a letterboxed picture's bars
// show its top and bottom edges blurred, dimmed and fading out -- a soft spill
// of light instead of a hard edge to black -- and when a tall picture follows
// a letterboxed one, they slide off (up and down) over it. An edge whose
// line (0 or 159) is one colour -- a backdrop, as the main menu's -- is
// continued in that colour, undimmed: the picture just goes on (run 52). "One
// colour": 7/8 of the line or more (the Pokedex's bobbing arrows don't count),
// and steadily: solid after GBA_SOLID_ON such frames in a row, back to the
// blur after GBA_SOLID_OFF frames without, each change a cross-fade over 16
// frames (run 52 switched on every frame's exact test: the Pokedex arrows and
// the intro's sky flipped the bars between blur and fill, the user's report).
// Both bars or neither (the user, after run 53: one solid and one blurred
// looked wrong): solid only while BOTH edge lines are one colour. With the
// 10:9 View off, never solid: the blur only (the user, 2026-12-01).
#define GBA_AMB_N       40u   // colour columns across (6 source pixels, 8 panel pixels each)
#define GBA_AMB_ROWS    9u    // picture rows each edge's colours are averaged from...
#define GBA_AMB_STEP    4u    // ...every 4th: 3 of them (core1, between scanlines)
#define GBA_SOLID_COVER 210u  // pixels of 240 one colour for an edge line to count as one colour
#define GBA_SOLID_ON    8     // frames in a row one colour before a bar turns solid...
#define GBA_SOLID_OFF   30    // ...and without, before it goes back to the blur
#define GBA_BAR_H       37    // a letterboxed picture's bars: (288 - 213) / 2, the bottom one a line more
#define GBA_REVEAL_N    30u   // refreshes the bars take to slide off a tall picture (~250 ms)
// The overworld zoom (the in-game menu's Zoom, the user's, 2026-12-01): a tall
// picture shown larger, the player in the middle -- 1.5x (213x192 GBA pixels
// across the window: area-scaled, a b -> a, (a+b)/2, b both ways, so nothing
// shimmers in motion, as the plain 4:3) or 2x (160x144, every pixel 2x2).
// Tall frames only (10:9 View on), and none while a window is up (core0,
// gba_core.h: gba_em_window_up -- message boxes and the Start menu reach the
// screen's edges), back in GBA_ZOOM_SETTLE frames after the last one shut.
// The scale eases there each refresh (out faster than in), nearest-neighbour
// on the way. Held as zd = how far below the plain scale's 0.75 source pixels
// an output pixel the scale is (16.16; 0 = none, so the zeroed slice starts
// unzoomed). The rows a zoomed picture reads are a band-safe subset of the
// plain picture's timing: row 90 sits at window line 120 at every scale, rows
// below it are read no earlier and rows above it no later than at 4:3, so the
// pool's checks (gba_pool_in_time, the front's top bands) hold unchanged.
#define GBA_ZS0         0xC000u   // the plain scale: 3 source pixels to 4
#define GBA_ZD_15       0x1555u   // 1.5x: 2/3 -- the area path (exactly this)
#define GBA_ZD_2        0x4000u   // 2x: 1/2
#define GBA_Z15_X0      14u       // 1.5x's first source column (word aligned; 13.33 centred)
#define GBA_Z15_Y0      10u       // ...and row (zd * 120, rounded)
#define GBA_ZOOM_SETTLE 90        // frames with no window up before the zoom goes (back) in: 1.5 s
// (the user, on HW: leaving a building zoomed in, then out for the town's
// name popup ~30 frames after the map is back (host log, GBA_HOST_WIN), then
// in again. 90 also holds it out between one message box and the next.)
// The ease's first source row and column (16.16): row 90 / column 120 stay
// put (above); the columns piecewise so that 1.5x lands on the area path's
// column 14 exactly (13.33 centred: the ease ended 2/3 px off and the
// picture jumped left when the area path took over, the user's report), then
// on to 2x's 40. +1/256 against flooring 9.9997 down a row at 1.5x.
#define GBA_ZOOM_Y0(zd) ((uint32_t)(zd) * 120u + 0x100u)
#define GBA_ZOOM_X0(zd) ((zd) <= GBA_ZD_15 ? (uint32_t)(zd) * 168u + 0x100u \
                                           : (14u << 16) + ((uint32_t)(zd) - GBA_ZD_15) * 156u + 0x100u)
_Static_assert(GBA_PIC_TALL == FB_WIN_H, "a tall frame fills the game window");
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
	// Each frame's extent (its line 0's capture): rows above line 0 (a
	// multiple of 9: no band holds both), and its picture in the game window
	uint8_t above[2];                         // -tall_top
	uint16_t pic_h[2], pic_off[2];            // picture lines, first line: 288, 0 (216 rows) or 213, 37 (160)
	uint8_t late_j[GBA_FB_BANDS];             // the frame being drawn: band k reuses the front's band late_j[k] (else GBA_LATE_NONE)
	uint8_t draw_above;                       // ...and its rows above line 0
	uint8_t draw_slot;                        // ...and its slot (the back, until a late flip makes it the front)
	// The ambient bars: each frame's edge colours (RGB565: top, bottom), from
	// its GBA lines 0-8 and 151-159 (gba_video_ambient), and their means
	uint16_t amb[2][2][GBA_AMB_N], amb_mean[2][2];
	uint16_t amb_solid[2][2];                 // ...the solid bar's colour, and how solid (0 blur .. 16 solid)
	uint8_t amb_w[2][2];
	// the bars' history across frames (not per slot): frames in a row with both
	// edge lines one colour (+) or not (-), the weight they head for and where
	// it is, each edge's last colour
	int8_t sol_run;
	uint8_t sol_target, sol_w;
	uint16_t sol_col[2];
	uint8_t reveal;                           // refreshes left of a reveal (the bars sliding off a tall picture)
	uint8_t rev_h;                            // this refresh's reveal bar height (lines, each end)
	// the overworld zoom: what core0 asks for (each frame), its frames with
	// no window up, and this refresh's scale (under lock, at its first line)
	volatile uint8_t zoom_want;               // 0 none, 1 1.5x, 2 2x
	uint8_t zoom_clear;
	uint16_t zd;                              // GBA_ZS0 - source pixels an output pixel (16.16): 0 none
	uint32_t zx0;                             // the first source column (16.16; nearest only: GBA_ZOOM_X0)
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
	volatile int16_t scan_oy;                 // the front's picture line the scanout took last (in_pic; -1: none yet)
	volatile uint16_t rows_done;              // rows of the frame being drawn so far (from row 162 on: its rows 0 .. rows_done-1)
	volatile uint32_t c0_wait_cap;            // cap_seq core0 waits on core1 to draw up to (gba_video_c0_wait)
	uint16_t row_us;                          // core1's time a row (rows above / below, gba_video_rows), smoothed
	uint16_t rows_n;                          // ...this frame's: rows timed, and their us
	uint32_t rows_us;
	uint16_t prev_line;                       // the last line taken (0xFFFF: none since core1 came in)
	uint16_t crt_seg;                         // the BFI / phosphor phase the last line was in
	volatile uint32_t tint;                   // wash-out + night warmth for the conversion, 0 = none (gba_video_tint)
	// For the reports
	volatile uint32_t flips;                  // frames put on screen
	volatile uint32_t repeats;                // pictures that showed a frame a 3rd+ time (it was late)
	volatile uint32_t late_flips;             // frames shown before their last rows were drawn (on_front)
	volatile uint32_t tears;                  // picture lines that read a row not drawn yet
	volatile uint32_t missed;                 // scanlines nobody filled in time (scanvideo skipped them: shown red)
	volatile uint32_t fill_max[2];            // each core's longest fill of one line, taken to handed back (GBA_PROFILE, cycles):
	                                          // one over the buffers' ~170 us shows red with no gap in the numbers
	// core1's longest stretch between tries at a scanline (GBA_PROFILE, its
	// own cycles), and what it was doing: past ~170 us the buffers run dry
	uint32_t c1_last;
	volatile uint32_t c1_gap;
	uint8_t c1_phase, c1_seen;                // GBA_C1_*: the part core1's loop is in, and the parts since its last try (bits)
	volatile uint8_t c1_gap_seen;             // ...the longest stretch's parts
	volatile uint32_t core1_cyc;              // core1 cycles drawing lines (GBA_PROFILE, its own DWT)
	volatile uint32_t conv_cyc;               // core1 cycles turning drawn rows into RGB565
	// scanout cycles: core1's inside / outside drawing a line, and core0's
	volatile uint32_t scan_cyc_in, scan_cyc_out, scan_cyc_c0;
} gba_vid_t;
static gba_vid_t gba_vid GBA_BSS(gba_vid);
// gba_vid_t.c1_phase: the part of gba_video_core1's loop core1 is in (the
// report's letters, gba_core.h: L loop, R a row, B frame begin, A ambient,
// a rows above, b rows below, D frame done)
enum { GBA_C1_LOOP, GBA_C1_ROW, GBA_C1_BEGIN, GBA_C1_AMBIENT, GBA_C1_ABOVE, GBA_C1_BELOW, GBA_C1_DONE };
#if GBA_PROFILE
#define GBA_C1_PHASE(v, p) ((v)->c1_phase = (uint8_t)(p), (v)->c1_seen |= (uint8_t)(1u << (p)))
#else
#define GBA_C1_PHASE(v, p) ((void)0)
#endif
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

// A frame slot's picture: 216 rows fill the game window, 160 are letterboxed
static inline __attribute__((always_inline)) void gba_pool_geom(gba_vid_t *v, int f, uint32_t above, uint32_t rows)
{
	v->above[f] = (uint8_t)above;
	v->pic_h[f] = (uint16_t)(rows == GBA_FB_H ? GBA_PIC_TALL : GBA_PIC_PLAIN);
	v->pic_off[f] = (uint16_t)((FB_WIN_H - v->pic_h[f]) / 2u);
}

// The frame about to be drawn (its line 0's capture, ln0: its extent): into
// the back slot, the bands the front doesn't hold -- the ones the back slot
// had first, in order, so right after a flip the new frame's top lands where
// the old front's middle was, far from the lines a slow scanline may still be
// reading -- for its top rows (rows above line 0, then real lines); the
// front's bands, top first (the order the scanout frees them), for the rest:
// the last real lines and the rows below, in the order they are drawn. The
// row table follows; the PPU's row 0 is line 0's. core1, or core0 while
// core1 is away. SRAM (the code slice), as everything core1 runs here: runs
// 50-54 had this and the other once-a-frame helpers in flash for the slice's
// budget, and at a map load -- core0 streaming flash and PSRAM -- every
// cold line of them cost core1 microseconds with no scanline fed, past the 8
// buffers: the red lines (docs/gba-emerald.md, run 55). Room: core0's
// once-a-frame functions went to flash instead.
static void __attribute__((noinline, noclone, optimize("Os"))) GBA_HOT(gba_pool_frame_begin)(gba_vid_t *v, gba_t *g, const gba_ppu_line_t *ln0)
{
	const int f = v->front, b = f ^ 1;
	const uint8_t *const fr = v->fb[f];
	uint8_t *const nb = v->fb[b];
	const uint32_t spare = v->spare, above = (uint32_t)-ln0->tall_top;
	uint8_t freeb[GBA_FB_BANDS];
	uint64_t used = 0;
	uint32_t n = 0;
	GBA_VIDEO_SIM_COST(15);
#pragma GCC unroll 1
	for (uint32_t k = 0; k < GBA_FB_BANDS; k++) used |= 1ull << fr[k];
	// the back slot's own bands the front doesn't hold, in order
#pragma GCC unroll 1
	for (uint32_t k = 0; k < GBA_FB_BANDS && n < spare; k++) {
		const uint32_t i = nb[k];
		if (!(used >> i & 1u)) {
			freeb[n++] = (uint8_t)i;
			used |= 1ull << i;
		}
	}
	// (only if the slots ever disagree: any band neither holds)
#pragma GCC unroll 1
	for (uint32_t i = 0; i < v->nbands && n < spare; i++) {
		if (!(used >> i & 1u)) {
			freeb[n++] = (uint8_t)i;
			used |= 1ull << i;
		}
	}
	// the frame's top rows in the spare bands, the rest in the front's
#pragma GCC unroll 1
	for (uint32_t k = 0; k < GBA_FB_BANDS; k++) {
		if (k < n) {
			nb[k] = freeb[k];
			v->late_j[k] = GBA_LATE_NONE;
		} else {
			nb[k] = fr[k - n];
			v->late_j[k] = (uint8_t)(k - n);
		}
	}
	gba_pool_rows(v, b);
	gba_pool_geom(v, b, above, (uint32_t)(ln0->tall_bot - ln0->tall_top));
	v->draw_above = (uint8_t)above;
	v->draw_slot = (uint8_t)b;
	v->rows_done = 0;
	g->frame_rows = v->rows[b] + above;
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
	gba_pool_geom(v, 0, 0, GBA_H);
	gba_pool_geom(v, 1, 0, GBA_H);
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

static void gba_scanout_service(void);

// The colour covering GBA_SOLID_COVER of a line or more, tried at 5 places
// across it (0, 60, 120, 180, 239: worked out, not a table -- a const table
// is flash, and core1 runs this); false if none does. In the slice by name:
// ambient's -Os made GCC take it out of line, into flash.
static bool __attribute__((noinline, noclone, optimize("Os"))) GBA_HOT(gba_video_solid_col)(const uint16_t *row, uint32_t *col)
{
	GBA_VIDEO_SIM_COST(10);
	for (uint32_t i = 0; i < 5u; i++) {
		const uint16_t c = row[i < 4u ? i * 60u : GBA_W - 1u];
		uint32_t n = 0;
		for (uint32_t x = 0; x < GBA_W; x++) n += row[x] == c;
		if (n >= GBA_SOLID_COVER) {
			*col = c;
			return true;
		}
	}
	return false;
}

// Frame f's edge colours for the ambient bars: GBA lines 0, 4, 8 and 151,
// 155, 159 (whatever the frame's extent), averaged down each column of 6
// pixels, then blurred 1-2-1 across; and how solid each bar is (above: line
// 0 / 159 one colour, steadily). Once a frame, after line 159 is drawn (core1
// or core0; SRAM). The rows are RGB565 by then. The scanout is fed between
// the rows: run 51 averaged all 18 rows in one go, in flash, ~150 us or more
// with core0 thrashing the XIP cache -- past the 8 scanline buffers' ~190 us,
// so scanvideo showed its missing-line colour (the red flashes).
static void __attribute__((noinline, optimize("Os"))) GBA_HOT(gba_video_ambient)(gba_vid_t *v, int f)
{
	for (int e = 0; e < 2; e++) {
		uint32_t r[GBA_AMB_N], gg[GBA_AMB_N], b[GBA_AMB_N];
		// zeroed by hand: "= { 0 }" is a call to memset, which is in flash
#pragma GCC unroll 1
		for (uint32_t k = 0; k < GBA_AMB_N; k++) {
			r[k] = gg[k] = b[k] = 0;
			__asm__ volatile("" ::: "memory");
		}
		const uint32_t y0 = v->above[f] + (e ? GBA_H - GBA_AMB_ROWS : 0u);
		uint32_t x;
		if (e == 0) {   // both edge lines first (line 0, line 159): the bars go solid together or not at all
			uint32_t c0 = 0, c1 = 0;
			const bool both = gba_video_solid_col(v->rows[f][y0], &c0) &&
			                  gba_video_solid_col(v->rows[f][y0 + GBA_H - 1u], &c1);
			int run = v->sol_run;
			run = both ? (run > 0 ? run + 1 : 1) : (run < 0 ? run - 1 : -1);
			if (run > 100) run = 100;
			if (run < -100) run = -100;
			v->sol_run = (int8_t)run;
			if (run >= GBA_SOLID_ON) v->sol_target = 16;
			else if (run <= -GBA_SOLID_OFF) v->sol_target = 0;
			if (both) {
				v->sol_col[0] = (uint16_t)c0;
				v->sol_col[1] = (uint16_t)c1;
			}
			uint32_t w = v->sol_w;
			w = w < v->sol_target ? w + 1u : (w > v->sol_target ? w - 1u : w);
			// 10:9 View off: the blur only, never a solid bar (the user,
			// 2026-12-01) -- and at once, no fade out of one left from the
			// 10:9 View the menu just turned off
			if (!(GBA_TALL_VIEW && g_gba_tall_view)) {
				v->sol_target = 0;
				w = 0;
			}
			v->sol_w = (uint8_t)w;
			v->amb_w[f][0] = v->amb_w[f][1] = (uint8_t)w;
			v->amb_solid[f][0] = v->sol_col[0];
			v->amb_solid[f][1] = v->sol_col[1];
		}
		for (uint32_t y = y0; y < y0 + GBA_AMB_ROWS; y += GBA_AMB_STEP) {
			const uint16_t *row = v->rows[f][y];
			for (x = 0; x < GBA_W; x++) {
				const uint32_t c = row[x], k = x / (GBA_W / GBA_AMB_N);
				r[k] += c >> 11;
				gg[k] += (c >> 5) & 63u;
				b[k] += c & 31u;
			}
			GBA_VIDEO_SIM_COST(10);
			gba_scanout_service();   // (core0, core1 away: nothing to feed, returns at once)
		}
		const uint32_t n = ((GBA_AMB_ROWS + GBA_AMB_STEP - 1u) / GBA_AMB_STEP) * (GBA_W / GBA_AMB_N);
		uint32_t mr = 0, mg = 0, mb = 0;
		for (uint32_t k = 0; k < GBA_AMB_N; k++) {
			const uint32_t a = k ? k - 1 : 0, z = k + 1 < GBA_AMB_N ? k + 1 : k;
			const uint32_t cr = (r[a] + 2 * r[k] + r[z]) / (4 * n), cg = (gg[a] + 2 * gg[k] + gg[z]) / (4 * n),
			               cb = (b[a] + 2 * b[k] + b[z]) / (4 * n);
			v->amb[f][e][k] = (uint16_t)(cr << 11 | cg << 5 | cb);
			mr += cr;
			mg += cg;
			mb += cb;
		}
		v->amb_mean[f][e] = (uint16_t)((mr / GBA_AMB_N) << 11 | (mg / GBA_AMB_N) << 5 | (mb / GBA_AMB_N));
	}
}

// One ambient bar line, dist lines from the picture's edge (1 = next to it):
// the edge's colours drift to their mean (blurrier) and dim, quadratically,
// farther out; spread across 320 pixels by linear steps between columns; then
// w/16 of the way to the solid colour (a bar turning solid or back). Packed:
// ms = mean | solid << 16, dw = dist | w << 8. RGB565 kept "spread" (green in
// the top half) so a word holds a pixel with 5 spare bits over each field, as
// gba_video_dim does.
static void __attribute__((noinline, noclone)) GBA_HOT(gba_video_bar)(uint32_t *d, const uint16_t *prof, uint32_t ms2,
                                                                      uint32_t dw)
{
	const uint32_t m = 0x07E0F81Fu, dist = dw & 0xFFu, dd = dist < 40u ? dist : 40u, w2 = (dw >> 8) * 2u;
	const uint32_t t = dd * 32u / 40u, k = 2u + 16u * (40u - dd) * (40u - dd) / 1600u;   // drift to the mean, brightness (/32)
	const uint32_t mean = ms2 & 0xFFFFu, sol = ms2 >> 16;
	const uint32_t ms = (mean | mean << 16) & m, ss = (sol | sol << 16) & m;   // (spread)
	uint32_t col[GBA_AMB_N + 1];
#pragma GCC unroll 1
	for (uint32_t c = 0; c < GBA_AMB_N; c++) {
		const uint32_t ps = ((uint32_t)prof[c] | (uint32_t)prof[c] << 16) & m;
		const uint32_t mix = ((ps * (32u - t) + ms * t) >> 5) & m;
		const uint32_t dim = ((mix * k) >> 5) & m;
		col[c] = ((dim * (32u - w2) + ss * w2) >> 5) & m;
	}
	col[GBA_AMB_N] = col[GBA_AMB_N - 1];
#pragma GCC unroll 1
	for (uint32_t c = 0; c < GBA_AMB_N; c++) {
		const uint32_t a = col[c], b = col[c + 1];
#pragma GCC unroll 1
		for (uint32_t j = 0; j < 8u; j += 2) {
			uint32_t p0 = ((a * (8u - j) + b * j) >> 3) & m, p1 = ((a * (7u - j) + b * (j + 1u)) >> 3) & m;
			p0 = (p0 | p0 >> 16) & 0xFFFFu;
			p1 = (p1 | p1 >> 16) & 0xFFFFu;
			*d++ = p0 | p1 << 16;
		}
	}
}

// ---------------------------------------------------------------- the scanout
// The flip and the picture's edges: always under the lock.
static inline __attribute__((always_inline)) void gba_flip(gba_vid_t *v)
{
	v->front ^= 1;
	if (v->pic_h[v->front] == GBA_PIC_TALL && v->pic_h[v->front ^ 1] != GBA_PIC_TALL) {
		v->reveal = GBA_REVEAL_N;   // the bars slide off it (gba_scanout_line)
		v->rev_h = GBA_BAR_H + 1;
	}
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
	if (begin) v->scan_oy = -1;   // (the front's lines from here on: a flip may change its geometry)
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

// A zoomed picture line (the overworld zoom, above) from RGB565 rows p and q.
// x = 0: 1.5x's area scale -- p and q averaged (the same row twice: itself),
// then from column GBA_Z15_X0 every 2 pixels a b -> a, (a+b)/2, b, two pixels
// a word (the RGB565 average: (a & b) + ((a ^ b) & ~each field's low bit) / 2).
// Else nearest from row p, source column x and step zs (16.16): 2x, and the
// ease between scales.
static void __attribute__((noinline, optimize("Os"))) GBA_HOT(gba_video_zoom_line)(uint32_t *d, const uint16_t *p, const uint16_t *q,
                                                                   uint32_t x, uint32_t zs)
{
	if (!x) {
		uint32_t mk = 0xF7DEF7DEu;
		GBA_SCALE_REG(mk);
		const uint32_t *s = (const uint32_t *)(p + GBA_Z15_X0), *t = (const uint32_t *)(q + GBA_Z15_X0);
#define GBA_AVG(a, b) (((a) & (b)) + ((((a) ^ (b)) & mk) >> 1))
		for (uint32_t *end = d + 159; d < end; d += 3, s += 2, t += 2) {   // 53 x (4 -> 6): 318 pixels
			const uint32_t w0 = GBA_AVG(s[0], t[0]), w1 = GBA_AVG(s[1], t[1]);
			const uint32_t ac = gba_scale_lo_lo(w0, w1), bd = gba_scale_hi_hi(w0, w1), m = GBA_AVG(ac, bd);
			d[0] = gba_scale_lo_lo(w0, m);         // a ab
			d[1] = gba_scale_lo_lo(w0 >> 16, w1);  // b c
			d[2] = gba_scale_hi_hi(m, w1);         // cd d
		}
		const uint32_t w = GBA_AVG(*s, *t);   // the last 2: e ef
		*d = gba_scale_lo_lo(w, GBA_AVG(w, w >> 16));
#undef GBA_AVG
		return;
	}
#pragma GCC unroll 1
	for (uint32_t *end = d + GBA_SCALE_OUT_W / 2; d < end; d++) {
		const uint32_t a = p[x >> 16];
		x += zs;
		const uint32_t b = p[x >> 16];
		x += zs;
		*d = a | b << 16;
	}
}

// This refresh's zoom (its first line, under the lock): toward what core0
// asks for while the front is tall -- out in ~10 refreshes, in in ~25 -- and
// at once to none on a plain one. -Os, out of line: the code slice.
static void __attribute__((noinline, noclone, optimize("Os"))) GBA_HOT(gba_zoom_refresh)(gba_vid_t *v)
{
	const uint32_t w = v->zoom_want;
	const bool tall = v->pic_h[v->front] == GBA_PIC_TALL;
	const int32_t t = !tall ? 0 : w == 2u ? (int32_t)GBA_ZD_2 : w ? (int32_t)GBA_ZD_15 : 0;
	int32_t zd = v->zd;
	const int32_t dz = t - zd;
	if (!tall || (dz > -0x40 && dz < 0x40)) zd = t;
	else zd += dz > 0 ? dz / 6 : dz / 3;
	v->zd = (uint16_t)zd;
	v->zx0 = GBA_ZOOM_X0(zd);
}

// A zoomed picture line oy's rows, r[0] and r[1] (under the lock), and its
// first source column (the return; 0: 1.5x's area path). The front still
// being drawn (a late flip): the last drawn row for one not drawn yet, as
// the plain picture does (a tear).
static uint32_t __attribute__((noinline, noclone, optimize("Os"))) GBA_HOT(gba_zoom_rows)(gba_vid_t *v, uint32_t oy,
                                                                                          uint32_t *r)
{
	const uint32_t zd = v->zd, g3 = oy / 3u, k = oy - g3 * 3u, rd = v->rows_done;
	uint32_t x = 0;
	if (zd == GBA_ZD_15) {
		r[0] = GBA_Z15_Y0 + 2u * g3 + (k == 2u);
		r[1] = GBA_Z15_Y0 + 2u * g3 + (k != 0u);
	} else {
		r[0] = r[1] = (GBA_ZOOM_Y0(zd) + oy * (GBA_ZS0 - zd)) >> 16;
		x = v->zx0;
	}
	if (v->on_front && r[1] >= rd) {
		v->tears++;
		r[0] = r[1] = rd ? rd - 1u : 0u;
	}
	return x;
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
	// scanvideo hands out the line the panel needs next: a gap in the numbers
	// is lines it showed red (its missing-line colour)
	if (v->prev_line != 0xFFFFu) v->missed += (line > v->prev_line ? line : line + GBA_SCAN_LINES) - v->prev_line - 1u;
	if (line < v->prev_line) {   // a new refresh
		if (v->in_pic) gba_pic_edge(v, false);   // the picture's end was skipped (late lines)
		if (v->reveal) {   // the reveal's bars this refresh: easing out, (left / N)^2 of a bar
			v->reveal--;
			v->rev_h = (uint8_t)((GBA_BAR_H + 1u) * v->reveal * v->reveal / (GBA_REVEAL_N * GBA_REVEAL_N));
		}
		crt_refresh_begin(CRT_DIM_MASK_GAIN);
		v->crt_seg = 0xFFFFu;
		gba_zoom_refresh(v);
	}
	v->prev_line = (uint16_t)line;
	// BFI / phosphor: at each phase this refresh enters (a late line can skip
	// the phase's first one)
	const uint32_t seg = line / BFI_SCANLINES_PER_TOGGLE;
	if (seg != v->crt_seg) {
		v->crt_seg = (uint16_t)seg;
		if (crt) crt_strobe(seg * BFI_SCANLINES_PER_TOGGLE, CRT_DIM_MASK_GAIN);
	}
	// the game window's line, and the front's picture line (its own geometry:
	// a 160-row frame letterboxed, a 216-row one the whole window)
	const int32_t wy = (int32_t)line - (int32_t)(g_top_padding + 1);
	int front = v->front;
	int32_t oy = wy - v->pic_off[front];
	bool pic = oy >= 0 && oy < v->pic_h[front];
	uint32_t sg = 0, sk = 0;   // the picture line's group of 3 rows, and its line in the group (gba_scale_area_line)
	uint32_t zd = 0, zr[2] = { 0, 0 }, zx = 0;   // zoomed (zd != 0): its rows, and its first column (0: 1.5x's area path)
	if (pic) {
		if (!v->in_pic) {
			gba_pic_edge(v, true);
			front = v->front;   // (a flip: the new front's picture, from this line on)
			oy = wy - v->pic_off[front];
			pic = oy >= 0 && oy < v->pic_h[front];
		}
		if (pic) {
			v->scan_oy = (int16_t)oy;
			sg = (uint32_t)oy >> 2;
			sk = (uint32_t)oy;
			// the front still being drawn (a late flip; rows are drawn in
			// order from row 162 on): line 4g+k reads rows 3g .. 3g+min(k, 2)
			// (gba_scale_area_line). One not drawn yet holds the previous
			// picture's top: show the last whole group's bottom row again
			const uint32_t r = sg * 3u + ((oy & 3) == 3 ? 2u : (uint32_t)(oy & 3)), rd = v->rows_done;
			if (v->zd && v->pic_h[front] == GBA_PIC_TALL) {   // zoomed: its own rows
				zd = v->zd;
				zx = gba_zoom_rows(v, (uint32_t)oy, zr);
			} else if (v->on_front && r >= rd) {
				v->tears++;
				sg = rd >= 3u ? rd / 3u - 1u : 0u;
				sk = 3u;
			}
		}
	} else if (oy >= v->pic_h[front] && v->in_pic) {
		gba_pic_edge(v, false);
	}
	// The ambient bars: in the game window, outside a letterboxed picture, or
	// over a tall one's edges while it is being revealed. bar_d: lines from
	// the picture's edge (0: no bar); bar_e: 0 top, 1 bottom.
	uint32_t bar_d = 0, bar_e = 0;
	if (wy >= 0 && wy < (int32_t)FB_WIN_H) {
		if (!pic) {
			bar_e = oy >= 0;
			bar_d = (uint32_t)(bar_e ? oy - (int32_t)v->pic_h[front] + 1 : -oy);
		} else if (v->rev_h && v->pic_h[front] == GBA_PIC_TALL) {
			if (wy < v->rev_h) {
				bar_d = (uint32_t)(v->rev_h - wy);
			} else if (wy >= (int32_t)FB_WIN_H - v->rev_h) {
				bar_e = 1;
				bar_d = (uint32_t)(wy - ((int32_t)FB_WIN_H - v->rev_h) + 1);
			}
		}
	}
	// what this line shows, fixed before the lock goes: a flip after it
	// hands the old front to the PPU, which starts at row 0 while this line
	// reads its own row (~10 us; the PPU reaches row 159 ~9 ms later)
	spin_unlock(lock, save);
#if GBA_PROFILE
	const uint32_t f0 = GBA_PROF_REG(PPB_BASE + M33_DWT_CYCCNT_OFFSET);
#endif

	uint32_t *d = (uint32_t *)raw_scanline_prepare(b, VGA_MODE.width);   // 320 pixels
	uint32_t z = 0;   // a plain line's colour: black, or a solid bar's
	const uint32_t bw = v->amb_w[front][bar_e], solid = v->amb_solid[front][bar_e];
	if (bar_d && bw >= 16u) {
		z = solid * 0x10001u;
		bar_d = 0;
		pic = false;   // (a reveal over a solid edge: the bar, as the letterbox had it)
	}
	if (bar_d) {
		gba_video_bar(d, v->amb[front][bar_e], v->amb_mean[front][bar_e] | solid << 16, bar_d | bw << 8);
	} else if (pic) {
		if (zd) GBA_VIDEO_ZOOM_LINE(d, v->rows[front][zr[0]], v->rows[front][zr[1]], zx, GBA_ZS0 - zd);
		else gba_scale_area_line(d, v->rows[front][sg * 3u], sk);
		if (SMS_SCANLINE_DIM_PCT > 0 && crt && (oy & 1) && (crt_mode == CRT_SCANLINES || crt_mode == CRT_BOTH))
			gba_video_dim(d);
	} else {
		// with a value GCC can't see: a plain zero loop became a call to
		// memset, which is in flash -- and this runs on core1 mid-scanout
		GBA_SCALE_REG(z);
		for (int i = 0; i < 160; i++) d[i] = z;
	}
#if GBA_PROFILE
	{   // this line's fill, its IRQs included (each core's own counter)
		const uint32_t ft = GBA_PROF_REG(PPB_BASE + M33_DWT_CYCCNT_OFFSET) - f0, c = get_core_num();
		if (ft > v->fill_max[c]) v->fill_max[c] = ft;
	}
#endif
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
	if (get_core_num() == 1) {   // core1's stretch since its last try (its IRQs included: they hold it up too)
		const uint32_t gap = t0 - v->c1_last;
		if (gap > v->c1_gap) {
			v->c1_gap = gap;
			v->c1_gap_seen = v->c1_seen;
		}
		v->c1_last = t0;
		v->c1_seen = (uint8_t)(1u << v->c1_phase);
	}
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

// Is there time to draw the rest of the frame being drawn (rows rows_done
// on) before the scanout reads them, if this write commits it -- i.e. if the
// next picture edge shows it? Lines from the scanout's place to where the new
// front's row rows_done is first read (picture line 4g + k for row 3g + k),
// against core1's measured time a row, a quarter more for what else it does
// meanwhile, and 16 lines. Before the lock (SRAM: core1, a few times a frame).
// A preference, never a wall: once the front has been shown a 3rd time (one
// repeat), yes regardless. Run 52 had no such limit: a few slow frames sent
// row_us past every window, no frame finished to bring it down, and core0
// waited at its next frame forever (the watchdog, leaving the Pokedex;
// tools/gba_host/video_sim "spike" reproduces it).
static bool __attribute__((noinline, noclone, optimize("Os"))) GBA_HOT(gba_pool_in_time)(const gba_vid_t *v)
{
	const int f = v->front, b = v->draw_slot;
	const uint32_t rows = v->pic_h[b] == GBA_PIC_TALL ? GBA_FB_H : GBA_H, rd = v->rows_done;
	const uint32_t l = v->prev_line;
	GBA_VIDEO_SIM_COST(1);
	if (!GBA_POOL_TIME_CHECK || v->passes >= 3u || rd >= rows || l >= GBA_PANEL_LINES) return true;
	const uint32_t top = g_top_padding + 1u;
	const uint32_t at = top + v->pic_off[b] + rd / 3u * 4u + rd % 3u;   // row rd's line in the new front's picture
	const uint32_t beg_f = top + v->pic_off[f], end_f = beg_f + v->pic_h[f];
	uint32_t when;   // where row rd is first read, in lines from this refresh's line 0
	if (!v->in_pic && l < beg_f)
		when = at;   // flips at this refresh's picture start
	else if (v->in_pic && top + v->pic_off[b] + v->pic_h[b] > end_f)
		when = at > end_f ? at : end_f;   // flips at this picture's end, and the taller new front goes on below it at once
	else
		when = GBA_PANEL_LINES + at;   // flips at this picture's end / the next start: read in the next refresh
	const uint32_t need_us = (rows - rd) * v->row_us * 5u / 4u + 16u * GBA_LINE_NS / 1000u;
	return (when - l) * GBA_LINE_NS / 1000u >= need_us;
}

// A row in band j of the front's, of the frame being drawn (below): once the
// scanout is done with it, and (in 1) every line of the frame is captured --
// the first such write commits (under the lock, so the next picture edge
// sees it), and only with time left for the rest (gba_pool_in_time); or (in
// 2) core0 waits for core1 to draw what it captured (c0_wait_cap): it must
// go on, time or not, or neither core moves (run 46). Only the rows that
// share the front's bands come here.
// The locked part (SRAM: spin_lock_blocking masks interrupts on this core,
// and core1 takes scanvideo's feed IRQ -- flash code here, a cache miss behind
// core0's flash/PSRAM traffic, held the feed up: runs 51-53's red and white
// lines). in_time: the time check's answer, worked out before the lock.
static bool __attribute__((noinline, noclone)) GBA_HOT(gba_pool_commit)(gba_vid_t *v, int32_t need, bool in_time)
{
	const uint32_t save = spin_lock_blocking(v->lock);
	// Already shown (a flip between the caller's on_front test and this lock):
	// write, but never commit -- the flip cleared committed, and setting it
	// again would hand it to the NEXT frame, flipped before any of its rows
	// were drawn (runs 46-52: the previous picture's top at the bottom;
	// found by tools/gba_host/video_sim)
	bool ok = v->on_front;
	if (!ok) {
		ok = (v->in_pic ? v->passes >= 1 && v->scan_oy >= need : v->passes >= 2) && (in_time || v->committed);
		if (ok) v->committed = true;
	}
	spin_unlock(v->lock, save);
	return ok;
}

static bool __attribute__((noinline, noclone, optimize("Os"))) GBA_HOT(gba_pool_shared_ok)(gba_vid_t *v, uint32_t j, uint32_t in)
{
	// the front's band j ends at its picture line (GBA_FB_BAND * 4/3) (j + 1)
	const int32_t need = (int32_t)((j + 1u) * (GBA_FB_BAND * 4u / 3u)) + GBA_POOL_MARGIN;
	GBA_VIDEO_SIM_COST(1);
	// the time check without the lock: the state may move on meanwhile, which
	// only makes the estimate a few lines off
	const bool t = in != 1u || v->committed || v->on_front || gba_pool_in_time(v);
	return gba_pool_commit(v, need, t);
}

// May frame row r of the frame being drawn be written now (the frames,
// above)? in: 0 = lines of it still to be captured, 1 = all captured, 2 =
// core0 waits for core1 (gba_pool_shared_ok). A spare band: always.
static inline __attribute__((always_inline)) bool gba_pool_may_write(gba_vid_t *v, uint32_t r, uint32_t in)
{
	const uint32_t j = v->late_j[r / GBA_FB_BAND];
	if (j == GBA_LATE_NONE || v->on_front) return true;
	return in && gba_pool_shared_ok(v, j, in);
}

// in (above) for capture seq done, line y: 1 once line 159 is captured, 2 if
// core0 waits for core1 to draw up to the last capture, else 0
static inline __attribute__((always_inline)) uint32_t gba_pool_in(const gba_vid_t *v, uint32_t done, uint32_t cap, uint32_t y)
{
	if (cap - done > GBA_H - 1u - y) return 1u;
	return __atomic_load_n(&v->c0_wait_cap, __ATOMIC_RELAXED) == cap ? 2u : 0u;
}

// Row r (a GBA line: below 0 or past 159 for a tall frame's extra rows) of
// the frame being drawn, from capture c (line r's own, or line 0's / 159's),
// RGB565 in place once drawn (gba_scale.h). core1.
static void __attribute__((noinline, noclone)) GBA_HOT(gba_video_draw)(gba_vid_t *v, gba_t *g, const gba_ppu_line_t *c, int r)
{
	uint32_t *const row = (uint32_t *)gba_frame_row(g, r);
#if GBA_PROFILE
	const uint32_t t0 = GBA_PROF_REG(PPB_BASE + M33_DWT_CYCCNT_OFFSET);
	v->in_draw = true;
#endif
	if (r == c->y) gba_ppu_draw_line(g, c);
	else gba_ppu_draw_extra(g, c, r);
#if GBA_PROFILE
	v->in_draw = false;
	const uint32_t t1 = GBA_PROF_REG(PPB_BASE + M33_DWT_CYCCNT_OFFSET);
	v->core1_cyc += t1 - t0;
	gba_video_to565(v, row);
	v->conv_cyc += GBA_PROF_REG(PPB_BASE + M33_DWT_CYCCNT_OFFSET) - t1;
#else
	gba_video_to565(v, row);
#endif
	v->rows_done++;
}

// A tall frame's rows r0 .. r1-1 outside the GBA's 160, from capture c
// (seq done): the rows above from line 0's, right after it; the rows below
// from line 159's, once it is in. Both before c is marked drawn, so core0
// can't change video memory under them yet (it can't capture past the ring,
// and a mid-frame write waits for core1: gba_video_c0_wait). core1: each row
// once gba_pool_may_write lets it (the rows above are in spare bands: at
// once); false = core1 must leave first (c then stays undrawn, for core0's
// gba_video_c0_step). Each row's time is summed for gba_pool_in_time.
static bool __attribute__((noinline, noclone, optimize("Os"))) GBA_HOT(gba_video_rows)(gba_vid_t *v, gba_t *g, const gba_ppu_line_t *c,
                                                                       uint32_t done, int r0, int r1)
{
	gba_ppu_defer_t *const d = v->defer;
	GBA_VIDEO_SIM_COST(1);
#pragma GCC unroll 1
	for (int r = r0; r < r1; r++) {
		for (;;) {
			const uint32_t cap = __atomic_load_n(&d->cap_seq, __ATOMIC_ACQUIRE);
			if (gba_pool_may_write(v, (uint32_t)(r + v->draw_above), gba_pool_in(v, done, cap, (uint32_t)c->y))) break;
			gba_scanout_service();
			if (fb_ext_stop()) return false;
		}
		const uint32_t t0 = time_us_32();
		gba_video_draw(v, g, c, r);
		v->rows_us += time_us_32() - t0;
		v->rows_n++;
	}
	return true;
}

// core0, with core1 away (nothing scanned out): straight through. Flash.
static void gba_video_rows_c0(gba_vid_t *v, gba_t *g, const gba_ppu_line_t *c, int r0, int r1)
{
	for (int r = r0; r < r1; r++) {
		gba_ppu_draw_extra(g, c, r);
		gba_video_to565(v, (uint32_t *)gba_frame_row(g, r));
		v->rows_done++;
	}
}

// gba_video_frame_done's locked part (SRAM: see gba_pool_commit)
static void __attribute__((noinline, noclone)) GBA_HOT(gba_frame_done_locked)(gba_vid_t *v)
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

// The frame being drawn is whole: shown at once if the scanout is between
// pictures and the front has had its passes; already shown (a late flip):
// nothing more. Its rows' time goes into core1's time a row (a frame with
// few rows timed -- a plain one -- leaves it).
static void __attribute__((noinline, noclone, optimize("Os"))) GBA_HOT(gba_video_frame_done)(gba_vid_t *v)
{
	GBA_VIDEO_SIM_COST(3);
	if (v->rows_n >= 8u) {
		uint32_t us = v->rows_us / v->rows_n;
		if (us > GBA_ROW_US_MAX) us = GBA_ROW_US_MAX;
		v->row_us = (uint16_t)((v->row_us * 3u + us + 3u) / 4u);
	}
	v->rows_us = v->rows_n = 0;
	gba_frame_done_locked(v);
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
#if GBA_PROFILE
	v->c1_last = GBA_PROF_REG(PPB_BASE + M33_DWT_CYCCNT_OFFSET);   // (the time away isn't a stretch)
	v->c1_seen = 0;
#endif
	__atomic_store_n(&v->live, true, __ATOMIC_RELEASE);   // core0 may fill lines from now on
	for (;;) {
		gba_scanout_service();
		GBA_C1_PHASE(v, GBA_C1_LOOP);
		// the next captured line (only this core advances done_seq); a new
		// frame only into a free buffer
		const uint32_t done = d->done_seq, cap = __atomic_load_n(&d->cap_seq, __ATOMIC_ACQUIRE);
		const bool idle = done == cap;
		if (fb_ext_stop() || (idle && __atomic_load_n(&show_gui, __ATOMIC_ACQUIRE))) break;
		if (idle) continue;
		const gba_ppu_line_t *const ln = &d->line[done % GBA_H];
		const uint32_t y = (uint32_t)ln->y;
		if (y == 0) {
			if (v->back_ready) continue;   // the last frame is still waiting for its turn on screen
			// (no flip can happen now: one needs a ready or committed frame,
			// and only the frame being drawn commits)
			GBA_C1_PHASE(v, GBA_C1_BEGIN);
			gba_pool_frame_begin(v, g, ln);
		}
		// a row in a band shared with the front: once the scanout is done with
		// it, and the frame's line 159 (159 - y captures on) is in -- or core0
		// waits for this line to be drawn (the frames, above)
		if (!gba_pool_may_write(v, y + v->draw_above, gba_pool_in(v, done, cap, y))) continue;
		GBA_C1_PHASE(v, GBA_C1_ROW);
		gba_video_draw(v, g, ln, (int)y);
		// a tall frame's rows above, from line 0's capture (spare bands: now),
		// and below, from line 159's (the front's bands: as the scanout frees
		// them); a line whose rows can't all be drawn is left undrawn
		if (y == 0 && ln->tall_top < 0) {
			GBA_C1_PHASE(v, GBA_C1_ABOVE);
			if (!gba_video_rows(v, g, ln, done, ln->tall_top, 0)) break;
		}
		if (y == GBA_H - 1) {
			GBA_C1_PHASE(v, GBA_C1_AMBIENT);
			gba_video_ambient(v, v->draw_slot);   // its bars' colours (once a frame)
			GBA_C1_PHASE(v, GBA_C1_BELOW);
			if (ln->tall_bot > GBA_H && !gba_video_rows(v, g, ln, done, GBA_H, ln->tall_bot)) break;
		}
		__atomic_store_n(&d->done_seq, done + 1, __ATOMIC_RELEASE);
		if (y == GBA_H - 1) {
			GBA_C1_PHASE(v, GBA_C1_DONE);
			gba_video_frame_done(v);
		}
	}
	__atomic_store_n(&v->live, false, __ATOMIC_RELEASE);
}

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
	const uint32_t y = (uint32_t)ln->y;
	if (y == 0) {
		v->back_ready = false;   // nobody shows it while core1 is away: the next one instead
		gba_pool_frame_begin(v, g, ln);
	}
	// Nothing is scanned out meanwhile, so any band may be written. One the
	// front shares makes this frame the next shown: core1's first picture
	// edge flips to it (passes 2), finished or not.
	const bool below = y == GBA_H - 1 && ln->tall_bot > GBA_H;
	const bool shared = v->late_j[(y + v->draw_above) / GBA_FB_BAND] != GBA_LATE_NONE || below;
	if (shared && !v->on_front) {
		v->committed = true;
		v->passes = 2;
	}
	gba_ppu_draw_line(g, ln);
	gba_video_to565(v, (uint32_t *)gba_frame_row(g, (int)y));
	v->rows_done++;
	if (y == 0 && ln->tall_top < 0) gba_video_rows_c0(v, g, ln, ln->tall_top, 0);   // (spare bands)
	if (y == GBA_H - 1) gba_video_ambient(v, v->draw_slot);
	if (below) gba_video_rows_c0(v, g, ln, GBA_H, ln->tall_bot);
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

// fb_ext's view: the newest WHOLE frame, RGB565 (screenshots, the picker
// backdrop: gpu.h fb_view_*, from core0) -- all of it: a tall frame (the
// overworld, 240x216) from its top row, a plain one with its bars (below).
// The two
// frames share bands: the one being drawn writes its last rows (162-215)
// over the shown one's top rows (gba_pool_frame_begin), so once it is past
// line 133 the shown frame's top 54 rows are the new one's bottom
// (screenshots of 2026-11-30: rows 0-53 = rows 162-215). With core1 away (the
// menu, or the screenshot parking it for the SD) core0 first draws what is
// left of a frame in progress, as at its own waits (gba_video_c0_wait); then
// the newest whole frame is the back one once it is finished, else the front.
static int gba_video_view_slot(void)
{
	gba_vid_t *const v = &gba_vid;
	if (v->defer && !__atomic_load_n(&v->live, __ATOMIC_ACQUIRE) &&
	    (__atomic_load_n(&sd_busy, __ATOMIC_ACQUIRE) || __atomic_load_n(&show_gui, __ATOMIC_ACQUIRE) ||
	     __atomic_load_n(&display_frozen, __ATOMIC_ACQUIRE)))
		while (v->defer->done_seq != __atomic_load_n(&v->defer->cap_seq, __ATOMIC_ACQUIRE)) gba_video_c0_step(v);
	return v->back_ready ? v->front ^ 1 : v->front;
}
// Plain frames are saved as the window showed them (10:9 View on): the 160
// rows between the ambient bars, 216 rows in all -- the window's 288 lines
// (bars 37 + picture 213 + 38) at the picture's 3 rows a 4 lines, so 28 +
// 160 + 28 -- each bar row the scanout's bar line at the row's middle line,
// 320 px taken down to 240. 10:9 View off: the game's own 160 rows.
#define GBA_VIEW_BARS ((GBA_FB_H - GBA_H) / 2u)   // 28
static int gba_video_view_h(void)
{
	const bool tall = gba_vid.pic_h[gba_video_view_slot()] == GBA_PIC_TALL;
	return tall || (GBA_TALL_VIEW && g_gba_tall_view) ? (int)GBA_FB_H : (int)GBA_H;
}
static void gba_video_view_row(int y, uint16_t *out)
{
	gba_vid_t *const v = &gba_vid;
	const int f = gba_video_view_slot();
	if (v->pic_h[f] == GBA_PIC_TALL) {
		memcpy(out, v->rows[f][y], GBA_W * sizeof(uint16_t));
		return;
	}
	const int bars = gba_video_view_h() == (int)GBA_FB_H ? (int)GBA_VIEW_BARS : 0, r = y - bars;
	if (r >= 0 && r < (int)GBA_H) {
		memcpy(out, v->rows[f][v->above[f] + r], GBA_W * sizeof(uint16_t));
		return;
	}
	// a bar row: what gba_scanout_line draws on the window line at its middle
	const int32_t oy = (int32_t)((y * 4 + 2) / 3) - (int32_t)v->pic_off[f];
	const uint32_t e = oy >= 0, dist = (uint32_t)(e ? oy - (int32_t)v->pic_h[f] + 1 : -oy);
	const uint32_t bw = v->amb_w[f][e], solid = v->amb_solid[f][e];
	if (bw >= 16u) {
		for (int x = 0; x < (int)GBA_W; x++) out[x] = (uint16_t)solid;
		return;
	}
	uint32_t line[160];   // (320 px)
	gba_video_bar(line, v->amb[f][e], v->amb_mean[f][e] | solid << 16, dist | bw << 8);
	const uint16_t *px = (const uint16_t *)line;
	for (int x = 0; x < (int)GBA_W; x++) out[x] = px[x * 4 / 3];
}

static const fb_ext_t gba_video_ext = {
	.core1_run = gba_video_core1,
	.view_row = gba_video_view_row,
	.w = GBA_W,
	.h = GBA_FB_H,
	.view_h = gba_video_view_h,
};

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
	v->reveal = v->rev_h = 0;
	memset(v->amb, 0, sizeof v->amb);   // (black bars)
	memset(v->amb_mean, 0, sizeof v->amb_mean);
	memset(v->amb_w, 0, sizeof v->amb_w);
	v->sol_run = 0;
	v->sol_target = v->sol_w = 0;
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
	v->row_us = GBA_ROW_US0;   // (measured from the first tall frames on)
	v->rows_us = v->rows_n = 0;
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

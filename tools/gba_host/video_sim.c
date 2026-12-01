/* tools/gba_host/video_sim: the GBA picture's two-core logic -- gba_video.h,
 * the device's own code, unchanged -- run on the host against a virtual clock.
 *
 *   video_sim [SCENARIO ...]      (none: all of them; exit 1 if any fails, 3 on a hang)
 *   video_sim --ambient PREFIX..  (host shots PREFIX_*.ppm through the bars' logic)
 *   tools/gba_host/video_sim.sh   builds it and runs both (the shots from gba_host)
 *
 * core1 is the real gba_video_core1() loop. Its time passes only where the
 * device spends it: the PPU's rows (gba_ppu_draw_line / _extra here: a cost
 * a row, split by three gba_ppu_yield calls as the real PPU's), each
 * scanline it fills, each poll that finds no buffer free, and the flash
 * helpers (GBA_VIDEO_SIM_COST in gba_video.h). Between those, core0 and the
 * panel move on:
 *  - the panel: 351 lines a refresh, 23.85 us each, lines 0-319 generated;
 *    scanvideo hands out a line up to 8 lines (its buffers) before it is
 *    shown; a line not filled by then shows the missing-line colour (red).
 *  - core0: frames on the audio clock (2 refreshes, plus a small drift so a
 *    run sweeps every phase between the two clocks), each 228 lines of
 *    emulation; at line 0 it waits until core1 has drawn every captured line
 *    (gba_ppu_sync's drain) unless the frame is skipped (more than 40 lines
 *    behind, gba_core.h); optionally a mid-frame drain (a video write
 *    outside VBlank); it captures lines 0-159 with the scenario's extent;
 *    while it waits it fills scanlines (gba_video_c0_wait), as the device.
 * Every drawn row carries a marker (frame id, row), so the checks don't take
 * gba_video.h's word for anything: a picture line that reads another frame's
 * row (stale: a tear showing other content), a repeated row (the fallback),
 * red lines, the frames shown, and a hang (core0 waiting 0.5 s).
 * In-house code (GPLv3). */
#include "../../cores/gba/gba.h"
#include "../../cores/gba/gba_scale.h"

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---------------------------------------------------------------- the shell, as gba_video.h sees it */
#define NATIVE_320_OUTPUT 1
#define FB_WIN_H 288
#define SRAM_BASE 0u
#define SRAM_END UINTPTR_MAX
#define SMS_SCANLINE_DIM_PCT 50
#define BFI_SCANLINES_PER_TOGGLE 40
#define CRT_DIM_MASK_GAIN 0
enum { CRT_OFF, CRT_SCANLINES, CRT_BFI, CRT_BOTH };
static int crt_mode;
static bool crt_effects_on(void) { return false; }
static void crt_refresh_begin(int x) { (void) x; }
static void crt_strobe(uint32_t a, int b) { (void) a; (void) b; }
static uint16_t g_top_padding = 6;
static uint8_t wash_out_level, active_warmth;
static volatile bool show_gui, sd_busy, display_frozen;
typedef struct {
	void (*core1_run)(void);
	void (*view_row)(int y, uint16_t *out);
	uint16_t w, h;
	int (*view_h)(void);
} fb_ext_t;
static bool g_gba_tall_view = true;   /* (global.h: the menu's 10:9 View) */
static void fb_ext_begin(const fb_ext_t *e) { (void) e; }
static bool sim_over;
static bool fb_ext_stop(void) { return sim_over; }
typedef struct { int held; } spin_lock_t;
static spin_lock_t sim_lock_obj;
static uint32_t spin_lock_blocking(spin_lock_t *l) {
	if (l->held) {
		fprintf(stderr, "video_sim: the lock taken twice (a cost charged under it ran the other core)\n");
		abort();
	}
	l->held = 1;
	return 0;
}
static void spin_unlock(spin_lock_t *l, uint32_t s) { (void) s; l->held = 0; }
static spin_lock_t *spin_lock_init(int n) { (void) n; return &sim_lock_obj; }
static int spin_lock_claim_unused(bool r) { (void) r; return 0; }
static uint32_t sfe_mem_sram_size(void) { return 1u << 30; }
static uint32_t sfe_mem_sram_used(void) { return 0; }
static uint32_t sfe_mem_sram_max_free_size(void) { return 1u << 30; }

static double sim_now;   /* us, core1's clock (= the world's: core0 and the panel follow it) */
static uint32_t time_us_32(void) { return (uint32_t) sim_now; }

/* scanvideo */
struct scanvideo_scanline_buffer {
	uint32_t scanline_id;
	uint16_t data[320];
	double deadline;
};
static struct { int width; } sim_mode = { 320 };
#define VGA_MODE sim_mode
static struct scanvideo_scanline_buffer *scanvideo_begin_scanline_generation(bool block);
static uint32_t scanvideo_scanline_number(uint32_t id) { return id & 0xFFFFu; }
static void scanvideo_end_scanline_generation(struct scanvideo_scanline_buffer *b);
static uint16_t *raw_scanline_prepare(struct scanvideo_scanline_buffer *b, int w) { (void) w; return b->data; }
static void raw_scanline_finish(struct scanvideo_scanline_buffer *b) { (void) b; }

/* what a picture line reads, checked against the markers (below) */
static void sim_scale_line(uint32_t *d, const uint16_t *r0, uint32_t k);
#define gba_scale_area_line(d, r, k) sim_scale_line((d), (r), (k))
static void sim_zoom_line(uint32_t *d, const uint16_t *p, const uint16_t *q, uint32_t x, uint32_t zs);
#define GBA_VIDEO_ZOOM_LINE sim_zoom_line

static void sim_cost(double us);
/* the flash helpers: their time, and the rule that none runs with the scan
 * lock held (spin_lock_blocking masks interrupts on the device, and core1
 * takes scanvideo's feed IRQ: a flash cache miss there held the feed up,
 * runs 51-53's red and white lines) */
static void sim_flash_cost(double us, const char *where);
#define GBA_VIDEO_SIM_COST(us) sim_flash_cost((us), __func__)

/* the PPU's entry points gba_video.h calls (gba_ppu.c isn't linked) */
void (*gba_ppu_yield)(void);
void (*gba_ppu_wait)(void);
gba_ppu_tall_t gba_ppu_tall = { 0, 160 };

#include "../../gba_video.h"

/* ---------------------------------------------------------------- the scenario */
typedef struct {
	const char *name;
	int frames;
	int tall;            /* 0 plain, 1 the overworld's 28 + 160 + 28 */
	double row_us;       /* core1's PPU time a row (the device's "draw" / rows) */
	double emu_us;       /* core0's time for a frame's 228 lines */
	int drain_line;      /* a mid-frame drain before this line's capture (0: none) */
	int drain_every;     /* ...every n-th frame */
	int qmi;             /* core0 streams through flash/PSRAM all frame (a map load): core1's flash code misses (SIM_MISS_US) */
	int zoom;            /* the overworld zoom core0 asks for: 0 none, 1 1.5x, 2 2x, 3 none/1.5x/2x/1.5x every 25 frames */
} phase_t;

#define T_LINE   23.85
#define T_REF    (351 * T_LINE)
#define T_FRAME  (2 * T_REF * 1.001)   /* the audio clock: drifts through every phase in ~1000 frames */

static gba_t *g;
static gba_ppu_defer_t *d;
static const phase_t *ph;   /* the phases, run one after another */
static int n_ph;

/* core0 */
enum { C0_IDLE, C0_DRAIN, C0_LINES };
static struct {
	int state;
	int phase, frame_in_phase;
	long frame;            /* frames started */
	double t;              /* when the current step ends */
	int line;              /* the next line to run */
	bool skip;
	double wait_since, wait_max, wait_sum;
	double emu_line;
	long skipped;
	long drained;          /* the frame whose mid-frame drain is done */
	bool mid;              /* the drain under way is mid-frame: the line runs on at once after it */
	double audio_end;      /* when the sound queue runs dry (0: not started) */
	long underruns;
} c0;
static bool sim_on_core0;   /* code running as core0 now: its costs aren't core1's */

/* the panel */
static long ref_n;         /* the next line to hand out: refresh ref_n, line ref_l */
static int ref_l;
static double sim_phase0 = 1000.0;

/* the checks */
static uint16_t conv565[32768];   /* a BGR555 marker as the row holds it after gba_video_to565 */
static uint32_t slot_id[2];       /* the frame id in each slot */
static uint32_t frame_ctr;
static double row_cost_now;
static struct {
	long lines, red, stale, repeat, missed_by_begin;
	long flips0, rep0, tears0, late0;
	double c1_gap_max, c1_last_service;
	unsigned gap_mask, gap_max_mask;   /* the flash helpers core1 ran since its last line (bits: sim_fl_names) */
	long long_gaps, gap_by[8];         /* core1 stretches without a line over SIM_GAP_US, and which helper was in each */
	double fl_us;                      /* core1 time in flash helpers' misses */
} st;

/* Flash code on core1 while core0 streams through the QMI (SIM_MISS_US > 0,
 * phases with qmi): each helper's code is cold once core0 has turned the 16
 * KB XIP cache over (2048 lines at ~0.85 us a miss: ~1.7 ms), and each cold
 * 8-byte line costs SIM_MISS_US. Lines = the helper's code in the device
 * build (arm-none-eabi-objdump of build/RP2350_GBC.elf): the part that runs
 * before its first scanline feed. Run 55 put them all in SRAM (0 lines);
 * SIM_RUN54=1 puts run 54's flash layout back, to compare. */
static double sim_miss_us, sim_irq_scale = 1.0, sim_gap_us = 140.0;
static const char *const sim_fl_names[] = { "gba_pool_frame_begin", "gba_video_solid_col", "gba_video_ambient", "gba_video_rows",
                                            "gba_pool_shared_ok", "gba_pool_in_time", "gba_video_frame_done", "ppu" };
static int sim_fl_lines[8];
static const int sim_fl_lines_run54[] = { 75, 40, 78, 35, 9, 26, 7, 0 };   /* solid_col: ambient's head + 3 memsets; ambient: its tail (once a frame) */
static double sim_fl_last[8];
static int sim_amb_calls;
static int cur_line = -1;   /* the scanline being filled (begin to its fill) */

static double line_time(long r, int l) { return sim_phase0 + r * T_REF + l * T_LINE; }

static void core0_service(void) {
	if (sim_lock_obj.held) return;   /* (core1 is inside the lock: the device's core0 would spin) */
	sim_on_core0 = true;
	gba_video_c0_wait();
	sim_on_core0 = false;
}

static void core0_frame_start(void) {
	c0.frame++;
	if (getenv("SIM_TRACE") && c0.frame >= atol(getenv("SIM_TRACE")) && c0.frame < atol(getenv("SIM_TRACE")) + 12)
		printf("    t %.0f frame %ld: done %u cap %u | front %d passes %u committed %d on_front %d back_ready %d rows_done %u row_us %u flips %u in_pic %d line %u\n",
		       sim_now, c0.frame, d->done_seq, d->cap_seq, gba_vid.front, gba_vid.passes, gba_vid.committed, gba_vid.on_front,
		       gba_vid.back_ready, gba_vid.rows_done, gba_vid.row_us, gba_vid.flips, gba_vid.in_pic, gba_vid.prev_line);
	if (c0.frame_in_phase >= ph[c0.phase].frames) {
		c0.frame_in_phase = 0;
		if (++c0.phase >= n_ph) {
			sim_over = true;
			c0.phase = n_ph - 1;
		}
	}
	c0.frame_in_phase++;
	const phase_t *p = &ph[c0.phase];
	c0.emu_line = p->emu_us / 228.0;
	/* gba_core.h: the extent, plain if the rows above don't fit the spare bands; skipped if > 40 lines owed */
	gba_ppu_tall = p->tall ? (gba_ppu_tall_t){ -28, 188 } : (gba_ppu_tall_t){ 0, 160 };
	if ((uint32_t) -gba_ppu_tall.top > (uint32_t) gba_vid.spare * GBA_FB_BAND) gba_ppu_tall = (gba_ppu_tall_t){ 0, 160 };
	{   /* gba_core.h: the zoom on tall frames (no windows here) */
		static const uint8_t cyc[4] = { 0, 1, 2, 1 };
		const int z = p->zoom == 3 ? cyc[(c0.frame_in_phase / 25) & 3] : p->zoom;
		gba_vid.zoom_want = (uint8_t) (gba_ppu_tall.top < 0 ? z : 0);
	}
	c0.skip = d->cap_seq - d->done_seq > 40u;
	if (c0.skip) c0.skipped++;
	c0.line = 0;
	c0.mid = false;
	c0.state = c0.skip ? C0_LINES : C0_DRAIN;
	c0.wait_since = sim_now;
	c0.t = sim_now + c0.emu_line;
}

/* shots: a run stops at the first frame end past sim_stop_us, as a
 * screenshot / the picker backdrop is taken between frames (main loop, menu) */
static double sim_stop_us;
static bool sim_stopped;   /* core0 is in the screenshot code: no more emulation */
static void core0_tick(void) {
	if (sim_stopped) return;
	for (;;) {
		if (c0.state == C0_IDLE) {   /* waiting for room in the sound queue (fills scanlines meanwhile) */
			/* gba_core.h gba_audio_out: 2 frames of chunks; it waits while more
			 * than one frame is queued, then queues the frame's. Queue run dry: an
			 * underrun, and the frames that follow don't wait (no catching up past it) */
			if (c0.audio_end == 0) c0.audio_end = sim_phase0 + 500.0 + T_FRAME;
			if (sim_now < c0.audio_end - T_FRAME) {
				core0_service();
				return;
			}
			if (c0.audio_end < sim_now) {
				c0.underruns++;
				c0.audio_end = sim_now;
			}
			c0.audio_end += T_FRAME;
			core0_frame_start();
			continue;
		}
		if (c0.state == C0_DRAIN) {   /* ppu_drain: until every captured line is drawn */
			if (__atomic_load_n(&d->done_seq, __ATOMIC_ACQUIRE) != d->cap_seq) {
				if (sim_now - c0.wait_since > 500000.0) {
					fprintf(stderr, "HANG: core0 has waited 0.5 s for core1 (frame %ld, line %d): done %u cap %u, "
					        "front %d passes %u committed %d on_front %d back_ready %d in_pic %d rows_done %u row_us %u\n",
					        c0.frame, c0.line, d->done_seq, d->cap_seq, gba_vid.front, gba_vid.passes, gba_vid.committed,
					        gba_vid.on_front, gba_vid.back_ready, gba_vid.in_pic, gba_vid.rows_done, gba_vid.row_us);
					exit(3);
				}
				core0_service();
				return;
			}
			const double w = sim_now - c0.wait_since;
			c0.wait_sum += w;
			if (w > c0.wait_max) c0.wait_max = w;
			c0.state = C0_LINES;
			c0.t = c0.mid ? sim_now : sim_now + c0.emu_line;
			c0.mid = false;
		}
		/* C0_LINES: line c0.line ends at c0.t */
		if (sim_now < c0.t) return;
		const phase_t *p = &ph[c0.phase];
		const int y = c0.line;
		if (y < GBA_H && !c0.skip && p->drain_line && y == p->drain_line && c0.frame % p->drain_every == 0 &&
		    c0.drained != c0.frame) {
			c0.drained = c0.frame;   /* a write outside VBlank: the lines so far are drawn first */
			c0.state = C0_DRAIN;
			c0.mid = true;
			c0.wait_since = sim_now;
			continue;
		}
		if (y < GBA_H && !c0.skip) {
			gba_ppu_line_t *ln = &d->line[d->cap_seq % GBA_H];
			memset(ln, 0, sizeof *ln);
			ln->y = (int16_t) y;
			ln->tall_top = gba_ppu_tall.top;
			ln->tall_bot = gba_ppu_tall.bot;
			const float cost = (float) p->row_us;   /* (the frame's row cost rides in the capture's register bytes) */
			memcpy(ln->io, &cost, sizeof cost);
			__atomic_store_n(&d->cap_seq, d->cap_seq + 1, __ATOMIC_RELEASE);
		}
		c0.line++;
		if (c0.line >= 228) {
			c0.state = C0_IDLE;
			if (sim_stop_us > 0 && sim_now >= sim_stop_us) {
				sim_stopped = sim_over = true;   /* shutdown_lcd: core1 leaves at its next check */
				return;
			}
			continue;
		}
		c0.t += c0.emu_line;
	}
}

/* core1 spends us: the world moves on (core0 in 1 us steps) */
static struct { double t; int line, passes, in_pic, rows_done; unsigned row_us; int was; } cm;   /* the last commit */
static char evlog[64][160];
static int ev_n;
#define EV(...) do { snprintf(evlog[ev_n++ & 63], 160, __VA_ARGS__); } while (0)
static unsigned ev_rd, ev_of, ev_slot;
static double flip_t;
static unsigned flips_seen;
static void sim_watch(void) {
	if (gba_vid.committed && !cm.was) {
		cm.t = sim_now;
		cm.line = gba_vid.prev_line;
		cm.passes = gba_vid.passes;
		cm.in_pic = gba_vid.in_pic;
		cm.rows_done = gba_vid.rows_done;
		cm.row_us = gba_vid.row_us;
	}
	if (gba_vid.committed && !cm.was) EV("%.0f commit: line %d passes %d in_pic %d rows_done %d", sim_now, cm.line, cm.passes, cm.in_pic, cm.rows_done);
	cm.was = gba_vid.committed;
	if (gba_vid.flips != flips_seen) {
		flips_seen = gba_vid.flips;
		flip_t = sim_now;
		EV("%.0f flip -> front %d (on_front %d) line %u rows_done %u", sim_now, gba_vid.front, gba_vid.on_front, gba_vid.prev_line, gba_vid.rows_done);
	}
	if (gba_vid.draw_slot != ev_slot || (gba_vid.rows_done < ev_rd)) EV("%.0f frame begin in slot %d", sim_now, gba_vid.draw_slot);
	ev_slot = gba_vid.draw_slot;
	if (gba_vid.rows_done / 27 != ev_rd / 27) EV("%.0f rows_done %u (line %u, done %u cap %u)", sim_now, gba_vid.rows_done, gba_vid.prev_line, d->done_seq, d->cap_seq);
	ev_rd = gba_vid.rows_done;
	if (gba_vid.on_front != ev_of) EV("%.0f on_front %d", sim_now, gba_vid.on_front);
	ev_of = gba_vid.on_front;
}
static void sim_cost(double us) {
	if (sim_on_core0) return;
	sim_watch();
	{
		static int said;
		if (getenv("SIM_EARLY") && gba_vid.committed && !gba_vid.on_front && gba_vid.rows_done < 162 && gba_vid.pic_h[gba_vid.draw_slot] == GBA_PIC_TALL && said++ < 3) {
			printf("    EARLY commit: t %.0f rows_done %u draw_slot %d front %d passes %u in_pic %d line %u late_j:", sim_now,
			       gba_vid.rows_done, gba_vid.draw_slot, gba_vid.front, gba_vid.passes, gba_vid.in_pic, gba_vid.prev_line);
			for (int k = 0; k < GBA_FB_BANDS; k++) printf(" %d", gba_vid.late_j[k] == GBA_LATE_NONE ? -1 : gba_vid.late_j[k]);
			printf(" | spare %u\n", gba_vid.spare);
		}
	}
	const double end = sim_now + us * sim_irq_scale;   /* (core1's feed IRQs take their share of every us) */
	while (sim_now < end) {
		const double step = end - sim_now < 1.0 ? end - sim_now : 1.0;
		sim_now += step;
		core0_tick();
	}
}

static void sim_flash_cost(double us, const char *where) {
	if (sim_lock_obj.held) {
		fprintf(stderr, "video_sim: flash code (%s) runs with the scan lock held (interrupts off on the device)\n", where);
		exit(4);
	}
	if (!sim_on_core0) {
		int k = 0;
		while (k < 7 && strcmp(where, sim_fl_names[k])) k++;
		if (k < 7) {
			st.gap_mask |= 1u << k;
			double miss = 0;
			if (sim_miss_us > 0 && ph[c0.phase].qmi) {
				/* ambient: its head (solid_col's first call) and its tail (before
				 * the 2nd edge's first row: the 1st edge's blur) once a call */
				if (k == 1) {
					if (sim_now - sim_fl_last[1] > 1700.0) miss = sim_fl_lines[1];
					sim_amb_calls = 0;
				} else if (k == 2) {
					if (++sim_amb_calls == 4) miss = sim_fl_lines[2];
				} else if (sim_now - sim_fl_last[k] > 1700.0) {
					miss = sim_fl_lines[k];
				}
			}
			sim_fl_last[k] = sim_now;
			st.fl_us += miss * sim_miss_us;
			us += miss * sim_miss_us;
		}
	}
	sim_cost(us);
}

/* ---------------------------------------------------------------- scanvideo */
static struct scanvideo_scanline_buffer sim_buf[2];   /* (one each core at most) */

static struct scanvideo_scanline_buffer *scanvideo_begin_scanline_generation(bool block) {
	(void) block;
	/* core1's stretches between tries for a line (taken or not: the queue full
	 * is fine) -- how long it went without being able to feed the panel */
	if (!sim_on_core0) {
		const double gap = sim_now - st.c1_last_service;
		if (st.c1_last_service > 0 && gap > st.c1_gap_max) {
			st.c1_gap_max = gap;
			st.gap_max_mask = st.gap_mask;
		}
		if (st.c1_last_service > 0 && gap > sim_gap_us) {
			st.long_gaps++;
			for (int k = 0; k < 7; k++) st.gap_by[k] += st.gap_mask >> k & 1u;
			st.gap_by[7] += !st.gap_mask;   /* none of them: PPU / scanout only */
		}
		st.gap_mask = 0;
		st.c1_last_service = sim_now;
	}
	/* lines whose time has gone by without being handed out: shown red */
	while (line_time(ref_n, ref_l) < sim_now) {
		st.red++;
		st.missed_by_begin++;
		if (++ref_l >= 320) { ref_l = 0; ref_n++; }
	}
	if (line_time(ref_n, ref_l) - sim_now > 8 * T_LINE) {   /* all 8 buffers queued */
		if (!sim_on_core0) {
			/* a poll that found nothing: core1's time; core0 moves on (it can't fill
			 * lines now: core1 holds the lock) */
			sim_now += 0.2;
			core0_tick();
		}
		return NULL;
	}
	struct scanvideo_scanline_buffer *b = &sim_buf[sim_on_core0];
	b->scanline_id = (uint32_t) ref_l;
	b->deadline = line_time(ref_n, ref_l);
	cur_line = ref_l;
	if (++ref_l >= 320) { ref_l = 0; ref_n++; }
	return b;
}

static void scanvideo_end_scanline_generation(struct scanvideo_scanline_buffer *b) {
	sim_cost(5.0);   /* filling the line (core1's time; nothing on core0) */
	st.lines++;
	if (sim_now > b->deadline) st.red++;
}

/* ---------------------------------------------------------------- the PPU and the markers */
static void sim_draw_row(gba_t *gg, const gba_ppu_line_t *c, int r) {
	gba_vid_t *v = &gba_vid;
	float cost;
	memcpy(&cost, c->io, sizeof cost);
	row_cost_now = cost;
	if (v->rows_done == 0 && r == 0) slot_id[v->draw_slot] = ++frame_ctr;   /* a new frame's line 0 */
	for (int i = 0; i < 4; i++) {
		sim_cost(row_cost_now / 4.0);
		if (i < 3 && gba_ppu_yield) gba_ppu_yield();
	}
	uint16_t *row = gba_frame_row(gg, r);
	memset(row, 0, GBA_W * 2);
	row[0] = (uint16_t) (slot_id[v->draw_slot] & 0x7FFF);
	row[1] = (uint16_t) ((r + v->draw_above) & 0x7FFF);
}
void gba_ppu_draw_line(gba_t *gg, const gba_ppu_line_t *ln) { sim_draw_row(gg, ln, ln->y); }
void gba_ppu_draw_extra(gba_t *gg, const gba_ppu_line_t *c, int r) { sim_draw_row(gg, c, r); }

static void sim_scale_line(uint32_t *dd, const uint16_t *r0, uint32_t k) {
	(void) dd;
	const gba_vid_t *v = &gba_vid;
	const int front = v->front;
	if (!slot_id[front]) return;   /* (black, before the first frame) */
	const int32_t oy = cur_line - (int32_t) (g_top_padding + 1) - v->pic_off[front];
	const uint32_t want = (uint32_t) oy >> 2;
	static const int rows_of[4][2] = { { 0, 0 }, { 0, 1 }, { 2, 1 }, { 2, 2 } };
	for (int i = 0; i < 2; i++) {
		const uint16_t *row = r0 + rows_of[k & 3][i] * GBA_W;
		const uint16_t id = row[0], idx = row[1];
		if (id != conv565[slot_id[front] & 0x7FFF]) {
			st.stale++;
			return;
		}
		if (idx != conv565[(want * 3 + rows_of[oy & 3][i]) & 0x7FFF]) {
			static int shown;
			if (getenv("SIM_TEARS") && shown == 0)
				for (int e = 0; e < 64; e++) if (evlog[(ev_n + e) & 63][0]) printf("      %s\n", evlog[(ev_n + e) & 63]);
			if (getenv("SIM_TEARS") && shown++ < atoi(getenv("SIM_TEARS")))
				printf("    tear t %.0f line %d oy %d (row %u) rows_done %u | commit %.0f us before at line %d passes %d in_pic %d rows_done %d row_us %u | flip %.0f us before\n",
				       sim_now, cur_line, oy, want * 3, v->rows_done, sim_now - cm.t, cm.line, cm.passes, cm.in_pic,
				       cm.rows_done, cm.row_us, sim_now - flip_t);
			st.repeat++;
			return;
		}
	}
}

/* a zoomed line (gba_video_zoom_line): the rows it reads, worked out here
 * from the scale it was given (x 0: 1.5x's area path) */
static long zoom_lines;
static void sim_zoom_line(uint32_t *dd, const uint16_t *p, const uint16_t *q, uint32_t x, uint32_t zs) {
	(void) dd;
	const gba_vid_t *v = &gba_vid;
	const int front = v->front;
	zoom_lines++;
	if (!slot_id[front]) return;
	const uint32_t oy = (uint32_t) (cur_line - (int32_t) (g_top_padding + 1) - v->pic_off[front]), zd = GBA_ZS0 - zs;
	uint32_t want[2];
	if (!x) {
		want[0] = GBA_Z15_Y0 + 2 * (oy / 3) + (oy % 3 == 2);
		want[1] = GBA_Z15_Y0 + 2 * (oy / 3) + (oy % 3 != 0);
	} else {
		want[0] = want[1] = (GBA_ZOOM_Y0(zd) + oy * zs) >> 16;
	}
	const uint16_t *rr[2] = { p, q };
	for (int i = 0; i < 2; i++) {
		if (rr[i][0] != conv565[slot_id[front] & 0x7FFF]) {
			st.stale++;
			return;
		}
		if (want[i] > 215u || rr[i][1] != conv565[want[i] & 0x7FFF]) {
			st.repeat++;
			return;
		}
	}
}

/* ---------------------------------------------------------------- runs */
static const phase_t sc_light[] = { { "overworld, light (40 us a row)", 1200, 1, 40, 7500, 0, 1 } };
static const phase_t sc_heavy[] = { { "overworld, heavy (85 us a row)", 1200, 1, 85, 8500, 0, 1 } };
static const phase_t sc_drain[] = { { "overworld, heavy + a mid-frame write at line 140 every 4th frame", 1200, 1, 85, 8500, 140, 4 } };
static const phase_t sc_drain_lo[] = { { "overworld, light + a mid-frame write at line 100 every frame", 1200, 1, 40, 7500, 100, 1 } };
static const phase_t sc_dex[] = {
	{ "Pokedex (plain, 97 us a row)", 300, 0, 97, 8000, 0, 1 },
	{ "-> overworld (tall, 60 us a row)", 300, 1, 60, 8000, 0, 1 },
	{ "-> Pokedex", 300, 0, 97, 8000, 0, 1 },
	{ "-> overworld, heavy", 300, 1, 85, 8500, 0, 1 },
};
static const phase_t sc_dex_heavy[] = {   /* run 52's hang: a heavy overworld, the Pokedex, back */
	{ "overworld, heavy", 300, 1, 85, 8500, 0, 1 },
	{ "-> Pokedex", 300, 0, 97, 8000, 0, 1 },
	{ "-> overworld, heavy", 300, 1, 85, 8500, 0, 1 },
};
static const phase_t sc_spike[] = {   /* one frame whose rows stall (an XIP / lock hiccup), then heavy again */
	{ "overworld, heavy", 200, 1, 85, 8500, 0, 1 },
	{ "-> 3 frames at 700 us a row", 3, 1, 700, 8500, 0, 1 },
	{ "-> overworld, heavy", 300, 1, 85, 8500, 0, 1 },
	{ "-> Pokedex", 200, 0, 97, 8000, 0, 1 },
	{ "-> overworld, heavy (rows ~110 us)", 300, 1, 100, 8500, 0, 1 },
};
/* the overworld zoom: easing in and out between none, 1.5x and 2x all the
 * time (every 25 frames), light and heavy, a mid-frame write, the Pokedex */
static const phase_t sc_zoom[] = {
	{ "overworld zoomed 2x (light)", 200, 1, 40, 7500, 0, 1, 0, 2 },
	{ "-> zoom cycling none/1.5x/2x every 25 frames (heavy)", 400, 1, 85, 8500, 0, 1, 0, 3 },
	{ "-> the same + a mid-frame write at line 140 every 4th frame", 300, 1, 85, 8500, 140, 4, 0, 3 },
	{ "-> Pokedex (plain: no zoom)", 100, 0, 97, 8000, 0, 1, 0, 3 },
	{ "-> overworld 1.5x (light)", 200, 1, 45, 8000, 0, 1, 0, 1 },
};
static const phase_t sc_intro[] = { { "intro bike scene (plain, 115 us a row)", 900, 0, 115, 8000, 0, 1 } };
/* A room exit (gba_host, Mauville's Pokemon Center: CB2 leaves CB2_Overworld
 * for 15 frames; GBA_HOST_FRAME_PROF: a 96 KB VRAM fill, 4 KB tile DMAs, 38
 * CpuSets and 2 LZ77s in 4-5 frames, mid-frame writes). The device's run 54
 * windows with one: slow frames avg 20-24 ms, worst 34 ms, sound underruns
 * (core0 never waits on the sound then, so it fills no scanlines). */
static const phase_t sc_warp[] = {
	{ "overworld (light, 45 us a row)", 240, 1, 45, 8000, 0, 1, 0 },
	{ "-> fade out (tall)", 20, 1, 45, 8500, 0, 1, 0 },
	{ "-> the load: plain, core0 25 ms a frame streaming flash/PSRAM, a mid-frame write", 6, 0, 10, 25000, 100, 1, 1 },
	{ "-> after it: tall, black, core0 18 ms a frame, still streaming", 4, 1, 45, 18000, 0, 1, 1 },
	{ "-> fade in, overworld", 240, 1, 45, 8000, 0, 1, 0 },
};
/* hang_only: the scenario only has to finish (spike's 700 us rows outlast
 * the scanline buffers between the PPU's yields by design: red there is the
 * scenario, not the pool) */
static const struct { const char *key; const phase_t *p; int n, hang_only; } scenarios[] = {
	{ "light", sc_light, 1, 0 },   { "heavy", sc_heavy, 1, 0 },         { "drain", sc_drain, 1, 0 },
	{ "drainlo", sc_drain_lo, 1, 0 }, { "dex", sc_dex, 4, 0 },          { "dexheavy", sc_dex_heavy, 3, 0 },
	{ "spike", sc_spike, 5, 1 },   { "intro", sc_intro, 1, 0 },          { "warp", sc_warp, 5, 0 },
	{ "zoom", sc_zoom, 5, 0 },
};

static void core1_entry(void) { gba_video_core1(); }

/* A screenshot with core1 parked (sd_busy, as write_screenshot_png_from_fb's
 * shutdown_lcd): every row of fb_ext's view must be one frame's, in order
 * (the markers), 216 rows for a tall frame, and the newest frame drawn.
 * Also counts what the first 240x216 build read -- the front's rows, nothing
 * drawn first -- to show the case is hit (2026-11-30: its rows 0-53 were the
 * next frame's 162-215). */
static long shots_n, shots_bad, shots_tall, shots_old_bad, shots_owed;
/* rows [top, top + n) of a view: one frame's rows 0 .. n-1, in order */
static int view_consistent(void (*row)(int, uint16_t *), int top, int n) {
	uint16_t r[GBA_W], id;
	row(top, r);
	id = r[0];
	for (int y = 0; y < n; y++) {
		row(top + y, r);
		if (r[0] != id || r[1] != conv565[y]) return 0;
	}
	return 1;
}
static void old_view_row(int y, uint16_t *out) {
	memcpy(out, gba_vid.rows[gba_vid.front][y + (gba_vid.pic_h[gba_vid.front] == GBA_PIC_TALL ? 0 : gba_vid.above[gba_vid.front])], GBA_W * 2);
}
static void shot_check(void) {
	gba_vid_t *v = &gba_vid;
	if (!slot_id[0] && !slot_id[1]) return;   /* (nothing drawn yet) */
	shots_n++;
	shots_owed += d->cap_seq != d->done_seq;
	if (!view_consistent(old_view_row, 0, v->pic_h[v->front] == GBA_PIC_TALL ? (int) GBA_FB_H : GBA_H)) shots_old_bad++;
	sd_busy = true;
	sim_on_core0 = true;
	/* 10:9 View on: always 216 rows, a plain frame between its bars (rows 28-187) */
	const int h = gba_video_view_h();
	const bool tall = h == (int) GBA_FB_H && gba_vid.pic_h[v->back_ready ? v->front ^ 1 : v->front] == GBA_PIC_TALL;
	const int top = tall ? 0 : (int) GBA_VIEW_BARS, n = tall ? (int) GBA_FB_H : GBA_H;
	uint16_t r0[GBA_W], any[GBA_W];
	for (int y = 0; y < h; y++) gba_video_view_row(y, any);   /* (the bar rows too: run through them) */
	gba_video_view_row(top, r0);
	const int ok = h == (int) GBA_FB_H && view_consistent(gba_video_view_row, top, n) &&
	               r0[0] == conv565[slot_id[v->draw_slot] & 0x7FFF] && tall == (v->pic_h[v->draw_slot] == GBA_PIC_TALL);
	if (!ok) {
		if (shots_bad < 5)
			printf("    BAD shot t %.0f: h %d tall %d, front %d draw_slot %d back_ready %d committed %d on_front %d, first row id %u want %u\n",
			       sim_now, h, tall, v->front, v->draw_slot, v->back_ready, v->committed, v->on_front, r0[0],
			       conv565[slot_id[v->draw_slot] & 0x7FFF]);
		shots_bad++;
	}
	shots_tall += tall;
	sim_on_core0 = false;
	sd_busy = false;
}

static int run(const phase_t *p, int n) {
	ph = p;
	n_ph = n;
	memset(&c0, 0, sizeof c0);
	memset(&st, 0, sizeof st);
	memset(&gba_vid, 0, sizeof gba_vid);
	memset(sim_fl_last, 0, sizeof sim_fl_last);
	sim_now = 0;
	ref_n = 0;
	ref_l = 0;
	sim_over = false;
	frame_ctr = 0;
	slot_id[0] = slot_id[1] = 0;
	g = calloc(1, sizeof(gba_t));
	d = calloc(1, sizeof(gba_ppu_defer_t));
	d->external = 1;
	g->ppu_defer = d;
	if (!gba_pool_alloc(0)) {
		fprintf(stderr, "no pool\n");
		return 1;
	}
	gba_video_begin(g, d);
	gba_video_clear();
	c0.state = C0_IDLE;
	sim_stopped = false;
	core1_entry();   /* until the last phase's frames are run (fb_ext_stop) */
	if (sim_stop_us > 0) {   /* a shot */
		shot_check();
		gba_pool_free();
		free(g);
		free(d);
		return 0;
	}
	const double secs = sim_now / 1e6;
	for (int i = 0; i < n; i++) printf("  %s%s\n", i ? "" : "", p[i].name);
	printf("  %.1f s: %ld frames run, %u shown (%.1f fps), %u repeats, %u late flips, %ld not drawn, %ld underruns | core0 waits avg %.0f max %.0f us\n",
	       secs, c0.frame, gba_vid.flips, gba_vid.flips / secs, gba_vid.repeats, gba_vid.late_flips, c0.skipped, c0.underruns,
	       c0.wait_sum / (c0.frame ? c0.frame : 1), c0.wait_max);
	printf("  lines: %ld filled, %ld red (%ld skipped; gba_video.h counted %u), %ld stale (other content), %ld repeated rows | tears counted %u | row_us %u",
	       st.lines, st.red, st.missed_by_begin, gba_vid.missed, st.stale, st.repeat, gba_vid.tears, gba_vid.row_us);
	if (zoom_lines) printf(" | zoomed lines %ld", zoom_lines);
	printf("\n");
	zoom_lines = 0;
	printf("  core1: longest stretch without a line %.0f us", st.c1_gap_max);
	for (int k = 0; k < 7; k++) if (st.gap_max_mask >> k & 1u) printf(" [%s]", sim_fl_names[k]);
	if (sim_miss_us > 0) printf(" | flash misses %.0f us", st.fl_us);
	printf("\n");
	if (st.long_gaps) {
		printf("  %ld stretches over %.0f us, with:", st.long_gaps, sim_gap_us);
		for (int k = 0; k < 8; k++) if (st.gap_by[k]) printf(" %s %ld", k < 7 ? sim_fl_names[k] : "(none: PPU/scanout)", st.gap_by[k]);
		printf("\n");
	}
	const int bad = st.red > 0 || st.stale > 0;
	gba_pool_free();
	free(g);
	free(d);
	return bad;
}

/* --ambient PREFIX: host shots PREFIX_*.ppm (gba_host GBA_HOST_SHOT_EVERY) through
 * gba_video_ambient, frame by frame: how often each bar changes its look --
 * run 52's rule (the edge line exactly one colour, that frame) against the
 * current one (gba_video.h: amb_w) */
#include <dirent.h>
static int name_cmp(const void *a, const void *b) { return strcmp(*(char *const *) a, *(char *const *) b); }
static int ambient_test(const char *prefix) {
	char dir[600], base[300];
	snprintf(dir, sizeof dir, "%s", prefix);
	char *sl = strrchr(dir, '/');
	if (!sl) return 2;
	snprintf(base, sizeof base, "%s_", sl + 1);
	*sl = 0;
	DIR *dd = opendir(dir);
	if (!dd) return 2;
	char **names = NULL;
	int n = 0;
	for (struct dirent *e; (e = readdir(dd));) {
		if (strncmp(e->d_name, base, strlen(base)) || !strstr(e->d_name, ".ppm")) continue;
		names = realloc(names, sizeof(char *) * (size_t) (n + 1));
		names[n++] = strdup(e->d_name);
	}
	closedir(dd);
	qsort(names, (size_t) n, sizeof(char *), name_cmp);
	memset(&gba_vid, 0, sizeof gba_vid);
	if (!gba_pool_alloc(0)) return 2;
	sim_on_core0 = true;   /* (no clock here) */
	int old_flat[2] = { -1, -1 }, old_changes[2] = { 0, 0 }, new_moves[2] = { 0, 0 }, prev_target[2] = { 0, 0 };
	int partial[2] = { 0, 0 }, solid_frames[2] = { 0, 0 };
	char strip[2][2000];
	int sn = 0;
	for (int i = 0; i < n; i++) {
		char path[1000];
		snprintf(path, sizeof path, "%s/%s", dir, names[i]);
		FILE *fp = fopen(path, "rb");
		int w, h, mx;
		if (!fp || fscanf(fp, "P6 %d %d %d", &w, &h, &mx) != 3 || w != GBA_W || (h != 160 && h != 216)) { if (fp) fclose(fp); continue; }
		fgetc(fp);
		const int f = i & 1, above = h == 216 ? 28 : 0;
		gba_pool_geom(&gba_vid, f, (uint32_t) above, (uint32_t) h);
		for (int y = 0; y < h; y++) {
			uint8_t px[GBA_W * 3];
			if (fread(px, 1, sizeof px, fp) != sizeof px) break;
			uint16_t *row = gba_vid.rows[f][y];
			for (int x = 0; x < GBA_W; x++)
				row[x] = (uint16_t) ((px[3 * x] >> 3) << 11 | (px[3 * x + 1] >> 2) << 5 | (px[3 * x + 2] >> 3));
		}
		fclose(fp);
		gba_video_ambient(&gba_vid, f);
		for (int e = 0; e < 2; e++) {
			const uint16_t *edge = gba_vid.rows[f][above + (e ? GBA_H - 1 : 0)];
			int x = 1;
			while (x < GBA_W && edge[x] == edge[0]) x++;
			const int fl = x == GBA_W;
			if (old_flat[e] >= 0 && fl != old_flat[e]) old_changes[e]++;
			old_flat[e] = fl;
			if (gba_vid.sol_target != prev_target[e]) new_moves[e]++;
			prev_target[e] = gba_vid.sol_target;
			const int wv = gba_vid.amb_w[f][e];
			partial[e] += wv > 0 && wv < 16;
			solid_frames[e] += wv == 16;
			if (sn < 1990) strip[e][sn] = wv == 16 ? '#' : wv == 0 ? '.' : '+';
		}
		sn++;
	}
	printf("  %d frames: top bar: run 52 rule changed look %d times; now %d (solid %d frames, blending %d) | bottom: %d; now %d (solid %d, blending %d)\n",
	       n, old_changes[0], new_moves[0], solid_frames[0], partial[0], old_changes[1], new_moves[1], solid_frames[1], partial[1]);
	for (int e = 0; e < 2; e++) {   /* the whole run, a character per 8 frames (# solid, . blur, + between) */
		strip[e][sn < 1990 ? sn : 1990] = 0;
		printf("  %s: ", e ? "bottom" : "top   ");
		for (int k = 0; k < sn && k < 1990; k += 8) {
			int nsol = 0, nb = 0;
			for (int q = k; q < k + 8 && q < sn; q++) { nsol += strip[e][q] == '#'; nb += strip[e][q] == '.'; }
			putchar(nsol == 8 || (nsol && !nb && k + 8 > sn) ? '#' : nb == 8 ? '.' : '+');
		}
		putchar('\n');
	}
	gba_pool_free();
	return 0;
}

int main(int argc, char **argv) {
	/* the markers as rows hold them after gba_video_to565 */
	for (uint32_t v = 0; v < 32768; v++) {
		uint16_t row[GBA_W] = { (uint16_t) v };
		gba_scale_row_to565((uint32_t *) row);
		conv565[v] = row[0];
	}
	if (argc >= 3 && !strcmp(argv[1], "--ambient")) {
		int r = 0;
		for (int a = 2; a < argc; a++) {
			printf("%s:\n", argv[a]);
			r |= ambient_test(argv[a]);
		}
		return r;
	}
	/* SIM_MISS_US: a cold flash line's cost on core1 while core0 streams (qmi
	 * phases; 0 = none, the default); SIM_IRQ_PCT: core1's time in its feed
	 * IRQs (2 a line); SIM_GAP_US: stretches without a line counted over this */
	if (getenv("SIM_MISS_US")) sim_miss_us = atof(getenv("SIM_MISS_US"));
	if (getenv("SIM_RUN54")) memcpy(sim_fl_lines, sim_fl_lines_run54, sizeof sim_fl_lines);
	if (getenv("SIM_IRQ_PCT")) sim_irq_scale = 1.0 / (1.0 - atof(getenv("SIM_IRQ_PCT")) / 100.0);
	if (getenv("SIM_GAP_US")) sim_gap_us = atof(getenv("SIM_GAP_US"));
	int fail = 0;
	for (size_t i = 0; i < sizeof scenarios / sizeof scenarios[0]; i++) {
		bool want = argc < 2;
		for (int a = 1; a < argc; a++) want |= !strcmp(argv[a], scenarios[i].key);
		if (!want) continue;
		printf("%s:\n", scenarios[i].key);
		fflush(stdout);
		const int bad = run(scenarios[i].p, scenarios[i].n) && !scenarios[i].hang_only;
		printf("  %s\n", bad ? "FAIL (red or stale lines)" : scenarios[i].hang_only ? "ok (no hang)" : "ok");
		fail |= bad;
	}
	/* shots: each scenario stopped at hundreds of frame ends, swept across
	 * core1's progress (the stop drifts 1.37 ms a run against the 16.7 ms frame) */
	bool want_shots = argc < 2;
	for (int a = 1; a < argc; a++) want_shots |= !strcmp(argv[a], "shots");
	if (want_shots) {
		/* where each sweep starts (ms): dex and warp at their plain <-> tall switches */
		static const struct { const char *key; double from_ms; int n; } sw[] = {
			{ "light", 150, 200 }, { "heavy", 150, 200 }, { "drain", 150, 200 },
			{ "dex", 4850, 120 },  { "dex", 9850, 120 },  { "warp", 3950, 160 },
		};
		for (size_t k = 0; k < sizeof sw / sizeof sw[0]; k++)
			for (size_t i = 0; i < sizeof scenarios / sizeof scenarios[0]; i++) {
				if (strcmp(scenarios[i].key, sw[k].key)) continue;
				for (int n = 0; n < sw[k].n; n++) {
					sim_stop_us = sw[k].from_ms * 1000.0 + n * 1370.0;
					run(scenarios[i].p, scenarios[i].n);
				}
			}
		sim_stop_us = 0;
		printf("shots:\n  %ld screenshots (%ld of them tall frames, the rest plain + bars; %ld with lines still to draw): %ld bad | the first 240x216 build's read: %ld bad\n",
		       shots_n, shots_tall, shots_owed, shots_bad, shots_old_bad);
		const int bad = shots_bad > 0 || shots_n == 0;
		printf("  %s\n", bad ? "FAIL (a screenshot mixed frames or wasn't the newest)" : "ok");
		fail |= bad;
	}
	return fail;
}

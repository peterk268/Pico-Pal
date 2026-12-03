/* Host check for cores/gba/gba_scale.h, the GBA picture's 4:3 scale to the
 * 320-wide panel. In-house code (GPLv3).
 *
 *  1. Every frame given, scaled in all three modes, against references:
 *     nearest must match plain nearest exactly; the area modes must match a
 *     floating-point area filter at every pixel within a colour step (5-bit
 *     units) per blend -- 1 across, 2 for the in-between lines of the both-ways
 *     mode -- and a flat colour must come out exact.
 *  2. Shimmer: a 1-pixel line moved one source pixel at a time across a
 *     whole pattern (3 pixels), across and down. Per mode: the light it puts
 *     on screen at each phase (max/min; 1.00 = steady) and how far its centre
 *     moves per step (min..max output pixels; 1.33 each = smooth).
 *  3. --out DIR: each frame in each mode as 320x213 PPMs, to look at.
 *  4. Wash-out / night warmth (gba_scale_row_to565_tint), every BGR555 colour
 *     at every wash level and warmth: the warmth-only fast path == the
 *     per-pixel sums, tint 0 == the plain conversion, and within a colour
 *     step of gpu.h's washed_desaturate_level (R/B 1 of 31, G 2 of 63).
 *     With --out, also each frame converted with TINTS[] and area-scaled
 *     (<frame>_tint<word>.565), for run.sh's compare with the M33 build.
 *
 * usage: scale_test [--out DIR] FRAME.ppm...    (240x160 P6, gba_host `shot`)
 * exit 0 = all pass. */
#include "gba_scale.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define OW GBA_SCALE_OUT_W
#define OH GBA_SCALE_OUT_H

static const char *mode_name[GBA_SCALE_MODES] = { "nearest", "area-x", "area" };

/* BGR555 frame, word aligned (the scaler reads words) */
static uint32_t src32[GBA_W * GBA_H / 2];
static uint16_t *const src = (uint16_t *) src32;
static uint32_t fb565_32[GBA_W * GBA_H / 2];
static uint16_t *const fb565 = (uint16_t *) fb565_32;
static uint32_t out32[GBA_SCALE_MODES][OW * OH / 2];

static int read_ppm(const char *path) {
	FILE *f = fopen(path, "rb");
	if (!f) return -1;
	int w, h, maxv;
	if (fscanf(f, "P6 %d %d %d", &w, &h, &maxv) != 3 || w != GBA_W || h != GBA_H || maxv != 255) {
		fclose(f);
		return -1;
	}
	fgetc(f);
	for (int i = 0; i < GBA_W * GBA_H; ++i) {
		int r = fgetc(f), g = fgetc(f), b = fgetc(f);
		if (b < 0) { fclose(f); return -1; }
		src[i] = (uint16_t) ((r >> 3) | ((g >> 3) << 5) | ((b >> 3) << 10));
	}
	fclose(f);
	return 0;
}

static void write_ppm(const char *path, const uint16_t *px) {
	FILE *f = fopen(path, "wb");
	if (!f) { fprintf(stderr, "cannot write %s\n", path); return; }
	fprintf(f, "P6\n%d %d\n255\n", OW, OH);
	for (int i = 0; i < OW * OH; ++i) {
		uint16_t c = px[i];
		uint8_t r = (uint8_t) (c >> 11), g = (uint8_t) ((c >> 5) & 63), b = (uint8_t) (c & 31);
		uint8_t rgb[3] = { (uint8_t) ((r << 3) | (r >> 2)), (uint8_t) ((g << 2) | (g >> 4)), (uint8_t) ((b << 3) | (b >> 2)) };
		fwrite(rgb, 1, 3, f);
	}
	fclose(f);
}

/* the frame in src -> RGB565 (as the device converts rows) -> all modes */
static void scale_all(void) {
	memcpy(fb565_32, src32, sizeof src32);
	for (int y = 0; y < GBA_H; ++y) gba_scale_row_to565(fb565_32 + y * (GBA_W / 2));
	for (int m = 0; m < GBA_SCALE_MODES; ++m)
		for (uint32_t oy = 0; oy < OH; ++oy)
			gba_scale_line(out32[m] + oy * (OW / 2), fb565, oy, (uint32_t) m);
}

/* run.sh builds the M33 harness with these same words (-DTINT=) */
static const uint32_t TINTS[][2] = { { 0, 96 }, { 128, 96 } };   /* { wash level, warmth } */

/* the frame in src, converted with tint t and area-scaled, into out32[0] */
static void scale_tint(uint32_t t) {
	memcpy(fb565_32, src32, sizeof src32);
	for (int y = 0; y < GBA_H; ++y) gba_scale_row_to565_tint(fb565_32 + y * (GBA_W / 2), t);
	for (uint32_t oy = 0; oy < OH; ++oy) gba_scale_line(out32[0] + oy * (OW / 2), fb565, oy, GBA_SCALE_AREA);
}

/* gpu.h's wash-out + warmth (washed_desaturate_level) on a BGR555 colour, as
 * GB applies it to its palette: to 8 bits, wash, warm, to RGB565 */
static uint16_t tint_ref(uint16_t c, uint32_t level, uint32_t warmth) {
	uint32_t r = c & 31, g = (c >> 5) & 31, b = (c >> 10) & 31;
	r = r << 3 | r >> 2, g = g << 3 | g >> 2, b = b << 3 | b >> 2;
	if (level) {
		const uint32_t grey = (r + g + b) / 3;
		r = (r * (255 - level) + grey * level) / 255;
		g = (g * (255 - level) + grey * level) / 255;
		b = (b * (255 - level) + grey * level) / 255;
	}
	if (warmth) {
		const uint32_t w = warmth >> 2;
		r = r + w > 255 ? 255 : r + w;
		b = b > w ? b - w : 0;
	}
	return (uint16_t) ((r & 0xF8) << 8 | (g & 0xFC) << 3 | b >> 3);
}

/* section 4; returns failures */
static int check_tint(void) {
	static uint32_t row[GBA_W / 2];
	uint16_t *const p = (uint16_t *) row;
	int fast_bad = 0, id_bad = 0, word_bad = 0, emax[3] = { 0, 0, 0 };
	for (uint32_t c = 0; c < 32768; ++c)
		id_bad += gba_scale_tint1(c, 256, 0, 0) != (gba_scale_565x2(c, 0x07C007C0u) & 0xFFFFu);
	for (uint32_t warmth = 0; warmth < 256; ++warmth)
		for (uint32_t level = 0; level < 256; ++level) {
			const uint32_t t = gba_scale_tint_word(level, warmth), kg = t & 0xFFu;
			if (!t) { word_bad += warmth >= 4 || level >= 2; continue; }   /* 0 only when it changes nothing */
			for (uint32_t base = 0; base < 32768; base += GBA_W) {
				for (int i = 0; i < GBA_W; ++i) p[i] = (uint16_t) (base + (uint32_t) i);
				gba_scale_row_to565_tint(row, t);
				for (int i = 0; i < GBA_W; ++i) {
					const uint16_t c = (uint16_t) (base + (uint32_t) i);
					const uint16_t one = (uint16_t) gba_scale_tint1(c, 256 - 3 * kg, kg, (int32_t) (t >> 8));
					fast_bad += one != p[i];
					const uint16_t rf = tint_ref(c, level, warmth);
					const int e[3] = { abs((p[i] >> 11) - (rf >> 11)), abs(((p[i] >> 5) & 63) - ((rf >> 5) & 63)),
					                   abs((p[i] & 31) - (rf & 31)) };
					for (int k = 0; k < 3; ++k)
						if (e[k] > emax[k]) emax[k] = e[k];
				}
			}
		}
	const int ref_bad = emax[0] > 1 || emax[1] > 2 || emax[2] > 1;
	printf("%s tint: fast path %s, tint 0 %s, word %s; vs gpu.h max error R %d/31 G %d/63 B %d/31\n",
	       fast_bad || id_bad || word_bad || ref_bad ? "FAIL" : "PASS", fast_bad ? "DIFFERS" : "== per pixel",
	       id_bad ? "DIFFERS" : "== plain", word_bad ? "0 while on" : "ok", emax[0], emax[1], emax[2]);
	return fast_bad || id_bad || word_bad || ref_bad;
}

/* how much of source pixel s (0..n_src-1) output pixel o covers, 4:3 */
static double cover(int o, int s) {
	double lo = o * 0.75, hi = (o + 1) * 0.75;
	double a = lo > s ? lo : s, b = hi < s + 1 ? hi : s + 1;
	return b > a ? (b - a) / 0.75 : 0;
}

static const int near3[4] = { 0, 0, 1, 2 };   /* nearest: output 4k+j <- source 3k+near3[j] */

typedef struct { double max_abs, sum, n; int bad_x, bad_y; } err_t;

/* channel c (0 R, 1 G, 2 B) of a BGR555 pixel, and of an RGB565 one in 5-bit units */
static double ch555(uint16_t p, int c) { return (p >> (5 * c)) & 31; }
static double ch565(uint16_t p, int c) {
	return c == 0 ? (p >> 11) : c == 1 ? ((p >> 5) & 63) / 2.0 : (p & 31);
}

/* mode m's output against the reference: nearest exactly (as RGB565 of the
 * source), the area modes against coverage-weighted sums */
static int check_frame(int m, err_t *e) {
	const uint16_t *o = (const uint16_t *) out32[m];
	int exact_bad = 0;
	for (int Y = 0; Y < OH; ++Y) {
		for (int X = 0; X < OW; ++X) {
			uint16_t got = o[Y * OW + X];
			if (m == GBA_SCALE_NEAREST) {
				int sy = (Y * 3) >> 2, sx = (X / 4) * 3 + near3[X % 4];
				if (got != fb565[sy * GBA_W + sx]) ++exact_bad;
				continue;
			}
			for (int c = 0; c < 3; ++c) {
				double ref = 0;
				for (int sx = (X * 3) / 4 - 1; sx <= (X * 3) / 4 + 1; ++sx) {
					if (sx < 0 || sx >= GBA_W) continue;
					double wx = cover(X, sx);
					if (wx == 0) continue;
					if (m == GBA_SCALE_AREA_X) {
						ref += wx * ch555(src[((Y * 3) >> 2) * GBA_W + sx], c);
						continue;
					}
					for (int sy = (Y * 3) / 4 - 1; sy <= (Y * 3) / 4 + 1; ++sy) {
						if (sy < 0 || sy >= GBA_H) continue;
						double wy = cover(Y, sy);
						if (wy) ref += wx * wy * ch555(src[sy * GBA_W + sx], c);
					}
				}
				double d = ch565(got, c) - ref;
				if (fabs(d) > e->max_abs) { e->max_abs = fabs(d); e->bad_x = X; e->bad_y = Y; }
				e->sum += d;
				e->n += 1;
			}
		}
	}
	return exact_bad;
}

/* shimmer: a white 1-pixel line (across: a column; down: a row) on black at
 * source position p = 0..3 (a whole pattern and the next one's start); the
 * light per output column/row is the red channel's 5-bit sum along it */
static void shimmer(int m, int down, double *ratio, double *step_min, double *step_max) {
	double light[4], centre[4];
	for (int p = 0; p < 4; ++p) {
		memset(src32, 0, sizeof src32);
		for (int i = 0; i < (down ? GBA_W : GBA_H); ++i) {
			int x = down ? i : 3 + p, y = down ? 3 + p : i;
			src[y * GBA_W + x] = 0x7FFF;
		}
		scale_all();
		const uint16_t *o = (const uint16_t *) out32[m];
		double sum = 0, mom = 0;
		for (int k = 0; k < (down ? OH : OW); ++k) {   /* one output row (across) or column (down) */
			uint16_t px = down ? o[k * OW + 100] : o[100 * OW + k];
			double v = px >> 11;
			sum += v;
			mom += v * k;
		}
		light[p] = sum;
		centre[p] = mom / sum;
	}
	double lo = light[0], hi = light[0];
	for (int p = 1; p < 3; ++p) { if (light[p] < lo) lo = light[p]; if (light[p] > hi) hi = light[p]; }
	*ratio = hi / lo;
	*step_min = 1e9;
	*step_max = 0;
	for (int p = 0; p < 3; ++p) {
		double s = centre[p + 1] - centre[p];
		if (s < *step_min) *step_min = s;
		if (s > *step_max) *step_max = s;
	}
}

int main(int argc, char **argv) {
	const char *outdir = NULL;
	int fail = 0, frames = 0;
	err_t err[GBA_SCALE_MODES];
	memset(err, 0, sizeof err);
	int exact_bad = 0;
	for (int i = 1; i < argc; ++i) {
		if (!strcmp(argv[i], "--out") && i + 1 < argc) { outdir = argv[++i]; continue; }
		if (read_ppm(argv[i])) { fprintf(stderr, "cannot read %s (240x160 P6)\n", argv[i]); return 2; }
		scale_all();
		for (int m = 0; m < GBA_SCALE_MODES; ++m) {
			int bad = check_frame(m, &err[m]);
			exact_bad += bad;
			if (outdir) {
				const char *base = strrchr(argv[i], '/');
				base = base ? base + 1 : argv[i];
				char path[1024];
				snprintf(path, sizeof path, "%s/%.*s_%s.ppm", outdir, (int) (strlen(base) - 4), base, mode_name[m]);
				write_ppm(path, (const uint16_t *) out32[m]);
				/* raw RGB565, for run.sh's compare with the M33 build */
				snprintf(path, sizeof path, "%s/%.*s_%s.565", outdir, (int) (strlen(base) - 4), base, mode_name[m]);
				FILE *f = fopen(path, "wb");
				if (f) { fwrite(out32[m], 1, sizeof out32[m], f); fclose(f); }
			}
		}
		if (outdir) {   /* tinted (section 4), after the modes: scale_tint takes out32[0] */
			const char *base = strrchr(argv[i], '/');
			base = base ? base + 1 : argv[i];
			for (size_t k = 0; k < sizeof TINTS / sizeof TINTS[0]; ++k) {
				const uint32_t t = gba_scale_tint_word(TINTS[k][0], TINTS[k][1]);
				scale_tint(t);
				char path[1024];
				snprintf(path, sizeof path, "%s/%.*s_tint%lu.565", outdir, (int) (strlen(base) - 4), base,
				         (unsigned long) t);
				FILE *f = fopen(path, "wb");
				if (f) { fwrite(out32[0], 1, sizeof out32[0], f); fclose(f); }
			}
		}
		++frames;
	}
	if (frames) {
		printf("%s nearest: %d frames, %s\n", exact_bad ? "FAIL" : "PASS", frames,
		       exact_bad ? "pixels differ from plain nearest" : "identical to plain nearest");
		fail |= exact_bad != 0;
		/* each blend truncates (and 11/32 is 1/3 + 1%): up to a step lost per
		 * blend, two blends deep in GBA_SCALE_AREA's in-between lines */
		for (int m = GBA_SCALE_AREA_X; m <= GBA_SCALE_AREA; ++m) {
			int ok = err[m].max_abs <= (m == GBA_SCALE_AREA ? 2.0 : 1.0) + 1e-9;
			printf("%s %s: vs a floating-point area filter, worst %.2f colour steps (at %d,%d), mean %+.3f\n",
			       ok ? "PASS" : "FAIL", mode_name[m], err[m].max_abs, err[m].bad_x, err[m].bad_y, err[m].sum / err[m].n);
			fail |= !ok;
		}
	}
	/* a flat colour stays exact (11 + 21 = 32) */
	int flat_bad = 0;
	const uint16_t flats[] = { 0x0000, 0x7FFF, 0x1234, 0x5ABD, 0x03E0, 0x7C1F };
	for (unsigned f = 0; f < sizeof flats / sizeof flats[0]; ++f) {
		for (int i = 0; i < GBA_W * GBA_H; ++i) src[i] = flats[f];
		scale_all();
		uint16_t want = (uint16_t) gba_scale_565x2(flats[f], 0x07C007C0u);
		for (int m = 0; m < GBA_SCALE_MODES; ++m)
			for (int i = 0; i < OW * OH; ++i) flat_bad += ((const uint16_t *) out32[m])[i] != want;
	}
	printf("%s flat colours: %s\n", flat_bad ? "FAIL" : "PASS", flat_bad ? "changed" : "exact in every mode");
	fail |= flat_bad != 0;
	/* shimmer */
	for (int down = 0; down < 2; ++down) {
		for (int m = 0; m < GBA_SCALE_MODES; ++m) {
			double ratio, smin, smax;
			shimmer(m, down, &ratio, &smin, &smax);
			int want_steady = m == GBA_SCALE_AREA || (m == GBA_SCALE_AREA_X && !down);
			int ok = !want_steady || ratio < 1.05;
			printf("%s shimmer %-6s %-8s a moving 1-px line's light varies %.2f:1, its centre steps %.2f..%.2f px\n",
			       want_steady ? (ok ? "PASS" : "FAIL") : "info", down ? "down," : "across,", mode_name[m], ratio, smin, smax);
			fail |= !ok;
		}
	}
	fail |= check_tint();
	printf(fail ? "SCALE FAILED\n" : "SCALE ALL PASS\n");
	return fail;
}

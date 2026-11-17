/* GBA PPU, one scanline at a time. In-house code (GPLv3). See gba.h.
 *
 * gba_run_frame() calls gba_ppu_render_line(y) at the start of each visible
 * line's HBlank, so every line sees the registers as they were while it was
 * drawn: HBlank-IRQ and HBlank-DMA effects (battle intros, weather, the
 * scanline wave) work without any register capture.
 *
 * Output: g->frame_buf, RGB555.
 */
#include "gba.h"
#include <string.h>

#define TRANSPARENT 0xFFFFFFFFu

static uint32_t bg_line[4][GBA_W];
static uint32_t obj_line[GBA_W];
static uint8_t  obj_prio[GBA_W];
static uint8_t  obj_semi[GBA_W];
static uint8_t  obj_win[GBA_W];
static uint8_t  win_mask[GBA_W];

static const uint8_t obj_w[3][4] = { { 8, 16, 32, 64 }, { 16, 32, 32, 64 }, { 8, 8, 16, 32 } };
static const uint8_t obj_h[3][4] = { { 8, 16, 32, 64 }, { 8, 8, 16, 32 }, { 16, 32, 32, 64 } };

static inline uint16_t pal16(const gba_t *g, uint32_t i) {
	return (uint16_t) ((g->pal[i * 2] | (g->pal[i * 2 + 1] << 8)) & 0x7FFF);
}
static inline uint16_t vram16(const gba_t *g, uint32_t a) {
	return (uint16_t) (g->vram[a] | (g->vram[a + 1] << 8));
}

/* ---------------------------------------------------------------- BGs */
static void render_text_bg(gba_t *g, int bg, int y) {
	uint16_t cnt = gba_io16(g, REG_BG0CNT + 2u * (uint32_t) bg);
	uint32_t hofs = gba_io16(g, REG_BG0HOFS + 4u * (uint32_t) bg) & 0x1FF;
	uint32_t vofs = gba_io16(g, REG_BG0HOFS + 4u * (uint32_t) bg + 2) & 0x1FF;
	uint32_t charbase = ((cnt >> 2) & 3) * 0x4000u;
	uint32_t sbb = ((cnt >> 8) & 31) * 0x800u;
	int bpp8 = (cnt >> 7) & 1;
	uint32_t w = (cnt & 0x4000) ? 512 : 256, h = (cnt & 0x8000) ? 512 : 256;
	uint16_t mosaic = gba_io16(g, REG_MOSAIC);
	int mh = (cnt & 0x40) ? (mosaic & 0xF) + 1 : 1;
	int mv = (cnt & 0x40) ? ((mosaic >> 4) & 0xF) + 1 : 1;
	int my = y - y % mv;
	uint32_t yy = ((uint32_t) my + vofs) & (h - 1);
	uint32_t *out = bg_line[bg];
	for (int x = 0; x < GBA_W; ++x) {
		int mx = x - x % mh;
		uint32_t xx = ((uint32_t) mx + hofs) & (w - 1);
		uint32_t sb = sbb, tx = xx >> 3, ty = yy >> 3;
		if (tx >= 32) { sb += 0x800; tx -= 32; }
		if (ty >= 32) { sb += (w == 512) ? 0x1000 : 0x800; ty -= 32; }
		uint32_t ma = sb + (ty * 32 + tx) * 2;
		if (ma >= 0x10000) { out[x] = TRANSPARENT; continue; }
		uint16_t e = vram16(g, ma);
		uint32_t tile = e & 0x3FF;
		uint32_t px = xx & 7, py = yy & 7;
		if (e & 0x400) px = 7 - px;
		if (e & 0x800) py = 7 - py;
		uint32_t idx;
		if (bpp8) {
			uint32_t a = charbase + tile * 64 + py * 8 + px;
			idx = a < 0x10000 ? g->vram[a] : 0;
			out[x] = idx ? pal16(g, idx) : TRANSPARENT;
		} else {
			uint32_t a = charbase + tile * 32 + py * 4 + px / 2;
			idx = a < 0x10000 ? (g->vram[a] >> ((px & 1) * 4)) & 0xF : 0;
			out[x] = idx ? pal16(g, (e >> 12) * 16 + idx) : TRANSPARENT;
		}
	}
}

static void render_affine_bg(gba_t *g, int bg, int y) {
	(void) y;
	uint16_t cnt = gba_io16(g, REG_BG0CNT + 2u * (uint32_t) bg);
	uint32_t regs = bg == 2 ? REG_BG2PA : REG_BG3PA;
	int32_t pa = (int16_t) gba_io16(g, regs), pc = (int16_t) gba_io16(g, regs + 4);
	int idx = bg - 2;
	int32_t rx = g->bg_ref_x[idx], ry = g->bg_ref_y[idx];
	uint32_t charbase = ((cnt >> 2) & 3) * 0x4000u;
	uint32_t sbb = ((cnt >> 8) & 31) * 0x800u;
	int32_t size = 128 << (cnt >> 14);
	int wrap = (cnt >> 13) & 1;
	uint16_t mosaic = gba_io16(g, REG_MOSAIC);
	int mh = (cnt & 0x40) ? (mosaic & 0xF) + 1 : 1;
	uint32_t *out = bg_line[bg];
	for (int x = 0; x < GBA_W; ++x) {
		int mx = x - x % mh;
		int32_t px = (rx + pa * mx) >> 8, py = (ry + pc * mx) >> 8;
		if (wrap) {
			px &= size - 1;
			py &= size - 1;
		} else if (px < 0 || py < 0 || px >= size || py >= size) {
			out[x] = TRANSPARENT;
			continue;
		}
		uint32_t tile = g->vram[sbb + (uint32_t) (py >> 3) * (uint32_t) (size >> 3) + (uint32_t) (px >> 3)];
		uint32_t a = charbase + tile * 64 + (uint32_t) (py & 7) * 8 + (uint32_t) (px & 7);
		uint32_t c = a < 0x10000 ? g->vram[a] : 0;
		out[x] = c ? pal16(g, c) : TRANSPARENT;
	}
}

static void render_bitmap_bg(gba_t *g, int mode, int y) {
	(void) y;
	int32_t pa = (int16_t) gba_io16(g, REG_BG2PA), pc = (int16_t) gba_io16(g, REG_BG2PA + 4);
	int32_t rx = g->bg_ref_x[0], ry = g->bg_ref_y[0];
	uint16_t dc = gba_io16(g, REG_DISPCNT);
	uint32_t page = (dc & 0x10) ? 0xA000 : 0;
	int bw = mode == 5 ? 160 : 240, bh = mode == 5 ? 128 : 160;
	uint32_t *out = bg_line[2];
	for (int x = 0; x < GBA_W; ++x) {
		int32_t px = (rx + pa * x) >> 8, py = (ry + pc * x) >> 8;
		if (px < 0 || py < 0 || px >= bw || py >= bh) {
			out[x] = TRANSPARENT;
			continue;
		}
		if (mode == 3) {
			out[x] = vram16(g, (uint32_t) (py * 240 + px) * 2) & 0x7FFF;
		} else if (mode == 4) {
			uint32_t c = g->vram[page + (uint32_t) (py * 240 + px)];
			out[x] = c ? pal16(g, c) : TRANSPARENT;
		} else {
			out[x] = vram16(g, page + (uint32_t) (py * 160 + px) * 2) & 0x7FFF;
		}
	}
}

/* ---------------------------------------------------------------- OBJs */
static void render_objs(gba_t *g, int y) {
	uint16_t dc = gba_io16(g, REG_DISPCNT);
	int one_d = (dc >> 6) & 1;
	int bitmap_mode = (dc & 7) >= 3;
	uint16_t mosaic = gba_io16(g, REG_MOSAIC);
	int omh = ((mosaic >> 8) & 0xF) + 1, omv = ((mosaic >> 12) & 0xF) + 1;
	for (int i = 0; i < 128; ++i) {
		const uint8_t *o = g->oam + i * 8;
		uint16_t a0 = (uint16_t) (o[0] | (o[1] << 8));
		uint16_t a1 = (uint16_t) (o[2] | (o[3] << 8));
		uint16_t a2 = (uint16_t) (o[4] | (o[5] << 8));
		int affine = (a0 >> 8) & 1;
		if (!affine && (a0 & 0x200)) {
			continue;  /* disabled */
		}
		int shape = a0 >> 14, sz = a1 >> 14;
		if (shape == 3) {
			continue;
		}
		int mode = (a0 >> 10) & 3;
		if (mode == 3) {
			continue;
		}
		int w = obj_w[shape][sz], h = obj_h[shape][sz];
		int dbl = affine && (a0 & 0x200);
		int bw = dbl ? w * 2 : w, bh = dbl ? h * 2 : h;
		int sy = a0 & 0xFF;
		if (sy >= 160) {
			sy -= 256;
		}
		int ly = y;
		if (a0 & 0x1000) {
			ly = y - y % omv;  /* OBJ mosaic, vertical */
		}
		int row = ly - sy;
		if (row < 0 || row >= bh) {
			/* sprites wrapping past line 255 */
			row = ly - (sy + 256);
			if (row < 0 || row >= bh) {
				continue;
			}
		}
		int sx = a1 & 0x1FF;
		if (sx >= 240) {
			sx -= 512;
		}
		int bpp8 = (a0 >> 13) & 1;
		uint32_t tile = a2 & 0x3FF;
		if (bitmap_mode && tile < 512) {
			continue;
		}
		int prio = (a2 >> 10) & 3;
		uint32_t palbank = a2 >> 12;
		int32_t pa = 0x100, pb = 0, pc = 0, pd = 0x100;
		if (affine) {
			const uint8_t *p = g->oam + ((a1 >> 9) & 31) * 32;
			pa = (int16_t) (p[6] | (p[7] << 8));
			pb = (int16_t) (p[14] | (p[15] << 8));
			pc = (int16_t) (p[22] | (p[23] << 8));
			pd = (int16_t) (p[30] | (p[31] << 8));
		}
		uint32_t tstride = one_d ? (uint32_t) (w / 8) * (bpp8 ? 2u : 1u) : 32u;
		for (int dx = 0; dx < bw; ++dx) {
			int x = sx + dx;
			if (x < 0 || x >= GBA_W) {
				continue;
			}
			int tx, ty;
			if (affine) {
				int cx = dx - bw / 2, cy = row - bh / 2;
				tx = ((pa * cx + pb * cy) >> 8) + w / 2;
				ty = ((pc * cx + pd * cy) >> 8) + h / 2;
				if (tx < 0 || ty < 0 || tx >= w || ty >= h) {
					continue;
				}
			} else {
				int ddx = dx;
				if (a0 & 0x1000) {
					ddx = dx - (x % omh);  /* OBJ mosaic, horizontal */
					if (ddx < 0) ddx = 0;
				}
				tx = (a1 & 0x1000) ? w - 1 - ddx : ddx;
				ty = (a1 & 0x2000) ? h - 1 - row : row;
			}
			uint32_t t = tile + (uint32_t) (ty >> 3) * tstride + (uint32_t) (tx >> 3) * (bpp8 ? 2u : 1u);
			uint32_t c;
			if (bpp8) {
				uint32_t a = 0x10000 + (t & 0x3FF) * 32 + (uint32_t) (ty & 7) * 8 + (uint32_t) (tx & 7);
				uint32_t idx = g->vram[a];
				if (!idx) continue;
				c = pal16(g, 256 + idx);
			} else {
				uint32_t a = 0x10000 + (t & 0x3FF) * 32 + (uint32_t) (ty & 7) * 4 + (uint32_t) (tx & 7) / 2;
				uint32_t idx = (g->vram[a] >> ((tx & 1) * 4)) & 0xF;
				if (!idx) continue;
				c = pal16(g, 256 + palbank * 16 + idx);
			}
			if (mode == 2) {
				obj_win[x] = 1;
				continue;
			}
			if (obj_line[x] == TRANSPARENT || prio < obj_prio[x]) {
				obj_line[x] = c;
				obj_prio[x] = (uint8_t) prio;
				obj_semi[x] = mode == 1;
			}
		}
	}
}

/* ---------------------------------------------------------------- windows */
static int in_range(int v, int a, int b, int max) {
	if (b > max || a > b) {
		b = max;  /* hardware rule for out-of-range / inverted limits */
		if (a > b) return 0;
	}
	return v >= a && v < b;
}

static void build_windows(gba_t *g, int y) {
	uint16_t dc = gba_io16(g, REG_DISPCNT);
	if (!(dc & 0xE000)) {
		memset(win_mask, 0x3F, sizeof(win_mask));
		return;
	}
	uint16_t winin = gba_io16(g, REG_WININ), winout = gba_io16(g, REG_WINOUT);
	int in0 = 0, in1 = 0;
	if (dc & 0x2000) {
		uint16_t v = gba_io16(g, REG_WIN0V);
		in0 = in_range(y, v >> 8, v & 0xFF, 160);
	}
	if (dc & 0x4000) {
		uint16_t v = gba_io16(g, REG_WIN1V);
		in1 = in_range(y, v >> 8, v & 0xFF, 160);
	}
	uint16_t h0 = gba_io16(g, REG_WIN0H), h1 = gba_io16(g, REG_WIN1H);
	for (int x = 0; x < GBA_W; ++x) {
		uint8_t m = winout & 0x3F;
		if ((dc & 0x8000) && obj_win[x]) {
			m = (winout >> 8) & 0x3F;
		}
		if (in1 && in_range(x, h1 >> 8, h1 & 0xFF, 240)) {
			m = (winin >> 8) & 0x3F;
		}
		if (in0 && in_range(x, h0 >> 8, h0 & 0xFF, 240)) {
			m = winin & 0x3F;
		}
		win_mask[x] = m;
	}
}

/* ---------------------------------------------------------------- compose */
static inline uint16_t blend_alpha(uint32_t a, uint32_t b, int eva, int evb) {
	int r = (((int) (a & 31) * eva) + ((int) (b & 31) * evb)) >> 4;
	int gg = (((int) ((a >> 5) & 31) * eva) + ((int) ((b >> 5) & 31) * evb)) >> 4;
	int bl = (((int) ((a >> 10) & 31) * eva) + ((int) ((b >> 10) & 31) * evb)) >> 4;
	if (r > 31) r = 31;
	if (gg > 31) gg = 31;
	if (bl > 31) bl = 31;
	return (uint16_t) (r | (gg << 5) | (bl << 10));
}

static inline uint16_t brighten(uint32_t a, int evy) {
	int r = a & 31, gg = (a >> 5) & 31, b = (a >> 10) & 31;
	r += ((31 - r) * evy) >> 4;
	gg += ((31 - gg) * evy) >> 4;
	b += ((31 - b) * evy) >> 4;
	return (uint16_t) (r | (gg << 5) | (b << 10));
}

static inline uint16_t darken(uint32_t a, int evy) {
	int r = a & 31, gg = (a >> 5) & 31, b = (a >> 10) & 31;
	r -= (r * evy) >> 4;
	gg -= (gg * evy) >> 4;
	b -= (b * evy) >> 4;
	return (uint16_t) (r | (gg << 5) | (b << 10));
}

void gba_ppu_render_line(gba_t *g, int y) {
	uint16_t *out = g->frame_buf + y * GBA_W;
	uint16_t dc = gba_io16(g, REG_DISPCNT);
	if (dc & 0x80) { /* forced blank */
		for (int x = 0; x < GBA_W; ++x) out[x] = 0x7FFF;
		return;
	}
	int mode = dc & 7;
	int bg_on[4] = { 0, 0, 0, 0 };
	for (int i = 0; i < 4; ++i) {
		bg_on[i] = (dc >> (8 + i)) & 1;
	}
	switch (mode) {
	case 0:
		for (int i = 0; i < 4; ++i) if (bg_on[i]) render_text_bg(g, i, y);
		break;
	case 1:
		if (bg_on[0]) render_text_bg(g, 0, y);
		if (bg_on[1]) render_text_bg(g, 1, y);
		if (bg_on[2]) render_affine_bg(g, 2, y);
		bg_on[3] = 0;
		break;
	case 2:
		bg_on[0] = bg_on[1] = 0;
		if (bg_on[2]) render_affine_bg(g, 2, y);
		if (bg_on[3]) render_affine_bg(g, 3, y);
		break;
	case 3: case 4: case 5:
		bg_on[0] = bg_on[1] = bg_on[3] = 0;
		if (bg_on[2]) render_bitmap_bg(g, mode, y);
		break;
	default:
		bg_on[0] = bg_on[1] = bg_on[2] = bg_on[3] = 0;
		break;
	}
	for (int x = 0; x < GBA_W; ++x) {
		obj_line[x] = TRANSPARENT;
		obj_win[x] = 0;
		obj_semi[x] = 0;
		obj_prio[x] = 4;
	}
	if (dc & 0x1000) {
		render_objs(g, y);
	}
	build_windows(g, y);

	int bg_prio[4];
	for (int i = 0; i < 4; ++i) {
		bg_prio[i] = gba_io16(g, REG_BG0CNT + 2u * (uint32_t) i) & 3;
	}
	uint16_t bld = gba_io16(g, REG_BLDCNT), ba = gba_io16(g, REG_BLDALPHA);
	int bmode = (bld >> 6) & 3;
	int eva = ba & 0x1F, evb = (ba >> 8) & 0x1F, evy = gba_io16(g, REG_BLDY) & 0x1F;
	if (eva > 16) eva = 16;
	if (evb > 16) evb = 16;
	if (evy > 16) evy = 16;
	uint32_t backdrop = pal16(g, 0);

	for (int x = 0; x < GBA_W; ++x) {
		uint8_t m = win_mask[x];
		int layer[2] = { 5, 5 };
		uint32_t col[2] = { backdrop, backdrop };
		int found = 0;
		for (int p = 0; p < 4 && found < 2; ++p) {
			if ((m & 0x10) && obj_line[x] != TRANSPARENT && obj_prio[x] == p) {
				layer[found] = 4;
				col[found] = obj_line[x];
				++found;
			}
			for (int b = 0; b < 4 && found < 2; ++b) {
				if (bg_on[b] && bg_prio[b] == p && (m & (1 << b)) && bg_line[b][x] != TRANSPARENT) {
					layer[found] = b;
					col[found] = bg_line[b][x];
					++found;
				}
			}
		}
		uint32_t c = col[0];
		int top_target = (bld >> layer[0]) & 1;
		int second_target = (bld >> (8 + layer[1])) & 1;
		if (layer[0] == 4 && obj_semi[x] && second_target) {
			c = blend_alpha(col[0], col[1], eva, evb);
		} else if ((m & 0x20) && top_target) {
			if (bmode == 1 && second_target) {
				c = blend_alpha(col[0], col[1], eva, evb);
			} else if (bmode == 2) {
				c = brighten(col[0], evy);
			} else if (bmode == 3) {
				c = darken(col[0], evy);
			}
		}
		out[x] = (uint16_t) c;
	}
}

void gba_ppu_vblank_latch(gba_t *g) {
	for (int i = 0; i < 2; ++i) {
		uint32_t xo = i ? REG_BG3X : REG_BG2X, yo = i ? REG_BG3Y : REG_BG2Y;
		uint32_t xv = gba_io16(g, xo) | ((uint32_t) gba_io16(g, xo + 2) << 16);
		uint32_t yv = gba_io16(g, yo) | ((uint32_t) gba_io16(g, yo + 2) << 16);
		g->bg_ref_x[i] = (int32_t) (xv << 4) >> 4;
		g->bg_ref_y[i] = (int32_t) (yv << 4) >> 4;
	}
}

void gba_ppu_affine_line_step(gba_t *g) {
	g->bg_ref_x[0] += (int16_t) gba_io16(g, REG_BG2PA + 2);
	g->bg_ref_y[0] += (int16_t) gba_io16(g, REG_BG2PA + 6);
	g->bg_ref_x[1] += (int16_t) gba_io16(g, REG_BG3PA + 2);
	g->bg_ref_y[1] += (int16_t) gba_io16(g, REG_BG3PA + 6);
}

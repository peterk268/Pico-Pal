/* GBA PPU, one scanline at a time. In-house code (GPLv3). See gba.h.
 *
 * Each visible line is drawn from a capture of the registers it needs, taken
 * at the start of its HBlank (gba_ppu_capture_line), so HBlank-IRQ and
 * HBlank-DMA effects (battle intros, weather, the scanline wave) come out
 * right. gba_ppu_render_line draws at once; with a deferred PPU another core
 * draws later from the capture (gba.h, gba_ppu_defer_t).
 *
 * Output: the frame (gba_frame_row: one piece, or two), RGB555. One instance:
 * only one core draws.
 */
#include "gba.h"
#include <string.h>

#define TRANSPARENT 0xFFFFFFFFu
#define OBJ_NONE    0xFFFFu              /* no sprite pixel (colours are 15-bit) */

/* the line being drawn: its registers (DISPCNT..BLDY) and affine reference points */
static const gba_ppu_line_t *ppl;
/* always inlined: an out-of-line copy lands in flash, which core1 must not run
 * (an optimize("Os") caller got one: tools/gba_host/core1_flash_check.py) */
static inline __attribute__((always_inline)) uint16_t lio16(uint32_t off) {
	return (uint16_t) (ppl->io[off] | (ppl->io[off + 1] << 8));
}

/* gba.h: lets the drawing core feed the display between the parts of a line */
void (*gba_ppu_yield)(void);
#define PPU_YIELD() do { if (gba_ppu_yield) gba_ppu_yield(); } while (0)

/* The per-line scratch arrays are in the core's state slice (GBA_BSS): zeroed
 * when a session copies the slice in, never kept across sessions. */
static uint32_t bg_line[4][GBA_W] GBA_BSS(bg_line);   /* only the mosaic and bitmap BG paths (their code is in flash: rare) */
static uint16_t obj_line[GBA_W] GBA_BSS(obj_line);
static uint8_t  obj_prio[GBA_W] GBA_BSS(obj_prio);
static uint8_t  obj_semi[GBA_W] GBA_BSS(obj_semi);
static uint8_t  obj_win[GBA_W] GBA_BSS(obj_win);
/* Columns the sprite arrays may hold anything in; outside them they're clear
 * (OBJ_NONE, priority 4, no window, not semi). Starts as the whole line: the
 * zeroed arrays would read as black priority-0 sprite pixels. These three
 * have initialisers, so they stay in .data and gba_ppu_reset puts them back:
 * the arrays they describe are zeroed again by every session. */
static int      obj_lo = 0, obj_hi = GBA_W;
static uint8_t  obj_cand[128] GBA_BSS(obj_cand);       /* entries that can appear on some line, in OAM order */
static int      obj_ncand = -1;          /* -1: build on first use */
static uint32_t obj_gen;                 /* the gba_ppu_oam_gen it was built from */
volatile uint32_t gba_ppu_oam_gen;       /* gba.h */
static int8_t   obj_top;                 /* the frame extent it was built for (gba_ppu_tall) */
static uint8_t  obj_bot;
static uint8_t  win_mask[GBA_W] GBA_BSS(win_mask);

/* The compose stack. BGs paint into it back to front; the top colour is the
 * output row itself. lp = layer (0-3 BG, 4 OBJ, 5 backdrop) | priority << 4.
 * The second layer is kept only on lines that can alpha-blend. */
static uint8_t  top_lp[GBA_W] GBA_BSS(top_lp);
static uint16_t sec_c[GBA_W] GBA_BSS(sec_c);
static uint8_t  sec_lp[GBA_W] GBA_BSS(sec_lp);

void gba_ppu_reset(void) {
	obj_lo = 0;
	obj_hi = GBA_W;
	obj_ncand = -1;
}
#define LP_BACKDROP (5 | 4 << 4)

/* The sprite size tables in the code slice (GBA_HOT: SRAM for the session):
 * the PPU runs on core1 on the device, which must never read flash -- there
 * a read waits behind core0's flash/PSRAM traffic, the whole map load long
 * (docs/gba-emerald.md, run 55) */
static const uint8_t GBA_HOT(obj_w)[3][4] = { { 8, 16, 32, 64 }, { 16, 32, 32, 64 }, { 8, 8, 16, 32 } };
/* obj_h indexed by shape << 2 | size, 0 for shape 3 (not drawn) */
static const uint8_t GBA_HOT(obj_hs)[16] = { 8, 16, 32, 64, 8, 8, 16, 32, 16, 32, 32, 64, 0, 0, 0, 0 };

/* memset for the line buffers, in SRAM: newlib's memset is in flash (above).
 * Same bytes as memset; the empty asm keeps GCC from turning the loops back
 * into a call to it. Four words a step in the middle, as newlib's does
 * (run 55's two cost ~1% of a frame more than memset; the M33 model). */
#if defined(__GNUC__) && !defined(__clang__)
#define PPU_NOCLONE noclone,   /* (GCC made a constant-argument copy of it) */
#define PPU_SMALL optimize("Os"),   /* rare or once-a-frame code: size over speed (the code slice) */
#else
#define PPU_NOCLONE
#define PPU_SMALL
#endif
static __attribute__((PPU_NOCLONE noinline)) void GBA_HOT(ppu_fill)(uint8_t *d, uint32_t v, uint32_t n) {
	v = (v & 0xFFu) * 0x01010101u;
	for (; n && ((uintptr_t) d & 3u); --n) {
		*d++ = (uint8_t) v;
		__asm__ volatile("" ::: "memory");
	}
	uint32_t *w = (uint32_t *) (void *) d;
	for (; n >= 16; n -= 16, w += 4) {
		w[0] = v;
		w[1] = v;
		w[2] = v;
		w[3] = v;
		__asm__ volatile("" ::: "memory");
	}
	for (; n >= 4; n -= 4, w++) {
		*w = v;
		__asm__ volatile("" ::: "memory");
	}
	for (d = (uint8_t *) w; n; --n) {
		*d++ = (uint8_t) v;
		__asm__ volatile("" ::: "memory");
	}
}

/* VRAM, palette and OAM are little-endian byte arrays and so are both hosts
 * (M33, x86/arm64): whole-halfword/word loads read the same values as the
 * byte-assembled ones, in one access */
static inline uint16_t pal16(const gba_t *g, uint32_t i) {
	uint16_t v;
	memcpy(&v, g->pal + i * 2, 2);
	return (uint16_t) (v & 0x7FFF);
}
/* colour idx of a 16-colour bank (bank = pal + 32 * n): pal16 with the bank's
 * address taken once per tile instead of per pixel */
static inline uint16_t bank16(const uint8_t *bank, uint32_t idx) {
	uint16_t v;
	memcpy(&v, bank + idx * 2, 2);
	return (uint16_t) (v & 0x7FFF);
}
static inline uint16_t vram16(const gba_t *g, uint32_t a) {
	uint16_t v;
	memcpy(&v, g->vram + a, 2);
	return v;
}
static inline uint32_t vram32(const gba_t *g, uint32_t a) {
	uint32_t v;
	memcpy(&v, g->vram + a, 4);
	return v;
}

/* ---------------------------------------------------------------- BGs */
/* Paint one opaque pixel of a layer onto the compose stack (top: the output
 * row). TWO keeps the layer underneath; WIN applies the window mask (both
 * constants at every call site, so each painter compiles several ways); chk
 * (front to back, below) skips a pixel a front layer already has. */
#define PAINT(x, c, lp) do { \
	if (WIN && !(win_mask[x] & bit)) break; \
	if (chk && top_lp[x] != LP_BACKDROP) break; \
	if (TWO) { sec_c[x] = top[x]; sec_lp[x] = top_lp[x]; } \
	top[x] = (uint16_t) (c); \
	top_lp[x] = (lp); \
} while (0)

/* Front to back (lines that can't blend: paint_bgs_1). The frontmost opaque,
 * window-visible pixel wins either way, so painting front to back and
 * skipping pixels already taken gives the same row as painting back to front
 * and overwriting -- without painting the ~2.2x the overworld's layers
 * overlap (the bottom one is fully opaque and mostly hidden). top_lp still
 * at LP_BACKDROP = no layer has the pixel yet (a BG's lp is at most 0x33). A
 * text span 8 pixels wide that's all taken costs no map or tile fetch. */
#define LP_FREE4 (LP_BACKDROP * 0x01010101u)
static inline int lp_any_free(uint32_t four) {   /* a byte of four == LP_BACKDROP */
	uint32_t v = four ^ LP_FREE4;
	return ((v - 0x01010101u) & ~v & 0x80808080u) != 0;
}
static inline int row4_opaque(uint32_t row) {    /* no 0 nibble: all 8 pixels opaque */
	return ((row - 0x11111111u) & ~row & 0x88888888u) == 0;
}

/* Does text BG bg paint nothing on line y? True when its map row there --
 * all 32 entries (64 with a 512-wide map) -- is zero (tile 0, palette 0, no
 * flips) and tile 0's row is empty; entries past 64 KB count as transparent
 * in the spans anyway. The row as paint_layer / paint_text work it out (the
 * scroll, vertical mosaic, a 512-tall map's lower half). The field's BG0 (the
 * text window) and a battle's unused layers are like that on most lines:
 * 3,000-14,000 empty spans a frame, each a map and a tile fetch (run 57). Such
 * a layer is left off the line (gba_ppu_draw_line): an empty layer changes
 * nothing in either painter, the windows or the blend. */
static __attribute__((PPU_SMALL PPU_NOCLONE noinline)) int GBA_HOT(text_line_empty)(const gba_t *g, int bg, int y) {
	const uint16_t cnt = lio16(REG_BG0CNT + 2u * (uint32_t) bg);
	const uint32_t vofs = lio16(REG_BG0HOFS + 4u * (uint32_t) bg + 2) & 0x1FF;
	const uint32_t h = (cnt & 0x8000) ? 512 : 256, wide = (cnt & 0x4000) != 0;
	int my = y;
	if (cnt & 0x40) {
		const int mv = ((lio16(REG_MOSAIC) >> 4) & 0xF) + 1;
		my = y - y % mv;
	}
	const uint32_t yy = ((uint32_t) my + vofs) & (h - 1);
	uint32_t ty = yy >> 3, row_a = ((cnt >> 8) & 31) * 0x800u;
	if (ty >= 32) { row_a += wide ? 0x1000 : 0x800; ty -= 32; }
	row_a += ty * 64u;
	/* out at the first entry in use: a layer with something on the line (the
	 * field's BG2, on every line) costs a load or two */
	for (uint32_t k = 0; k < 64u; k += 4u)
		if (vram32(g, row_a + k) | (wide ? vram32(g, row_a + 0x800u + k) : 0u)) return 0;
	const uint32_t cb = ((cnt >> 2) & 3) * 0x4000u, py = yy & 7;
	return !((cnt & 0x80) ? vram32(g, cb + py * 8u) | vram32(g, cb + py * 8u + 4u) : vram32(g, cb + py * 4u));
}

/* Text BG without mosaic: one map entry and one tile row per 8-pixel span;
 * transparent pixels paint nothing, so an empty tile row costs nothing per
 * pixel. Same addresses and out-of-VRAM rules as render_text_bg (map entry
 * past 64 KB: transparent; tile data past 64 KB: index 0). Front to back,
 * taken = a front layer may have painted something on this line (until one
 * has, nothing needs checking); returns whether this one may have. */
static inline __attribute__((always_inline)) int paint_text(gba_t *g, int bg, uint32_t yy, uint16_t *top,
                                                            uint8_t lp, const int TWO, const int WIN,
                                                            const int F2B, int taken) {
	int painted = 0;
	uint16_t cnt = lio16(REG_BG0CNT + 2u * (uint32_t) bg);
	uint32_t hofs = lio16(REG_BG0HOFS + 4u * (uint32_t) bg) & 0x1FF;
	uint32_t charbase = ((cnt >> 2) & 3) * 0x4000u;
	uint32_t sbb = ((cnt >> 8) & 31) * 0x800u;
	uint32_t w = (cnt & 0x4000) ? 512 : 256;
	uint8_t bit = (uint8_t) (1u << bg);
	uint32_t ty = yy >> 3, py0 = yy & 7;
	uint32_t sb_y = sbb;
	if (ty >= 32) { sb_y += (w == 512) ? 0x1000 : 0x800; ty -= 32; }
	const uint8_t *vram = g->vram;
	int x = 0;
	uint32_t xx = hofs & (w - 1);
	while (x < GBA_W) {
		uint32_t px0 = xx & 7;
		int n = 8 - (int) px0;
		if (n > GBA_W - x) n = GBA_W - x;
		/* front to back: a span all taken is skipped before any fetch, one all
		 * free paints as usual, and only a part-taken one checks per pixel */
		int chk = 0, skip = 0;
		if (F2B && taken) {
			if (n == 8) {
				uint32_t l0, l1;
				memcpy(&l0, top_lp + x, 4);
				memcpy(&l1, top_lp + x + 4, 4);
				if (l0 != LP_FREE4 || l1 != LP_FREE4) {
					if (lp_any_free(l0) || lp_any_free(l1)) chk = 1;
					else skip = 1;
				}
			} else {
				chk = 1;
			}
		}
		uint32_t sb = sb_y, tx = xx >> 3;
		if (tx >= 32) { sb += 0x800; tx -= 32; }
		uint32_t ma = sb + (ty * 32 + tx) * 2;
		if (!skip && ma < 0x10000) {
			uint16_t e = vram16(g, ma);
			uint32_t tile = e & 0x3FF;
			uint32_t py = (e & 0x800) ? 7 - py0 : py0;
			if (cnt & 0x80) {
				uint32_t a = charbase + tile * 64 + py * 8;   /* 8-aligned: all 8 in or all out */
				if (a < 0x10000 && (vram32(g, a) | vram32(g, a + 4))) {
					const uint8_t *row = vram + a;
					int hf = (e & 0x400) != 0;
					painted = 1;
					for (int i = 0; i < n; ++i) {
						uint32_t px = px0 + (uint32_t) i;
						uint32_t idx = row[hf ? 7 - px : px];
						if (idx) PAINT(x + i, pal16(g, idx), lp);
					}
				}
			} else {
				uint32_t a = charbase + tile * 32 + py * 4;   /* 4-aligned */
				uint32_t row = a < 0x10000 ? vram32(g, a) : 0;
				if (row) {
					if (e & 0x400) {   /* h-flip: reverse the 8 nibbles once */
						row = __builtin_bswap32(row);
						row = ((row >> 4) & 0x0F0F0F0Fu) | ((row & 0x0F0F0F0Fu) << 4);
					}
					const uint8_t *bank = g->pal + (uint32_t) (e >> 12) * 32u;   /* the tile's 16 colours */
					painted = 1;
					if (n == 8 && !TWO && !WIN && !chk && row4_opaque(row)) {
						/* 8 opaque pixels onto 8 free ones (the commonest span:
						 * ground and walls): no test per pixel, and the layer
						 * byte 4 pixels at a time */
						for (int i = 0; i < 8; ++i, row >>= 4) top[x + i] = bank16(bank, row & 0xF);
						const uint32_t lp4 = lp * 0x01010101u;
						memcpy(top_lp + x, &lp4, 4);
						memcpy(top_lp + x + 4, &lp4, 4);
					} else if (n == 8) {
						/* a whole span (every one but a line's first and last
						 * when the scroll isn't 8-aligned): unrolled with no
						 * per-pixel length test */
						for (int i = 0; i < 8; ++i, row >>= 4) {
							uint32_t idx = row & 0xF;
							if (idx) PAINT(x + i, bank16(bank, idx), lp);
						}
					} else {
						row >>= px0 * 4;
						for (int i = 0; i < n; ++i, row >>= 4) {
							uint32_t idx = row & 0xF;
							if (idx) PAINT(x + i, bank16(bank, idx), lp);
						}
					}
				}
			}
		}
		x += n;
		xx = (xx + (uint32_t) n) & (w - 1);
	}
	return painted;
}

/* Affine BG without mosaic, stepped by pa/pc (the same int32 values as
 * rx + pa*x) */
static inline __attribute__((always_inline)) void paint_affine(gba_t *g, int bg, uint16_t *top, uint8_t lp,
                                                               const int TWO, const int WIN, const int F2B) {
	const int chk = 0;   /* front to back: checked before the texel fetch instead */
	uint16_t cnt = lio16(REG_BG0CNT + 2u * (uint32_t) bg);
	uint32_t regs = bg == 2 ? REG_BG2PA : REG_BG3PA;
	int32_t pa = (int16_t) lio16(regs), pc = (int16_t) lio16(regs + 4);
	int32_t ax = ppl->ref_x[bg - 2], ay = ppl->ref_y[bg - 2];
	uint32_t charbase = ((cnt >> 2) & 3) * 0x4000u;
	uint32_t sbb = ((cnt >> 8) & 31) * 0x800u;
	int32_t size = 128 << (cnt >> 14);
	uint32_t tiles_w = (uint32_t) (size >> 3);
	int wrap = (cnt >> 13) & 1;
	uint8_t bit = (uint8_t) (1u << bg);
	const uint8_t *vram = g->vram;
	for (int x = 0; x < GBA_W; ++x, ax += pa, ay += pc) {
		if (F2B && top_lp[x] != LP_BACKDROP) continue;   /* a front layer has it */
		int32_t px = ax >> 8, py = ay >> 8;
		if (wrap) {
			px &= size - 1;
			py &= size - 1;
		} else if ((uint32_t) px >= (uint32_t) size || (uint32_t) py >= (uint32_t) size) {
			continue;
		}
		uint32_t tile = vram[sbb + (uint32_t) (py >> 3) * tiles_w + (uint32_t) (px >> 3)];
		uint32_t a = charbase + tile * 64 + (uint32_t) (py & 7) * 8 + (uint32_t) (px & 7);
		uint32_t c = a < 0x10000 ? vram[a] : 0;
		if (c) PAINT(x, pal16(g, c), lp);
	}
}

/* a BG already rendered into bg_line (mosaic, bitmap modes) */
static inline __attribute__((always_inline)) void paint_line(int bg, uint16_t *top, uint8_t lp,
                                                             const int TWO, const int WIN, const int F2B) {
	const int chk = 0;
	uint8_t bit = (uint8_t) (1u << bg);
	const uint32_t *src = bg_line[bg];
	for (int x = 0; x < GBA_W; ++x) {
		if (F2B && top_lp[x] != LP_BACKDROP) continue;   /* a front layer has it */
		uint32_t c = src[x];
		if (c != TRANSPARENT) PAINT(x, c, lp);
	}
}

/* sprite pixels of priority p (only lines that can blend: elsewhere the
 * sprite goes on top in the final pass) */
static inline __attribute__((always_inline)) void paint_objs(int p, uint16_t *top, const int WIN) {
	const int TWO = 1, chk = 0;
	uint8_t bit = 0x10, lp = (uint8_t) (4 | p << 4);
	for (int x = obj_lo; x < obj_hi; ++x) {
		if (obj_line[x] != OBJ_NONE && obj_prio[x] == p) PAINT(x, obj_line[x], lp);
	}
}

/* The per-pixel renderers into bg_line: only BGs with a horizontal mosaic, and
 * the bitmap modes. Rare (Emerald draws its scenes with the painters above),
 * so not GBA_HOT: their ~1.3 KB in SRAM bought back EWRAM's fourth SRAM page
 * after run 15. */
static __attribute__((noinline)) void render_text_bg(gba_t *g, int bg, int y) {
	uint16_t cnt = lio16(REG_BG0CNT + 2u * (uint32_t) bg);
	uint32_t hofs = lio16(REG_BG0HOFS + 4u * (uint32_t) bg) & 0x1FF;
	uint32_t vofs = lio16(REG_BG0HOFS + 4u * (uint32_t) bg + 2) & 0x1FF;
	uint32_t charbase = ((cnt >> 2) & 3) * 0x4000u;
	uint32_t sbb = ((cnt >> 8) & 31) * 0x800u;
	int bpp8 = (cnt >> 7) & 1;
	uint32_t w = (cnt & 0x4000) ? 512 : 256, h = (cnt & 0x8000) ? 512 : 256;
	uint16_t mosaic = lio16(REG_MOSAIC);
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

static __attribute__((noinline)) void render_affine_bg(gba_t *g, int bg, int y) {
	(void) y;
	uint16_t cnt = lio16(REG_BG0CNT + 2u * (uint32_t) bg);
	uint32_t regs = bg == 2 ? REG_BG2PA : REG_BG3PA;
	int32_t pa = (int16_t) lio16(regs), pc = (int16_t) lio16(regs + 4);
	int idx = bg - 2;
	int32_t rx = ppl->ref_x[idx], ry = ppl->ref_y[idx];
	uint32_t charbase = ((cnt >> 2) & 3) * 0x4000u;
	uint32_t sbb = ((cnt >> 8) & 31) * 0x800u;
	int32_t size = 128 << (cnt >> 14);
	int wrap = (cnt >> 13) & 1;
	uint16_t mosaic = lio16(REG_MOSAIC);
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

static __attribute__((noinline)) void render_bitmap_bg(gba_t *g, int mode, int y) {
	(void) y;
	int32_t pa = (int16_t) lio16(REG_BG2PA), pc = (int16_t) lio16(REG_BG2PA + 4);
	int32_t rx = ppl->ref_x[0], ry = ppl->ref_y[0];
	uint16_t dc = lio16(REG_DISPCNT);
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
/* The candidate list, from OAM attributes 0-1 (render_objs, below): rebuilt
 * only when OAM changes, so about once a frame (it is written in VBlank) --
 * for size, not speed (the code slice's budget). */
static __attribute__((PPU_SMALL noinline)) void GBA_HOT(obj_cand_build)(const uint8_t *oam, int top, int bot) {
	obj_ncand = 0;
	obj_top = (int8_t) top;
	obj_bot = (uint8_t) bot;
	obj_gen = gba_ppu_oam_gen;
	for (int i = 0; i < 128; ++i) {
		uint32_t w01;
		memcpy(&w01, oam + i * 8, 4);
		uint16_t s0 = (uint16_t) w01, s1 = (uint16_t) (w01 >> 16);
		if ((s0 & 0x300) == 0x200) continue;   /* disabled */
		int hh = obj_hs[((s0 >> 12) & 0xC) | (s1 >> 14)];
		if (!hh) continue;                     /* shape 3 */
		/* entirely off the screen sideways: x 240-511 is -272..-1, and a
		 * box (doubled for double-size) that doesn't reach column 0 draws
		 * nothing on any line -- both paths below clip it away. Emerald
		 * parks its unused sprites at (304, 160): a plain frame drops them
		 * by y, but in a tall one y 160 is inside the picture, and all 128
		 * entries were candidates on every row (run 56: 40% of the frame) */
		const int sx = s1 & 0x1FF, bw = obj_w[s0 >> 14][s1 >> 14] << ((s0 & 0x300) == 0x300);
		if (sx >= GBA_W && sx + bw <= 512) continue;
		const int sy = s0 & 0xFF, bh = (s0 & 0x300) == 0x300 ? hh * 2 : hh;
		if (bot == 160) {
			/* a plain frame: the row tests below can pass on some line
			 * 0-159 iff sy < 160, or it wraps (sy - 256 + bh > 0) */
			if (sy < 160 || sy - 256 + bh > 0) obj_cand[obj_ncand++] = (uint8_t) i;
		} else {
			/* a tall frame: its one place (gba.h GBA_PPU_TALL_SLACK) */
			const int pos = sy < bot - GBA_PPU_TALL_SLACK ? sy : sy - 256;
			if (pos < bot && pos + bh > top) obj_cand[obj_ncand++] = (uint8_t) i;
		}
	}
}

static __attribute__((noinline)) void GBA_HOT(render_objs)(gba_t *g, int y) {
	uint16_t dc = lio16(REG_DISPCNT);
	int one_d = (dc >> 6) & 1;
	int bitmap_mode = (dc & 7) >= 3;
	uint16_t mosaic = lio16(REG_MOSAIC);
	int omh = ((mosaic >> 8) & 0xF) + 1, omv = ((mosaic >> 12) & 0xF) + 1;
	/* Which entries can touch ANY line depends only on attributes 0-1 (the
	 * first word of each entry): the candidate list is rebuilt when OAM has
	 * changed since (gba_ppu_oam_gen, gba.h) -- so a mid-frame OAM write is
	 * still seen on the next line. Runs 1-56 compared all 128 first words
	 * against a shadow on every line instead: 80% of this function on a tall
	 * frame (run 57). */
	const uint8_t *oam = g->oam;
	/* the frame's extent (gba_ppu_tall): which entries can show depends on it too */
	const int top = ppl->tall_top, bot = ppl->tall_bot;
	if (obj_ncand < 0 || obj_top != top || obj_bot != bot || obj_gen != gba_ppu_oam_gen) obj_cand_build(oam, top, bot);
	/* where OAM y stops meaning "below line 160" (gba.h GBA_PPU_TALL_SLACK) */
	const int tall_split = bot == 160 ? 160 : bot - GBA_PPU_TALL_SLACK;
	for (int k = 0; k < obj_ncand; ++k) {
		if ((k & 7) == 7) PPU_YIELD();
		int i = obj_cand[k];
		const uint8_t *o = oam + i * 8;
		uint16_t a0, a1, a2;
		memcpy(&a0, o, 2);
		if ((a0 & 0x300) == 0x200) {
			continue;  /* disabled (most of OAM): one load */
		}
		memcpy(&a1, o + 2, 2);
		/* the vertical test first: Emerald parks its unused sprites at y=160
		 * rather than disabling them, so most entries end here */
		int h = obj_hs[((a0 >> 12) & 0xC) | (a1 >> 14)];
		if (!h) {
			continue;  /* shape 3 */
		}
		int dbl = (a0 & 0x300) == 0x300;
		int bh = dbl ? h * 2 : h;
		int sy = a0 & 0xFF;
		int ly = y;
		if (a0 & 0x1000) {
			ly = y - y % omv;  /* OBJ mosaic, vertical */
		}
		int row;
		if (tall_split == 160) {   /* a plain frame: the hardware's two tests */
			if (sy >= 160) {
				sy -= 256;
			}
			row = ly - sy;
			if (row < 0 || row >= bh) {
				/* sprites wrapping past line 255 */
				row = ly - (sy + 256);
				if (row < 0 || row >= bh) {
					continue;
				}
			}
		} else {   /* a tall frame: the sprite's one place (the candidate rule above) */
			if (sy >= tall_split) sy -= 256;
			row = ly - sy;
			if (row < 0 || row >= bh) continue;
		}
		int mode = (a0 >> 10) & 3;
		if (mode == 3) {
			continue;
		}
		memcpy(&a2, o + 4, 2);
		int affine = (a0 >> 8) & 1;
		int w = obj_w[a0 >> 14][a1 >> 14];
		int bw = dbl ? w * 2 : w;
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
		if (!affine && !(a0 & 0x1000)) {
			/* plain sprite: one row, clipped to the screen; same addresses as below */
			int ty = (a1 & 0x2000) ? h - 1 - row : row;
			int hflip = (a1 & 0x1000) != 0;
			uint32_t rowt = tile + (uint32_t) (ty >> 3) * tstride;
			uint32_t yoff = (uint32_t) (ty & 7) * (bpp8 ? 8u : 4u);
			int dx0 = sx < 0 ? -sx : 0, dx1 = GBA_W - sx < w ? GBA_W - sx : w;
			if (dx0 >= dx1) continue;
			if (sx + dx0 < obj_lo) obj_lo = sx + dx0;
			if (sx + dx1 > obj_hi) obj_hi = sx + dx1;
			/* 8-pixel tile spans: one tile row per span. An h-flipped sprite
			 * walks its tile columns backwards (tx = w-1-dx, w a multiple of
			 * 8) and reads each row mirrored. */
			const uint8_t *vram = g->vram;
			uint32_t pb = 256 + palbank * 16;
			uint8_t semi = mode == 1;
#define OBJ_PLOT(x, c) do { \
	if (mode == 2) { obj_win[x] = 1; break; } \
	if (obj_line[x] == OBJ_NONE || prio < obj_prio[x]) { \
		obj_line[x] = (uint16_t) (c); \
		obj_prio[x] = (uint8_t) prio; \
		obj_semi[x] = semi; \
	} \
} while (0)
			for (int dx = dx0; dx < dx1;) {
				int end = (dx | 7) + 1;
				if (end > dx1) end = dx1;
				uint32_t tc = (uint32_t) (hflip ? (w >> 3) - 1 - (dx >> 3) : dx >> 3);
				if (bpp8) {
					uint32_t t = rowt + tc * 2u;
					const uint8_t *row = vram + 0x10000 + (t & 0x3FF) * 32 + yoff;
					for (; dx < end; ++dx) {
						uint32_t idx = row[hflip ? 7 - (dx & 7) : dx & 7];
						if (idx) OBJ_PLOT(sx + dx, pal16(g, 256 + idx));
					}
				} else {
					uint32_t t = rowt + tc;
					uint32_t r = vram32(g, 0x10000 + (t & 0x3FF) * 32 + yoff);
					if (!r) { dx = end; continue; }
					if (hflip) {
						r = __builtin_bswap32(r);
						r = ((r >> 4) & 0x0F0F0F0Fu) | ((r & 0x0F0F0F0Fu) << 4);
					}
					r >>= (dx & 7) * 4;
					for (; dx < end; ++dx, r >>= 4) {
						uint32_t idx = r & 0xF;
						if (idx) OBJ_PLOT(sx + dx, pal16(g, pb + idx));
					}
				}
			}
#undef OBJ_PLOT
			continue;
		}
		{
			int lo = sx < 0 ? 0 : sx, hi = sx + bw > GBA_W ? GBA_W : sx + bw;
			if (lo >= hi) continue;
			if (lo < obj_lo) obj_lo = lo;
			if (hi > obj_hi) obj_hi = hi;
		}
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
			if (obj_line[x] == OBJ_NONE || prio < obj_prio[x]) {
				obj_line[x] = c;
				obj_prio[x] = (uint8_t) prio;
				obj_semi[x] = mode == 1;
			}
		}
	}
}

/* ---------------------------------------------------------------- windows */
/* A window's rows [a, b) against row v: the hardware rule (b past 160 or
 * under a: to the bottom), with a tall frame's extent (gba_ppu_tall):
 * a window reaching the bottom (b >= 160) runs on to its last row, one from
 * the top (a == 0) up through its rows above. A plain frame: as before. */
static int GBA_HOT(in_range_v)(int v, int a, int b) {
	if (b >= 160 || a > b) {
		b = ppl->tall_bot;
		if (a > b) return 0;
	}
	if (a == 0) a = ppl->tall_top;
	return v >= a && v < b;
}

/* Returns the mask when it's the same across the whole line (no windows, or
 * e.g. the overworld's full-screen WIN0: the painters then skip the per-pixel
 * test), else -1. */
static __attribute__((noinline)) int GBA_HOT(build_windows)(gba_t *g, int y) {
	uint16_t dc = lio16(REG_DISPCNT);
	if (!(dc & 0xE000)) {
		ppu_fill(win_mask, 0x3F, sizeof(win_mask));
		return 0x3F;
	}
	uint16_t winin = lio16(REG_WININ), winout = lio16(REG_WINOUT);
	int in0 = 0, in1 = 0;
	if (dc & 0x2000) {
		uint16_t v = lio16(REG_WIN0V);
		in0 = in_range_v(y, v >> 8, v & 0xFF);
	}
	if (dc & 0x4000) {
		uint16_t v = lio16(REG_WIN1V);
		in1 = in_range_v(y, v >> 8, v & 0xFF);
	}
	uint16_t h0 = lio16(REG_WIN0H), h1 = lio16(REG_WIN1H);
	/* outside, then the OBJ window, then WIN1, then WIN0 on top: in_range()
	 * over x is one interval [a, b) */
	uint8_t out_m = winout & 0x3F, objw_m = (winout >> 8) & 0x3F;
	int u = out_m;
	if (dc & 0x8000) {
		for (int x = 0; x < GBA_W; ++x) win_mask[x] = obj_win[x] ? objw_m : out_m;
		for (int x = obj_lo; x < obj_hi; ++x) {
			if (obj_win[x] && objw_m != out_m) { u = -1; break; }
		}
	} else {
		ppu_fill(win_mask, out_m, sizeof(win_mask));
	}
	for (int k = 1; k >= 0; --k) {
		if (!(k ? in1 : in0)) continue;
		uint16_t hv = k ? h1 : h0;
		int a = hv >> 8, b = hv & 0xFF;
		if (b > 240 || a > b) {
			b = 240;
			if (a > b) continue;
		}
		if (a < b) {
			uint8_t m = k ? (winin >> 8) & 0x3F : winin & 0x3F;
			ppu_fill(win_mask + a, m, (uint32_t) (b - a));
			if (a == 0 && b == GBA_W) u = m;   /* covers the line */
			else if (u != m) u = -1;
		}
	}
	return u;
}

/* ---------------------------------------------------------------- compose */
/* min(31, (a*eva + b*evb) >> 4) per channel, all three in one register:
 * spread puts R at bits 0-4, B at 10-14, G at 21-25, so each product sum
 * (<= 31*16*2 = 992, 10 bits) has room and nothing carries between fields;
 * a channel over 31 has bit 5 set after the shift and is filled to 31 */
static inline uint32_t spread555(uint32_t c) {
	return (c & 0x7C1Fu) | ((c & 0x03E0u) << 16);
}
static inline uint16_t blend_alpha(uint32_t a, uint32_t b, int eva, int evb) {
	uint32_t t = ((spread555(a) * (uint32_t) eva + spread555(b) * (uint32_t) evb) >> 4) & 0x07E0FC3Fu;
	uint32_t over = t & 0x04008020u;
	t = (t | (over - (over >> 5))) & 0x03E07C1Fu;
	return (uint16_t) ((t & 0x7C1Fu) | ((t >> 16) & 0x03E0u));
}

/* Brightness fades, per channel c: brighten c + (31 - c) * evy / 16, darken
 * c - c * evy / 16 (rounded down; evy <= 16), all three channels in one
 * multiply as in blend_alpha: c * evy <= 496 fits the 9 bits each field has,
 * the result stays in 0..31 (nothing carries or borrows across fields), and
 * the mask after the shift drops the fractions. Checked equal to the
 * per-channel versions when written: all 65,536 values x evy 0-16. */
static inline uint16_t brighten(uint32_t a, int evy) {
	const uint32_t s = spread555(a);
	const uint32_t d = s + ((((0x03E07C1Fu - s) * (uint32_t) evy) >> 4) & 0x03E07C1Fu);
	return (uint16_t) ((d & 0x7C1Fu) | ((d >> 16) & 0x03E0u));
}

static inline uint16_t darken(uint32_t a, int evy) {
	const uint32_t s = spread555(a);
	const uint32_t d = s - (((s * (uint32_t) evy) >> 4) & 0x03E07C1Fu);
	return (uint16_t) ((d & 0x7C1Fu) | ((d >> 16) & 0x03E0u));
}

/* paint enabled BG b, of priority p */
static inline __attribute__((always_inline)) int paint_layer(gba_t *g, int y, int b, int p, const uint8_t *how,
                                                             uint16_t *top, const int TWO, const int WIN, const int F2B,
                                                             int taken) {
	uint8_t lp = (uint8_t) (b | p << 4);
	int painted = 1;   /* affine and line-buffer BGs: assume they did */
	if (how[b] == 1) {
		uint16_t cnt = lio16(REG_BG0CNT + 2u * (uint32_t) b);
		uint32_t vofs = lio16(REG_BG0HOFS + 4u * (uint32_t) b + 2) & 0x1FF;
		uint32_t h = (cnt & 0x8000) ? 512 : 256;
		int my = y;
		if (cnt & 0x40) {   /* vertical-only mosaic: the row changes, the painter doesn't */
			int mv = ((lio16(REG_MOSAIC) >> 4) & 0xF) + 1;
			my = y - y % mv;
		}
		painted = paint_text(g, b, ((uint32_t) my + vofs) & (h - 1), top, lp, TWO, WIN, F2B, taken);
	} else if (how[b] == 2) {
		paint_affine(g, b, top, lp, TWO, WIN, F2B);
	} else {
		paint_line(b, top, lp, TWO, WIN, F2B);
	}
	PPU_YIELD();
	return painted;
}

/* paint every enabled BG of priority p, back to front (reverse index order) */
static inline __attribute__((always_inline)) void paint_prio(gba_t *g, int y, int p, const int *order, const int *oprio,
                                                             int *k, const uint8_t *how, uint16_t *top,
                                                             const int TWO, const int WIN) {
	for (; *k >= 0 && oprio[*k] == p; --*k) (void) paint_layer(g, y, order[*k], p, how, top, TWO, WIN, 0, 0);
}

/* lines that can't blend: front to back, in (priority, index) order -- each
 * pixel painted once, by the frontmost layer that has it (PAINT, chk) */
static __attribute__((noinline)) void GBA_HOT(paint_bgs_1)(gba_t *g, int y, int nbg, const int *order, const int *oprio, const uint8_t *how,
                                 uint16_t *top, int win) {
	int taken = 0;   /* nothing painted yet: nothing to check (the overworld's BG0 is empty) */
	for (int k = 0; k < nbg; ++k) {
		if (win) taken |= paint_layer(g, y, order[k], oprio[k], how, top, 0, 1, 1, taken);
		else taken |= paint_layer(g, y, order[k], oprio[k], how, top, 0, 0, 1, taken);
	}
}

static __attribute__((noinline)) void GBA_HOT(paint_bgs_2)(gba_t *g, int y, int nbg, const int *order, const int *oprio, const uint8_t *how,
                                 uint16_t *top, int win, int objs) {
	int k = nbg - 1;
	for (int p = 3; p >= 0; --p) {
		if (win) {
			paint_prio(g, y, p, order, oprio, &k, how, top, 1, 1);
			if (objs) paint_objs(p, top, 1);
		} else {
			paint_prio(g, y, p, order, oprio, &k, how, top, 1, 0);
			if (objs) paint_objs(p, top, 0);
		}
	}
}

void gba_ppu_capture_line(const gba_t *g, gba_ppu_line_t *ln, int y) {
	memcpy(ln->io, g->io, GBA_PPU_IO_BYTES);
	ln->ref_x[0] = g->bg_ref_x[0];
	ln->ref_x[1] = g->bg_ref_x[1];
	ln->ref_y[0] = g->bg_ref_y[0];
	ln->ref_y[1] = g->bg_ref_y[1];
	ln->y = (int16_t) y;
	ln->tall_top = gba_ppu_tall.top;
	ln->tall_bot = gba_ppu_tall.bot;
}

gba_ppu_tall_t gba_ppu_tall = { 0, 160 };

void GBA_HOT(gba_ppu_draw_extra)(gba_t *g, const gba_ppu_line_t *c, int r) {
	gba_ppu_line_t e;
	/* word by word: a struct copy -- or a plain copy loop, which -O3 turns
	 * back into one -- becomes a call to memcpy, which is in flash on the
	 * device (core1 draws the extra rows); the empty asm stops that */
	_Static_assert(sizeof e % 4 == 0, "capture copy by words");
	const uint32_t *src = (const uint32_t *) c;
	uint32_t *dst = (uint32_t *) &e;
	for (unsigned i = 0; i < sizeof e / 4; ++i) {
		dst[i] = src[i];
		__asm__ volatile("" ::: "memory");
	}
	const int32_t n = r - c->y;
	int16_t pb, pd;
	for (int i = 0; i < 2; ++i) {   /* BG2PB/PD at 0x22/0x26, BG3's at 0x32/0x36 */
		memcpy(&pb, e.io + 0x22 + 0x10 * i, 2);
		memcpy(&pd, e.io + 0x26 + 0x10 * i, 2);
		e.ref_x[i] += pb * n;
		e.ref_y[i] += pd * n;
	}
	e.y = (int16_t) r;
	gba_ppu_draw_line(g, &e);
}

/* a tall frame's rows above (with line 0) or below (with line 159) */
static void ppu_draw_extras(gba_t *g, const gba_ppu_line_t *ln) {
	if (ln->y == 0)
		for (int r = ln->tall_top; r < 0; ++r) gba_ppu_draw_extra(g, ln, r);
	else if (ln->y == 159)
		for (int r = 160; r < ln->tall_bot; ++r) gba_ppu_draw_extra(g, ln, r);
}

/* (not GBA_HOT: on the device the games loop always defers the PPU to core1;
 * only the bench's core0 mode draws at once, from flash) */
void gba_ppu_render_line(gba_t *g, int y) {
	gba_ppu_line_t ln;
	gba_ppu_capture_line(g, &ln, y);
	gba_ppu_draw_line(g, &ln);
	if ((y == 0 && ln.tall_top < 0) || (y == 159 && ln.tall_bot > 160)) ppu_draw_extras(g, &ln);
}

/* gba_ppu_defer_step's: a captured line's tall extras, if any (gba_io.c) */
void gba_ppu_defer_extras(gba_t *g, const gba_ppu_line_t *ln) {
	if ((ln->y == 0 && ln->tall_top < 0) || (ln->y == 159 && ln->tall_bot > 160)) ppu_draw_extras(g, ln);
}

void GBA_HOT(gba_ppu_draw_line)(gba_t *g, const gba_ppu_line_t *ln) {
	ppl = ln;
	const int y = (int) ln->y;
	uint16_t *out = gba_frame_row(g, y);
	uint16_t dc = lio16(REG_DISPCNT);
	if (dc & 0x80) { /* forced blank */
		for (int x = 0; x < GBA_W; ++x) out[x] = 0x7FFF;
		return;
	}
	int mode = dc & 7;
	int bg_on[4] = { 0, 0, 0, 0 };
	for (int i = 0; i < 4; ++i) {
		bg_on[i] = (dc >> (8 + i)) & 1;
	}
	/* how each BG is drawn: 1 text painter, 2 affine painter, 3 bg_line
	 * (mosaic or bitmap: rendered by the per-pixel renderers, painted from
	 * the line buffer; an affine BG only mosaics horizontally) */
	uint8_t how[4] = { 0, 0, 0, 0 };
	uint16_t mosaic = lio16(REG_MOSAIC);
	int mos_h = (mosaic & 0xF) != 0;   /* horizontal mosaic size > 1 */
	for (int i = 0; i < 4; ++i) {
		int text = mode == 0 || (mode == 1 && i < 2);
		int affine = (mode == 1 && i == 2) || (mode == 2 && i >= 2);
		if (mode == 1 && i == 3) bg_on[i] = 0;
		if (mode == 2 && i < 2) bg_on[i] = 0;
		if (mode >= 3 && i != 2) bg_on[i] = 0;
		if (mode >= 6) bg_on[i] = 0;
		if (!bg_on[i]) continue;
		uint16_t cnt = lio16(REG_BG0CNT + 2u * (uint32_t) i);
		int mos = (cnt & 0x40) != 0;
		if (text) {
			/* the mosaic bit with a 1-pixel size is a no-op the overworld leaves on */
			if (mos && mos_h) { render_text_bg(g, i, y); how[i] = 3; }
			else if (text_line_empty(g, i, y)) bg_on[i] = 0;   /* paints nothing on this line */
			else how[i] = 1;
		} else if (affine) {
			if (mos && mos_h) { render_affine_bg(g, i, y); how[i] = 3; }
			else how[i] = 2;
		} else {
			render_bitmap_bg(g, mode, y);
			how[i] = 3;
		}
	}
	PPU_YIELD();

	/* sprites: clear only the columns the last line's sprites touched */
	if (obj_lo < obj_hi) {
		int n = obj_hi - obj_lo;
		ppu_fill((uint8_t *) (obj_line + obj_lo), 0xFF, (uint32_t) n * sizeof(obj_line[0]));
		ppu_fill(obj_win + obj_lo, 0, (uint32_t) n);
		ppu_fill(obj_semi + obj_lo, 0, (uint32_t) n);
		ppu_fill(obj_prio + obj_lo, 4, (uint32_t) n);
	}
	obj_lo = GBA_W;
	obj_hi = 0;
	if (dc & 0x1000) {
		render_objs(g, y);
		PPU_YIELD();
	}
	/* a window mask that's the same across the line is applied here, once:
	 * a BG it hides is dropped, the rest paint with no per-pixel test */
	int umask = build_windows(g, y);
	int win = umask < 0;
	if (!win) {
		for (int i = 0; i < 4; ++i) {
			if (!(umask & (1 << i))) bg_on[i] = 0;
		}
	}
	int objs_vis = obj_lo < obj_hi && (win || (umask & 0x10));

	int bg_prio[4];
	for (int i = 0; i < 4; ++i) {
		bg_prio[i] = lio16(REG_BG0CNT + 2u * (uint32_t) i) & 3;
	}
	uint16_t bld = lio16(REG_BLDCNT), ba = lio16(REG_BLDALPHA);
	int bmode = (bld >> 6) & 3;
	int eva = ba & 0x1F, evb = (ba >> 8) & 0x1F, evy = lio16(REG_BLDY) & 0x1F;
	if (eva > 16) eva = 16;
	if (evb > 16) evb = 16;
	if (evy > 16) evy = 16;
	uint16_t backdrop = pal16(g, 0);

	/* the enabled BGs in (priority, index) order: the order the hardware
	 * stacks them; a sprite of priority p goes in front of every BG of
	 * priority >= p */
	int order[4], oprio[4], nbg = 0;
	for (int p = 0; p < 4; ++p) {
		for (int b = 0; b < 4; ++b) {
			if (bg_on[b] && bg_prio[b] == p) {
				order[nbg] = b;
				oprio[nbg] = p;
				++nbg;
			}
		}
	}
	/* only alpha blending reads the second layer, and it needs a second
	 * target (BLDCNT bits 8-13) plus either a semi-transparent sprite or
	 * mode 1 with a first target (bits 0-5). The game leaves mode 1 on
	 * with no targets for whole scenes. */
	int want = 1;
	if (bld & 0x3F00) {
		if (bmode == 1 && (bld & 0x3F)) {
			want = 2;
		} else {
			for (int x = obj_lo; x < obj_hi; ++x) {
				if (obj_semi[x]) { want = 2; break; }
			}
		}
	}

	uint32_t bd2 = backdrop | (uint32_t) backdrop << 16;
	for (int x = 0; x < GBA_W; x += 2) memcpy(out + x, &bd2, 4);
	ppu_fill(top_lp, LP_BACKDROP, sizeof(top_lp));

	if (want == 1) {
		/* only the top layer matters: paint the BGs back to front (the
		 * frontmost visible opaque one wins), then put the sprite on top
		 * where its priority <= the winning layer's */
		paint_bgs_1(g, y, nbg, order, oprio, how, out, win);
		/* the sprite, in its columns only, where the window shows it and its
		 * priority <= the top BG's (its layer is then OBJ, for the fade) */
		for (int x = obj_lo; x < obj_hi; ++x) {
			if ((win_mask[x] & 0x10) && obj_line[x] != OBJ_NONE && obj_prio[x] <= (top_lp[x] >> 4)) {
				out[x] = obj_line[x];
				top_lp[x] = 4;
			}
		}
		/* brightness fade on first-target pixels the window lets effects
		 * reach (screen transitions: every pixel of every line) */
		if (bmode == 2 || bmode == 3) {
			const int every_x = !win && (umask & 0x20);   /* uniform window: no per-pixel test */
			if (!win && !every_x) return;
			for (int x = 0; x < GBA_W; ++x) {
				if (!((bld >> (top_lp[x] & 0xF)) & 1) || (!every_x && !(win_mask[x] & 0x20))) continue;
				out[x] = bmode == 2 ? brighten(out[x], evy) : darken(out[x], evy);
			}
		}
		return;
	}

	/* alpha blending reads the top TWO layers. Paint back to front -- per
	 * priority 3..0: its BGs in reverse index order, then the sprite pixels
	 * of that priority (a sprite is in front of BGs of its own priority) --
	 * pushing each opaque, window-visible pixel onto a two-deep stack: the
	 * stack ends as the first two layers of the front-to-back search */
	for (int x = 0; x < GBA_W; x += 2) memcpy(sec_c + x, &bd2, 4);
	ppu_fill(sec_lp, LP_BACKDROP, sizeof(sec_lp));
	paint_bgs_2(g, y, nbg, order, oprio, how, out, win, objs_vis);
	for (int x = 0; x < GBA_W; ++x) {
		uint8_t m = win_mask[x];
		uint32_t c = out[x];
		int l0 = top_lp[x] & 0xF;
		int top_target = (bld >> l0) & 1;
		int second_target = (bld >> (8 + (sec_lp[x] & 0xF))) & 1;
		if (l0 == 4 && obj_semi[x] && second_target) {
			c = blend_alpha(c, sec_c[x], eva, evb);
		} else if ((m & 0x20) && top_target) {
			if (bmode == 1 && second_target) {
				c = blend_alpha(c, sec_c[x], eva, evb);
			} else if (bmode == 2) {
				c = brighten(c, evy);
			} else if (bmode == 3) {
				c = darken(c, evy);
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

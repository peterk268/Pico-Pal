// ================================================================
// Game Gear core: the front end's side (cores/gg/gg_api.h).
//
// Roadmap Phase 1 (docs/multi-core-roadmap.md). For now this is the video
// hand-off only -- the emu_core_t adapter, input, audio and saves follow once
// the benchmark (gg_bench.h) has said the core is fast enough.
// ================================================================
#include "cores/gg/gg_api.h"

#if ENABLE_LCD
_Static_assert(GG_SCREEN_W == EMU_FB_W && GG_SCREEN_H == EMU_FB_H,
               "the Game Gear screen is the front end's 160x144 frame");

// The GG palette as the framebuffer sees it: the core's raw RGB565 with the
// same wash-out / night-warmth transform the CGB palette gets (gpu.h),
// rebuilt only when the core's palette or either setting changes.
// In the GG state slice (zeroed when the GG core is loaded); the core bumps
// its palette epoch while it initialises, so the first line always rebuilds.
#define GG_FB_BSS(n) __attribute__((section(".game_bss_gg." #n)))
static uint16_t gg_fb_pal[32]   GG_FB_BSS(gg_fb_pal);
static uint32_t gg_fb_pal_epoch GG_FB_BSS(gg_fb_pal_epoch);
static uint8_t  gg_fb_pal_wash  GG_FB_BSS(gg_fb_pal_wash);
static uint8_t  gg_fb_pal_warm  GG_FB_BSS(gg_fb_pal_warm);

// Called by the GG core for each visible line (gg_api.h). Lives in the GG
// core's slice of the game-only RAM region, like GB's lcd_draw_line.
void __attribute__((section(".game_core_gg.gg_line_out")))
gg_line_out(unsigned line, const uint8_t *idx)
{
	uint16_t *dst = emu_fb_line(line);
	if (!idx) {
		memset(dst, 0, EMU_FB_W * sizeof(uint16_t));
		return;
	}

	const uint32_t epoch = gg_palette_epoch();
	if (epoch != gg_fb_pal_epoch || wash_out_level != gg_fb_pal_wash ||
	    active_warmth != gg_fb_pal_warm) {
		const uint16_t *raw = gg_palette();
		for (int i = 0; i < 32; i++) gg_fb_pal[i] = cgb_wash_rgb565(raw[i]);
		gg_fb_pal_epoch = epoch;
		gg_fb_pal_wash  = wash_out_level;
		gg_fb_pal_warm  = active_warmth;
	}

	for (unsigned x = 0; x < EMU_FB_W; x += 8) {
		dst[x + 0] = gg_fb_pal[idx[x + 0] & 0x1F];
		dst[x + 1] = gg_fb_pal[idx[x + 1] & 0x1F];
		dst[x + 2] = gg_fb_pal[idx[x + 2] & 0x1F];
		dst[x + 3] = gg_fb_pal[idx[x + 3] & 0x1F];
		dst[x + 4] = gg_fb_pal[idx[x + 4] & 0x1F];
		dst[x + 5] = gg_fb_pal[idx[x + 5] & 0x1F];
		dst[x + 6] = gg_fb_pal[idx[x + 6] & 0x1F];
		dst[x + 7] = gg_fb_pal[idx[x + 7] & 0x1F];
	}
}
#endif

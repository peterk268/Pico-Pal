// ================================================================
// GB core adapter: implements emu_core.h for walnut_cgb.
//
// gb.h holds walnut's own callbacks (ROM/cart-RAM access, errors, MBC7 tilt);
// this file is the front end's view of the GB core. It comes after rtc.h and
// gen2_clock.h in main.c because the per-frame clock hooks live there, and
// before in_game_menu.h, the first user of g_core outside main().
// ================================================================

/* ============================================================================
 * GB core video: walnut hands over one line of palette indices at a time; turn
 * it into RGB565 in the front end's write buffer, then publish the frame after
 * the last line. Runs on core0, called by the core through gb_init_lcd().
 * ==========================================================================*/
#if ENABLE_LCD
_Static_assert(LCD_WIDTH == EMU_FB_W && LCD_HEIGHT == EMU_FB_H,
               "GB frame must match the front-end frame size");

void lcd_draw_line(struct gb_s *gb, const uint8_t pixels[LCD_WIDTH],
                   const uint_fast8_t line)
{
    // Write THIS line into the current write buffer (core0-only pointer)
    uint16_t *dst = emu_fb_line(line);

#if WALNUT_FULL_GBC_SUPPORT
    if (gb->cgb.cgbMode) {
        if (manual_palette_selected == -1) {
            refresh_cgb_palette_cache(gb);
            const uint8_t *src = pixels;
            uint16_t *out = dst;
            for (unsigned int x = 0; x < LCD_WIDTH; x += 8) {
                out[0] = cgb_palette_rgb565_cache[src[0] & 0x3F];
                out[1] = cgb_palette_rgb565_cache[src[1] & 0x3F];
                out[2] = cgb_palette_rgb565_cache[src[2] & 0x3F];
                out[3] = cgb_palette_rgb565_cache[src[3] & 0x3F];
                out[4] = cgb_palette_rgb565_cache[src[4] & 0x3F];
                out[5] = cgb_palette_rgb565_cache[src[5] & 0x3F];
                out[6] = cgb_palette_rgb565_cache[src[6] & 0x3F];
                out[7] = cgb_palette_rgb565_cache[src[7] & 0x3F];
                src += 8;
                out += 8;
            }
        } else {
            // Force 4-color manual palette regardless of CGB palette number / OAM mark
            const uint8_t *src = pixels;
            uint16_t *out = dst;
            for (unsigned x = 0; x < LCD_WIDTH; x++) {
                uint8_t p = *src++;
                uint8_t row = (p & 0x20) ? 1 : 2;  // sprite->1, bg->2 (pick whatever you want)
                *out++ = (*palette)[row][p & LCD_COLOUR];
            }
        }
    } else
#endif
    {
        const uint16_t (*pal)[4] = *palette;
        const uint8_t *src = pixels;
        uint16_t *out = dst;
        for (unsigned int x = 0; x < LCD_WIDTH; x += 8) {
            uint8_t p0 = src[0], p1 = src[1], p2 = src[2], p3 = src[3];
            uint8_t p4 = src[4], p5 = src[5], p6 = src[6], p7 = src[7];
            out[0] = pal[(p0 & LCD_PALETTE_ALL) >> 4][p0 & LCD_COLOUR];
            out[1] = pal[(p1 & LCD_PALETTE_ALL) >> 4][p1 & LCD_COLOUR];
            out[2] = pal[(p2 & LCD_PALETTE_ALL) >> 4][p2 & LCD_COLOUR];
            out[3] = pal[(p3 & LCD_PALETTE_ALL) >> 4][p3 & LCD_COLOUR];
            out[4] = pal[(p4 & LCD_PALETTE_ALL) >> 4][p4 & LCD_COLOUR];
            out[5] = pal[(p5 & LCD_PALETTE_ALL) >> 4][p5 & LCD_COLOUR];
            out[6] = pal[(p6 & LCD_PALETTE_ALL) >> 4][p6 & LCD_COLOUR];
            out[7] = pal[(p7 & LCD_PALETTE_ALL) >> 4][p7 & LCD_COLOUR];
            src += 8;
            out += 8;
        }
    }

    if (line == (LCD_HEIGHT - 1))
        fb_publish_frame();
}
#endif

/* ============================================================================
 * GB core adapter (emu_core.h). The front end reaches the GB core through
 * g_core; the rest of the vtable is filled in as Phase 0 moves each piece
 * behind it (docs/multi-core-roadmap.md §9).
 * ==========================================================================*/
static void gb_core_set_input(uint8_t buttons)
{
	// The core's joypad byte is ACTIVE-LOW in the same JOYPAD_* bit layout.
	gb.direct.joypad = (uint8_t)~buttons;
}

#if ENABLE_SOUND
// minigb_apu: audio_callback() takes its length in BYTES (4 per stereo frame).
static void gb_core_audio_render(int16_t *stereo)
{
	audio_callback(NULL, stereo, AUDIO_BUFFER_SIZE_BYTES);
}
#endif

// Per-frame work that must happen outside the CPU loop.
static void gb_core_frame_begin(void)
{
	// Cart clock tracks real time, not emulated cycles, so it has to be
	// refreshed outside the CPU loop. No I2C here -- it interpolates off
	// the monotonic timer between the 20 s hardware reads (rtc.h).
	gb_rtc_wall_apply(&gb);

	// Gen 2 only, and self-rate-limiting: recomputes what the game is
	// DISPLAYING (its offsets + our registers) and repairs the offset if it
	// has drifted off the system clock. Silent unless a save's offset is
	// actually wrong. No-op on every other cart.
	gen2_clock_poll(&gb);
}

static void gb_core_run_frame(void)
{
	// Dual-fetch loop: reads opcode+operand as one 16-bit fetch, halving the
	// memory-dispatch overhead per instruction. Faster on the RP2350 (M33
	// does unaligned 16/32-bit loads natively). Keep WALNUT_GB_16_BIT_OPS*
	// off in walnut_cgb.h — those break some games. Use gb_run_frame() to
	// fall back to the original byte-by-byte path. Just be sure to re-add
	// PGB-HOT to the functions as we removed them to save SRAM since unused.
	gb_run_frame_dualfetch(&gb);
}

// Walnut's own alternation: with frame_skip set it draws every other frame.
// gb_init_lcd() clears it, so the front end re-asserts it after a restart.
static void gb_core_set_frame_skip(bool on)
{
	gb.direct.frame_skip = on;
}

// The GB core's slice of the game-only RAM region (linker_custom.ld).
extern char __game_core_gb_start__[], __game_core_gb_end__[], __game_core_gb_source__[];
extern char __game_bss_gb_start__[], __game_bss_gb_end__[];

// MBC7 carts own the accelerometer (gb.h mbc7_get_accel).
static bool gb_core_uses_motion(void)
{
	return gb.mbc == 7;
}

// Saves: the existing GB save code (sd.h), unchanged.
static void gb_core_load_battery(bool hold)          { read_cart_ram_file(&gb, hold); }
static void gb_core_save_battery(bool hold)          { write_cart_ram_file(&gb, hold); }
static void gb_core_save_state(int slot, bool hold)  { write_cart_save_state(&gb, hold, slot); }
static bool gb_core_load_state(int slot, bool hold)  { return read_cart_save_state(&gb, slot, hold); }
// MBC3 cart clock / Gen 2 games: re-read the RTC (rtc.h).
static void gb_core_clock_sync(void)                 { sync_gb_rtc(&gb); }

static const emu_core_t gb_core = {
	.name      = "Game Boy",
	.ram_code_start  = __game_core_gb_start__,
	.ram_code_end    = __game_core_gb_end__,
	.ram_code_source = __game_core_gb_source__,
	.ram_bss_start   = __game_bss_gb_start__,
	.ram_bss_end     = __game_bss_gb_end__,
	.set_input = gb_core_set_input,
	.frame_begin    = gb_core_frame_begin,
	.run_frame      = gb_core_run_frame,
	.set_frame_skip = gb_core_set_frame_skip,
#if ENABLE_SOUND
	.audio_init          = audio_init,
	.audio_render        = gb_core_audio_render,
	.audio_drain         = audio_drain_frame,
	.audio_extend_window = audio_extend_window,
	.audio_reset_window  = audio_reset_window,
#endif
	.uses_motion = gb_core_uses_motion,
	.load_battery = gb_core_load_battery,
	.save_battery = gb_core_save_battery,
	.save_state   = gb_core_save_state,
	.load_state   = gb_core_load_state,
	.clock_sync   = gb_core_clock_sync,
	.session_end  = gb_free_ram,   // cart RAM: SRAM or PSRAM block (global.h)
};

// The running core. Chosen per ROM by emu_select_core() (main.c), from the
// system load_cart_rom_file() read off the ROM's name; GB until then.
static const emu_core_t *g_core = &gb_core;

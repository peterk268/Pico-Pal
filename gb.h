#include "cgb_boot.h"
#include "dmg_boot.h"

/**
 * Returns a byte from the ROM file at the given address.
 */
uint8_t __not_in_flash_func(gb_rom_read)(struct gb_s *gb, const uint_fast32_t addr)
{
	(void) gb;
	return rom[addr];
}

uint16_t __not_in_flash_func(gb_rom_read16)(struct gb_s *gb, const uint_fast32_t addr)
{
	(void) gb;
	return *(const uint16_t *)(rom + addr);
}

uint32_t __not_in_flash_func(gb_rom_read32)(struct gb_s *gb, const uint_fast32_t addr)
{
	(void) gb;
	return *(const uint32_t *)(rom + addr);
}

/**
 * Returns a byte from the cartridge RAM at the given address.
 */
uint8_t gb_cart_ram_read(struct gb_s *gb, const uint_fast32_t addr)
{
	(void) gb;
	// Bounded: the core allows any bank the header claims, and `ram` is only
	// as big as gb_alloc_ram() managed. Past it reads as an open bus.
	if (addr >= g_cart_ram_size) return 0xFF;
	return ram[addr];
}

/**
 * Writes a given byte to the cartridge RAM at the given address.
 */
void gb_cart_ram_write(struct gb_s *gb, const uint_fast32_t addr,
		       const uint8_t val)
{
	if (addr >= g_cart_ram_size) return;   // see gb_cart_ram_read
	ram[addr] = val;
	ram_changed = true;
#if ENABLE_SRAM_AUTOSAVE
	sram_dirty_mark();   // one byte store; the interval tick does the thinking
#endif
}

/**
 * Ignore all errors.
 */
void gb_error(struct gb_s *gb, const enum gb_error_e gb_err, const uint16_t addr)
{
#if 1
	const char* gb_err_str[4] = {
			"UNKNOWN",
			"INVALID OPCODE",
			"INVALID READ",
			"INVALID WRITE"
		};
	printf("Error %d occurred: %s at %04X\n.\n", gb_err, gb_err_str[gb_err], addr);
//	abort();
#endif
}

#if ENABLE_BOOTROM
// Function that reads a byte from the boot ROM array
static uint8_t cgb_bootrom_read(struct gb_s *gb, const uint_fast16_t addr) {
    return cgb_boot_bin[addr];
}
static uint8_t dmg_bootrom_read(struct gb_s *gb, const uint_fast16_t addr) {
    return dmg_boot_bin[addr];
}
#endif

/* ============================================================================
 * MBC7 accelerometer glue (Kirby Tilt 'n' Tumble, Command Master, ...)
 *
 * The handheld is held FLAT (screen up) for tilt games, so gravity rests on the
 * IMU Z axis at neutral and the two in-screen-plane axes carry the tilt:
 *   - MBC7 X (left/right roll)    <- IMU Y
 *   - MBC7 Y (forward/back pitch) <- IMU X
 * Raw IMU counts (~8192 per g at +/-4g) are passed straight through; the walnut
 * MBC7 core scales them into cart units (center 0x81D0, ~0x70 per g) and a flat
 * device therefore reads as neutral, exactly like a real MBC7 cartridge.
 *
 * If tilt feels swapped or inverted in-game, tweak the axis/sign defines below
 * (axis index: 0 = IMU X, 1 = IMU Y, 2 = IMU Z). imu_read_accel_raw() is
 * declared in prototypes.h (included before this header) and lives in imu.h.
 * ==========================================================================*/
#ifndef MBC7_TILT_X_AXIS
#define MBC7_TILT_X_AXIS  1        /* IMU Y -> MBC7 X (left/right)   */
#endif
#ifndef MBC7_TILT_X_SIGN
#define MBC7_TILT_X_SIGN  (+1)     /* empirically correct on this hardware */
#endif
#ifndef MBC7_TILT_Y_AXIS
#define MBC7_TILT_Y_AXIS  0        /* IMU X -> MBC7 Y (forward/back) */
#endif
#ifndef MBC7_TILT_Y_SIGN
#define MBC7_TILT_Y_SIGN  (+1)     /* empirically correct on this hardware */
#endif
#ifndef MBC7_ACCEL_DEBUG
#define MBC7_ACCEL_DEBUG  0        /* set to 1 to print raw/mapped tilt */
#endif

static void mbc7_get_accel(struct gb_s *gb, int16_t *x, int16_t *y)
{
    (void)gb;
    int16_t a[3];
    imu_read_accel_raw(&a[0], &a[1], &a[2]);   /* a[0]=X, a[1]=Y, a[2]=Z */

    *x = (int16_t)(MBC7_TILT_X_SIGN * a[MBC7_TILT_X_AXIS]);
    *y = (int16_t)(MBC7_TILT_Y_SIGN * a[MBC7_TILT_Y_AXIS]);

#if MBC7_ACCEL_DEBUG
    /* Rate-limited: this fires on every accel latch (~once per frame). */
    { static unsigned _c = 0;
      if((_c++ & 0x1F) == 0)
          printf("[MBC7] LATCH raw X=%d Y=%d Z=%d -> tiltX=%d tiltY=%d\n",
                 a[0], a[1], a[2], *x, *y); }
#endif
}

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

static const emu_core_t gb_core = {
	.name      = "Game Boy",
	.set_input = gb_core_set_input,
#if ENABLE_SOUND
	.audio_init          = audio_init,
	.audio_render        = gb_core_audio_render,
	.audio_drain         = audio_drain_frame,
	.audio_extend_window = audio_extend_window,
	.audio_reset_window  = audio_reset_window,
#endif
};

static const emu_core_t *const g_core = &gb_core;

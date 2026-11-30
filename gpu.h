#if ENABLE_LCD
// MARK: DPI TIMINGS
#define H_ACTIVE 320
#define H_PULSE 12
#define H_F_PORCH 45
#define H_B_PORCH 100

#define V_ACTIVE 320
#define V_PULSE 6
#define V_F_PORCH 10
#define V_B_PORCH 15

// Always 320 scanlines / yscale=1 so CRT mode can be toggled at runtime.
// Actual content/black pattern is controlled by the crt_mode variable below.
#define ENABLE_SCANLINES 1
#define ENABLE_V_SCANLINES 0

#define DISP_HOR_RES 160
#define DISP_VER_RES 144
#define LV_BUF_LINES DISP_VER_RES  // Number of lines per buffer chunk

// The 320x288 surface (HOME_HIRES / PHOTOS_HIRES, settings.h): the 160x144
// layout at exactly UI_HR_SCALE, so a screen can be written once with UI_HR()
// around its coordinates and come out identical. With UI_HIRES 0 every macro
// folds back to the 160x144 value, so the lo-res build is unchanged.
#if UI_HIRES
#define UI_HR_SCALE 2
#else
#define UI_HR_SCALE 1
#endif
#define UI_HR(x)  ((x) * UI_HR_SCALE)
#define UI_HR_W   (DISP_HOR_RES * UI_HR_SCALE)   // 320
#define UI_HR_H   (DISP_VER_RES * UI_HR_SCALE)   // 288

// Their text: UI_FONT_10 with every pixel doubled (ui_font_10x2 below), i.e.
// exactly the text the 2x scan-out made of it before -- or, with
// UI_FONT_20_NATIVE (lv_conf.h), a real 20px rendering of the face.
#if UI_HIRES && defined(UI_FONT_20)
#define UI_HR_FONT  UI_FONT_20
#elif UI_HIRES
static const lv_font_t *ui_font_10x2_get(void);
#define UI_HR_FONT  (ui_font_10x2_get())
#else
#define UI_HR_FONT  UI_FONT_10
#endif

// The size the home screen's wallpaper is kept at: its own panel. 160x144
// unless HOME_HIRES -- Photos fits a picture to this when it sets one.
#if HOME_HIRES
#define HOME_PIC_W UI_HR_W
#define HOME_PIC_H UI_HR_H
#else
#define HOME_PIC_W DISP_HOR_RES
#define HOME_PIC_H DISP_VER_RES
#endif

const scanvideo_timing_t tft_timing_320x320_60 = {
    .clock_freq      =  20 * 1000 * 1000,
    .h_active        =  H_ACTIVE,
    .v_active        =  V_ACTIVE,
    .h_front_porch   =  H_F_PORCH,
    .h_pulse         =  H_PULSE,
    .h_total         =  H_ACTIVE + H_F_PORCH + H_PULSE + H_B_PORCH,
    .h_sync_polarity =  1,
    .v_front_porch   =  V_F_PORCH,
    .v_pulse         =  V_PULSE,
    .v_total         =  V_ACTIVE + V_F_PORCH + V_PULSE + V_B_PORCH,
    .v_sync_polarity =  1,
    .enable_clock    =  1,
    .clock_polarity  =  1,
    .enable_den      =  1
};

extern const struct scanvideo_pio_program video_24mhz_composable;
const scanvideo_mode_t tft_mode_320x320_60 = {
    .default_timing     = &tft_timing_320x320_60,
    .pio_program        = &video_24mhz_composable, 
    // NATIVE_320_OUTPUT (settings.h): 320 wide at xscale 1, core1 doubles the
    // 160-wide surfaces itself (render_scanline).
    .width              = (ENABLE_V_SCANLINES || NATIVE_320_OUTPUT) ? 320 : 160,
    .height             = ENABLE_SCANLINES ? 320 : 160,
    .xscale             = (ENABLE_V_SCANLINES || NATIVE_320_OUTPUT) ? 1 : DISPLAY_SCALE,
    .yscale             = ENABLE_SCANLINES ? 1 : DISPLAY_SCALE,
    .yscale_denominator = 1
};
#define VGA_MODE tft_mode_320x320_60

#define ADD_BLACK_BAR 0

static void frame_update_logic();
static void scanline_update_logic();
static void render_scanline(struct scanvideo_scanline_buffer *dest, const uint16_t *fb);
#if NATIVE_320_OUTPUT
static void render_scanline_idx(struct scanvideo_scanline_buffer *dest, const uint8_t *row, const uint16_t *lut);
#endif
#if UI_HIRES
static void render_scanline_320(struct scanvideo_scanline_buffer *dest, const uint16_t *row);
#endif
uint16_t shift_components(uint16_t pixel);
#if WALNUT_FULL_GBC_SUPPORT
static inline void refresh_cgb_palette_cache(struct gb_s *gb);
#endif
extern uint8_t wash_out_level; // defined later in this file
extern uint8_t crt_mode;       // defined in global.h
extern bool emu_active;         // defined in global.h
#define CRT_OFF       0
#define CRT_SCANLINES 1
#define CRT_BFI       2
#define CRT_BOTH      3
// Phosphor: 4-step exponential backlight decay per 60Hz game cycle.
// Same 240Hz dark intervals as BFI but bright phases fade: 100%→70%→35%→10%.
// Mimics CRT phosphor persistence — softer than hard BFI, same motion clarity.
#define CRT_PHOSPHOR  4
// BFI strobe floor as % of current brightness.
// At >=144Hz there is no perceptible flicker, so 0 = full black gives true BFI
// (maximum motion clarity).
#define CRT_STROBE_PCT 0
// Scanlines per BFI half-period (toggle interval). BFI_HZ must be 120 or 240.
// 120Hz → 160 scanlines/toggle, 240Hz → 80 scanlines/toggle.
#define BFI_SCANLINES_PER_TOGGLE (38400u / ((uint32_t)BFI_HZ * 2u))
#if (BFI_HZ != 120) && (BFI_HZ != 240)
#error "BFI_HZ must be 120 or 240 — other values cause per-frame brightness variation at 120fps"
#endif

// Automatic brightness compensation for CRT modes.
// BFI at 50% duty cycle halves average brightness → 2× compensation.
// Scanlines black every other row → 1.25× compensation (perceptually less severe).
// Both combined → 2.5×. lcd_led_duty_cycle is never modified; compensation only
// affects the PWM register so settings save/load always reflect the user's real preference.
// Phosphor decay levels per bright phase (% of compensated peak), repeated every 60Hz.
// 4 bright phases per 60Hz cycle at 240Hz BFI: 100%→70%→35%→10%.
// In .data (SRAM), by name: crt_strobe (SRAM) reads it from core1's scanout,
// the GBA's under its scan lock, and a table in flash is a flash read there
// (gba_video.h). Not just "not const": LTO sees nothing writes it and puts it
// in .rodata anyway.
static uint8_t phosphor_levels[4] __attribute__((section(".data.phosphor_levels"))) = {100, 85, 65, 45};

// scanline_gain: the boost for the scanlines actually drawn this frame --
// 1.25 for the GB-style black lines, less for the dimmed mask indexed frames
// get (SMS_SCANLINE_DIM_PCT), 1.0 when none are drawn. Only applied in the
// modes that have scanlines.
static inline uint16_t crt_compensated_brightness(uint16_t base, float scanline_gain) {
    float comp = (float)base;
    if (crt_mode == CRT_SCANLINES || crt_mode == CRT_BOTH) comp *= scanline_gain;
    // BFI and Phosphor both use 2× to compensate for 50% dark duty cycle.
    if (crt_mode == CRT_BFI || crt_mode == CRT_BOTH || crt_mode == CRT_PHOSPHOR) comp *= 2.0f;
    return (uint16_t)(comp > (float)MAX_BRIGHTNESS ? (float)MAX_BRIGHTNESS : comp);
}

// Cached conversion of CGB 15-bit palette entries to output RGB565.
#if WALNUT_FULL_GBC_SUPPORT
static uint16_t cgb_palette_rgb565_cache[0x40];
static uint8_t cgb_palette_wash_cache = 0xFF;
static uint8_t cgb_palette_warmth_cache = 0xFF;
static uint32_t cgb_palette_epoch_cache = UINT32_MAX;
static bool cgb_palette_cache_valid = false;
#endif

static uint16_t *black_fb = NULL;
bool black_fb_init(void) {
    if (black_fb) return true;  // already allocated

    black_fb = (uint16_t *)malloc(sizeof(uint16_t) * EMU_FB_W);
    if (!black_fb) return false;

    memset(black_fb, 0, sizeof(uint16_t) * EMU_FB_W);
    return true;
}
void black_fb_deinit(void) {
    if (!black_fb) return;
    free(black_fb);
    black_fb = NULL;
}

// MARK: - RENDER LOOP
// "Worker thread" for each core

typedef enum { FB_FREE = 0, FB_READY = 1, FB_DISPLAYED = 2 } fb_state_t;

typedef struct {
    uint16_t data[EMU_FB_H][EMU_FB_W];
    uint32_t state;   // store fb_state_t values here
} framebuffer_t;

// three buffers
static framebuffer_t *fb0 = NULL;
static framebuffer_t *fb1 = NULL;
static framebuffer_t *fb2 = NULL;

// Core1 display pointer (core1 reads it constantly)
static framebuffer_t *front_fb = NULL;

// Core0-only write/free pointers
static framebuffer_t *write_fb = NULL;
static framebuffer_t *free_fb  = NULL;

// Cross-core mailbox: published by core0, consumed by core1
static framebuffer_t *ready_fb = NULL;  // atomic pointer

static framebuffer_t *freed_fb = NULL; // core1->core0 mailbox

// MARK: - INDEXED FRAMES (roadmap Phase 3b: Master System, later NES)
// Systems wider than 160 hand over 8-bit frames, FB_IDX_W (256) bytes a row,
// that core1 expands through a 256-entry RGB565 LUT and scales 5:4 to 320 wide
// (render_scanline_idx) and by the same ratio down the panel, centred in the
// 288-line game window (SMS 192 -> 240 lines, 224 -> 280; NES 240 -> 288).
//
// Byte = (palette bank << 5) | colour (0..31). Each frame carries 8 banks of 32
// colours in its LUT: the core starts every frame in bank 0 and moves to the
// next bank when the game changes its palette mid-frame (raster effects such as
// water lines), so each line keeps the colours it was drawn with.
//
// Memory: NO extra RAM. An indexed session is double-buffered over the three GB
// framebuffers, which are idle while it runs: buffer k = the LUT and rows
// 0..177 in fb<k>, rows 178.. in half k of fb2 (268 rows each). The RGB buffers
// keep their addresses -- apps alias them as LVGL buffers and Photos / Music
// free the spare -- and are cleared when the session ends (fb_idx_end).
#if NATIVE_320_OUTPUT
#define FB_IDX_W      256
#define FB_IDX_MAX_H  240
#define FB_IDX_LUT_N  256
#define FB_WIN_H      (2 * EMU_FB_H)   // the game window on the panel: 288 lines

typedef struct {
    uint16_t *lut;              // FB_IDX_LUT_N RGB565 entries
    uint8_t  *rows_a;           // rows [0, split)
    uint8_t  *rows_b;           // rows [split, ...)
    uint16_t  split;
    uint16_t  src_h;            // rows in this frame; 0 = nothing yet (black)
    uint32_t  state;            // fb_state_t
} fb_idx_t;

#define FB_IDX_A_BYTES (sizeof(((framebuffer_t *)0)->data))
#define FB_IDX_A_ROWS  ((FB_IDX_A_BYTES - FB_IDX_LUT_N * sizeof(uint16_t)) / FB_IDX_W)
#define FB_IDX_B_ROWS  ((FB_IDX_A_BYTES / 2) / FB_IDX_W)
_Static_assert(FB_IDX_A_ROWS + FB_IDX_B_ROWS >= FB_IDX_MAX_H,
               "two indexed frames must fit in the three GB framebuffers");
_Static_assert((FB_IDX_A_BYTES / 2) % 4 == 0, "fb2 halves stay word aligned");

static fb_idx_t  fb_idx[2];
static fb_idx_t *idx_front = NULL;    // core1 scans this one
static fb_idx_t *idx_write = NULL;    // core0 draws into this one (core0 only)
static fb_idx_t *idx_ready = NULL;    // core0 -> core1 mailbox (atomic)
// true while an indexed session runs: core1 scans idx_front instead of front_fb.
static bool fb_indexed = false;
// core1's copy of fb_indexed, taken at its last vsync (core0 waits on it).
static bool fb_mode_seen = false;
// core0 -> core1: draw black from the next line on, whatever the mode (switches).
static bool fb_blank = false;
// core1 only: the shown frame's LUT dimmed for the scanline mask (SMS_SCANLINE_DIM_PCT).
static uint16_t idx_dim_lut[FB_IDX_LUT_N];

static inline uint8_t *fb_idx_row(const fb_idx_t *f, unsigned r) {
    return r < f->split ? f->rows_a + r * FB_IDX_W
                        : f->rows_b + (r - f->split) * FB_IDX_W;
}
#endif

// MARK: - HI-RES UI SURFACE (UI_HIRES: home screen + Photos)
// A 320x288 RGB565 surface core1 scans out 1:1 into the same 288-line window the
// doubled 160x144 surfaces fill (same top padding, same place on the panel).
//
// Memory: NO extra RAM, like the indexed frames. 288 rows of 640 B = 184,320 B =
// exactly the four 160x144 buffers fb_init() leaves behind -- fb0, fb1, fb2 and
// lvgl_fb, 46,080 B each = 72 rows each -- so the surface is laid over them, 72
// rows per buffer, and lv_buf1 (also 46,080 B) is LVGL's 72-row draw buffer.
// Every buffer keeps its address, and all four are cleared when the surface
// ends (ui_hires_end), so the next app finds them black, as fb_init made them.
//
// While ui_hires is up core1 scans the surface whatever show_gui says: a game
// frame never runs at the same time, and this way no order of show_gui vs.
// ui_hires can show the surface's rows read as 160-wide game rows.
#if UI_HIRES
#define HIRES_W           320
#define HIRES_H           (2 * DISP_VER_RES)   // 288: the game window
#define HIRES_CHUNK_ROWS  (DISP_VER_RES / 2)   // 72 rows per 160x144 buffer
#define HIRES_CHUNK_BYTES ((size_t)HIRES_CHUNK_ROWS * HIRES_W * sizeof(uint16_t))
#define HIRES_DRAW_ROWS   HIRES_CHUNK_ROWS     // lv_buf1 as a 320-wide draw buffer
_Static_assert(HIRES_CHUNK_BYTES == (size_t)DISP_HOR_RES * DISP_VER_RES * sizeof(uint16_t),
               "a 320x72 chunk is exactly one 160x144 buffer");
_Static_assert(UI_HR_W == HIRES_W && UI_HR_H == HIRES_H, "UI_HR_* is the surface size");

static uint16_t *hires_chunk[4];   // rows 0-71, 72-143, 144-215, 216-287
static bool      ui_hires = false; // core0 -> core1: scan the surface

static inline uint16_t *hires_row(uint32_t r) {
    return hires_chunk[r / HIRES_CHUNK_ROWS] + (r % HIRES_CHUNK_ROWS) * HIRES_W;
}
#endif

// Alias with 2D array syntax
static uint16_t (*lvgl_fb)[DISP_HOR_RES];
#define lvgl_fb_bytes   ((size_t)DISP_HOR_RES * (size_t)DISP_VER_RES * sizeof(uint16_t))
#define LVGL_BUF1_BYTES ((size_t)DISP_HOR_RES * (size_t)LV_BUF_LINES * sizeof(lv_color_t))

// core1 scans the UI surface and the game frame through the same 160x144
// path (render_loop), so the two must stay the same size until Phase 3a.
_Static_assert(DISP_HOR_RES == EMU_FB_W && DISP_VER_RES == EMU_FB_H,
               "UI surface and game frame share the 160x144 scan-out path");
// Alias backbuffer as 1D LVGL buffer
static lv_color_t *lv_buf1;

static bool show_gui = false;


#define ENABLE_INTERLACING ENABLE_SCANLINES && 0
bool interlacing_field = 1; // 0 = even, 1 = odd
uint16_t scanline_count = 0;

#define ADD_TOP_PADDING 1
#define TOP_PADDING 6          // default vertical display offset (black scanlines at top)
#define TOP_PADDING_MAX 30     // clamp for the runtime-adjustable display offset
// Runtime-adjustable vertical display offset. render_loop() reads this every
// frame (see the ADD_TOP_PADDING checks below), so edits from the Settings app
// shift the image live with no reboot. Persisted in system.bin and restored at
// boot by read_system_settings().
uint16_t g_top_padding = TOP_PADDING;
uint16_t top_padding_counter = 0;

#if ENABLE_FRAME_DEBUGGING
static uint32_t fps_last_time = 0;
static uint32_t fps_counter = 0;
#endif
#if SKIP_FRAMES
uint8_t fps_divider = 4;
uint8_t fps_skip_counter = 0;
#endif
static bool core1_parked = false;

// Set by shutdown_lcd() only when it ACTUALLY reset core1, cleared by start_lcd()
// when it relaunches. multicore_launch_core1() does not reset core1 itself -- it's a
// pure FIFO handshake that only completes if core1 is sitting in the bootrom wait
// loop -- so launching a still-running core1 hangs core0 in
// multicore_fifo_pop_blocking(). shutdown_lcd() can now decline to reset (see the
// park-timeout path there), so the two sides have to agree on what happened rather
// than assume the reset went through.
static bool core1_needs_launch = false;

// Explicit display freeze (see scanvideo_set_display_enable() in scanvideo.c).
// When true, render_loop() stops generating scanlines and parks core1; the timing
// PIO keeps emitting HSYNC/VSYNC/DOTCLK with DE held low, so the DE-mode panel stays
// synced and holds its last frame from GRAM. Toggle via display_freeze()/display_resume().
static bool display_frozen = false;

bool wait_for_core1_parked(uint32_t timeout_us) {
    uint64_t start = time_us_64();

    while (!__atomic_load_n(&core1_parked, __ATOMIC_ACQUIRE)) {
        if ((time_us_64() - start) > timeout_us) {
            return false;   // timed out
        }
        tight_loop_contents();
    }
    return true;
}

// MARK: - CRT BACKLIGHT
// The backlight half of the CRT modes, shared by render_loop and an external
// picture's scanout (fb_ext, below): the level for each refresh, and the BFI /
// phosphor strobe within it. RAM-resident like render_loop: core1 calls them
// between scanlines.
// Phosphor decay: crt_phosphor_step (0-3) picks the next bright phase's level;
// it restarts every 2 refreshes (= 1 game frame at 60 Hz).
static uint32_t crt_refreshes     = 0;
static uint8_t  crt_phosphor_step = 0;

// The light boost for a dimmed-line mask (indexed frames, GBA): its average
// light is (100 + DIM) / 2 percent, made up with the same perceptual weighting
// as the GB lines (their 50% loss gets 1.25x): half the loss (50% dim -> 1.125x).
#define CRT_DIM_MASK_GAIN (1.0f + 0.5f * (100 - SMS_SCANLINE_DIM_PCT) / 100.0f * 0.5f)

// The CRT effects only show over gameplay: a game running, no battery save,
// no menu.
static inline bool crt_effects_on(void) {
    return __atomic_load_n(&emu_active, __ATOMIC_ACQUIRE)
        && (run_mode != MODE_POWERSAVE)
        && !__atomic_load_n(&show_gui, __ATOMIC_ACQUIRE);
}

// A new refresh. The modes that don't strobe set the backlight here, which
// also restores it when BFI / phosphor are turned off; those two set it per
// line (crt_strobe). scanline_gain: the boost for the scanlines this refresh
// draws (render_loop). One PWM write each, so GCC has no tails to duplicate:
// these are SRAM for every app.
static void __no_inline_not_in_flash_func(crt_refresh_begin)(float scanline_gain) {
    // The mode showing this refresh (none outside gameplay)
    const uint8_t mode = crt_effects_on() ? crt_mode : CRT_OFF;
    if (mode != CRT_BFI && mode != CRT_BOTH && mode != CRT_PHOSPHOR) {
        uint16_t level = lcd_led_duty_cycle;
        if (mode == CRT_SCANLINES) level = crt_compensated_brightness(level, scanline_gain);
        lcd_set_pwm_direct(level);
    }
    // Phosphor: reset decay step every 2 display frames (60Hz cycle).
    crt_refreshes++;
    if (mode == CRT_PHOSPHOR && (crt_refreshes % 2 == 0)) {
        crt_phosphor_step = 0;
    }
}

// Line `scanline_count` of the refresh, a multiple of BFI_SCANLINES_PER_TOGGLE,
// with crt_effects_on(): BFI and phosphor switch the backlight.
static void __no_inline_not_in_flash_func(crt_strobe)(uint32_t scanline_count, float scanline_gain) {
    const uint8_t mode = crt_mode;
    if (mode != CRT_BFI && mode != CRT_BOTH && mode != CRT_PHOSPHOR) return;
    const bool bright = ((scanline_count / BFI_SCANLINES_PER_TOGGLE) % 2 == 0);
    uint32_t level = crt_compensated_brightness(lcd_led_duty_cycle, scanline_gain);
    if (mode != CRT_PHOSPHOR) {
        // Hard BFI: full bright or full dark (CRT_STROBE_PCT = 0).
        if (!bright) level = level * CRT_STROBE_PCT / 100;
    } else {
        // Phosphor: bright phases follow exponential decay curve; dark phases = 0.
        level = bright ? level * phosphor_levels[crt_phosphor_step++ % 4] / 100 : 0;
    }
    lcd_set_pwm_direct((uint16_t)level);
}

#if NATIVE_320_OUTPUT
// MARK: - EXTERNAL PICTURE (GBA: docs/gba-emerald.md §17 phase 3)
// A system whose picture core1 has to build between scanlines takes core1's
// loop over while that picture is up. GBA: core1 draws the lines the core
// captures (the deferred PPU), scales them 4:3 and flips its own two frames
// tear-free (gba_video.h). render_loop calls core1_run() and gets core1 back
// when it returns:
//  - at once (fb_ext_stop): SD work or a display freeze (render_loop parks),
//    or the session is over (fb_ext_end);
//  - for the menu (show_gui), once the system's own work is done. render_loop
//    draws the menu from lvgl_fb, and calls core1_run() again when it shuts.
// The system uses fb0-fb2's memory for its own frames, so the frame view
// (screenshots, the picker backdrop) reads its frame through view_row.
typedef struct {
    void (*core1_run)(void);               // core1, RAM-resident: the picture, until it must hand back
    const uint16_t *(*view_row)(int y);    // core0: RGB565 row y (< h) of the frame on screen
    uint16_t w, h;                         // that frame's size
    int (*view_h)(void);                   // core0, optional: the height of the frame on screen now, if it varies (h: its most)
} fb_ext_t;
static const fb_ext_t *fb_ext = NULL;      // core0: fb_ext_begin / fb_ext_end
static bool fb_ext_running = false;        // core1 is inside core1_run()

// core1_run() must return now.
static inline bool fb_ext_stop(void) {
    return __atomic_load_n(&sd_busy, __ATOMIC_ACQUIRE)
        || __atomic_load_n(&display_frozen, __ATOMIC_ACQUIRE)
        || !__atomic_load_n(&fb_ext, __ATOMIC_ACQUIRE);
}
#endif

// RAM-resident (.time_critical): core1's scanout hot path must not fetch from
// XIP flash. A heavy PSRAM burst on core0 (e.g. the 1 MB playlist qsort at
// "prefetch done") saturates the shared QMI bus and thrashes the XIP cache,
// stalling flash code fetches just long enough to underrun a scanline = one
// glitched line. Running render_loop/render_scanline from RAM makes core1
// immune to that contention. __no_inline_* is required: with LTO these would
// otherwise inline up into main_core1 (flash) and the section would be dropped.
void __no_inline_not_in_flash_func(render_loop)() {
    static uint32_t last_frame_num = 0;
    static uint32_t y = 0;
#if NATIVE_320_OUTPUT
    // Back from an external picture (fb_ext) mid-refresh: black until the next one.
    static bool ext_resync = false;
    // Indexed frames (fb_indexed): mode, buffer and geometry fixed at each vsync.
    static bool      idx_mode  = false;
    static fb_idx_t *idx_cur   = NULL;
    static uint32_t  idx_h     = 0;     // source rows
    static uint32_t  idx_out_h = 0;     // panel lines they fill (5:4, capped at FB_WIN_H)
    static uint32_t  idx_voff  = 0;     // first of them within the game window
    static uint32_t  win_line  = 0;     // game-window lines scanned so far this frame
#endif
    // Set per frame: the backlight boost for the scanlines this frame actually
    // draws (GB-style black lines, or the dimmed mask of indexed frames).
    static float scanline_gain = 1.25f;

    while (true) {
        if (__atomic_load_n(&sd_busy, __ATOMIC_ACQUIRE) ||
            __atomic_load_n(&display_frozen, __ATOMIC_ACQUIRE)) {
            // Park core1 and stop generating scanlines.
            //  - sd_busy: protects the SD transaction.
            //  - display_frozen: the timing PIO keeps running with DE low, so the panel
            //    holds its last frame while core1 + the bus are freed (explicit freeze).
            __atomic_store_n(&core1_parked, true, __ATOMIC_RELEASE);

            // Park until sd_busy / display_frozen clears.
            //
            // MUST stay lock-free: core0 can multicore_reset_core1() at ANY instant
            // while we sit here (shutdown_lcd(_, true) on the sleep path), and it can
            // only see the core1_parked flag above -- it has no idea where inside this
            // branch we actually are. sleep_ms() is NOT safe here: it goes through
            // sleep_until() -> add_alarm_at() on the SHARED default alarm pool, which
            // takes a hardware spinlock and mutates the pool's linked list. Getting
            // reset inside that window leaves the spinlock locked forever (HW spinlocks
            // have no owner and no auto-release), and core0's very next sleep_ms() --
            // hyper_underclock_cpu() on the way into sleep -- blocks on it until the
            // watchdog reboots the board. That was the random "crashes going INTO
            // pocket sleep after N sleeps": a few-percent dice roll per sleep entry.
            //
            // busy_wait_us_32() only polls the timer register, so a reset landing
            // anywhere in this loop is safe. Same 1ms cadence as before.
            busy_wait_us_32(1000);
            // this is so much more stable than using wfe here..
            // wfe just doesn't always wake up for some reason, even with the doorbell.
            __wfi();

            __atomic_store_n(&core1_parked, false, __ATOMIC_RELEASE);
            continue;
        }
#if NATIVE_320_OUTPUT
        // An external picture (GBA) runs core1 itself while it is up and the
        // menu is shut. fb_ext_running goes up BEFORE fb_ext is read again, so
        // fb_ext_end() either sees core1 inside or core1 sees it gone.
        if (__atomic_load_n(&fb_ext, __ATOMIC_ACQUIRE) &&
            !__atomic_load_n(&show_gui, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&fb_ext_running, true, __ATOMIC_SEQ_CST);
            const fb_ext_t *e = __atomic_load_n(&fb_ext, __ATOMIC_SEQ_CST);
            if (e) e->core1_run();
            __atomic_store_n(&fb_ext_running, false, __ATOMIC_SEQ_CST);
            // It hands back mid-refresh: the menu's first refresh would start
            // partway down the panel.
            ext_resync = true;
            continue;
        }
#endif
        // Wait for scanvideo to be ready for next scanline
        struct scanvideo_scanline_buffer *scanline_buffer =
            scanvideo_begin_scanline_generation(false);

        if (!scanline_buffer) {
            // no scanline ready right now; allow sd_busy to be observed quickly
            // __wfe();
            continue;
        }

        uint32_t frame_num = scanvideo_frame_number(scanline_buffer->scanline_id);
#if NATIVE_320_OUTPUT
        if (ext_resync) {
            // Not a new refresh: the rest of this one stays black (y past the
            // frame), the next one starts at its top.
            ext_resync = false;
            last_frame_num = frame_num;
            y = EMU_FB_H;
        }
#endif

        // Only update frame pointer when a new frame is ready
        if (frame_num != last_frame_num) {
            // cracked the code for the potential of ui processing on core1 without display glitches
            // hold the data in gram from somewhere else presumably when we enter the music player
            // then here in the vblank we can set the DEN pin low to stop the display from 
            // receiving updates from the dpi which would be garbage while we are doing the processing
            // then once done we let go of the DEN pin and the display will update with fresh data fed through GRAM.
            // lcd_hold_from_gram(true); 
            // scanvideo_set_display_enable(false);
            // sleep_ms(100); // ensure any in-flight scanlines finish with the old frame pointer before we swap
            // scanvideo_set_display_enable(true);
            last_frame_num = frame_num;
            y = 0;
#if SKIP_FRAMES
            fps_skip_counter++;
            if (fps_skip_counter == fps_divider) {
#endif
#if NATIVE_320_OUTPUT
                // Indexed session: double-buffered hand-off of fb_idx_t frames.
                idx_mode = __atomic_load_n(&fb_indexed, __ATOMIC_ACQUIRE);
                __atomic_store_n(&fb_mode_seen, idx_mode, __ATOMIC_RELEASE);
                if (idx_mode) {
                    fb_idx_t *inext = __atomic_exchange_n(&idx_ready, NULL, __ATOMIC_ACQUIRE);
                    if (inext) {
                        fb_idx_t *iold = __atomic_load_n(&idx_front, __ATOMIC_RELAXED);
                        __atomic_store_n(&idx_front, inext, __ATOMIC_RELEASE);
                        __atomic_store_n(&inext->state, FB_DISPLAYED, __ATOMIC_RELEASE);
                        // core0 may have drawn into the displayed buffer after a
                        // bounded wait (fb_idx_frame_begin) -- then old == next.
                        if (iold && iold != inext)
                            __atomic_store_n(&iold->state, FB_FREE, __ATOMIC_RELEASE);
                        __sev();
                    }
                    idx_cur   = __atomic_load_n(&idx_front, __ATOMIC_ACQUIRE);
                    idx_h     = idx_cur ? idx_cur->src_h : 0;
                    idx_out_h = (idx_h * 5u) / 4u;
                    if (idx_out_h > FB_WIN_H) idx_out_h = FB_WIN_H;
                    idx_voff  = (FB_WIN_H - idx_out_h) / 2u;
                }
                win_line = 0;
                // Mask of dimmed lines (CRT_DIM_MASK_GAIN) or the GB lines.
                scanline_gain = !idx_mode ? 1.25f : CRT_DIM_MASK_GAIN;
#if SMS_SCANLINE_DIM_PCT > 0
                // The dimmed copy of the frame's palette the mask lines use.
                // The shown buffer's LUT doesn't change while it is shown, so
                // once per refresh is enough (~3k cycles, between lines).
                // Only when the mask is actually drawn: not under the menu, and
                // never in battery save (180 MHz: ~4.3k cycles a line).
                if (idx_mode && idx_cur && idx_h &&
                    (crt_mode == CRT_SCANLINES || crt_mode == CRT_BOTH) &&
                    __atomic_load_n(&emu_active, __ATOMIC_ACQUIRE) &&
                    run_mode != MODE_POWERSAVE &&
                    !__atomic_load_n(&show_gui, __ATOMIC_ACQUIRE)) {
                    const uint32_t k = (SMS_SCANLINE_DIM_PCT * 256u) / 100u;
                    for (unsigned i = 0; i < FB_IDX_LUT_N; i++) {
                        const uint32_t p = idx_cur->lut[i];
                        idx_dim_lut[i] = (uint16_t)(((((p >> 11) & 0x1Fu) * k >> 8) << 11) |
                                                    ((((p >> 5) & 0x3Fu) * k >> 8) << 5) |
                                                    (((p & 0x1Fu) * k) >> 8));
                    }
                }
#endif
#endif
                // Grab newest ready buffer (and clear mailbox)
                framebuffer_t *next = __atomic_exchange_n(&ready_fb, NULL, __ATOMIC_ACQUIRE);

                if (next) {
                    // If somehow it isn't READY, ignore (safety)
                    if (__atomic_load_n(&next->state, __ATOMIC_ACQUIRE) == FB_READY) {
                        framebuffer_t *old = __atomic_load_n(&front_fb, __ATOMIC_RELAXED);
                        __atomic_store_n(&front_fb, next, __ATOMIC_RELEASE);


                        // States: new is displayed, old becomes free
                        __atomic_store_n(&next->state, FB_DISPLAYED, __ATOMIC_RELEASE);
                        __atomic_store_n(&old->state,  FB_FREE,      __ATOMIC_RELEASE);

                        __atomic_store_n(&freed_fb, old, __ATOMIC_RELEASE);
                        __sev();
                    }
                }
#if SKIP_FRAMES
            }
#endif
#if ENABLE_FRAME_DEBUGGING
            // Only count a frame if we swapped or at least reached a new video frame
            fps_counter++;

            uint32_t now = time_us_32();
            if (now - fps_last_time >= 1000000) { // 1 second
                printf("FPS: %lu\n", fps_counter);
                fps_counter = 0;
                fps_last_time = now;
            }
#endif
            scanline_count = 0;
#if ENABLE_INTERLACING
            interlacing_field = !interlacing_field;
#endif
#if ADD_TOP_PADDING
            top_padding_counter = 0;
#endif
            // At the start of each frame, set the correct backlight for non-BFI/phosphor modes.
            // BFI and Phosphor manage the backlight themselves per-scanline below.
            // This also handles restoring normal brightness when those modes are disabled.
            crt_refresh_begin(scanline_gain);
        }
        // Render scanline
        framebuffer_t *fb = __atomic_load_n(&front_fb, __ATOMIC_ACQUIRE);

        // Common CRT guard: BFI and scanlines both require GB gameplay, no power save, no GUI.
        bool crt_active = crt_effects_on();

        // BFI/Phosphor: fire at every toggle boundary (every BFI_SCANLINES_PER_TOGGLE scanlines).
        if ((scanline_count % BFI_SCANLINES_PER_TOGGLE == 0) && crt_active) {
            crt_strobe(scanline_count, scanline_gain);
        }

        // Scanlines active for CRT_SCANLINES and CRT_BOTH modes only.
        // Even scanlines = content, odd = black. Y advances on content lines.
        // Without scanlines: both scanlines show content (software line doubling),
        // y advances on odd scanlines (after second copy of each row).
        bool gui_now = __atomic_load_n(&show_gui, __ATOMIC_ACQUIRE);
        bool in_window = (!ADD_TOP_PADDING || (top_padding_counter > g_top_padding));
#if NATIVE_320_OUTPUT
        // Indexed frames are scaled 5:4 down the panel, so the 2x-only CRT
        // scanline pattern does not apply to them (BFI / phosphor still do).
        bool idx_now = idx_mode && !gui_now;
        bool blank_now = __atomic_load_n(&fb_blank, __ATOMIC_ACQUIRE);
#else
        const bool idx_now = false, blank_now = false;
#endif
        bool scanlines_active = (crt_mode == CRT_SCANLINES || crt_mode == CRT_BOTH)
                             && crt_active && !idx_now;
        bool is_even_scanline = (scanline_count % 2 == 0);
        bool is_content_scanline = scanlines_active ? is_even_scanline : true;
        bool advance_y = scanlines_active ? is_even_scanline : !is_even_scanline;

#if UI_HIRES
        // The 320x288 surface, one row per panel line of the game window. Plain
        // copy, ~half the work of the 2x path below.
        if (__atomic_load_n(&ui_hires, __ATOMIC_ACQUIRE)) {
            if (in_window && !blank_now && win_line < HIRES_H)
                render_scanline_320(scanline_buffer, hires_row(win_line));
            else
                render_scanline(scanline_buffer, black_fb);
        } else
#endif
#if NATIVE_320_OUTPUT
        if (idx_now) {
            uint32_t oy = win_line - idx_voff;   // wraps above the picture: fails < idx_out_h
            // Scanline mask: every other panel line through the dimmed LUT.
            bool dim_line = SMS_SCANLINE_DIM_PCT > 0
                         && (crt_mode == CRT_SCANLINES || crt_mode == CRT_BOTH) && crt_active
                         && (oy & 1u);
            if (in_window && !blank_now && oy < idx_out_h) {
                uint32_t r = (oy * idx_h) / idx_out_h;
                render_scanline_idx(scanline_buffer, fb_idx_row(idx_cur, r),
                                    dim_line ? idx_dim_lut : idx_cur->lut);
            } else {
                render_scanline(scanline_buffer, black_fb);
            }
        } else
#endif
        {
            // No game frame (fb NULL): an external picture (GBA) has no
            // fb0-fb2, so only its UI lines come from this path. show_gui can
            // go off between the loop's top (which would have handed the line
            // to core1_run()) and gui_now -- the menu closing -- so that one
            // line is black, and the next goes to core1_run(). Reading
            // front_fb there faulted on core1 (GBA run 22).
            const uint16_t *src = black_fb;
            if ((y < EMU_FB_H) && is_content_scanline && in_window && !blank_now) {
                if (gui_now) src = lvgl_fb[y];
                else if (fb) src = fb->data[y];
            }
            render_scanline(scanline_buffer, src);
        }

        scanvideo_end_scanline_generation(scanline_buffer);

        if (advance_y && in_window) {
            y++;
        }
#if NATIVE_320_OUTPUT
        if (in_window) win_line++;
#endif
#if ADD_TOP_PADDING
        top_padding_counter++;
#endif
        scanline_count++;
    }
}

// MARK: - CORE1 DOORBELL SETUP
#define ENABLE_DOORBELL 1
static uint8_t g_core1_db = 0xFF;
bool doorbell_setup = false;

// ISR runs on CORE1 when CORE0 rings the doorbell
static void __isr core1_doorbell_isr(void) {
    multicore_doorbell_clear_current_core(g_core1_db);
}

static inline void core1_doorbell_setup() {
    g_core1_db = multicore_doorbell_claim_unused((1<<NUM_CORES) -1, true);

    uint irq = multicore_doorbell_irq_num(g_core1_db); // resolves to SIO_IRQ_BELL(_NS) as needed by SDK
    irq_set_exclusive_handler(irq, core1_doorbell_isr);
    irq_set_enabled(irq, true);
    doorbell_setup = true;
}

static inline void core1_doorbell_free(void) {
    if (!doorbell_setup) return;
    if (g_core1_db == 0xFF) { // never successfully claimed
        doorbell_setup = false;
        return;
    }

    uint irq = multicore_doorbell_irq_num(g_core1_db);

    // stop ISR first
    irq_set_enabled(irq, false);

    // clear any latched state for this core
    multicore_doorbell_clear_current_core(g_core1_db);

    // optional cleanup (fine to omit if you prefer)
    irq_remove_handler(irq, core1_doorbell_isr);
    // if your SDK doesn't have irq_remove_handler():
    // irq_set_exclusive_handler(irq, NULL);

    // "free" the doorbell claim (the SDK name is unclaim)
    multicore_doorbell_unclaim(g_core1_db, (1u << NUM_CORES) - 1u);

    g_core1_db = 0xFF;
    doorbell_setup = false;
}

// MARK: - MAIN CORE1 LOOP
_Noreturn
void main_core1(void) {
#if ENABLE_DOORBELL
    if (!doorbell_setup) core1_doorbell_setup();
#endif
#if SCANVIDEO_FEED_IRQ_ON_CORE1
    // Claim the scanvideo PIO/DMA feed IRQ on CORE1 (priorities + NVIC enable on
    // THIS core) and start the engine. scanvideo_feed_irq_enable() also latches off
    // scanvideo_timing_enable()'s NVIC management, so core0's later timing toggles
    // (shutdown_lcd/start_lcd) only start/stop the engine sources and never re-grab
    // the IRQ onto core0. Runs on every (re)launch of core1, so it re-claims after a
    // core1 reset (sleep/wake). See SCANVIDEO_FEED_IRQ_ON_CORE1 in settings.h.
    scanvideo_feed_irq_enable(true);
    scanvideo_timing_enable(true);
#endif
    #if !PICO_SCANVIDEO_ENABLE_DEN_PIN
    #warning "We'll take this out at some point"
    gpio_write(GPIO_DPI_DEN, 1);
    #endif
    render_loop();

    HEDLEY_UNREACHABLE();
}

// MARK: - DISPLAY FREEZE / RESUME (explicit API, call from core0)
//
// The ILI9488 will NOT self-refresh the glass from GRAM while it is in RGB/DOTCLK
// display mode (B6h DM=1) — in that mode the panel refresh is locked to the incoming
// DOTCLK frame stream, so holding DE low just lets the TFT pixels discharge and the
// image fades over ~1s (datasheet p.53: "If DM = 1, the external DOTCLK cannot be
// stopped unless it enters the Sleep-In mode").
//
// To actually hold a still image we flip B6h's DM bit to 0, which switches the panel
// to refresh the glass from its GRAM using its own internal oscillator, independent of
// DOTCLK/DE (our BYPASS=0 means the live frame is already stored in GRAM). The SPI
// command channel is on separate pins from the DPI bus, so we can send this mid-stream
// exactly like sleep_lcd()/wake_lcd() do.
//   B6h param1 = 0x32 -> BYPASS0 RCM0(DE) RM1 DM1 ... : normal RGB/DOTCLK display
//   B6h param1 = 0x22 -> same but DM0                 : internal-osc display from GRAM
//
// Freeze: latch the panel onto GRAM (DM=0), then park core1 + drop DE (now invisible to
// the panel, which is on its own clock). Resume: re-enable DE + let core1 regenerate a
// valid stream, then re-lock the panel to DOTCLK (DM=1).
//
// Call these from app/menu code on core0 only. They are no-ops if already in the
// requested state. Safe to leave the display frozen indefinitely.
void init_spi_lcd(void);     // defined below; needed here for the DM toggle
void writecommand(uint8_t cmd);
void writedata(uint8_t data);

// Switch the ILI9488 between internal-oscillator GRAM self-refresh (hold=true, DM=0)
// and live RGB/DOTCLK display (hold=false, DM=1). Mirrors sleep_lcd()'s runtime SPI
// bracketing: bitbang the command on the SPI pins, then hand them back to the SPI block.
static void lcd_hold_from_gram(bool hold) {
    init_spi_lcd();
    gpio_write(IOX_LCD_nCS, 0);            // start transmission
    writecommand(0xB6);
    writedata(hold ? 0x22 : 0x32);         // DM = 0 (hold) / 1 (live)
    writedata(0x02);                       // param2 unchanged (GS/SS/SM/ISC)
    gpio_write(IOX_LCD_nCS, 1);            // end transmission
    sleep_ms(1);
    gpio_set_function(GPIO_SPI0_SCK,  GPIO_FUNC_SPI);
    gpio_set_function(GPIO_SPI0_MOSI, GPIO_FUNC_SPI);
    gpio_set_function(GPIO_SPI0_MISO, GPIO_FUNC_SPI);
}

static inline void core1_wake(void) {
    // Mirror set_sd_busy()'s wake: nudge the doorbell (if claimed) and SEV so a parked
    // core1 promptly re-evaluates its park condition. Double-SEV per the existing note.
#if ENABLE_DOORBELL
    if (doorbell_setup && g_core1_db != 0xFF) {
        multicore_doorbell_set_other_core(g_core1_db);
    }
#endif
    __sev(); __sev();
}

// Defined later in battery.h (included after gpu.h). The image-holding freeze reuses these
// directly via the lcd_keep_alive flag (no backlight dim, no panel reset, no reconfig), so we
// don't duplicate the core1-park + scanvideo stop/start logic.
void shutdown_lcd(bool button_leds_off, bool shutdown_core1);
void start_lcd(bool button_leds_restore, bool start_core1);

void display_freeze(void) {
    if (__atomic_load_n(&display_frozen, __ATOMIC_ACQUIRE)) return;

    lcd_hold_from_gram(true);
    sleep_ms(20); // get one frame in gram
    // 3) Park core1 + stop the video engine via the proven path. lcd_keep_alive makes
    //    shutdown_lcd skip the backlight-off and the nRST panel reset; DE is already low so no
    //    missing-scanline fill reaches GRAM while core1 parks.
    lcd_keep_alive = true;
    __atomic_store_n(&display_frozen, true, __ATOMIC_RELEASE);
    shutdown_lcd(false, false);   // false: keep button LEDs; false: don't reset core1
}

void display_resume(void) {
    if (!__atomic_load_n(&display_frozen, __ATOMIC_ACQUIRE)) return;

    // Clear the freeze state FIRST so start_lcd's set_sd_busy(false) actually releases core1
    // (render_loop parks on sd_busy || display_frozen).
    __atomic_store_n(&display_frozen, false, __ATOMIC_RELEASE);

    // 1) Restart the video engine + unpark core1 via the proven path. lcd_keep_alive makes
    //    start_lcd skip the power-on-reset/reconfig and the backlight restore (it never dimmed).
    start_lcd(false, false);

    lcd_keep_alive = false;

    // 3) Let a few fresh, complete frames land in GRAM, then re-lock the panel to the live
    //    DOTCLK stream (DM=1).
    lcd_hold_from_gram(false);
}

void fb_deinit(void)
{
    if (fb0) { free(fb0); fb0 = NULL; }
    if (fb1) { free(fb1); fb1 = NULL; }
    if (fb2) { free(fb2); fb2 = NULL; }

    front_fb = NULL;
    write_fb = NULL;
    free_fb  = NULL;
    __atomic_store_n(&ready_fb, (framebuffer_t *)NULL, __ATOMIC_RELAXED);
    // core1's "I let this one go" mailbox too: fb_publish_frame() marks what it
    // finds there FB_FREE, and after a GBA session (which frees fb0-fb2 and
    // fb_init()s new ones) a stale pointer there is freed memory.
    __atomic_store_n(&freed_fb, (framebuffer_t *)NULL, __ATOMIC_RELAXED);
}

static framebuffer_t *fb_alloc_zeroed(void)
{
    framebuffer_t *p = (framebuffer_t *)malloc(sizeof(framebuffer_t));
    if (!p) return NULL;
    memset(p, 0, sizeof(*p));
    return p;
}

static bool lvgl_alloc_buffers() {
    // Full-screen framebuffer for what gets displayed (RGB565)
    if (!lvgl_fb) {
        // Allocate as a flat block, then alias as [ver][hor]
        void *p = malloc(lvgl_fb_bytes);
        if (!p) return false;

        memset(p, 0, lvgl_fb_bytes);
        lvgl_fb = (uint16_t (*)[DISP_HOR_RES])p;
    }

    // LVGL draw buffer (partial buffer, LVGL flushes chunks)
    if (!lv_buf1) {
        lv_buf1 = (lv_color_t *)malloc(LVGL_BUF1_BYTES);
        if (!lv_buf1) return false;

        memset(lv_buf1, 0, LVGL_BUF1_BYTES);
    }

    return true;
}

// Optional cleanup (call on shutdown if you want; not required)
static void lvgl_free_buffers(void) {
    if (lvgl_fb) {
        free((void*)lvgl_fb);
        lvgl_fb = NULL;
    }
    if (lv_buf1) {
        free(lv_buf1);
        lv_buf1 = NULL;
    }
}

void fb_init(void)
{
    fb_deinit();
    black_fb_deinit();

    fb0 = fb_alloc_zeroed();
    fb1 = fb_alloc_zeroed();
    fb2 = fb_alloc_zeroed();

    if (!fb0 || !fb1 || !fb2) {
        // Cleanup partial allocs
        fb_deinit();
        printf("E fb_init: malloc failed (need %u bytes each)\n",
               (unsigned)sizeof(framebuffer_t));
        return;
    }

    // Initial states
    fb0->state = FB_DISPLAYED;
    fb1->state = FB_FREE;
    fb2->state = FB_FREE;


    front_fb = fb0;   // core1 starts by displaying fb0
    write_fb = fb1;   // core0 starts writing fb1
    free_fb  = fb2;   // spare free buffer

    lvgl_alloc_buffers();
    
    __atomic_store_n(&ready_fb, (framebuffer_t *)NULL, __ATOMIC_RELAXED);

    black_fb_init();
}

// MARK: - DPI SETUP
// Must be done before sd and i2s init
void setup_dpi() {
    fb_init();

    scanvideo_setup(&VGA_MODE);

    // Give the scanline feed DMA channels bus-arbitration priority over every
    // other DMA master. The DPI PIO FIFO drains at pixel rate with tiny slack,
    // so the scanline DMA is the latency-critical master: a single lower-priority
    // read winning an arbitration tie (notably the 32-bit-audio DMA now streaming
    // straight from PSRAM over the shared QMI, see i2s_dma_write_direct*) can
    // stall the SRAM->PIO refill past the FIFO deadline -> one white scanline.
    // HIGH_PRIORITY only wins ties; DREQ-paced audio has ~45us of FIFO slack per
    // word so it never underruns from losing them. scanvideo claims DMA channels
    // 0..2 (scanline data) + 3..4 (chain/CB) in scanvideo_setup(), before sd/i2s
    // init grab any channel, so these numbers are stable; setting the bit on an
    // idle/unclaimed channel is harmless. al1_ctrl is the non-trigger CTRL alias,
    // so this is a safe atomic set-bit even while the feed is running.
    for (uint ch = 0; ch <= 4; ch++) {
        hw_set_bits(&dma_hw->ch[ch].al1_ctrl, DMA_CH0_CTRL_TRIG_HIGH_PRIORITY_BITS);
    }

#if !SCANVIDEO_FEED_IRQ_ON_CORE1
    // Legacy: core0 owns + starts the scanline feed here.
    scanvideo_timing_enable(true);
#endif
    // SCANVIDEO_FEED_IRQ_ON_CORE1: defer the feed-IRQ claim + engine start to
    // main_core1() so CORE1 (never core0) services the scanline feed.
}

static inline uint16_t *raw_scanline_prepare(struct scanvideo_scanline_buffer *dest, uint width) {
    assert(width >= 3);
    assert(width % 2 == 0);
    // +1 for the black pixel at the end, -3 because the program outputs n+3 pixels.
    dest->data[0] = COMPOSABLE_RAW_RUN | (width - 3 << 16);
    // After user pixels, 1 black pixel then discard remaining FIFO data
    dest->data[width / 2 + 2] = 0x0000u | (COMPOSABLE_EOL_ALIGN << 16);
    dest->data_used = width / 2 + 2;
    assert(dest->data_used <= dest->data_max);
    return (uint16_t *) &dest->data[1];
}

static inline void raw_scanline_finish(struct scanvideo_scanline_buffer *dest) {
    // Need to pivot the first pixel with the count so that PIO can keep up
    // with its 1 pixel per 2 clocks
    uint32_t first = dest->data[0];
    uint32_t second = dest->data[1];
    dest->data[0] = (first & 0x0000ffffu) | ((second & 0x0000ffffu) << 16);
    dest->data[1] = (second & 0xffff0000u) | ((first & 0xffff0000u) >> 16);
    dest->status = SCANLINE_OK;
}


// MARK: RENDER SCANLINE
void __no_inline_not_in_flash_func(render_scanline)(struct scanvideo_scanline_buffer *dest, const uint16_t *fb) {
    uint16_t *colour_buf = raw_scanline_prepare(dest, VGA_MODE.width); // VGA_MODE.width = 320

#if ENABLE_V_SCANLINES
    for (int x = 0; x < EMU_FB_W; x++) {
        colour_buf[x * 2]     = fb[x];     // original pixel
        colour_buf[x * 2 + 1] = 0x0000;    // black pixel
    }
#elif NATIVE_320_OUTPUT
    // Every 160-wide surface (game frame, UI, black) doubled to 320: the same
    // picture the PIO's xscale 2 produced. One word in (two pixels), two words
    // out. Inline loop for the same reason as the copy below (no memcpy/flash).
    const uint32_t *s32 = (const uint32_t *)fb;
    uint32_t       *d32 = (uint32_t *)colour_buf;
    for (unsigned i = 0; i < EMU_FB_W / 2; i += 2) {
        const uint32_t p0 = s32[i], p1 = s32[i + 1];
        d32[2 * i + 0] = (p0 & 0xFFFFu) * 0x10001u;
        d32[2 * i + 1] = (p0 >> 16)     * 0x10001u;
        d32[2 * i + 2] = (p1 & 0xFFFFu) * 0x10001u;
        d32[2 * i + 3] = (p1 >> 16)     * 0x10001u;
    }
#else
    // Inline word copy instead of memcpy(): keeps the whole hot path inside this
    // RAM-resident function. A memcpy() call lands in flash, which would still
    // stall under XIP-cache thrash from a core0 PSRAM burst — defeating the point
    // of __not_in_flash. fb rows and the scanline buffer are all 32-bit aligned
    // (VGA_MODE.width is even), so a uint32_t copy is safe.
    const uint32_t *s32 = (const uint32_t *)fb;
    uint32_t       *d32 = (uint32_t *)colour_buf;
    for (unsigned i = 0; i < (VGA_MODE.width * sizeof(uint16_t)) / sizeof(uint32_t); i++)
        d32[i] = s32[i];
#endif

    raw_scanline_finish(dest);
}

#if NATIVE_320_OUTPUT
// One row of an indexed frame (FB_IDX_W = 256 palette bytes) through its LUT,
// scaled 5:4 to 320: every 4 source pixels become 5, the 4th drawn twice
// (a b c d -> a b c d d). Nearest neighbour: sharp, slightly uneven columns.
// ~1k cycles a line against ~8.1k between lines at 340 MHz (~4.3k at the
// 180 MHz battery-save clock). RAM-resident like render_scanline.
void __no_inline_not_in_flash_func(render_scanline_idx)(struct scanvideo_scanline_buffer *dest,
                                                       const uint8_t *row, const uint16_t *lut) {
    uint16_t *colour_buf = raw_scanline_prepare(dest, VGA_MODE.width);
    const uint32_t *s32 = (const uint32_t *)row;
    uint32_t       *d32 = (uint32_t *)colour_buf;
    // 8 source pixels (two words) -> 10 output pixels (five words) per pass.
    for (unsigned i = 0; i < FB_IDX_W / 4; i += 2) {
        const uint32_t w0 = s32[i], w1 = s32[i + 1];
        const uint32_t a = lut[w0 & 0xFF], b = lut[(w0 >> 8) & 0xFF];
        const uint32_t c = lut[(w0 >> 16) & 0xFF], d = lut[w0 >> 24];
        const uint32_t e = lut[w1 & 0xFF], f = lut[(w1 >> 8) & 0xFF];
        const uint32_t g = lut[(w1 >> 16) & 0xFF], h = lut[w1 >> 24];
        d32[0] = a | (b << 16);
        d32[1] = c | (d << 16);
        d32[2] = d | (e << 16);
        d32[3] = f | (g << 16);
        d32[4] = h | (h << 16);
        d32 += 5;
    }
    raw_scanline_finish(dest);
}
#endif

#if UI_HIRES
// One 320-pixel row of the hi-res UI surface, 1:1. Inline word copy for the
// same reason as render_scanline (no memcpy: it lives in flash). RAM-resident.
void __no_inline_not_in_flash_func(render_scanline_320)(struct scanvideo_scanline_buffer *dest,
                                                       const uint16_t *row) {
    uint16_t *colour_buf = raw_scanline_prepare(dest, VGA_MODE.width);
    const uint32_t *s32 = (const uint32_t *)row;
    uint32_t       *d32 = (uint32_t *)colour_buf;
    for (unsigned i = 0; i < HIRES_W / 2; i += 4) {
        d32[i + 0] = s32[i + 0];
        d32[i + 1] = s32[i + 1];
        d32[i + 2] = s32[i + 2];
        d32[i + 3] = s32[i + 3];
    }
    raw_scanline_finish(dest);
}
#endif

// NOTE: the old manual scanvideo_display_enable() that bit-banged the DE GPIO was
// removed. DE is now owned by the scanvideo timing PIO; freeze/unfreeze the display
// with scanvideo_set_display_enable() in scanvideo.c instead.

#if ENABLE_LCD
// MARK: CORE0 FRAME HANDOFF (any core)
// A core renders each line into emu_fb_line(line) and calls fb_publish_frame()
// once after the last line of the frame. The palette/format conversion into
// that row is the core's own business (GB: lcd_draw_line() in gb.h).

// Row `line` of the frame core0 is building (core0-only pointer).
static inline uint16_t *emu_fb_line(uint_fast16_t line) {
    return write_fb->data[line];
}

// End of frame: publish this buffer as READY for core1 and rotate core0 onto a
// free one. core1 picks the newest READY buffer at its next vsync.
static inline void fb_publish_frame(void) {
    // 1) Pull any buffer core1 just freed (so we know what's actually free)
    framebuffer_t *ret = __atomic_exchange_n(&freed_fb, NULL, __ATOMIC_ACQUIRE);
    if (ret) {
        // Safety: ensure it's marked free (core1 should have done this already)
        __atomic_store_n(&ret->state, FB_FREE, __ATOMIC_RELEASE);
        free_fb = ret;
    }

    // 2) Publish finished frame (drop older if still pending)
    __atomic_store_n(&write_fb->state, FB_READY, __ATOMIC_RELEASE);

    framebuffer_t *prev_pending =
        __atomic_exchange_n(&ready_fb, write_fb, __ATOMIC_ACQ_REL);

    if (prev_pending) {
        // We are dropping it (it never got displayed) — reclaim it
        __atomic_store_n(&prev_pending->state, FB_FREE, __ATOMIC_RELEASE);

        // Optional: keep it as the free buffer candidate
        free_fb = prev_pending;
    }

    __sev();

    // 3) Rotate to a free buffer for the next frame
    if (free_fb && (__atomic_load_n(&free_fb->state, __ATOMIC_ACQUIRE) == FB_FREE)) {
        framebuffer_t *tmp = write_fb;
        write_fb = free_fb;
        free_fb  = tmp;     // old write_fb becomes our spare candidate
        // Optional: mark new write_fb as "in progress" if you add such a state
    } else {
        // No free buffer available -> drop next frame by reusing write_fb
        // Optional: drop counter here
    }

    // framebuffer_t *front_fb_local = __atomic_load_n(&front_fb, __ATOMIC_ACQUIRE);
    // framebuffer_t *write_fb_local = __atomic_load_n(&write_fb, __ATOMIC_ACQUIRE);
    // framebuffer_t *freed_fb_local  = __atomic_load_n(&free_fb,  __ATOMIC_ACQUIRE);
    // if (front_fb_local == write_fb_local || front_fb_local == freed_fb_local || write_fb_local == freed_fb_local) {
    //     printf("FB ptrs: front=%p write=%p free=%p\n", front_fb_local, write_fb_local, freed_fb_local);
    //     printf("E: framebuffer alias detected!\n");
    // }
}

#if NATIVE_320_OUTPUT
// MARK: CORE0 INDEXED FRAMES (see INDEXED FRAMES above)
static void fb_wait_mode_seen(bool want) {
    // Bounded: a parked core1 (SD work) takes the new mode at its next vsync anyway.
    uint32_t t0 = time_us_32();
    while (__atomic_load_n(&fb_mode_seen, __ATOMIC_ACQUIRE) != want &&
           (time_us_32() - t0) < 50000u)
        tight_loop_contents();
}

// Back to 160x144 RGB565 frames: blank the panel, clear the GB framebuffers the
// indexed frames were laid over and reset their hand-off to its fb_init() state.
// No-op outside an indexed session.
void fb_idx_end(void) {
    if (!__atomic_load_n(&fb_indexed, __ATOMIC_ACQUIRE)) return;
    __atomic_store_n(&fb_blank, true, __ATOMIC_RELEASE);
    busy_wait_us_32(60);   // let core1 finish the line it may be reading
    memset(fb0->data, 0, sizeof(fb0->data));
    memset(fb1->data, 0, sizeof(fb1->data));
    memset(fb2->data, 0, sizeof(fb2->data));
    fb0->state = FB_DISPLAYED;
    fb1->state = FB_FREE;
    fb2->state = FB_FREE;
    front_fb = fb0;
    write_fb = fb1;
    free_fb  = fb2;
    __atomic_store_n(&ready_fb, (framebuffer_t *)NULL, __ATOMIC_RELEASE);
    __atomic_store_n(&freed_fb, (framebuffer_t *)NULL, __ATOMIC_RELEASE);
    __atomic_store_n(&idx_ready, (fb_idx_t *)NULL, __ATOMIC_RELEASE);
    __atomic_store_n(&fb_indexed, false, __ATOMIC_RELEASE);
    fb_wait_mode_seen(false);
    __atomic_store_n(&fb_blank, false, __ATOMIC_RELEASE);
}

// Start an indexed session (SMS / NES): core1 scans fb_idx_t frames from its
// next vsync, black until the first one is published. False if the three GB
// framebuffers are not there to lay them over (an app freed the spare).
bool fb_idx_begin(void) {
    if (!fb0 || !fb1 || !fb2) return false;
    fb_idx_end();   // a Restart Game re-enters with the session still indexed
    framebuffer_t *own[2] = { fb0, fb1 };
    for (int k = 0; k < 2; k++) {
        fb_idx[k].lut    = (uint16_t *)own[k]->data;
        fb_idx[k].rows_a = (uint8_t *)own[k]->data + FB_IDX_LUT_N * sizeof(uint16_t);
        fb_idx[k].rows_b = (uint8_t *)fb2->data + (size_t)k * (FB_IDX_A_BYTES / 2);
        fb_idx[k].split  = (uint16_t)FB_IDX_A_ROWS;
        fb_idx[k].src_h  = 0;
        fb_idx[k].state  = FB_FREE;
    }
    fb_idx[0].state = FB_DISPLAYED;   // shown first: src_h 0 = black
    idx_front = &fb_idx[0];
    idx_write = &fb_idx[1];
    __atomic_store_n(&idx_ready, (fb_idx_t *)NULL, __ATOMIC_RELEASE);
    __atomic_store_n(&fb_indexed, true, __ATOMIC_RELEASE);
    // core0 draws into fb1/fb2 from its first frame on: core1 must have stopped
    // scanning them as RGB first.
    fb_wait_mode_seen(true);
    return true;
}

// The buffer for the next frame, `h` rows (<= FB_IDX_MAX_H). With two buffers
// the other one is on screen until core1's next vsync (<= 8.4 ms): wait for it
// to be let go. Bounded, so a parked core1 can't hang the emulator -- core1
// copes with being handed the buffer it shows.
static inline fb_idx_t *fb_idx_frame_begin(unsigned h) {
    fb_idx_t *f = idx_write;
    uint32_t t0 = time_us_32();
    while (__atomic_load_n(&f->state, __ATOMIC_ACQUIRE) != FB_FREE &&
           (time_us_32() - t0) < 25000u)
        tight_loop_contents();
    f->src_h = (uint16_t)(h > FB_IDX_MAX_H ? FB_IDX_MAX_H : h);
    return f;
}

// End of an indexed frame: hand it to core1 and move to the other buffer.
static inline void fb_idx_publish(void) {
    fb_idx_t *f = idx_write;
    __atomic_store_n(&f->state, FB_READY, __ATOMIC_RELEASE);
    fb_idx_t *prev = __atomic_exchange_n(&idx_ready, f, __ATOMIC_ACQ_REL);
    if (prev && prev != f) __atomic_store_n(&prev->state, FB_FREE, __ATOMIC_RELEASE);
    __sev();
    idx_write = (f == &fb_idx[0]) ? &fb_idx[1] : &fb_idx[0];
}

// MARK: CORE0 EXTERNAL PICTURE (see EXTERNAL PICTURE above)
// Hand core1 to e: it calls e->core1_run() at the top of its loop (or when it
// is next launched), once nothing parks it and the menu is shut.
static inline void fb_ext_begin(const fb_ext_t *e) {
    __atomic_store_n(&fb_ext, e, __ATOMIC_SEQ_CST);
    __sev();
}

// Take core1 back: returns once it is out of core1_run(), so the system can
// free what that reads. Bounded (core1_run() checks fb_ext_stop() between
// scanlines); a parked or reset core1 isn't in it.
static inline void fb_ext_end(void) {
    __atomic_store_n(&fb_ext, (const fb_ext_t *)NULL, __ATOMIC_SEQ_CST);
    uint32_t t0 = time_us_32();
    while (__atomic_load_n(&fb_ext_running, __ATOMIC_SEQ_CST) && (time_us_32() - t0) < 50000u)
        tight_loop_contents();
}
#endif

#if UI_HIRES
// MARK: CORE0 HI-RES UI SURFACE (see HI-RES UI SURFACE above)
static void hires_clear_chunks(void) {
    for (int k = 0; k < 4; k++) memset(hires_chunk[k], 0, HIRES_CHUNK_BYTES);
}

// Lay the surface over fb0-fb2 + lvgl_fb, black, and have core1 scan it from
// its next line. False (nothing changed) if an app has freed one of the five
// buffers -- the caller then stays on the 160x144 path. Call before the first
// draw. Idempotent.
static bool ui_hires_begin(void) {
    if (__atomic_load_n(&ui_hires, __ATOMIC_ACQUIRE)) return true;
    if (!fb0 || !fb1 || !fb2 || !lvgl_fb || !lv_buf1) return false;
    __atomic_store_n(&fb_blank, true, __ATOMIC_RELEASE);
    busy_wait_us_32(60);   // let core1 finish the line it may be reading
    hires_chunk[0] = &fb0->data[0][0];
    hires_chunk[1] = &fb1->data[0][0];
    hires_chunk[2] = &fb2->data[0][0];
    hires_chunk[3] = &lvgl_fb[0][0];
    hires_clear_chunks();
    __atomic_store_n(&ui_hires, true, __ATOMIC_RELEASE);
    __atomic_store_n(&fb_blank, false, __ATOMIC_RELEASE);
    return true;
}

// Back to the 160x144 surfaces: blank, hand the four buffers back cleared. Call
// after lv_deinit() (or before re-registering a 160x144 display). No-op when the
// surface is not up.
static void ui_hires_end(void) {
    if (!__atomic_load_n(&ui_hires, __ATOMIC_ACQUIRE)) return;
    __atomic_store_n(&fb_blank, true, __ATOMIC_RELEASE);
    busy_wait_us_32(60);
    __atomic_store_n(&ui_hires, false, __ATOMIC_RELEASE);
    hires_clear_chunks();
    __atomic_store_n(&fb_blank, false, __ATOMIC_RELEASE);
}
#endif

// Blank the game picture (Restart Game, back to the picker) so the old game's
// last frame doesn't flash. Ends an indexed session.
static inline void fb_clear_front(void) {
#if NATIVE_320_OUTPUT
    // An external picture (GBA) blanks its own frames, and fb0-fb2 are its
    // memory until its session_end gives them back.
    if (__atomic_load_n(&fb_ext, __ATOMIC_ACQUIRE)) return;
    if (__atomic_load_n(&fb_indexed, __ATOMIC_ACQUIRE)) { fb_idx_end(); return; }
#endif
    memset(front_fb->data, 0, sizeof(front_fb->data));
}

// MARK: FRAME VIEW
// The game frame on screen, as RGB565 rows: what screenshots and the picker
// backdrop are made from, whatever the frame format.
static inline int fb_view_w(void) {
#if NATIVE_320_OUTPUT
    const fb_ext_t *e = __atomic_load_n(&fb_ext, __ATOMIC_ACQUIRE);
    if (e) return e->w;
    if (__atomic_load_n(&fb_indexed, __ATOMIC_ACQUIRE)) return FB_IDX_W;
#endif
    return EMU_FB_W;
}
static inline int fb_view_h(void) {
#if NATIVE_320_OUTPUT
    const fb_ext_t *e = __atomic_load_n(&fb_ext, __ATOMIC_ACQUIRE);
    if (e) return e->view_h ? e->view_h() : e->h;
    if (__atomic_load_n(&fb_indexed, __ATOMIC_ACQUIRE)) return idx_front ? idx_front->src_h : 0;
#endif
    return EMU_FB_H;
}
// Row y (< fb_view_h()) of fb_view_w() pixels into out.
static inline void fb_view_row(int y, uint16_t *out) {
#if NATIVE_320_OUTPUT
    const fb_ext_t *e = __atomic_load_n(&fb_ext, __ATOMIC_ACQUIRE);
    if (e) {
        memcpy(out, e->view_row(y), (size_t)e->w * sizeof(uint16_t));
        return;
    }
    if (__atomic_load_n(&fb_indexed, __ATOMIC_ACQUIRE)) {
        const uint8_t *r = fb_idx_row(idx_front, (unsigned)y);
        for (int x = 0; x < FB_IDX_W; x++) out[x] = idx_front->lut[r[x]];
        return;
    }
#endif
    memcpy(out, front_fb->data[y], EMU_FB_W * sizeof(uint16_t));
}
#endif


// MARK: - SPI
void init_spi9_gpio() {
    gpio_write(IOX_LCD_nCS, 1);  // Idle high

    gpio_init(GPIO_SPI0_SCK);
    gpio_set_dir(GPIO_SPI0_SCK, GPIO_OUT);
    gpio_write(GPIO_SPI0_SCK, 0); // Idle low

    gpio_init(GPIO_SPI0_MOSI);
    gpio_set_dir(GPIO_SPI0_MOSI, GPIO_OUT);
    gpio_write(GPIO_SPI0_MOSI, 0);  // Idle low
}

// Function to initialize the SPI bus
void init_spi_lcd() {
    init_spi9_gpio();
}
#define RST_ON 0
#define RST_OFF 1
void lcd_power_on_reset() {
    #if !PICO_SCANVIDEO_ENABLE_DEN_PIN
    gpio_set_function(GPIO_DPI_DEN, GPIO_FUNC_SIO);
	gpio_set_dir(GPIO_DPI_DEN, true);
    gpio_pull_up(GPIO_DPI_DEN);
    gpio_write(GPIO_DPI_DEN, 0);
    #endif

    gpio_write(IOX_LCD_nRST, RST_ON);
    gpio_write(IOX_LCD_nCS, 1);

    sleep_ms(1);
    gpio_write(IOX_LCD_nRST, RST_OFF);
}

void spi9_write_bitbang(uint8_t dc, uint8_t data) {
    gpio_write(IOX_LCD_nCS, 0);  // Start transmission

    uint16_t out = (dc ? 0x100 : 0x000) | data; // 9 bits: MSB is DC bit

    for (int i = 8; i >= 0; i--) {
        gpio_write(GPIO_SPI0_SCK, 0);                       // Clock low
        gpio_write(GPIO_SPI0_MOSI, (out >> i) & 0x01);        // Set data bit
        sleep_us(1);                                // Setup time
        gpio_write(GPIO_SPI0_SCK, 1);                       // Clock high
        sleep_us(1);                                // Hold time
    }

    gpio_write(IOX_LCD_nCS, 1);  // End transmission
}

void writecommand(uint8_t cmd) {
    spi9_write_bitbang(0, cmd);
}

void writedata(uint8_t data) {
    spi9_write_bitbang(1, data);
}

// disea config:
void lcd_config() {
    writecommand(0x11); // Exit Sleep just in case watchdog reset while sleeping

    writecommand(0xC0); writedata(0x14); writedata(0x14);
    writecommand(0xC1); writedata(0x66); // VGH = 4*VCI   VGL = -4*VCI

    writecommand(0xC5); writedata(0x00); writedata(0x43); writedata(0x80);

    writecommand(0xB0); writedata(0x00); // RGB
    writecommand(0xB1); writedata(0xA0);
    writecommand(0xB4); writedata(0x02);
    writecommand(0xB6); writedata(0x32); writedata(0x02); // RGB

    writecommand(0x36); writedata(0x48);
    writecommand(0x3A); writedata(0x55); // 55  66

    writecommand(0x21); writedata(0x00); // IPS

    writecommand(0xE9); writedata(0x00);
    writecommand(0xF7); writedata(0xA9); writedata(0x51); writedata(0x2C); writedata(0x82);

    writecommand(0xE0);
    writedata(0x00); writedata(0x07); writedata(0x0C); writedata(0x03); writedata(0x10);
    writedata(0x06); writedata(0x35); writedata(0x37); writedata(0x4C); writedata(0x01);
    writedata(0x0B); writedata(0x08); writedata(0x2E); writedata(0x34); writedata(0x0F);

    writecommand(0xE1);
    writedata(0x00); writedata(0x0E); writedata(0x14); writedata(0x04); writedata(0x12);
    writedata(0x06); writedata(0x37); writedata(0x33); writedata(0x4A); writedata(0x06);
    writedata(0x0F); writedata(0x0C); writedata(0x2E); writedata(0x31); writedata(0x0F);

    writecommand(0x11);
    sleep_ms(1);
    writecommand(0x29);
    sleep_ms(1);
    writecommand(0x2C);
}

void sleep_lcd() {
    init_spi_lcd();
    gpio_write(IOX_LCD_nCS, 0);  // Start transmission
    writecommand(0x10); // Enter Sleep
    gpio_write(IOX_LCD_nCS, 1);  // End transmission

    sleep_ms(1);
    gpio_set_function(GPIO_SPI0_SCK, GPIO_FUNC_SPI);
    gpio_set_function(GPIO_SPI0_MOSI, GPIO_FUNC_SPI);
    gpio_set_function(GPIO_SPI0_MISO, GPIO_FUNC_SPI);
}
void wake_lcd() {
    init_spi_lcd();
    gpio_write(IOX_LCD_nCS, 0);  // Start transmission
    writecommand(0x11); // Exit Sleep
    gpio_write(IOX_LCD_nCS, 1);  // End transmission

    sleep_ms(1);
    gpio_set_function(GPIO_SPI0_SCK, GPIO_FUNC_SPI);
    gpio_set_function(GPIO_SPI0_MOSI, GPIO_FUNC_SPI);
    gpio_set_function(GPIO_SPI0_MISO, GPIO_FUNC_SPI);
}

// MARK: - WASH OUT
uint8_t wash_out_level = 0;

// MARK: - NIGHT WARMTH (blue-light reduction)
// night_warmth_setting is the user's 0..255 slider (persisted in system.bin).
// active_warmth is the *live* value: equal to the setting while the night profile
// is active, 0 by day. night_profile_tick() flips it on the day<->night transition
// and invalidates the CGB palette cache so the shift is baked into the cached
// RGB565 entries (zero per-pixel cost in the render hot loop).
uint8_t night_warmth_setting = 96;
uint8_t active_warmth        = 0;

static inline void washed_desaturate_level(uint8_t *r, uint8_t *g, uint8_t *b, uint8_t level) {
    // level = 0   -> no change (full vibrant)
    // level = 255 -> full grayscale
    if (level != 0) {
        uint8_t gray = (*r + *g + *b) / 3;

        *r = (*r * (255 - level) + gray * level) / 255;
        *g = (*g * (255 - level) + gray * level) / 255;
        *b = (*b * (255 - level) + gray * level) / 255;
    }

    // Warm tint last: boost red, cut blue (green neutral) to drop color temperature.
    if (active_warmth) {
        uint16_t w = active_warmth >> 2;          // 0..63
        *r = (*r + w > 255) ? 255 : (uint8_t)(*r + w);
        *b = (*b > w) ? (uint8_t)(*b - w) : 0;
    }
}

// Inverse of the warm tint above, for pixels pulled back out of the framebuffer
// (screenshots). The night shift is a viewing-comfort effect on the panel — it
// has no business being baked into a PNG that gets looked at in daylight. Only
// the tint is undone; wash_out is a deliberate look and stays. Exact except
// where the tint clipped a channel, which the 565 framebuffer can't recover.
static inline uint16_t unwarm_rgb565(uint16_t px) {
    if (active_warmth == 0) return px;
    uint16_t w = active_warmth >> 2;              // same 0..63 step as the tint
    uint8_t r8 = ((px >> 11) & 0x1F); r8 = (r8 << 3) | (r8 >> 2);
    uint8_t g8 = ((px >>  5) & 0x3F); g8 = (g8 << 2) | (g8 >> 4);
    uint8_t b8 = ( px        & 0x1F); b8 = (b8 << 3) | (b8 >> 2);
    r8 = (r8 > w) ? (uint8_t)(r8 - w) : 0;
    b8 = (b8 + w > 255) ? 255 : (uint8_t)(b8 + w);
    return ((r8 & 0xF8) << 8) | ((g8 & 0xFC) << 3) | (b8 >> 3);
}

// MARK: Shift GBC Color
uint16_t shift_components(uint16_t pixel) {
    // Extract components
    uint8_t blue  =  pixel        & 0x1F;   // 5 bits
    uint8_t green = (pixel >> 5)  & 0x1F;   // 5 bits (GBC actually stores 5 here, not 6)
    uint8_t red   = (pixel >> 10) & 0x1F;   // 5 bits

    // Scale to 8-bit
    uint8_t r8 = (red   << 3) | (red   >> 2);
    uint8_t g8 = (green << 3) | (green >> 2);
    uint8_t b8 = (blue  << 3) | (blue  >> 2);

    washed_desaturate_level(&r8, &g8, &b8, wash_out_level);

    // Pack into RGB565
    return ((r8 & 0xF8) << 8) | ((g8 & 0xFC) << 3) | (b8 >> 3);
}

#if WALNUT_FULL_GBC_SUPPORT
// walnut pre-converts fixPalette entries to RGB565; apply wash_out directly on RGB565
static inline uint16_t cgb_wash_rgb565(uint16_t px) {
    if (wash_out_level == 0 && active_warmth == 0) return px;
    uint8_t r8 = ((px >> 11) & 0x1F); r8 = (r8 << 3) | (r8 >> 2);
    uint8_t g8 = ((px >>  5) & 0x3F); g8 = (g8 << 2) | (g8 >> 4);
    uint8_t b8 = ( px        & 0x1F); b8 = (b8 << 3) | (b8 >> 2);
    washed_desaturate_level(&r8, &g8, &b8, wash_out_level);
    return ((r8 & 0xF8) << 8) | ((g8 & 0xFC) << 3) | (b8 >> 3);
}

#if NATIVE_320_OUTPUT
// MARK: INDEXED LINES WITH PALETTE BANKS (any core on indexed frames)
// A core that hands over lines of 32-colour palette indices (SMS, NES) keeps
// one of these in its own state slice and calls fb_idx_put_line() per line.
// The first line of a frame opens the frame (fb_idx_frame_begin) with the
// palette in bank 0; a palette change later in the frame (a raster effect, or
// wash-out / warmth changing) moves the following lines to the next bank, so
// each line keeps its colours. After 8 changes the rest share the last bank.
// The core's run_frame publishes (fb_idx_publish) if s->f was opened and then
// sets s->f = NULL. always_inline: it lands in the CALLING core's RAM slice
// (the slices may not call each other, NOCROSSREFS).
typedef struct {
    fb_idx_t *f;            // frame being drawn (NULL = none open)
    uint32_t  pal_epoch;    // core palette epoch pal[] was built from
    uint16_t  pal[32];      // the core's palette with wash-out / warmth applied
    uint8_t   bank, wash, warm, valid;
} fb_idx_lines_t;

static inline __attribute__((always_inline))
void fb_idx_put_line(fb_idx_lines_t *s, unsigned line, const uint8_t *idx, unsigned height,
                     const uint16_t *raw_pal, uint32_t pal_epoch)
{
    const bool changed = !s->valid || pal_epoch != s->pal_epoch ||
                         wash_out_level != s->wash || active_warmth != s->warm;
    if (changed) {
        for (int i = 0; i < 32; i++) s->pal[i] = cgb_wash_rgb565(raw_pal[i]);
        s->pal_epoch = pal_epoch;
        s->wash = wash_out_level;
        s->warm = active_warmth;
        s->valid = 1;
    }
    if (!s->f) {
        s->f = fb_idx_frame_begin(height);
        s->bank = 0;
        memcpy(s->f->lut, s->pal, sizeof(s->pal));
    } else if (changed) {
        if (s->bank < 7) s->bank++;
        memcpy(s->f->lut + s->bank * 32u, s->pal, sizeof(s->pal));
    }
    if (line >= s->f->src_h) return;

    uint32_t *dst = (uint32_t *)fb_idx_row(s->f, line);
    const uint32_t bank = (uint32_t)s->bank * 0x20202020u;   // bank << 5 in every byte
    if (!idx) {
        for (unsigned i = 0; i < FB_IDX_W / 4; i++) dst[i] = bank;
        return;
    }
    const uint32_t *src = (const uint32_t *)idx;   // callers' line buffers are word-aligned
    for (unsigned i = 0; i < FB_IDX_W / 4; i += 4) {
        dst[i + 0] = (src[i + 0] & 0x1F1F1F1Fu) | bank;
        dst[i + 1] = (src[i + 1] & 0x1F1F1F1Fu) | bank;
        dst[i + 2] = (src[i + 2] & 0x1F1F1F1Fu) | bank;
        dst[i + 3] = (src[i + 3] & 0x1F1F1F1Fu) | bank;
    }
}

// End of a core's frame: hand a frame that was opened to core1.
static inline __attribute__((always_inline)) void fb_idx_lines_end(fb_idx_lines_t *s)
{
    if (s->f) fb_idx_publish();
    s->f = NULL;
}
#endif

static inline void refresh_cgb_palette_cache(struct gb_s *gb) {
    if (!cgb_palette_cache_valid || cgb_palette_wash_cache != wash_out_level
                                 || cgb_palette_warmth_cache != active_warmth) {
        for (uint8_t i = 0; i < 0x40; i++) {
            cgb_palette_rgb565_cache[i] = cgb_wash_rgb565(gb->cgb.fixPalette[i]);
        }
        gb->cgb.paletteDirtyMask = 0;
        cgb_palette_wash_cache = wash_out_level;
        cgb_palette_warmth_cache = active_warmth;
        cgb_palette_epoch_cache = gb->cgb.paletteEpoch;
        cgb_palette_cache_valid = true;
        return;
    }

    if (cgb_palette_epoch_cache == gb->cgb.paletteEpoch) {
        return;
    }

    uint64_t dirty = gb->cgb.paletteDirtyMask;
    if (dirty == 0) {
        cgb_palette_epoch_cache = gb->cgb.paletteEpoch;
        return;
    }

    while (dirty) {
        uint8_t i = (uint8_t)__builtin_ctzll(dirty);
        cgb_palette_rgb565_cache[i] = cgb_wash_rgb565(gb->cgb.fixPalette[i]);
        dirty &= (dirty - 1);
    }

    gb->cgb.paletteDirtyMask = 0;
    cgb_palette_epoch_cache = gb->cgb.paletteEpoch;
}
#endif

// MARK: RGB TO BGR
uint16_t make_pixel_bgr(uint8_t r, uint8_t g, uint8_t b) {
    return ((b & 0x1F) << 11) | ((g & 0x3F) << 5) | (r & 0x1F);
}
static inline uint16_t rgb565_to_bgr565(uint16_t rgb) {
    // Extract R, G, B from RGB565
    uint8_t r = rgb & 0x1F;           // bits 0–4
    uint8_t g = (rgb >> 5) & 0x3F;    // bits 5–10
    uint8_t b = (rgb >> 11) & 0x1F;   // bits 11–15

    // Re-pack into BGR565 format
    return (r << 11) | (g << 5) | b;
}





// #define LVGL_WIDTH  320
// #define LVGL_HEIGHT 320

// static lv_color_t lvgl_buf1[LVGL_WIDTH * 20]; // partial buffer: 20 rows
// static lv_color_t lvgl_buf2[LVGL_WIDTH * 20]; // second buf for double buffering
// static lv_disp_draw_buf_t draw_buf;

// static void my_lvgl_flush(lv_disp_drv_t *drv,
//                           const lv_area_t *area,
//                           lv_color_t *color_p)
// {
//     int32_t x1 = area->x1;
//     int32_t y1 = area->y1;
//     int32_t x2 = area->x2;
//     int32_t y2 = area->y2;

//     for (int y = y1; y <= y2; y++) {
//         // Wait for previous scanline to finish if needed
//         while(__atomic_load_n(&lcd_line_busy, __ATOMIC_SEQ_CST))
//             tight_loop_contents();

//         // copy row from LVGL buffer into pixels_buffer
//         for (int x = x1; x <= x2; x++) {
//             uint16_t px = color_p->full; // already RGB565
//             pixels_buffer[x] = px;
//             color_p++;
//         }

//         // send to your pipeline (like lcd_draw_line does)
//         union core_cmd cmd;
//         cmd.cmd = CORE_CMD_LCD_LINE;
//         cmd.data = y;
//         __atomic_store_n(&lcd_line_busy, 1, __ATOMIC_SEQ_CST);
//         multicore_fifo_push_blocking(cmd.full);
//     }

//     lv_disp_flush_ready(drv);
// }


// void lvgl_init() {
//     // Initialize LVGL
//     lv_init();

//     // Initialize display buffer
//     lv_disp_draw_buf_init(&draw_buf, lvgl_buf1, lvgl_buf2, LVGL_WIDTH * 20);

//     // Initialize and register the display driver
//     static lv_disp_drv_t disp_drv;
//     lv_disp_drv_init(&disp_drv);
//     disp_drv.hor_res = LVGL_WIDTH;
//     disp_drv.ver_res = LVGL_HEIGHT;
//     disp_drv.flush_cb = my_lvgl_flush;
//     disp_drv.draw_buf = &draw_buf;
//     lv_disp_drv_register(&disp_drv);
// }

// void lvgl_test() {
//     lv_obj_t *list = lv_list_create(lv_scr_act());
//     lv_obj_set_size(list, 200, 200);
//     lv_obj_center(list);

//     lv_list_add_text(list, "ROMs");
//     lv_list_add_btn(list, NULL, "Pokemon Red");
//     lv_list_add_btn(list, NULL, "Zelda: Oracle of Ages");
//     lv_list_add_btn(list, NULL, "Tetris");
// }

// Replace with your panel's width/height

// static uint16_t lvgl_fb[DISP_HOR_RES][DISP_VER_RES];

// Allocate draw buffers (double buffer, partial height to save RAM)

// static lv_color_t lv_buf1[DISP_HOR_RES * LV_BUF_LINES];
// static lv_color_t lv_buf2[DISP_HOR_RES * LV_BUF_LINES];


// TEMP: measure the LVGL pool high-water mark to right-size LV_MEM_SIZE.
// Prints only when a NEW peak is reached (max_used is monotonic), so the LAST
// line printed during a session is the global peak across every screen visited.
// Walk through all screens (launcher w/ background, now-playing, settings,
// alarm, g-meter), note the final peak, set LV_MEM_SIZE to peak + ~30%, then
// set this to 0 / delete this block.
//
// Run 48 (docs/gba-emerald.md §19): ON, to size the pool for the GBA frames'
// 14th band. It prints the pool's LOWEST free: what a smaller LV_MEM_SIZE must
// still hold is LV_MEM_SIZE minus that (TLSF's control block and every block
// header included, unlike max_used), plus a margin for the worst fragmentation.
#define LV_MEM_PEAK_DEBUG 0   // (run 48: peak needs 12.9 KB, Music Now Playing: the pool stays 16 KB)

static void lvgl_flush_cb(struct _lv_disp_drv_t * disp_drv, const lv_area_t * area, lv_color_t * color_p) {
#if LV_MEM_PEAK_DEBUG
    {
        static uint32_t s_lv_min_free = UINT32_MAX;
        lv_mem_monitor_t mon;
        lv_mem_monitor(&mon);
        if (mon.free_size < s_lv_min_free) {
            s_lv_min_free = mon.free_size;
            printf("[lvmem] low: %lu of %lu B free = needs %lu | biggest free %lu, max_used %lu, %lu blocks, frag %u%%\n",
                   (unsigned long)mon.free_size, (unsigned long)LV_MEM_SIZE,
                   (unsigned long)(LV_MEM_SIZE - mon.free_size), (unsigned long)mon.free_biggest_size,
                   (unsigned long)mon.max_used, (unsigned long)mon.used_cnt, mon.frag_pct);
        }
    }
#endif
    int32_t x1 = area->x1;
    int32_t y1 = area->y1;
    int32_t x2 = area->x2;
    int32_t y2 = area->y2;

    scanvideo_wait_for_vblank();
    for (int y = y1; y <= y2; y++) {
        // Fill the region (x1..x2) with LVGL's color data
        // color_p holds the line data row by row
        for (int x = x1; x <= x2; x++) {
            lvgl_fb[y][x] = color_p->full;  // Adjust depending on your RGB565/other format
            color_p++;
        }
    }

    lv_disp_flush_ready(disp_drv);
}

void lvgl_render_loop() {
    static uint32_t last_frame_num = 0;
    static uint32_t y = 0;

    while (true) {
        // Wait for scanvideo to be ready for next scanline
        struct scanvideo_scanline_buffer *scanline_buffer = scanvideo_begin_scanline_generation(true);
        uint32_t frame_num = scanvideo_frame_number(scanline_buffer->scanline_id);

        // Only update frame pointer when a new frame is ready
        if (frame_num != last_frame_num) {
            last_frame_num = frame_num;
            y = 0;   
        }
        // Render scanline
        render_scanline(scanline_buffer, y < DISP_VER_RES ? lvgl_fb[y] : black_fb);

        scanvideo_end_scanline_generation(scanline_buffer);

        y++;
    }
}

_Noreturn
void lvgl_core1(void) {
    lvgl_render_loop();
    HEDLEY_UNREACHABLE();
}

static lv_disp_drv_t disp_drv;

#if UI_HIRES
// MARK: HI-RES LVGL DISPLAY (home screen + Photos, see HI-RES UI SURFACE)
// LVGL renders the 320x288 screen in 72-row pieces through lv_buf1, each copied
// into the surface rows it covers. Only the FIRST piece of a refresh waits for
// vblank: waiting on every piece would block up to 8 ms each (4 of them on a
// full-screen redraw), and the pieces of one refresh land a few ms apart either
// way -- inside the panel's ~30 ms LC response.
static bool s_hires_flush_synced = false;

static void lvgl_flush_cb_hires(struct _lv_disp_drv_t *drv, const lv_area_t *area, lv_color_t *color_p) {
    if (!s_hires_flush_synced) {
        scanvideo_wait_for_vblank();
        s_hires_flush_synced = true;
    }
    const int32_t w = area->x2 - area->x1 + 1;
    for (int32_t y = area->y1; y <= area->y2; y++) {
        memcpy(hires_row((uint32_t)y) + area->x1, color_p, (size_t)w * sizeof(lv_color_t));
        color_p += w;
    }
    if (lv_disp_flush_is_last(drv)) s_hires_flush_synced = false;
    lv_disp_flush_ready(drv);
}

// Bring the surface up and register the 320x288 display. Call right after
// lv_init(), in place of the 160x144 registration. False (nothing registered,
// nothing changed) when the five 160x144 buffers aren't all there -- the caller
// then registers its 160x144 display as before.
//
// Theme note: the display keeps LV_DPI_DEF, so the default theme's paddings,
// borders and radii come out at their 160x144 sizes. A screen that relies on
// them (a lv_obj_create container) applies ui_hr_card_fix() to get exactly 2x.
static bool lvgl_hires_display_begin(void) {
    if (!ui_hires_begin()) return false;
    static lv_disp_draw_buf_t draw_buf_hr;
    lv_disp_draw_buf_init(&draw_buf_hr, lv_buf1, NULL, HIRES_W * HIRES_DRAW_ROWS);
    lv_disp_drv_init(&disp_drv);
    disp_drv.hor_res  = HIRES_W;
    disp_drv.ver_res  = HIRES_H;
    disp_drv.flush_cb = lvgl_flush_cb_hires;
    disp_drv.draw_buf = &draw_buf_hr;
    s_hires_flush_synced = false;
    lv_disp_drv_register(&disp_drv);
    return true;
}

// The default theme's card geometry (lv_theme_default.c, DISP_SMALL) at exactly
// twice its 160x144 size. Doubling the display's DPI instead would get the
// paddings right but round the 2px border to 3 and the 7px radius to 13.
static void ui_hr_card_fix(lv_obj_t *o) {
    lv_obj_set_style_radius(o,       UI_HR(_LV_DPX_CALC(LV_DPI_DEF, 8)), 0);
    lv_obj_set_style_border_width(o, UI_HR(_LV_DPX_CALC(LV_DPI_DEF, 2)), 0);
    lv_obj_set_style_pad_all(o,      UI_HR(_LV_DPX_CALC(LV_DPI_DEF, 16)), 0);
    lv_obj_set_style_pad_row(o,      UI_HR(_LV_DPX_CALC(LV_DPI_DEF, 10)), 0);
    lv_obj_set_style_pad_column(o,   UI_HR(_LV_DPX_CALC(LV_DPI_DEF, 10)), 0);
}

#if !defined(UI_FONT_20)
// MARK: UI_FONT_10 AT 2x (the 320x288 screens' text)
// A font that IS UI_FONT_10 -- its whole fallback chain too (intl, JP) -- with
// every glyph pixel drawn as a 2x2 block and every metric doubled. Text on the
// 320x288 surface is then pixel-for-pixel what the 160x144 surface showed after
// core1 doubled it: same glyphs, same antialiasing, same spacing. Spacing is
// exact because LVGL rounds each advance (kerning included) to whole pixels
// INSIDE the 10px font's get_glyph_dsc, and only that rounded value is doubled.
// No font data: glyphs are doubled on the fly into one small heap buffer, which
// LVGL draws from before it asks for the next glyph (lv_draw_sw_letter).
#define UI_FONT_2X_BUF_BYTES 1024   // a 2x glyph: <= 32x32 px at 8 bpp; 4 bpp here

static uint8_t *s_font2x_buf = NULL;

static bool ui_font_10x2_dsc(const lv_font_t *f, lv_font_glyph_dsc_t *d,
                             uint32_t letter, uint32_t letter_next) {
    // Through the base font's own fallback chain. A glyph none of them has
    // returns false here, so LVGL draws its placeholder at THIS font's size.
    if (!lv_font_get_glyph_dsc((const lv_font_t *)f->dsc, d, letter, letter_next)) return false;
    d->adv_w *= 2; d->box_w *= 2; d->box_h *= 2;
    d->ofs_x *= 2; d->ofs_y *= 2;
    return true;
}

static const uint8_t *ui_font_10x2_bitmap(const lv_font_t *f, uint32_t letter) {
    lv_font_glyph_dsc_t g;
    if (!lv_font_get_glyph_dsc((const lv_font_t *)f->dsc, &g, letter, '\0') || !g.resolved_font)
        return NULL;
    const uint8_t *src = lv_font_get_glyph_bitmap(g.resolved_font, letter);
    const uint32_t bpp = g.bpp, w = g.box_w, h = g.box_h;
    if (!src || !w || !h || (bpp != 1 && bpp != 2 && bpp != 4 && bpp != 8)) return NULL;
    // LVGL glyph bitmaps are one continuous MSB-first bit stream, rows NOT
    // padded to bytes (lv_draw_sw_letter reads them that way).
    const uint32_t ow = 2 * w, out_bytes = (ow * 2 * h * bpp + 7) / 8;
    if (out_bytes > UI_FONT_2X_BUF_BYTES) return NULL;
    if (!s_font2x_buf && !(s_font2x_buf = (uint8_t *)malloc(UI_FONT_2X_BUF_BYTES))) return NULL;
    uint8_t *out = s_font2x_buf;
    memset(out, 0, out_bytes);
    const uint32_t mask = (1u << bpp) - 1u;
    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 0; x < w; x++) {
            const uint32_t sb = (y * w + x) * bpp;
            const uint32_t v = ((uint32_t)src[sb >> 3] >> (8 - bpp - (sb & 7))) & mask;
            if (!v) continue;
            for (uint32_t dy = 0; dy < 2; dy++) {
                const uint32_t db = ((2 * y + dy) * ow + 2 * x) * bpp;   // two pixels from here
                for (uint32_t k = 0; k < 2; k++) {
                    const uint32_t b = db + k * bpp;
                    out[b >> 3] |= (uint8_t)(v << (8 - bpp - (b & 7)));
                }
            }
        }
    }
    return out;
}

// Metrics come from the base font at run time (another TU's const struct is
// not a constant initializer), filled in on first use.
static lv_font_t s_font_10x2;
static const lv_font_t *ui_font_10x2_get(void) {
    if (!s_font_10x2.get_glyph_dsc) {
        const lv_font_t *base = UI_FONT_10;
        s_font_10x2.get_glyph_bitmap    = ui_font_10x2_bitmap;
        s_font_10x2.line_height         = (lv_coord_t)(2 * base->line_height);
        s_font_10x2.base_line           = (lv_coord_t)(2 * base->base_line);
        s_font_10x2.subpx               = LV_FONT_SUBPX_NONE;
        s_font_10x2.underline_position  = (int8_t)(2 * base->underline_position);
        s_font_10x2.underline_thickness = (int8_t)(2 * base->underline_thickness);
        s_font_10x2.dsc                 = base;
        s_font_10x2.fallback            = NULL;   // the base chain is searched in _dsc
        s_font_10x2.get_glyph_dsc       = ui_font_10x2_dsc;   // last: marks it ready
    }
    return &s_font_10x2;
}
#endif
#endif

void lvgl_setup(void)
{
    lv_init();

    __atomic_store_n(&show_gui, true, __ATOMIC_RELEASE);

    static lv_disp_draw_buf_t draw_buf;
    lv_disp_draw_buf_init(&draw_buf, lv_buf1, NULL, DISP_HOR_RES * LV_BUF_LINES);

    lv_disp_drv_init(&disp_drv);
    disp_drv.hor_res = DISP_HOR_RES;
    disp_drv.ver_res = DISP_VER_RES;
    disp_drv.flush_cb = lvgl_flush_cb;
    disp_drv.draw_buf = &draw_buf;

    lv_disp_drv_register(&disp_drv);
}

void lvgl_task_handler(void)
{
    lv_timer_handler();
    // call periodically, e.g., every 5–10ms
}

void lvgl_test(void) {
    // Create a container to hold UI
	lv_obj_t *cont = lv_obj_create(lv_scr_act());
	lv_obj_set_size(cont, DISP_HOR_RES, DISP_VER_RES);
	lv_obj_center(cont);

	// Title label
	lv_obj_t *title = lv_label_create(cont);
	lv_label_set_text(title, "Starlight Test UI");
	lv_obj_set_style_text_font(title, LV_FONT_DEFAULT, 0);
	lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 5);

	// Slider
	// lv_obj_t *slider = lv_slider_create(cont);
	// lv_obj_set_width(slider, 120);
	// lv_obj_align(slider, LV_ALIGN_CENTER, 0, 0);
}

#endif // ENABLE_LCD

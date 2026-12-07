#if ENABLE_SOUND
/**
 * Global variables for audio task
 * stream contains N=AUDIO_SAMPLES samples
 * each sample is 32 bits
 * 16 bits for the left channel + 16 bits for the right channel in stereo interleaved format)
 * This is intended to be played at AUDIO_SAMPLE_RATE Hz
 */
uint16_t *stream;

i2s_config_t i2s_config;
#endif

/** Definition of ROM data
 * We're going to erase and reprogram a region 2Mb from the end of the flash
 * Once done, we can access this at XIP_BASE + 2Mb.
 * Game Boy DMG ROM size ranges from 32768 bytes (e.g. Tetris) to 2,097,152 bytes (e.g. Pokemon Silver)
 */
#if ENABLE_PSRAM && !ROM_FLASH
uint8_t *rom;
#else
#define FLASH_TARGET_OFFSET (4 * 1024 * 1024)
const uint8_t *rom = (const uint8_t *) (XIP_BASE + FLASH_TARGET_OFFSET);
#endif
enum gb_init_error_e ret;

uint8_t *ram = NULL;

/* Cartridge RAM is ONE block, sized per game at load (gb_alloc_ram):
 *   - every cart up to 32 KB gets the 32 KB SRAM block it always had;
 *   - a cart whose header asks for more (0x149 = 0x05 -> 64 KB, 0x04 -> 128 KB)
 *     gets one block that size in PSRAM INSTEAD. In practice that is Japanese
 *     Crystal (MBC30, 8 banks), plus homebrew. Save-RAM accesses are rare next
 *     to the opcode fetches that already come from PSRAM, so it costs nothing.
 * g_cart_ram_size is what `ram` really holds: the bound for the read/write
 * hooks in gb.h and for every file path in sd.h. A .sav may still be LARGER
 * than the cart (an MBC3 RTC tail, other tools' tails), so reads clamp to it. */
#define GB_CART_RAM_ALLOC 32768u      // the normal block, in SRAM
#define GB_CART_RAM_MAX   0x20000u    // largest header size (code 0x04)

uint32_t g_cart_ram_size = 0;
static bool g_cart_ram_psram = false;  // from psram_malloc: free with psram_free

/* Bytes of cart RAM the ROM's header asks for, floored at the normal block.
 * Read straight from the image because it runs before gb_init(). */
static inline uint32_t gb_cart_ram_need(const uint8_t *rom_img)
{
    if (!rom_img) return GB_CART_RAM_ALLOC;
    switch (rom_img[0x0149]) {
    case 0x04: return 0x20000u;       // 128 KB, 16 banks
    case 0x05: return 0x10000u;       // 64 KB, 8 banks (MBC30)
    default:   return GB_CART_RAM_ALLOC;
    }
}

void gb_free_ram(void)
{
    if (ram) {
        if (g_cart_ram_psram) psram_free(ram);
        else                  free(ram);
    }
    ram = NULL;
    g_cart_ram_size  = 0;
    g_cart_ram_psram = false;
}

bool gb_alloc_ram(uint32_t need)
{
    gb_free_ram();

    if (need > GB_CART_RAM_ALLOC) {
        // Forced out of SRAM: in-game SRAM is ~38 KB free, and a 64 KB block
        // taking a hole there would starve everything allocated after it.
        ram = (uint8_t *)psram_malloc(need);
        if (ram) {
            g_cart_ram_psram = true;
        } else {
            // Play on with the normal block. The hooks drop the upper banks
            // and sd.h refuses to write a truncated .sav over a whole one.
            printf("ERROR: %lu KB cart RAM alloc failed, upper banks disabled\n",
                   (unsigned long)(need / 1024u));
            need = GB_CART_RAM_ALLOC;
        }
    }
    if (!ram) ram = (uint8_t *)malloc(need);
    if (!ram) {
        printf("ERROR: Failed to alloc GB %luKB RAM block\n", (unsigned long)(need / 1024u));
        return false;
    }

    g_cart_ram_size = need;
    memset(ram, 0, need);
    if (need > GB_CART_RAM_ALLOC)
        printf("I cart RAM: %lu KB in PSRAM\n", (unsigned long)(need / 1024u));
    return true;
}

static palette_t *palette = NULL;

bool palette_heap_init(void) {
    palette = (palette_t *)malloc(sizeof(*palette));
    if (!palette) return false;
    memset(palette, 0, sizeof(*palette));
    return true;
}

void palette_heap_deinit(void) {
    if (palette) {
        free(palette);
        palette = NULL;
    }
}
static int8_t manual_palette_selected=-1;
// last_filename_raw = the ROM the "Start = Resume" path jumps back into. It is
// the *resume pointer*, persisted in system settings, and is only advanced when
// a resumable auto-state is actually written (see in_game_save_auto_state) -- NOT
// when a ROM is loaded. This keeps "open a new ROM, exit without saving" from
// clobbering the resume target with a ROM that has no state to resume.
static char *last_filename_raw = NULL;
// active_rom_filename = the ROM currently loaded into memory. Set at load time;
// promoted into last_filename_raw when its auto-state is saved.
static char *active_rom_filename = NULL;
bool last_filename_init(void) {
    last_filename_raw = (char *)malloc(FILENAME_MAX_LEN);
    if (!last_filename_raw) {
        return false;
    }
    last_filename_raw[0] = '\0'; // start as empty string

    active_rom_filename = (char *)malloc(FILENAME_MAX_LEN);
    if (!active_rom_filename) {
        free(last_filename_raw);
        last_filename_raw = NULL;
        return false;
    }
    active_rom_filename[0] = '\0';
    return true;
}
void last_filename_deinit(void) {
    free(last_filename_raw);
    last_filename_raw = NULL;
    free(active_rom_filename);
    active_rom_filename = NULL;
}

bool auto_load_state = false;
bool battery_resume_pending = false;
// Request to load the auto-save state when entering a game. Recomputed each
// games-loop iteration from live START state + battery_resume_pending, and
// also set by the ROM selector when the user presses START there (resume).
bool force_auto_load = false;
// CRT mode: 0=off, 1=scanlines only, 2=BFI only, 3=both (reduced strobe)
uint8_t crt_mode = 0;
bool emu_active = false; // true only during gameplay (any core), not in mp3/imu modes
bool is_mp3_app = false; // set to true if mp3 app is selected at boot (IOX_B_B state)

// Last app launched from the home screen (launcher_app_t value, defined in
// sd.h which is included after this header). Persisted in system settings;
// used to pre-select an icon on the launcher. 0 == APP_GAMES default.
uint8_t last_used_app = 0;

// Button edge state lives in emu_core.h (emu_btn / emu_btn_prev).

/* Multicore command structure. */
union core_cmd {
    struct {
	/* Does nothing. */
#define CORE_CMD_NOP		0
	/* Set line "data" on the LCD. Pixel data is in pixels_buffer. */
#define CORE_CMD_LCD_LINE	1
	/* Control idle mode on the LCD. Limits colours to 2 bits. */
#define CORE_CMD_IDLE_SET	2
	/* Set a specific pixel. For debugging. */
#define CORE_CMD_SET_PIXEL	3
	uint8_t cmd;
	uint8_t unused1;
	uint8_t unused2;
	uint8_t data;
    };
    uint32_t full;
};

/* Pixel data is stored in here. Game-only RAM (.game_bss_gb, linker_custom.ld):
 * crt0 does not zero it -- load_game_ram() in main.c does, on the games path --
 * and every other app gets it as heap. Touch it ONLY from the games loop. */
static struct gb_s gb __attribute__((section(".game_bss_gb.gb")));

#define putstdio(x) write(1, x, strlen(x))

repeating_timer_t battery_timer;
repeating_timer_t pwr_led_timer;
repeating_timer_t watchdog_timer;

volatile bool battery_task_flag = false;
// Latched by process_bat_percent() from the gauge's current sign (is_charging(),
// which battery.h defines -- and battery.h is included after sd.h, so the status
// bar cannot call it). Cached rather than re-read because update_status_label()
// deliberately runs on the tick AFTER the battery read to keep gauge I2C off the
// same loop iteration as the RTC read; this way the "+" costs no extra I2C at all.
// Updates on the battery tick, so it can lag a plug/unplug by one interval.
volatile bool g_bat_charging = false;
bool low_power = false;
bool low_power_shutdown = false;
// When set, process_bat_percent() skips the cosmetic low-battery PWR-LED pulse
// (the critical-shutdown path still runs). The alarm flow sets this so its deep
// WFI sleep isn't woken 25x/sec by the 40ms flash timer and no LED glows at night.
volatile bool g_suppress_pwr_led_flash = false;

static bool do_rtc_update = false;

static bool sd_busy = false;

// When set, the LCD park/restart path (set_sd_busy / shutdown_lcd / start_lcd) preserves the
// LIVE panel + on-screen image instead of blanking it: backlight stays on, the panel is NOT
// hardware-reset (nRST), and start_lcd skips its power-on-reset/reconfig. Used by the explicit
// display_freeze()/display_resume() so the frozen frame stays visible while core1 is freed.
static volatile bool lcd_keep_alive = false;

bool ram_changed = false;

#if ENABLE_SRAM_AUTOSAVE
// ---------------------------------------------------------------------------
// Fast .sav auto-save (see settings.h, sd.h).
//
// One dirty bit, exactly like SameBoy's GB_get_battery_dirty/GB_clear_battery_dirty
// and mGBA's sramDirty. An earlier version tracked dirty 512B sectors so a flush
// could write only what moved; hardware measurement killed that idea — a flush
// costs 26-82ms almost independent of payload (one 512B sector measured 82ms
// while nine sectors measured 35ms), because mount/open/close/unmount and the
// card's small-write latency are the entire cost. Sector granularity bought
// nothing and cost a lot of complexity, so cart RAM is written whole, the way
// every other emulator does it.
// ---------------------------------------------------------------------------

// Set on any cart-RAM write; sampled+cleared on an interval to detect that the
// game's writes have STOPPED. Separate from ram_changed, which ENABLE_AUTO_SAVE owns.
static volatile bool g_sram_touched = false;

static inline void sram_dirty_mark(void) { g_sram_touched = true; }
#endif // ENABLE_SRAM_AUTOSAVE

#if ENABLE_FPS_MONITORING
static uint32_t fps_counter = 0;
static uint32_t fps_last_time = 0;
#endif

static volatile bool g_in_game_menu = false;
static volatile bool g_request_exit_to_rom_selector = false;
// "Restart Game": re-init the emulator on the ROM that is already in PSRAM
// (no picker, no re-read from SD). Handled by the restart_rom label in main.c.
static volatile bool g_request_restart_rom = false;
static volatile bool g_request_exit_menu = false;

bool should_skip_audio_frame = false;

static enum {
    MODE_NORMAL,
    MODE_TURBO,
    MODE_POWERSAVE
} run_mode = MODE_NORMAL;

static uint16_t powersave_saved_button_brightness = 0;

// Music "Always-On Display": when true, the Music app does NOT tear the panel
// down on idle. Instead it keeps core1/scanvideo/LVGL alive (Now Playing keeps
// animating) and just fades the button LEDs off + dims the backlight to L3.
// A button press fades both back up. Persisted in system.bin; default off.
// See the dim-idle path in mp3.h and night-mode-style ramp it borrows.
bool g_mp3_always_on = false;

// Idle check-in ("Still listening?" / "Still playing?"). Anti-AFK nudge: after a
// long stretch with no button input the device asks whether you're still there.
//   Music: only while a track is looping on repeat — after MUSIC_CHECKIN_TIMEOUT
//          a full-screen "Still listening?" appears. Any button dismisses it; if
//          ignored for MP3_CHECKIN_DISMISS it pauses playback and goes idle as
//          usual, then re-arms for another window.
//   Game:  after GAME_CHECKIN_TIMEOUT a "Still playing?" prompt appears; any
//          button resumes, otherwise the device sleeps after GAME_CHECKIN_SLEEP.
// One universal toggle covers both Music and Game; default OFF (persisted in
// system.bin). Surfaced in both Music Settings and Game Settings — same flag.
bool g_idle_checkin = false;

#define MUSIC_CHECKIN_TIMEOUT_US (15ULL * 60ULL * 1000000ULL)  // 15 min looping -> prompt
#define MP3_CHECKIN_DISMISS_US   (1ULL * 60ULL  * 1000000ULL)  // prompt ignored 1 min -> pause + idle
#define GAME_CHECKIN_TIMEOUT_US  (15ULL * 60ULL * 1000000ULL)  // 15 min no input -> prompt
#define GAME_CHECKIN_SLEEP_US    (1ULL * 60ULL * 1000000ULL)   // prompt ignored 1 min -> sleep

// "Smart Sleep" (g_pocket_detect): pocket (IMU 6D) OR face down + still on a
// table (imu_facedown_poll). One universal toggle covers both:
//   Music: while a track plays, if the device is slipped into a pocket (pointing
//          down) the always-on display panel is turned off to save power; it is
//          restored automatically when removed from the pocket.
//   Game:  after GAME_POCKET_SLEEP_US of no button input while in the pocket, the
//          device sleeps (menu-sleep path) and only wakes when taken out of the
//          pocket (in-pocket button presses are ignored).
// Default ON (persisted in system.bin, shares the idle_flags byte). Unlike the
// chime/Gen2-sync flags the bit is NOT stored inverted: it still means ENABLED,
// so a card that already has a system.bin keeps whatever the user saved, and
// only a fresh card (or one whose system.bin is deleted) picks up this default.
// Safe to default on with no IMU -- imu_pocket_ensure_ready() gates the poll.
bool g_pocket_detect = true;
#define GAME_POCKET_SLEEP_US     (2ULL * 1000000ULL)   // in pocket + idle this long -> sleep (tune)

// Power-on chime (the three gated sine tones fired with the homescreen reveal).
// User-facing OFF switch for it, offered ONLY in the Settings app -- there is no
// game/music-menu row, the chime is a boot-time thing and the launcher is the
// only place it can be heard. Default ON, so it is persisted INVERTED in
// system.bin's idle_flags byte (SETTINGS_CHIME_DISABLED): existing files wrote
// that byte zeroed, and 0 must read back as "chime on".
// Compiling ENABLE_STARTUP_SOUND to 0 removes the chime entirely and this flag
// then has nothing to gate.
bool g_startup_chime = true;

// Keep a Gen 2 Pokemon game's in-game clock pinned to the system clock
// (gen2_clock.h). On by default, because a game whose clock disagrees with the
// handheld is the thing people actually hit; switching it off is for deliberately
// running the game on a different time to the real world -- playing at in-game
// night during the day, say -- which is the only reason to want them apart.
// Default ON, so it is persisted INVERTED in system.bin's idle_flags byte
// (SETTINGS_GEN2SYNC_DISABLED), the same way the chime above is: existing files
// wrote that byte zeroed, and 0 has to read back as "sync on".
bool g_gen2_auto_clock = true;

// Home-screen app visibility. Bit N (N = launcher_app_t) set = that app is
// HIDDEN from the launcher carousel. Settings is never hideable — it is the only
// way back to this screen, so hiding it would strand the user — and the Hide Apps
// editor doesn't offer a row for it. Default 0 = every app shown. Persisted in
// system.bin (see system_settings_t.hidden_apps / hidden_apps_hi). Declared here
// rather than next to launcher_app_t because global.h is included before sd.h.
//
// 16-bit since APP_CART took the mask past 8 apps. The FILE still stores it as
// two separate bytes on purpose — see the comment on system_settings_t.
uint16_t g_hidden_apps = 0;

// Gyro "twist-flick" menu gesture (IMU). When ON, a quick wrist-twist of the
// device opens the in-game menu / MP3 menu — an alternative to SELECT+START.
// Default ON (persisted in system.bin idle_flags byte). Stored NON-inverted for
// the same reason as g_pocket_detect above: existing cards keep their saved
// value, fresh cards get this default. imu_twist_ensure_ready() gates the poll,
// so defaulting on is a no-op on a board with no working IMU.
bool g_imu_menu_gesture = true;
// "Tilt Left+A to SS" camera screenshot gesture (imu_cam_* in imu.h; game only).
// Default ON, so it is persisted INVERTED in system.bin's idle_flags byte
// (SETTINGS_CAMSS_DISABLED) — existing files zeroed that bit and read back ON.
bool g_cam_screenshot = true;
// "Tilt D-Pad": rolling the device steers D-pad LEFT/RIGHT, and in TILT_STEER_UD
// tipping the top edge away/toward you presses UP/DOWN (imu_tilt_poll in imu.h), for
// games with no tilt sensor of their own. Wrong for almost every
// other game, so it is not a global setting: OFF at every fresh game launch,
// kept through Restart Game, and brought back when the game is RESUMED from its
// auto-state (g_resume_tilt). Never applies to MBC7 carts (they read the accel
// themselves).
enum { TILT_OFF = 0, TILT_STEER, TILT_STEER_UD, TILT_MODE_COUNT };
uint8_t g_tilt_dpad = TILT_OFF;
// g_tilt_dpad as it was when the resume pointer (last_filename_raw) last moved,
// i.e. it belongs to that game's state0. Persisted with the pointer in
// system.bin (SETTINGS_TILT_RESUME / SETTINGS_TILT_RESUME_UD).
uint8_t g_resume_tilt = TILT_OFF;
// GBA (Emerald) "10:9 View": the taller overworld (gba_emerald.h gba_em_tall,
// GBA_TALL_VIEW builds). false = the game's own 240x160 everywhere,
// letterboxed. Switchable mid-game (gba_core_run_frame reads it every frame);
// the culling patches stay in the image either way -- in a 160-line frame they
// only keep sprites that are already off screen. Default ON; persisted in
// system.bin's game_flags (SETTINGS_GAME_GBA_ORIGINAL, set = OFF).
bool g_gba_tall_view = true;
// GBA (Emerald) "Zoom": the overworld shown larger, the player in the middle
// (gba_video.h): 0 off, 1 1.5x, 2 2x. Tall frames only, so 10:9 View on; out
// while a window is up. Default off; persisted in system.bin's game_flags
// (SETTINGS_GAME_GBA_ZOOM).
uint8_t g_gba_zoom = 0;
// Poll the gyro often — a twist peak is short (~150ms); 40ms won't sample past it.
#define IMU_MENU_GESTURE_POLL_US (40ULL * 1000ULL)     // poll the gyro this often

// Step counter (IMU hardware pedometer). Always-on background daily step count,
// shown in the top bar (alternates with time+battery). Logic lives in
// step_counter.h; these two globals are declared here because update_status_label
// (sd.h, included earlier) reads them. Total resets at local midnight and is
// persisted to steps.bin so it survives power-off (the IMU loses its count when
// the rail drops). See [[project_power_hold]].
uint32_t g_step_total_today = 0;   // steps counted so far today
bool     g_step_ready       = false;  // pedometer up + at least one sample taken
void     step_counter_tick(void);  // fwd decl (defined in step_counter.h); called by update_status_label
// The top bar shows time+battery by default and briefly FADES IN the step count
// on its own LVGL timer (create_top_bar) — independent of the slow 10s status
// refresh, so it doesn't linger. update_status_label() caches the two strings
// into these; the flash timer is the sole thing that renders + fades the label.
char g_status_time_str[32]  = "";   // "3:15PM  85%"
char g_status_steps_str[24] = "";   // "1234 steps"
#if ENABLE_ESP
// True while audio is being streamed to a Bluetooth sink (the DAC is parked in
// reset and the PCM is teed to the ESP32 instead). Owned by audio.h, but it
// lives HERE for the same reason the step globals do: the top bar renders a BT
// indicator from it and sd.h is included earlier. See [[project_bt_audio_plan]].
volatile bool g_bt_streaming = false;
// True while an "Add New Device" inquiry is running. The top bar's dim BT glyph
// is otherwise driven by bt_link_busy(), which means "a CONNECT job is in
// flight" -- a scan never touches the connect engine's phase, so without this
// the indicator went dark for the whole search. Owned by bluetooth.h; here for
// the same include-order reason as g_bt_streaming.
volatile bool g_bt_scanning = false;
#endif
// Flash cadence (ms). Every PERIOD, the steps fade in, hold, then fade back to
// time+battery. Quick + frequent by design; all tunable.
#define STEP_FLASH_PERIOD_MS   10000   // one steps flash this often
#define STEP_FLASH_FADE_MS      250   // fade in / fade out duration
#define STEP_FLASH_HOLD_MS     3500   // steps held fully visible
#define STEP_FLASH_TICK_MS       33   // timer granularity (~30 fps fade)
// Notes is for writing, so the steps flash would only distract there: same
// fade + hold, but every 30 s. run_notes_app() sets the period below; Notes
// leaves through a reboot, so nothing has to put it back.
#define STEP_FLASH_NOTES_PERIOD_MS 30000
uint32_t g_step_flash_period_ms = STEP_FLASH_PERIOD_MS;   // live period, read by status_flash_timer_cb

// MARK: - Overclock
// Not stable. Unpredictable and heat is a problem. 320MHz is most I'll go.
#define SAFE_OVERCLOCK 1
// Keep normal clock as an integer multiple of DPI_PCLK (20MHz) so the DPI PIO pixel clock divider is integer.
// 340MHz = 17x20MHz.
//
// THIS CLOCK IS PINNED BY THREE THINGS, AND THE CPU IS ONLY ONE OF THEM. Before changing
// it, compute ALL of:
//   (a) PSRAM SCK = sys / ceil(sys / SFE_PSRAM_MAX_SCK_HZ)   [sfe_psram.c]
//   (b) SD SPI    = clk_peri / (2 * postdiv); clk_peri FOLLOWS clk_sys; target 25MHz
//   (c) DPI pclk  = sys / 20MHz must be an INTEGER (scanvideo panics otherwise)
//
//      sys   PSRAM SCK      SD SPI          measured result
//      340   68.0 (div 5)   24.29 (340/14)  BASELINE -- Shantae turbo ~90fps
//      320   80.0 (div 4)   22.86 (320/14)  tested 2026-09-14: turbo 85fps, REVERTED
//      300   75.0 (div 4)   25.00 (300/12)  tested 2026-09-14: broke BOTH, reverted
//
// === 2026-09-14: 320MHz TESTED ON HARDWARE AND REJECTED. Do not retry. ===
// The theory was that the ROM lives in PSRAM, so raising PSRAM SCK (68->80MHz, +18%)
// would outweigh the -5.9% CPU. It did not. Measured: **turbo 90fps -> 85fps (-5.6%)**,
// i.e. the loss tracked the CPU clock almost exactly and the extra PSRAM bandwidth bought
// NOTHING. ROM load also fell ~4% (1631 KB/s, tracking the slower SD clock).
// CONCLUSION: GBC emulation here is **CPU-BOUND, not PSRAM-bandwidth-bound** -- the XIP
// cache absorbs nearly all ROM fetches, so SCK only matters on a miss. Do not trade CPU
// clock for PSRAM bandwidth again. The remaining win is on the CPU side (the per-
// instruction __gb_read16 fetch goes through a veneer into XIP flash plus a function-
// pointer indirection), which needs no clock change at all.
// NOTE 80MHz PSRAM itself is FINE and was verified clean (full 4MB byte-compare) with
// SFE_PSRAM_RXDELAY=2 -- it simply is not worth the CPU it costs to reach.
//
// === 300MHz also tested and rejected the same day ===
// SD SPI jumped 24.29 -> 25.00MHz. spi_set_baudrate never EXCEEDS the 25MHz target, but
// the quantization moves with clk_peri: at 300MHz the only achievable rates are 150/n --
// 25.00 (n=6) or 21.43 (n=7). There is NO ~24.3 option. 25.00MHz is the SD default-speed
// ceiling itself, on a link already documented as having ~zero timing margin, and it gave
// immediate "Invalid CRC received" storms. PSRAM also corrupted at 75MHz/RXDELAY=1.
//
// Audio does NOT pin this any more (fractional I2S divider is near-exact at any clock).
#define SYS_CLOCK_NORMAL_KHZ 340000u
// 378MHz = 15×25.2MHz: use this instead of 340MHz when HDMI output is enabled (HSTX hstx_csr_clkdiv=15).
#define SYS_CLOCK_HDMI_KHZ 378000u
// 300MHz = 15×20MHz: use this when playing 48kHz audio for the closest integer I2S clock divider.
// With full DSP audio (PRB 25) the MCLK is 384×Fs, so the MCLK SM needs 2×384×Fs = 36.864MHz.
// At 340MHz the divider is 9.22→9 (+2.48% pitch); at 300MHz it is 8.14→8 (+1.73% — best of the
// practical 20MHz multiples; 320 rounds UP to 9 and lands −3.55%, hardware-confirmed 2026-07-10).
// Exact 48kHz needs a multiple of 36.864MHz, which is never a multiple of the 20MHz DPI pclk, so
// +1.73% is the integer-locked floor here. 220MHz (−0.53%) / 260MHz (+0.76%) are closer but cut
// decode headroom. The real fix would be the fractional divider path (see i2s.c) — near-exact at
// any clock, deliberately unused because MCLK jitter feeds the DAC modulator.
// NOTE: this is NOT "perfect pitch" (300e6/48000 = 6250 integer cycles/sample is irrelevant —
// divider granularity is the SM clock at 768 SM cycles/sample, 6250/768 = 8.14).
#define SYS_CLOCK_48KHZ_KHZ 300000u
// Underclock speed for battery-saving mode.
// With extreme battery save (audio disabled), we can go lower since audio quality is no longer a constraint.
// No we cannot go lower.. Some GBC games will run slow so lets keep 180MHz.
#if ENABLE_EXTREME_BATTERY_SAVE
#define POWERSAVE_CLOCK_KHZ 180000u
#else
#define POWERSAVE_CLOCK_KHZ 180000u
#endif

// Keep the LED/backlight PWM at a FIXED carrier frequency regardless of the current system clock
// (300/340/180MHz). The divider is derived from the live clk_sys, so this is correct after any
// set_sys_clock_khz() — callers MUST invoke it *after* the clock has changed.
//
// The MP3 app's per-track 340<->300MHz switch shifted the backlight because the carrier *changed*
// across the switch: the old hardcoded ratio wanted div 1.0 vs 1.133, but the 4-bit fractional
// divider can only do 1.0 vs 1.125, so the carrier moved ~0.7% — and at those sub-pulse operating
// points that moves brightness a lot. The fix is an EXACT match, NOT a lower carrier.
//
// 25kHz is a deliberately MODEST carrier: above the audible band (no coil/panel whine) yet far below
// the SPI/I2S/scanvideo edges, so it doesn't couple into the other board interfaces the way the old
// 625kHz carrier could. Crucially it stays exactly representable (a multiple of 1/16) at every
// operating clock, because they're all multiples of 20MHz: div = clk/(256*25k) = clk/6.4MHz gives
// 300->46.875 (750/16), 340->53.125 (850/16), 180->28.125 (450/16), and even 378->59.0625 (945/16) —
// all exact (better than 625kHz, which landed ~0.6% off at 378MHz). So the carrier is bit-identical
// in every state and the brightness cannot shift across a 340<->300MHz switch.
//
// Trade-off vs the old high carrier: at 625kHz the dimmest levels were sub-driver-response pulses, so
// the LED compressed the low end for free. At 25kHz the period is ~25x longer, so those same duty
// counts drive the LED almost linearly — the low end gets BRIGHTER and would "snap on" if left alone.
// The brightness_levels[] curve in leds.h has been retuned DOWN at the low end to put that gradual
// 0->dim ramp back. The top of the curve is unchanged (already near-linear at 625kHz).
#define LED_PWM_TARGET_HZ 25000u
// PWM period = LED_PWM_WRAP+1 = 6400 counts, giving 16-bit-ish duty resolution (floor 1/6400).
// 6400 still keeps the 25kHz divider exact at every 20MHz-multiple clock: div = clk/(6400*25k) =
// clk/160MHz -> 300->1.875, 340->2.125, 180->1.125, even 378->2.3625 (only the docked HDMI clock is
// off, same as before). NOTE 6400*25000 = 160MHz, i.e. the period reuses the proven 625kHz divider.
#define LED_PWM_WRAP 6399u
void reconfigure_led_pwm_for_underclock(bool underclocked) {
    (void)underclocked; // divider now derives from the live clock, not a fixed ratio
    // div = clk_sys / ((LED_PWM_WRAP+1) * target_freq).
    float led_div = (float)clock_get_hz(clk_sys) / ((float)(LED_PWM_WRAP + 1u) * (float)LED_PWM_TARGET_HZ);
    pwm_set_clkdiv(pwm_gpio_to_slice_num(GPIO_LCD_LED),    led_div);
    pwm_set_clkdiv(pwm_gpio_to_slice_num(GPIO_PWR_LED),    led_div);
    pwm_set_clkdiv(pwm_gpio_to_slice_num(GPIO_BUTTON_LED), led_div);
}

// Switch between normal DPI clock (340MHz, 1.25V) and HDMI clock (378MHz, 1.30V).
// 1.30V = VREG_VOLTAGE_MAX (no voltage limit disable needed) — safe per Pimoroni thermal tests (~33C).
// Device is docked/charging when HDMI is active so the extra draw is fine.
// After switching to HDMI, call video_output_reconfigure_clock() from Core 1 to update clk_hstx.
void switch_to_hdmi_clock(bool hdmi) {
    if (hdmi) {
        // Going up: raise voltage first, then frequency
        vreg_set_voltage(VREG_VOLTAGE_1_30);
        sleep_ms(10);
        set_sys_clock_khz(SYS_CLOCK_HDMI_KHZ, true);
    } else {
        // Going down: lower frequency first, then voltage
        set_sys_clock_khz(SYS_CLOCK_NORMAL_KHZ, true);
        vreg_set_voltage(VREG_VOLTAGE_1_25);
    }
    sleep_ms(10);
    // Changes in PWM, I2S, Scanvideo clock dividers are not needed since they are not used.
#if ENABLE_PSRAM
    sfe_psram_update_timing();
#endif
}

// The per-track 300MHz switch only helps under integer-locked I2S dividers. With the fractional
// divider experiment (I2S_INTEGER_LOCKED_CLOCKS=0 in CMakeLists) both rates land ~exact at 340MHz,
// so the whole switch is compiled out and eq_fs_idx() falls back to i2s_config.sample_freq.
#if I2S_INTEGER_LOCKED_CLOCKS
#define ALLOW_48KHz_PERFECT_PITCH 1
#else
#define ALLOW_48KHz_PERFECT_PITCH 0
#endif
#if ALLOW_48KHz_PERFECT_PITCH
bool enabled_48khz = false;
// Switch to 300MHz when playing 48kHz audio (+1.73% pitch vs +2.48% at 340MHz with 384×Fs MCLK),
// back to 340MHz otherwise.
// Voltage stays at 1.25V — no change needed. Both clocks are integer multiples of DPI_PCLK (20MHz).
// The LED PWM is re-divided to a fixed carrier (see reconfigure_led_pwm_for_underclock) so the
// backlight holds the same brightness across the 340<->300MHz per-track switch.
void switch_to_48khz_clock(bool enable_48khz, uint32_t sample_freq, bool muted) {
    if (enable_48khz == enabled_48khz) return; // no change — skip the whole stop/restart dance
    enabled_48khz = enable_48khz;

    // Mute DAC before disrupting I2S (must precede to suppress loss-of-lock click)
    if (!muted) mute_dac();
    sleep_ms(10);                   // let I2C mute settle
    // this needs 10ms. source: trust me bro

    if (enable_48khz) {
        set_sys_clock_khz(SYS_CLOCK_48KHZ_KHZ, true);   // 300 MHz
    } else {
        set_sys_clock_khz(SYS_CLOCK_NORMAL_KHZ, true);   // 340 MHz
    }
    
    sleep_ms(1);
    reconfigure_led_pwm_for_underclock(enabled_48khz);

    sleep_ms(5); // let clock stabilize before reconfiguring I2S
#if ENABLE_PSRAM
    sfe_psram_update_timing();
#endif

    i2s_set_sample_freq(&i2s_config, sample_freq, false); // update PIO dividers for new sys clock

    sleep_ms(10);                   // let DAC PLL re-lock before unmuting
    if (!muted) unmute_dac();
}
#endif

void overclock_cpu(bool enable) {
    if (enable) {
#if !SAFE_OVERCLOCK
		vreg_disable_voltage_limit();
#endif
        // Going up: raise voltage first, then frequency
        vreg_set_voltage(SAFE_OVERCLOCK ? VREG_VOLTAGE_1_25 : VREG_VOLTAGE_1_70);
        sleep_ms(10);

        set_sys_clock_khz((SAFE_OVERCLOCK ? 360 : 520) * 1000, true);
        sleep_ms(10);
#if ENABLE_PSRAM
        sfe_psram_update_timing();
#endif
    } else {
        // "Disable overclock" path — returns to normal 360MHz operating clock.
        // Raise voltage first (1.25V), then frequency, for stability.
        vreg_set_voltage(VREG_VOLTAGE_1_25);
        sleep_ms(10);
        set_sys_clock_khz(SYS_CLOCK_NORMAL_KHZ, true);
        sleep_ms(10);
#if ENABLE_PSRAM
        sfe_psram_update_timing();
#endif
    }
}

// Clocking CPU down for battery-saving mode (POWERSAVE_CLOCK_KHZ).
// This does save good power, up to 100mW which equates to ~1.75h more battery life at mid level consumption,
//  so it's useful in a low power mode for non-demanding games like Pokemon.
// VREG_VOLTAGE_DEFAULT is 1.1V and gave the best power consumption. Going lower doesn't help.
// I'd also prefer to keep the default voltage for stability. Default clock speed is 150MHz.
void underclock_cpu(bool enable) {
	if (enable) {
		// Going down: lower frequency first, then voltage
		set_sys_clock_khz(POWERSAVE_CLOCK_KHZ, true);
        sleep_ms(1);
        reconfigure_led_pwm_for_underclock(enable); // PWM clkdiv
#if ENABLE_SOUND
        i2s_set_sample_freq(&i2s_config, i2s_config.sample_freq, false); // I2S PIO clkdiv
#endif
        // Note: scanvideo pixel clock intentionally scales with sys clock — gives ~60fps at 180MHz.
		sleep_ms(10);

		vreg_set_voltage(VREG_VOLTAGE_DEFAULT);
		sleep_ms(10);
#if ENABLE_PSRAM
        sfe_psram_update_timing();
#endif
	} else {
        // Going up: up voltage then frequency
        vreg_set_voltage(VREG_VOLTAGE_1_25);
        sleep_ms(10);

        set_sys_clock_khz(SYS_CLOCK_NORMAL_KHZ, true);
        sleep_ms(1);
        reconfigure_led_pwm_for_underclock(enable); // PWM clkdiv
#if ENABLE_SOUND
        i2s_set_sample_freq(&i2s_config, i2s_config.sample_freq, false); // I2S PIO clkdiv
#endif
        // Note: scanvideo pixel clock intentionally scales with sys clock — returns to ~120fps at 340MHz.
        sleep_ms(10);
#if ENABLE_PSRAM
        sfe_psram_update_timing();
#endif
	}
}

#define USE_XOSC_FOR_UNDERCLOCK 0

#if USE_XOSC_FOR_UNDERCLOCK
#include "hardware/regs/clocks.h"   // for CLOCKS_* constants
#include "hardware/pll.h"

static void run_sys_from_xosc_and_kill_pll_sys(void) {
    // Make clk_sys come from clk_ref (which is normally XOSC / 1)
    // 12*MHZ assumes a 12MHz crystal; if yours differs, use clock_get_hz(clk_ref) instead.
    clock_configure(clk_sys,
                    CLOCKS_CLK_SYS_CTRL_SRC_VALUE_CLK_REF,
                    0,
                    12 * MHZ,
                    12 * MHZ);

    // Keep peripheral clock sourced from clk_sys (important for UART/SPI timing expectations)
    clock_configure(clk_peri,
                    0,
                    CLOCKS_CLK_PERI_CTRL_AUXSRC_VALUE_CLK_SYS,
                    12 * MHZ,
                    12 * MHZ);

    // Now that clk_sys is NOT using PLL_SYS anymore, shut PLL_SYS down to save power
    pll_deinit(pll_sys);
}
#endif

void hyper_underclock_cpu(bool enable) {
	if (enable) {
#if USE_XOSC_FOR_UNDERCLOCK
		run_sys_from_xosc_and_kill_pll_sys();
#else
		// Going down: lower frequency first, then voltage
		set_sys_clock_khz(20 * 1000, true);
		sleep_ms(10);

		vreg_set_voltage(VREG_VOLTAGE_1_00);
		sleep_ms(10);
#if ENABLE_PSRAM
        sfe_psram_update_timing();
#endif
#endif
	} else {
        // Going up: up voltage then frequency
        vreg_set_voltage(VREG_VOLTAGE_DEFAULT);
        sleep_ms(10);

        set_sys_clock_khz(180 * 1000, true);
        sleep_ms(10);
#if ENABLE_PSRAM
        sfe_psram_update_timing();
#endif
	}
}

void underclock_cpu_for_psram(bool enable) {
	if (enable) {
		// Going down: lower frequency first, then voltage
		set_sys_clock_khz(140 * 1000, true);
		sleep_ms(10);

		vreg_set_voltage(VREG_VOLTAGE_DEFAULT);
		sleep_ms(10);
#if ENABLE_PSRAM
        sfe_psram_update_timing();
#endif
	} else {
        // Going up: up voltage then frequency
        vreg_set_voltage(VREG_VOLTAGE_1_25);
        sleep_ms(10);

        set_sys_clock_khz(SYS_CLOCK_NORMAL_KHZ, true);
        sleep_ms(10);
#if ENABLE_PSRAM
        sfe_psram_update_timing();
#endif
	}
}

bool watchdog_callback(repeating_timer_t *rt) {
    watchdog_update();
    return true; // Return true to keep the timer running
}

void process_bat_percent();
void shutdown_peripherals(bool keep_i2c);
void battery_dead_park(void);   // defined in battery.h
bool minimal_battery_monitoring_cb() {
#if ENABLE_BAT_MONITORING
	bool was_task_flagged = false;
	// Check battery status periodically
	if (battery_task_flag) {
		battery_task_flag = false;
		process_bat_percent();
		was_task_flagged = true;
	}
	if (low_power_shutdown) {
		rtc_wake_drop_latch(); // an RTC-woken alarm holds the rail too
		release_power(); // Cut power hold
		sleep_ms(1);
		watchdog_disable();
		shutdown_screen(1500);
		shutdown_peripherals(true);
		sleep_ms(10);
	}
	battery_dead_park();
	return was_task_flagged;
#else
	// Still consume the flag so it doesn't go stale
	if (battery_task_flag) {
		battery_task_flag = false;
		return true;
	}
	return false;
#endif
}

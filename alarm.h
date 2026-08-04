// ================================================================
// Sunrise Alarm Clock
// ================================================================
// Entry: run_alarm_clock() — triggered when UP is held at boot.
//
// UI:  Black bg, warm amber text.  L/R selects field (hour/min/ampm),
//      U/D changes value.  START saves alarm and enters sleep.
//
// Sleep: mirrors sleep_and_shutdown_peripherals() — full shutdown
//        (Core 1/DPI off) — but uses a 60s RTC-check loop instead
//        of light_sleep_loop().
//
// Wake: wakeup_and_start_peripherals() (reused verbatim), then
//       alarm_lvgl_init() to take over the display.
//
// Sunrise (15-min window before alarm, all phases compound):
//   0–7 min   LCD color deep-red→amber→warm-white→turquoise + backlight ramp
//   7–10 min  button LED ramp
//   10–15 min ambient audio from /alarm/dawn.mp3 on SD (Core 0, DMA-paced)
//   15 min+   sustain until power-off
// ================================================================

// ── Constants ───────────────────────────────────────────────────

// Alarm PCM buffer placement (mirrors the game's GB_AUDIO_FORCE_PSRAM). Default
// SRAM so the i2s_dma_write copy is SRAM->SRAM (no crackle); force PSRAM via
// ALARM_AUDIO_FORCE_PSRAM to reclaim ~48KB SRAM. Alloc/free MUST match pools
// (SRAM=malloc/free, PSRAM=psram_malloc/psram_free) or the heap corrupts.
#if USE_I2S_32BIT && ALARM_AUDIO_FORCE_PSRAM
#define ALARM_PCM_ALLOC(sz) psram_malloc(sz)
#define ALARM_PCM_FREE(p)   psram_free(p)
#else
#define ALARM_PCM_ALLOC(sz) malloc(sz)
#define ALARM_PCM_FREE(p)   free(p)
#endif

#define ALARM_MAGIC          0xA1A4C10Du
#define ALARM_AUDIO_DIR      "/alarm"
#define ALARM_AUDIO_FILE     "/alarm/dawn.mp3"
#define ALARM_README_PATH    "/alarm/README.txt"

// Dropped into /alarm (at card format + lazily when the folder has no sounds)
// so users discover where the alarm's audio files go without needing screen
// space to explain it. CRLF for Windows Notepad. Mirrors the on-device help
// overlay (SELECT on the alarm screen).
static const char ALARM_README_TEXT[] =
    "PICO-PAL SUNRISE ALARM - SOUND FILES\r\n"
    "====================================\r\n"
    "\r\n"
    "Drop your own audio into this /alarm folder.\r\n"
    "Supported formats: .mp3, .wav, .flac\r\n"
    "\r\n"
    "1) SUNRISE SOUND - plays as the screen brightens\r\n"
    "   near your wake time:\r\n"
    "       /alarm/dawn.mp3\r\n"
    "   If dawn.mp3 is missing, the FIRST audio file\r\n"
    "   found in this folder is used instead.\r\n"
    "\r\n"
    "2) SLEEP SOUND - optional white noise that plays\r\n"
    "   as you fall asleep, for the minutes set on the\r\n"
    "   alarm screen:\r\n"
    "       /alarm/whitenoise.mp3   (or .wav / .flac)\r\n"
    "\r\n"
    "Tip: gentle, seamless-looping tracks work best.\r\n"
    "On the alarm screen: SELECT = help, START = set.\r\n";

#define ALARM_DEBUG 0
#if ALARM_DEBUG
// Dawn starts this many minutes before the alarm time
#define ALARM_DAWN_WINDOW_MIN  4

// Phase durations in seconds (from start of dawn window)
#define ALARM_PHASE1_END_S   (2  * 60)  // 420s: LCD color + backlight
#define ALARM_PHASE2_END_S   (3 * 60)  // 600s: button LEDs added
#define ALARM_PHASE3_END_S   (4 * 60)  // 900s: audio added (= alarm time)
#else 
// Dawn starts this many minutes before the alarm time
#define ALARM_DAWN_WINDOW_MIN  15

// Phase durations in seconds (from start of dawn window)
#define ALARM_PHASE1_END_S   (7  * 60)  // 420s: LCD color + backlight
#define ALARM_PHASE2_END_S   (10 * 60)  // 600s: button LEDs added
#define ALARM_PHASE3_END_S   (15 * 60)  // 900s: audio added (= alarm time)
#endif
// Warm amber for UI text / sleep screen
#define ALARM_COLOR_AMBER    0xFF8C00u
// Color for selected field
#define ALARM_COLOR_SELECT   0x33CC66u
// Color for unselected fields
#define ALARM_COLOR_DIM      0x666666u
// Max brightness presets for LEDs during alarm
#define ALARM_BRIGHTNESS_LOW    650u    // 16-bit duty scale (0..MAX_BRIGHTNESS)
#define ALARM_BRIGHTNESS_MEDIUM 2900u
#define ALARM_BRIGHTNESS_HIGH   5760u
#define ALARM_MAX_BRIGHTNESS ALARM_BRIGHTNESS_MEDIUM  // default

// Audio restart resilience: consecutive failed loop-restarts tolerated before
// alarm audio gives up for good. A decode returning 0 frames means EOF, but a
// transient SD hiccup (short read) looks exactly the same — without a retry
// budget one bad read used to tear all audio down permanently (silent alarm).
// Each retry backs off, and the card is remounted halfway through the budget.
#define ALARM_AUDIO_MAX_RETRIES      10
#define ALARM_AUDIO_RETRY_BACKOFF_MS 500u

// ── Data Structures ──────────────────────────────────────────────

typedef struct {
    uint32_t magic;
    uint8_t  hour;                  // 0-23 in 24h; 0xFF = never set
    uint8_t  minute;                // 0-59
    uint8_t  brightness_preset;     // 0=Low, 1=Med, 2=High
    uint8_t  sleep_sound_minutes;   // 0=Off, 5..60 in 5-min steps
} alarm_settings_t;

typedef enum {
    ALARM_BRIGHTNESS_PRESET_LOW = 0,
    ALARM_BRIGHTNESS_PRESET_MEDIUM,
    ALARM_BRIGHTNESS_PRESET_HIGH,
    ALARM_BRIGHTNESS_PRESET_COUNT
} alarm_brightness_preset_t;

typedef enum {
    ALARM_FIELD_HOUR = 0,
    ALARM_FIELD_MINUTE,
    ALARM_FIELD_AMPM,
    ALARM_FIELD_SLEEP_SOUND,
    ALARM_FIELD_BRIGHTNESS,
    ALARM_FIELD_COUNT
} alarm_field_t;

// ── Globals ───────────────────────────────────────────────────────

static volatile bool g_alarm_tick = false;
static volatile bool g_alarm_sw_off = false;   // set by the switch-off IRQ during sleep
static alarm_brightness_preset_t g_alarm_brightness_preset = ALARM_BRIGHTNESS_PRESET_MEDIUM;

// Sound-file presence, scanned once at alarm-screen entry (alarm_prepare_sd).
// Drive the inline "(no file)" status + the SELECT help overlay so the user
// knows whether their /alarm audio was actually found.
static bool g_alarm_has_sunrise = false;   // dawn.mp3 (or any audio in /alarm)
static bool g_alarm_has_sleep   = false;   // whitenoise.{mp3,wav,flac}

// ── Settings persistence ─────────────────────────────────────────

static bool alarm_load(alarm_settings_t *out) {
    out->magic  = 0;
    out->hour   = 0xFF;  // sentinel: not set
    out->minute = 0;

    FATFS *fs = (FATFS *)calloc(1, sizeof(FATFS));
    FIL   *f  = (FIL *)calloc(1, sizeof(FIL));
    sd_card_t *pSD = sd_get_by_num(0);
    FRESULT fr;
    bool mounted = false;
    bool ok = false;

    if (!fs || !f || !pSD) goto done;
    fr = f_mount(fs, pSD->pcName, 1);
    if (fr != FR_OK) goto done;
    mounted = true;

    fr = f_open(f, ALARM_FILE_PATH, FA_READ);
    if (fr != FR_OK) goto done;

    UINT br;
    alarm_settings_t tmp;
    fr = f_read(f, &tmp, sizeof(tmp), &br);
    f_close(f);

    if (fr != FR_OK || br != sizeof(tmp) || tmp.magic != ALARM_MAGIC) goto done;
    *out = tmp;
    ok = true;

done:
    if (mounted) f_mount(NULL, pSD->pcName, 0);
    if (f) free(f);
    if (fs) free(fs);
    return ok;
}

static bool alarm_find_audio_file(char *out_path, size_t max_len);  // defined below

// Write /alarm/README.txt if it's not already there. Assumes the SD card is
// already mounted; best-effort, failures are non-fatal. FA_CREATE_NEW means an
// existing (possibly user-edited) README is never clobbered. Also used by the
// card-format path in sd_gate.h.
static void alarm_write_readme_mounted(void) {
    f_mkdir(ALARM_AUDIO_DIR);   // FR_EXIST is fine
    FILINFO *fno = (FILINFO *)calloc(1, sizeof(FILINFO));
    if (fno && f_stat(ALARM_README_PATH, fno) == FR_OK) { free(fno); return; }
    if (fno) free(fno);

    FIL *f = (FIL *)calloc(1, sizeof(FIL));
    if (!f) return;
    if (f_open(f, ALARM_README_PATH, FA_WRITE | FA_CREATE_NEW) == FR_OK) {
        UINT bw;
        f_write(f, ALARM_README_TEXT, sizeof(ALARM_README_TEXT) - 1, &bw);
        f_close(f);
    }
    free(f);
}

// One-shot SD pass at alarm-screen entry: detect the sunrise + sleep sound
// files (for the inline status + help overlay) and, if the folder has no
// sounds at all yet, drop the README so an empty /alarm gets explained. Never
// re-creates the README once the user has added audio (don't fight a delete).
static void alarm_prepare_sd(void) {
    g_alarm_has_sunrise = false;
    g_alarm_has_sleep   = false;

    FATFS *fs = (FATFS *)calloc(1, sizeof(FATFS));
    sd_card_t *pSD = sd_get_by_num(0);
    if (!fs || !pSD) { if (fs) free(fs); return; }
    if (f_mount(fs, pSD->pcName, 1) != FR_OK) { free(fs); return; }

    // Sunrise: dawn.mp3, else first audio file in /alarm.
    {
        char path[64];
        g_alarm_has_sunrise = alarm_find_audio_file(path, sizeof(path));
    }

    // Sleep sound: whitenoise.{mp3,wav,flac}, same priority as playback.
    {
        FIL *f = (FIL *)calloc(1, sizeof(FIL));
        if (f) {
            static const char *cands[] = {
                "/alarm/whitenoise.mp3",
                "/alarm/whitenoise.wav",
                "/alarm/whitenoise.flac",
            };
            for (size_t i = 0; i < sizeof(cands) / sizeof(cands[0]); i++) {
                if (f_open(f, cands[i], FA_READ) == FR_OK) {
                    f_close(f);
                    g_alarm_has_sleep = true;
                    break;
                }
            }
            free(f);
        }
    }

    // Only seed the README into a folder the user hasn't set up yet.
    if (!g_alarm_has_sunrise && !g_alarm_has_sleep) {
        alarm_write_readme_mounted();
    }

    f_mount(NULL, pSD->pcName, 0);
    free(fs);
}

static bool alarm_save(const alarm_settings_t *s) {
    hold_power();
    shutdown_lcd(false, false);

    FATFS *fs = (FATFS *)calloc(1, sizeof(FATFS));
    FIL   *f  = (FIL *)calloc(1, sizeof(FIL));
    FRESULT fr;
    bool ok = false;
    bool mounted = false;

    sd_card_t *pSD = sd_get_by_num(0);
    if (!fs || !f || !pSD) goto done;

    fr = f_mount(fs, pSD->pcName, 1);
    if (fr != FR_OK) goto done;
    mounted = true;

    // Create /settings dir if needed
    f_mkdir(SETTINGS_DIR);

    fr = f_open(f, ALARM_FILE_PATH, FA_WRITE | FA_CREATE_ALWAYS);
    if (fr != FR_OK) goto done;

    UINT bw;
    fr = f_write(f, s, sizeof(*s), &bw);
    f_close(f);
    ok = (fr == FR_OK && bw == sizeof(*s));

done:
    if (mounted) f_mount(NULL, pSD->pcName, 0);
    if (f) free(f);
    if (fs) free(fs);
    start_lcd(false, false);
    release_power();
    return ok;
}

// ── LVGL Initialisation ───────────────────────────────────────────
// Mirrors play_mp3_stream() lines 2839-2863 exactly.

static void alarm_lvgl_init(void) {
    lv_init();

    lvgl_free_buffers();
    if (free_fb) { free(free_fb); free_fb = NULL; }
    lvgl_fb = front_fb->data;
    lv_buf1 = (lv_color_t *)write_fb->data;

    static lv_disp_draw_buf_t draw_buf;
    lv_disp_draw_buf_init(&draw_buf, lv_buf1, NULL, DISP_HOR_RES * LV_BUF_LINES);

    lv_disp_drv_init(&disp_drv);
    disp_drv.hor_res  = DISP_HOR_RES;
    disp_drv.ver_res  = DISP_VER_RES;
    disp_drv.flush_cb = lvgl_flush_cb;
    disp_drv.draw_buf = &draw_buf;
    lv_disp_drv_register(&disp_drv);
}

// ── Solid Color Fill ──────────────────────────────────────────────
// Direct write to lvgl_fb; Core 1 scans it via show_gui=true.
// Uses RGB888 → RGB565 conversion.

static void alarm_fill_screen_rgb(uint8_t r, uint8_t g, uint8_t b) {
    uint16_t c = (uint16_t)(((uint16_t)(r >> 3) << 11) |
                             ((uint16_t)(g >> 2) << 5)  |
                              (uint16_t)(b >> 3));
    for (int y = 0; y < LCD_HEIGHT; y++) {
        for (int x = 0; x < LCD_WIDTH; x++) {
            lvgl_fb[y][x] = c;
        }
    }
}

// ── Alarm UI ──────────────────────────────────────────────────────

// Convert 24h hour to display 12h (1-12)
static uint8_t to_12h(uint8_t h24) {
    uint8_t h = h24 % 12;
    return (h == 0) ? 12 : h;
}

static bool is_pm(uint8_t h24) { return h24 >= 12; }

// Convert 12h display + ampm → 24h
static uint8_t to_24h(uint8_t h12, bool pm) {
    if (!pm)  return (h12 == 12) ? 0  : h12;
    else      return (h12 == 12) ? 12 : (uint8_t)(h12 + 12);
}

// Convert brightness preset to actual value
static uint16_t brightness_preset_to_value(alarm_brightness_preset_t preset) {
    switch (preset) {
        case ALARM_BRIGHTNESS_PRESET_LOW:    return ALARM_BRIGHTNESS_LOW;
        case ALARM_BRIGHTNESS_PRESET_MEDIUM: return ALARM_BRIGHTNESS_MEDIUM;
        case ALARM_BRIGHTNESS_PRESET_HIGH:   return ALARM_BRIGHTNESS_HIGH;
        default:                             return ALARM_BRIGHTNESS_MEDIUM;
    }
}

// Get preset name string
static const char* brightness_preset_name(alarm_brightness_preset_t preset) {
    switch (preset) {
        case ALARM_BRIGHTNESS_PRESET_LOW:    return "Low";
        case ALARM_BRIGHTNESS_PRESET_MEDIUM: return "Medium";
        case ALARM_BRIGHTNESS_PRESET_HIGH:   return "High";
        default:                             return "?";
    }
}

typedef struct {
    lv_obj_t *hour_lbl;
    lv_obj_t *min_lbl;
    lv_obj_t *ampm_lbl;
    lv_obj_t *brightness_lbl;
    lv_obj_t *sleep_sound_lbl;
    lv_obj_t *cur_time_lbl;
} alarm_ui_t;

// Sleep Sound label text. When a duration is set but no whitenoise.* file was
// found, flag "(no file)" so the user learns nothing will play (shortened
// "Sleep:" prefix keeps it within the 160px screen width). SELECT opens the
// help overlay that explains where the file goes.
static void alarm_set_sleep_sound_label(lv_obj_t *lbl, uint8_t minutes) {
    if (minutes == 0)
        lv_label_set_text(lbl, "Sleep Sound: Off");
    else if (!g_alarm_has_sleep)
        lv_label_set_text_fmt(lbl, "Sleep: %u min (no file)", minutes);
    else
        lv_label_set_text_fmt(lbl, "Sleep Sound: %u min", minutes);
}

static alarm_ui_t alarm_create_ui(const alarm_settings_t *s,
                                   alarm_field_t field,
                                   const rtc_time_t *now)
{
    alarm_ui_t ui = {0};

    lv_obj_t *scr = lv_scr_act();
    lv_obj_set_style_bg_color(scr, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_clean(scr);

    // Title
    lv_obj_t *title = lv_label_create(scr);
    lv_label_set_text(title, "SUNRISE ALARM");
    lv_obj_set_style_text_color(title, lv_color_hex(ALARM_COLOR_AMBER), 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 8);

    // Current RTC time (read-only)
    ui.cur_time_lbl = lv_label_create(scr);
    if (now) {
        lv_label_set_text_fmt(ui.cur_time_lbl, "Now: %02u:%02u %s",
            to_12h(now->hours), now->minutes,
            is_pm(now->hours) ? "PM" : "AM");
    } else {
        lv_label_set_text(ui.cur_time_lbl, "Now: --:-- --");
    }
    lv_obj_set_style_text_color(ui.cur_time_lbl, lv_color_hex(ALARM_COLOR_DIM), 0);
    lv_obj_align(ui.cur_time_lbl, LV_ALIGN_TOP_MID, 0, 30);

    // Separator
    lv_obj_t *sep = lv_label_create(scr);
    lv_label_set_text(sep, "Wake Up At:");
    lv_obj_set_style_text_color(sep, lv_color_hex(ALARM_COLOR_AMBER), 0);
    lv_obj_align(sep, LV_ALIGN_CENTER, 0, -28);

    // Hour field
    ui.hour_lbl = lv_label_create(scr);
    if (s->hour == 0xFF) lv_label_set_text(ui.hour_lbl, "--");
    else lv_label_set_text_fmt(ui.hour_lbl, "%02u", to_12h(s->hour));
    lv_obj_set_style_text_color(ui.hour_lbl,
        lv_color_hex(field == ALARM_FIELD_HOUR ? ALARM_COLOR_SELECT : ALARM_COLOR_AMBER), 0);
    lv_obj_align(ui.hour_lbl, LV_ALIGN_CENTER, -28, 0);

    // Colon
    lv_obj_t *colon = lv_label_create(scr);
    lv_label_set_text(colon, ":");
    lv_obj_set_style_text_color(colon, lv_color_hex(ALARM_COLOR_AMBER), 0);
    lv_obj_align(colon, LV_ALIGN_CENTER, -8, 0);

    // Minute field
    ui.min_lbl = lv_label_create(scr);
    if (s->hour == 0xFF) lv_label_set_text(ui.min_lbl, "--");
    else lv_label_set_text_fmt(ui.min_lbl, "%02u", s->minute);
    lv_obj_set_style_text_color(ui.min_lbl,
        lv_color_hex(field == ALARM_FIELD_MINUTE ? ALARM_COLOR_SELECT : ALARM_COLOR_AMBER), 0);
    lv_obj_align(ui.min_lbl, LV_ALIGN_CENTER, 8, 0);

    // AM/PM field
    ui.ampm_lbl = lv_label_create(scr);
    if (s->hour == 0xFF) lv_label_set_text(ui.ampm_lbl, "--");
    else lv_label_set_text(ui.ampm_lbl, is_pm(s->hour) ? "PM" : "AM");
    lv_obj_set_style_text_color(ui.ampm_lbl,
        lv_color_hex(field == ALARM_FIELD_AMPM ? ALARM_COLOR_SELECT : ALARM_COLOR_AMBER), 0);
    lv_obj_align(ui.ampm_lbl, LV_ALIGN_CENTER, 32, 0);

    // Sleep sound duration field
    ui.sleep_sound_lbl = lv_label_create(scr);
    alarm_set_sleep_sound_label(ui.sleep_sound_lbl, s->sleep_sound_minutes);
    lv_obj_set_style_text_color(ui.sleep_sound_lbl,
        lv_color_hex(field == ALARM_FIELD_SLEEP_SOUND ? ALARM_COLOR_SELECT : ALARM_COLOR_AMBER), 0);
    lv_obj_align(ui.sleep_sound_lbl, LV_ALIGN_CENTER, 0, 22);

    // Brightness field
    ui.brightness_lbl = lv_label_create(scr);
    lv_label_set_text_fmt(ui.brightness_lbl, "Brightness: %s",
        brightness_preset_name(g_alarm_brightness_preset));
    lv_obj_set_style_text_color(ui.brightness_lbl,
        lv_color_hex(field == ALARM_FIELD_BRIGHTNESS ? ALARM_COLOR_SELECT : ALARM_COLOR_AMBER), 0);
    lv_obj_align(ui.brightness_lbl, LV_ALIGN_CENTER, 0, 36);

    lv_obj_t *hint2 = lv_label_create(scr);
    lv_label_set_text(hint2, "START: set alarm & sleep");
    lv_obj_set_style_text_color(hint2, lv_color_hex(ALARM_COLOR_DIM), 0);
    lv_obj_align(hint2, LV_ALIGN_BOTTOM_MID, 0, -15);

    lv_obj_t *hint3 = lv_label_create(scr);
    lv_label_set_text(hint3, "SELECT: sound help");
    lv_obj_set_style_text_color(hint3, lv_color_hex(ALARM_COLOR_DIM), 0);
    lv_obj_align(hint3, LV_ALIGN_BOTTOM_MID, 0, -3);

    lv_tick_inc(1);
    lv_timer_handler();
    __atomic_store_n(&show_gui, true, __ATOMIC_RELEASE);

    return ui;
}

static void alarm_update_ui_fields(alarm_ui_t *ui,
                                    const alarm_settings_t *s,
                                    alarm_field_t field,
                                    const rtc_time_t *now)
{
    if (s->hour == 0xFF) {
        lv_label_set_text(ui->hour_lbl, "--");
        lv_label_set_text(ui->min_lbl,  "--");
        lv_label_set_text(ui->ampm_lbl, "--");
    } else {
        lv_label_set_text_fmt(ui->hour_lbl, "%02u", to_12h(s->hour));
        lv_label_set_text_fmt(ui->min_lbl,  "%02u", s->minute);
        lv_label_set_text(ui->ampm_lbl, is_pm(s->hour) ? "PM" : "AM");
    }

    lv_label_set_text_fmt(ui->brightness_lbl, "Brightness: %s",
        brightness_preset_name(g_alarm_brightness_preset));

    alarm_set_sleep_sound_label(ui->sleep_sound_lbl, s->sleep_sound_minutes);

    lv_obj_set_style_text_color(ui->hour_lbl,
        lv_color_hex(field == ALARM_FIELD_HOUR   ? ALARM_COLOR_SELECT : ALARM_COLOR_AMBER), 0);
    lv_obj_set_style_text_color(ui->min_lbl,
        lv_color_hex(field == ALARM_FIELD_MINUTE  ? ALARM_COLOR_SELECT : ALARM_COLOR_AMBER), 0);
    lv_obj_set_style_text_color(ui->ampm_lbl,
        lv_color_hex(field == ALARM_FIELD_AMPM    ? ALARM_COLOR_SELECT : ALARM_COLOR_AMBER), 0);
    lv_obj_set_style_text_color(ui->brightness_lbl,
        lv_color_hex(field == ALARM_FIELD_BRIGHTNESS ? ALARM_COLOR_SELECT : ALARM_COLOR_AMBER), 0);
    lv_obj_set_style_text_color(ui->sleep_sound_lbl,
        lv_color_hex(field == ALARM_FIELD_SLEEP_SOUND ? ALARM_COLOR_SELECT : ALARM_COLOR_AMBER), 0);

    if (now && ui->cur_time_lbl) {
        lv_label_set_text_fmt(ui->cur_time_lbl, "Now: %02u:%02u %s",
            to_12h(now->hours), now->minutes,
            is_pm(now->hours) ? "PM" : "AM");
    }
}

// ── Alarm Sleep Tick Timer ────────────────────────────────────────
// Uses timer_hw->alarm[0] + TIMER0_IRQ_0 (same slot as tick_timer_start_50s
// in battery.h — mutually exclusive by boot path).
//
// The wake cadence is short (ALARM_SLEEP_TICK_S) so we can keep the hardware
// watchdog ALIVE across the overnight sleep: it's petted on every wake, well
// within ALARM_WDT_TIMEOUT_MS, so a wedge (stalled timer, hung bus, fault) turns
// into a reset that the boot-resume path recovers — instead of stranding the
// alarm. The RP2350 watchdog tops out near 16.7s, far under a 60s tick, which is
// why the cadence had to drop. Each wake is sub-millisecond at 20MHz, so the
// extra wakeups cost negligible power.
#define ALARM_SLEEP_TICK_S    4u       // wake/pet cadence during sleep
#define ALARM_WDT_TIMEOUT_MS  12000u   // < RP2350 ~16.7s hw max; >> tick for margin
#define ALARM_RTC_CHECK_TICKS (60u / ALARM_SLEEP_TICK_S)  // RTC secondary ~once/min

static void __isr alarm_tick_irq(void) {
    hw_clear_bits(&timer_hw->intr, 1u << 0);
    g_alarm_tick = true;
    // Re-arm for the next tick.
    timer_hw->alarm[0] = timer_hw->timerawl + ALARM_SLEEP_TICK_S * 1000u * 1000u;
}

static void alarm_tick_start(void) {
    g_alarm_tick = false;
    timer_hw->alarm[0] = timer_hw->timerawl + ALARM_SLEEP_TICK_S * 1000u * 1000u;
    hw_set_bits(&timer_hw->inte, 1u << 0);
    irq_set_exclusive_handler(TIMER0_IRQ_0, alarm_tick_irq);
    irq_set_enabled(TIMER0_IRQ_0, true);
}

static void alarm_tick_stop(void) {
    irq_set_enabled(TIMER0_IRQ_0, false);
    hw_clear_bits(&timer_hw->inte, 1u << 0);
    hw_clear_bits(&timer_hw->intr, 1u << 0);
}

// ── Time Math ─────────────────────────────────────────────────────
// Returns minutes until alarm fires. Wraps through midnight.
// Returns 0 if alarm is now or in the past (within current day).

static int alarm_minutes_until(const rtc_time_t *now, uint8_t alarm_h, uint8_t alarm_m) {
    int now_min   = (int)now->hours * 60 + (int)now->minutes;
    int alarm_min = (int)alarm_h    * 60 + (int)alarm_m;
    int delta = alarm_min - now_min;
    if (delta < 0) delta += 1440;  // wrap through midnight
    return delta;
}

// ── Crash/brownout resume state (battery-backed RTC SRAM) ─────────
// An armed alarm lives only in stack RAM while alarm_sleep_loop runs, so any
// reset (brownout on the deep overnight underclock, a glitch) would silently
// drop it. We mirror "an alarm is pending" into the MCP7940N's VBAT-backed SRAM
// so the boot path can resume it (see alarm_resume_if_pending). The flag is
// cleared on a clean switch-off (= user intent: don't resume) and once the alarm
// actually fires, so it never lingers.
#define ALARM_ARM_MAGIC          0x5Au
#define ALARM_ARM_SRAM_OFFSET    0u
#define ALARM_RESUME_GRACE_MIN   30  // still resume up to this many min past target
#define ALARM_RESUME_MAX_RETRIES 2   // cap crash/brownout re-fires so a dying battery
                                     // (or a recurring fault) can't reset-loop forever

typedef struct __attribute__((packed)) {
    uint8_t  magic;
    uint8_t  armed;         // 1 = pending (not yet fired / not disarmed)
    uint8_t  hour;          // target hour (24h)
    uint8_t  minute;        // target minute
    uint32_t target_epoch;  // absolute fire time (mktime at arm) — gates resume
    uint8_t  retries;       // resume attempts so far (0 on a fresh arm)
    uint8_t  checksum;      // XOR of the preceding bytes
} alarm_arm_state_t;

static uint8_t alarm_arm_checksum(const alarm_arm_state_t *s) {
    const uint8_t *p = (const uint8_t *)s;
    uint8_t c = 0;
    for (size_t i = 0; i < offsetof(alarm_arm_state_t, checksum); i++) c ^= p[i];
    return c;
}

// Absolute epoch of the next occurrence of alarm_h:alarm_m at/after `now`.
static uint32_t alarm_compute_target_epoch(const rtc_time_t *now,
                                           uint8_t alarm_h, uint8_t alarm_m) {
    struct tm tm_now;
    rtc_to_tm(now, &tm_now);              // normalizes + fills, via mktime
    time_t now_epoch = mktime(&tm_now);
    int mins = alarm_minutes_until(now, alarm_h, alarm_m);   // whole minutes, 0..1439
    // Round `now` down to the minute so the target lands on HH:MM:00.
    return (uint32_t)(now_epoch - (time_t)now->seconds + (time_t)mins * 60);
}

static void alarm_arm_persist(uint8_t hour, uint8_t minute, uint32_t target_epoch) {
    alarm_arm_state_t s = {0};
    s.magic = ALARM_ARM_MAGIC;
    s.armed = 1;
    s.hour = hour;
    s.minute = minute;
    s.target_epoch = target_epoch;
    s.checksum = alarm_arm_checksum(&s);
    mcp7940n_sram_write(RTC_I2C_PORT, ALARM_ARM_SRAM_OFFSET, (const uint8_t *)&s, sizeof(s));
}

// Re-persist the armed state with an updated retry count (preserving the rest).
// Used by the resume path to record an attempt BEFORE entering the alarm, so a
// crash during it is counted and ultimately bounded by ALARM_RESUME_MAX_RETRIES.
static void alarm_arm_set_retries(alarm_arm_state_t *s, uint8_t retries) {
    s->retries  = retries;
    s->checksum = alarm_arm_checksum(s);
    mcp7940n_sram_write(RTC_I2C_PORT, ALARM_ARM_SRAM_OFFSET, (const uint8_t *)s, sizeof(*s));
}

// Disarm: zero just the `armed` byte. One short I2C write so it fits the
// switch-off handler's window before Vcc drops. A cleared flag never loads.
static void alarm_arm_clear(void) {
    uint8_t zero = 0;
    mcp7940n_sram_write(RTC_I2C_PORT,
                        ALARM_ARM_SRAM_OFFSET + (uint8_t)offsetof(alarm_arm_state_t, armed),
                        &zero, 1);
}

static bool alarm_arm_load(alarm_arm_state_t *out) {
    if (!mcp7940n_sram_read(RTC_I2C_PORT, ALARM_ARM_SRAM_OFFSET, (uint8_t *)out, sizeof(*out)))
        return false;
    if (out->magic != ALARM_ARM_MAGIC) return false;
    if (out->armed != 1) return false;
    return out->checksum == alarm_arm_checksum(out);
}

// ── Alarm Sleep Loop ──────────────────────────────────────────────
// Wakes only on a 60s tick. Two independent triggers fire the dawn:
//
//   1. PRIMARY — a monotonic deadline derived from the on-chip timer. We seed
//      it from `mins_until_at_arm` (alarm_minutes_until() evaluated once, from a
//      fresh RTC read, the instant the alarm was armed) and `armed_at`. Because
//      it rides the same hardware timer that wakes us — not the external I2C
//      clock — a frozen or unreadable RTC overnight can no longer strand the
//      alarm (the real-world failure that prompted this).
//
//   2. SECONDARY — a bounded per-tick RTC read. When the clock is healthy this
//      corrects for any tick drift and fires precisely on the minute, and it can
//      only ever trigger the dawn *earlier* than the monotonic deadline, never
//      block it.
//
// If `mins_until_at_arm` is negative (RTC was unreadable at arm time) there is
// no monotonic deadline, so we degrade to best-effort RTC-only polling.
//
// Layer 1 (intent capture): this loop HOLDS the power latch and wakes on a
// GPIO_SW_OUT falling edge, so an intentional switch-off runs through firmware
// (clearing the armed flag) instead of cutting Vcc instantly. A brownout/crash
// never runs that path, so its flag survives and the next boot resumes.
//
// This function manages the power latch AND the watchdog itself: it holds power
// and arms the watchdog (petting on every tick) for the duration, and leaves both
// active on the dawn-exit so the sunrise picks them up with no gap. A clean
// switch-off / the disarm path tears them down. The caller need not touch either.

static void alarm_sw_off_cb(uint gpio, uint32_t events) {
    (void)events;
    if (gpio == GPIO_SW_OUT) g_alarm_sw_off = true;
}

// Clean shutdown for an intentional switch-off during the alarm sleep: disarm
// (so we don't auto-resume), then drop the latch. No SD settle needed — the
// alarm sleep never touches the card. Never returns.
static void alarm_disarm_and_poweroff(void) {
    watchdog_disable();          // we're shutting down — must not reset before the
    alarm_arm_clear();           // disarm write lands (else we'd resume on reboot)
    gpio_set_irq_enabled(GPIO_SW_OUT, GPIO_IRQ_EDGE_FALL, false);
    alarm_tick_stop();
    release_power();
    sleep_ms(100);
    watchdog_reboot(0, 0, 0);    // fallback if Vcc somehow didn't drop
    while (1) tight_loop_contents();
}

static void alarm_sleep_loop(uint8_t alarm_h, uint8_t alarm_m,
                             int mins_until_at_arm, absolute_time_t armed_at) {
    bool have_deadline = (mins_until_at_arm >= 0);
    int  secs_to_window = (mins_until_at_arm - ALARM_DAWN_WINDOW_MIN) * 60;
    if (secs_to_window < 0) secs_to_window = 0;

    hold_power();
    g_alarm_sw_off = false;
    gpio_set_irq_enabled_with_callback(GPIO_SW_OUT, GPIO_IRQ_EDGE_FALL, true, &alarm_sw_off_cb);

    // Keep the watchdog alive across the sleep: petted on every (short) tick, so a
    // wedge becomes a reset the boot-resume recovers. Scoped to the sleep only —
    // disabled again at dawn so the sunrise's long blocking audio/SD work (which
    // never ran under the dog) isn't reset out from under it.
    watchdog_enable(ALARM_WDT_TIMEOUT_MS, true);

    alarm_tick_start();
    uint32_t rtc_div = 0;

    while (true) {
        // Checked at the top (incl. first pass) so an already-low switch is caught
        // without waiting a full tick. Never returns.
        if (g_alarm_sw_off || !gpio_read(GPIO_SW_OUT)) alarm_disarm_and_poweroff();

        __wfi();
        tight_loop_contents();

        if (!g_alarm_tick) continue;   // woke on the switch edge → re-check at top
        g_alarm_tick = false;

        watchdog_update();             // mainline progress → pet the dog
        minimal_battery_monitoring_cb();   // safe-shutdown if critically low (prod)

        // PRIMARY: enough wall time has elapsed since arming. RTC-independent —
        // this is what fires even if the I2C clock dies during the night.
        int64_t elapsed_s = absolute_time_diff_us(armed_at, get_absolute_time()) / 1000000LL;
        if (have_deadline && elapsed_s >= secs_to_window) {
            printf("Alarm: monotonic deadline reached (%llds)\n", (long long)elapsed_s);
            break;
        }

        // SECONDARY (~once a minute): bounded read so a locked bus can't wedge the
        // loop. A failed read simply leaves the monotonic deadline in charge.
        if (++rtc_div >= ALARM_RTC_CHECK_TICKS) {
            rtc_div = 0;
            rtc_time_t now;
            if (mcp7940n_get_time_to(RTC_I2C_PORT, &now, 50000u)) {
                int mins = alarm_minutes_until(&now, alarm_h, alarm_m);
                printf("Alarm: %d min until wake (mono %llds/%ds)\n",
                       mins, (long long)elapsed_s, secs_to_window);
                if (mins <= ALARM_DAWN_WINDOW_MIN) break;
            }
        }
    }

    gpio_set_irq_enabled(GPIO_SW_OUT, GPIO_IRQ_EDGE_FALL, false);
    alarm_tick_stop();
    // Dawn reached: power stays HELD and the watchdog stays armed straight through
    // wakeup into the sunrise (which re-affirms both) — no unlatched/unguarded gap,
    // and a switch-off during the sunrise is now handled in firmware there.
}

// ── Color Interpolation ───────────────────────────────────────────
// 3-segment lerp through 4 waypoints over [0,1].
// Fixed-point: frac is 0-255.

typedef struct { uint8_t r, g, b; } rgb_t;

static rgb_t alarm_lerp_color(uint8_t a_r, uint8_t a_g, uint8_t a_b,
                               uint8_t b_r, uint8_t b_g, uint8_t b_b,
                               uint8_t frac)  // 0=all-a, 255=all-b
{
    rgb_t out;
    out.r = (uint8_t)(((uint16_t)a_r * (255u - frac) + (uint16_t)b_r * frac) >> 8);
    out.g = (uint8_t)(((uint16_t)a_g * (255u - frac) + (uint16_t)b_g * frac) >> 8);
    out.b = (uint8_t)(((uint16_t)a_b * (255u - frac) + (uint16_t)b_b * frac) >> 8);
    return out;
}

// Color waypoints:
//   deep-red   (0x3D,0x00,0x00)  at t=0.00
//   amber      (0xFF,0x8C,0x00)  at t=0.33
//   warm-white (0xFF,0xF0,0xE0)  at t=0.66
//   turquoise  (0x40,0xE0,0xD0)  at t=1.00
//
// t_frac: 0-255 maps to [0,1]
static rgb_t alarm_sunrise_color(uint8_t t_frac) {
    if (t_frac < 85) {
        // segment 0→1: deep-red → amber  (0..84 → 0..255)
        uint8_t f = (uint8_t)(((uint16_t)t_frac * 255u) / 84u);
        return alarm_lerp_color(0x3D, 0x00, 0x00,
                                0xFF, 0x8C, 0x00, f);
    } else if (t_frac < 170) {
        // segment 1→2: amber → warm-white  (85..169 → 0..255)
        uint8_t f = (uint8_t)(((uint16_t)(t_frac - 85u) * 255u) / 84u);
        return alarm_lerp_color(0xFF, 0x8C, 0x00,
                                0xFF, 0xF0, 0xE0, f);
    } else {
        // segment 2→3: warm-white → turquoise  (170..255 → 0..255)
        uint8_t f = (uint8_t)(((uint16_t)(t_frac - 170u) * 255u) / 85u);
        return alarm_lerp_color(0xFF, 0xF0, 0xE0,
                                0x40, 0xE0, 0xD0, f);
    }
}

// ── Audio: find first alarm audio file ───────────────────────────

static bool alarm_find_audio_file(char *out_path, size_t max_len) {
    FIL *f = (FIL *)calloc(1, sizeof(FIL));
    DIR *dir = (DIR *)calloc(1, sizeof(DIR));
    FILINFO *fno = (FILINFO *)calloc(1, sizeof(FILINFO));
    bool found = false;
    bool dir_open = false;

    if (!f || !dir || !fno) goto done;

    // Try exact name first
    if (f_open(f, ALARM_AUDIO_FILE, FA_READ) == FR_OK) {
        f_close(f);
        strncpy(out_path, ALARM_AUDIO_FILE, max_len - 1);
        out_path[max_len - 1] = '\0';
        found = true;
        goto done;
    }

    // Scan /alarm/ for first audio file
    if (f_opendir(dir, ALARM_AUDIO_DIR) != FR_OK) goto done;
    dir_open = true;

    while (f_readdir(dir, fno) == FR_OK && fno->fname[0]) {
        watchdog_update();   // /alarm is normally tiny, but nothing stops a big drop
        if (fno->fattrib & AM_DIR) continue;
        if (has_mp3_extension(fno->fname) ||
            has_wav_extension(fno->fname) ||
            has_flac_extension(fno->fname)) {
            snprintf(out_path, max_len, "%s/%s", ALARM_AUDIO_DIR, fno->fname);
            found = true;
            break;
        }
    }

done:
    if (dir_open) f_closedir(dir);
    if (fno) free(fno);
    if (dir) free(dir);
    if (f) free(f);
    return found;
}

// ── Sunrise Sequence ─────────────────────────────────────────────

static void alarm_sunrise_run(uint8_t alarm_h, uint8_t alarm_m) {
    // Determine how many seconds into the dawn window we already are
    // (in case sleep tick fired late).
    int elapsed_s = 0;
    {
        rtc_time_t now;
        if (mcp7940n_get_time(RTC_I2C_PORT, &now)) {
            int mins_left = alarm_minutes_until(&now, alarm_h, alarm_m);
            // elapsed = how far into the 15-min window we are
            int elapsed_min = ALARM_DAWN_WINDOW_MIN - mins_left;
            if (elapsed_min < 0)  elapsed_min = 0;
            if (elapsed_min > ALARM_DAWN_WINDOW_MIN) elapsed_min = ALARM_DAWN_WINDOW_MIN;
            elapsed_s = elapsed_min * 60;
        }
    }

    // Absolute start of the dawn window in seconds-of-day
    // We track elapsed using RTC polling every ~200ms during non-audio phases,
    // and naturally via DMA blocking during audio phase.
    absolute_time_t phase_start = get_absolute_time();

    // We need a local function to get current elapsed seconds:
    // elapsed_s_now = elapsed_s + (us_since(phase_start) / 1e6)
    // Use int arithmetic to avoid floating point.

    // ── Setup display ───────────────────────────────────────────
    // alarm_lvgl_init() has already been called by the caller.
    // Set backlight to 0 first (we ramp it up in phase 1).
    lcd_led_duty_cycle = 0;
    adjust_brightness(GPIO_LCD_LED, &lcd_led_duty_cycle, 0, true, false);
    button_led_duty_cycle = 0;
    adjust_brightness(GPIO_BUTTON_LED, &button_led_duty_cycle, 0, true, false);
    pwr_led_duty_cycle = 0;
    adjust_brightness(GPIO_PWR_LED, &pwr_led_duty_cycle, 0, true, false);

    bool audio_open = false;
    mp3_stream_t *stream = NULL;
    drmp3 *mp3_dec = NULL;
    bool mp3_dec_inited = false;
    drwav *wav_dec = NULL;
    drflac *flac_dec = NULL;
    bool is_wav = false;
    bool is_flac = false;
    i2s_sample_t *pcm_buf = NULL;
    enum { ALARM_AUDIO_PATH_MAX = 64 };
    char *audio_path = (char *)calloc(ALARM_AUDIO_PATH_MAX, sizeof(char));
    bool audio_available = false;
    uint8_t audio_retry = 0;   // consecutive zero-frame reads (reset on healthy decode)
    // Hold power and arm the watchdog across the ENTIRE sunrise. Holding power
    // means a switch-off now runs through firmware in every phase (not just during
    // audio) so it can disarm + tear down gracefully; the watchdog means a crash/
    // fault anywhere in the sunrise becomes a reset the boot path resumes. So
    // power_held is true from the first iteration.
    bool power_held = true;
    hold_power();
    watchdog_enable(ALARM_WDT_TIMEOUT_MS, true);

    // Mount SD once for potential audio use later
    FATFS *fs_audio = (FATFS *)calloc(1, sizeof(FATFS));
    sd_card_t *pSD = sd_get_by_num(0);

    // ── Main sunrise loop ────────────────────────────────────────
    uint16_t max_brightness = brightness_preset_to_value(g_alarm_brightness_preset);

    while (true) {
        watchdog_update();
        minimal_battery_monitoring_cb();   // safe-shutdown if critically low (prod)

        // User flipped the power switch off. We hold power for the whole sunrise,
        // so Vcc is still up — break out, disarm, and tear down cleanly before
        // releasing the latch (power-switch shutdown path below).
        if (!gpio_read(GPIO_SW_OUT)) {
            break;
        }


        // Compute current elapsed seconds in dawn window
        int64_t us_elapsed = absolute_time_diff_us(phase_start, get_absolute_time());
        int cur_s = elapsed_s + (int)(us_elapsed / 1000000LL);
        if (cur_s < 0) cur_s = 0;

        // ── Phase 1: LCD color + backlight (0-420s) ────────────────
        {
            // t_frac: 0-255 over first 420s
            uint32_t t_frac;
            if (cur_s >= ALARM_PHASE1_END_S) {
                t_frac = 255;
            } else {
                t_frac = (uint32_t)(((uint64_t)cur_s * 255u) / ALARM_PHASE1_END_S);
            }
            rgb_t col = alarm_sunrise_color((uint8_t)t_frac);
            alarm_fill_screen_rgb(col.r, col.g, col.b);

            // Backlight: ramp to brightness over phase 1, then hold
            uint16_t target_bl = (cur_s >= ALARM_PHASE1_END_S)
                ? max_brightness
                : (uint16_t)(((uint32_t)cur_s * max_brightness) / ALARM_PHASE1_END_S);
            if (lcd_led_duty_cycle < target_bl) {
                adjust_brightness(GPIO_LCD_LED, &lcd_led_duty_cycle, LED_SCALE, true, false);
            }
        }

        // ── Phase 2: Button LEDs (420-600s) ───────────────────────
        if (cur_s >= ALARM_PHASE1_END_S) {
            uint16_t target_bl;
            if (cur_s >= ALARM_PHASE2_END_S) {
                target_bl = max_brightness;
            } else {
                int phase2_s = cur_s - ALARM_PHASE1_END_S;
                int phase2_dur = ALARM_PHASE2_END_S - ALARM_PHASE1_END_S;
                target_bl = (uint16_t)(((uint32_t)phase2_s * max_brightness) / (uint32_t)phase2_dur);
            }
            if (button_led_duty_cycle < target_bl) {
                adjust_brightness(GPIO_BUTTON_LED, &button_led_duty_cycle, LED_SCALE, true, false);
            }
            if (pwr_led_duty_cycle < target_bl) {
                adjust_brightness(GPIO_PWR_LED, &pwr_led_duty_cycle, LED_SCALE, true, false);
            }
        }

        // ── Phase 3: Audio (600-900s) ─────────────────────────────
        if (cur_s >= ALARM_PHASE2_END_S) {
            if (!audio_open && !audio_available) {
                if (!fs_audio || !audio_path) {
                    audio_open = true;
                }
                // Try to open audio file once
                if (!audio_open && f_mount(fs_audio, pSD->pcName, 1) == FR_OK) {
                    if (alarm_find_audio_file(audio_path, ALARM_AUDIO_PATH_MAX)) {
                        is_wav = has_wav_extension(audio_path);
                        is_flac = has_flac_extension(audio_path);
                        stream = (mp3_stream_t *)malloc(sizeof(mp3_stream_t));
                        if (stream) {
                            memset(stream, 0, sizeof(mp3_stream_t));
                            FRESULT fr2 = f_open(&stream->file, audio_path, FA_READ);
                            if (fr2 == FR_OK) {
                                if (is_wav) {
                                    wav_dec = (drwav *)calloc(1, sizeof(drwav));
                                    if (wav_dec && drwav_init(wav_dec, wav_fatfs_read, wav_fatfs_seek, wav_fatfs_tell, &stream->file, NULL)) {
                                        pcm_buf = (i2s_sample_t *)ALARM_PCM_ALLOC(PCM_FRAME_COUNT * 2 * sizeof(i2s_sample_t));
                                        if (pcm_buf) {
                                            audio_available = true;
                                            audio_open = true;
                                            set_volume(0, 0);
                                            i2s_set_sample_freq(&i2s_config, wav_dec->sampleRate, false);
                                            printf("Alarm audio open: %s\n", audio_path);
                                        }
                                    }
                                } else if (is_flac) {
                                    flac_dec = drflac_open(flac_fatfs_read, flac_fatfs_seek, flac_fatfs_tell, &stream->file, NULL);
                                    if (flac_dec) {
                                        pcm_buf = (i2s_sample_t *)ALARM_PCM_ALLOC(PCM_FRAME_COUNT * 2 * sizeof(i2s_sample_t));
                                        if (pcm_buf) {
                                            audio_available = true;
                                            audio_open = true;
                                            set_volume(0, 0);
                                            i2s_set_sample_freq(&i2s_config, flac_dec->sampleRate, false);
                                            printf("Alarm audio open: %s\n", audio_path);
                                        }
                                    }
                                } else {
                                    // dr_mp3 streams straight from SD (no ring buffer).
                                    mp3_dec = (drmp3 *)calloc(1, sizeof(drmp3));
                                    if (mp3_dec && drmp3_init(mp3_dec, mp3_fatfs_read, NULL, NULL, NULL,
                                                   stream, &s_drmp3_alloc)) {
                                        mp3_dec_inited = true;
                                        pcm_buf = (i2s_sample_t *)ALARM_PCM_ALLOC(PCM_FRAME_COUNT * 2 * sizeof(i2s_sample_t));
                                        if (pcm_buf) {
                                            audio_available = true;
                                            audio_open = true;
                                            set_volume(0, 0);
                                            i2s_set_sample_freq(&i2s_config, mp3_dec->sampleRate, false);
                                            printf("Alarm audio open: %s\n", audio_path);
                                        }
                                    }
                                }
                            }
                            if (!audio_available) {
                                if (mp3_dec_inited) { drmp3_uninit(mp3_dec); mp3_dec_inited = false; }
                                if (mp3_dec) { free(mp3_dec); mp3_dec = NULL; }
                                if (wav_dec) { drwav_uninit(wav_dec); free(wav_dec); wav_dec = NULL; }
                                if (flac_dec) { drflac_close(flac_dec); flac_dec = NULL; }
                                f_close(&stream->file);
                                free(stream);
                                stream = NULL;
                            }
                        }
                    }
                    if (!audio_available) {
                        f_mount(NULL, pSD->pcName, 0);
                        if (fs_audio) { free(fs_audio); fs_audio = NULL; }
                        if (audio_path) { free(audio_path); audio_path = NULL; }
                        audio_available = false;  // mark as not available to avoid retry
                        audio_open = true;         // suppress future attempts
                        printf("Alarm: no audio file in %s\n", ALARM_AUDIO_DIR);
                    }
                }
            }

            if (audio_available && stream && pcm_buf && (mp3_dec || wav_dec || flac_dec)) {
                // SD is mounted and we're about to start streaming. Latch the
                // power hold so a switch toggle can't cut Vcc mid-f_read; the
                // top-of-loop check handles the graceful exit instead.
                if (!power_held) {
                    hold_power();
                    power_held = true;
                    // One-shot alarm-app memory snapshot (pcm_buf placement + heap).
                    printf("Alarm wake audio: pcm_buf @ %p (%s)\n", (void *)pcm_buf,
                           (((uintptr_t)pcm_buf & 0xFF000000u) == 0x20000000u) ? "SRAM" : "PSRAM");
                    print_mem_stats();
                }
                // Ramp volume over phase 3
                int phase3_s = cur_s - ALARM_PHASE2_END_S;
                int phase3_dur = ALARM_PHASE3_END_S - ALARM_PHASE2_END_S;
                if (phase3_s > phase3_dur) phase3_s = phase3_dur;
                uint8_t vol = (uint8_t)(((uint32_t)phase3_s * DAC_MAX_VOL_SPK) / (uint32_t)phase3_dur);
                if (vol != current_volume_level) {
                    current_volume_level = vol;
                    set_volume(vol, vol);
                }

                // Decode and play one buffer (~139ms at 44.1kHz)
                uint64_t frames;
                if (!is_wav && !is_flac && !mp3_dec_inited) {
                    // A previous restart attempt tore the decoder down — don't
                    // decode with a dead decoder; route back through the
                    // restart path below.
                    frames = 0;
                } else {
#if USE_I2S_32BIT
                    if (is_wav) {
                        frames = (uint64_t)drwav_read_pcm_frames_s32(wav_dec, PCM_FRAME_COUNT, (drwav_int32 *)pcm_buf);
                    } else if (is_flac) {
                        frames = (uint64_t)drflac_read_pcm_frames_s32(flac_dec, PCM_FRAME_COUNT, (drflac_int32 *)pcm_buf);
                    } else {
                        frames = (uint64_t)mp3_read_pcm_frames_s32(mp3_dec, PCM_FRAME_COUNT, (int32_t *)pcm_buf);
                    }
#else
                    if (is_wav) {
                        frames = (uint64_t)drwav_read_pcm_frames_s16(wav_dec, PCM_FRAME_COUNT, pcm_buf);
                    } else if (is_flac) {
                        frames = (uint64_t)drflac_read_pcm_frames_s16(flac_dec, PCM_FRAME_COUNT, (drflac_int16 *)pcm_buf);
                    } else {
                        frames = (uint64_t)drmp3_read_pcm_frames_s16(mp3_dec, PCM_FRAME_COUNT, pcm_buf);
                    }
#endif
                }
                if (frames == 0) {
                    // With direct blocking SD reads a 0-frame decode means true
                    // EOF (or an SD read error) for every format — restart the
                    // file from the top.
                    audio_retry++;
                    if (audio_retry > ALARM_AUDIO_MAX_RETRIES) {
                        printf("Alarm audio: giving up after %d failed restarts\n",
                               ALARM_AUDIO_MAX_RETRIES);
                        if (mp3_dec_inited) { drmp3_uninit(mp3_dec); mp3_dec_inited = false; }
                        if (mp3_dec) { free(mp3_dec); mp3_dec = NULL; }
                        if (wav_dec) { drwav_uninit(wav_dec); free(wav_dec); wav_dec = NULL; }
                        if (flac_dec) { drflac_close(flac_dec); flac_dec = NULL; }
                        f_close(&stream->file);
                        free(stream);
                        stream = NULL;
                        ALARM_PCM_FREE(pcm_buf);
                        pcm_buf = NULL;
                        f_mount(NULL, pSD->pcName, 0);
                        if (fs_audio) { free(fs_audio); fs_audio = NULL; }
                        if (audio_path) { free(audio_path); audio_path = NULL; }
                        audio_available = false;
                        audio_open = true;
                        continue;
                    }
                    if (audio_retry > 1) {
                        // The previous restart didn't produce audio, so this is
                        // an SD hiccup, not a normal loop-around. Back off to
                        // give the card time to recover (the 12s watchdog is
                        // petted at the top of every iteration).
                        printf("Alarm audio: restart retry %d/%d\n",
                               audio_retry, ALARM_AUDIO_MAX_RETRIES);
                        sleep_ms(ALARM_AUDIO_RETRY_BACKOFF_MS);
                        if (!is_wav && !is_flac &&
                            audio_retry == ALARM_AUDIO_MAX_RETRIES / 2) {
                            // Halfway through the budget: stronger reset —
                            // remount the card and reopen the file.
                            f_close(&stream->file);
                            f_mount(NULL, pSD->pcName, 0);
                            if (f_mount(fs_audio, pSD->pcName, 1) != FR_OK ||
                                f_open(&stream->file, audio_path, FA_READ) != FR_OK) {
                                printf("Alarm audio: SD remount failed\n");
                                continue;   // keep burning retries until the cap
                            }
                            printf("Alarm audio: SD remounted\n");
                        }
                    }

                    if (is_wav) {
                        drwav_seek_to_pcm_frame(wav_dec, 0);
                        continue;
                    }
                    if (is_flac) {
                        drflac_seek_to_pcm_frame(flac_dec, 0);
                        continue;
                    }
                    // MP3: rewind and re-init the decoder
                    FRESULT fr_seek = f_lseek(&stream->file, 0);
                    if (fr_seek != FR_OK) {
                        printf("Alarm audio: f_lseek failed (%d)\n", (int)fr_seek);
                        continue;   // retried (or eventually abandoned) above
                    }
                    stream->eof = false;
                    if (mp3_dec_inited) {
                        drmp3_uninit(mp3_dec);
                        mp3_dec_inited = false;
                    }
                    memset(mp3_dec, 0, sizeof(*mp3_dec));
                    if (!drmp3_init(mp3_dec, mp3_fatfs_read, NULL, NULL, NULL,
                                    stream, &s_drmp3_alloc)) {
                        printf("Alarm audio: drmp3 re-init failed\n");
                        continue;   // decoder is down; guard above routes back here
                    }
                    mp3_dec_inited = true;
                    continue;  // skip i2s write this iteration
                }
                audio_retry = 0;   // healthy decode → reset the retry budget
                uint8_t ch = is_wav ? (uint8_t)wav_dec->channels : (is_flac ? (uint8_t)flac_dec->channels : (uint8_t)mp3_dec->channels);
                mp3_zero_pcm_tail(pcm_buf, frames, PCM_FRAME_COUNT, ch);
                i2s_dma_write(&i2s_config, pcm_buf);
                // DMA write blocks ~139ms — that's our update rate during audio phase
                continue;  // skip the sleep_ms below when audio is running
            }
        }

        // Phase 4: sustain — ensure everything is at max
        if (cur_s >= ALARM_PHASE3_END_S) {
            if (lcd_led_duty_cycle < max_brightness)
                adjust_brightness(GPIO_LCD_LED, &lcd_led_duty_cycle, 1, true, false);
            if (button_led_duty_cycle < max_brightness)
                adjust_brightness(GPIO_BUTTON_LED, &button_led_duty_cycle, 1, true, false);
            if (pwr_led_duty_cycle < max_brightness)
                adjust_brightness(GPIO_PWR_LED, &pwr_led_duty_cycle, 1, true, false);
            if (audio_available && current_volume_level < DAC_MAX_VOL_SPK) {
                current_volume_level = DAC_MAX_VOL_SPK;
                set_volume(DAC_MAX_VOL_SPK, DAC_MAX_VOL_SPK);
            }
        }

        // Non-audio phases: sleep 200ms between updates
        sleep_ms(200);
    }

    // ── Power-switch shutdown path ────────────────────────────────
    // Reached when the user flips GPIO_SW_OUT off during any sunrise phase. Vcc
    // is about to drop, so don't bother freeing structs / uninit-ing decoders —
    // disarm (intentional off → don't resume), stop the watchdog, fade the DAC so
    // we don't pop, unmount the SD, let the card finish its FTL commit, drop latch.
    watchdog_disable();
    alarm_arm_clear();
    set_volume(0, 0);
    current_volume_level = 0;

#if ENABLE_SDCARD
    // The stream was read-only so there's nothing dirty to flush, but
    // unmount anyway for symmetry / future-proofing if writes ever get added.
    // EOF-retry / no-file-found paths already unmounted and cleared audio_available.
    if (audio_available) f_mount(NULL, pSD->pcName, 0);
    sd_settle_for_power_off(); // let the card finish committing before Vcc drops
#endif
    release_power();

    // Fallback if Vcc somehow didn't drop (e.g. switch bounced back on).
    sleep_ms(100);
    watchdog_reboot(0, 0, 0);
}

// ── Sleep Sound (White Noise) ─────────────────────────────────────
// Plays /alarm/whitenoise.{mp3,wav,flac} for `duration_min` minutes
// with volume driven live by the analog volume knob. Returns early
// on START press. LEDs are expected to be off before entry; this
// function does not touch them. Returns immediately if no file found.

static void alarm_play_sleep_sound(uint8_t duration_min) {
    if (duration_min == 0) return;

    FATFS *fs = (FATFS *)calloc(1, sizeof(FATFS));
    sd_card_t *pSD = sd_get_by_num(0);
    // Latched once we're streaming from SD. Declared up here so the goto
    // paths below don't skip the initializer.
    bool power_held = false;
    if (!fs || !pSD) {
        if (fs) free(fs);
        return;
    }
    if (f_mount(fs, pSD->pcName, 1) != FR_OK) {
        free(fs);
        return;
    }

    // Guard the whole sleep-sound phase: it can run up to ~30 min, and a crash/
    // fault here should become a reset the boot path resumes — not a silent hang.
    // The playback loop pets every ~139ms (i2s_dma_write cadence).
    watchdog_enable(ALARM_WDT_TIMEOUT_MS, true);

    // Probe candidate paths in priority order
    static const char *candidates[] = {
        "/alarm/whitenoise.mp3",
        "/alarm/whitenoise.wav",
        "/alarm/whitenoise.flac",
    };
    const char *audio_path = NULL;
    bool is_wav = false, is_flac = false;
    mp3_stream_t *stream = (mp3_stream_t *)calloc(1, sizeof(mp3_stream_t));
    if (!stream) goto unmount_and_return;

    for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
        if (f_open(&stream->file, candidates[i], FA_READ) == FR_OK) {
            audio_path = candidates[i];
            is_wav  = has_wav_extension(audio_path);
            is_flac = has_flac_extension(audio_path);
            break;
        }
    }
    if (!audio_path) {
        printf("Sleep sound: no /alarm/whitenoise.* file found\n");
        free(stream);
        goto unmount_and_return;
    }
    printf("Sleep sound: opening %s for %u min\n", audio_path, duration_min);

    // Init decoder
    drmp3  *mp3_dec  = NULL;
    drwav  *wav_dec  = NULL;
    drflac *flac_dec = NULL;
    bool mp3_dec_inited = false;
    i2s_sample_t *pcm_buf = NULL;
    bool ok = false;

    if (is_wav) {
        wav_dec = (drwav *)calloc(1, sizeof(drwav));
        if (wav_dec && drwav_init(wav_dec, wav_fatfs_read, wav_fatfs_seek,
                                  wav_fatfs_tell, &stream->file, NULL)) {
            pcm_buf = (i2s_sample_t *)ALARM_PCM_ALLOC(PCM_FRAME_COUNT * 2 * sizeof(i2s_sample_t));
            if (pcm_buf) {
                i2s_set_sample_freq(&i2s_config, wav_dec->sampleRate, false);
                ok = true;
            }
        }
    } else if (is_flac) {
        flac_dec = drflac_open(flac_fatfs_read, flac_fatfs_seek,
                               flac_fatfs_tell, &stream->file, NULL);
        if (flac_dec) {
            pcm_buf = (i2s_sample_t *)ALARM_PCM_ALLOC(PCM_FRAME_COUNT * 2 * sizeof(i2s_sample_t));
            if (pcm_buf) {
                i2s_set_sample_freq(&i2s_config, flac_dec->sampleRate, false);
                ok = true;
            }
        }
    } else {
        // dr_mp3 streams straight from SD (no ring buffer).
        mp3_dec = (drmp3 *)calloc(1, sizeof(drmp3));
        if (mp3_dec && drmp3_init(mp3_dec, mp3_fatfs_read, NULL, NULL, NULL,
                                   stream, &s_drmp3_alloc)) {
            mp3_dec_inited = true;
            pcm_buf = (i2s_sample_t *)ALARM_PCM_ALLOC(PCM_FRAME_COUNT * 2 * sizeof(i2s_sample_t));
            if (pcm_buf) {
                i2s_set_sample_freq(&i2s_config, mp3_dec->sampleRate, false);
                ok = true;
            }
        }
    }

    if (!ok) {
        printf("Sleep sound: decoder init failed\n");
        goto cleanup;
    }

    // One-shot alarm sleep-sound memory snapshot (pcm_buf placement + heap).
    printf("Sleep sound: pcm_buf @ %p (%s)\n", (void *)pcm_buf,
           (((uintptr_t)pcm_buf & 0xFF000000u) == 0x20000000u) ? "SRAM" : "PSRAM");
    print_mem_stats();

    // Make sure audio path is energized and start silent — read_volume() will
    // ramp to wherever the knob is sitting on the very first call.
    gpio_write(IOX_AUDIO_EN, 1);
    set_volume(0, 0);
    current_volume_level = 0;

    // SD is mounted and we're about to start streaming. Latch the power
    // hold so a switch toggle can't cut Vcc mid-f_read; the top-of-loop
    // check handles the graceful exit instead.
    hold_power();
    power_held = true;

    uint64_t start_us    = time_us_64();
    uint64_t duration_us = (uint64_t)duration_min * 60ULL * 1000000ULL;

    // Fade-out window: 60s, but never more than half the total duration so
    // short sleep sounds still play at full volume for a meaningful chunk.
    uint64_t fade_window_us = 60ULL * 1000000ULL;
    if (fade_window_us > duration_us / 2) fade_window_us = duration_us / 2;
    bool    fading = false;
    uint8_t fade_start_volume = 0;

    // Drain any stale IOX interrupt from the prior UI loop so we don't
    // falsely register a "START press" on the very first iteration.
    if (!gpio_read(GPIO_IOX_nINT)) read_io_expander_states(0);
    bool btn_start  = gpio_read(IOX_B_START);
    bool prev_start = btn_start;
    uint8_t audio_retry = 0;   // consecutive zero-frame reads (reset on healthy decode)

    while (true) {
        watchdog_update();
        minimal_battery_monitoring_cb();   // safe-shutdown if critically low (prod)

        // User flipped the power switch off during playback. We've been
        // holding power since the SD mount, so Vcc is still up — break out
        // and unmount cleanly before releasing the latch.
        if (power_held && !gpio_read(GPIO_SW_OUT)) break;

        // Time check
        uint64_t elapsed_us = time_us_64() - start_us;
        if (elapsed_us >= duration_us) break;
        uint64_t remaining_us = duration_us - elapsed_us;

        // Button check (IOX nINT asserts low on any button change)
        if (!gpio_read(GPIO_IOX_nINT)) {
            read_io_expander_states(0);
            btn_start = gpio_read(IOX_B_START);
        }
        if (!btn_start && prev_start) {
            printf("Sleep sound: aborted by START\n");
            break;
        }
        prev_start = btn_start;

        // Volume: live-tracked from knob until we enter the fade window,
        // then linearly ramped down from the captured volume to 0.
        if (remaining_us <= fade_window_us && fade_window_us > 0) {
            if (!fading) {
                fade_start_volume = (uint8_t)current_volume_level;
                fading = true;
            }
            uint8_t fade_vol = (uint8_t)(((uint64_t)fade_start_volume * remaining_us) / fade_window_us);
            if (fade_vol != current_volume_level) {
                current_volume_level = fade_vol;
                set_volume(fade_vol, fade_vol);
            }
        } else {
            read_volume();
        }

        // Decode one PCM_FRAME_COUNT chunk
        uint64_t frames;
        if (!is_wav && !is_flac && !mp3_dec_inited) {
            // A previous restart attempt tore the decoder down — don't decode
            // with a dead decoder; route back through the restart path below.
            frames = 0;
        } else {
#if USE_I2S_32BIT
            if (is_wav) {
                frames = (uint64_t)drwav_read_pcm_frames_s32(wav_dec, PCM_FRAME_COUNT, (drwav_int32 *)pcm_buf);
            } else if (is_flac) {
                frames = (uint64_t)drflac_read_pcm_frames_s32(flac_dec, PCM_FRAME_COUNT, (drflac_int32 *)pcm_buf);
            } else {
                frames = (uint64_t)mp3_read_pcm_frames_s32(mp3_dec, PCM_FRAME_COUNT, (int32_t *)pcm_buf);
            }
#else
            if (is_wav) {
                frames = (uint64_t)drwav_read_pcm_frames_s16(wav_dec, PCM_FRAME_COUNT, pcm_buf);
            } else if (is_flac) {
                frames = (uint64_t)drflac_read_pcm_frames_s16(flac_dec, PCM_FRAME_COUNT, (drflac_int16 *)pcm_buf);
            } else {
                frames = (uint64_t)drmp3_read_pcm_frames_s16(mp3_dec, PCM_FRAME_COUNT, pcm_buf);
            }
#endif
        }
        if (frames == 0) {
            // With direct blocking SD reads a 0-frame decode means true EOF (or
            // an SD read error) — restart the file, tolerating transient card
            // hiccups (same scheme as the sunrise audio, minus remount).
            audio_retry++;
            if (audio_retry > ALARM_AUDIO_MAX_RETRIES) {
                printf("Sleep sound: giving up after %d failed restarts\n",
                       ALARM_AUDIO_MAX_RETRIES);
                break;
            }
            if (audio_retry > 1) {
                printf("Sleep sound: restart retry %d/%d\n",
                       audio_retry, ALARM_AUDIO_MAX_RETRIES);
                sleep_ms(ALARM_AUDIO_RETRY_BACKOFF_MS);
            }
            if (is_wav) {
                drwav_seek_to_pcm_frame(wav_dec, 0);
                continue;
            } else if (is_flac) {
                drflac_seek_to_pcm_frame(flac_dec, 0);
                continue;
            }
            FRESULT fr_seek = f_lseek(&stream->file, 0);
            if (fr_seek != FR_OK) {
                printf("Sleep sound: f_lseek failed (%d)\n", (int)fr_seek);
                continue;   // retried (or eventually abandoned) above
            }
            stream->eof = false;
            if (mp3_dec_inited) {
                drmp3_uninit(mp3_dec);
                mp3_dec_inited = false;
            }
            memset(mp3_dec, 0, sizeof(*mp3_dec));
            if (!drmp3_init(mp3_dec, mp3_fatfs_read, NULL, NULL, NULL,
                            stream, &s_drmp3_alloc)) {
                printf("Sleep sound: MP3 re-init failed\n");
                continue;   // decoder down; guard above routes back here
            }
            mp3_dec_inited = true;
            continue;
        }
        audio_retry = 0;   // healthy decode → reset the retry budget

        uint8_t ch = is_wav  ? (uint8_t)wav_dec->channels
                   : (is_flac ? (uint8_t)flac_dec->channels
                              : (uint8_t)mp3_dec->channels);
        mp3_zero_pcm_tail(pcm_buf, frames, PCM_FRAME_COUNT, ch);
        i2s_dma_write(&i2s_config, pcm_buf);  // blocks ~139 ms — paces the loop
    }

    // Fade audio to silent before leaving so we don't pop into shutdown
    set_volume(0, 0);
    current_volume_level = 0;

cleanup:
    if (pcm_buf) ALARM_PCM_FREE(pcm_buf);
    if (mp3_dec_inited) drmp3_uninit(mp3_dec);
    if (mp3_dec)  free(mp3_dec);
    if (wav_dec)  { drwav_uninit(wav_dec); free(wav_dec); }
    if (flac_dec) drflac_close(flac_dec);
    if (stream) {
        f_close(&stream->file);
        free(stream);
    }

unmount_and_return:
    f_mount(NULL, pSD->pcName, 0);
    free(fs);

    // If the user flipped GPIO_SW_OUT off during playback, Vcc has been
    // held up by us — finish the shutdown here so the SD card gets its
    // settle window before the rail drops. Otherwise just drop the latch
    // and return to the alarm-set flow, which handles its own power-down.
    if (power_held) {
        if (!gpio_read(GPIO_SW_OUT)) {
            // Intentional switch-off during the sleep sound → disarm so we don't
            // auto-resume the alarm on the next power-up. Stop the watchdog first
            // so it can't reset us before the disarm write lands.
            watchdog_disable();
            alarm_arm_clear();
            sd_settle_for_power_off();
            release_power();
            // Fallback if Vcc somehow didn't drop (e.g. switch bounced back on).
            sleep_ms(100);
            watchdog_reboot(0, 0, 0);
        } else {
            release_power();
        }
    }
}

// ── Help Overlay ──────────────────────────────────────────────────
// SELECT from the alarm screen shows this read-only sound-file reference
// with live Loaded/Missing status (the main screen has no room for it).
// Rebuilds the whole screen; SELECT or B returns. The caller must rebuild
// the main UI afterwards (alarm_create_ui) — the labels here replace it.
static void alarm_show_help_overlay(void) {
    lv_obj_t *scr = lv_scr_act();
    lv_obj_clean(scr);
    lv_obj_set_style_bg_color(scr, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);

    lv_obj_t *lbl = lv_label_create(scr);
    lv_label_set_recolor(lbl, true);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(lbl, LCD_WIDTH - 8);
    lv_label_set_text_fmt(lbl,
        "#FFB020 SOUND FILES#\n"
        "Put audio in /alarm\n"
        "\n"
        "Sunrise: dawn.mp3\n"
        "  %s\n"
        "Sleep: whitenoise\n"
        "  %s\n"
        "Types: mp3 wav flac\n"
        "SELECT/B: Back",
        g_alarm_has_sunrise ? "#40C040 Loaded#" : "#E85050 Missing#",
        g_alarm_has_sleep   ? "#40C040 Loaded#" : "#E85050 Missing#");
    lv_obj_set_style_text_color(lbl, lv_color_hex(ALARM_COLOR_AMBER), 0);
    lv_obj_align(lbl, LV_ALIGN_TOP_LEFT, 6, 6);

    __atomic_store_n(&show_gui, true, __ATOMIC_RELEASE);

    // Seed prev-state from the live buttons so the SELECT that opened this
    // overlay (still held) can't immediately dismiss it — we exit on the next
    // fresh falling edge of SELECT or B.
    if (!gpio_read(GPIO_IOX_nINT)) read_io_expander_states(0);
    bool prev_sel = gpio_read(GPIO_B_SELECT);
    bool prev_b   = gpio_read(IOX_B_B);

    uint64_t last_tick = time_us_64();
    while (true) {
        watchdog_update();

        bool sel = prev_sel, b = prev_b;
        sel = gpio_read(GPIO_B_SELECT);           // direct GPIO, not on the IOX
        if (!gpio_read(GPIO_IOX_nINT)) {
            read_io_expander_states(0);
            b = gpio_read(IOX_B_B);
        }
        if ((!sel && prev_sel) || (!b && prev_b)) break;   // falling edge = pressed
        prev_sel = sel;
        prev_b   = b;

        uint64_t now_us = time_us_64();
        lv_tick_inc((uint32_t)((now_us - last_tick) / 1000u));
        last_tick = now_us;
        lv_timer_handler();
        sleep_ms(16);
    }
}

// ── Entry Point ───────────────────────────────────────────────────

void run_alarm_clock(void) {
    // Keep the PWR LED dark for the whole alarm session: suppress the cosmetic
    // low-battery pulse (its 40ms timer would otherwise wake the deep WFI sleep
    // 25x/sec and glow on the nightstand), and cancel any flash the boot-time
    // battery check may have already started. Critical-battery shutdown still runs.
    g_suppress_pwr_led_flash = true;
    remove_pwr_led_flash();

    // Dim the backlight (and park core1) while we read settings and build the
    // LVGL UI, so LVGL's default white screen never flashes on this dark UI.
    // set_sd_busy(false) after the first UI flush restores brightness (its
    // sleep_ms(20) lets core1 render one frame before the light returns).
    set_sd_busy(true);

    alarm_settings_t alarm = {0};
    bool loaded = alarm_load(&alarm);  // hour=0xFF if never set
    if (loaded) {
        // Restore persisted brightness preset (validate enum range)
        if (alarm.brightness_preset < ALARM_BRIGHTNESS_PRESET_COUNT) {
            g_alarm_brightness_preset = (alarm_brightness_preset_t)alarm.brightness_preset;
        }
    } else {
        // First-run defaults — alarm.hour stays 0xFF; user must still set a time
        alarm.brightness_preset   = (uint8_t)g_alarm_brightness_preset;  // MEDIUM
        alarm.sleep_sound_minutes = 30;
    }

    // Scan /alarm for the sunrise + sleep sounds (drives the inline "(no file)"
    // status and the SELECT help overlay) and seed the README into an empty
    // folder. Own mount, before LVGL takes the framebuffer.
    alarm_prepare_sd();

    // Init LVGL for UI
    alarm_lvgl_init();

    // Read current RTC time for display
    rtc_time_t rtc_now = {0};
    bool rtc_ok = mcp7940n_get_time(RTC_I2C_PORT, &rtc_now);

    alarm_field_t field = ALARM_FIELD_HOUR;

    // Working 12h values (initialise from loaded alarm or defaults)
    uint8_t disp_hour  = (alarm.hour != 0xFF) ? to_12h(alarm.hour) : 7;
    uint8_t disp_min   = (alarm.hour != 0xFF) ? alarm.minute        : 0;
    bool    disp_pm    = (alarm.hour != 0xFF) ? is_pm(alarm.hour)   : false;

    alarm_ui_t ui = alarm_create_ui(&alarm, field, rtc_ok ? &rtc_now : NULL);

    // UI is built and flushed (dark) — reveal it and restore the backlight.
    set_sd_busy(false);

    uint32_t last_rtc_refresh = 0;
    uint64_t last_lvgl_tick   = time_us_64();

    // Edge-detection state — initialise to released (active-low, so true = released)
    bool prev_left = true, prev_right = true;
    bool prev_up   = true, prev_down  = true, prev_start = true, prev_sel = true;
    // Current button state (active-low: false = pressed)
    bool btn_left = true, btn_right = true;
    bool btn_up   = true, btn_down  = true, btn_start = true, btn_sel = true;

    alarm_field_t prev_field = field;

    while (true) {
        watchdog_update();

        // Refresh RTC display every 2s
        uint32_t now_ms = to_ms_since_boot(get_absolute_time());
        if (now_ms - last_rtc_refresh >= 2000) {
            last_rtc_refresh = now_ms;
            rtc_ok = mcp7940n_get_time(RTC_I2C_PORT, &rtc_now);
            alarm_update_ui_fields(&ui, &alarm, field, rtc_ok ? &rtc_now : NULL);
        }

        // Read buttons only when IOX interrupt fires (same as sd.h)
        if (!gpio_read(GPIO_IOX_nINT)) {
            read_io_expander_states(0);
            btn_left  = gpio_read(IOX_B_LEFT);
            btn_right = gpio_read(IOX_B_RIGHT);
            btn_up    = gpio_read(IOX_B_UP);
            btn_down  = gpio_read(IOX_B_DOWN);
            btn_start = gpio_read(IOX_B_START);
        }
        btn_sel = gpio_read(GPIO_B_SELECT);   // direct GPIO, not on the IOX

        // SELECT → sound-file help overlay. It owns the screen until dismissed;
        // rebuild the main UI and re-seed edge state afterwards so the button(s)
        // that closed it (possibly still held) don't leak a spurious press.
        if (!btn_sel && prev_sel) {
            alarm_show_help_overlay();
            ui = alarm_create_ui(&alarm, field, rtc_ok ? &rtc_now : NULL);
            last_rtc_refresh = to_ms_since_boot(get_absolute_time());
            if (!gpio_read(GPIO_IOX_nINT)) read_io_expander_states(0);
            btn_left  = prev_left  = gpio_read(IOX_B_LEFT);
            btn_right = prev_right = gpio_read(IOX_B_RIGHT);
            btn_up    = prev_up    = gpio_read(IOX_B_UP);
            btn_down  = prev_down  = gpio_read(IOX_B_DOWN);
            btn_start = prev_start = gpio_read(IOX_B_START);
            btn_sel   = prev_sel   = gpio_read(GPIO_B_SELECT);
            prev_field = field;
            last_lvgl_tick = time_us_64();
            continue;
        }

        bool changed = false;

        // Edge: only act on the falling edge (just pressed)
        if (!btn_left && prev_left) {
            field = (alarm_field_t)((field + ALARM_FIELD_COUNT - 1) % ALARM_FIELD_COUNT);
            changed = true;
        } else if (!btn_right && prev_right) {
            field = (alarm_field_t)((field + 1) % ALARM_FIELD_COUNT);
            changed = true;
        } else if ((!btn_up && prev_up) || (!btn_down && prev_down)) {
            int delta = (!btn_up && prev_up) ? 1 : -1;
            // Ensure we have a valid starting point
            if (alarm.hour == 0xFF) {
                disp_hour = 7; disp_min = 0; disp_pm = false;
                alarm.hour = to_24h(disp_hour, disp_pm);
                alarm.minute = disp_min;
            }
            switch (field) {
                case ALARM_FIELD_HOUR: {
                    int h = (int)disp_hour + delta;
                    if (h < 1)  h = 12;
                    if (h > 12) h = 1;
                    disp_hour = (uint8_t)h;
                    break;
                }
                case ALARM_FIELD_MINUTE: {
                    int m = (int)disp_min + delta;
                    if (m < 0)  m = 59;
                    if (m > 59) m = 0;
                    disp_min = (uint8_t)m;
                    break;
                }
                case ALARM_FIELD_AMPM:
                    disp_pm = !disp_pm;
                    break;
                case ALARM_FIELD_BRIGHTNESS: {
                    int p = (int)g_alarm_brightness_preset + delta;
                    if (p < 0) p = ALARM_BRIGHTNESS_PRESET_COUNT - 1;
                    if (p >= ALARM_BRIGHTNESS_PRESET_COUNT) p = 0;
                    g_alarm_brightness_preset = (alarm_brightness_preset_t)p;
                    break;
                }
                case ALARM_FIELD_SLEEP_SOUND: {
                    int v = (int)alarm.sleep_sound_minutes;
                    if (delta > 0) {
                        if (v == 0)       v = 5;
                        else if (v < 60)  v += 5;
                    } else {
                        if (v <= 5)       v = 0;
                        else              v -= 5;
                    }
                    alarm.sleep_sound_minutes = (uint8_t)v;
                    break;
                }
                default: break;
            }
            alarm.magic  = ALARM_MAGIC;
            alarm.hour   = to_24h(disp_hour, disp_pm);
            alarm.minute = disp_min;
            changed = true;
        }

        if (changed) {
            alarm_update_ui_fields(&ui, &alarm, field, rtc_ok ? &rtc_now : NULL);
        }

        // Live brightness preview when brightness field is selected
        if (field == ALARM_FIELD_BRIGHTNESS && (prev_field != ALARM_FIELD_BRIGHTNESS || changed)) {
            uint16_t preview_brightness = brightness_preset_to_value(g_alarm_brightness_preset);
            lcd_led_duty_cycle = preview_brightness;
            button_led_duty_cycle = preview_brightness;
            adjust_brightness(GPIO_LCD_LED, &lcd_led_duty_cycle, 0, true, false);
            adjust_brightness(GPIO_BUTTON_LED, &button_led_duty_cycle, 0, true, false);
        }
        if (field != ALARM_FIELD_BRIGHTNESS && prev_field == ALARM_FIELD_BRIGHTNESS) {
            // Restore previous target brightness only when leaving the brightness field
            lcd_led_duty_cycle = lcd_target_brightness;
            button_led_duty_cycle = button_target_brightness;
            adjust_brightness(GPIO_LCD_LED, &lcd_led_duty_cycle, 0, true, false);
            adjust_brightness(GPIO_BUTTON_LED, &button_led_duty_cycle, 0, true, false);
        }

        if (!btn_start && prev_start && alarm.hour != 0xFF) {
            alarm.magic = ALARM_MAGIC;
            // ── Sleep screen ─────────────────────────────────────
            lv_obj_clean(lv_scr_act());
            lv_obj_t *sleep_lbl = lv_label_create(lv_scr_act());
            lv_label_set_text(sleep_lbl, "Good night,\nsleep well...\n\nzzz");
            lv_obj_set_style_text_color(sleep_lbl, lv_color_hex(ALARM_COLOR_AMBER), 0);
            lv_obj_align(sleep_lbl, LV_ALIGN_CENTER, 0, 0);
            lv_obj_set_style_bg_color(lv_scr_act(), lv_color_hex(0x000000), 0);
            __atomic_store_n(&show_gui, true, __ATOMIC_RELEASE);
            // Pump LVGL for the full 2.5s so the refresh timer (60ms period) actually fires.
            uint64_t sleep_start_us = time_us_64();
            uint64_t last_tick_us   = sleep_start_us;
            while ((time_us_64() - sleep_start_us) < 2500000ULL) {
                uint64_t now_us = time_us_64();
                lv_tick_inc((uint32_t)((now_us - last_tick_us) / 1000u));
                last_tick_us = now_us;
                lv_timer_handler();
                sleep_ms(100);
            }

            // Sync persisted-only fields from globals before write
            alarm.brightness_preset = (uint8_t)g_alarm_brightness_preset;

            // Save alarm (holds power during SD write)
            alarm_save(&alarm);

#if !ALARM_DEBUG
            // ── Sleep sound (white noise) phase ───────────────────
            // Done BEFORE peripheral shutdown so audio path stays
            // powered. LEDs go off here so it actually feels like
            // bedtime; the LCD backlight at 0 hides the framebuffer.
            lcd_led_duty_cycle = 0;
            adjust_brightness(GPIO_LCD_LED, &lcd_led_duty_cycle, 0, true, false);
            button_led_duty_cycle = 0;
            adjust_brightness(GPIO_BUTTON_LED, &button_led_duty_cycle, 0, true, false);
            pwr_led_duty_cycle = 0;
            adjust_brightness(GPIO_PWR_LED, &pwr_led_duty_cycle, 0, true, false);
            alarm_fill_screen_rgb(0, 0, 0);

            // Seed the alarm schedule from a fresh RTC read taken while the clock
            // is known-good (we were just displaying it). `armed_at` anchors a
            // monotonic deadline (see alarm_sleep_loop) so the wake no longer
            // depends on the RTC reading correctly every tick all night long.
            // mins_until_arm < 0 means the RTC was unreadable here; the sleep
            // loop then falls back to best-effort per-tick RTC polling.
            int mins_until_arm = -1;
            {
                rtc_time_t arm_now;
                if (mcp7940n_get_time_to(RTC_I2C_PORT, &arm_now, 50000u)) {
                    mins_until_arm = alarm_minutes_until(&arm_now, alarm.hour, alarm.minute);
                    // Mirror the armed alarm into battery-backed RTC SRAM so a
                    // brownout/reset overnight can be resumed on the next boot.
                    alarm_arm_persist(alarm.hour, alarm.minute,
                                      alarm_compute_target_epoch(&arm_now, alarm.hour, alarm.minute));
                }
            }
            absolute_time_t armed_at = get_absolute_time();

            // Cap the sleep sound so it can NEVER play into the dawn window. The
            // window is only checked once the sleep sound returns, so any overlap
            // would swallow the sunrise ramp and — once the alarm minute itself
            // slips past — wrap alarm_minutes_until() to ~24h and miss entirely.
            uint8_t ss_min = alarm.sleep_sound_minutes;
            if (mins_until_arm >= 0) {
                int room = mins_until_arm - ALARM_DAWN_WINDOW_MIN;
                if (room < 0) room = 0;
                if (ss_min > room) ss_min = (uint8_t)room;
            }
            if (ss_min > 0) {
                alarm_play_sleep_sound(ss_min);
            }

            // ── Peripheral shutdown (mirrors sleep_and_shutdown_peripherals) ──
#if ENABLE_ESP
            // This is the LONGEST sleep on the device (potentially all night), so
            // an ESP left powered here costs more than every other saving on this
            // path combined. Same hand-down as the game sleep, but WITHOUT
            // remembering the sink: this wakes into the sunrise, whose alarm sound
            // goes through the DAC, and handing audio back to BT would park that
            // DAC in reset -- a silent alarm.
            bt_link_suspend_ex(false);
#endif
            shutdown_lcd(true, true);
            decrease_pwr_brightness(MAX_BRIGHTNESS);
            gpio_write(IOX_AUDIO_EN, 0);
            hyper_underclock_cpu(true);
            sleep_ms(100);
            watchdog_disable();
            // NOTE: power stays HELD — alarm_sleep_loop owns it so a switch-off
            // can disarm cleanly before Vcc drops (Layer 1).

            // ── Sleep until dawn ─────────────────────────────────
            alarm_sleep_loop(alarm.hour, alarm.minute, mins_until_arm, armed_at);

            // NOTE: the resume flag stays SET through the sunrise on purpose — a
            // crash mid-sunrise should reset → resume → re-fire. It's cleared only
            // by a switch-off (sunrise teardown) or the boot stale-gate.

            // ── Wake ─────────────────────────────────────────────
            wakeup_and_start_peripherals(false);
            set_volume(0, 0);

            // LVGL state and buffers are intact from before sleep — just resume
            __atomic_store_n(&show_gui, true, __ATOMIC_RELEASE);
#endif
            // ── Sunrise ──────────────────────────────────────────
            alarm_sunrise_run(alarm.hour, alarm.minute);

            // Never returns — user powers off with switch
            while (1) tight_loop_contents();
        }

        // Save prev states for edge detection next iteration
        prev_left  = btn_left;
        prev_right = btn_right;
        prev_up    = btn_up;
        prev_down  = btn_down;
        prev_start = btn_start;
        prev_sel   = btn_sel;
        prev_field = field;

        // Drive LVGL with actual elapsed time — every iteration, regardless of input
        uint64_t now_us = time_us_64();
        uint32_t dt_ms  = (uint32_t)((now_us - last_lvgl_tick) / 1000u);
        last_lvgl_tick  = now_us;
        lv_tick_inc(dt_ms);
        lv_timer_handler();

        sleep_ms(10);  // ~100 Hz UI refresh; fast enough for snappy response
    }
}

// ── Crash/Brownout Resume ─────────────────────────────────────────
// Called once at boot, before the normal app launches. If an alarm was armed and
// we lost power UNEXPECTEDLY (a clean switch-off disarms — see Layer 1), pick up
// where we left off, gated by the wall clock (Layer 2) and an on-screen cancel
// prompt (Layer 3). Never returns if it resumes; returns (normal boot continues)
// otherwise.

// Decide what to do with an armed flag at boot, using an ABSOLUTE target epoch so
// there's no daily-wrap ambiguity. Returns -1 stale/missed (discard), 0 before
// the dawn window (sleep until it), 1 inside the window or just past (sunrise now).
static int alarm_resume_decide(const alarm_arm_state_t *s, const rtc_time_t *now,
                               int *mins_until) {
    struct tm tm_now;
    rtc_to_tm(now, &tm_now);
    time_t now_epoch = mktime(&tm_now);
    int64_t delta = (int64_t)(uint32_t)s->target_epoch - (int64_t)now_epoch;  // secs to target

    if (mins_until) *mins_until = alarm_minutes_until(now, s->hour, s->minute);

    int dawn_s  = ALARM_DAWN_WINDOW_MIN  * 60;
    int grace_s = ALARM_RESUME_GRACE_MIN * 60;

    if (delta < -grace_s) return -1;   // target passed > grace ago → missed, discard
    if (delta <= dawn_s)  return  1;   // within [−grace, dawn] → fire the sunrise now
    return 0;                          // still before the dawn window → sleep until it
}

// Brief "press any key to cancel" screen. Returns true if the user cancelled.
// Assumes alarm_lvgl_init() has already run.
static bool alarm_resume_prompt_cancelled(const alarm_arm_state_t *s) {
    lv_obj_t *scr = lv_scr_act();
    lv_obj_set_style_bg_color(scr, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_clean(scr);

    lv_obj_t *lbl = lv_label_create(scr);
    lv_label_set_text_fmt(lbl, "Resuming alarm\n%02u:%02u %s\n\nPress any key to cancel",
        to_12h(s->hour), s->minute, is_pm(s->hour) ? "PM" : "AM");
    lv_obj_set_style_text_color(lbl, lv_color_hex(ALARM_COLOR_AMBER), 0);
    lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(lbl, LV_ALIGN_CENTER, 0, 0);

    lv_tick_inc(1);
    lv_timer_handler();
    __atomic_store_n(&show_gui, true, __ATOMIC_RELEASE);

    // Backlight on so the prompt is actually visible.
    lcd_led_duty_cycle = lcd_target_brightness ? lcd_target_brightness : ALARM_MAX_BRIGHTNESS;
    adjust_brightness(GPIO_LCD_LED, &lcd_led_duty_cycle, 0, true, false);

    // Drain any stale IOX interrupt so we don't read a phantom press on entry.
    if (!gpio_read(GPIO_IOX_nINT)) read_io_expander_states(0);

    uint64_t start = time_us_64();
    uint64_t last  = start;
    while ((time_us_64() - start) < 5000000ULL) {   // 5s cancel window
        if (!gpio_read(GPIO_IOX_nINT)) {
            read_io_expander_states(0);
            if (!gpio_read(IOX_B_START) || !gpio_read(IOX_B_A) || !gpio_read(IOX_B_B) ||
                !gpio_read(IOX_B_UP)    || !gpio_read(IOX_B_DOWN) ||
                !gpio_read(IOX_B_LEFT)  || !gpio_read(IOX_B_RIGHT))
                return true;
        }
        uint64_t now_us = time_us_64();
        lv_tick_inc((uint32_t)((now_us - last) / 1000u));
        last = now_us;
        lv_timer_handler();
        sleep_ms(20);
    }
    return false;
}

void alarm_resume_if_pending(void) {
    alarm_arm_state_t s;
    if (!alarm_arm_load(&s)) return;   // nothing armed → normal boot

    rtc_time_t now;
    if (!mcp7940n_get_time_to(RTC_I2C_PORT, &now, 50000u)) {
        // RTC unreadable right now — can't gate safely. Leave the flag set and try
        // again on the next boot rather than risk a wrong-time resume.
        return;
    }

    int mins_until = 0;
    int decision = alarm_resume_decide(&s, &now, &mins_until);
    if (decision < 0) { alarm_arm_clear(); return; }   // stale/missed → discard, normal boot

    // Retry budget: bound how many times a crash/brownout can re-fire the alarm, so
    // a dying battery (or a recurring fault) can't reset-loop the device forever.
    // (Battery monitoring also catches this in production via ENABLE_BAT_MONITORING;
    // this is the always-on backstop.)
    if (s.retries >= ALARM_RESUME_MAX_RETRIES) { alarm_arm_clear(); return; }

    // Committed to resuming — keep the PWR LED dark for the session (see
    // run_alarm_clock). Done after the early-return gates so a normal boot keeps
    // its low-battery warning pulse.
    g_suppress_pwr_led_flash = true;
    remove_pwr_led_flash();

    last_used_app = APP_ALARM;

    // Bring LVGL up (also needed by the sunrise) and offer a cancel.
    alarm_lvgl_init();
    if (alarm_resume_prompt_cancelled(&s)) {
        alarm_arm_clear();
        watchdog_reboot(0, 0, 0);   // clean restart straight into a normal boot
        while (1) tight_loop_contents();
    }

    // Count this attempt BEFORE (re)entering the alarm, so a crash during it is
    // recorded and ultimately bounded by the cap above.
    alarm_arm_set_retries(&s, (uint8_t)(s.retries + 1));

#if ENABLE_SOUND
    // Alarm audio decodes PCM_FRAME_COUNT frames/chunk; the boot DMA was sized for
    // GBC — give it the larger MP3-sized buffer (mirrors main.c's alarm launch).
    i2s_resize_dma(&i2s_config, PCM_FRAME_COUNT * I2S_DMA_WORDS_PER_FRAME);
#endif

    if (decision == 0) {
        // Still before the dawn window — go back to low-power sleep until it opens.
        lcd_led_duty_cycle = 0;
        adjust_brightness(GPIO_LCD_LED, &lcd_led_duty_cycle, 0, true, false);
        button_led_duty_cycle = 0;
        adjust_brightness(GPIO_BUTTON_LED, &button_led_duty_cycle, 0, true, false);
        pwr_led_duty_cycle = 0;
        adjust_brightness(GPIO_PWR_LED, &pwr_led_duty_cycle, 0, true, false);
        alarm_fill_screen_rgb(0, 0, 0);

        absolute_time_t armed_at = get_absolute_time();
        shutdown_lcd(true, true);
        decrease_pwr_brightness(MAX_BRIGHTNESS);
        gpio_write(IOX_AUDIO_EN, 0);
        hyper_underclock_cpu(true);
        sleep_ms(100);

        // alarm_sleep_loop arms the watchdog + holds power itself.
        alarm_sleep_loop(s.hour, s.minute, mins_until, armed_at);

        wakeup_and_start_peripherals(false);
        set_volume(0, 0);
        __atomic_store_n(&show_gui, true, __ATOMIC_RELEASE);
    }
    // decision == 1 (inside the window): peripherals are up from boot; fall straight
    // through. alarm_sunrise_run arms its own watchdog + holds power.

    // NOTE: the flag stays SET through the sunrise on purpose — a crash mid-sunrise
    // should reset → resume → re-fire. It's cleared only by a switch-off (sunrise
    // teardown) or the boot stale-gate.
    __atomic_store_n(&show_gui, true, __ATOMIC_RELEASE);
    alarm_sunrise_run(s.hour, s.minute);

    // Never returns — user powers off with the switch.
    while (1) tight_loop_contents();
}

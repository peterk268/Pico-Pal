// night_profile.h — Automatic day/night brightness profiles.
//
// The device keeps two brightness presets (Display + Buttons): a DAY profile
// and a NIGHT profile. In Auto mode it switches between them based on the
// battery-backed MCP7940N wall clock (default window 19:00–07:00). The user
// can also force the night profile On (handy for tuning it during the day) or
// turn the feature Off entirely.
//
// Editing model: the *active* profile's values live in the normal duty-cycle
// globals (lcd_led_duty_cycle / button_led_duty_cycle / pwr_led_duty_cycle).
// Changing brightness therefore edits whichever profile is currently live. The
// *inactive* profile is held in g_day_brightness / g_night_brightness so we can
// swap back instantly without touching the SD card; persistence happens through
// the normal system-settings save path.
//
// Include order: AFTER leds.h (duty globals + g_day/g_night state), gpio.h
// (RTC_I2C_PORT, GPIO_*_LED), global.h (run_mode / powersave) and rtc.h
// (mcp7940n_*), and BEFORE battery.h / the menus that call into it.
#pragma once

// Per-step granularity of the smooth fade between profiles. ~25ms/step at
// 1 duty unit/step makes a typical L7->L4 (duty 26->10) transition ~0.4s.
#define NIGHT_RAMP_INTERVAL_MS 25

// ============================================================
// Schedule helpers
// ============================================================

// True when `hour` (0-23) falls inside the night window [start, end).
// Handles the common midnight-wrapping case (e.g. 19 -> 7).
static bool night_hour_in_window(uint8_t hour, uint8_t start, uint8_t end) {
    if (start == end) return false;          // zero-length window => never night
    if (start < end)  return (hour >= start && hour < end);
    return (hour >= start || hour < end);    // wraps past midnight
}

// Decide which profile *should* be active right now.
// Falls back to DAY whenever the RTC is unreadable/unset so we never strand the
// user in a dim night profile because of a dead clock.
static int night_desired_profile(void) {
    if (g_night_mode == NIGHT_MODE_OFF) return NIGHT_PROFILE_DAY;
    if (g_night_mode == NIGHT_MODE_ON)  return NIGHT_PROFILE_NIGHT;

    bool valid = false;
    if (!mcp7940n_time_is_valid(RTC_I2C_PORT, &valid) || !valid)
        return NIGHT_PROFILE_DAY;

    rtc_time_t now;
    if (!mcp7940n_get_time(RTC_I2C_PORT, &now))
        return NIGHT_PROFILE_DAY;

    return night_hour_in_window(now.hours, g_night_start_hour, g_night_end_hour)
               ? NIGHT_PROFILE_NIGHT : NIGHT_PROFILE_DAY;
}

// ============================================================
// Brightness application (live LED writes)
// ============================================================

// Buttons get suppressed entirely under extreme battery save; in that mode we
// only update the value the saver will restore to, never the live LED.
static inline bool night_buttons_suppressed(void) {
#if ENABLE_EXTREME_BATTERY_SAVE
    return (run_mode == MODE_POWERSAVE);
#else
    return false;
#endif
}

// Snapshot the live LEDs into the profile we are leaving, so a later swap back
// restores exactly what the user last had (including uncommitted edits).
static void night_snapshot_active(void) {
    uint16_t *p = (g_active_profile == NIGHT_PROFILE_NIGHT) ? g_night_brightness
                                                            : g_day_brightness;
    p[0] = lcd_led_duty_cycle;
    p[1] = night_buttons_suppressed() ? powersave_saved_button_brightness
                                      : button_led_duty_cycle;
    p[2] = pwr_led_duty_cycle;
}

// --- Non-blocking fade between profiles -----------------------------------
static repeating_timer_t g_night_ramp_timer;
static volatile bool     g_night_ramp_running = false;
static volatile uint16_t g_nr_lcd_target, g_nr_btn_target, g_nr_pwr_target;
static volatile bool     g_nr_do_buttons;

// One fade step toward target: LED_SCALE/tick, clamped to the remaining gap so we
// land exactly on target even when it isn't a multiple of LED_SCALE. Returns true
// once arrived.
static inline bool nr_step_to(uint8_t gpio, uint16_t *duty, uint16_t target) {
    if (*duty == target) return true;
    bool up = *duty < target;
    uint16_t gap = up ? (uint16_t)(target - *duty) : (uint16_t)(*duty - target);
    adjust_brightness(gpio, duty, gap < LED_SCALE ? gap : LED_SCALE, up, false);
    return (*duty == target);
}

static bool night_ramp_cb(repeating_timer_t *rt) {
    (void)rt;
    bool done = true;

    if (!nr_step_to(GPIO_LCD_LED, &lcd_led_duty_cycle, g_nr_lcd_target)) done = false;
    if (!nr_step_to(GPIO_PWR_LED, &pwr_led_duty_cycle, g_nr_pwr_target)) done = false;
    if (g_nr_do_buttons &&
        !nr_step_to(GPIO_BUTTON_LED, &button_led_duty_cycle, g_nr_btn_target)) done = false;

    if (done) {
        g_night_ramp_running = false;
        return false;  // stop the timer
    }
    return true;
}

static void night_apply_profile(const uint16_t bright[3], bool fade) {
    uint16_t lcd = bright[0];
    uint16_t btn = bright[1];
    uint16_t pwr = bright[2];
#if TIE_PWR_LED_TO_LCD
    pwr = lcd;  // power LED mirrors the LCD backlight
#endif

    // Under extreme battery save the buttons stay dark — just stash the value
    // the saver restores to, and don't drive the button LED.
    bool do_buttons = !night_buttons_suppressed();
    if (!do_buttons) powersave_saved_button_brightness = btn;

    if (!fade) {
        if (g_night_ramp_running) {
            cancel_repeating_timer(&g_night_ramp_timer);
            g_night_ramp_running = false;
        }
        lcd_led_duty_cycle = lcd;
        pwr_led_duty_cycle = pwr;
        pwm_set_chan_level(pwm_gpio_to_slice_num(GPIO_LCD_LED),
                           pwm_gpio_to_channel(GPIO_LCD_LED), lcd);
        pwm_set_chan_level(pwm_gpio_to_slice_num(GPIO_PWR_LED),
                           pwm_gpio_to_channel(GPIO_PWR_LED), pwr);
        if (do_buttons) {
            button_led_duty_cycle = btn;
            pwm_set_chan_level(pwm_gpio_to_slice_num(GPIO_BUTTON_LED),
                               pwm_gpio_to_channel(GPIO_BUTTON_LED), btn);
        }
        return;
    }

    if (g_night_ramp_running) {
        cancel_repeating_timer(&g_night_ramp_timer);
        g_night_ramp_running = false;
    }
    g_nr_lcd_target = lcd;
    g_nr_pwr_target = pwr;
    g_nr_btn_target = btn;
    g_nr_do_buttons = do_buttons;
    g_night_ramp_running = true;
    if (!add_repeating_timer_ms(NIGHT_RAMP_INTERVAL_MS, night_ramp_cb, NULL,
                                &g_night_ramp_timer)) {
        // Timer alloc failed — apply instantly so we don't get stuck.
        g_night_ramp_running = false;
        night_apply_profile(bright, false);
    }
}

// ============================================================
// Public entry points
// ============================================================

// Switch to the desired profile if it differs from the active one.
// Only acts on a *transition*, so it never fights manual brightness edits made
// between ticks. `fade` selects a smooth ramp vs. an instant set.
static void night_profile_tick(bool fade) {
    int want = night_desired_profile();
    if ((uint8_t)want == g_active_profile) return;

    night_snapshot_active();              // preserve what we are leaving
    g_active_profile = (uint8_t)want;
    const uint16_t *enter = (want == NIGHT_PROFILE_NIGHT) ? g_night_brightness
                                                          : g_day_brightness;
    night_apply_profile(enter, fade);

    // GBC warmth rides the same day<->night transition: warm-tint at night, off by
    // day. active_warmth keys the CGB palette cache, so clearing cache_valid forces
    // the warm/un-warm rebuild on the next frame.
    active_warmth = (want == NIGHT_PROFILE_NIGHT) ? night_warmth_setting : 0;
    cgb_palette_cache_valid = false;
}

// Called once at boot (after the RTC is synced, before fade_in_leds_startup):
// pick the active profile and point the startup-fade targets straight at it so
// the power-on ramp lands on the correct brightness without a double fade.
static void night_profile_init_from_clock(void) {
    int want = night_desired_profile();
    g_active_profile = (uint8_t)want;
    // Seed the live warmth so a device that boots straight into night starts warm
    // (the palette cache is built fresh after boot, so no invalidate needed here).
    active_warmth = (want == NIGHT_PROFILE_NIGHT) ? night_warmth_setting : 0;
    const uint16_t *p = (want == NIGHT_PROFILE_NIGHT) ? g_night_brightness
                                                      : g_day_brightness;
    lcd_target_brightness    = p[0];
    button_target_brightness = p[1];
#if TIE_PWR_LED_TO_LCD
    pwr_target_brightness    = p[0];
#else
    pwr_target_brightness    = p[2];
#endif
}

// ============================================================
// Menu glue (shared by in_game_menu.h and mp3_menu.h)
// ============================================================

static void ig_get_night_mode_text(char *out, size_t out_sz) {
    static const char *names[] = { "Auto", "On", "Off" };
    snprintf(out, out_sz, "%s", names[g_night_mode % NIGHT_MODE_COUNT]);
}

static void night_fmt_hour12(char *out, size_t out_sz, uint8_t hour24) {
    uint8_t h12 = hour24 % 12;
    if (h12 == 0) h12 = 12;
    snprintf(out, out_sz, "%u%s", h12, (hour24 < 12) ? "AM" : "PM");
}

static void ig_get_night_start_text(char *out, size_t out_sz) {
    night_fmt_hour12(out, out_sz, g_night_start_hour);
}
static void ig_get_night_end_text(char *out, size_t out_sz) {
    night_fmt_hour12(out, out_sz, g_night_end_hour);
}

// Changing the mode re-evaluates immediately (with a fade) so the user sees the
// effect and can tune the night profile right away (e.g. force On during day).
static void night_mode_next(void) {
    g_night_mode = (uint8_t)((g_night_mode + 1) % NIGHT_MODE_COUNT);
    night_profile_tick(true);
}
static void night_mode_prev(void) {
    g_night_mode = (uint8_t)((g_night_mode + NIGHT_MODE_COUNT - 1) % NIGHT_MODE_COUNT);
    night_profile_tick(true);
}
static void night_start_inc(void) {
    g_night_start_hour = (uint8_t)((g_night_start_hour + 1) % 24);
    night_profile_tick(true);
}
static void night_start_dec(void) {
    g_night_start_hour = (uint8_t)((g_night_start_hour + 23) % 24);
    night_profile_tick(true);
}
static void night_end_inc(void) {
    g_night_end_hour = (uint8_t)((g_night_end_hour + 1) % 24);
    night_profile_tick(true);
}
static void night_end_dec(void) {
    g_night_end_hour = (uint8_t)((g_night_end_hour + 23) % 24);
    night_profile_tick(true);
}

// Night Warmth slider: night_warmth_setting is 0..255, displayed 0..10. The warmth
// only renders while the night profile is active (it rides the night-mode shift),
// but the level is edited here in Game Settings at any time.
#define NIGHT_WARMTH_STEP 25
static void ig_get_night_warmth_text(char *out, size_t out_sz) {
    snprintf(out, out_sz, "%u",
             (unsigned)((night_warmth_setting + NIGHT_WARMTH_STEP / 2) / NIGHT_WARMTH_STEP));
}
// Reflect a warmth edit immediately when night is already active.
static void night_warmth_apply_live(void) {
    if (g_active_profile == NIGHT_PROFILE_NIGHT) {
        active_warmth = night_warmth_setting;
        cgb_palette_cache_valid = false;
    }
}
static void night_warmth_inc(void) {
    uint16_t v = (uint16_t)night_warmth_setting + NIGHT_WARMTH_STEP;
    night_warmth_setting = (v > 255) ? 255 : (uint8_t)v;
    night_warmth_apply_live();
}
static void night_warmth_dec(void) {
    night_warmth_setting = (night_warmth_setting > NIGHT_WARMTH_STEP)
                           ? (uint8_t)(night_warmth_setting - NIGHT_WARMTH_STEP) : 0;
    night_warmth_apply_live();
}

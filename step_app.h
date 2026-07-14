#ifndef STEP_APP_H
#define STEP_APP_H

// ============================================================================
// Steps — a full-screen pedometer dashboard (launcher icon after Photos).
//
// Same chrome + layout as the ROM selector: a default-padded container with a
// list-style body between the standard grey top bar ("Pico Pal" + time/battery)
// and bottom bar. The container keeps the theme's default padding on purpose —
// create_top_bar/create_bottom_bar align to that content area, so zeroing it (as
// a plain full-screen overlay does) pushes the bars off-screen.
//
// The top bar here shows time+battery SOLID — no time/steps fade — because the
// big step count is already on screen. The bottom bar shows the elapsed session
// time (a plain stopwatch from when the app opened; the label is only touched
// when the shown second changes, never per-frame). The body shows the big daily
// total up top and, below it in small, the steps taken this session.
//
// The daily total is the shared g_step_total_today the whole firmware maintains
// (step_counter.h) — main() calls step_counter_load() at boot and the HW
// pedometer keeps counting regardless of what app is open. Here we sample it a
// bit faster (~1 s) so the number feels live.
//
// Auto-sleep: after STEP_APP_IDLE_SLEEP_US of no button input the panel tears
// down and core0 light-sleeps until any button is pressed (the normal button-wake
// sleep, NOT the pocket variant — this app always auto-sleeps, independent of the
// g_pocket_detect setting). The HW pedometer keeps counting while the screen is
// dark (the rail stays up on the physical switch, [[project_power_hold]]), so a
// pocketed walk is still tallied.
//
// There is deliberately NO button exit (a stray press while walking must not drop
// you out) — the power switch is the only way out; it persists the total first.
//
// Header-only; run_step_app() is dispatched from main.c (APP_STEPS) and never
// returns. Requires (include AFTER these): sd.h (bars, launcher enum, DISP_* +
// LVGL glue), step_counter.h, imu.h, battery.h (sleep_and_shutdown_peripherals,
// wakeup_and_start_peripherals, shutdown_screen), in_game_menu.h (pressed_edge).
// ============================================================================

// Pedometer re-sample cadence in the app (faster than the global 5 s throttle so
// the big number tracks the walk). One tiny bank-switched I2C read per window.
#ifndef STEP_APP_SAMPLE_US
#define STEP_APP_SAMPLE_US    (500ULL * 1000ULL)
#endif

// Auto-sleep after this long with no button input (wakes on any button).
#ifndef STEP_APP_IDLE_SLEEP_US
#define STEP_APP_IDLE_SLEEP_US (7000ULL * 1000ULL)
#endif

// UI loop period (ms).
#ifndef STEP_APP_LOOP_MS
#define STEP_APP_LOOP_MS       33
#endif

// Format a step count with thousands separators, e.g. 12345 -> "12,345".
static void step_app_fmt_commas(char *buf, size_t bufsz, uint32_t v) {
    char tmp[16];
    int n = snprintf(tmp, sizeof(tmp), "%lu", (unsigned long)v);
    if (n < 0) { if (bufsz) buf[0] = '\0'; return; }
    int commas = (n - 1) / 3;
    int out = n + commas;
    if ((size_t)out >= bufsz) { snprintf(buf, bufsz, "%lu", (unsigned long)v); return; }
    buf[out] = '\0';
    int gi = 0;
    for (int i = n - 1, o = out - 1; i >= 0; i--) {
        buf[o--] = tmp[i];
        if (++gi == 3 && i != 0) { buf[o--] = ','; gi = 0; }
    }
}

// Format milliseconds as MM:SS, or H:MM:SS once past an hour.
static void step_app_fmt_elapsed(char *buf, size_t bufsz, uint32_t ms) {
    uint32_t s = ms / 1000u;
    uint32_t h = s / 3600u, m = (s % 3600u) / 60u, sec = s % 60u;
    if (h) snprintf(buf, bufsz, "%lu:%02lu:%02lu", (unsigned long)h, (unsigned long)m, (unsigned long)sec);
    else   snprintf(buf, bufsz, "%02lu:%02lu", (unsigned long)m, (unsigned long)sec);
}

// A trimmed-down copy of create_top_bar (sd.h) WITHOUT the time/steps fade timer:
// the big step count is already on screen, so the top bar just shows time+battery
// solid. Same grey styling + geometry so it lines up with every other screen.
static lv_obj_t *step_app_top_bar(lv_obj_t *parent, lv_obj_t **right_out) {
    lv_obj_t *top_bar = lv_obj_create(parent);
    lv_obj_set_size(top_bar, DISP_HOR_RES, 20);
    lv_obj_align(top_bar, LV_ALIGN_TOP_MID, 0, -15);
    lv_obj_set_style_bg_color(top_bar, lv_color_hex(0xE0E0E0), 0);
    lv_obj_set_style_border_width(top_bar, 1, 0);
    lv_obj_set_style_border_side(top_bar, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_color(top_bar, lv_color_hex(0x000000), 0);
    lv_obj_set_scrollbar_mode(top_bar, LV_SCROLLBAR_MODE_OFF);

    lv_color_t bar_text = lv_color_hex(0x202020);

    lv_obj_t *title = lv_label_create(top_bar);
    lv_label_set_text(title, "Pico Pal");
    lv_obj_set_style_text_font(title, &lv_font_montserrat_10, 0);
    lv_obj_set_style_text_color(title, bar_text, 0);
    lv_obj_align(title, LV_ALIGN_LEFT_MID, 5, 0);

    lv_obj_t *right = lv_label_create(top_bar);
    lv_obj_set_style_text_font(right, &lv_font_montserrat_10, 0);
    lv_obj_set_style_text_color(right, bar_text, 0);
    lv_obj_align(right, LV_ALIGN_RIGHT_MID, -5, 0);
    lv_label_set_text(right, g_status_time_str);

    if (right_out) *right_out = right;
    return top_bar;
}

// Panel/core1 torn down; core0 light-sleeps until any button is pressed, then
// everything comes back. No manual repaint needed — the framebuffer content
// survives sleep, so core1 re-scans the preserved image on wake.
//
// CRITICAL: wakeup_and_start_peripherals() relaunches core1, which asynchronously
// brings the scanvideo PIO/DMA/IRQ engine back up. lvgl_flush_cb() opens with
// scanvideo_wait_for_vblank(), so the FIRST LVGL flush after wake (issued by the
// main loop's lv_timer_handler, not here) must NOT land while that engine is still
// reinitializing — core0 touching scanvideo internals mid-reinit is an intermittent
// race that hard-faults/hangs. The settle below lets core1 finish + vblanks start
// flowing before control returns to the loop and it flushes.
static void step_app_sleep(void) {
    sleep_and_shutdown_peripherals();   // wakes on any button (normal sleep)
    wakeup_and_start_peripherals();     // relaunches core1 (scanvideo comes up async)
    sleep_ms(40);                       // let the engine settle before the loop flushes
}

// ================================================================
// Steps entry point — dispatched from main.c (APP_STEPS). Never returns.
// ================================================================
void run_step_app(void) {
    // Latch power + arm the watchdog for the whole session, like every other app:
    // the switch-off / low-battery handlers below get a software window to persist
    // the step total before Vcc drops, and a hang reboots instead of bricking.
    hold_power();
    watchdog_enable(WATCHDOG_TIMEOUT_MS, true);

    // --- LVGL bring-up (same hand-off as the ROM selector: the launcher tore
    // LVGL down before dispatching us). ---
    lv_init();

    // Reclaim RAM like the G-Meter/Music apps: free the dedicated LVGL buffers and
    // reuse the (idle — no game running) GB framebuffers as LVGL's display + draw
    // buffers. front_fb/write_fb are persistent globals set at boot and are never
    // reallocated by the sleep/wake core1 reset, and core1 only ever swaps them
    // while rendering a GB frame (never in show_gui mode), so this aliasing is safe
    // for the whole session including auto-sleep. Frees ~46 KB (lvgl_fb) + lv_buf1.
    lvgl_free_buffers();
    lvgl_fb = front_fb->data;
    lv_buf1 = (lv_color_t *)write_fb->data;

    // White out the reused display buffer so the backlight fades in over white,
    // not stale game/launcher pixels.
    for (size_t i = 0; i < (lvgl_fb_bytes / 2); i++) ((uint16_t*)lvgl_fb)[i] = 0xFFFF;

    static lv_disp_draw_buf_t draw_buf;
    lv_disp_draw_buf_init(&draw_buf, lv_buf1, NULL, DISP_HOR_RES * LV_BUF_LINES);
    lv_disp_drv_init(&disp_drv);
    disp_drv.hor_res  = DISP_HOR_RES;
    disp_drv.ver_res  = DISP_VER_RES;
    disp_drv.flush_cb = lvgl_flush_cb;
    disp_drv.draw_buf = &draw_buf;
    lv_disp_drv_register(&disp_drv);

    g_rom_selector_has_bg = false;   // standard light theme: grey bars, dark text

    // Container mirrors the ROM selector EXACTLY (keep the theme's default padding
    // so the bars land on-screen — do NOT zero pad_all/border_width here).
    lv_obj_t *cont = lv_obj_create(lv_scr_act());
    lv_obj_set_size(cont, DISP_HOR_RES, DISP_VER_RES);
    lv_obj_center(cont);
    lv_obj_set_style_bg_color(cont, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_scrollbar_mode(cont, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_bg_color(lv_scr_act(), lv_color_hex(0xFFFFFF), 0);

    // List-style body between the bars (same size/placement as the ROM list).
    lv_obj_t *body = lv_obj_create(cont);
    lv_obj_set_size(body, DISP_HOR_RES, DISP_VER_RES - 20);
    lv_obj_align(body, LV_ALIGN_TOP_MID, 0, 7);
    lv_obj_set_style_bg_color(body, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_border_width(body, 0, 0);
    lv_obj_set_scrollbar_mode(body, LV_SCROLLBAR_MODE_OFF);

    // Top bar (solid time/battery, no fade).
    lv_obj_t *status_right;
    step_app_top_bar(cont, &status_right);
    update_status_label(status_right);                 // refresh g_status_time_str
    lv_label_set_text(status_right, g_status_time_str);

    // Bottom bar repurposed to the walking stopwatch: "Elapsed" | MM:SS.
    lv_obj_t *bl, *br;
    create_bottom_bar(cont, &bl, &br);
    lv_label_set_text(bl, "Elapsed");
    lv_label_set_text(br, "00:00");

    // --- Body: big daily total, caption, then session steps in small. ---
    lv_obj_t *big = lv_label_create(body);
    lv_obj_set_style_text_font(big, &lv_font_montserrat_28, 0);
    lv_obj_set_style_text_color(big, lv_color_hex(0x101010), 0);
    lv_label_set_text(big, "0");
    lv_obj_align(big, LV_ALIGN_CENTER, 0, -14);

    lv_obj_t *cap = lv_label_create(body);
    lv_obj_set_style_text_font(cap, &lv_font_montserrat_10, 0);
    lv_obj_set_style_text_color(cap, lv_color_hex(0x909090), 0);
    lv_label_set_text(cap, "steps today");
    lv_obj_align(cap, LV_ALIGN_CENTER, 0, 10);

    lv_obj_t *sess = lv_label_create(body);
    lv_obj_set_style_text_font(sess, &lv_font_montserrat_10, 0);
    lv_obj_set_style_text_color(sess, lv_color_hex(0x00A896), 0);
    lv_label_set_text(sess, "0 this session");
    lv_obj_align(sess, LV_ALIGN_CENTER, 0, 26);

    // Reveal the UI (core1 starts scanning lvgl_fb).
    __atomic_store_n(&show_gui, true, __ATOMIC_RELEASE);
    lv_tick_inc(1); lv_timer_handler();

    // --- Runtime state ---
    uint64_t now = time_us_64();
    step_counter_sample();                       // one immediate read so today is fresh
    uint32_t today          = g_step_total_today;
    uint32_t session_start  = today;             // baseline for "this session"
    uint32_t prev_today     = today;
    uint64_t next_sample_us = now + STEP_APP_SAMPLE_US;
    uint64_t app_start_us   = now;               // elapsed-timer origin (always advances)
    uint64_t last_input_us  = now;               // last button activity (idle sleep)
    uint32_t last_shown_sec = 0xFFFFFFFFu;       // throttle elapsed-label redraw to 1/s
    char buf[24];

    // Paint the initial numbers.
    step_app_fmt_commas(buf, sizeof(buf), today);
    lv_label_set_text(big, buf);

    while (true) {
        watchdog_update();
        now = time_us_64();

        // --- Battery + top-bar clock (fires on the shared periodic flag). ---
        if (battery_task_flag) {
            battery_task_flag = false;
#if ENABLE_BAT_MONITORING
            process_bat_percent();
#endif
            update_status_label(status_right);            // refresh cached strings
            lv_label_set_text(status_right, g_status_time_str);
        }
#if ENABLE_BAT_MONITORING
        if (low_power_shutdown) {
            step_counter_sample();
            step_counter_save();
            sd_settle_for_power_off();
            release_power();
            sleep_ms(1);
            watchdog_disable();
            shutdown_screen(1500);
            shutdown_peripherals(true);
            sleep_ms(10);
        }
        while (low_power_shutdown) {
            process_bat_percent();
            sleep_ms(BATTERY_TIMER_INTERVAL_MS);
        }
#endif
        // --- Switch flipped off: persist steps, settle the card, drop the latch. ---
        if (!gpio_read(GPIO_SW_OUT)) {
            step_counter_sample();
            step_counter_save();
            sd_settle_for_power_off();
            release_power();
            sleep_ms(100);
            watchdog_reboot(0, 0, 0);   // fallback if Vcc didn't actually drop
        }

        // --- Buttons: any press just keeps the screen awake (NO exit). ---
        if (!gpio_read(GPIO_IOX_nINT)) {
            read_io_expander_states(0);
            bool any_btn = !gpio_read(IOX_B_UP) || !gpio_read(IOX_B_DOWN) ||
                           !gpio_read(IOX_B_LEFT) || !gpio_read(IOX_B_RIGHT) ||
                           !gpio_read(IOX_B_A) || !gpio_read(IOX_B_B) ||
                           !gpio_read(IOX_B_START);
            if (any_btn) last_input_us = now;
        }

        // --- Sample the pedometer on our own ~1 s cadence. ---
        if (now >= next_sample_us) {
            next_sample_us = now + STEP_APP_SAMPLE_US;
            step_counter_sample();
            today = g_step_total_today;

            // Midnight rollover (step_counter_sample zeroes the daily total): start
            // a fresh session baseline so "this session" never goes negative.
            if (today < session_start) session_start = today;

            if (today != prev_today) {
                prev_today = today;
                step_app_fmt_commas(buf, sizeof(buf), today);
                lv_label_set_text(big, buf);
                snprintf(buf, sizeof(buf), "%lu this session",
                         (unsigned long)(today - session_start));
                lv_label_set_text(sess, buf);
            }
        }

        // --- Elapsed stopwatch: total time since the app opened (always advances).
        //     Only touch the label when the shown second changes, so the bottom bar
        //     isn't redrawn every frame (that per-frame churn was the crash cause). ---
        uint32_t elapsed_s = (uint32_t)((now - app_start_us) / 1000000ULL);
        if (elapsed_s != last_shown_sec) {
            last_shown_sec = elapsed_s;
            step_app_fmt_elapsed(buf, sizeof(buf), elapsed_s * 1000u);
            lv_label_set_text(br, buf);
        }

        // --- Auto-sleep after 7 s idle; wakes on any button. ---
        if (now - last_input_us >= STEP_APP_IDLE_SLEEP_US) {
            step_app_sleep();
            // Re-arm on wake. The elapsed timer keeps counting through sleep
            // (app_start_us unchanged) so it always advances.
            now            = time_us_64();
            next_sample_us = now;                           // resample immediately on wake
            last_input_us  = now;                           // the wake press re-arms idle
        }

        lv_tick_inc(STEP_APP_LOOP_MS);
        lv_timer_handler();
        sleep_ms(STEP_APP_LOOP_MS);
    }
}

#endif /* STEP_APP_H */

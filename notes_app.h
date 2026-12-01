#ifndef NOTES_APP_H
#define NOTES_APP_H

// ============================================================================
// notes_app.h — the Notes home-screen app (APP_NOTES). docs/notes-app.md.
//
// PHASE 1 (this file so far): the launcher slot and the app shell -- the
// standard chrome (top bar with time/battery, the white list pane, the bottom
// bar), /notes created on the card, and the exits. The picker (phase 3), the
// editor (phase 4) and the keyboard (phase 5) build on it.
//
// Made of proven pieces, nothing new at the system level:
//   * session = Photos': power latched + watchdog armed for the whole app, the
//     card mounted once with sd_mount_retry(), ONE exit path for B, the power
//     switch and low battery (notes_exit, = photo_shutdown_and_reboot)
//   * RAM = the Steps / G-Meter trick: LVGL draws into the idle GB framebuffers
//   * chrome = the ROM picker's: ui_menu_list_create + create_top_bar +
//     create_bottom_bar in a default-padded container (zeroing that padding
//     pushes the bars off-screen -- see step_app.h)
//   * storage = notes_fs.h / notes_model.h, host-tested by
//     tools/notes_host/run_tests.sh
//
// Header-only; run_notes_app() is dispatched from main.c and never returns.
// Include AFTER sd.h, battery.h and in_game_menu.h (bars, power, LVGL glue).
// ============================================================================

#include "notes_fs.h"

#ifndef NOTES_LOOP_MS
#define NOTES_LOOP_MS 16
#endif

// The app's only way out: B, the power switch and a low battery all land here.
// Phase 4 saves the open note first. Then: unmount, let the card finish any
// write before Vcc can drop (sd_settle_for_power_off -- see
// project_sd_poweroff_settle), drop the latch and reboot to the home screen.
// On a switch-off, release_power() is the real power cut and the reboot only
// runs if Vcc didn't fall.
static void notes_exit(void) {
    sd_card_t *pSD = sd_get_by_num(0);
    f_unmount(pSD->pcName);
    sd_settle_for_power_off();
    release_power();
    sleep_ms(50);
    watchdog_disable();
    watchdog_reboot(0, 0, 0);
    while (1) tight_loop_contents();
}

// ================================================================
// Notes entry point -- dispatched from main.c (APP_NOTES). Never returns.
// ================================================================
void run_notes_app(void) {
    hold_power();
    watchdog_enable(WATCHDOG_TIMEOUT_MS, true);
    gpio_write(IOX_AUDIO_EN, 0);                 // no sound anywhere in the app

    // Recovering mount, same as Photos. Kept mounted for the session.
    bool mounted = sd_mount_retry("notes");
    if (mounted) notes_fs_mkdirs(NOTES_ROOT);    // cards formatted before Notes existed

    // --- LVGL bring-up: the launcher tore LVGL down before dispatching us. ---
    lv_init();
    lvgl_free_buffers();
    if (free_fb) { free(free_fb); free_fb = NULL; }
    lvgl_fb = front_fb->data;
    lv_buf1 = (lv_color_t *)write_fb->data;
    for (size_t i = 0; i < (lvgl_fb_bytes / 2); i++) ((uint16_t *)lvgl_fb)[i] = 0xFFFF;

    static lv_disp_draw_buf_t draw_buf;
    lv_disp_draw_buf_init(&draw_buf, lv_buf1, NULL, DISP_HOR_RES * LV_BUF_LINES);
    lv_disp_drv_init(&disp_drv);
    disp_drv.hor_res  = DISP_HOR_RES;
    disp_drv.ver_res  = DISP_VER_RES;
    disp_drv.flush_cb = lvgl_flush_cb;
    disp_drv.draw_buf = &draw_buf;
    lv_disp_drv_register(&disp_drv);

    g_rom_selector_has_bg = false;               // light theme: grey bars, dark text

    lv_obj_t *cont = lv_obj_create(lv_scr_act());
    lv_obj_set_size(cont, DISP_HOR_RES, DISP_VER_RES);
    lv_obj_center(cont);
    lv_obj_set_style_bg_color(cont, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_scrollbar_mode(cont, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_bg_color(lv_scr_act(), lv_color_hex(0xFFFFFF), 0);

    lv_obj_t *list = ui_menu_list_create(cont);  // the picker's pane (phase 3 fills it)
    (void)list;

    lv_obj_t *status_label;
    create_top_bar(cont, &status_label);
    update_status_label(status_label);

    lv_obj_t *hint_left, *hint_right;
    create_bottom_bar(cont, &hint_left, &hint_right);
    lv_label_set_text(hint_left, "");
    lv_label_set_text(hint_right, "");

    __atomic_store_n(&show_gui, true, __ATOMIC_RELEASE);
    lv_tick_inc(1);
    lv_timer_handler();

    // Seed B from the live pin: a press still held from the launcher is not a
    // fresh edge (project_button_handoff_gate).
    read_io_expander_states(0);
    bool prev_b = gpio_read(IOX_B_B);

    while (true) {
        watchdog_update();

        if (battery_task_flag) {
            battery_task_flag = false;
#if ENABLE_BAT_MONITORING
            process_bat_percent();
#endif
            update_status_label(status_label);   // the bar's fade timer redraws it
        }
#if ENABLE_BAT_MONITORING
        battery_dead_park();
#endif
        if (!gpio_read(GPIO_SW_OUT) || low_power_shutdown) notes_exit();

        bool b = prev_b;
        if (!gpio_read(GPIO_IOX_nINT)) {
            read_io_expander_states(0);
            b = gpio_read(IOX_B_B);
        }
        if (prev_b && !b) notes_exit();          // B: back to the home screen
        prev_b = b;

        lv_tick_inc(NOTES_LOOP_MS);
        lv_timer_handler();
        sleep_ms(NOTES_LOOP_MS);
    }
}

#endif /* NOTES_APP_H */

/*
 * esp_link_ui.h - minimal "Updating Co-Processor" boot screen shown while the
 * RP2350 flashes the ESP32 over the strap. Registered as the esp_link UI
 * callback (esp_link_set_ui_cb) from the main.c translation unit, where the
 * display/LVGL globals (gpu.h) live, so esp_link.c itself stays display-free.
 *
 * Mirrors sd_gate.h's LVGL bring-up. Only shown during an actual flash (the
 * up-to-date path fires no events). A successful flash reboots the device
 * (esp_link_reboot_device), so DONE leaves LVGL up; only FAIL tears it back
 * down so the normal boot (sd_boot_gate / launcher) resumes from a clean state.
 *
 * Include AFTER gpu.h, lvgl.h and esp_link.h (see main.c).
 */
#ifndef ESP_LINK_UI_H
#define ESP_LINK_UI_H

#include <string.h>
#include "pico/stdlib.h"
#include "hardware/watchdog.h"
#include "lvgl.h"
#include "esp_link.h"

static lv_obj_t *s_espui_body;
static lv_obj_t *s_espui_hint;
static bool s_espui_up = false;

static void esp_link_ui_flush(void) {
    lv_tick_inc(5);
    lv_refr_now(NULL);   /* synchronous - the flash blocks right after */
}

static void esp_link_ui_begin(void) {
    // The startup backlight fade (fade_in_leds_startup) hasn't run yet this early
    // in boot, so the panel is dark. Light GPIO_LCD_LED to ~half directly (this
    // also configures its PWM slice) so the update screen is actually visible.
    // The normal fade later drives it to the user's real target brightness.
    config_led(GPIO_LCD_LED, MAX_BRIGHTNESS / 2, false);

    if (lvgl_fb) memset(lvgl_fb, 0, lvgl_fb_bytes);
    lv_init();

    static lv_disp_draw_buf_t draw_buf;
    lv_disp_draw_buf_init(&draw_buf, lv_buf1, NULL, DISP_HOR_RES * LV_BUF_LINES);
    lv_disp_drv_init(&disp_drv);
    disp_drv.hor_res  = DISP_HOR_RES;
    disp_drv.ver_res  = DISP_VER_RES;
    disp_drv.flush_cb = lvgl_flush_cb;
    disp_drv.draw_buf = &draw_buf;
    lv_disp_drv_register(&disp_drv);

    lv_obj_t *cont = lv_obj_create(lv_scr_act());
    lv_obj_set_size(cont, DISP_HOR_RES, DISP_VER_RES);
    lv_obj_center(cont);
    lv_obj_set_style_bg_color(cont, lv_color_hex(0x000000), 0);
    lv_obj_set_style_border_width(cont, 0, 0);
    lv_obj_set_scrollbar_mode(cont, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_bg_color(lv_scr_act(), lv_color_hex(0x000000), 0);

    lv_obj_t *title = lv_label_create(cont);
    lv_obj_set_style_text_font(title, &lv_font_montserrat_10, 0);
    lv_obj_set_style_text_color(title, lv_color_hex(0xFFD24A), 0);
    lv_label_set_long_mode(title, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(title, DISP_HOR_RES - 16);
    lv_obj_set_style_text_align(title, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 18);
    lv_label_set_text(title, "Updating Co-Processor");

    s_espui_body = lv_label_create(cont);
    lv_obj_set_style_text_font(s_espui_body, &lv_font_montserrat_10, 0);
    lv_obj_set_style_text_color(s_espui_body, lv_color_white(), 0);
    lv_label_set_long_mode(s_espui_body, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(s_espui_body, DISP_HOR_RES - 20);
    lv_obj_set_style_text_align(s_espui_body, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s_espui_body, LV_ALIGN_CENTER, 0, 0);
    lv_label_set_text(s_espui_body, "Installing ESP32 firmware.\nDo not power off.");

    s_espui_hint = lv_label_create(cont);
    lv_obj_set_style_text_font(s_espui_hint, &lv_font_montserrat_10, 0);
    lv_obj_set_style_text_color(s_espui_hint, lv_color_hex(0x9AD0FF), 0);
    lv_label_set_long_mode(s_espui_hint, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(s_espui_hint, DISP_HOR_RES - 16);
    lv_obj_set_style_text_align(s_espui_hint, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s_espui_hint, LV_ALIGN_BOTTOM_MID, 0, -12);
    lv_label_set_text(s_espui_hint, "Please wait...");

    __atomic_store_n(&show_gui, true, __ATOMIC_RELEASE);
    s_espui_up = true;
    esp_link_ui_flush();
}

/* Matches esp_link_ui_cb_t; register via esp_link_set_ui_cb(). */
static void esp_link_ui_event(esp_link_ui_evt_t evt) {
    switch (evt) {
    case ESP_LINK_UI_BEGIN:
        esp_link_ui_begin();
        break;

    case ESP_LINK_UI_DONE:
        if (!s_espui_up) break;
        lv_label_set_text(s_espui_body, "Update complete.");
        lv_label_set_text(s_espui_hint, "Restarting...");
        esp_link_ui_flush();
        /* esp_link reboots the device right after this returns - leave LVGL up. */
        break;

    case ESP_LINK_UI_FAIL:
        if (!s_espui_up) break;
        lv_label_set_text(s_espui_body, "Update failed.");
        lv_label_set_text(s_espui_hint, "Continuing without ESP.");
        esp_link_ui_flush();
        for (int i = 0; i < 40; ++i) { sleep_ms(50); watchdog_update(); } /* ~2s */
        /* No reboot on failure: hand a clean LVGL state back to the normal boot. */
        __atomic_store_n(&show_gui, false, __ATOMIC_RELEASE);
        lv_deinit();
        s_espui_up = false;
        break;
    }
}

#endif /* ESP_LINK_UI_H */

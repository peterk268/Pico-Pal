// sd_gate.h — boot-time "SD card required" gate + format-to-FAT32 helper.
//
// The board has no card-detect line (use_card_detect=false in inc/sdcard.h), so
// card presence is inferred purely from f_mount():
//   FR_OK            -> card present and a FAT/FAT32 volume mounted   (good)
//   FR_NO_FILESYSTEM -> card present but not a recognized FAT volume  (offer format)
//   anything else    -> no card / init failure                       (insert a card)
// exFAT support was removed (Microsoft patent licensing), so exFAT cards land in
// the FR_NO_FILESYSTEM bucket and are handled by the format flow.
//
// sd_boot_gate() runs once at startup, BEFORE any app is dispatched. With a good
// card it returns immediately and draws nothing (the normal boot is untouched).
// Otherwise it blocks on a full-screen prompt until the user supplies/forms a
// usable FAT32 card, so a missing/foreign card can never crash through into an
// app (which is what produced the boot loop) or reach the home screen.
#pragma once

#if ENABLE_SDCARD

// Defined in ext/FatFs_SPI/src/glue.c — pets the watchdog from disk_write while
// f_mkfs() runs (see note there).
extern volatile bool g_sd_format_active;

typedef enum {
    SD_PROBE_OK = 0,    // card present + a FAT/FAT32 volume is mountable
    SD_PROBE_NO_CARD,   // no card, or the card failed to initialize
    SD_PROBE_NO_FS,     // card present but no valid FAT volume -> offer to format
} sd_probe_t;

// Mount-and-unmount probe. Protected like every other SD path: latch power so a
// switch-off can't yank Vcc from a mounted card, and arm the watchdog so a hung
// init reboots instead of bricking. Both are dropped before returning.
static sd_probe_t sd_probe(void) {
    sd_card_t *pSD = sd_get_by_num(0);

    hold_power();
    watchdog_enable(WATCHDOG_TIMEOUT_MS, true);

    FRESULT fr = f_mount(&pSD->fatfs, pSD->pcName, 1);
    sd_probe_t res;
    if (fr == FR_OK) {
        f_unmount(pSD->pcName);
        res = SD_PROBE_OK;
    } else if (fr == FR_NO_FILESYSTEM) {
        res = SD_PROBE_NO_FS;   // unformatted / exFAT / foreign -> formattable
    } else {
        res = SD_PROBE_NO_CARD; // FR_NOT_READY, FR_DISK_ERR, ...
    }
    printf("sd_probe: f_mount -> %s (%d) => %d\n", FRESULT_str(fr), fr, res);

    watchdog_update();
    release_power();
    watchdog_disable();
    return res;
}

// Erase the card and lay down a fresh FAT32 volume (FDISK-partitioned, the
// SD-friendly layout). Blocking; the FAT-clear loop is kept alive by the
// disk_write watchdog pet gated on g_sd_format_active. Returns true on success.
static bool sd_format_fat32(void) {
    sd_card_t *pSD = sd_get_by_num(0);

    // f_mkfs needs a work buffer >= FF_MAX_SS; a larger one writes the FAT in
    // fewer, fatter chunks. Allocated transiently (lots of free heap at boot).
    const UINT work_len = 4096;
    void *work = malloc(work_len);
    if (!work) {
        printf("sd_format_fat32: work malloc failed\n");
        return false;
    }

    MKFS_PARM opt = {
        .fmt     = FM_FAT32,   // FAT32, FDISK-partitioned (FM_SFD not set)
        .n_fat   = 1,          // one FAT (matches the rest of our card usage)
        .align   = 0,          // let FatFs align to the erase block
        .n_root  = 0,          // n/a for FAT32
        .au_size = 0,          // auto cluster size for the volume size
    };

    hold_power();
    watchdog_enable(WATCHDOG_TIMEOUT_MS, true);
    g_sd_format_active = true;   // disk_write pets the dog for the duration

    FRESULT fr = f_mkfs(pSD->pcName, &opt, work, work_len);

    g_sd_format_active = false;
    watchdog_update();
    free(work);

    if (fr != FR_OK) {
        printf("sd_format_fat32: f_mkfs -> %s (%d)\n", FRESULT_str(fr), fr);
        release_power();
        watchdog_disable();
        return false;
    }

    // Pre-create the folders the apps expect so a freshly formatted card is
    // ready to drop ROMs / songs / alarm sounds into. Best-effort; failures are
    // non-fatal. /settings is normally created on the first save, but laying it
    // down here means the very first settings write can't fail on a fresh card.
    if (f_mount(&pSD->fatfs, pSD->pcName, 1) == FR_OK) {
        // Name the volume PICOPAL so it's recognizable when plugged into a PC.
        // f_setlabel wants a "<drive>:<label>" string (pcName is "0:"); FAT
        // labels are <=11 chars, uppercase. Best-effort.
        char label[16];
        snprintf(label, sizeof(label), "%sPICOPAL", pSD->pcName);
        f_setlabel(label);
        f_mkdir("GBC");            // ROMs (the picker scans the root for *.gb*)
        f_mkdir("GBC/Saves");      // battery saves / states / screenshots
        f_mkdir(MUSIC_DIR);        // music files ("music")
        f_mkdir(ALARM_AUDIO_DIR);  // alarm / sleep sounds ("/alarm")
        alarm_write_readme_mounted();  // drop /alarm/README.txt (where sounds go)
        alarm_write_chime_mounted();   // and the built-in wake chime, /alarm/Chime.mp3
        f_mkdir(SETTINGS_DIR);     // system.bin / alarm.bin ("/settings")
        f_mkdir(NOTES_ROOT);       // Notes app .txt files ("/notes")
        f_unmount(pSD->pcName);
    }

    watchdog_update();
    release_power();
    watchdog_disable();
    printf("sd_format_fat32: done\n");
    return true;
}

// ---- gate UI ----------------------------------------------------------------

typedef enum {
    GATE_NO_CARD = 0,   // "insert a card, press A to retry"
    GATE_NO_FS,         // "not FAT32, press A to format"
    GATE_CONFIRM,       // "hold A to erase+format, B to cancel"
    GATE_FORMATTING,    // "formatting, do not power off" (transient)
    GATE_FORMAT_FAIL,   // "format failed, press A to retry"
} gate_screen_t;

#define SD_GATE_FORMAT_HOLD_MS 1200

// Apply the text for the current screen to the three labels.
static void sd_gate_render(gate_screen_t s, lv_obj_t *title, lv_obj_t *body, lv_obj_t *hint) {
    switch (s) {
    case GATE_NO_CARD:
        lv_label_set_text(title, "No SD Card");
        lv_label_set_text(body,  "Insert a FAT32 SD card holding your ROMs and music.");
        lv_label_set_text(hint,  "A: Re-check");
        break;
    case GATE_NO_FS:
        lv_label_set_text(title, "Card Not FAT32");
        lv_label_set_text(body,  "This card isn't FAT32. Format it here, then add your files.");
        lv_label_set_text(hint,  "A: Format");
        break;
    case GATE_CONFIRM:
        lv_label_set_text(title, "Erase & Format?");
        lv_label_set_text(body,  "This ERASES everything on the card.");
        lv_label_set_text(hint,  "Hold A to format  B: Cancel");
        break;
    case GATE_FORMATTING:
        lv_label_set_text(title, "Formatting SD Card");
        lv_label_set_text(body,  "Do not turn off the power.");
        lv_label_set_text(hint,  "");
        break;
    case GATE_FORMAT_FAIL:
        lv_label_set_text(title, "Format Failed");
        lv_label_set_text(body,  "Could not format the card.");
        lv_label_set_text(hint,  "A: Try again");
        break;
    }
    // Force an immediate, synchronous redraw. lv_timer_handler() only flushes
    // once LVGL's ~30ms refresh-timer period has elapsed in ticks; for a one-shot
    // screen drawn right before a long blocking call (notably "Formatting", which
    // is followed by a multi-second f_mkfs) that timer isn't due, so the previous
    // frame (e.g. the last hold countdown) would stay frozen on the panel.
    lv_refr_now(NULL);
}

// Blocks until a usable FAT32 card is present. Returns only on SD_PROBE_OK.
// Draws nothing (and costs ~one mount) on a healthy card, so the common boot is
// unaffected. Must run after the LCD/core1/LVGL buffers are up (they are by the
// time main() reaches the app dispatch).
void sd_boot_gate(void) {
    sd_probe_t st = sd_probe();
    if (st == SD_PROBE_OK) return;   // healthy card: no UI at all

    // Own an LVGL screen for the gate's lifetime. lv_deinit() before returning so
    // the app that runs next starts from a clean LVGL state.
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
    lv_obj_set_style_text_font(title, UI_FONT_10, 0);
    lv_obj_set_style_text_color(title, lv_color_hex(0xFFD24A), 0);
    lv_label_set_long_mode(title, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(title, DISP_HOR_RES - 16);
    lv_obj_set_style_text_align(title, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 14);

    lv_obj_t *body = lv_label_create(cont);
    lv_obj_set_style_text_font(body, UI_FONT_10, 0);
    lv_obj_set_style_text_color(body, lv_color_white(), 0);
    lv_label_set_long_mode(body, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(body, DISP_HOR_RES - 20);
    lv_obj_set_style_text_align(body, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(body, LV_ALIGN_CENTER, 0, 0);

    lv_obj_t *hint = lv_label_create(cont);
    lv_obj_set_style_text_font(hint, UI_FONT_10, 0);
    lv_obj_set_style_text_color(hint, lv_color_hex(0x9AD0FF), 0);
    lv_label_set_long_mode(hint, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(hint, DISP_HOR_RES - 16);
    lv_obj_set_style_text_align(hint, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, -10);

    gate_screen_t screen = (st == SD_PROBE_NO_CARD) ? GATE_NO_CARD : GATE_NO_FS;
    sd_gate_render(screen, title, body, hint);
    __atomic_store_n(&show_gui, true, __ATOMIC_RELEASE);
    lv_tick_inc(1);
    lv_timer_handler();

    // Button edge state (active-low: released = true). Seed A/B as "pressed" so a
    // button already held from the previous screen (e.g. the A that picked Games)
    // doesn't immediately register as a fresh press here.
    bool a = true, b = true;
    bool prev_a = false, prev_b = false;
    bool confirm_need_release = false;   // require A to lift before a hold counts
    uint64_t a_hold_start_us = 0;

    while (true) {
#if ENABLE_BAT_MONITORING
        if (battery_task_flag) {
            battery_task_flag = false;
            process_bat_percent();
        }
        if (low_power_shutdown) {
            g_sd_format_active = false;
            release_power();
            sleep_ms(1);
            watchdog_disable();
            shutdown_screen(1500);
            shutdown_peripherals(true);
            sleep_ms(10);
        }
        battery_dead_park();
#endif
        // Power switch flipped off: nothing is power-latched while we sit here, so
        // the hardware cut already happened; this is just a belt-and-suspenders
        // reboot in case a transient read got us here.
        if (!gpio_read(GPIO_SW_OUT)) {
            rtc_wake_drop_latch();   // an RTC wake latches the rail with the switch off
            release_power();
            sleep_ms(50);
            watchdog_reboot(0, 0, 0);
        }

        if (!gpio_read(GPIO_IOX_nINT)) {
            read_io_expander_states(0);
        }
        a = gpio_read(IOX_B_A);
        b = gpio_read(IOX_B_B);

        bool a_pressed  = (!a && prev_a);   // falling edge
        bool a_released = ( a && !prev_a);  // rising edge
        bool b_pressed  = (!b && prev_b);

        switch (screen) {
        case GATE_NO_CARD:
            if (a_pressed) {
                // Re-probe. Brief "checking" flash so the press feels responsive.
                lv_label_set_text(hint, "Checking...");
                lv_refr_now(NULL);   // show it before the (blocking) probe
                sd_probe_t r = sd_probe();
                if (r == SD_PROBE_OK) goto done;
                screen = (r == SD_PROBE_NO_CARD) ? GATE_NO_CARD : GATE_NO_FS;
                sd_gate_render(screen, title, body, hint);
            }
            break;

        case GATE_NO_FS:
            if (a_pressed) {
                screen = GATE_CONFIRM;
                confirm_need_release = true;   // don't let one long press blow through
                a_hold_start_us = 0;
                sd_gate_render(screen, title, body, hint);
            }
            break;

        case GATE_CONFIRM:
            if (b_pressed) {
                screen = GATE_NO_FS;
                sd_gate_render(screen, title, body, hint);
                break;
            }
            if (confirm_need_release) {
                if (a_released || a) confirm_need_release = false;  // A let go
                break;
            }
            if (!a) {   // A held
                if (a_hold_start_us == 0) a_hold_start_us = time_us_64();
                uint64_t held_ms = (time_us_64() - a_hold_start_us) / 1000ULL;
                if (held_ms >= SD_GATE_FORMAT_HOLD_MS) {
                    screen = GATE_FORMATTING;
                    sd_gate_render(screen, title, body, hint);
                    bool ok = sd_format_fat32();
                    if (ok && sd_probe() == SD_PROBE_OK) goto done;
                    screen = GATE_FORMAT_FAIL;
                    sd_gate_render(screen, title, body, hint);
                } else {
                    // Live "hold" feedback.
                    char buf[40];
                    snprintf(buf, sizeof(buf), "Formatting in %llums  B: Cancel",
                             (unsigned long long)(SD_GATE_FORMAT_HOLD_MS - held_ms));
                    lv_label_set_text(hint, buf);
                    lv_tick_inc(1); lv_timer_handler();
                }
            } else {
                a_hold_start_us = 0;   // released early -> reset the hold timer
            }
            break;

        case GATE_FORMAT_FAIL:
            if (a_pressed) {
                sd_probe_t r = sd_probe();
                if (r == SD_PROBE_OK) goto done;
                screen = (r == SD_PROBE_NO_CARD) ? GATE_NO_CARD : GATE_NO_FS;
                sd_gate_render(screen, title, body, hint);
            }
            break;

        case GATE_FORMATTING:
            break;   // transient; handled inline above
        }

        prev_a = a;
        prev_b = b;

        lv_tick_inc(5);
        lv_timer_handler();
        sleep_ms(5);
    }

done:
    // We only reach here after the gate showed UI and then recovered (re-check or
    // format). By now main() has ALREADY run read_system_settings() and the
    // night-profile/last_app setup against a missing card, so brightness, the
    // day/night profile, last_used_app and last_filename are all wrong — and the
    // A press that recovered would bleed into the held-button dispatch and drop
    // straight into the ROM picker instead of the home screen. The clean cure is
    // to reboot now that a usable card is present: the whole boot re-runs with the
    // card, settings load correctly, and no button state carries over. (On a
    // healthy card the gate returns early above and never gets here, so this
    // reboots at most once per recovery — not a loop.)
    lv_label_set_text(title, "Ready");
    lv_label_set_text(body,  "SD card OK. Restarting...");
    lv_label_set_text(hint,  "");
    lv_refr_now(NULL);
    printf("sd_boot_gate: card usable, rebooting for a clean boot\n");
    sleep_ms(600);   // let the user see the confirmation
    watchdog_reboot(0, 0, 0);
    while (1) tight_loop_contents();
}

#endif // ENABLE_SDCARD

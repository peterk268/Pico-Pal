#ifndef FILE_TRANSFER_H
#define FILE_TRANSFER_H

// ============================================================================
// File Transfer — put files on the SD card from a phone or laptop, over WiFi.
// (docs/wifi-file-transfer.md; launcher icon between G-Meter and Settings.)
//
// The handheld has no keyboard, so it never joins a network — it HOSTS one. The
// ESP32 raises its own WPA2 access point, this screen shows the network name and
// password, you join it from a device that DOES have a keyboard, and a web file
// manager served off the ESP lets you drag files onto the card at
// http://192.168.4.1/.
//
// Why the ESP serves the card rather than this chip relaying bytes: it is the
// side with the radio, and the SD bus lease (docs/esp-sd-handover.md) already
// lets it own the card outright. So the session is exactly one lease —
//
//   WiFi up -> unmount -> SD_TAKE(MOUNT) -> [user transfers] -> SD_GIVE
//   -> remount -> WiFi down
//
// — with the RP2350 holding no filesystem at all in between. Exactly one FatFs
// owner, always.
//
// THE SCREEN STAYS LIVE DURING THE LEASE. That looks wrong next to the original
// cart-dump plan ("draw a static screen, then stop touching SPI"), but it is
// correct here: pixels reach the panel over the DPI path that core1 scans out of
// lvgl_fb, and lvgl_flush_cb only writes into that buffer (gpu.h). Only ILI9488
// COMMAND writes go over the leased SPI bus, and this app issues none — no
// shutdown_lcd, no display_freeze, no start_lcd, for the whole session. Buttons
// and battery are on I2C and are unaffected, so the status line can be polled
// from the ESP over UART and redrawn the entire time.
//
// Header-only; run_file_transfer_app() is dispatched from main.c (APP_TRANSFER)
// and never returns — B ends the session and reboots back to the launcher, the
// same exit the Settings app uses. Include AFTER sd.h, esp_link.h and battery.h.
// ============================================================================

#if ENABLE_ESP

// Status poll cadence. Each poll is one short UART round trip to the ESP; 500 ms
// keeps "1 device connected" feeling immediate without putting UART traffic in
// the way of an upload the ESP is servicing on the same chip.
#ifndef FT_POLL_MS
#define FT_POLL_MS      500
#endif
#ifndef FT_LOOP_MS
#define FT_LOOP_MS      33
#endif

// A transfer session is long and idle by nature — the user is at their laptop,
// not holding the device — so the dog has to be wide enough to cover a stalled
// UART round trip without ever firing on a healthy wait.
#ifndef FT_WATCHDOG_MS
#define FT_WATCHDOG_MS  8000
#endif

// Session clock for the lease, sent to the ESP in SD_TAKE (0 = the ESP's own
// 8 MHz default). 16 MHz is the CEILING here, and it is set by IDF, not by the
// card or the traces:
//
//   Every transfer on that bus is full duplex (SD needs MOSI high while
//   reading), and IDF refuses a full-duplex device fast enough to need dummy
//   cycles. SCK (ESP GPIO14) is the HSPI IOMUX pin but MOSI (25) and MISO (26)
//   are not, so the bus is GPIO-matrix routed and pays 25 ns of matrix delay on
//   top of its 25 ns input_delay_ns. That works out to 4 APB clocks, and the
//   rule is 80 MHz / clk > 4 -- so 20 MHz needs a dummy cycle and is rejected,
//   and 16 MHz (80/5) is the fastest legal rate.
//
// 20 MHz was tried on hardware 2026-09-01 and PANICKED the ESP mid-take (it
// came back as an unexplained SD_TAKE timeout). bus_up() on the ESP now clamps,
// so an over-fast value here costs speed rather than the session -- but set it
// to something legal anyway. The clock rides in the take request, so changing
// it needs no ESP reflash; SD_STATUS reports actual_hz if the clamp engages.
#ifndef FT_SESSION_HZ
#define FT_SESSION_HZ   16000000
#endif

// ---------------------------------------------------------------- credentials
//
// Both are derived from the ESP's MAC rather than stored: they are then stable
// across reboots (so a phone remembers the network), unique per device, and
// need no settings-file field, no factory step and no user input on a device
// with no keyboard.
//
// The alphabet deliberately omits 0/O/1/l/I — this password gets read off a
// 160x144 screen and typed on a phone, and those four are where that goes wrong.
static const char ft_pw_alphabet[] = "abcdefghjkmnpqrstuvwxyz23456789";

static void ft_make_ssid(const uint8_t mac[6], char *out, size_t n) {
    snprintf(out, n, "PicoPal-%02X%02X", mac[4], mac[5]);
}

static void ft_make_password(const uint8_t mac[6], char *out, size_t n) {
    // FNV-1a over the whole MAC plus a fixed salt. The SSID already exposes the
    // last two MAC bytes, so a password derived from those alone would be
    // readable off the air; folding in all six keeps the other four secret.
    uint32_t h = 2166136261u;
    const uint8_t salt[] = { 'P','P','x','f','e','r' };
    for (int i = 0; i < 6; i++) { h ^= mac[i];  h *= 16777619u; }
    for (int i = 0; i < 6; i++) { h ^= salt[i]; h *= 16777619u; }

    const size_t alpha_n = sizeof(ft_pw_alphabet) - 1;
    size_t i = 0;
    // 8 characters from a 31-symbol alphabet, re-stirring the hash each step so
    // consecutive characters are not a simple function of one another.
    for (; i < 8 && i + 1 < n; i++) {
        out[i] = ft_pw_alphabet[h % alpha_n];
        h = (h / alpha_n) * 2654435761u + 0x9E3779B9u;
    }
    out[i] = '\0';
}

// Human-readable size for the counters line.
static void ft_fmt_kib(char *buf, size_t n, uint32_t kib) {
    if (kib < 1024u)            snprintf(buf, n, "%lu KB", (unsigned long)kib);
    else if (kib < 1024u * 100) snprintf(buf, n, "%.1f MB", (double)kib / 1024.0);
    else                        snprintf(buf, n, "%lu MB", (unsigned long)(kib / 1024u));
}

// ============================================================================
// File Transfer entry point — dispatched from main.c (APP_TRANSFER).
// Never returns: B (or a failure) reboots back to the launcher.
// ============================================================================
void run_file_transfer_app(void) {
    hold_power();                       // a switch flip mid-write must not cut Vcc
    watchdog_enable(FT_WATCHDOG_MS, true);
    gpio_write(IOX_AUDIO_EN, 0);        // no audio this whole app

    // --- LVGL bring-up (the launcher tore it down before dispatching us) ---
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

    g_rom_selector_has_bg = false;

    lv_obj_t *cont = lv_obj_create(lv_scr_act());
    lv_obj_set_size(cont, DISP_HOR_RES, DISP_VER_RES);
    lv_obj_center(cont);
    lv_obj_set_style_bg_color(cont, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_scrollbar_mode(cont, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_bg_color(lv_scr_act(), lv_color_hex(0xFFFFFF), 0);

    lv_obj_t *body = lv_obj_create(cont);
    lv_obj_set_size(body, DISP_HOR_RES, DISP_VER_RES - 20);
    lv_obj_align(body, LV_ALIGN_TOP_MID, 0, 7);
    lv_obj_set_style_bg_color(body, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_border_width(body, 0, 0);
    lv_obj_set_scrollbar_mode(body, LV_SCROLLBAR_MODE_OFF);

    lv_obj_t *status_right;
    lv_obj_t *top_bar = create_top_bar(cont, &status_right);
    (void)top_bar;

    lv_obj_t *bl, *br;
    create_bottom_bar(cont, &bl, &br);
    lv_label_set_text(bl, "B: Finish");
    lv_label_set_text(br, "");

    // --- Body rows. Laid out once; only the text changes afterwards. ---
    #define FT_ROW(var, y, font, colour)                                      \
        lv_obj_t *var = lv_label_create(body);                                \
        lv_obj_set_style_text_font(var, font, 0);                             \
        lv_obj_set_style_text_color(var, lv_color_hex(colour), 0);            \
        lv_label_set_long_mode(var, LV_LABEL_LONG_DOT);                       \
        lv_obj_set_width(var, DISP_HOR_RES - 8);                              \
        lv_obj_set_style_text_align(var, LV_TEXT_ALIGN_CENTER, 0);            \
        lv_obj_align(var, LV_ALIGN_TOP_MID, 0, y);                            \
        lv_label_set_text(var, "")

    FT_ROW(l_head,  2,  &lv_font_montserrat_10, 0x101010);
    FT_ROW(l_ssid,  22, &lv_font_montserrat_10, 0x1565C0);
    FT_ROW(l_pass,  36, &lv_font_montserrat_10, 0x1565C0);
    FT_ROW(l_url,   54, &lv_font_montserrat_10, 0x101010);
    FT_ROW(l_stat,  76, &lv_font_montserrat_10, 0x00796B);
    FT_ROW(l_count, 90, &lv_font_montserrat_10, 0x909090);
    #undef FT_ROW

    lv_label_set_text(l_head, "Starting Wi-Fi...");
    __atomic_store_n(&show_gui, true, __ATOMIC_RELEASE);
    lv_tick_inc(1); lv_timer_handler();

    char ssid[33] = "", pass[16] = "", buf[48];
    bool leased = false, wifi_up = false, unmounted = false;
    // Why this is not just an lv_label_set_text at each failure site: the
    // finish: path below overwrites l_stat with "Finishing...", and then only
    // rewrites it in the leased case -- so a failure BEFORE the lease left its
    // real message erased and the user staring at "Finishing..." forever. Hold
    // the reason here and put it back at the end.
    const char *fail_msg = NULL;
    sd_card_t *pSD = sd_get_by_num(0);

    // --- Power the ESP first. THIS IS NOT OPTIONAL ---
    //
    // The ESP is powered ON only while it has a job (audio.h: "the radio is the
    // single largest consumer on the board"), so at the home screen it is
    // usually OFF -- the launcher log says so outright: "[bt] release: ESP off".
    // Every UART call into an unpowered ESP costs a full timeout and then looks
    // exactly like a dead co-processor, which is what this screen used to report.
    //
    // The blocking variant is right here: unlike the BT connect job, which waits
    // out the cold boot asynchronously, we have nothing to do until the ESP can
    // answer. It is a no-op when the ESP is already up (music playing over BT).
    //
    // No matching power-down at the end: this app always exits through
    // watchdog_reboot(), and IOX_ESP_EN returns to its default on the way up.
    bt_esp_power_up_blocking();

    // --- Credentials, from the ESP's own MAC ---
    esp_link_info_t info;
    bool have_info = false;
    // The power-up settle covers the ESP app booting far enough to answer UART;
    // a couple of retries cover the edge of that window rather than failing the
    // whole app on one unlucky first packet.
    for (int attempt = 0; attempt < 3 && !have_info; attempt++) {
        have_info = esp_link_get_info(&info);
        if (!have_info) {
            for (int i = 0; i < 4; i++) { sleep_ms(50); watchdog_update(); }
        }
    }
    if (!have_info) {
        lv_label_set_text(l_head, "Co-processor not responding");
        lv_label_set_text(l_stat, "Press B to go back");
        goto wait_exit;
    }
    ft_make_ssid(info.mac, ssid, sizeof(ssid));
    ft_make_password(info.mac, pass, sizeof(pass));

    // --- 1. Radio up. This also stops Bluetooth on the ESP (the two stacks
    //        cannot share its RAM), so it takes a couple of seconds. ---
    if (!esp_link_xfer_wifi_start(ssid, pass, 6)) {
        lv_label_set_text(l_head, "Could not start Wi-Fi");
        lv_label_set_text(l_stat, "Press B to go back");
        goto wait_exit;
    }
    wifi_up = true;

    // XFER_WIFI_START ACKing is not the same as an AP on the air, and the gap
    // between them is exactly where a reset on the ESP hides: it answers the
    // command, restarts, and comes back with no AP and a virgin state -- which
    // then shows up as an unexplained SD_TAKE timeout several seconds later,
    // pointing at the wrong subsystem entirely. One poll here separates
    // "the radio did not come up" from "the handover failed", and free_heap is
    // the number that says which (WiFi and BT are tight together on that chip).
    {
        esp_link_xfer_status_t xs0;
        if (!esp_link_xfer_get_status(&xs0)) {
            printf("[file_transfer] AP check: no status reply after wifi start\n");
            fail_msg = "Wi-Fi did not come up";
            lv_label_set_text(l_head, "Co-processor stopped responding");
            goto finish;
        }
        printf("[file_transfer] AP up=%u http=%u free_heap=%lu\n",
               xs0.ap_up, xs0.http_up, (unsigned long)xs0.free_heap);
        if (!xs0.ap_up) {
            fail_msg = "Wi-Fi did not come up";
            lv_label_set_text(l_head, "Wi-Fi did not come up");
            goto finish;
        }
    }

    snprintf(buf, sizeof(buf), "Wi-Fi: %s", ssid);
    lv_label_set_text(l_ssid, buf);
    snprintf(buf, sizeof(buf), "Password: %s", pass);
    lv_label_set_text(l_pass, buf);
    lv_label_set_text(l_url, "http://" ESP_LINK_AP_IP);
    lv_label_set_text(l_head, "File Transfer");
    lv_label_set_text(l_stat, "Handing over the card...");
    lv_tick_inc(1); lv_timer_handler();

    // --- 2. Hand the card over. Our FatFs must be gone BEFORE the ESP mounts:
    //        two filesystems over one card is silent corruption. ---
    if (!sd_mount_retry("file_transfer")) {
        fail_msg = "SD card not readable";
        goto finish;
    }
    f_unmount(pSD->pcName);
    unmounted = true;

    if (!esp_link_sd_take_mode(ESP_LINK_SD_MODE_MOUNT, FT_SESSION_HZ)) {
        // Post-recovery view. esp_link_sd_take_mode() already dumped the state
        // as of the timeout itself, before its recovery give reset it to IDLE.
        printf("[file_transfer] --- lease state after recovery ---\n");
        esp_link_dump_sd_status();      // serial only; the screen stays readable
        // A take that fails with the ESP's SD stage flags ALL CLEAR did not
        // fail on the card -- it never ran a single SPI cycle, so the session
        // clock and the bus wiring are not on trial. The two things that
        // actually produce that are a reset on the ESP (its state is virgin
        // because the chip is) and a command that never arrived. Read the reset
        // reason back; it separates them in one line.
        // NOTE on reading reset=: this app power-cycles the ESP itself
        // (bt_esp_power_up_blocking), so "power-on" is the HONEST answer for a
        // healthy run and does NOT rule out a second reset of the same kind.
        // PANIC / BROWNOUT / any WDT is conclusive on its own; for the rest,
        // ap_up is the discriminator. It was verified 1 a few seconds ago, and
        // only a restart of the chip can take it back to 0.
        esp_link_info_t post;
        if (esp_link_get_info(&post)) {
            printf("[file_transfer] ESP after failed take: fw=%u.%u reset=%s\n",
                   post.fw_major, post.fw_minor,
                   esp_link_reset_reason_name(post.reset_reason));
        } else {
            printf("[file_transfer] ESP after failed take: not answering at all\n");
        }
        esp_link_xfer_status_t xs1;
        if (esp_link_xfer_get_status(&xs1)) {
            printf("[file_transfer] ESP after failed take: ap_up=%u http=%u "
                   "free_heap=%lu%s\n",
                   xs1.ap_up, xs1.http_up, (unsigned long)xs1.free_heap,
                   xs1.ap_up ? "" : "  <-- AP WAS UP AND IS NOW GONE: the ESP reset");
        }
        fail_msg = "Could not hand over the card";
        goto finish;
    }
    leased = true;
    lv_label_set_text(l_stat, "Ready - join the Wi-Fi");

    // --- 3. Session loop. No SPI, no filesystem, no LCD commands on this side:
    //        just I2C (buttons, battery) and UART (status). ---
    {
        uint64_t now = time_us_64();
        uint64_t next_poll_us = now;
        uint8_t  last_stations = 0xFF;
        uint32_t last_files = 0xFFFFFFFFu, last_kib = 0xFFFFFFFFu;
        bool prev_b = false;

        while (true) {
            watchdog_update();
            now = time_us_64();

            if (battery_task_flag) {
                battery_task_flag = false;
#if ENABLE_BAT_MONITORING
                process_bat_percent();
#endif
                update_status_label(status_right);
                lv_label_set_text(status_right, g_status_time_str);
            }

#if ENABLE_BAT_MONITORING
            // A dying battery mid-transfer: end the lease cleanly FIRST so the
            // ESP flushes its filesystem, then shut down the normal way. Losing
            // power with the ESP's FAT cache dirty is the one genuinely
            // destructive failure this app has.
            if (low_power_shutdown) {
                lv_label_set_text(l_stat, "Battery low - finishing");
                lv_tick_inc(1); lv_timer_handler();
                goto finish;
            }
#endif
            // Switch flipped off: same reasoning, and the lease teardown has to
            // happen while there is still power to do it in.
            if (!gpio_read(GPIO_SW_OUT)) {
                goto finish;
            }

            // B = finish. Edge-triggered: a held button must not re-fire.
            if (!gpio_read(GPIO_IOX_nINT)) {
                read_io_expander_states(0);
                bool b_now = !gpio_read(IOX_B_B);
                if (b_now && !prev_b) goto finish;
                prev_b = b_now;
            }

            // --- Poll the ESP for session state ---
            if (now >= next_poll_us) {
                next_poll_us = now + (uint64_t)FT_POLL_MS * 1000ULL;
                esp_link_xfer_status_t xs;
                if (esp_link_xfer_get_status(&xs)) {
                    if (xs.stations != last_stations) {
                        last_stations = xs.stations;
                        if (xs.stations == 0) {
                            lv_label_set_text(l_stat, "Ready - join the Wi-Fi");
                        } else {
                            snprintf(buf, sizeof(buf), "%u device%s connected",
                                     xs.stations, xs.stations == 1 ? "" : "s");
                            lv_label_set_text(l_stat, buf);
                        }
                    }
                    const uint32_t files = xs.files_up + xs.files_down;
                    const uint32_t kib   = xs.kib_up + xs.kib_down;
                    if (files != last_files || kib != last_kib) {
                        last_files = files;
                        last_kib   = kib;
                        if (files == 0) {
                            lv_label_set_text(l_count, "");
                        } else {
                            char sz[16];
                            ft_fmt_kib(sz, sizeof(sz), kib);
                            snprintf(buf, sizeof(buf), "%lu file%s - %s",
                                     (unsigned long)files, files == 1 ? "" : "s", sz);
                            lv_label_set_text(l_count, buf);
                        }
                    }
                }
            }

            lv_tick_inc(FT_LOOP_MS);
            lv_timer_handler();
            sleep_ms(FT_LOOP_MS);
        }
    }

finish:
    lv_label_set_text(l_stat, "Finishing...");
    lv_label_set_text(bl, "");
    lv_tick_inc(1); lv_timer_handler();

    if (leased) {
        // GIVE stops the web server first (so no upload is half-written), then
        // flushes and unmounts the ESP's filesystem, then drops the bus.
        if (!esp_link_sd_give()) {
            printf("[file_transfer] give did not ACK cleanly (bus reclaimed anyway)\n");
        }
    }
    // Remount whenever we unmounted -- including the case where the take FAILED
    // after our filesystem was already gone. Leaving the card unmounted there
    // would strand it until the next boot for no reason.
    if (unmounted) {
        // The ESP may have run CMD0 on this card, so redo our own full bring-up
        // rather than trusting the driver's cached state.
        sd_mark_uninitialized(pSD);
        if (!sd_mount_retry("file_transfer-reclaim")) {
            lv_label_set_text(l_stat, "SD card did not come back");
        }
    }
    if (wifi_up) {
        // Also restarts Bluetooth on the ESP, so it is not instant.
        esp_link_xfer_wifi_stop();
    }

    if (leased) {
        lv_label_set_text(l_head, "Transfer complete");
        lv_label_set_text(l_ssid, "");
        lv_label_set_text(l_pass, "");
        lv_label_set_text(l_url, "");
        lv_label_set_text(l_stat, "Wi-Fi off. Card is back.");
    } else {
        // Never leased: say why, not "Finishing...". The serial log carries the
        // detail; this line just has to stop the screen from lying.
        lv_label_set_text(l_ssid, "");
        lv_label_set_text(l_pass, "");
        lv_label_set_text(l_url, "");
        lv_label_set_text(l_stat, fail_msg ? fail_msg : "Nothing to transfer");
    }

wait_exit:
    // Sit on the result until B, then reboot into the launcher — the same exit
    // the Settings app uses (the launcher is only reachable through a fresh boot).
    lv_label_set_text(bl, "B: Back");
    lv_tick_inc(1); lv_timer_handler();
    {
        // Seed from what B is doing RIGHT NOW rather than assuming. Arriving
        // here by pressing B leaves it held, and a press edge seeded false would
        // fire instantly and skip the result screen; arriving from a failure
        // leaves it released, and a seed of "held" would swallow the user's
        // first press. Reading the pin answers both.
        read_io_expander_states(0);
        bool prev_b = !gpio_read(IOX_B_B);
        while (true) {
            watchdog_update();
            if (!gpio_read(GPIO_SW_OUT)) {
                sd_settle_for_power_off();
                release_power();
                sleep_ms(100);
                watchdog_reboot(0, 0, 0);
            }
            if (!gpio_read(GPIO_IOX_nINT)) {
                read_io_expander_states(0);
                bool b_now = !gpio_read(IOX_B_B);
                if (b_now && !prev_b) break;
                prev_b = b_now;
            }
            lv_tick_inc(FT_LOOP_MS);
            lv_timer_handler();
            sleep_ms(FT_LOOP_MS);
        }
    }

    sd_settle_for_power_off();
    watchdog_reboot(0, 0, 0);
    while (1) tight_loop_contents();
}

#endif /* ENABLE_ESP */
#endif /* FILE_TRANSFER_H */

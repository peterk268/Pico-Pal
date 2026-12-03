// settings_app.h — Home-screen Settings app (launcher icon after G-Meter).
//
// A small hub built from the SAME shared menu engine as the in-game and
// now-playing menus (ig_menu_item_t + draw_options_list + the top/bottom bars):
//
//   Display / Buttons            brightness bars (edit the live day/night profile)
//   Night ->                     Night Mode / Start / End / Warmth (shared with the
//                                in-game menu's Night page: night_build_menu_items)
//   Gestures ->                  Smart Sleep / Twist to Menu
//   More Options ->              Idle Check-In, Startup Chime (lives ONLY here),
//                                Display Offset, Game Clock Sync, Reset Wallpaper
//   Hide Apps ->                 per-app home-screen visibility toggles
//   Archive ->                   move games / songs to an Archive folder and back (archive.h)
//   Bluetooth ->                 the BT sink/pairing screen (ENABLE_ESP only)
//   Time & Battery ->            opens the existing RTC + battery screen
//   Game Settings ->             the in-game menu's persistent prefs (MENU_SCOPE_PREFS)
//   Music Settings ->            the now-playing menu's audio prefs (MENU_SCOPE_PREFS)
//   Hotkeys ->                   read-only button-combo reference (Games/Music/G-Meter)
//
// B saves everything (system.bin + mp3.bin) and reboots via the watchdog.
//
// The two "-> Settings" sub-screens pull their rows from ig_build_menu_items() /
// mp3_build_menu_items(), so editing a row in those menus updates it here too.
// No game/track is running here, so the builders' PREFS scope hides every
// live-only action and the setters fall back to value-only edits (guarded by
// emu_active / is_mp3_app); the values persist and apply on the next launch.
//
// Include order: AFTER sd.h (bars, run_settings_screen, launcher enum, system
// settings save), in_game_menu.h + mp3_menu.h (shared model + builders) and
// mp3.h (load/save_mp3_audio_settings).
#pragma once

#define SETTINGS_APP_ACCENT 0xB0B0B0   // row selection highlight (light neutral grey)
// Selected-field highlight for the Time & Battery screen when opened from the
// hub. A muted slate blue-grey: it pops against the near-black field text via a
// cool tint (a plain grey blended in too much) while staying calm next to the
// hub's grey, and distinct from the vivid now-playing blue (0x0094E1).
#define SETTINGS_TB_ACCENT  0x4F7CAC
#define SETTINGS_HUB_MAX    12   // hub rows, ENABLE_ESP build
#define SETTINGS_PAGE_MAX   5    // largest hub sub-page (More Options, with the chime)

// archive.h is included after this file (it runs on run_prefs_submenu below).
static void run_archive_hub(lv_obj_t *list, lv_obj_t *hint_left, lv_obj_t *hint_right);

// --- Display Offset: vertical top padding. render_loop() reads g_top_padding
//     every frame, so adjusting this shifts the whole image (UI + game) down
//     live; it persists to system.bin on save. ---
static void settings_get_disp_offset_text(char *out, size_t out_sz) {
    snprintf(out, out_sz, "%u", (unsigned)g_top_padding);
}
#define DISP_OFFSET_STEP 2
static void settings_disp_offset_inc(void) {
    g_top_padding = (g_top_padding + DISP_OFFSET_STEP > TOP_PADDING_MAX)
                  ? TOP_PADDING_MAX : g_top_padding + DISP_OFFSET_STEP;
}
static void settings_disp_offset_dec(void) {
    g_top_padding = (g_top_padding < DISP_OFFSET_STEP)
                  ? 0 : g_top_padding - DISP_OFFSET_STEP;
}

// --- Startup Chime: the power-on tones the launcher fires with the homescreen
//     reveal. Deliberately a SETTINGS-ONLY row (no in-game / now-playing twin,
//     unlike Idle Check-In or Pocket Detect): it can only ever be heard at boot,
//     so the hub is the one place it makes sense. Value-only, like every other
//     toggle here -- it takes effect on the next boot, and persists through the
//     hub's own save (system.bin idle_flags). ---
#if ENABLE_SOUND && ENABLE_STARTUP_SOUND
static void settings_get_startup_chime_text(char *out, size_t out_sz) {
    snprintf(out, out_sz, "%s", g_startup_chime ? "ON" : "OFF");
}
static void settings_toggle_startup_chime(void) {
    g_startup_chime = !g_startup_chime;
}
#endif

// --- Game Clock Sync: keep a Gen 2 Pokemon game's in-game clock on the system
//     clock (gen2_clock.h). Hub-only, like the chime: it is not per-game, and a
//     row in the in-game menu read as "you must press this whenever the clock
//     changes", which is the opposite of what it does. Turn it OFF to run a game
//     on a deliberately different time to the real world. ---
static void settings_get_gen2_clock_text(char *out, size_t out_sz) {
    snprintf(out, out_sz, "%s", g_gen2_auto_clock ? "ON" : "OFF");
}
static void settings_toggle_gen2_clock(void) {
    g_gen2_auto_clock = !g_gen2_auto_clock;
}

// --- Reset Wallpaper: delete BOTH of the user's wallpapers (the day and night
//     pictures the Photo Viewer's "Set as Wallpaper" writes) so the launcher
//     falls back to the built-in default wallpaper on the next boot. SD-protected
//     like every other card access here: the settings loop runs power-unlatched
//     with the watchdog off, so we latch + arm around the mount/unlink ourselves. ---
static void settings_reset_wallpaper(void) {
    hold_power();
    watchdog_enable(WATCHDOG_TIMEOUT_MS, true);
    sd_card_t *pSD = sd_get_by_num(0);
    if (f_mount(&pSD->fatfs, pSD->pcName, 1) == FR_OK) {
        f_unlink(LAUNCHER_BG_PATH);         // FR_NO_FILE is fine (nothing to clear)
        f_unlink(LAUNCHER_BG_NIGHT_PATH);
        f_unlink(LAUNCHER_BG_JPG_PATH);     // either slot may hold a JPEG photo
        f_unlink(LAUNCHER_BG_NIGHT_JPG_PATH);
        f_unlink(LAUNCHER_BG_CACHE_PATH);   // ...and the pre-scaled cache both use
        f_unlink(LAUNCHER_BG_NIGHT_CACHE_PATH);
        f_unmount(pSD->pcName);
    }
    watchdog_update();
    release_power();
    watchdog_disable();
}

// Bottom-bar left hint for the current row (right hint is set by the caller).
static void settings_set_left_hint(const ig_menu_item_t *it, lv_obj_t *hint_left) {
    switch (it->type) {
        case IG_ITEM_ACTION: lv_label_set_text(hint_left, "A: Select"); break;
        case IG_ITEM_TOGGLE: lv_label_set_text(hint_left, "A: Toggle"); break;
        case IG_ITEM_SLIDER: /* fall-through */
        case IG_ITEM_VALUE:  lv_label_set_text(hint_left, "L/R: -/+"); break;
        default:             lv_label_set_text(hint_left, ""); break;
    }
}

// Wait for B to be released so the parent menu doesn't see the same hold as its
// own B press. Bails immediately on power-off so we never wedge here.
static void settings_drain_b_release(void) {
    do {
        read_io_expander_states(0);
        watchdog_update();
        sleep_ms(5);
    } while (!gpio_read(IOX_B_B) && gpio_read(GPIO_SW_OUT) && !low_power_shutdown);
}

// ================================================================
// Generic persistent-prefs sub-screen.
// Draws `items` into the caller's existing `list`, runs an input loop
// (Up/Down navigate, Left/Right adjust, A activates, B returns), then leaves —
// the caller restores its own list/hints. No LVGL init/teardown; it shares the
// live screen exactly like run_settings_screen().
// ================================================================
static void run_prefs_submenu(lv_obj_t *list, lv_obj_t *hint_left, lv_obj_t *hint_right,
                              ig_menu_item_t *items, int count, uint32_t accent) {
    if (count <= 0) return;

    int sel = 0, page = 0;
    draw_options_list(list, items, count, sel, page, accent);
    settings_set_left_hint(&items[sel], hint_left);
    lv_label_set_text(hint_right, "B: Back");

    bool up=1, down=1, left=1, right=1, a=1, b=1;
    bool pu=1, pd=1, pl=1, pr=1, pa=1, pb=1;
    menu_nav_hold_t nav_hold = {0};
    static uint64_t last_tick = 0;
    last_tick = time_us_64();

    // Seed prev-state with the live buttons so the A that opened this sub-screen
    // (still held) isn't read as a fresh press on the first row.
    read_io_expander_states(0);
    pa = gpio_read(IOX_B_A); pb = gpio_read(IOX_B_B);
    pu = gpio_read(IOX_B_UP); pd = gpio_read(IOX_B_DOWN);
    pl = gpio_read(IOX_B_LEFT); pr = gpio_read(IOX_B_RIGHT);

    while (true) {
        if (!gpio_read(GPIO_IOX_nINT)) {
            read_io_expander_states(0);
            a     = gpio_read(IOX_B_A);
            b     = gpio_read(IOX_B_B);
            up    = gpio_read(IOX_B_UP);
            down  = gpio_read(IOX_B_DOWN);
            left  = gpio_read(IOX_B_LEFT);
            right = gpio_read(IOX_B_RIGHT);
        }

        // B / power switch / low battery → back to the hub.
        if (pressed_edge(pb, b) || !gpio_read(GPIO_SW_OUT) || low_power_shutdown) {
            settings_drain_b_release();
            break;
        }

        bool ue = pressed_edge(pu, up),  de = pressed_edge(pd, down);
        bool le = pressed_edge(pl, left), re = pressed_edge(pr, right);
        bool ae = pressed_edge(pa, a);

        // A press wraps, holding repeats and stops at the ends (menu_nav_next).
        int nsel = menu_nav_next(&nav_hold, sel, count, ue, de, up, down);
        bool nav_moved = (nsel != sel);
        if (nav_moved) { sel = nsel; page = menu_nav_page(sel, page); }
        int max_page = (count > IG_VISIBLE_ITEMS) ? (count - IG_VISIBLE_ITEMS) : 0;
        if (page > max_page) page = max_page;
        if (page < 0) page = 0;

        ig_menu_item_t *it = &items[sel];
        if (le && it->dec)      it->dec();
        if (re && it->inc)      it->inc();
        if (ae) {
#ifdef MP3_BG_RUNTIME_SELECT
            // "Background ->" opens its own picker on this same list; it drains
            // the B hold before returning, so the loop below just redraws.
            if (it->action == IG_ACT_MUSIC_BG) {
                run_mp3_bg_screen(list, hint_left, hint_right, accent);
                lv_label_set_text(hint_right, "B: Back");
                b = pb = 1;   // no stale B edge back into this loop
                nav_hold.dir = 0;
            } else
#endif
            if (it->press_a)    it->press_a();
        }

        if (nav_moved || le || re || ae) {
            draw_options_list(list, items, count, sel, page, accent);
            settings_set_left_hint(it, hint_left);
        }

        pu=up; pd=down; pl=left; pr=right; pa=a; pb=b;

        uint64_t now = time_us_64();
        lv_tick_inc((uint32_t)((now - last_tick) / 1000));
        last_tick = now;
        lv_timer_handler();
        watchdog_update();
        sleep_ms(5);
        tight_loop_contents();
    }
}

// ================================================================
// Hide Apps — per-app home-screen visibility.
//
// One TOGGLE row per launcher app, named from sd.h's shared launcher_app_names
// table so this list and the carousel can never disagree. Settings deliberately
// has NO row: it owns this editor, so hiding it would leave the user with no way
// to bring anything back.
//
// The rows edit the g_hidden_apps bitmask live; it persists to system.bin on
// B (save & reboot) like every other Settings-app change, and run_launcher()
// walks the same mask to build the carousel on the next boot.
//
// The shared menu model's callbacks take no arguments, so each row needs its own
// pair of thunks — generated by HIDE_APP_ROW below rather than written out six
// times. Runs on the generic run_prefs_submenu() loop above.
// ================================================================
static void hide_apps_get_text(uint8_t app, char *out, size_t out_sz) {
    snprintf(out, out_sz, "%s", (g_hidden_apps & (1u << app)) ? "Hide" : "Show");
}
static void hide_apps_toggle(uint8_t app) {
    g_hidden_apps ^= (uint16_t)(1u << app);
}
#define HIDE_APP_ROW(sfx, app) \
    static void hide_apps_get_##sfx(char *out, size_t sz) { hide_apps_get_text((app), out, sz); } \
    static void hide_apps_tog_##sfx(void)                 { hide_apps_toggle((app)); }

HIDE_APP_ROW(games,  APP_GAMES)
HIDE_APP_ROW(music,  APP_MUSIC)
HIDE_APP_ROW(alarm,  APP_ALARM)
HIDE_APP_ROW(photos, APP_PHOTOS)
HIDE_APP_ROW(notes,  APP_NOTES)
HIDE_APP_ROW(steps,  APP_STEPS)
HIDE_APP_ROW(gmeter, APP_GMETER)
#if ENABLE_CART_PORT
HIDE_APP_ROW(cart,   APP_CART)
#endif
HIDE_APP_ROW(transfer, APP_TRANSFER)

#undef HIDE_APP_ROW

// Row order matches launcher_app_t (= the carousel's left-to-right order), so
// the list reads the same way the home screen does.
typedef struct { uint8_t app; void (*get)(char *, size_t); void (*tog)(void); } hide_app_row_t;
static const hide_app_row_t hide_app_rows[] = {
    { APP_GAMES,  hide_apps_get_games,  hide_apps_tog_games  },
    { APP_MUSIC,  hide_apps_get_music,  hide_apps_tog_music  },
    { APP_ALARM,  hide_apps_get_alarm,  hide_apps_tog_alarm  },
    { APP_PHOTOS, hide_apps_get_photos, hide_apps_tog_photos },
    { APP_NOTES,  hide_apps_get_notes,  hide_apps_tog_notes  },
    { APP_STEPS,  hide_apps_get_steps,  hide_apps_tog_steps  },
    { APP_GMETER, hide_apps_get_gmeter, hide_apps_tog_gmeter },
    // File Transfer exists on every board: its USB transport is pure RP2350 +
    // TinyUSB, and only the Wi-Fi transport needs the co-processor.
#if ENABLE_CART_PORT
    // Board-gated, unlike every other row: with no cartridge slot there is no
    // Cart app on the carousel, so a row to hide it would toggle a bit nothing
    // reads. Matches the same #if in the launcher's carousel build (sd.h).
    { APP_CART,   hide_apps_get_cart,   hide_apps_tog_cart   },
#endif
    { APP_TRANSFER, hide_apps_get_transfer, hide_apps_tog_transfer },
};
#define HIDE_APPS_ROWS ((int)(sizeof(hide_app_rows) / sizeof(hide_app_rows[0])))

// Pad `name` with spaces so its Show/Hide value lands on a shared column.
//
// Padding to a fixed CHARACTER count doesn't work here: Montserrat is
// proportional, so "%-8s" leaves the names at 37..45px and the values start
// anywhere from 43px to 51px — an 8px ragged edge, worst between Steps (closest)
// and Games/G-Meter (furthest). So measure the real font instead of counting
// characters, and pad each name toward a common pixel target.
//
// A space advances 3px at this size, which is the granularity we can hit, so the
// column lands within ~2px instead of 8. Measured at runtime through the same
// font the rows are drawn with, so re-generating the font or renaming an app
// keeps the column aligned with no numbers to update here.
static void hide_apps_pad_label(char *out, size_t out_sz, const char *name,
                                lv_coord_t target, lv_coord_t space_w) {
    const lv_font_t *font = LV_FONT_DEFAULT;
    lv_coord_t w = lv_txt_get_width(name, (uint32_t)strlen(name), font, 0, LV_TEXT_FLAG_NONE);
    // Round to the NEAREST whole space rather than always rounding up: nearest
    // minimises the worst-case error, and every row still keeps a visible gap.
    int pad = (space_w > 0) ? (int)(((target - w) + space_w / 2) / space_w) : 1;
    if (pad < 1) pad = 1;
    // Never let the padding push the name itself out of the buffer.
    int room = (int)out_sz - 1 - (int)strlen(name);
    if (pad > room) pad = (room > 1) ? room : 1;
    snprintf(out, out_sz, "%s%*s", name, pad, "");
}

static void run_hide_apps_screen(lv_obj_t *list, lv_obj_t *hint_left, lv_obj_t *hint_right,
                                 uint32_t accent) {
    // The padded labels must outlive the sub-menu loop (ig_menu_item_t only holds
    // a pointer), so they live here rather than inside the build loop.
    char labels[HIDE_APPS_ROWS][16];
    ig_menu_item_t items[HIDE_APPS_ROWS];

    const lv_font_t *font = LV_FONT_DEFAULT;
    const lv_coord_t space_w = lv_txt_get_width(" ", 1, font, 0, LV_TEXT_FLAG_NONE);

    // Column target = the widest name plus one space, so even the longest row
    // keeps a gap before its value.
    lv_coord_t target = 0;
    for (int i = 0; i < HIDE_APPS_ROWS; i++) {
        const char *nm = launcher_app_names[hide_app_rows[i].app];
        lv_coord_t w = lv_txt_get_width(nm, (uint32_t)strlen(nm), font, 0, LV_TEXT_FLAG_NONE);
        if (w > target) target = w;
    }
    target += space_w;

    for (int i = 0; i < HIDE_APPS_ROWS; i++) {
        hide_apps_pad_label(labels[i], sizeof(labels[i]),
                            launcher_app_names[hide_app_rows[i].app], target, space_w);
        items[i] = (ig_menu_item_t){ labels[i], IG_ITEM_TOGGLE, hide_app_rows[i].get,
                                     hide_app_rows[i].tog, hide_app_rows[i].tog,
                                     hide_app_rows[i].tog, IG_ACT_NONE };
    }
    run_prefs_submenu(list, hint_left, hint_right, items, HIDE_APPS_ROWS, accent);
}

// ================================================================
// Hotkeys reference screen — read-only, scrollable list of the button
// combos handled in main.c (in-game), mp3.h (now playing) and imu_dash.h
// (G-Meter). Rendered through the same draw_options_list/bars as every
// other Settings screen; section headers are grey (LVGL recolor) and the
// cursor skips over them. Up/Down scroll, B returns to the hub.
// ================================================================
#define HK_HEADER(t)  { "#808080 - " t " -#", IG_ITEM_ACTION, NULL, NULL, NULL, NULL, IG_ACT_NONE }
#define HK_ROW(t)     { t, IG_ITEM_ACTION, NULL, NULL, NULL, NULL, IG_ACT_NONE }

static const ig_menu_item_t hk_items[] = {
    HK_HEADER("Games"),
    HK_ROW("Sel+Up/Down: Display +/-"),
    HK_ROW("Sel+Left/Right: Buttons -/+"),
    HK_ROW("Sel+Start: Game Menu"),
    HK_ROW("Sel+A: Turbo"),
    HK_ROW("Sel+B: Save Game"),
    HK_ROW("Start+Up/Down: Wash Out +/-"),
    HK_ROW("Start+Left: Save State"),
    HK_ROW("Start+Right: Load State"),
    HK_ROW("Start+A: Battery Saving"),
    HK_ROW("Start+B: Screenshot"),
    HK_HEADER("Music"),
#if MP3_SELECT_OPENS_MENU
    // SELECT is the menu button here, so it is no longer a modifier: the
    // Sel+X hotkeys are compiled out and their jobs (Display, Buttons, EQ
    // Preset) are rows in that menu. Sel+Start survives as the unlock, which
    // is the one thing the menu can't do -- you can't open it while locked.
    HK_ROW("Sel (tap): Music Menu"),
    HK_ROW("Sel (hold): Jump to Playing"),
    HK_ROW("Sel+Start: Unlock Buttons"),
#else
    HK_ROW("Sel (tap): Repeat Mode"),
    HK_ROW("Sel+Up/Down: Display +/-"),
    HK_ROW("Sel+Left/Right: Buttons -/+"),
    HK_ROW("Sel+Start: Music Menu / Unlock"),
#if ENABLE_EQ_BLOCK_AB_HOTKEY
    HK_ROW("Sel+A: EQ Block A/B"),
#endif
    HK_ROW("Sel+B: EQ Preset"),
#endif
    HK_ROW("Left/Right tap: Prev/Next Track"),
    HK_ROW("Left/Right hold: Seek -/+"),
    HK_ROW("A: Now Playing"),
    HK_ROW("A hold (list): Queue +/-"),
    HK_ROW("A long-hold (list): Clear Queue"),
    HK_ROW("B: Play / Pause"),
    HK_HEADER("G-Meter"),
    HK_ROW("Up/Down: Display +/-"),
    HK_ROW("Left/Right: Buttons -/+"),
    HK_ROW("Sel/A/B/Start: Calibrate"),
    HK_HEADER("Alarm"),
    HK_ROW("U/D: Select field"),
    HK_ROW("L/R: Change value"),
    HK_ROW("A on Sound: Pick a sound"),
    HK_ROW("Sel: Sound help"),
    HK_ROW("Start: Set alarm & sleep"),
};

#undef HK_HEADER
#undef HK_ROW

static bool hk_is_header(const ig_menu_item_t *it) {
    return it->label && it->label[0] == '#';
}

static void run_hotkeys_screen(lv_obj_t *list, lv_obj_t *hint_left, lv_obj_t *hint_right) {
    const int count = (int)(sizeof(hk_items) / sizeof(hk_items[0]));
    int sel = 1, page = 0;   // row 0 is the "Games" header; cursor starts below it
    draw_options_list(list, hk_items, count, sel, page, SETTINGS_APP_ACCENT);
    lv_label_set_text(hint_left, "U/D: Scroll");
    lv_label_set_text(hint_right, "B: Back");

    bool up=1, down=1, b=1;
    bool pu=1, pd=1, pb=1;
    menu_nav_hold_t nav_hold = {0};
    static uint64_t last_tick = 0;
    last_tick = time_us_64();

    // Seed prev-state with the live buttons so the A that opened this screen
    // (still held) can't leak in, and a held B doesn't bounce us straight out.
    read_io_expander_states(0);
    pb = gpio_read(IOX_B_B);
    pu = gpio_read(IOX_B_UP); pd = gpio_read(IOX_B_DOWN);

    while (true) {
        if (!gpio_read(GPIO_IOX_nINT)) {
            read_io_expander_states(0);
            b    = gpio_read(IOX_B_B);
            up   = gpio_read(IOX_B_UP);
            down = gpio_read(IOX_B_DOWN);
        }

        // B / power switch / low battery → back to the hub.
        if (pressed_edge(pb, b) || !gpio_read(GPIO_SW_OUT) || low_power_shutdown) {
            settings_drain_b_release();
            break;
        }

        bool ue = pressed_edge(pu, up), de = pressed_edge(pd, down);
        // A press wraps, holding repeats and stops at the ends (menu_nav_next).
        // Section headers are skipped in the direction of travel; a held repeat
        // that would have to wrap to get past one stays put instead.
        int nsel = menu_nav_next(&nav_hold, sel, count, ue, de, up, down);
        if (nsel != sel) {
            const bool press = ue || de;
            while (hk_is_header(&hk_items[nsel])) {
                int n2 = nsel + nav_hold.dir;
                if (n2 < 0 || n2 >= count) {
                    if (!press) { nsel = sel; break; }
                    n2 = (n2 < 0) ? count - 1 : 0;
                }
                nsel = n2;
            }
        }
        bool nav_moved = (nsel != sel);
        sel = nsel;

        if (nav_moved) {
            if (sel < page) page = sel;
            else if (sel >= page + IG_VISIBLE_ITEMS) page = sel - (IG_VISIBLE_ITEMS - 1);
            // Keep a section header visible when the cursor sits right under it.
            if (sel > 0 && hk_is_header(&hk_items[sel - 1]) && page > sel - 1) page = sel - 1;
            draw_options_list(list, hk_items, count, sel, page, SETTINGS_APP_ACCENT);
        }

        pu=up; pd=down; pb=b;

        uint64_t now = time_us_64();
        lv_tick_inc((uint32_t)((now - last_tick) / 1000));
        last_tick = now;
        lv_timer_handler();
        watchdog_update();
        sleep_ms(5);
        tight_loop_contents();
    }
}

// ================================================================
// Settings hub item list + its own sub-pages
// ================================================================
static int settings_build_hub_items(ig_menu_item_t *out, int out_max) {
    int i = 0;
    #define SET_PUT(it) do { if (i < out_max) out[i] = (it); i++; } while (0)

    SET_PUT(((ig_menu_item_t){
        "Display     ", IG_ITEM_SLIDER, ig_get_lcd_brightness_text,
        in_game_increase_lcd_brightness, in_game_decrease_lcd_brightness,
        in_game_increase_lcd_brightness, IG_ACT_NONE }));
    SET_PUT(((ig_menu_item_t){
        "Buttons    ", IG_ITEM_SLIDER, ig_get_btn_brightness_text,
        in_game_increase_button_brightness, in_game_decrease_button_brightness,
        in_game_increase_button_brightness, IG_ACT_NONE }));
    SET_PUT(((ig_menu_item_t){ "Night ->",          IG_ITEM_ACTION, NULL, NULL, NULL, NULL, IG_ACT_PAGE_NIGHT }));
    SET_PUT(((ig_menu_item_t){ "Gestures ->",       IG_ITEM_ACTION, NULL, NULL, NULL, NULL, IG_ACT_PAGE_GESTURES }));
    SET_PUT(((ig_menu_item_t){ "More Options ->",   IG_ITEM_ACTION, NULL, NULL, NULL, NULL, IG_ACT_PAGE_MORE }));
    // Which apps appear on the home-screen carousel (Settings itself is always shown).
    SET_PUT(((ig_menu_item_t){ "Hide Apps ->",      IG_ITEM_ACTION, NULL, NULL, NULL, NULL, IG_ACT_HIDE_APPS }));
    // Move games / songs out of the picker and the playlist (and back).
    SET_PUT(((ig_menu_item_t){ "Archive ->",        IG_ITEM_ACTION, NULL, NULL, NULL, NULL, IG_ACT_ARCHIVE }));
#if ENABLE_ESP
    // The only place BT is reachable without a game or track running -- pairing a
    // new sink from the home screen goes through here. Kept directly above the
    // Time & Battery row, the same slot it occupies in every other menu.
    SET_PUT(((ig_menu_item_t){ "Bluetooth ->",      IG_ITEM_ACTION, NULL, NULL, NULL, NULL, IG_ACT_BLUETOOTH }));
#endif
    SET_PUT(((ig_menu_item_t){ "Time & Battery ->", IG_ITEM_ACTION, NULL, NULL, NULL, NULL, IG_ACT_TIME_BATTERY }));
    SET_PUT(((ig_menu_item_t){ "Game Settings ->",  IG_ITEM_ACTION, NULL, NULL, NULL, NULL, IG_ACT_GAME_SETTINGS }));
    SET_PUT(((ig_menu_item_t){ "Music Settings ->", IG_ITEM_ACTION, NULL, NULL, NULL, NULL, IG_ACT_MUSIC_SETTINGS }));
    SET_PUT(((ig_menu_item_t){ "Hotkeys ->",        IG_ITEM_ACTION, NULL, NULL, NULL, NULL, IG_ACT_HOTKEYS }));

    #undef SET_PUT
    return i;
}

// The hub's own sub-pages (Night is the in-game menu's shared builder). Each
// page is its own screen, so each keeps one value column of its own.
static int settings_build_page_items(ig_menu_item_t *out, int out_max, menu_page_t page) {
    if (page == MENU_PAGE_NIGHT) return night_build_menu_items(out, out_max);

    int i = 0;
    #define SET_PUT(it) do { if (i < out_max) out[i] = (it); i++; } while (0)

    if (page == MENU_PAGE_GESTURES) {
        // Smart Sleep (universal): pocket / face-down -> Music panel off + game auto-sleep.
        SET_PUT(((ig_menu_item_t){
            "Smart Sleep        ", IG_ITEM_TOGGLE, ig_get_pocket_detect_text,
            ig_toggle_pocket_detect, ig_toggle_pocket_detect, ig_toggle_pocket_detect, IG_ACT_NONE }));
        // Twist to Menu (universal): a wrist-twist opens the in-game / MP3 menu.
        SET_PUT(((ig_menu_item_t){
            "Twist to Menu    ", IG_ITEM_TOGGLE, ig_get_twistmenu_text,
            ig_toggle_twistmenu, ig_toggle_twistmenu, ig_toggle_twistmenu, IG_ACT_NONE }));
    } else if (page == MENU_PAGE_MORE) {
        // Idle Check-In (universal): "Still listening?"/"Still playing?" anti-AFK.
        SET_PUT(((ig_menu_item_t){
            "Idle Check-In       ", IG_ITEM_TOGGLE, ig_get_idle_checkin_text,
            ig_toggle_idle_checkin, ig_toggle_idle_checkin, ig_toggle_idle_checkin, IG_ACT_NONE }));
#if ENABLE_SOUND && ENABLE_STARTUP_SOUND
        // Power-on chime on/off. Only offered here -- see the helpers above.
        SET_PUT(((ig_menu_item_t){
            "Startup Chime    ", IG_ITEM_TOGGLE, settings_get_startup_chime_text,
            settings_toggle_startup_chime, settings_toggle_startup_chime,
            settings_toggle_startup_chime, IG_ACT_NONE }));
#endif
        SET_PUT(((ig_menu_item_t){
            "Display Offset    ", IG_ITEM_VALUE, settings_get_disp_offset_text,
            settings_disp_offset_inc, settings_disp_offset_dec, settings_disp_offset_inc, IG_ACT_NONE }));
        // Gen 2 Pokemon in-game clock sync. Only offered here -- see the helpers above.
        SET_PUT(((ig_menu_item_t){
            "Game Clock Sync", IG_ITEM_TOGGLE, settings_get_gen2_clock_text,
            settings_toggle_gen2_clock, settings_toggle_gen2_clock,
            settings_toggle_gen2_clock, IG_ACT_NONE }));
        // Reset the Photo Viewer's day + night wallpapers (revert to the built-in default).
        SET_PUT(((ig_menu_item_t){ "Reset Wallpaper", IG_ITEM_ACTION, NULL, NULL, NULL, settings_reset_wallpaper, IG_ACT_NONE }));
    }

    #undef SET_PUT
    return i;
}

// Persist everything the Settings app can change, then reboot. The brightness/
// night/palette/CRT/wash-out edits live in system.bin; the audio prefs in
// mp3.bin. Power is latched and the watchdog armed across both writes so a
// mid-save switch-off can't corrupt the card; the watchdog reboots us out.
static void settings_save_and_reboot(void) {
    __atomic_store_n(&show_gui, false, __ATOMIC_RELEASE);
    sleep_ms(20);

    hold_power();
    watchdog_enable(WATCHDOG_TIMEOUT_MS, true);

    save_mp3_audio_settings(true);   // hold_sd_busy=true: no LCD restart, we reboot
    save_system_settings_if_changed(lcd_led_duty_cycle, button_led_duty_cycle,
                                    pwr_led_duty_cycle, manual_palette_selected,
                                    wash_out_level, last_filename_raw, auto_load_state,
                                    crt_mode, battery_resume_pending, last_used_app, true);
#if ENABLE_ESP
    // Must happen BEFORE the reboot: the Bluetooth sub-screen only marks the
    // store dirty, and a reboot would drop the edit on the floor. The link itself
    // is deliberately NOT handed down here -- the reboot does pull the ESP's rail
    // (IOX_ESP_EN returns to its default on the way up), but see the note on
    // bt_devices_save_if_dirty(): an abrupt drop is what makes the next boot
    // reconnect fast.
    bt_devices_save_if_dirty();
#endif
    watchdog_update();

    sleep_ms(20);
    watchdog_reboot(0, 0, 0);
    while (1) tight_loop_contents();
}

// ================================================================
// Settings app entry point — launched from the home screen (APP_SETTINGS).
// Self-contained LVGL bring-up like in_game_menu(); never returns (B reboots,
// or the power switch cuts Vcc).
// ================================================================
void run_settings_app(void) {
    // No audio this whole app. The Music/Game prefs pages only store values
    // (their setters write the codec only under is_mp3_app / emu_active), and
    // B reboots, so main() brings the rail and setup_dac() back up.
    gpio_write(IOX_AUDIO_EN, 0);

    // Seed the audio prefs from mp3.bin so "Music Settings ->" shows the user's
    // real saved values (not boot defaults). is_mp3_app is false here, so the
    // codec is NOT touched — values only. SD-protected like the launcher reads.
    hold_power();
    watchdog_enable(WATCHDOG_TIMEOUT_MS, true);
    if (!load_mp3_audio_settings(false)) mp3_init_saved_settings();
    watchdog_update();
    release_power();
    watchdog_disable();

    // The color-palette row samples the shared palette buffer for its swatches.
    // Gameplay normally owns that buffer; no game runs here, so allocate it so
    // "Game Settings -> Color Palette" can preview + cycle real colors. The
    // selected index persists to system.bin and applies on the next ROM launch.
    // (We reboot on exit, which reclaims it.)
    if (!palette) palette_heap_init();

    // --- LVGL bring-up. The launcher tears LVGL down before dispatching us
    // (same hand-off as G-Meter/Alarm), so we just clear the framebuffer to
    // white and re-init. lv_init() self-guards if it's somehow still up. ---
    if (lvgl_fb) {
        for (size_t i = 0; i < (lvgl_fb_bytes / 2); i++) ((uint16_t*)lvgl_fb)[i] = 0xFFFF;
    }
    lv_init();

    static lv_disp_draw_buf_t draw_buf;
    lv_disp_draw_buf_init(&draw_buf, lv_buf1, NULL, DISP_HOR_RES * LV_BUF_LINES);
    lv_disp_drv_init(&disp_drv);
    disp_drv.hor_res  = DISP_HOR_RES;
    disp_drv.ver_res  = DISP_VER_RES;
    disp_drv.flush_cb = lvgl_flush_cb;
    disp_drv.draw_buf = &draw_buf;
    lv_disp_drv_register(&disp_drv);

    // Plain white theme (opaque grey bars) — no launcher background here.
    g_rom_selector_has_bg = false;

    lv_obj_t *cont = lv_obj_create(lv_scr_act());
    lv_obj_set_size(cont, DISP_HOR_RES, DISP_VER_RES);
    lv_obj_center(cont);
    lv_obj_set_style_bg_color(cont, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_scrollbar_mode(cont, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_bg_color(lv_scr_act(), lv_color_hex(0xFFFFFF), 0);

    lv_obj_t *list = ui_menu_list_create(cont);

    lv_obj_t *status_label;
    create_top_bar(cont, &status_label);
    update_status_label(status_label);

    lv_obj_t *hint_left, *hint_right;
    create_bottom_bar(cont, &hint_left, &hint_right);

    ig_menu_item_t hub[SETTINGS_HUB_MAX];
    int hub_count = settings_build_hub_items(hub, SETTINGS_HUB_MAX);

    int sel = 0, page = 0;
    draw_options_list(list, hub, hub_count, sel, page, SETTINGS_APP_ACCENT);
    settings_set_left_hint(&hub[sel], hint_left);
    lv_label_set_text(hint_right, "B: Save & Exit");

    __atomic_store_n(&show_gui, true, __ATOMIC_RELEASE);

    bool up=1, down=1, left=1, right=1, a=1, b=1;
    bool pu=1, pd=1, pl=1, pr=1, pa=1, pb=1;
    menu_nav_hold_t nav_hold = {0};
    static uint64_t last_tick = 0;
    last_tick = time_us_64();

    // Seed prev-state with the live buttons so the A/START still held from the
    // launcher selection isn't read as a fresh press on the first row.
    read_io_expander_states(0);
    pa = gpio_read(IOX_B_A); pb = gpio_read(IOX_B_B);
    pu = gpio_read(IOX_B_UP); pd = gpio_read(IOX_B_DOWN);
    pl = gpio_read(IOX_B_LEFT); pr = gpio_read(IOX_B_RIGHT);

    // Track the live brightness so the bars can follow the async night-mode fade.
    uint16_t last_lcd_dc = lcd_led_duty_cycle;
    uint16_t last_btn_dc = button_led_duty_cycle;

    while (true) {
        // The periodic timer flag fires regardless of ENABLE_BAT_MONITORING; we
        // always consume it to tick the top-bar clock (RTC read), and only run
        // the battery sampling when monitoring is enabled.
        if (battery_task_flag) {
            battery_task_flag = false;
#if ENABLE_BAT_MONITORING
            process_bat_percent();
#endif
            update_status_label(status_label);
        }
        if (!gpio_read(GPIO_IOX_nINT)) {
            read_io_expander_states(0);
            a     = gpio_read(IOX_B_A);
            b     = gpio_read(IOX_B_B);
            up    = gpio_read(IOX_B_UP);
            down  = gpio_read(IOX_B_DOWN);
            left  = gpio_read(IOX_B_LEFT);
            right = gpio_read(IOX_B_RIGHT);
        }

        // B → save everything and reboot (never returns).
        if (pressed_edge(pb, b)) {
            settings_save_and_reboot();
        }

        bool ue = pressed_edge(pu, up),  de = pressed_edge(pd, down);
        bool le = pressed_edge(pl, left), re = pressed_edge(pr, right);
        bool ae = pressed_edge(pa, a);

        // A press wraps, holding repeats and stops at the ends (menu_nav_next).
        int nsel = menu_nav_next(&nav_hold, sel, hub_count, ue, de, up, down);
        bool nav_moved = (nsel != sel);
        if (nav_moved) { sel = nsel; page = menu_nav_page(sel, page); }
        int max_page = (hub_count > IG_VISIBLE_ITEMS) ? (hub_count - IG_VISIBLE_ITEMS) : 0;
        if (page > max_page) page = max_page;
        if (page < 0) page = 0;

        ig_menu_item_t *it = &hub[sel];
        if (le && it->dec) it->dec();
        if (re && it->inc) it->inc();

        bool opened_sub = false;
        if (ae) {
            switch (it->action) {
                case IG_ACT_TIME_BATTERY:
                    run_settings_screen(list, hint_left, hint_right, SETTINGS_TB_ACCENT);
                    opened_sub = true;
                    break;
                case IG_ACT_PAGE_NIGHT:
                case IG_ACT_PAGE_GESTURES:
                case IG_ACT_PAGE_MORE: {
                    ig_menu_item_t pi[SETTINGS_PAGE_MAX];
                    int n = settings_build_page_items(pi, SETTINGS_PAGE_MAX,
                                                      menu_page_for_action(it->action));
                    run_prefs_submenu(list, hint_left, hint_right, pi, n, SETTINGS_APP_ACCENT);
                    opened_sub = true;
                    break;
                }
                case IG_ACT_GAME_SETTINGS: {
                    ig_menu_item_t *gi = (ig_menu_item_t *)malloc(IG_MENU_MAX * sizeof(*gi));
                    if (gi) {
                        int n = ig_build_menu_items(gi, IG_MENU_MAX, MENU_SCOPE_PREFS, MENU_PAGE_ROOT);
                        run_prefs_submenu(list, hint_left, hint_right, gi, n, IG_MENU_ACCENT);
                        free(gi);
                    }
                    opened_sub = true;
                    break;
                }
                case IG_ACT_MUSIC_SETTINGS: {
                    ig_menu_item_t *mi = (ig_menu_item_t *)malloc(MP3_MENU_MAX * sizeof(*mi));
                    if (mi) {
                        int n = mp3_build_menu_items(mi, MP3_MENU_MAX, MENU_SCOPE_PREFS, MENU_PAGE_ROOT);
                        run_prefs_submenu(list, hint_left, hint_right, mi, n, MP3_MENU_ACCENT);
                        free(mi);
                    }
                    opened_sub = true;
                    break;
                }
                case IG_ACT_HOTKEYS:
                    run_hotkeys_screen(list, hint_left, hint_right);
                    opened_sub = true;
                    break;
                case IG_ACT_HIDE_APPS:
                    run_hide_apps_screen(list, hint_left, hint_right, SETTINGS_APP_ACCENT);
                    opened_sub = true;
                    break;
                case IG_ACT_ARCHIVE:
                    run_archive_hub(list, hint_left, hint_right);
                    opened_sub = true;
                    break;
#if ENABLE_ESP
                case IG_ACT_BLUETOOTH:
                    run_bt_screen(list, hint_left, hint_right, SETTINGS_TB_ACCENT);
                    opened_sub = true;
                    break;
#endif
                default:
                    if (it->press_a) it->press_a();
                    break;
            }
        }

        // Night Mode kicks off a background brightness ramp (timer-driven) that
        // changes the Display/Buttons duty cycles over ~0.4s. Poll them so the
        // bars follow the fade instead of freezing until the next keypress.
        bool bright_changed = (lcd_led_duty_cycle != last_lcd_dc ||
                               button_led_duty_cycle != last_btn_dc);

        if (opened_sub) {
            // The sub-screen reused our list + bars; rebuild the hub view and
            // restore its hints. B is already drained (release waited on).
            draw_options_list(list, hub, hub_count, sel, page, SETTINGS_APP_ACCENT);
            settings_set_left_hint(it, hint_left);
            lv_label_set_text(hint_right, "B: Save & Exit");
            update_status_label(status_label);
            b = pb = 1;            // ensure no stale B edge into save & reboot
            nav_hold.dir = 0;      // a held direction doesn't carry out of the sub-screen
            last_tick = time_us_64();  // avoid a huge lv_tick_inc after the blocking sub-screen
        } else if (nav_moved || le || re || ae || bright_changed) {
            draw_options_list(list, hub, hub_count, sel, page, SETTINGS_APP_ACCENT);
            settings_set_left_hint(&hub[sel], hint_left);
        }
        last_lcd_dc = lcd_led_duty_cycle;
        last_btn_dc = button_led_duty_cycle;

        pu=up; pd=down; pl=left; pr=right; pa=a; pb=b;

        uint64_t now = time_us_64();
        lv_tick_inc((uint32_t)((now - last_tick) / 1000));
        last_tick = now;
        lv_timer_handler();
        watchdog_update();
        sleep_ms(5);
        tight_loop_contents();
    }
}


void in_game_increase_lcd_brightness() {
    if (!low_power) {
#if TIE_PWR_LED_TO_LCD
        pwr_led_duty_cycle = lcd_led_duty_cycle;
#endif
        step_pwr_brightness(true);
    }
    step_lcd_brightness(true);
}

void in_game_decrease_lcd_brightness() {
    if (!low_power) {
#if TIE_PWR_LED_TO_LCD
        pwr_led_duty_cycle = lcd_led_duty_cycle;
#endif
        step_pwr_brightness(false);
    }
    step_lcd_brightness(false);
}

void in_game_increase_button_brightness() {
    step_button_brightness(true);
}
void in_game_decrease_button_brightness() {
    step_button_brightness(false);
}

void in_game_cycle_color_palette() {
    /* cycle the next manual color palette: -1 → 0 → 1 … 12 → -1 */
    if (manual_palette_selected < 12) {
    	manual_palette_selected++;
    } else {
    	manual_palette_selected = -1; // wrap around
    }

    if (manual_palette_selected != -1) {
    	if (palette) manual_assign_palette(*palette, manual_palette_selected);
    } else if (emu_active && palette && g_emu_sys == EMU_SYS_GB) {   // gb is GG state while GG runs
        // Auto needs the running cart (hash + title). When no game is loaded
        // (e.g. editing this from the Settings app) just keep the -1 selection;
        // it persists and resolves to Auto the next time a ROM is launched.
        char rom_title[16];
        auto_assign_palette(*palette, gb_colour_hash(&gb),gb_get_rom_name(&gb,rom_title));
    }
}


// The save helpers every path goes through (menu rows, hotkeys, power-off,
// exit): the running core does the actual file work (emu_core.h).
void in_game_save_game(bool hold_sd_busy) {
#if ENABLE_SDCARD
    if (g_sleep_backup_sav) {
        // The real .sav first, then the sleep backup it supersedes (sd.h
        // g_save_to_sleep_backup). One LCD cycle: the discard restores it.
        g_core->save_battery(true);
        sleep_backup_discard(true, false, hold_sd_busy);
    } else {
        g_core->save_battery(hold_sd_busy);
    }
#endif
}
static inline void in_game_save_game_no_hold() {
    in_game_save_game(false);
}
void in_game_increase_washout() {
    wash_out_level = increase_clamp(wash_out_level, 16);
}
void in_game_decrease_washout() {
    wash_out_level = decrease_clamp(wash_out_level, 16);
}

void in_game_save_state() {
    g_core->save_state(-1, false);
}
void in_game_load_state() {
    g_core->load_state(-1, false);
    if (g_in_game_menu) {
        g_request_exit_menu = true;
    }
}

// since this happens on power down we need to hold sd busy
void in_game_save_auto_state(bool hold_sd_busy) {
#if ENABLE_CART_PORT
    // "Run cart save on its own" is a one-off: the cartridge's playthrough runs
    // beside the SD one without becoming anything the SD side resumes. So no
    // auto-state, no resume pointer and no picker backdrop -- Start = Resume
    // keeps meaning the SD game it meant before. The battery save still goes
    // out (write_cart_ram_file), and with it the write-back to the cartridge.
    if (cart_play_one_off()) return;
#endif
    const bool sta_backup = g_sleep_backup_sta;
    g_core->save_state(0, true);
    if (sta_backup) sleep_backup_discard(false, true, true);   // superseded (sd.h)
    // Advance the resume pointer to the ROM we just wrote an auto-state for.
    // This is the only place last_filename_raw moves, so "Start = Resume"
    // always lands on a game that actually has a state0.sta to resume.
    if (active_rom_filename && active_rom_filename[0] != '\0') {
        strncpy(last_filename_raw, active_rom_filename, FILENAME_MAX_LEN - 1);
        last_filename_raw[FILENAME_MAX_LEN - 1] = '\0';
        g_resume_tilt = g_tilt_dpad;   // resuming this state brings tilt back too
    }
    // Also dump the last game frame as the rom-selector backdrop so the
    // launcher shows the scene the Start = resume button will jump back to.
    // Single fixed file (overwritten each time), raw RGB565 for speed.
    write_last_exit_screen_rgb565(hold_sd_busy);
}
void in_game_load_auto_state() {
    // After a nap the newest auto point is the sleep backup, not state0.sta --
    // the same spot this loaded before sleep stopped overwriting state0.
    bool loaded = false;
    if (g_sleep_backup_sta) {
        g_save_to_sleep_backup = true;
        loaded = g_core->load_state(0, false);
        g_save_to_sleep_backup = false;
    }
    if (!loaded) g_core->load_state(0, false);
    if (g_in_game_menu) {
        g_request_exit_menu = true;
    }
}


void in_game_screenshot() {
    write_screenshot_png_from_fb(-1, false);
    if (g_in_game_menu) {
        g_request_exit_menu = true;
    }
}

void ig_toggle_auto_load_state() {
    auto_load_state = !auto_load_state;
}

// ================================================================
// In-game menu item model
// ================================================================
#define IG_VISIBLE_ITEMS 9

typedef enum {
    IG_ITEM_SLIDER,
    IG_ITEM_TOGGLE,
    IG_ITEM_VALUE,
    IG_ITEM_ACTION
} ig_item_type_t;

typedef enum {
    IG_ACT_NONE = 0,
    IG_ACT_EXIT_SAVE,
    IG_ACT_EXIT_NOSAVE,
    IG_ACT_RESTART,         // re-init the loaded ROM from its boot vector
    IG_ACT_SLEEP,
    // Sub-screen openers handled inline by the owning menu loop (they need the
    // list/hint widgets, which a void press_a() callback can't reach).
    IG_ACT_TIME_BATTERY,    // opens run_settings_screen() (RTC + battery)
    IG_ACT_GAME_SETTINGS,   // opens the game persistent-prefs sub-screen
    IG_ACT_MUSIC_SETTINGS,  // opens the music persistent-prefs sub-screen
    IG_ACT_MUSIC_BG,        // opens the per-filetype Now Playing background picker
    IG_ACT_HOTKEYS,         // opens the read-only hotkeys reference (Settings app)
    IG_ACT_BLUETOOTH,       // opens the BT device screen (bluetooth.h), all 3 menus
    IG_ACT_HIDE_APPS,       // opens the home-screen app visibility toggles (Settings app)
    IG_ACT_ARCHIVE,         // opens the Archive hub: games / music (Settings app, archive.h)
    // The in-game "Exit Game" row: one row, L/R picks Save / No Save, A exits
    // with whichever is showing (resolved to IG_ACT_EXIT_SAVE / _NOSAVE).
    IG_ACT_EXIT_GAME,
    // Sub-page openers ("... ->"). The live in-game and now-playing menus swap
    // their own row set to the page (same loop, so music keeps playing under
    // the Audio page); the Settings app runs the page on run_prefs_submenu().
    IG_ACT_PAGE_MORE,       // "More Options ->"
    IG_ACT_PAGE_GESTURES,   // "Gestures ->" (Settings app only)
    IG_ACT_PAGE_NIGHT,      // "Night ->"
    IG_ACT_PAGE_AUDIO       // "Audio ->" (now-playing menu)
} ig_menu_action_t;

// Which page of a paged menu to build. ROOT is the top level; every other page
// is reached from a "... ->" row carrying the matching IG_ACT_PAGE_* action.
typedef enum {
    MENU_PAGE_ROOT = 0,
    MENU_PAGE_MORE,
    MENU_PAGE_GESTURES,
    MENU_PAGE_NIGHT,
    MENU_PAGE_AUDIO
} menu_page_t;

// The page a "... ->" row opens, or MENU_PAGE_ROOT for any other action.
static inline menu_page_t menu_page_for_action(ig_menu_action_t act) {
    switch (act) {
        case IG_ACT_PAGE_MORE:     return MENU_PAGE_MORE;
        case IG_ACT_PAGE_GESTURES: return MENU_PAGE_GESTURES;
        case IG_ACT_PAGE_NIGHT:    return MENU_PAGE_NIGHT;
        case IG_ACT_PAGE_AUDIO:    return MENU_PAGE_AUDIO;
        default:                   return MENU_PAGE_ROOT;
    }
}

// Which slice of a menu to build. FULL is the normal live menu (in-game /
// now-playing). PREFS is the persistent-preferences subset shown by the
// home-screen Settings app, where no game/track is running — so it omits the
// shared system rows (handled by the Settings page itself) and every live-only
// action, leaving only settings that are safe to edit and persist offline.
typedef enum {
    MENU_SCOPE_FULL = 0,
    MENU_SCOPE_PREFS
} menu_scope_t;

typedef struct {
    const char        *label;
    ig_item_type_t     type;

    // for rendering current state/value (optional)
    void (*get_value_text)(char *out, size_t out_sz);

    // controls
    void (*inc)(void);
    void (*dec)(void);
    void (*press_a)(void);

    // for actions that should exit menu/game
    ig_menu_action_t   action;
} ig_menu_item_t;

// ================================================================
// Button edge helpers (your buttons are active-low)
// curr==false means pressed
// ================================================================
static inline bool pressed_edge(bool prev_level, bool curr_level) {
    return (prev_level == true) && (curr_level == false);
}

// ================================================================
// Hold Up/Down to keep moving through an options list -- the Photos feel
// (PHOTO_NAV_REPEAT_*): a press moves one row at once, and holding it on
// repeats after MENU_NAV_REPEAT_DELAY_MS, then one row every MENU_NAV_REPEAT_MS,
// counted from the previous step so a slow redraw only slows the hold down.
// A PRESS still wraps top <-> bottom as before; a held REPEAT stops at the
// first/last row instead of wrapping round.
//
// The menus only re-read the buttons on an expander interrupt, so a held
// button's level just stays put in the loop's up/down variables -- which is
// what the "still held" test below reads.
// ================================================================
#define MENU_NAV_REPEAT_DELAY_MS 400
#define MENU_NAV_REPEAT_MS       150

typedef struct {
    int8_t   dir;      // -1 up, +1 down, 0 none
    uint64_t due_us;   // when the next repeat step is due
} menu_nav_hold_t;

// up/down: the live levels (active-low). Returns the new selection.
static int menu_nav_next(menu_nav_hold_t *h, int sel, int count,
                         bool up_edge, bool down_edge, bool up, bool down) {
    if (count <= 0) { h->dir = 0; return sel; }
    const uint64_t now = time_us_64();
    if (up_edge || down_edge) {
        h->dir    = up_edge ? -1 : 1;
        h->due_us = now + MENU_NAV_REPEAT_DELAY_MS * 1000ULL;
        if (h->dir < 0) return (sel <= 0) ? count - 1 : sel - 1;
        return (sel >= count - 1) ? 0 : sel + 1;
    }
    const bool held = (h->dir < 0) ? !up : (h->dir > 0) ? !down : false;
    if (!held) { h->dir = 0; return sel; }
    if (now < h->due_us) return sel;
    h->due_us = now + MENU_NAV_REPEAT_MS * 1000ULL;
    int ns = sel + h->dir;
    if (ns < 0 || ns > count - 1) return sel;   // held into an end: stop there
    return ns;
}

// Scroll the window so `sel` is on screen.
static inline int menu_nav_page(int sel, int page) {
    if (sel < page) return sel;
    if (sel >= page + IG_VISIBLE_ITEMS) return sel - (IG_VISIBLE_ITEMS - 1);
    return page;
}

// ================================================================
// Small UI helpers
// ================================================================
static void make_slider_bar(char *out, size_t out_sz, int value, int max, int bars) {
    if (max <= 0) max = 1;
    if (value < 0) value = 0;
    if (value > max) value = max;

    int filled = (value * bars) / max;
    if (filled < 0) filled = 0;
    if (filled > bars) filled = bars;

    // example: [|||||....]
    size_t idx = 0;
    if (out_sz < 4) { if (out_sz) out[0] = 0; return; }
    out[idx++] = '[';
    for (int i = 0; i < bars && idx + 2 < out_sz; i++) out[idx++] = (i < filled) ? '|' : '.';
    out[idx++] = ']';
    out[idx] = 0;
}
// ================================================================
// Small UI helpers (accurate for *discrete* stepped values)
// ================================================================

static int find_level_index_le(uint16_t current, const uint16_t *levels, int n) {
    // Mirrors your stepping logic: first i where current <= levels[i]
    // If above all, returns last.
    if (n <= 1) return 0;
    for (int i = 0; i < n; i++) {
        if (current <= levels[i]) return i;
    }
    return n - 1;
}

// idx: 0..(steps-1). steps>=2.
// This maps discrete steps to a fixed bar count with rounding,
// so the visual progress matches the *step position*, not raw value.
static void make_slider_bar_steps(char *out, size_t out_sz, int idx, int steps, int bars) {
    if (out_sz < 4) { if (out_sz) out[0] = 0; return; }
    if (bars < 1) bars = 1;
    if (steps < 2) steps = 2;

    if (idx < 0) idx = 0;
    if (idx > (steps - 1)) idx = (steps - 1);

    int denom = steps - 1;

    // Rounded mapping: 0..denom -> 0..bars
    int filled = (idx * bars + (denom / 2)) / denom;
    if (filled < 0) filled = 0;
    if (filled > bars) filled = bars;

    size_t w = 0;
    out[w++] = '[';
    for (int i = 0; i < bars && (w + 2) < out_sz; i++) out[w++] = (i < filled) ? '|' : '.';
    out[w++] = ']';
    out[w] = 0;
}

// If you still want a linear bar for anything else, keep your old make_slider_bar()
// or rename it to make_slider_bar_linear().

// ================================================================
// Value text getters (render on the right side of the row)
// ================================================================

static void ig_get_lcd_brightness_text(char *out, size_t out_sz) {
    // 16 perceptual steps (brightness_levels[16])
    int idx = find_level_index_le(lcd_led_duty_cycle, brightness_levels, 16);

    static char bar[32];
    make_slider_bar_steps(bar, sizeof(bar), idx, 16, 10);

    // Show level (1..16) + raw duty for debugging/clarity
    snprintf(out, out_sz, "%s L%d/16", bar, idx + 1);
}

static void ig_get_btn_brightness_text(char *out, size_t out_sz) {
    // 6 discrete steps (button_brightness_levels[6])
    int idx = find_level_index_le(button_led_duty_cycle, button_brightness_levels, 6);

    static char bar[32];
    make_slider_bar_steps(bar, sizeof(bar), idx, 6, 10);

    snprintf(out, out_sz, "%s L%d/6", bar, idx + 1);
}

static void ig_get_washout_text(char *out, size_t out_sz) {
    // wash_out_level is 0..255 stepping by 16 => levels are 0..15
    int idx = (int)(wash_out_level >> 4);   // /16
    if (idx < 0) idx = 0;
    if (idx > 15) idx = 15;

    static char bar[32];
    make_slider_bar_steps(bar, sizeof(bar), idx, 16, 10);

    // Show both step and raw value
    snprintf(out, out_sz, "%s %d/15", bar, idx);
}

// ================================================================
// Washout wrap behavior for A (cycle upward, wrap to 0)
// (now matches 0..255 step 16)
// ================================================================
static void in_game_cycle_washout(void) {
    if (wash_out_level <= (uint8_t)(255 - 16)) wash_out_level = (uint8_t)(wash_out_level + 16);
    else wash_out_level = 0;
}

static void ig_get_fast_forward_text(char *out, size_t out_sz) {
    bool on = (run_mode == MODE_TURBO);
    snprintf(out, out_sz, "%s", on ? "ON" : "OFF");
}

static void ig_get_battery_save_text(char *out, size_t out_sz) {
    bool on = (run_mode == MODE_POWERSAVE);
    snprintf(out, out_sz, "%s", on ? "ON" : "OFF");
}

static void ig_get_auto_load_state_text(char *out, size_t out_sz) {
    snprintf(out, out_sz, "%s", auto_load_state ? "ON" : "OFF");
}

static void ig_get_idle_checkin_text(char *out, size_t out_sz) {
    snprintf(out, out_sz, "%s", g_idle_checkin ? "ON" : "OFF");
}
// Idle Check-In (universal flag, shared with Music): when ON, a "Still playing?"
// prompt appears after GAME_CHECKIN_TIMEOUT with no input; if ignored the device
// sleeps after GAME_CHECKIN_SLEEP. Persisted in system.bin.
static void ig_toggle_idle_checkin(void) {
    g_idle_checkin = !g_idle_checkin;
}

static void ig_get_pocket_detect_text(char *out, size_t out_sz) {
    snprintf(out, out_sz, "%s", g_pocket_detect ? "ON" : "OFF");
}
// Smart Sleep (universal flag, shared with Music; pocket OR face down on a table): when ON, if the device is
// slipped into a pocket (pointing down) while a game is idle for GAME_POCKET_SLEEP_US
// it sleeps, and only wakes when taken back out of the pocket. Persisted in system.bin.
static void ig_toggle_pocket_detect(void) {
    g_pocket_detect = !g_pocket_detect;
}

static void ig_get_twistmenu_text(char *out, size_t out_sz) {
    snprintf(out, out_sz, "%s", g_imu_menu_gesture ? "ON" : "OFF");
}
// Twist to Menu (universal flag, shared with Music): when ON, a quick sideways
// wrist-twist of the device opens this menu (or the MP3 menu), an alternative to
// SELECT+START. Persisted in system.bin.
static void ig_toggle_twistmenu(void) {
    g_imu_menu_gesture = !g_imu_menu_gesture;
}

static void ig_get_cam_screenshot_text(char *out, size_t out_sz) {
    snprintf(out, out_sz, "%s", g_cam_screenshot ? "ON" : "OFF");
}
// Tilt Left+A to SS (game only): turn the device from portrait to landscape-left
// and press A within 1s for a screenshot (imu_cam_* in imu.h). Persisted in system.bin.
static void ig_toggle_cam_screenshot(void) {
    g_cam_screenshot = !g_cam_screenshot;
}

static void ig_get_gba_tall_view_text(char *out, size_t out_sz) {
    snprintf(out, out_sz, "%s", g_gba_tall_view ? "ON" : "OFF");
}
// 10:9 View (GBA = Emerald only): ON = the taller 240x216 overworld; OFF = the
// game's own 240x160 everywhere, letterboxed. Takes effect on the next frame
// (gba_core_run_frame). Persisted in system.bin.
static void ig_toggle_gba_tall_view(void) {
    g_gba_tall_view = !g_gba_tall_view;
}

static void ig_get_gba_zoom_text(char *out, size_t out_sz) {
    static const char *names[3] = { "OFF", "1.5x", "2x" };
    snprintf(out, out_sz, "%s", names[g_gba_zoom % 3]);
}
// Zoom (GBA = Emerald only): the overworld larger, the player in the middle --
// 1.5x or 2x; zooms out while a message box or menu is up (gba_video.h). Tall
// frames only, so its row shows only with 10:9 View on. Persisted in system.bin.
static void ig_gba_zoom_next(void) {
    g_gba_zoom = (uint8_t)((g_gba_zoom + 1) % 3);
}
static void ig_gba_zoom_prev(void) {
    g_gba_zoom = (uint8_t)((g_gba_zoom + 2) % 3);
}

static void ig_get_tilt_dpad_text(char *out, size_t out_sz) {
    // "L/R+U/D" puts the row at exactly 130px, the most an unselected row can
    // show; anything longer clips.
    static const char *names[TILT_MODE_COUNT] = { "OFF", "L/R", "L/R+U/D" };
    snprintf(out, out_sz, "%s", names[g_tilt_dpad % TILT_MODE_COUNT]);
}
// Tilt D-Pad (this game; comes back on resume): roll steers D-pad LEFT/RIGHT,
// and L/R+U/D adds UP/DOWN on tipping the top edge away/toward you (imu_tilt_poll in imu.h).
static void ig_tilt_dpad_next(void) {
    g_tilt_dpad = (uint8_t)((g_tilt_dpad + 1) % TILT_MODE_COUNT);
}
static void ig_tilt_dpad_prev(void) {
    g_tilt_dpad = (uint8_t)((g_tilt_dpad + TILT_MODE_COUNT - 1) % TILT_MODE_COUNT);
}

static void ig_get_crt_mode_text(char *out, size_t out_sz) {
#if ENABLE_CRT_PHOSPHOR
    const char *names[] = { "Off", "Scanlines", "BFI", "Scanlines+BFI", "Phosphor" };
    snprintf(out, out_sz, "%s", names[crt_mode % 5]);
#else
    const char *names[] = { "Off", "Scanlines", "BFI", "Scanlines+BFI" };
    snprintf(out, out_sz, "%s", names[crt_mode % 4]);
#endif
}

static void ig_cycle_crt_mode_next(void) {
#if ENABLE_CRT_PHOSPHOR
    crt_mode = (crt_mode + 1) % 5;
#else
    crt_mode = (crt_mode + 1) % 4;
#endif
}
static void ig_cycle_crt_mode_prev(void) {
#if ENABLE_CRT_PHOSPHOR
    crt_mode = (crt_mode == 0) ? 4 : crt_mode - 1;
#else
    crt_mode = (crt_mode == 0) ? 3 : crt_mode - 1;
#endif
}

#define MAX_PALETTE_SWATCH 6

static uint8_t collect_unique_rgb565(const palette_t pal, uint16_t *out, int out_max) {
    uint8_t n = 0;
    for (uint8_t row = 0; row < 3; row++) {
        for (uint8_t col = 0; col < 4; col++) {
            uint16_t v = pal[row][col];

            bool dup = false;
            for (int i = 0; i < n; i++) {
                if (out[i] == v) { dup = true; break; }
            }
            if (!dup) {
                if (n < out_max) out[n++] = v;
                else return n;
            }
        }
    }
    return n;
}

static void ig_get_palette_text(char *out, size_t out_sz) {
    if (!out_sz) return;

    // keep Auto thin
    if (manual_palette_selected < 0) {
        snprintf(out, out_sz, "Auto");
        return;
    }
    uint8_t palette_num = manual_palette_selected + 1;
    // Without the shared palette buffer (NULL outside gameplay) we can't sample
    // swatch colors — just show the number.
    if (!palette) { snprintf(out, out_sz, "%d", palette_num); return; }
    // Build colored swatches using LVGL recolor tags: #RRGGBB text#
    static uint16_t cols[MAX_PALETTE_SWATCH];
    uint8_t n = collect_unique_rgb565(*palette, cols, MAX_PALETTE_SWATCH);

    // Example output: "3 #ffcc00 |##00aaff |##000000 |#"
    size_t w = 0;
    int wrote = snprintf(out + w, (w < out_sz) ? (out_sz - w) : 0, "%d ", palette_num);
    if (wrote < 0) { out[0] = 0; return; }
    w += (size_t)wrote;

    for (int i = 0; i < n; i++) {
        uint8_t r, g, b;
        rgb565_to_rgb888(cols[i], &r, &g, &b);

        // each bar is colored "|"
        wrote = snprintf(out + w, (w < out_sz) ? (out_sz - w) : 0,
                         "#%02x%02x%02x |#", r, g, b);
        if (wrote < 0) break;
        w += (size_t)wrote;

        // optional spacing (keeps it readable)
        if (i != (n - 1)) {
            if (w + 2 < out_sz) { out[w++] = ' '; out[w] = 0; }
        }
    }

    // Make sure we don't end on a half tag if it clipped
    out[out_sz - 1] = 0;
}

// ================================================================
// Missing decrement for palette (since you wanted left/right)
// ================================================================
static void in_game_prev_color_palette(void) {
    // cycle previous: -1 <- 0 <- 1 ... 12 <- -1
    if (manual_palette_selected > -1) manual_palette_selected--;
    else manual_palette_selected = 12;

    if (manual_palette_selected != -1) {
        if (palette) manual_assign_palette(*palette, manual_palette_selected);
    } else if (emu_active && palette && g_emu_sys == EMU_SYS_GB) {   // gb is GG state while GG runs
        char rom_title[16];
        auto_assign_palette(*palette, gb_colour_hash(&gb),gb_get_rom_name(&gb,rom_title));
    }
}
static void in_game_next_color_palette(void) {
    in_game_cycle_color_palette();
}

// ================================================================
// Run mode setters: guarantee mutual exclusivity and consistent side effects
// ================================================================
// Extreme battery save side-effects — called on every powersave enter/exit
// so no mode setter forgets them.
// ================================================================
#if ENABLE_EXTREME_BATTERY_SAVE
static void extreme_powersave_enter(void) {
    powersave_saved_button_brightness = button_led_duty_cycle;
    decrease_button_brightness(MAX_BRIGHTNESS);
#if ENABLE_ESP && ESP_BT_OFF_IN_POWERSAVE
    // Same reasoning as the audio rail cut below, one layer out: this is the mode
    // where main.c skips the entire audio block (see its run_mode guard), so
    // nothing is produced for the BT ring either. Leaving the link up would keep
    // the ESP and its radio powered to carry silence — the opposite of what this
    // mode exists for. Disconnect, remember the sink, power the ESP down;
    // extreme_powersave_exit() brings it all back. A sleep taken while still in
    // power-save deliberately leaves it down (see bt_link_resume).
    bt_link_suspend();
#endif
    gpio_write(IOX_AUDIO_EN, 0);
}
static void extreme_powersave_exit(void) {
    gpio_write(IOX_AUDIO_EN, 1);
    sleep_ms(10); // let LDO stabilise before DAC init
    setup_dac_after_rail_up();

    // setup_dac() unconditionally powers the speaker amp back on. The auto
    // headphone routing (in read_volume) only switches the speaker off on the
    // *edge* of headphones being inserted — but across a powersave toggle
    // prev_headphones_present still equals the current state, so that edge never
    // fires and the speaker plays alongside the headphones. Force a fresh
    // re-evaluation like a cold boot: detect now, then invert prev so the next
    // read_volume re-applies the correct routing. (Mirrors the same fix in
    // wakeup_and_start_peripherals(false); no-op in SPK+HP mode.)
    detect_headphones();
    prev_headphones_present = !headphones_present;

    // setup_dac() ends with both drivers powered and unmute_drivers()+unmute_dac(),
    // so the chip is unmuted no matter what it was before the rail went down. The
    // software mirror has to agree or the routing logic latches: read_volume()'s
    // "speaker back on" edge is gated on !is_muted, and power_on_drivers() picks
    // headphone-vs-speaker from headphones_present -- so a stale is_muted plus the
    // jack detect misreading (it is polled ~10ms after the DAC leaves soft reset,
    // inside its own debounce) can leave the class-D amp powered off with nothing
    // left to turn it back on until the volume wheel moves.
    is_muted = false;

    // Volume + mute state from the knob once it has settled: the pot is on the
    // rail we just raised, and an early read used to mute for good (audio.h
    // audio_volume_resync).
    audio_volume_resync();
    read_volume();
    button_led_duty_cycle = powersave_saved_button_brightness;
    pwm_set_chan_level(pwm_gpio_to_slice_num(GPIO_BUTTON_LED),
                      pwm_gpio_to_channel(GPIO_BUTTON_LED),
                      powersave_saved_button_brightness);
#if ENABLE_ESP && ESP_BT_OFF_IN_POWERSAVE
    // Re-power the ESP and start reconnecting the sink extreme_powersave_enter()
    // dropped. Async (see bt_link_resume): a mode toggle must not stall gameplay
    // for the ESP's ~500ms boot, so the game plays through the DAC re-inited just
    // above and swaps over to BT when the sink accepts.
    bt_link_resume();
#endif
#if AUDIO_EXIT_DIAG
    audio_path_dump("exit+0");
    g_audio_diag_due_us[0] = time_us_64() + 300000u;
    g_audio_diag_due_us[1] = time_us_64() + 1500000u;
#endif
}
#endif

// ================================================================
// Run mode setters: guarantee mutual exclusivity and consistent side effects
// ================================================================
static void ig_set_mode_normal(void) {
    if (run_mode == MODE_POWERSAVE) {
        underclock_cpu(false);
#if ENABLE_POWERSAVE_GRAM_HOLD
        // Re-lock the glass to the (now fast) DOTCLK stream — undoes the GRAM
        // self-refresh hold we used to hide the 180MHz refresh-rate flicker.
        lcd_hold_from_gram(false);
#endif
#if ENABLE_EXTREME_BATTERY_SAVE
        extreme_powersave_exit();
#endif
    }
    run_mode = MODE_NORMAL;
    g_core->set_frame_skip(false);
#if ENABLE_SOUND
    g_core->audio_reset_window(); // drop any half-built turbo merge window
#endif
}

static void ig_set_mode_turbo(void) {
    if (run_mode == MODE_POWERSAVE) {
        underclock_cpu(false);
#if ENABLE_POWERSAVE_GRAM_HOLD
        // Re-lock the glass to the live DOTCLK stream (see ig_set_mode_normal).
        lcd_hold_from_gram(false);
#endif
#if ENABLE_EXTREME_BATTERY_SAVE
        extreme_powersave_exit();
#endif
    }
    run_mode = MODE_TURBO;
    g_core->set_frame_skip(true);
    underclock_cpu(false);
}

static void ig_set_mode_powersave(void) {
    // GBA too (user 2026-11-25: every feature, slow is fine): at
    // POWERSAVE_CLOCK_KHZ Emerald runs at ~80% speed, silent, drawing every
    // other frame.
    // If we were turbo, we’re switching modes anyway. Just force powersave behavior.
    run_mode = MODE_POWERSAVE;
    underclock_cpu(true);
#if ENABLE_POWERSAVE_GRAM_HOLD
    // At 180MHz the scanvideo pixel clock (locked to a boot-time divider) halves
    // the DPI refresh to ~60Hz, which the glass can show as flicker. Latch the panel
    // onto its internal-oscillator GRAM self-refresh (DM=0): core1/DPI keeps
    // writing live frames into GRAM (BYPASS=0), but the glass refreshes from GRAM
    // on its own stable clock, so the slow DOTCLK no longer drives the visible
    // refresh. Re-locked to DOTCLK on exit in ig_set_mode_normal/turbo. Disabled by
    // default — trades flicker for scroll tearing (see ENABLE_POWERSAVE_GRAM_HOLD).
    lcd_hold_from_gram(true);
#endif
#if ENABLE_EXTREME_BATTERY_SAVE
    extreme_powersave_enter();
#endif
    g_core->set_frame_skip(true);
#if ENABLE_SOUND
    g_core->audio_reset_window(); // drop any half-built turbo merge window
#endif
}

// Replace your toggles with these (or call these inside them)
static void ig_toggle_fast_forward(void) {
    if (run_mode == MODE_TURBO) ig_set_mode_normal();
    else ig_set_mode_turbo(); // this implicitly disables powersave
}

static void ig_toggle_battery_save(void) {
    if (run_mode == MODE_POWERSAVE) ig_set_mode_normal();
    else ig_set_mode_powersave(); // this implicitly disables turbo
}

// ================================================================
// Shared options-list draw (9 visible items, paging).
// One renderer for every ig_menu_item_t menu — in-game (green), now-playing
// (blue) and the Settings app — differing only by the selection accent color.
// ================================================================
#define IG_MENU_ACCENT 0x33CC66   // in-game selection highlight (green)

static void draw_options_list(lv_obj_t *list,
                              const ig_menu_item_t *items,
                              int item_count,
                              int selected,
                              int page_start,
                              uint32_t accent_hex)
{
    lv_obj_clean(list);

    for (int i = 0; i < IG_VISIBLE_ITEMS && (i + page_start) < item_count; i++) {
        int idx = i + page_start;

        const char *label = items[idx].label ? items[idx].label : "";

        static char value[64];
        value[0] = '\0';
        if (items[idx].get_value_text) items[idx].get_value_text(value, sizeof(value));

        lv_obj_t *row_obj = lv_list_add_text(list, ""); // create label
        lv_obj_set_style_text_font(row_obj, LV_FONT_DEFAULT, 0);
        lv_obj_set_style_bg_color(row_obj, lv_color_hex(0xFFFFFF), 0);

        // Format directly into LVGL-managed memory
        if (value[0]) lv_label_set_text_fmt(row_obj, "%s  %s", label, value);
        else          lv_label_set_text_fmt(row_obj, "%s", label);

        // Colors (Sleep stays red as a destructive-action cue; harmless on
        // menus that have no Sleep item).
        bool is_sleep = (items[idx].action == IG_ACT_SLEEP);
        lv_obj_set_style_text_color(row_obj, is_sleep ? lv_color_hex(0xFF0000) : lv_color_black(), 0);

        if (idx == selected) {
            lv_obj_set_style_bg_color(row_obj, lv_color_hex(accent_hex), LV_PART_MAIN);
            ui_label_marquee(row_obj, true, LV_LABEL_LONG_CLIP);
            // Curve the top/bottom of the bar at the ends of the menu.
            ui_list_row_edges(row_obj, idx == 0, idx == (item_count - 1),
                              lv_color_hex(accent_hex));
        } else {
            lv_obj_set_width(row_obj, DISP_HOR_RES - 30);
            ui_label_marquee(row_obj, false, LV_LABEL_LONG_CLIP);
        }

        lv_label_set_recolor(row_obj, true);
    }
}

static inline void draw_in_game_options_list(lv_obj_t *list,
                                             const ig_menu_item_t *items,
                                             int item_count,
                                             int ig_selected,
                                             int ig_page_start)
{
    draw_options_list(list, items, item_count, ig_selected, ig_page_start, IG_MENU_ACCENT);
}

static void ig_update_hints(const ig_menu_item_t *it, lv_obj_t *hint_left, lv_obj_t *hint_right,
                            bool in_sub_page) {
    // Left hint = what A does
    // Right hint = what B does: close the menu at the top level, step back out
    // of a sub-page otherwise.
    lv_label_set_text(hint_right, in_sub_page ? "B: Back" : "B: Exit Menu");

    // The Exit Game row is a VALUE row (L/R picks Save / No Save), but what
    // matters under the thumb is that A leaves the game.
    if (it->action == IG_ACT_EXIT_GAME) {
        lv_label_set_text(hint_left, "A: Exit");
        return;
    }

    switch (it->type) {
        case IG_ITEM_ACTION: lv_label_set_text(hint_left,  "A: Select"); break;
        case IG_ITEM_TOGGLE: lv_label_set_text(hint_left,  "A: Toggle"); break;
        case IG_ITEM_SLIDER: lv_label_set_text(hint_left,  "L/R: -/+"); break;
        case IG_ITEM_VALUE:  lv_label_set_text(hint_left,  "L/R: -/+");  break;
        default:             lv_label_set_text(hint_left,  ""); break;
    }
}
static uint8_t ig_selected = 0;
static uint8_t ig_page_start = 0;

static ig_menu_item_t *menu_items = NULL;
static uint8_t menu_count = 0;

// Max rows on any one page of the FULL in-game menu (allocation size: the one
// buffer is rebuilt for whichever page is showing). The root page is the
// largest -- 16 with ENABLE_ESP (More Options is 10: GBA's 10:9 View + Zoom). Bump if you add rows.
#define IG_MENU_MAX 16

// --- Exit Game: one row, L/R picks what the exit does, A exits. ---
// Reset to Save on every open (in_game_menu()), so the destructive choice is
// never left armed from a previous visit.
//
// RIGHT-aligned, "<...>" like Music's Navigation row: the label's padding puts
// "<No Save>" at 129px, and the 6 leading spaces (18px = the 17px "No " gap
// to within the 3px a space resolves) end "<Save>" at 130px. Both measured
// with tools/menu_width.py; re-measure on a font change.
static bool ig_exit_nosave = false;
static void ig_get_exit_game_text(char *out, size_t out_sz) {
    snprintf(out, out_sz, "%s", ig_exit_nosave ? "<No Save>" : "      <Save>");
}
static void ig_toggle_exit_nosave(void) {
    ig_exit_nosave = !ig_exit_nosave;
}

// The night-profile page, shared by the in-game menu's "Night ->" and the
// Settings app's "Night ->" so the rows (and their padding) live in one place.
// Not in the now-playing menu. Night Warmth tints the GBC image only, while the
// night profile is active (rides the night shift).
static int night_build_menu_items(ig_menu_item_t *out, int out_max) {
    int i = 0;
    #define NIGHT_PUT(it) do { if (i < out_max) out[i] = (it); i++; } while (0)
    NIGHT_PUT(((ig_menu_item_t){
        "Night Mode        ", IG_ITEM_VALUE, ig_get_night_mode_text,
        night_mode_next, night_mode_prev, night_mode_next, IG_ACT_NONE }));
    NIGHT_PUT(((ig_menu_item_t){
        "Night Start         ", IG_ITEM_VALUE, ig_get_night_start_text,
        night_start_inc, night_start_dec, night_start_inc, IG_ACT_NONE }));
    NIGHT_PUT(((ig_menu_item_t){
        "Night End           ", IG_ITEM_VALUE, ig_get_night_end_text,
        night_end_inc, night_end_dec, night_end_inc, IG_ACT_NONE }));
    NIGHT_PUT(((ig_menu_item_t){
        "Night Warmth   ", IG_ITEM_SLIDER, ig_get_night_warmth_text,
        night_warmth_inc, night_warmth_dec, night_warmth_inc, IG_ACT_NONE }));
    #undef NIGHT_PUT
    return i;
}

// Build one page of the in-game menu into a caller-provided array. Returns the count.
//
// scope == MENU_SCOPE_FULL  -> the live in-game menu, ONE page at a time:
//                              ROOT, or a "... ->" sub-page (More Options --
//                              which also holds the gesture and picture
//                              rows -- or Night).
// scope == MENU_SCOPE_PREFS -> `page` is ignored: every page's persistent
//                              emulation prefs flattened into one list (Auto
//                              Load, Tilt Left+A, CRT, Palette, Wash Out), shown
//                              under the Settings app's "Game Settings ->" when
//                              no game is running. (Night lives under the
//                              Settings app's own "Night ->".)
//
// Both scopes draw their rows from this single list, so editing/adding a row
// here updates the live menu and the Settings sub-screen together.
static int ig_build_menu_items(ig_menu_item_t *out, int out_max, menu_scope_t scope,
                               menu_page_t page) {
    const bool full = (scope == MENU_SCOPE_FULL);
    if (full && page == MENU_PAGE_NIGHT) return night_build_menu_items(out, out_max);

    int i = 0;
    #define IG_PUT(it) do { if (i < out_max) out[i] = (it); i++; } while (0)
    // LIVE(p): live-menu-only row on page p.  PREF(p): persistent row on page p
    // that the Settings app's flattened PREFS list shows too.
    #define LIVE(p) (full && page == (p))
    #define PREF(p) (!full || page == (p))

    // ================= ROOT =================
    if (LIVE(MENU_PAGE_ROOT)) IG_PUT(((ig_menu_item_t){
        "Display     ", IG_ITEM_SLIDER, ig_get_lcd_brightness_text,
        in_game_increase_lcd_brightness, in_game_decrease_lcd_brightness,
        in_game_increase_lcd_brightness, IG_ACT_NONE }));
    if (LIVE(MENU_PAGE_ROOT)) IG_PUT(((ig_menu_item_t){
        "Buttons    ", IG_ITEM_SLIDER, ig_get_btn_brightness_text,
        in_game_increase_button_brightness, in_game_decrease_button_brightness,
        in_game_increase_button_brightness, IG_ACT_NONE }));

    if (LIVE(MENU_PAGE_ROOT)) IG_PUT(((ig_menu_item_t){ "Save Game",       IG_ITEM_ACTION, NULL, NULL, NULL, in_game_save_game_no_hold, IG_ACT_NONE }));
    if (LIVE(MENU_PAGE_ROOT)) IG_PUT(((ig_menu_item_t){ "Save State",      IG_ITEM_ACTION, NULL, NULL, NULL, in_game_save_state, IG_ACT_NONE }));
    if (LIVE(MENU_PAGE_ROOT)) IG_PUT(((ig_menu_item_t){ "Load State",      IG_ITEM_ACTION, NULL, NULL, NULL, in_game_load_state, IG_ACT_NONE }));
    if (LIVE(MENU_PAGE_ROOT)) IG_PUT(((ig_menu_item_t){ "Load Auto State", IG_ITEM_ACTION, NULL, NULL, NULL, in_game_load_auto_state, IG_ACT_NONE }));
    if (LIVE(MENU_PAGE_ROOT)) IG_PUT(((ig_menu_item_t){ "Screenshot",      IG_ITEM_ACTION, NULL, NULL, NULL, in_game_screenshot, IG_ACT_NONE }));

    if (LIVE(MENU_PAGE_ROOT)) IG_PUT(((ig_menu_item_t){
        "Turbo                 ", IG_ITEM_TOGGLE, ig_get_fast_forward_text,
        ig_toggle_fast_forward, ig_toggle_fast_forward, ig_toggle_fast_forward, IG_ACT_NONE }));
    if (LIVE(MENU_PAGE_ROOT)) IG_PUT(((ig_menu_item_t){
        "Battery Saving   ", IG_ITEM_TOGGLE, ig_get_battery_save_text,
        ig_toggle_battery_save, ig_toggle_battery_save, ig_toggle_battery_save, IG_ACT_NONE }));

    if (LIVE(MENU_PAGE_ROOT)) IG_PUT(((ig_menu_item_t){ "More Options ->", IG_ITEM_ACTION, NULL, NULL, NULL, NULL, IG_ACT_PAGE_MORE }));
    if (LIVE(MENU_PAGE_ROOT)) IG_PUT(((ig_menu_item_t){ "Night ->",        IG_ITEM_ACTION, NULL, NULL, NULL, NULL, IG_ACT_PAGE_NIGHT }));
#if ENABLE_ESP
    // Live-menu only: the screen powers the ESP up/down and drives real connects,
    // so it has no meaning in the Settings app's offline PREFS slice. Sits directly
    // above Time & Battery, as in the Settings hub (Music has it under Clear Queue).
    if (LIVE(MENU_PAGE_ROOT)) IG_PUT(((ig_menu_item_t){
        "Bluetooth ->", IG_ITEM_ACTION, NULL, NULL, NULL, NULL, IG_ACT_BLUETOOTH }));
#endif
    // No "Sync Game Clock" row on purpose: gen2_clock_poll() keeps a Gen 2
    // game's clock on the system clock by itself, and a button for it read as
    // "you must do this every time you change the clock", which is the opposite
    // of what happens.
    if (LIVE(MENU_PAGE_ROOT)) IG_PUT(((ig_menu_item_t){
        "Time & Battery ->", IG_ITEM_ACTION, NULL, NULL, NULL, NULL, IG_ACT_TIME_BATTERY }));

    // One row instead of "Exit Game & Save" + "Exit Game w/o Save": L/R picks,
    // A exits. Value right-aligned -- see ig_get_exit_game_text().
    if (LIVE(MENU_PAGE_ROOT)) IG_PUT(((ig_menu_item_t){
        "Exit Game       ", IG_ITEM_VALUE, ig_get_exit_game_text,
        ig_toggle_exit_nosave, ig_toggle_exit_nosave, NULL, IG_ACT_EXIT_GAME }));
    if (LIVE(MENU_PAGE_ROOT)) IG_PUT(((ig_menu_item_t){ "Restart Game",      IG_ITEM_ACTION, NULL, NULL, NULL, NULL, IG_ACT_RESTART }));
    if (LIVE(MENU_PAGE_ROOT)) IG_PUT(((ig_menu_item_t){ "Sleep",        IG_ITEM_ACTION, NULL, NULL, NULL, NULL, IG_ACT_SLEEP }));

    // ================= More Options -> =================
    // Tilt D-Pad (this game only): OFF / L/R / L/R+U/D. Not when the game reads
    // the accelerometer itself (GB: MBC7 carts). Live menu only, so the Settings
    // app -- where no core is loaded -- never asks.
    if (LIVE(MENU_PAGE_MORE) && !g_core->uses_motion()) IG_PUT(((ig_menu_item_t){
        "Tilt D-Pad          ", IG_ITEM_VALUE, ig_get_tilt_dpad_text,
        ig_tilt_dpad_next, ig_tilt_dpad_prev, ig_tilt_dpad_next, IG_ACT_NONE }));
    if (PREF(MENU_PAGE_MORE)) IG_PUT(((ig_menu_item_t){
        "Auto Load State", IG_ITEM_TOGGLE, ig_get_auto_load_state_text,
        ig_toggle_auto_load_state, ig_toggle_auto_load_state, ig_toggle_auto_load_state, IG_ACT_NONE }));
    // Idle Check-In: "Still playing?" prompt after GAME_CHECKIN_TIMEOUT_US idle, then auto-sleep after GAME_CHECKIN_SLEEP_US.
    if (LIVE(MENU_PAGE_MORE)) IG_PUT(((ig_menu_item_t){
        "Idle Check-In      ", IG_ITEM_TOGGLE, ig_get_idle_checkin_text,
        ig_toggle_idle_checkin, ig_toggle_idle_checkin, ig_toggle_idle_checkin, IG_ACT_NONE }));

    // Gestures: Smart Sleep, Twist to Menu, Tilt Left+A.
    // Smart Sleep (universal): sleep when idle in a pocket (pointing down) or face down on a table.
    if (LIVE(MENU_PAGE_MORE)) IG_PUT(((ig_menu_item_t){
        "Smart Sleep       ", IG_ITEM_TOGGLE, ig_get_pocket_detect_text,
        ig_toggle_pocket_detect, ig_toggle_pocket_detect, ig_toggle_pocket_detect, IG_ACT_NONE }));
    // Twist to Menu (universal): a wrist-twist opens this menu (alt to SELECT+START).
    if (LIVE(MENU_PAGE_MORE)) IG_PUT(((ig_menu_item_t){
        "Twist to Menu   ", IG_ITEM_TOGGLE, ig_get_twistmenu_text,
        ig_toggle_twistmenu, ig_toggle_twistmenu, ig_toggle_twistmenu, IG_ACT_NONE }));
#if ENABLE_CAMERA_GESTURE
    // Tilt Left+A to SS (game only, so FULL + PREFS): portrait -> landscape-left + A = screenshot.
    if (PREF(MENU_PAGE_MORE)) IG_PUT(((ig_menu_item_t){
        "Tilt Left+A to SS", IG_ITEM_TOGGLE, ig_get_cam_screenshot_text,
        ig_toggle_cam_screenshot, ig_toggle_cam_screenshot, ig_toggle_cam_screenshot, IG_ACT_NONE }));
#endif

    // Picture: 10:9 View (GBA), CRT, Color Palette, Wash Out. None can reach the 85-87px toggle
    // column above -- each value is too wide (worst cases, max 130px a row):
    //   CRT + Wash Out share 61-62px ("Scanlines+BFI" 68px, "[||||||||||] 15/15" 66px)
    //   Color Palette sits at 82px  ("13 | | | | | |" 48px, rows at exactly 130px)
#if GBA_TALL_VIEW
    // GBA (Emerald) only, live menu only: the taller overworld, or the game's
    // own 160 lines. Toggle column (79px label, like Turbo / Twist to Menu).
    if (LIVE(MENU_PAGE_MORE) && g_emu_sys == EMU_SYS_GBA) IG_PUT(((ig_menu_item_t){
        "10:9 View          ", IG_ITEM_TOGGLE, ig_get_gba_tall_view_text,
        ig_toggle_gba_tall_view, ig_toggle_gba_tall_view, ig_toggle_gba_tall_view, IG_ACT_NONE }));
    // Zoom: the overworld at 1.5x / 2x; only while 10:9 View is on (its
    // gate: tall frames). Toggle column too ("Zoom" + 17 spaces
    // = 78px, tools/menu_width.py; the floor is ~2px off at 3px a space).
    if (LIVE(MENU_PAGE_MORE) && g_emu_sys == EMU_SYS_GBA && g_gba_tall_view) IG_PUT(((ig_menu_item_t){
        "Zoom                 ", IG_ITEM_VALUE, ig_get_gba_zoom_text,
        ig_gba_zoom_next, ig_gba_zoom_prev, ig_gba_zoom_next, IG_ACT_NONE }));
#endif
    if (PREF(MENU_PAGE_MORE)) IG_PUT(((ig_menu_item_t){
        "CRT            ", IG_ITEM_VALUE, ig_get_crt_mode_text,
        ig_cycle_crt_mode_next, ig_cycle_crt_mode_prev, ig_cycle_crt_mode_next, IG_ACT_NONE }));
    // GB only: the DMG colourisation palettes. Every other system draws its own
    // colours.
    if (PREF(MENU_PAGE_MORE) && g_emu_sys == EMU_SYS_GB) IG_PUT(((ig_menu_item_t){
        "Color Palette    ", IG_ITEM_VALUE, ig_get_palette_text,
        in_game_next_color_palette, in_game_prev_color_palette,
        in_game_next_color_palette, IG_ACT_NONE }));
    if (PREF(MENU_PAGE_MORE)) IG_PUT(((ig_menu_item_t){
        "Wash Out  ", IG_ITEM_SLIDER, ig_get_washout_text,
        in_game_increase_washout, in_game_decrease_washout,
        in_game_cycle_washout, IG_ACT_NONE }));

    #undef LIVE
    #undef PREF
    #undef IG_PUT
    return i;
}

// Rebuild menu_items for `page` (the one buffer serves every page).
static void ig_menu_build_page(menu_page_t page) {
    menu_count = (uint8_t)ig_build_menu_items(menu_items, IG_MENU_MAX, MENU_SCOPE_FULL, page);
}

static bool ig_menu_items_init_heap(void) {
    menu_items = (ig_menu_item_t *)malloc(IG_MENU_MAX * sizeof(*menu_items));
    if (!menu_items) { menu_count = 0; return false; }
    ig_menu_build_page(MENU_PAGE_ROOT);

    // The row count is not fixed any more -- "Sync Game Clock" only exists on a
    // Gen 2 cart, and the Bluetooth row is build-gated -- while ig_selected and
    // ig_page_start are statics that outlive a game. Carry a 27-row window into
    // a 26-row menu and the last page hangs one row off the end, which draws as
    // a blank line and corrects itself only once the user moves the selection.
    //
    // Re-clamp on every open. A no-op whenever the count has not changed, so it
    // costs nothing and does not disturb the position within a session.
    if (menu_count == 0) {
        ig_selected = 0;
        ig_page_start = 0;
        return true;
    }
    if (ig_selected >= menu_count) ig_selected = (uint8_t)(menu_count - 1);

    const uint8_t max_start = (menu_count > IG_VISIBLE_ITEMS)
                            ? (uint8_t)(menu_count - IG_VISIBLE_ITEMS) : 0;
    if (ig_page_start > max_start) ig_page_start = max_start;

    // Keep the cursor inside the window the clamp just moved.
    if (ig_selected < ig_page_start) {
        ig_page_start = ig_selected;
    } else if (ig_selected >= (uint8_t)(ig_page_start + IG_VISIBLE_ITEMS)) {
        ig_page_start = (uint8_t)(ig_selected - IG_VISIBLE_ITEMS + 1);
    }
    return true;
}

static void ig_menu_items_free_heap(void) {
    if (menu_items) {
        free(menu_items);
        menu_items = NULL;
    }
    menu_count = 0;
}


// Save the game + persist settings, then sleep the device (panel off, 20MHz,
// WFI until a button) and bring everything back on wake. Shared by the in-game
// menu's "Sleep" action and the idle "Still playing?" auto-sleep. Defined below.
static void ig_enter_sleep(void);

// Idle check-in: "Still playing?" After GAME_CHECKIN_TIMEOUT_US of no input the
// main loop calls this. It shows a full-screen prompt; any button press resumes
// the game, otherwise the device auto-sleeps after GAME_CHECKIN_SLEEP_US. Mirrors
// the in-game menu's LVGL bring-up/teardown so it overlays the game cleanly.
void ig_idle_checkin(void) {
    if (g_core->ui_begin) g_core->ui_begin();   // GBA: lvgl_fb / lv_buf1 (emu_core.h)
    g_in_game_menu = true;   // tells core1 / the rest of the system a GUI is up

    lv_deinit();
    if (lvgl_fb) {
        for (size_t i = 0; i < (lvgl_fb_bytes / 2); i++) {
            ((uint16_t*)lvgl_fb)[i] = 0x0000;   // black backdrop
        }
    }
    lv_init();

    static lv_disp_draw_buf_t draw_buf;
    lv_disp_draw_buf_init(&draw_buf, lv_buf1, NULL, DISP_HOR_RES * LV_BUF_LINES);

    lv_disp_drv_init(&disp_drv);
    disp_drv.hor_res = DISP_HOR_RES;
    disp_drv.ver_res = DISP_VER_RES;
    disp_drv.flush_cb = lvgl_flush_cb;
    disp_drv.draw_buf = &draw_buf;
    lv_disp_t *disp = lv_disp_drv_register(&disp_drv);
    (void)disp;

    lv_obj_t *scr = lv_scr_act();
    lv_obj_set_style_bg_color(scr, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);

    lv_obj_t *title = lv_label_create(scr);
    lv_label_set_text(title, "Still playing?");
    lv_obj_set_style_text_color(title, lv_color_white(), 0);
    lv_obj_align(title, LV_ALIGN_CENTER, 0, -8);

    lv_obj_t *hint = lv_label_create(scr);
    lv_label_set_text(hint, "Press any button");
    lv_obj_set_style_text_color(hint, lv_color_hex(0xAAAAAA), 0);
    lv_obj_align(hint, LV_ALIGN_CENTER, 0, 10);

    lv_tick_inc(1);
    lv_timer_handler();
    __atomic_store_n(&show_gui, true, __ATOMIC_RELEASE);

    uint64_t start_us = time_us_64();
    uint64_t last_lvgl_tick = start_us;

    // Baseline button levels (active-low). Nothing is held on entry (we only get
    // here after GAME_CHECKIN_TIMEOUT_US of no input),
    // so dismiss on the first press edge of any button.
    bool prev_a = true, prev_b = true, prev_up = true, prev_down = true;
    bool prev_left = true, prev_right = true, prev_start = true, prev_select = true;
    bool first_pass = true;

    while (1) {
        // Power switch off / low battery: bail out and let the main loop run its
        // own save + power-off path.
        if (!gpio_read(GPIO_SW_OUT) || low_power_shutdown) break;

        bool a = true, b = true, up = true, down = true, left = true, right = true, start = true;
        bool select_btn = gpio_read(GPIO_B_SELECT);
        if (!gpio_read(GPIO_IOX_nINT)) {
            read_io_expander_states(0);
            a     = gpio_read(IOX_B_A);
            b     = gpio_read(IOX_B_B);
            up    = gpio_read(IOX_B_UP);
            down  = gpio_read(IOX_B_DOWN);
            left  = gpio_read(IOX_B_LEFT);
            right = gpio_read(IOX_B_RIGHT);
            start = gpio_read(IOX_B_START);
        }

        if (!first_pass) {
            bool any_edge = pressed_edge(prev_a, a) || pressed_edge(prev_b, b) ||
                            pressed_edge(prev_up, up) || pressed_edge(prev_down, down) ||
                            pressed_edge(prev_left, left) || pressed_edge(prev_right, right) ||
                            pressed_edge(prev_start, start) || pressed_edge(prev_select, select_btn);
            if (any_edge) break;   // any button dismisses -> resume game
        }
        prev_a = a; prev_b = b; prev_up = up; prev_down = down;
        prev_left = left; prev_right = right; prev_start = start; prev_select = select_btn;
        first_pass = false;

        // Ignored long enough: auto-sleep (save + WFI until button), then resume.
        if (time_us_64() - start_us >= GAME_CHECKIN_SLEEP_US) {
            ig_enter_sleep();
            break;
        }

        uint64_t now = time_us_64();
        lv_tick_inc((uint32_t)((now - last_lvgl_tick) / 1000));
        last_lvgl_tick = now;
        lv_timer_handler();

        watchdog_update();
        sleep_ms(5);
        tight_loop_contents();
    }

    lv_deinit();
    sleep_ms(20);
    g_in_game_menu = false;
    __atomic_store_n(&show_gui, false, __ATOMIC_RELEASE);
    if (g_core->ui_end) g_core->ui_end();
}

void in_game_menu() {
    if (g_core->ui_begin) g_core->ui_begin();   // GBA: lvgl_fb / lv_buf1 (emu_core.h)
    g_in_game_menu = true;

    // Essential
    lv_deinit();

    if (lvgl_fb) {
        for (size_t i = 0; i < (lvgl_fb_bytes / 2); i++) {
            ((uint16_t*)lvgl_fb)[i] = 0xFFFF;
        }
    }

    // Create list
    lv_init();

    static lv_disp_draw_buf_t draw_buf;
    lv_disp_draw_buf_init(&draw_buf, lv_buf1, NULL, DISP_HOR_RES * LV_BUF_LINES);

    lv_disp_drv_init(&disp_drv);
    disp_drv.hor_res = DISP_HOR_RES;
    disp_drv.ver_res = DISP_VER_RES;
    disp_drv.flush_cb = lvgl_flush_cb;
    disp_drv.draw_buf = &draw_buf;

    lv_disp_t *disp = lv_disp_drv_register(&disp_drv);
    (void)disp;

    // Create a container to hold UI
    lv_obj_t *cont = lv_obj_create(lv_scr_act());
    lv_obj_set_size(cont, DISP_HOR_RES, DISP_VER_RES);
    lv_obj_center(cont);
    lv_obj_set_style_bg_color(cont, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_scrollbar_mode(cont, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_bg_color(lv_scr_act(), lv_color_hex(0xFFFFFF), 0);

    // === Options List ===
    lv_obj_t *list = ui_menu_list_create(cont);

    lv_obj_t *status_label;
    lv_obj_t *top_bar = create_top_bar(cont, &status_label);
    (void)top_bar;

    update_status_label(status_label);

    // === Bottom hint bar ===
    lv_obj_t *hint_left;
    lv_obj_t *hint_right;
    lv_obj_t *hint_bar = create_bottom_bar(cont, &hint_left, &hint_right);
    (void)hint_bar;

    ig_menu_items_init_heap();
    ig_exit_nosave = false;   // Exit Game always opens on "Save"

    // Which page is showing. ig_selected / ig_page_start (statics, kept across
    // opens) are the ROOT cursor; a sub-page gets a fresh cursor of its own, and
    // the root cursor stays on the "... ->" row that opened it, so B lands back
    // there. `sel` / `pg` point at whichever cursor is live.
    menu_page_t cur_page = MENU_PAGE_ROOT;
    uint8_t sub_sel = 0, sub_pg = 0;
    uint8_t *sel = &ig_selected, *pg = &ig_page_start;

    draw_in_game_options_list(list, menu_items, menu_count, *sel, *pg);
    ig_update_hints(&menu_items[*sel], hint_left, hint_right, false);

    ig_menu_action_t requested_action = IG_ACT_NONE;

    // Buttons (active-low levels)
    bool up = true, down = true, left = true, right = true, a = true, b = true, select_btn = true, start = true;
    bool prev_up = true, prev_down = true, prev_left = true, prev_right = true;
    menu_nav_hold_t nav_hold = {0};
    bool prev_a = true, prev_b = true, prev_start = true, prev_select = true;

    // B closes the menu on its LEVEL (as it always has) but only while armed:
    // backing out of a sub-page disarms it until B is released, otherwise the
    // same hold that left the page would close the whole menu.
    bool b_armed = true;

    // LVGL tick baseline (prevents huge first dt)
    static uint64_t last_lvgl_tick = 0;
    last_lvgl_tick = time_us_64();

    __atomic_store_n(&show_gui, true, __ATOMIC_RELEASE);

    while (1) {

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

        bool iox_nint = gpio_read(GPIO_IOX_nINT);
        select_btn = gpio_read(GPIO_B_SELECT);

        if (!iox_nint) {
            read_io_expander_states(0);

            a     = gpio_read(IOX_B_A);
            b     = gpio_read(IOX_B_B);
            up    = gpio_read(IOX_B_UP);
            down  = gpio_read(IOX_B_DOWN);
            left  = gpio_read(IOX_B_LEFT);
            right = gpio_read(IOX_B_RIGHT);
            start = gpio_read(IOX_B_START);
        }

        // Exit menu on power switch out, low power shutdown, or an action that
        // asked to close (Save Game, Screenshot).
        if (!gpio_read(GPIO_SW_OUT) || low_power_shutdown || g_request_exit_menu) {
            sleep_ms(10);
            break;
        }

        // B: step back out of a sub-page to the row that opened it, or close
        // the menu from the root.
        if (b) b_armed = true;
        bool back_edge = false;
        if (!b && b_armed) {
            if (cur_page == MENU_PAGE_ROOT) {
                sleep_ms(10);
                break;
            }
            cur_page = MENU_PAGE_ROOT;
            ig_menu_build_page(MENU_PAGE_ROOT);
            sel = &ig_selected;
            pg  = &ig_page_start;
            b_armed = false;
            back_edge = true;
            nav_hold.dir = 0;
        }

        // ============================================================
        // Input edges (active-low)
        // ============================================================
        bool up_edge    = pressed_edge(prev_up, up);
        bool down_edge  = pressed_edge(prev_down, down);
        bool left_edge  = pressed_edge(prev_left, left);
        bool right_edge = pressed_edge(prev_right, right);
        bool a_edge     = pressed_edge(prev_a, a) && !back_edge;

        // Move selection: a press wraps, holding repeats (stops at the ends).
        // Page swaps and back-outs clear `nav_hold`, so a held direction never
        // carries into the new page.
        int nsel = menu_nav_next(&nav_hold, *sel, menu_count, up_edge, down_edge, up, down);
        bool nav_moved = (nsel != *sel);
        if (nav_moved) {
            *sel = (uint8_t)nsel;
            *pg  = (uint8_t)menu_nav_page(nsel, *pg);
        }
        int max_page_start = (menu_count > IG_VISIBLE_ITEMS) ? (menu_count - IG_VISIBLE_ITEMS) : 0;
        if (*pg > max_page_start) *pg = (uint8_t)max_page_start;


        ig_menu_item_t *it = &menu_items[*sel];

        // Adjust current item
        const bool tall_view_was = g_gba_tall_view;   // (Zoom's row comes and goes with 10:9 View)
        if (left_edge && it->dec)  it->dec();
        if (right_edge && it->inc) it->inc();

        // A action
        if (a_edge) {
            menu_page_t open_page = menu_page_for_action(it->action);
            if (open_page != MENU_PAGE_ROOT) {
                // "... ->": swap this list over to the sub-page.
                cur_page = open_page;
                ig_menu_build_page(open_page);
                sub_sel = 0;
                sub_pg  = 0;
                sel = &sub_sel;
                pg  = &sub_pg;
                it  = &menu_items[*sel];
                nav_hold.dir = 0;
            } else if (it->action == IG_ACT_EXIT_GAME) {
                requested_action = ig_exit_nosave ? IG_ACT_EXIT_NOSAVE : IG_ACT_EXIT_SAVE;
                break;
            } else if (it->type == IG_ITEM_ACTION) {
                if (it->action == IG_ACT_TIME_BATTERY) {
                    // Inline sub-screen: reuses the same list + bars, returns here.
                    run_settings_screen(list, hint_left, hint_right, IG_MENU_ACCENT);
#if ENABLE_ESP
                } else if (it->action == IG_ACT_BLUETOOTH) {
                    run_bt_screen(list, hint_left, hint_right, IG_MENU_ACCENT);
#endif
                } else if (it->action != IG_ACT_NONE) {
                    requested_action = it->action;
                    break;
                } else if (it->press_a) {
                    it->press_a();
                }
            } else {
                if (it->press_a) it->press_a();
            }
        }

        // 10:9 View toggled: the page again, with or without Zoom's row (below
        // 10:9 View's, so the selection stays on the row just toggled)
        if (g_gba_tall_view != tall_view_was) {
            ig_menu_build_page(cur_page);
            if (*sel >= menu_count) *sel = (uint8_t)(menu_count ? menu_count - 1 : 0);
            const uint8_t max_pg = menu_count > IG_VISIBLE_ITEMS ? (uint8_t)(menu_count - IG_VISIBLE_ITEMS) : 0;
            if (*pg > max_pg) *pg = max_pg;
        }

        // Redraw only if something changed
        if (nav_moved || left_edge || right_edge || a_edge || back_edge) {
            it = &menu_items[*sel];
            draw_in_game_options_list(list, menu_items, menu_count, *sel, *pg);
            ig_update_hints(it, hint_left, hint_right, cur_page != MENU_PAGE_ROOT);
        }

        // Save states for edge detection
        prev_up = up; prev_down = down; prev_left = left; prev_right = right;
        prev_a = a; prev_b = b; prev_start = start; prev_select = select_btn;

        // LVGL tick
        uint64_t now = time_us_64();
        uint64_t dt_ms = (now - last_lvgl_tick) / 1000;
        last_lvgl_tick = now;

        lv_tick_inc((uint32_t)dt_ms);
        lv_timer_handler();

        watchdog_update();
        sleep_ms(5);
        tight_loop_contents();
    }

    lv_deinit();
    ig_menu_items_free_heap();
    sleep_ms(20);

#if UNDERCLOCK_IN_GAME_MENU
    underclock_cpu(false);
#endif

    // Handle requested_action however you prefer:
    // - IG_ACT_EXIT_SAVE: save battery + exit to ROM selector
    // - IG_ACT_EXIT_NOSAVE: exit without saving
    // - IG_ACT_SLEEP: enter sleep mode
    //
    // For now, just example stubs:
    if (requested_action == IG_ACT_EXIT_SAVE) {
        in_game_save_auto_state(true);
        in_game_save_game(false);
        g_request_exit_to_rom_selector = true;
    } else if (requested_action == IG_ACT_EXIT_NOSAVE) {
#if ENABLE_SDCARD
        // A nap this session only wrote a backup (sd.h g_save_to_sleep_backup);
        // dropping it leaves the card exactly as the last real save left it.
        sleep_backup_discard(true, true, false);
#endif
        g_request_exit_to_rom_selector = true;
    } else if (requested_action == IG_ACT_RESTART) {
        // Power-cycle the cart: main.c re-runs gb_init/gb_reset on the ROM
        // already in PSRAM. Cart RAM (the live battery save) is deliberately
        // kept, exactly like pulling the power on real hardware.
        //
        // Flush cart RAM to the .sav FIRST. Keeping the block in memory is not
        // enough on its own: the cold-booted game re-reads that SRAM, and a game
        // that decides the contents are inconsistent will re-initialise them —
        // and then power-off happily writes those wiped bytes over the .sav.
        // Committing here means the pre-restart save is on the card before any
        // of that can happen.
        in_game_save_game(false);
        g_request_restart_rom = true;
    } else if (requested_action == IG_ACT_SLEEP) {
        // Save + sleep (panel off, 20MHz, WFI until a button) then resume.
        ig_enter_sleep();
    }

    g_request_exit_menu = false;
    g_in_game_menu = false;
    __atomic_store_n(&show_gui, false, __ATOMIC_RELEASE);
    if (g_core->ui_end) g_core->ui_end();
}

// Sleep's save: a crash backup, not a commit (sd.h g_save_to_sleep_backup).
// The auto-state, the .sav and the picker frame go to sleep.sta / sleep.sav /
// sleep_exit.rgb565 beside the real files, and the resume pointer to the nap
// mark; the real ones stay where the last REAL save put them, so Exit w/o Save
// after a nap leaves nothing behind. Switched off asleep, the next boot makes
// them all real (sd.h sleep_nap_adopt).
static void ig_save_sleep_backup(void) {
#if ENABLE_CART_PORT
    // Play Cartridge: the save also lives on the cartridge, written back from
    // the real .sav (write_cart_ram_file). Keep the old commit-on-sleep there.
    if (cart_play_session_active()) {
        in_game_save_auto_state(true);
        in_game_save_game(true);
        return;
    }
#endif
    g_save_to_sleep_backup = true;
    g_core->save_state(0, true);
    g_core->save_battery(true);
    write_last_exit_screen_rgb565(true);
    g_save_to_sleep_backup = false;
    g_sleep_backup_sta = true;
    g_sleep_backup_sav = true;
    sleep_nap_mark_write(true);   // last: the mark means the nap above is all down
}

// Prototype is declared above (near in_game_menu) for ig_idle_checkin's use.
// Shared body for both the normal (button-wake) and pocket (leave-pocket-wake)
// sleep entries. `pocket` picks which sleep loop runs after the identical save +
// teardown; on wake both restore peripherals the same way.
static void ig_enter_sleep_impl(bool pocket) {
    uint16_t temp_lcd_led = lcd_led_duty_cycle;
    // sd busy handles lcd led turn off
#if LED_PHASE_OUT_PWR_DOWN
#  if ENABLE_EXTREME_BATTERY_SAVE
        uint16_t temp_button_led = (run_mode == MODE_POWERSAVE) ? powersave_saved_button_brightness : button_led_duty_cycle;
#  else
        uint16_t temp_button_led = button_led_duty_cycle;
#  endif
        uint16_t temp_pwr_led = pwr_led_duty_cycle;
        fade_out_leds_powerdown();
#endif

        // we want to shut down the lcd here first and not let save game or state do it because they don't turn off the button leds and i dont trust it
        // this allows us to keep the is lcd on check to prevent back to back shut down lcds
        // wake and start peripherals will turn it back on
        // this is a volatile area to be kept with care and thought of everything going on because there's a lot.
        // First pass: keep UI dark + SD-safe, but defer hard core1 reset to sleep_and_shutdown_peripherals().
        // No longer needed due to modularization and better state management in shutdown lcd calls
        // shutdown_lcd(true, true);

#if !LED_PHASE_OUT_PWR_DOWN
        // Turn the button LEDs off NOW, together with the LCD backlight (which the
        // SD save below cuts via set_sd_busy), instead of leaving them lit until the
        // later shutdown_lcd. Stash the real level first so the post-sleep wake can
        // still restore it — shutdown_lcd would otherwise re-capture the now-zero
        // value and the buttons would come back dark. (The LED_PHASE_OUT fade path
        // already fades everything off together, so this only applies otherwise.)
        uint16_t sleep_btn_led = button_led_duty_cycle;
        saved_button_brightness = sleep_btn_led;
        if (sleep_btn_led > 0) decrease_button_brightness(MAX_BRIGHTNESS);
#endif

#if ENABLE_SDCARD
        ig_save_sleep_backup();
#endif

#if LED_PHASE_OUT_PWR_DOWN
        save_system_settings_if_changed(temp_lcd_led, temp_button_led, temp_pwr_led, manual_palette_selected, wash_out_level, last_filename_raw, auto_load_state, crt_mode, battery_resume_pending, last_used_app, );
#else
# if TIE_PWR_LED_TO_LCD
        pwr_led_duty_cycle = temp_lcd_led;
# endif
#if ENABLE_EXTREME_BATTERY_SAVE
        uint16_t eff_btn_brightness = (run_mode == MODE_POWERSAVE) ? powersave_saved_button_brightness : saved_button_brightness;
#else
        uint16_t eff_btn_brightness = saved_button_brightness;
#endif
        save_system_settings_if_changed(temp_lcd_led, eff_btn_brightness, low_power ? prev_pwr_led_duty_cycle : pwr_led_duty_cycle, manual_palette_selected, wash_out_level, last_filename_raw, auto_load_state, crt_mode, battery_resume_pending, last_used_app, true);
#endif


        if (pocket) {
            sleep_and_shutdown_peripherals_pocket();
        } else {
            sleep_and_shutdown_peripherals();
        }

#if !LED_PHASE_OUT_PWR_DOWN
        // shutdown_lcd re-captured saved_button_brightness as 0 (the LEDs were
        // already off above); restore the real pre-sleep level so start_lcd brings
        // the button LEDs back on wake.
        saved_button_brightness = sleep_btn_led;
#endif

        // start back up everything
        wakeup_and_start_peripherals(false);

#if ENABLE_EXTREME_BATTERY_SAVE
        if (run_mode == MODE_POWERSAVE) {
            // start_lcd restored the button LEDs — re-suppress them for extreme
            // powersave. (The audio amp is now left off by wakeup_and_start_peripherals
            // itself in this mode, so no need to re-cut IOX_AUDIO_EN here.)
            decrease_button_brightness(MAX_BRIGHTNESS);
        }
#endif
}

static void ig_enter_sleep(void)        { ig_enter_sleep_impl(false); }
static void ig_enter_sleep_pocket(void) { ig_enter_sleep_impl(true);  }

// mp3_menu.h — In-menu overlay for the MP3 player.
// Triggered by START+SELECT. Uses Blue Cola color scheme.
// Included after in_game_menu.h, mp3.h, sd.h, audio.h in main.c.
#pragma once

#define MP3_MENU_ACCENT  0x0094E1   // Blue Cola accent (matches ACCENT_COLOR in mp3.h)
// Row count is computed at build time (mp3_menu_count) since it varies with
// ENABLE_EQ and the menu scope. See mp3_build_menu_items().
#define MP3_GAIN_MIN     80
#define MP3_GAIN_MAX     127

// ================================================================
// Value text getters
// ================================================================

static void mp3_get_shuffle_text(char *out, size_t sz) {
    snprintf(out, sz, "%s", g_shuffle_enabled ? "ON" : "OFF");
}

static void mp3_get_repeat_text(char *out, size_t sz) {
    static const char *names[] = { "Off", "Once", "Loop" };
    snprintf(out, sz, "%s", names[(int)g_repeat_mode % 3]);
}

static void mp3_get_lock_text(char *out, size_t sz) {
    snprintf(out, sz, "%s", g_buttons_locked ? "ON" : "OFF");
}

static void mp3_get_gain_text(char *out, size_t sz) {
    static char bar[32];
    make_slider_bar(bar, sizeof(bar),
                    g_analog_gain - MP3_GAIN_MIN,
                    MP3_GAIN_MAX  - MP3_GAIN_MIN, 10);
    snprintf(out, sz, "%s %d", bar, g_analog_gain);
}

static void mp3_get_3d_text(char *out, size_t sz) {
    snprintf(out, sz, "%s", g_3d_enabled ? "ON" : "OFF");
}

static void mp3_get_audio_mode_text(char *out, size_t sz) {
    static const char *names[] = { "Auto", "SPK+HP" };
    snprintf(out, sz, "%s", names[(int)audio_mode % 2]);
}

#if ENABLE_EQ
static void mp3_get_eq_text(char *out, size_t sz) {
    static const char *names[] = { "Flat", "Bass+", "Treble+", "V-Curve", "Vocal" };
    snprintf(out, sz, "%s", names[g_eq_preset % EQ_PRESET_COUNT]);
}
#endif

static void mp3_get_spk_gain_text(char *out, size_t sz) {
    static const char *names[] = { "6dB", "12dB", "18dB", "24dB" };
    snprintf(out, sz, "%s", names[g_spk_gain % 4]);
}

// ================================================================
// Controls
// ================================================================

static void mp3_toggle_shuffle(void) {
    g_shuffle_enabled       = !g_shuffle_enabled;
    g_shuffle_needs_rebuild = true;
}

static void mp3_repeat_inc(void) {
    g_repeat_mode = (repeat_mode_t)((g_repeat_mode + 1) % 3);
}
static void mp3_repeat_dec(void) {
    g_repeat_mode = (repeat_mode_t)((g_repeat_mode == 0) ? 2 : g_repeat_mode - 1);
}

static void mp3_toggle_lock(void) {
    g_buttons_locked = !g_buttons_locked;
    g_mp3_inactive   = g_buttons_locked;
}

// These same setters back both the live now-playing menu and the Settings
// app's "Music Settings ->" sub-screen. When music isn't the running app
// (is_mp3_app == false, e.g. editing from the home-screen Settings app) the
// audio codec isn't in a state to be poked, so we only update the g_* values;
// they persist to mp3.bin and are applied the next time Music launches. When
// music IS running the codec writes happen live, exactly as before.
static void mp3_gain_inc(void) {
    if (g_analog_gain < MP3_GAIN_MAX) { g_analog_gain++; if (is_mp3_app) set_gain(g_analog_gain); }
}
static void mp3_gain_dec(void) {
    if (g_analog_gain > MP3_GAIN_MIN) { g_analog_gain--; if (is_mp3_app) set_gain(g_analog_gain); }
}

static void mp3_toggle_3d(void) {
    g_3d_enabled = !g_3d_enabled;
    if (is_mp3_app) set_3d(g_3d_enabled ? 0x15 : 0x00, 0x00);
}

static void mp3_audio_mode_inc(void) {
    audio_mode = (audio_output_mode_t)((audio_mode + 1) % 2);
    if (is_mp3_app) apply_audio_mode();
}
static void mp3_audio_mode_dec(void) {
    audio_mode = (audio_output_mode_t)((audio_mode == 0) ? 1 : audio_mode - 1);
    if (is_mp3_app) apply_audio_mode();
}

#if ENABLE_EQ
// apply_eq_preset() also sets g_eq_preset; offline we set the value directly.
static void mp3_eq_set(eq_preset_t next) {
    if (is_mp3_app) apply_eq_preset(next);
    else            g_eq_preset = next;
}
static void mp3_eq_inc(void) {
    mp3_eq_set((eq_preset_t)((g_eq_preset + 1) % EQ_PRESET_COUNT));
}
static void mp3_eq_dec(void) {
    mp3_eq_set(g_eq_preset == EQ_FLAT ? (eq_preset_t)(EQ_PRESET_COUNT - 1) : (eq_preset_t)(g_eq_preset - 1));
}
#endif

// set_spk_driver_gain() also sets g_spk_gain; offline we set the value directly.
static void mp3_spk_gain_set(spk_gain_t next) {
    if (is_mp3_app) set_spk_driver_gain(next);
    else            g_spk_gain = next;
}
static void mp3_spk_gain_inc(void) {
    if (g_spk_gain < SPK_GAIN_24DB) mp3_spk_gain_set((spk_gain_t)(g_spk_gain + 1));
}
static void mp3_spk_gain_dec(void) {
    if (g_spk_gain > SPK_GAIN_6DB) mp3_spk_gain_set((spk_gain_t)(g_spk_gain - 1));
}

static void mp3_reset_audio_defaults(void) {
    g_analog_gain = ANALOG_GAIN;
    g_3d_enabled  = true;
    audio_mode    = AUDIO_AUTO;
    g_eq_preset   = EQ_FLAT;
    g_spk_gain    = SPK_GAIN_12DB;

    if (is_mp3_app) {
        set_gain(g_analog_gain);
        set_spk_driver_gain(g_spk_gain);
#if ENABLE_EQ
        apply_eq_preset(g_eq_preset);
#endif
        set_3d(0x15, 0x00);
        apply_audio_mode();
    }
}

// ================================================================
// Menu items
// ================================================================

static ig_menu_item_t *mp3_menu_items = NULL;
static int             mp3_menu_count = 0;   // rows actually built (scope-dependent)

// Upper bound on rows (allocation size), independent of ENABLE_EQ.
#define MP3_MENU_MAX 15

// Build the now-playing menu rows into a caller-provided array. Returns count.
//
// scope == MENU_SCOPE_FULL  -> the live now-playing menu (everything), used by
//                              open_mp3_menu() while music is playing.
// scope == MENU_SCOPE_PREFS -> the persistent audio prefs only (EQ, 3D, gains,
//                              output, reset), shown under the Settings app's
//                              "Music Settings ->" when music isn't running.
//
// Both scopes draw from this one list so a change here updates both places.
static int mp3_build_menu_items(ig_menu_item_t *out, int out_max, menu_scope_t scope) {
    int i = 0;
    const bool full = (scope == MENU_SCOPE_FULL);
    #define MP3_PUT(it) do { if (i < out_max) out[i] = (it); i++; } while (0)

    if (full) MP3_PUT(((ig_menu_item_t){
        "Display       ", IG_ITEM_SLIDER, ig_get_lcd_brightness_text,
        in_game_increase_lcd_brightness, in_game_decrease_lcd_brightness,
        in_game_increase_lcd_brightness, IG_ACT_NONE }));
    if (full) MP3_PUT(((ig_menu_item_t){
        "Buttons      ", IG_ITEM_SLIDER, ig_get_btn_brightness_text,
        in_game_increase_button_brightness, in_game_decrease_button_brightness,
        in_game_increase_button_brightness, IG_ACT_NONE }));
    if (full) MP3_PUT(((ig_menu_item_t){
        "Shuffle            ", IG_ITEM_TOGGLE, mp3_get_shuffle_text,
        mp3_toggle_shuffle, mp3_toggle_shuffle, mp3_toggle_shuffle, IG_ACT_NONE }));
    if (full) MP3_PUT(((ig_menu_item_t){
        "Repeat            ", IG_ITEM_VALUE, mp3_get_repeat_text,
        mp3_repeat_inc, mp3_repeat_dec, mp3_repeat_inc, IG_ACT_NONE }));
    if (full) MP3_PUT(((ig_menu_item_t){
        "Button Lock   ", IG_ITEM_TOGGLE, mp3_get_lock_text,
        mp3_toggle_lock, mp3_toggle_lock, mp3_toggle_lock, IG_ACT_NONE }));

    // --- Persistent audio prefs (FULL + PREFS) ---
#if ENABLE_EQ
    MP3_PUT(((ig_menu_item_t){
        "EQ Preset       ", IG_ITEM_VALUE, mp3_get_eq_text,
        mp3_eq_inc, mp3_eq_dec, mp3_eq_inc, IG_ACT_NONE }));
#endif
    MP3_PUT(((ig_menu_item_t){
        "3D Effect        ", IG_ITEM_TOGGLE, mp3_get_3d_text,
        mp3_toggle_3d, mp3_toggle_3d, mp3_toggle_3d, IG_ACT_NONE }));
    MP3_PUT(((ig_menu_item_t){
        "Analog Gain   ", IG_ITEM_SLIDER, mp3_get_gain_text,
        mp3_gain_inc, mp3_gain_dec, mp3_gain_inc, IG_ACT_NONE }));
    MP3_PUT(((ig_menu_item_t){
        "Speaker Gain ", IG_ITEM_VALUE, mp3_get_spk_gain_text,
        mp3_spk_gain_inc, mp3_spk_gain_dec, mp3_spk_gain_inc, IG_ACT_NONE }));
    MP3_PUT(((ig_menu_item_t){
        "Audio Output", IG_ITEM_VALUE, mp3_get_audio_mode_text,
        mp3_audio_mode_inc, mp3_audio_mode_dec, mp3_audio_mode_inc, IG_ACT_NONE }));
    MP3_PUT(((ig_menu_item_t){
        "Reset Audio  ", IG_ITEM_ACTION, NULL,
        mp3_reset_audio_defaults, NULL, mp3_reset_audio_defaults, IG_ACT_NONE }));

    // --- Shared system rows: live menu only (the Settings app owns these) ---
    if (full) MP3_PUT(((ig_menu_item_t){
        "Night Mode   ", IG_ITEM_VALUE, ig_get_night_mode_text,
        night_mode_next, night_mode_prev, night_mode_next, IG_ACT_NONE }));
    if (full) MP3_PUT(((ig_menu_item_t){
        "Night Start     ", IG_ITEM_VALUE, ig_get_night_start_text,
        night_start_inc, night_start_dec, night_start_inc, IG_ACT_NONE }));
    if (full) MP3_PUT(((ig_menu_item_t){
        "Night End      ", IG_ITEM_VALUE, ig_get_night_end_text,
        night_end_inc, night_end_dec, night_end_inc, IG_ACT_NONE }));
    if (full) MP3_PUT(((ig_menu_item_t){
        "Time & Battery ->", IG_ITEM_ACTION, NULL,
        NULL, NULL, NULL, IG_ACT_TIME_BATTERY }));

    #undef MP3_PUT
    return i;
}

static bool mp3_menu_items_init(void) {
    mp3_menu_items = (ig_menu_item_t *)malloc(MP3_MENU_MAX * sizeof(*mp3_menu_items));
    if (!mp3_menu_items) { mp3_menu_count = 0; return false; }
    mp3_menu_count = mp3_build_menu_items(mp3_menu_items, MP3_MENU_MAX, MENU_SCOPE_FULL);
    return true;
}

static void mp3_menu_items_free(void) {
    if (mp3_menu_items) { free(mp3_menu_items); mp3_menu_items = NULL; }
    mp3_menu_count = 0;
}

// ================================================================
// Draw — shared renderer with the Blue Cola accent.
// ================================================================

static inline void draw_mp3_options_list(lv_obj_t *list,
                                         const ig_menu_item_t *items,
                                         int item_count,
                                         int selected,
                                         int page_start)
{
    draw_options_list(list, items, item_count, selected, page_start, MP3_MENU_ACCENT);
}

// ================================================================
// Hints bar
// ================================================================

static void mp3_update_hints(const ig_menu_item_t *it,
                              lv_obj_t *hint_left, lv_obj_t *hint_right)
{
    lv_label_set_text(hint_right, "B: Close");
    switch (it->type) {
        case IG_ITEM_ACTION: lv_label_set_text(hint_left, "A: Open");   break;
        case IG_ITEM_TOGGLE: lv_label_set_text(hint_left, "A: Toggle"); break;
        case IG_ITEM_SLIDER: /* fall-through */
        case IG_ITEM_VALUE:  lv_label_set_text(hint_left, "L/R: -/+"); break;
        default:             lv_label_set_text(hint_left, "");          break;
    }
}

// ================================================================
// Main menu function — called from mp3.h on START+SELECT
// LVGL is already initialized; uses overlay container, no deinit/reinit.
// ================================================================

void open_mp3_menu(void) {
    __atomic_store_n(&show_gui, true, __ATOMIC_RELEASE);

    // Full-screen opaque overlay — sits on top of existing MP3 LVGL objects.
    lv_obj_t *overlay = lv_obj_create(lv_scr_act());
    lv_obj_set_size(overlay, DISP_HOR_RES, DISP_VER_RES);
    lv_obj_center(overlay);
    lv_obj_set_style_bg_color(overlay, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_scrollbar_mode(overlay, LV_SCROLLBAR_MODE_OFF);

    // Screen background
    lv_obj_set_style_bg_color(lv_scr_act(), lv_color_hex(0xFFFFFF), 0);

    // List (occupies most of screen, leaving room for top/bottom bars)
    lv_obj_t *list = lv_list_create(overlay);
    lv_obj_set_size(list, DISP_HOR_RES, DISP_VER_RES - 20);
    lv_obj_align(list, LV_ALIGN_TOP_MID, 0, 7);
    lv_obj_set_style_bg_color(list, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_color(list, lv_color_black(), 0);
    lv_obj_set_style_border_width(list, 0, 0);
    lv_obj_set_scrollbar_mode(list, LV_SCROLLBAR_MODE_OFF);

    // Top bar
    lv_obj_t *status_label;
    lv_obj_t *top_bar = create_top_bar(overlay, &status_label);
    (void)top_bar;
    update_status_label(status_label);

    // Bottom bar
    lv_obj_t *hint_left, *hint_right;
    lv_obj_t *hint_bar = create_bottom_bar(overlay, &hint_left, &hint_right);
    (void)hint_bar;

    // Populate menu
    mp3_menu_items_init();

    // Preserve cursor position across opens
    static uint8_t mp3_sel  = 0;
    static uint8_t mp3_page = 0;

    if (mp3_sel >= mp3_menu_count) mp3_sel = 0;   // guard stale cursor across builds
    draw_mp3_options_list(list, mp3_menu_items, mp3_menu_count, mp3_sel, mp3_page);
    mp3_update_hints(&mp3_menu_items[mp3_sel], hint_left, hint_right);

    // Button state (active-low: 0=pressed, 1=released)
    bool up=1, down=1, left=1, right=1, a=1, b=1;
    bool prev_up=1, prev_down=1, prev_left=1, prev_right=1, prev_a=1, prev_b=1;

    static uint64_t last_tick = 0;
    last_tick = time_us_64();

    // ================================================================
    // Input loop
    // ================================================================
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

        bool iox_nint = gpio_read(GPIO_IOX_nINT);
        if (!iox_nint) {
            read_io_expander_states(0);
            a     = gpio_read(IOX_B_A);
            b     = gpio_read(IOX_B_B);
            up    = gpio_read(IOX_B_UP);
            down  = gpio_read(IOX_B_DOWN);
            left  = gpio_read(IOX_B_LEFT);
            right = gpio_read(IOX_B_RIGHT);
        }

        // B, power switch, or low battery → exit
        if (!b || !gpio_read(GPIO_SW_OUT) || low_power_shutdown) {
            sleep_ms(10);
            break;
        }

        bool up_edge    = pressed_edge(prev_up,    up);
        bool down_edge  = pressed_edge(prev_down,  down);
        bool left_edge  = pressed_edge(prev_left,  left);
        bool right_edge = pressed_edge(prev_right, right);
        bool a_edge     = pressed_edge(prev_a,     a);

        // Navigation (wrap-around with paging)
        if (up_edge) {
            if (mp3_sel == 0) mp3_sel = mp3_menu_count - 1;
            else              mp3_sel--;
            if (mp3_sel < mp3_page)
                mp3_page = mp3_sel;
            else if (mp3_sel >= mp3_page + IG_VISIBLE_ITEMS)
                mp3_page = mp3_sel - (IG_VISIBLE_ITEMS - 1);
        }
        if (down_edge) {
            if (mp3_sel >= mp3_menu_count - 1) mp3_sel = 0;
            else                               mp3_sel++;
            if (mp3_sel < mp3_page)
                mp3_page = mp3_sel;
            else if (mp3_sel >= mp3_page + IG_VISIBLE_ITEMS)
                mp3_page = mp3_sel - (IG_VISIBLE_ITEMS - 1);
        }
        int max_page = (mp3_menu_count > IG_VISIBLE_ITEMS) ? (mp3_menu_count - IG_VISIBLE_ITEMS) : 0;
        if (mp3_page > (uint8_t)max_page) mp3_page = (uint8_t)max_page;

        ig_menu_item_t *it = &mp3_menu_items[mp3_sel];

        // Adjust slider / value items
        if (left_edge  && it->dec) it->dec();
        if (right_edge && it->inc) it->inc();

        // A press
        if (a_edge) {
            // Time & Battery → sub-screen: hand off the same list widget
            if (it->action == IG_ACT_TIME_BATTERY) {
                run_settings_screen(list, hint_left, hint_right, MP3_MENU_ACCENT);
                // Restore the menu into the same list and reset hints
                draw_mp3_options_list(list, mp3_menu_items, mp3_menu_count, mp3_sel, mp3_page);
                mp3_update_hints(it, hint_left, hint_right);
            } else if (it->press_a) {
                it->press_a();
            }
        }

        // Redraw on any input change
        if (up_edge || down_edge || left_edge || right_edge || a_edge) {
            draw_mp3_options_list(list, mp3_menu_items, mp3_menu_count, mp3_sel, mp3_page);
            mp3_update_hints(&mp3_menu_items[mp3_sel], hint_left, hint_right);
        }

        prev_up=up; prev_down=down; prev_left=left; prev_right=right;
        prev_a=a; prev_b=b;

        uint64_t now = time_us_64();
        uint64_t dt_ms = (now - last_tick) / 1000;
        last_tick = now;

        lv_tick_inc((uint32_t)dt_ms);
        lv_timer_handler();

        watchdog_update();
        sleep_ms(5);
        tight_loop_contents();
    }

    // Remove overlay — existing MP3 LVGL objects become visible again
    lv_obj_del(overlay);
    mp3_menu_items_free();
    sleep_ms(20);
}

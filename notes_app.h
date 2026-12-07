#ifndef NOTES_APP_H
#define NOTES_APP_H

// ============================================================================
// notes_app.h — the Notes home-screen app (APP_NOTES). docs/notes-app.md.
//
// Built so far:
//   phase 1  the launcher slot and the app shell
//   phase 3  the picker (§3): 3 cards a page, the + cell on page 1, page dots,
//            Start = sort (remembered), folders in and out (the top bar
//            always reads "Pico Pal"), the Note | Folder chooser on +
//   phase 4  the editor (§4): open a note or start a new one, line select
//            with the yellow highlight, the faux-bold title, word-wrapped
//            lines, the @ date editor, saving (on B, autosave, power-off)
//   phase 5  the on-screen keyboard (§5): typing in the editor with a caret,
//            Select -> "Hide Keyboard" (or hold Select), and naming a new
//            folder in the + card
//   phase 6  the Select menus (§6): Rename (folders), Archive / Unarchive,
//            Move to Folder ->, Delete (asked first) -- in the picker and the
//            editor; the night profile ticks inside the app
//   phase 7  USB and Bluetooth keyboards (§9, ext_keyboard.h): Keyboard ->
//            in the editor's menu; typing on one hides the tray ("hardware
//            typing", nu_ed_t.hw), Esc / B end it
// Still to come: the hardware pass, and the idle decision (doc: Decisions).
//
// Made of proven pieces, nothing new at the system level:
//   * session = Photos': power latched + watchdog armed for the whole app, the
//     card mounted once with sd_mount_retry(), ONE exit path for B and the
//     power switch (notes_exit, = photo_shutdown_and_reboot); a dead battery
//     takes gameplay's path instead (notes_power_off: save, then park)
//   * RAM = the Steps / G-Meter trick: LVGL draws into the idle GB framebuffers
//   * chrome = the ROM picker's: create_top_bar + create_bottom_bar in a
//     default-padded container (zeroing that padding pushes the bars off-screen
//     -- see step_app.h), ui_page_dots_* in the bottom rule, ui_label_marquee
//     for the selected title, menu_nav_next for Up/Down with hold-to-repeat,
//     draw_options_list for the menu
//   * text = LVGL's own line breaker (_lv_txt_get_next_line), so the editor's
//     rows are exactly the rows a wrapped label would draw
//   * logic = notes_model.h (the note, its edit ops), notes_kb.h (the
//     keyboard), notes_fs.h (the card) -- all three host-tested by
//     tools/notes_host/run_tests.sh
//
// Header-only; run_notes_app() is dispatched from main.c and never returns.
// Include AFTER sd.h, battery.h, rtc.h and in_game_menu.h (bars, power, LVGL
// glue, the clock, pressed_edge, menu_nav_next, draw_options_list).
// ============================================================================

// Every directory walk pets the watchdog per entry: a big folder must not
// outlast WATCHDOG_TIMEOUT_MS (2 s) while it lists.
#define NOTES_FS_TICK() watchdog_update()
#include "notes_fs.h"
#include "notes_kb.h"
#include "ext_keyboard.h"                    // USB / Bluetooth keyboards (§9)

#ifndef NOTES_LOOP_MS
#define NOTES_LOOP_MS 16
#endif

// ---- picker geometry (docs/notes-app.md §3.1) -------------------------------
// The body is the ROM list's nine 11 px rows, y = 22..120 on screen, split
// 0.5 pad / cell 2 / gap 1 / cell 2 / gap 1 / cell 2 / 0.5 pad.
#define NOTES_ROW          11
#define NOTES_BODY_Y       22                            // screen y of the body's top
#define NOTES_BODY_H       102                           // y 22..123, down to the bottom rule
#define NOTES_CARD_X       6
#define NOTES_CARD_W       (DISP_HOR_RES - 2 * NOTES_CARD_X)   // 148
#define NOTES_CARD_H       (2 * NOTES_ROW)               // two rows: title + date
#define NOTES_CARD_Y0      (NOTES_ROW / 2)               // the half-row of padding
#define NOTES_CARD_PITCH   (NOTES_CARD_H + NOTES_ROW)    // cell + one-row gap
#define NOTES_PER_PAGE     3
#define NOTES_CARD_RADIUS  4
#define NOTES_TEXT_X       5                             // text inset inside a card

// ---- editor geometry (§4.1) -------------------------------------------------
#define NE_TEXT_X          5                             // 5 px margins, 150 px of text
#define NE_TEXT_W          (DISP_HOR_RES - 2 * NE_TEXT_X)
#define NE_AUTOSAVE_US     (30ULL * 1000ULL * 1000ULL)   // §2.4: at most 30 s of typing lost
#define NE_BLINK_US        (500ULL * 1000ULL)            // the caret's blink

// ---- keyboard geometry (§5.1) -----------------------------------------------
// 4 + 4 tiles x 35 + 3 gaps x 4 + 4 = 160 across; the tray is 61 tall and
// takes the bottom bar's place: 3 pad, number row 12, 4 gap, 3 letter rows of
// 12 with 1 px between, 4 pad. The bottom pad was 2 until the first hardware
// run: a letter tile's outline then sat on the screen's last row, touching
// the black bezel (Peter: "a touch of pixel ... so the black line is not
// touching the black bezel"); 3 on the second, 4 at his ask after that.
#define NK_KEY_W           11
#define NK_KEY_H           12
#define NK_KEY_GAP         1
#define NK_TILE_W          (3 * NK_KEY_W + 2 * NK_KEY_GAP)
#define NK_TILE_GAP        4
#define NK_MARGIN          4
#define NK_TRAY_H          61
#define NK_TRAY_Y          (DISP_VER_RES - NK_TRAY_H)    // 83
#define NK_NUM_Y           3                             // inside the tray
#define NK_LET_Y           (NK_NUM_Y + NK_KEY_H + 4)
#define NK_BODY_H          (NK_TRAY_Y - NOTES_BODY_Y)    // 61: the text above the tray (5 rows)

#define NOTES_COL_CARD     0xF0F0F0
#define NOTES_COL_TEXT     0x101010
#define NOTES_COL_GREY     0x909090                      // dates, counts, the Archive
#define NOTES_COL_FOLDER   0xE0A000                      // folder glyph
#define NOTES_COL_BLUE     0x1E88E5                      // inner focus (chooser, date field, keys)
#define NOTES_COL_HILITE   0xFFE45C                      // the selected line: yellow highlighter
#define NK_COL_TRAY        0xB0B0B0                      // Peter: grey tray, white keys, black text

typedef struct {
    char            dir[NOTES_PATH_MAX];   // the folder on screen
    notes_list_t    list;
    bool            mounted;
    bool            listed;                // list is valid (the folder could be read)
    bool            by_name;               // sort: false = Date, true = Name
    int             sel;                   // row: 0 = the + cell, row r = entry r - 1
    int             chooser;               // -1 closed, 0 = Note, 1 = Folder
    bool            naming;                // typing a folder's name: a new one in the + card, or a Rename
    bool            renaming;              // ...the Rename of the selected folder (§6), on its own card
    int             naming_done;           // 0 typing, 1 = create / rename it, -1 = cancelled
    note_doc_t      fname;                 // the folder name being typed (line 0)
    char            rename_from[FF_MAX_LFN + 1];   // the folder being renamed, as it's called now
    lv_obj_t       *cont, *body, *status, *bar, *hint_l, *hint_r, *tray;
    ui_page_dots_t *dots;
    int             bar_pages;             // page count the bar's dots were built for
} notes_ui_t;

static notes_ui_t *s_nu;
static nk_state_t  s_nk;                   // the keyboard: one, shared by the editor and the folder name
static bool        s_nk_up;                // the tray is showing
static lv_obj_t   *s_caret;                // the caret on screen (NULL = none), for the blink
static uint64_t    s_caret_us;             // when it last blinked

static inline int nu_rows(void)  { return (int)s_nu->list.n + 1; }
static inline int nu_pages(void) { return (nu_rows() + NOTES_PER_PAGE - 1) / NOTES_PER_PAGE; }
static inline int nu_page(void)  { return s_nu->sel / NOTES_PER_PAGE; }
static inline bool nu_at_root(void) { return !nm_casecmp(s_nu->dir, NOTES_ROOT); }

// The way out for B and the power switch (the switch via notes_lights_down +
// the save + notes_power_off; a dead battery parks in notes_power_off instead).
// Unmount, let the card finish any write before Vcc can drop
// (sd_settle_for_power_off -- see project_sd_poweroff_settle), drop the latch
// and reboot to the home screen. On a switch-off, release_power() is the real
// power cut and the reboot only runs if Vcc didn't fall.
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

// Switch off / low battery (§2.4): the lights go down FIRST, the way
// gameplay's switch-off does it (main.c) -- button LEDs off at once, the
// backlight off via set_sd_busy (core1 parks too; there's nothing left to
// show), and the power LED left on as the "still saving" light until
// release_power() drops the rail. Less abrupt than everything going out at
// once at the end (Peter, 2026-12-01). The caller's save runs after this.
// A dead battery first shows the system's "Battery low" screen while the
// backlight is still on -- gameplay's order (main.c: "need this before
// everything else because sd busy will shut off lcd"). That tears LVGL down;
// nothing in the app draws again after this.
static void notes_lights_down(void) {
#if ENABLE_BAT_MONITORING
    if (low_power_shutdown) shutdown_screen(1500);
#endif
    decrease_button_brightness(MAX_BRIGHTNESS);
    set_sd_busy(true);
}

// ...then today's step total, as every other power-off does (it lives in RAM;
// the steps since its last save would be lost), and out. The panel is already
// dark, which step_counter_save() needs.
//
// A dead battery ends in gameplay's tail (main.c) instead of a reboot: with the
// switch still on, release_power() doesn't drop the rail (the latch is an OR),
// so the device parks in battery_dead_park() until the switch goes off (the
// rail drops) or a charger turns up (process_bat_percent reboots). The park
// sleeps 50 s at a time, so it must come AFTER the save, the release,
// watchdog_disable() and shutdown_peripherals() -- it used to run straight
// from nu_poll_system(), before any of them: the armed watchdog rebooted the
// device out of the park and the note's unsaved typing was lost.
static void notes_power_off(void) {
    step_counter_sample();
    step_counter_save();
#if ENABLE_BAT_MONITORING
    if (low_power_shutdown) {
        sd_card_t *pSD = sd_get_by_num(0);
        f_unmount(pSD->pcName);
        sd_settle_for_power_off();
        release_power();
        sleep_ms(1);
        watchdog_disable();
        shutdown_peripherals(true);
        sleep_ms(10);
        battery_dead_park();
        watchdog_reboot(0, 0, 0);               // only reached on the way out of the park
        while (1) tight_loop_contents();
    }
#endif
    notes_exit();
}

// ----------------------------------------------------------------- buttons --

typedef struct { bool up, down, left, right, a, b, start, select; } nu_btn_t;   // active-low levels

// The face buttons live on the IO expander and are re-read when it raises
// nINT (or when `force`); Select is a direct pin, read every time.
static void nu_btn_read(nu_btn_t *s, bool force) {
    if (force || !gpio_read(GPIO_IOX_nINT)) {
        read_io_expander_states(0);
        s->up    = gpio_read(IOX_B_UP);    s->down  = gpio_read(IOX_B_DOWN);
        s->left  = gpio_read(IOX_B_LEFT);  s->right = gpio_read(IOX_B_RIGHT);
        s->a     = gpio_read(IOX_B_A);     s->b     = gpio_read(IOX_B_B);
        s->start = gpio_read(IOX_B_START);
    }
    s->select = gpio_read(GPIO_B_SELECT);
}

#define NU_PRESSED(prev, cur, f) pressed_edge((prev).f, (cur).f)

// The keyboard logic (notes_kb.h) takes "held" booleans, not pin levels.
static nk_input_t nu_to_nk(const nu_btn_t *b) {
    nk_input_t i = { !b->up, !b->down, !b->left, !b->right, !b->a, !b->b, !b->start, !b->select };
    return i;
}

// ------------------------------------------------------------------ widgets --

static lv_obj_t *nu_label(lv_obj_t *parent, const char *text, uint32_t color) {
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, UI_FONT_10, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
    lv_label_set_text(l, text);
    return l;
}

// A label holding s[0..len) -- a slice of a longer buffer. NUL-terminate it in
// place for the copy lv_label_set_text makes, then put the byte back (never
// writing to a terminator that is already there, e.g. a string literal's).
static lv_obj_t *nu_label_n(lv_obj_t *parent, const char *s, uint32_t len, uint32_t color) {
    char *p = (char *)s;
    char keep = p[len];
    if (keep) p[len] = '\0';
    lv_obj_t *l = nu_label(parent, s, color);
    if (keep) p[len] = keep;
    return l;
}

static lv_coord_t nu_text_w(const char *s, lv_text_flag_t flag) {
    return lv_txt_get_width(s, (uint32_t)strlen(s), UI_FONT_10, 0, flag);
}

static lv_coord_t nu_text_wn(const char *s, uint32_t len, lv_coord_t ls) {
    return len ? lv_txt_get_width(s, len, UI_FONT_10, ls, LV_TEXT_FLAG_NONE) : 0;
}

// The caret (§4.3): a 1 px black bar, one row's text height. Its blink only
// flips the hidden flag -- never a relayout (the per-frame label lesson in
// step_app.h).
static void nu_caret(lv_obj_t *parent, lv_coord_t x, lv_coord_t y) {
    lv_obj_t *c = lv_obj_create(parent);
    lv_obj_remove_style_all(c);
    lv_obj_clear_flag(c, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_bg_color(c, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(c, LV_OPA_COVER, 0);
    lv_obj_set_size(c, 1, NOTES_ROW - 2);
    lv_obj_set_pos(c, x, y + 1);
    s_caret = c;
    s_caret_us = time_us_64();
}

static void nu_caret_blink(void) {
    if (!s_caret || time_us_64() - s_caret_us < NE_BLINK_US) return;
    s_caret_us = time_us_64();
    if (lv_obj_has_flag(s_caret, LV_OBJ_FLAG_HIDDEN)) lv_obj_clear_flag(s_caret, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(s_caret, LV_OBJ_FLAG_HIDDEN);
}

// Every redraw of the body starts here: the caret dies with the clean.
static void nu_body_clean(void) {
    s_caret = NULL;
    lv_obj_clean(s_nu->body);
}

static void nu_tick(void) {
    ext_kb_service();                        // USB host + BT keyboard; no-op without them
    nu_caret_blink();
    lv_tick_inc(NOTES_LOOP_MS);
    lv_timer_handler();
    sleep_ms(NOTES_LOOP_MS);
}

// ---------------------------------------------------------------- keyboard --
//
// The tray (§5.1) is ONE object that draws all 48 keys in its own draw event:
// no per-key objects. It redraws only when the keyboard's state changes.

// Shift, as 7-px alpha glyphs (UI_FONT_10 has none): hollow = off, solid =
// on (tapped, or armed by auto-capitals), solid on a bar = caps lock.
// ALPHA_4BIT, leftmost pixel in the high nibble, rows padded to whole bytes --
// the page-dot technique (sd.h), recoloured per key at draw time.
static const uint8_t nk_shift_off_map[] = {
    0x00, 0x0F, 0x00, 0x00,   0x00, 0xF0, 0xF0, 0x00,   0x0F, 0x00, 0x0F, 0x00,
    0xFF, 0x00, 0x0F, 0xF0,   0x00, 0xF0, 0xF0, 0x00,   0x00, 0xF0, 0xF0, 0x00,
    0x00, 0xFF, 0xF0, 0x00,
};
static const uint8_t nk_shift_on_map[] = {
    0x00, 0x0F, 0x00, 0x00,   0x00, 0xFF, 0xF0, 0x00,   0x0F, 0xFF, 0xFF, 0x00,
    0xFF, 0xFF, 0xFF, 0xF0,   0x00, 0xFF, 0xF0, 0x00,   0x00, 0xFF, 0xF0, 0x00,
    0x00, 0xFF, 0xF0, 0x00,
};
static const uint8_t nk_shift_lock_map[] = {
    0x00, 0x0F, 0x00, 0x00,   0x00, 0xFF, 0xF0, 0x00,   0x0F, 0xFF, 0xFF, 0x00,
    0xFF, 0xFF, 0xFF, 0xF0,   0x00, 0xFF, 0xF0, 0x00,   0x00, 0xFF, 0xF0, 0x00,
    0x00, 0xFF, 0xF0, 0x00,   0xFF, 0xFF, 0xFF, 0xF0,
};
static const lv_img_dsc_t nk_shift_off_img = {
    .header.cf = LV_IMG_CF_ALPHA_4BIT, .header.always_zero = 0, .header.w = 7, .header.h = 7,
    .data_size = sizeof(nk_shift_off_map), .data = nk_shift_off_map,
};
static const lv_img_dsc_t nk_shift_on_img = {
    .header.cf = LV_IMG_CF_ALPHA_4BIT, .header.always_zero = 0, .header.w = 7, .header.h = 7,
    .data_size = sizeof(nk_shift_on_map), .data = nk_shift_on_map,
};
static const lv_img_dsc_t nk_shift_lock_img = {
    .header.cf = LV_IMG_CF_ALPHA_4BIT, .header.always_zero = 0, .header.w = 7, .header.h = 8,
    .data_size = sizeof(nk_shift_lock_map), .data = nk_shift_lock_map,
};

static inline lv_coord_t nk_tile_x(int tc) { return NK_MARGIN + tc * (NK_TILE_W + NK_TILE_GAP); }

static void nk_draw_cb(lv_event_t *e) {
    lv_obj_t *obj = lv_event_get_target(e);
    lv_draw_ctx_t *ctx = lv_event_get_draw_ctx(e);
    lv_area_t o;
    lv_obj_get_coords(obj, &o);

    lv_draw_rect_dsc_t key, sel;
    lv_draw_rect_dsc_init(&key);
    key.bg_color = lv_color_white();
    key.bg_opa = LV_OPA_COVER;
    key.radius = 2;
    sel = key;
    sel.bg_color = lv_color_hex(NOTES_COL_BLUE);
    lv_draw_label_dsc_t ld;
    lv_draw_label_dsc_init(&ld);
    ld.font = UI_FONT_10;
    ld.align = LV_TEXT_ALIGN_CENTER;

    for (int tr = 0; tr < 2; tr++) {
        for (int tc = 0; tc < NK_TILE_COLS; tc++) {
            for (int kr = 0; kr < nk_tile_rows(tr); kr++) {
                for (int kc = 0; kc < 3; kc++) {
                    lv_area_t a;
                    a.x1 = o.x1 + nk_tile_x(tc) + kc * (NK_KEY_W + NK_KEY_GAP);
                    a.y1 = o.y1 + (tr == 0 ? NK_NUM_Y : NK_LET_Y + kr * (NK_KEY_H + NK_KEY_GAP));
                    a.x2 = a.x1 + NK_KEY_W - 1;
                    a.y2 = a.y1 + NK_KEY_H - 1;
                    bool on = s_nk.in_key && s_nk.tr == tr && s_nk.tc == tc && s_nk.kr == kr && s_nk.kc == kc;
                    lv_draw_rect(ctx, on ? &sel : &key, &a);
                    lv_color_t col = on ? lv_color_white() : lv_color_hex(NOTES_COL_TEXT);
                    const nk_key_t *k = nk_key_at(tr, tc, kr, kc);
                    if (k->kind == NK_SHIFT) {
                        const lv_img_dsc_t *img = s_nk.shift == NK_SHIFT_LOCK ? &nk_shift_lock_img
                                                : s_nk.shift == NK_SHIFT_OFF  ? &nk_shift_off_img
                                                                              : &nk_shift_on_img;
                        lv_draw_img_dsc_t id;
                        lv_draw_img_dsc_init(&id);
                        id.recolor = col;
                        id.recolor_opa = LV_OPA_COVER;      // alpha images take their colour from recolor
                        lv_area_t ia = { a.x1 + 2, a.y1 + 2, a.x1 + 2 + 6, a.y1 + 2 + img->header.h - 1 };
                        lv_draw_img(ctx, &id, &ia, img);
                        continue;
                    }
                    char buf[8];
                    const char *txt = buf;
                    switch (k->kind) {
                    case NK_LEFT:  txt = LV_SYMBOL_LEFT;     break;
                    case NK_RIGHT: txt = LV_SYMBOL_RIGHT;    break;
                    case NK_UP:    txt = LV_SYMBOL_UP;       break;
                    case NK_DOWN:  txt = LV_SYMBOL_DOWN;     break;
                    case NK_ENTER: txt = LV_SYMBOL_NEW_LINE; break;
                    default: {
                        int n = nm_utf8_encode(nk_key_cp(&s_nk, k), buf);
                        buf[n > 0 ? n : 0] = '\0';
                        break;
                    }
                    }
                    ld.color = col;
                    lv_area_t ta = a;
                    ta.y2 = ta.y1 + NOTES_ROW - 1;           // one text row, at the key's top
                    lv_draw_label(ctx, &ld, &ta, txt, NULL);
                }
            }
        }
    }

    // The tile under focus: a 1 px black outline with 1 px of air (§5.1), the
    // same mark as a selected card.
    lv_draw_rect_dsc_t ol;
    lv_draw_rect_dsc_init(&ol);
    ol.bg_opa = LV_OPA_TRANSP;
    ol.border_width = 1;
    ol.border_color = lv_color_black();
    ol.border_opa = LV_OPA_COVER;
    ol.radius = 4;
    lv_area_t t;
    t.x1 = o.x1 + nk_tile_x(s_nk.tc) - 2;
    t.x2 = t.x1 + NK_TILE_W + 3;
    t.y1 = o.y1 + (s_nk.tr == 0 ? NK_NUM_Y : NK_LET_Y) - 2;
    t.y2 = o.y1 + (s_nk.tr == 0 ? NK_NUM_Y + NK_KEY_H : NK_LET_Y + 3 * NK_KEY_H + 2 * NK_KEY_GAP) + 1;
    lv_draw_rect(ctx, &ol, &t);
}

// The tray is a child of the SCREEN, not of the app's container. The
// container is a theme "card", whose 2 px border is drawn AFTER its children
// (border_post), so on any child it paints a light frame over the child's
// edges -- invisible on the white UI, but a white line round the grey tray
// (Peter, 2026-12-01: "remove that white lvgl line border ... around the
// keyboard"). On the screen, created after the container, the tray draws
// above that border; the border everywhere else is untouched.
static void nk_tray_create(void) {
    lv_obj_t *t = lv_obj_create(lv_scr_act());
    lv_obj_remove_style_all(t);
    lv_obj_clear_flag(t, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(t, DISP_HOR_RES, NK_TRAY_H);
    lv_obj_set_pos(t, 0, NK_TRAY_Y);                     // screen pixels: flush with the bottom
    lv_obj_set_style_bg_color(t, lv_color_hex(NK_COL_TRAY), 0);
    lv_obj_set_style_bg_opa(t, LV_OPA_COVER, 0);
    lv_obj_add_event_cb(t, nk_draw_cb, LV_EVENT_DRAW_MAIN, NULL);
    lv_obj_add_flag(t, LV_OBJ_FLAG_HIDDEN);
    s_nu->tray = t;
}

// The tray takes the bottom bar's place while it's up (§5.1), and the text
// above it gets the room that's left.
static void nk_show(bool up) {
    s_nk_up = up;
    if (up) {
        lv_obj_clear_flag(s_nu->tray, LV_OBJ_FLAG_HIDDEN);
        if (s_nu->bar) lv_obj_add_flag(s_nu->bar, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(s_nu->tray);
    } else {
        lv_obj_add_flag(s_nu->tray, LV_OBJ_FLAG_HIDDEN);
        if (s_nu->bar) lv_obj_clear_flag(s_nu->bar, LV_OBJ_FLAG_HIDDEN);
    }
    lv_obj_set_height(s_nu->body, up ? NK_BODY_H : NOTES_BODY_H);
    lv_obj_invalidate(s_nu->tray);
}

// After a sub-screen ran its own loop: whatever is held now is not a press.
static void nk_resync(const nu_btn_t *live) {
    nk_input_t in = nu_to_nk(live);
    s_nk.prev = in;
    s_nk.sel_spent = in.select;
    s_nk.rep = 0;
}

// One card in slot 0..2 of the page. The selection mark is an OUTLINE outside
// the card (1 px of air, 1 px of black) -- the same mark the keyboard's tiles
// use, so "black outline = what you're on" holds across the app.
static lv_obj_t *nu_card(int slot, bool selected) {
    lv_obj_t *c = lv_obj_create(s_nu->body);
    lv_obj_remove_style_all(c);
    lv_obj_clear_flag(c, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(c, NOTES_CARD_W, NOTES_CARD_H);
    lv_obj_set_pos(c, NOTES_CARD_X, NOTES_CARD_Y0 + slot * NOTES_CARD_PITCH);
    lv_obj_set_style_bg_color(c, lv_color_hex(NOTES_COL_CARD), 0);
    lv_obj_set_style_bg_opa(c, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(c, NOTES_CARD_RADIUS, 0);
    if (selected) {
        lv_obj_set_style_outline_width(c, 1, 0);
        lv_obj_set_style_outline_pad(c, 1, 0);
        lv_obj_set_style_outline_color(c, lv_color_black(), 0);
        lv_obj_set_style_outline_opa(c, LV_OPA_COVER, 0);
    }
    return c;
}

// The card's first line: left-aligned, one row tall, clipped when idle and
// marqueed when selected (the list-row convention, ui_label_marquee).
static void nu_line1(lv_obj_t *card, lv_coord_t x, const char *text, uint32_t color, bool selected) {
    lv_obj_t *l = nu_label(card, text, color);
    lv_obj_set_pos(l, x, 1);
    lv_obj_set_size(l, NOTES_CARD_W - NOTES_TEXT_X - x, NOTES_ROW);
    ui_label_marquee(l, selected, LV_LABEL_LONG_CLIP);
}

// The card's second line: right-aligned grey (the @ date, or a folder's count).
static void nu_line2(lv_obj_t *card, const char *text) {
    lv_obj_t *l = nu_label(card, text, NOTES_COL_GREY);
    lv_obj_align(l, LV_ALIGN_TOP_RIGHT, -NOTES_TEXT_X, NOTES_ROW);
}

// The Note | Folder pills on the + card's second line (§3.5). The picked one
// is a blue pill (inner focus); both carry the same padding so the words
// don't shift as the pill moves.
static void nu_pills(lv_obj_t *c, int picked) {
    static const char *const words[2] = { "Note", "Folder" };
    for (int i = 0; i < 2; i++) {
        bool on = (picked == i);
        lv_obj_t *w = nu_label(c, words[i], on ? 0xFFFFFF : NOTES_COL_TEXT);
        lv_obj_set_style_pad_hor(w, 4, 0);
        if (on) {
            lv_obj_set_style_bg_color(w, lv_color_hex(NOTES_COL_BLUE), 0);
            lv_obj_set_style_bg_opa(w, LV_OPA_COVER, 0);
            lv_obj_set_style_radius(w, 3, 0);
        }
        lv_coord_t tw = nu_text_w(words[i], LV_TEXT_FLAG_NONE);
        lv_coord_t cx = NOTES_CARD_W * (1 + 2 * i) / 4;
        lv_obj_set_pos(w, cx - tw / 2 - 4, NOTES_ROW - 1);
    }
}

// A new folder's name being typed, on the + card's first line (§3.5): the
// folder glyph, the name, the caret. A name too long for the card shows the
// part around the caret.
static void nu_name_field(lv_obj_t *c) {
    lv_obj_t *icon = nu_label(c, LV_SYMBOL_DIRECTORY, NOTES_COL_FOLDER);
    lv_obj_set_pos(icon, NOTES_TEXT_X, 1);
    const lv_coord_t x0 = NOTES_TEXT_X + nu_text_w(LV_SYMBOL_DIRECTORY, LV_TEXT_FLAG_NONE) + 3;
    const lv_coord_t avail = NOTES_CARD_W - NOTES_TEXT_X - x0 - 2;
    const note_line_t *l = &s_nu->fname.ln[0];
    const uint32_t caret = s_nu->fname.caret;
    uint32_t start = 0, end = caret;
    while (start < caret && nu_text_wn(l->s + start, caret - start, 0) > avail)
        start = nm_utf8_next(l->s, l->len, start);
    while (end < l->len) {
        uint32_t nx = nm_utf8_next(l->s, l->len, end);
        if (nu_text_wn(l->s + start, nx - start, 0) > avail) break;
        end = nx;
    }
    if (end > start) {
        lv_obj_t *t = nu_label_n(c, l->s + start, end - start, NOTES_COL_TEXT);
        lv_obj_set_pos(t, x0, 1);
    }
    nu_caret(c, x0 + nu_text_wn(l->s + start, caret - start, 0), 1);
}

static void nu_plus_card(int slot, bool selected) {
    lv_obj_t *c = nu_card(slot, selected);
    if (s_nu->naming) {
        nu_name_field(c);
        nu_pills(c, 1);
        return;
    }
    if (s_nu->chooser < 0) {
        // A big "+", centred on its glyph box (not its line box, which is 29 px
        // in a 22 px card).
        const lv_font_t *f = UI_FONT_28;
        lv_font_glyph_dsc_t g;
        lv_coord_t y = 0;
        if (lv_font_get_glyph_dsc(f, &g, '+', 0))
            y = (NOTES_CARD_H - g.box_h) / 2 - (f->line_height - f->base_line - g.box_h - g.ofs_y);
        lv_obj_t *l = lv_label_create(c);
        lv_obj_set_style_text_font(l, f, 0);
        lv_obj_set_style_text_color(l, lv_color_hex(NOTES_COL_TEXT), 0);
        lv_label_set_text(l, "+");
        lv_obj_align(l, LV_ALIGN_TOP_MID, 0, y);
        return;
    }
    lv_obj_t *p = nu_label(c, "+", NOTES_COL_TEXT);   // the chooser: a small + above the pills
    lv_obj_align(p, LV_ALIGN_TOP_MID, 0, 0);
    nu_pills(c, s_nu->chooser);
}

static void nu_entry_card(int slot, uint32_t i, bool selected) {
    const notes_entry_t *e = &s_nu->list.e[i];
    const char *title = notes_list_title(&s_nu->list, i);
    lv_obj_t *c = nu_card(slot, selected);
    char buf[32];
    if (e->kind == NOTES_KIND_NOTE) {
        nu_line1(c, NOTES_TEXT_X, title, NOTES_COL_TEXT, selected);
        if (e->flags & NOTES_F_TOO_BIG) {
            snprintf(buf, sizeof(buf), "Too large");
        } else {
            notes_date_t d = { (uint16_t)(e->date_key / 10000u), (uint8_t)(e->date_key / 100u % 100u),
                               (uint8_t)(e->date_key % 100u) };
            if (notes_date_format(d, buf, sizeof(buf)) < 0) buf[0] = '\0';
        }
        nu_line2(c, buf);
        return;
    }
    bool arch = (e->kind == NOTES_KIND_ARCHIVE);
    if (selected && s_nu->renaming) {
        nu_name_field(c);                        // Rename (§6): the new-folder name field, on this card
    } else {
        uint32_t text_col = arch ? NOTES_COL_GREY : NOTES_COL_TEXT;
        lv_obj_t *icon = nu_label(c, LV_SYMBOL_DIRECTORY, arch ? NOTES_COL_GREY : NOTES_COL_FOLDER);
        lv_obj_set_pos(icon, NOTES_TEXT_X, 1);
        lv_coord_t iw = nu_text_w(LV_SYMBOL_DIRECTORY, LV_TEXT_FLAG_NONE);
        nu_line1(c, NOTES_TEXT_X + iw + 3, title, text_col, selected);
    }
    snprintf(buf, sizeof(buf), e->notes == 1 ? "1 note" : "%u notes", (unsigned)e->notes);
    nu_line2(c, buf);
}

// ------------------------------------------------------------------ chrome ---

static void nu_update_hints(void) {
    if (!s_nu->mounted) {
        lv_label_set_text(s_nu->hint_l, "No SD card");     // Photos' wording
        lv_label_set_text(s_nu->hint_r, "");
        return;
    }
    // The bar's labels sit 19 px in from each edge (the theme's padding), so
    // both hints share 122 px: "Start: Sort Date" + "Select: Menu" (140 px)
    // would overlap. Peter's pick (2026-12-01): "Select: Menu" (63 px) on the
    // LEFT -- Select is the left-most button -- and "Start: Sort" (50 px) on
    // the right. The bar doesn't name the sort; the order of the cards shows it.
    // Select (the item menu) does nothing on the + cell or on the Archive's own
    // card (Rename / Archive / Move don't apply to it, and Delete would wipe the
    // whole archive), so it isn't offered there.
    bool menu = s_nu->listed && s_nu->sel > 0 && s_nu->chooser < 0 &&
                s_nu->list.e[s_nu->sel - 1].kind != NOTES_KIND_ARCHIVE;
    lv_label_set_text(s_nu->hint_l, menu ? "Select: Menu" : "");
    lv_label_set_text(s_nu->hint_r, "Start: Sort");
}

// The page dots are built for a fixed page count (ui_page_dots_create), so when
// the count changes -- another folder, a note added or removed -- the whole
// bottom bar is rebuilt rather than patched.
static void nu_sync_bar(void) {
    int pages = nu_pages();
    if (!s_nu->bar || pages != s_nu->bar_pages) {
        ui_page_dots_free(&s_nu->dots);
        if (s_nu->bar) lv_obj_del(s_nu->bar);
        s_nu->bar = create_bottom_bar(s_nu->cont, &s_nu->hint_l, &s_nu->hint_r);
        s_nu->dots = ui_page_dots_create(s_nu->bar, (uint16_t)pages);
        s_nu->bar_pages = pages;
    }
    ui_page_dots_update(s_nu->dots, (uint16_t)nu_page(), true);
    nu_update_hints();
    if (s_nk_up) lv_obj_add_flag(s_nu->bar, LV_OBJ_FLAG_HIDDEN);   // the tray has its place
}

static void nu_render(void) {
    nu_body_clean();
    // While a folder is renamed its card leads the body, whatever slot it had:
    // the keyboard covers the page's third card (the tray starts at y 83).
    int first = s_nu->renaming ? s_nu->sel : nu_page() * NOTES_PER_PAGE;
    for (int slot = 0; s_nu->mounted && slot < NOTES_PER_PAGE; slot++) {
        int row = first + slot;
        if (row >= nu_rows()) break;
        bool selected = (row == s_nu->sel);
        if (row == 0) nu_plus_card(slot, selected);
        else nu_entry_card(slot, (uint32_t)(row - 1), selected);
    }
    nu_sync_bar();
}

// Battery tick and clock refresh, shared by every loop in the app. True when
// the app must shut down (switch off / low battery): the caller runs
// notes_lights_down, its save, then notes_power_off -- which is where a dead
// battery parks. Never park from here: battery_dead_park() needs the save done
// and the watchdog off first.
static bool nu_poll_system(void) {
    watchdog_update();
    if (battery_task_flag) {
        battery_task_flag = false;
#if ENABLE_BAT_MONITORING
        process_bat_percent();
#endif
        update_status_label(s_nu->status);       // the bar's fade timer redraws it
        // Day/night brightness follows the clock here too, as in games and
        // Music (main.c ticks it on the same timer); the fade runs on its own
        // timer, so this never blocks.
        night_profile_tick(true);
    }
    return !gpio_read(GPIO_SW_OUT) || low_power_shutdown;
}

// A modal screen over the body (the menu, the Delete question): the body and
// the keyboard tray step aside and the bottom bar comes back for its hints.
// The page dots go too -- the picker's re-render brings them back. Returns
// whether the tray was up, for nu_modal_end.
static bool nu_modal_begin(void) {
    const bool kb = s_nk_up;
    if (kb) lv_obj_add_flag(s_nu->tray, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(s_nu->bar, LV_OBJ_FLAG_HIDDEN);
    ui_page_dots_update(s_nu->dots, 0, false);
    lv_obj_add_flag(s_nu->body, LV_OBJ_FLAG_HIDDEN);
    return kb;
}

static void nu_modal_end(bool kb) {
    lv_obj_clear_flag(s_nu->body, LV_OBJ_FLAG_HIDDEN);
    if (kb) {
        lv_obj_clear_flag(s_nu->tray, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(s_nu->bar, LV_OBJ_FLAG_HIDDEN);
    }
}

// A USB / Bluetooth keyboard driving a screen built for buttons (§9): the
// arrows are the D-pad, Enter is A, Esc is B. One key per loop, so each lands
// on the screen as it is after the last. NULL = that button means nothing here
// (its key is dropped). Characters are dropped: nothing to type into.
static void nu_kb_as_buttons(bool *up, bool *down, bool *left, bool *right, bool *a, bool *b) {
    kb_ev_t e;
    while (ext_kb_pop(&e)) {
        bool *f = e.kind == KB_K_UP ? up : e.kind == KB_K_DOWN ? down :
                  e.kind == KB_K_LEFT ? left : e.kind == KB_K_RIGHT ? right :
                  e.kind == KB_K_ENTER ? a : e.kind == KB_K_ESC ? b : NULL;
        if (f) { *f = true; return; }
    }
}

// The Notes menu (§6): the shared menu look (ui_menu_list_create +
// draw_options_list, the yellow accent, "A: Select" / "B: Back") over the
// body, with the bottom bar back for the hints, the cursor starting on row
// `start`. Returns the chosen row, -1 for B, or -2 when the app has to shut
// down (the caller saves first). The hints are left as the menu's: the caller
// redraws its own screen.
static int nu_menu_run(const char *const *rows, int count, int start) {
    if (count <= 0) return -1;
    ig_menu_item_t *items = (ig_menu_item_t *)calloc((size_t)count, sizeof(ig_menu_item_t));
    if (!items) return -1;
    for (int i = 0; i < count; i++) {
        items[i].label = rows[i];
        items[i].type = IG_ITEM_ACTION;
        items[i].action = IG_ACT_NONE;
    }
    const bool kb = nu_modal_begin();
    lv_obj_t *list = ui_menu_list_create(s_nu->cont);
    lv_obj_move_background(list);                // under the bars, as in every menu
    int sel = (start > 0 && start < count) ? start : 0;
    int page = menu_nav_page(sel, 0);
    draw_options_list(list, items, count, sel, page, NOTES_COL_HILITE);
    lv_label_set_text(s_nu->hint_l, "A: Select");
    lv_label_set_text(s_nu->hint_r, "B: Back");

    nu_btn_t cur, prev;
    nu_btn_read(&cur, true);
    prev = cur;
    menu_nav_hold_t hold = {0};
    ext_kb_flush();                              // what was typed before isn't a choice
    int result;
    while (true) {
        if (nu_poll_system()) { result = -2; break; }
        nu_btn_read(&cur, false);
        bool up_e = NU_PRESSED(prev, cur, up), down_e = NU_PRESSED(prev, cur, down);
        bool a_e = NU_PRESSED(prev, cur, a), b_e = NU_PRESSED(prev, cur, b);
        prev = cur;
        nu_kb_as_buttons(&up_e, &down_e, NULL, NULL, &a_e, &b_e);   // arrows, Enter, Esc
        int ns = menu_nav_next(&hold, sel, count, up_e, down_e, cur.up, cur.down);
        if (ns != sel) {
            sel = ns;
            page = menu_nav_page(sel, page);
            draw_options_list(list, items, count, sel, page, NOTES_COL_HILITE);
        } else if (a_e) { result = sel; break; }
        else if (b_e) { result = -1; break; }
        nu_tick();
    }
    lv_obj_del(list);
    free(items);
    nu_modal_end(kb);
    return result;
}

// "Delete asks first" (§6): the question over the item's name, in the middle
// of the body, with "A: Delete" / "B: Cancel" in the bar (A on the left: the
// approved A-left / B-right pairing). The name is the one marquee on the
// screen. 1 = delete, 0 = cancel, -2 = shut down (the caller saves first).
#define NU_CONFIRM_Y  40                         // the two rows' top: centred in the 9-row body
static int nu_confirm(const char *question, const char *name) {
    const bool kb = nu_modal_begin();
    lv_obj_t *p = lv_obj_create(s_nu->cont);
    lv_obj_remove_style_all(p);
    lv_obj_clear_flag(p, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(p, DISP_HOR_RES, NOTES_BODY_H);
    lv_obj_align(p, LV_ALIGN_TOP_MID, 0, 7);     // exactly where the body is
    const char *lines[2] = { question, name };
    for (int k = 0; k < 2; k++) {
        lv_obj_t *l = nu_label(p, lines[k], k ? NOTES_COL_GREY : NOTES_COL_TEXT);
        lv_obj_set_size(l, NE_TEXT_W, NOTES_ROW);      // a fixed box: LONG_DOT / the marquee need it
        lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_pos(l, NE_TEXT_X, NU_CONFIRM_Y + k * NOTES_ROW);
        ui_label_marquee(l, k == 1, LV_LABEL_LONG_DOT);   // centred text: DOT when idle
    }
    lv_label_set_text(s_nu->hint_l, "A: Delete");
    lv_label_set_text(s_nu->hint_r, "B: Cancel");

    nu_btn_t cur, prev;
    nu_btn_read(&cur, true);
    prev = cur;                                  // the A that chose Delete is not a yes
    ext_kb_flush();                              // nor is an Enter typed before the question
    int result;
    while (true) {
        if (nu_poll_system()) { result = -2; break; }
        nu_btn_read(&cur, false);
        bool a_e = NU_PRESSED(prev, cur, a), b_e = NU_PRESSED(prev, cur, b);
        prev = cur;
        nu_kb_as_buttons(NULL, NULL, NULL, NULL, &a_e, &b_e);       // Enter, Esc
        if (a_e) { result = 1; break; }
        if (b_e) { result = 0; break; }
        nu_tick();
    }
    lv_obj_del(p);
    nu_modal_end(kb);
    return result;
}

// "Move to Folder ->" (§6): the folders the item can go to (from
// notes_fs_move_targets) as a menu page. The "... ->" sub-page rule: B steps
// back to the item menu. 1 = picked, its path in `to`; 0 = B; -2 = shut down.
//
// draw_options_list turns LVGL's recolor on, where '#' starts a colour
// command -- a folder called "Q3 #2" would lose part of its name -- so the rows
// carry '#' doubled, which recolor draws as one '#'.
static int nu_pick_target(const notes_list_t *t, char *to, size_t cap) {
    size_t total = 0;
    for (uint32_t i = 0; i < t->n; i++) {
        const char *s = notes_list_title(t, i);
        total += strlen(s) + 1;
        for (; *s; s++) total += (*s == '#');
    }
    char *pool = (char *)malloc(total ? total : 1);
    const char **rows = (const char **)malloc((t->n ? t->n : 1) * sizeof(*rows));
    int r = -1;
    if (pool && rows) {
        char *o = pool;
        for (uint32_t i = 0; i < t->n; i++) {
            rows[i] = o;
            for (const char *s = notes_list_title(t, i); *s; s++) {
                if (*s == '#') *o++ = '#';
                *o++ = *s;
            }
            *o++ = '\0';
        }
        r = nu_menu_run(rows, (int)t->n, 0);
        if (r >= 0) snprintf(to, cap, "%s", notes_list_name(t, (uint32_t)r));
    }
    free(pool);
    free(rows);
    return r >= 0 ? 1 : (r == -2 ? -2 : 0);
}

// =================================================================== editor ==
//
// §4. The note is a note_doc_t (notes_model.h); every change goes through
// note_apply() or note_doc_set_date(), and `dirty` decides whether there is
// anything to write. The screen is the picker's body, re-filled on every
// input (never per frame): a yellow bar behind the selected line, then one
// label per visible row, then the caret when the keyboard is up.

typedef struct {
    note_doc_t   doc;
    char         dir[NOTES_PATH_MAX];
    char         name[FF_MAX_LFN + 1];   // the file on the card; "" until a new note's first save
    bool         is_new;
    bool         kb;                     // typing: the keyboard is up
    bool         hw;                     // ...on a USB / BT keyboard: the tray stays down
    uint16_t    *rows;                   // wrapped rows per line
    uint32_t     rows_cap;
    uint32_t     sel;                    // the highlighted line (= doc.cur while typing)
    uint32_t     top;                    // first row on screen
    int          field;                  // date edit: -1 off, 0 month, 1 day, 2 year
    notes_date_t draft;                  // the date being edited
    uint64_t     edit_us;                // when the doc last became dirty (autosave)
    char         move_to[NOTES_PATH_MAX];   // Move to Folder: the folder picked (kept here, not on the stack)
    char         move_out[FF_MAX_LFN + 1];  // ...and the name it lands under
} nu_ed_t;

// The title is UI_FONT_10 in FAUX BOLD (§4.1, no font data): the label draws
// its text a second time 1 px to the right from its own DRAW_MAIN_END, with
// letter_space 1 on both passes so the thicker strokes keep the regular gaps,
// and asks for 1 px of extra draw area so the second pass is invalidated too.
static void ne_bold_cb(lv_event_t *e) {
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_REFR_EXT_DRAW_SIZE) { lv_event_set_ext_draw_size(e, 1); return; }
    if (code != LV_EVENT_DRAW_MAIN_END) return;
    lv_obj_t *obj = lv_event_get_target(e);
    lv_area_t a;
    lv_obj_get_content_coords(obj, &a);
    lv_area_move(&a, 1, 0);
    lv_draw_label_dsc_t d;
    lv_draw_label_dsc_init(&d);
    lv_obj_init_draw_label_dsc(obj, LV_PART_MAIN, &d);
    d.flag |= LV_TEXT_FLAG_EXPAND;               // one row: never re-wrap the second pass
    lv_draw_label(lv_event_get_draw_ctx(e), &d, &a, lv_label_get_text(obj), NULL);
}

static inline bool ne_is_title(uint32_t i) { return i == 0; }
static inline lv_coord_t ne_ls(uint32_t i) { return ne_is_title(i) ? 1 : 0; }
static inline lv_coord_t ne_wrap_w(uint32_t i) { return NE_TEXT_W - (ne_is_title(i) ? 1 : 0); }
static inline bool ne_tray(const nu_ed_t *ed) { return ed->kb && !ed->hw; }   // the tray is up
static inline uint32_t ne_vis_rows(const nu_ed_t *ed) { return (uint32_t)((ne_tray(ed) ? NK_BODY_H : NOTES_BODY_H) / NOTES_ROW); }
static inline lv_coord_t ne_body_h(const nu_ed_t *ed) { return ne_tray(ed) ? NK_BODY_H : NOTES_BODY_H; }

// Bytes in the next wrapped row of line `i` from offset `off` -- LVGL's own
// breaker, so the rows match what a wrapped label would show. Always > 0.
static uint32_t ne_next_row(const note_doc_t *d, uint32_t i, uint32_t off) {
    const note_line_t *l = &d->ln[i];
    uint32_t n = _lv_txt_get_next_line(l->s + off, UI_FONT_10, ne_ls(i), ne_wrap_w(i), NULL,
                                       LV_TEXT_FLAG_NONE);
    if (n == 0) n = nm_utf8_next(l->s, l->len, off) - off;
    return n;
}

static uint16_t ne_count_rows(const note_doc_t *d, uint32_t i) {
    if (note_is_date_line(d, i) || d->ln[i].len == 0) return 1;
    uint32_t off = 0, rows = 0;
    while (off < d->ln[i].len && rows < 0xFFFF) { off += ne_next_row(d, i, off); rows++; }
    return (uint16_t)rows;
}

static bool ne_relayout(nu_ed_t *ed) {
    if (ed->doc.n > ed->rows_cap) {
        uint16_t *r = (uint16_t *)realloc(ed->rows, ed->doc.n * sizeof(uint16_t));
        if (!r) return false;
        ed->rows = r;
        ed->rows_cap = ed->doc.n;
    }
    for (uint32_t i = 0; i < ed->doc.n; i++) {
        if ((i & 255) == 255) watchdog_update();
        ed->rows[i] = ne_count_rows(&ed->doc, i);
    }
    return true;
}

static uint32_t ne_first_row(const nu_ed_t *ed, uint32_t line) {
    uint32_t r = 0;
    for (uint32_t i = 0; i < line; i++) r += ed->rows[i];
    return r;
}

static uint32_t ne_total_rows(const nu_ed_t *ed) { return ne_first_row(ed, ed->doc.n); }

// The line that holds row `row` (clamped to the last line).
static uint32_t ne_line_at_row(const nu_ed_t *ed, uint32_t row) {
    uint32_t r = 0;
    for (uint32_t i = 0; i < ed->doc.n; i++) {
        if (row < r + ed->rows[i]) return i;
        r += ed->rows[i];
    }
    return ed->doc.n - 1;
}

// Where the caret is: which wrapped row of its line, and its x. A caret
// sitting exactly on a wrap belongs to the start of the next row (as LVGL
// draws it); an empty title (the "Title" placeholder) has it at the start.
static void ne_caret_pos(const nu_ed_t *ed, uint32_t *row_out, lv_coord_t *x_out) {
    const note_doc_t *d = &ed->doc;
    const uint32_t i = d->cur;
    const note_line_t *l = &d->ln[i];
    uint32_t off = 0, row = 0;
    while (off < l->len) {
        uint32_t n = ne_next_row(d, i, off);
        if (d->caret < off + n || off + n >= l->len) break;
        off += n;
        row++;
    }
    lv_coord_t w = nu_text_wn(l->s + off, d->caret - off, ne_ls(i));
    if (w && ne_is_title(i)) w += 1;            // the bold pass is 1 px wider
    *row_out = row;
    *x_out = NE_TEXT_X + w;
}

// One row of text at body-y `y`, bold for the title.
static void ne_row_label(const char *s, uint32_t len, lv_coord_t y, uint32_t color, bool bold) {
    lv_obj_t *l = nu_label_n(s_nu->body, s, len, color);
    if (bold) {
        lv_obj_set_style_text_letter_space(l, 1, 0);
        lv_obj_add_event_cb(l, ne_bold_cb, LV_EVENT_ALL, NULL);
        lv_obj_refresh_ext_draw_size(l);
    }
    lv_obj_set_pos(l, NE_TEXT_X, y);
}

// The @ line, right-aligned grey. In date edit it's drawn in parts so the
// field being changed can be the blue pill (§4.4), and the weekday follows
// the draft date as it changes.
static void ne_draw_date(const nu_ed_t *ed, lv_coord_t y) {
    notes_date_t d = (ed->field >= 0) ? ed->draft : ed->doc.date;
    char wk[8], mon[4], day[8], yr[8];
    snprintf(wk, sizeof(wk), "@%s ", nm_wday_names[notes_weekday(d.year, d.mon, d.mday)]);
    snprintf(mon, sizeof(mon), "%s", nm_mon_names[d.mon - 1]);
    snprintf(day, sizeof(day), "%d%s", d.mday, notes_ordinal(d.mday));
    snprintf(yr, sizeof(yr), "%d", d.year);
    const char *parts[6] = { wk, mon, " ", day, " ", yr };
    const int field_of[6] = { -1, 0, -1, 1, -1, 2 };
    lv_coord_t total = 0;
    for (int k = 0; k < 6; k++) total += nu_text_w(parts[k], LV_TEXT_FLAG_NONE);
    lv_coord_t x = NE_TEXT_X + NE_TEXT_W - total;
    for (int k = 0; k < 6; k++) {
        bool on = (ed->field >= 0 && field_of[k] == ed->field);
        lv_obj_t *l = nu_label(s_nu->body, parts[k], on ? 0xFFFFFF : NOTES_COL_GREY);
        if (on) {
            lv_obj_set_style_bg_color(l, lv_color_hex(NOTES_COL_BLUE), 0);
            lv_obj_set_style_bg_opa(l, LV_OPA_COVER, 0);
            lv_obj_set_style_radius(l, 2, 0);
            lv_obj_set_style_pad_hor(l, 1, 0);
        }
        lv_obj_set_pos(l, on ? x - 1 : x, y);
        x += nu_text_w(parts[k], LV_TEXT_FLAG_NONE);
    }
}

// Draw line `i` with its first row at body-y `y0` (may be above the body).
static void ne_draw_line(const nu_ed_t *ed, uint32_t i, lv_coord_t y0) {
    const note_doc_t *d = &ed->doc;
    if (note_is_date_line(d, i)) { ne_draw_date(ed, y0); return; }
    const bool bold = ne_is_title(i);
    if (bold && d->ln[0].len == 0) {             // a new note: the grey "Title" placeholder
        ne_row_label("Title", 5, y0, NOTES_COL_GREY, true);
        return;
    }
    uint32_t off = 0;
    const lv_coord_t bottom = ne_body_h(ed);
    for (lv_coord_t y = y0; off < d->ln[i].len && y < bottom; y += NOTES_ROW) {
        uint32_t n = ne_next_row(d, i, off);
        if (y + NOTES_ROW > 0) ne_row_label(d->ln[i].s + off, n, y, NOTES_COL_TEXT, bold);
        off += n;
    }
}

static void ne_render(nu_ed_t *ed) {
    nu_body_clean();
    const uint32_t vis = ne_vis_rows(ed);
    if (ed->kb) ed->sel = ed->doc.cur;           // typing: the highlight follows the caret
    // Keep the right thing on screen: the caret's row while typing, otherwise
    // the highlighted line (its first rows, if it's taller than the screen).
    uint32_t crow = 0;
    lv_coord_t cx = NE_TEXT_X;
    if (ed->kb) ne_caret_pos(ed, &crow, &cx);
    uint32_t first = ne_first_row(ed, ed->sel);
    uint32_t want = ed->kb ? first + crow : first;
    uint32_t span = ed->kb ? 1 : (ed->rows[ed->sel] < vis ? ed->rows[ed->sel] : vis);
    if (want < ed->top) ed->top = want;
    else if (want + span > ed->top + vis) ed->top = want + span - vis;
    // ...and never leave blank rows under the note's end while some of it is
    // scrolled off above: hiding the keyboard turns 5 rows into 9, and a join
    // makes the note shorter. Only ever lowers `top`, so what the lines above
    // just put on screen stays there (want + span <= total).
    const uint32_t total = ne_total_rows(ed), max_top = total > vis ? total - vis : 0;
    if (ed->top > max_top) ed->top = max_top;

    uint32_t row = 0;
    for (uint32_t i = 0; i < ed->doc.n && row <= ed->top + vis; i++) {
        uint32_t r = ed->rows[i];
        if (row + r <= ed->top) { row += r; continue; }
        lv_coord_t y0 = (lv_coord_t)(((int32_t)row - (int32_t)ed->top) * NOTES_ROW);
        if (i == ed->sel && ed->field < 0) {
            // The highlighter: full width, every row of the line (§4.2).
            lv_obj_t *h = lv_obj_create(s_nu->body);
            lv_obj_remove_style_all(h);
            lv_obj_clear_flag(h, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
            lv_obj_set_style_bg_color(h, lv_color_hex(NOTES_COL_HILITE), 0);
            lv_obj_set_style_bg_opa(h, LV_OPA_COVER, 0);
            lv_obj_set_pos(h, 0, y0);
            lv_obj_set_size(h, DISP_HOR_RES, (lv_coord_t)(r * NOTES_ROW));
        }
        ne_draw_line(ed, i, y0);
        row += r;
    }
    if (ed->kb) {
        lv_coord_t cy = (lv_coord_t)(((int32_t)(first + crow) - (int32_t)ed->top) * NOTES_ROW);
        nu_caret(s_nu->body, cx, cy);
    }
}

static void ne_hints(const nu_ed_t *ed, const char *err) {
    if (err) {
        lv_label_set_text(s_nu->hint_l, err);
        lv_label_set_text(s_nu->hint_r, "B: Retry");
    } else if (ed->field >= 0) {                 // Time & Battery's date-edit hints
        lv_label_set_text(s_nu->hint_l, "Start: Save");
        lv_label_set_text(s_nu->hint_r, "B: Exit");
    } else if (ed->kb && ed->hw) {               // hardware typing: the bar stays up
        lv_label_set_text(s_nu->hint_l, "A: Keys");
        lv_label_set_text(s_nu->hint_r, "B: Done");
    } else {
        lv_label_set_text(s_nu->hint_l, "A: Edit");
        lv_label_set_text(s_nu->hint_r, "B: Back");
    }
}

// Write the note if it changed (§2.4). A new note nobody typed into is
// dropped, not saved as "Untitled" -- a changed date alone doesn't count.
static bool ne_save(nu_ed_t *ed) {
    if (!ed->doc.dirty) return true;
    if (ed->is_new && note_doc_is_blank(&ed->doc)) return true;
    char out[FF_MAX_LFN + 1];
    if (!notes_fs_save(ed->dir, ed->name[0] ? ed->name : NULL, &ed->doc, out, sizeof(out))) return false;
    snprintf(ed->name, sizeof(ed->name), "%s", out);
    ed->doc.dirty = false;
    ed->is_new = false;
    return true;
}

static notes_date_t ne_today(void) {
    struct tm now = {0};
    mcp7940n_get_tm(RTC_I2C_PORT, &now);
    notes_date_t d = { (uint16_t)(now.tm_year + 1900), (uint8_t)(now.tm_mon + 1), (uint8_t)now.tm_mday };
    if (!notes_date_valid(d)) { d.year = NOTES_YEAR_MIN; d.mon = 1; d.mday = 1; }
    return d;
}

// Hold Up/Down in the date editor: the menus' timing (MENU_NAV_REPEAT_*).
static int ne_hold_step(menu_nav_hold_t *h, bool up_e, bool down_e, bool up, bool down) {
    uint64_t now = time_us_64();
    if (up_e || down_e) {
        h->dir = up_e ? 1 : -1;                  // Up = +1, as in Time & Battery
        h->due_us = now + MENU_NAV_REPEAT_DELAY_MS * 1000ULL;
        return h->dir;
    }
    bool held = (h->dir > 0) ? !up : (h->dir < 0) ? !down : false;
    if (!held) { h->dir = 0; return 0; }
    if (now < h->due_us) return 0;
    h->due_us = now + MENU_NAV_REPEAT_MS * 1000ULL;
    return h->dir;
}

// The keyboard's apply() for the editor: the op on the note, then the wrap
// re-counted -- just the caret's line, or all of them when lines came or went.
static bool ne_kb_apply(void *host, note_op_t op, uint32_t cp) {
    nu_ed_t *ed = (nu_ed_t *)host;
    const uint32_t n0 = ed->doc.n;
    const bool was_dirty = ed->doc.dirty;
    if (!note_apply(&ed->doc, op, cp)) return false;
    if (ed->doc.n != n0) ne_relayout(ed);
    else ed->rows[ed->doc.cur] = ne_count_rows(&ed->doc, ed->doc.cur);
    if (ed->doc.dirty && !was_dirty) ed->edit_us = time_us_64();   // autosave counts from here
    ed->sel = ed->doc.cur;
    return true;
}

// Keyboard up (§5): the caret at the end of the highlighted line (or at the
// start of a new note's title), the origin tile, Shift worked out.
static void ne_kb_open(nu_ed_t *ed, const nu_btn_t *live) {
    if (!note_doc_set_line(&ed->doc, ed->sel)) return;
    ed->kb = true;
    nk_show(true);
    nk_input_t in = nu_to_nk(live);
    nk_reset(&s_nk, &ed->doc, &in);
    ne_render(ed);
}

static void ne_kb_close(nu_ed_t *ed) {
    ed->kb = false;
    ed->hw = false;
    ed->sel = ed->doc.cur;
    nk_show(false);
    ne_hints(ed, NULL);
    ne_render(ed);
}

// Hardware typing (§9): typing from a USB / Bluetooth keyboard. Same caret and
// edit ops as the on-screen keyboard, but the tray stays down so the note gets
// all nine rows, and the bar shows "A: Keys" (the tray, for the D-pad) /
// "B: Done". From line select: the caret at the end of the highlighted line,
// as A does. From the tray: the tray just goes away.
static void ne_hw_open(nu_ed_t *ed) {
    if (!ed->kb) {
        if (!note_doc_set_line(&ed->doc, ed->sel)) return;
        ed->kb = true;
    }
    ed->hw = true;
    nk_show(false);
    ne_hints(ed, NULL);
}

// The tray back up from hardware typing (A): the D-pad types again.
static void ne_hw_to_tray(nu_ed_t *ed, const nu_btn_t *live) {
    ed->hw = false;
    nk_show(true);
    nk_input_t in = nu_to_nk(live);
    nk_reset(&s_nk, &ed->doc, &in);
    ne_render(ed);
}

// One keyboard event while typing. True when the text or caret moved (the
// caller renders once for the whole batch). Esc ends typing, like B.
static bool ne_hw_key(nu_ed_t *ed, const kb_ev_t *e) {
    if (!ed->hw) ne_hw_open(ed);                 // typed on it with the tray up: tray goes
    bool ch = false;
    switch (e->kind) {
    case KB_K_CHAR:      return ne_kb_apply(ed, NOTE_OP_INSERT, e->cp);
    case KB_K_TAB:       for (int i = 0; i < 4; i++) ch |= ne_kb_apply(ed, NOTE_OP_INSERT, ' '); return ch;
    case KB_K_BACKSPACE: return ne_kb_apply(ed, NOTE_OP_BACKSPACE, 0);
    case KB_K_DELETE:    // forward: step over the next character, then back over it
        return ne_kb_apply(ed, NOTE_OP_RIGHT, 0) && ne_kb_apply(ed, NOTE_OP_BACKSPACE, 0);
    case KB_K_ENTER:     return ne_kb_apply(ed, NOTE_OP_NEWLINE, 0);
    case KB_K_LEFT:      return ne_kb_apply(ed, NOTE_OP_LEFT, 0);
    case KB_K_RIGHT:     return ne_kb_apply(ed, NOTE_OP_RIGHT, 0);
    case KB_K_UP:        return ne_kb_apply(ed, NOTE_OP_UP, 0);
    case KB_K_DOWN:      return ne_kb_apply(ed, NOTE_OP_DOWN, 0);
    case KB_K_HOME:      while (ne_kb_apply(ed, NOTE_OP_LEFT, 0)) ch = true;  return ch;
    case KB_K_END:       while (ne_kb_apply(ed, NOTE_OP_RIGHT, 0)) ch = true; return ch;
    case KB_K_ESC:       ne_kb_close(ed); return false;                       // renders itself
    default:             return false;
    }
}

// Switch off / low battery with a note open: lights down, save, out (§2.4).
static void ne_shutdown(nu_ed_t *ed) {
    notes_lights_down();
    ne_save(ed);
    notes_power_off();
}

// The editor's menu (§6), from Select in line select or a Select tap while
// typing: Hide Keyboard (while it's up), Archive Note (Unarchive Note inside
// the Archive), Move to Folder ->, Delete Note. A new note nobody has typed
// into isn't on the card and won't be, so it only offers Delete (which just
// drops it, nothing to ask). Archive and Move take the note as it is now, so
// they save first.
//
// True when the note has left this folder and the editor must close. `err` is
// the editor's save error; `fail` gets a one-off "... failed" for the bar.
enum { NE_ROW_HIDE_KB, NE_ROW_KEYBOARD, NE_ROW_ARCHIVE, NE_ROW_MOVE, NE_ROW_DELETE };

#if EXT_KB
static int nu_kb_page(void);                     // Keyboard -> (§9), below the editor
#endif

static bool ne_menu(nu_ed_t *ed, const char **err, const char **fail) {
    *fail = NULL;
    const bool in_arch = nfs_is_under(ed->dir, NOTES_ARCHIVE);
    const bool real = ed->name[0] || !note_doc_is_blank(&ed->doc);
    notes_list_t targets;
    if (!real || !notes_fs_move_targets(ed->dir, NULL, &targets)) memset(&targets, 0, sizeof(targets));
    const char *rows[5];
    int act[5], n = 0;
    if (ne_tray(ed)) { rows[n] = "Hide Keyboard"; act[n++] = NE_ROW_HIDE_KB; }
#if EXT_KB
    rows[n] = "Keyboard ->"; act[n++] = NE_ROW_KEYBOARD;
#endif
    if (real)   { rows[n] = in_arch ? "Unarchive Note" : "Archive Note"; act[n++] = NE_ROW_ARCHIVE; }
    if (targets.n) { rows[n] = "Move to Folder ->"; act[n++] = NE_ROW_MOVE; }
    rows[n] = "Delete Note";
    act[n++] = NE_ROW_DELETE;

    bool gone = false;
    int start = 0;
    while (true) {
        const int r = nu_menu_run(rows, n, start);
        if (r == -2) ne_shutdown(ed);
        if (r < 0) break;
        if (act[r] == NE_ROW_HIDE_KB) { ne_kb_close(ed); break; }
#if EXT_KB
        if (act[r] == NE_ROW_KEYBOARD) {
            if (nu_kb_page() == -2) ne_shutdown(ed);
            if (ext_kb_any_connected() && ne_tray(ed)) {
                ne_hw_open(ed);                  // a keyboard now: the tray goes, caret stays
                break;                           // back to the note, ready to type (ne_after_menu draws)
            }
            start = r;                           // B: back to this menu, on Keyboard
            continue;
        }
#endif
        if (act[r] == NE_ROW_DELETE) {
            if (real) {
                const int c = nu_confirm("Delete this note?", ed->doc.ln[0].len ? ed->doc.ln[0].s : NOTES_UNTITLED);
                if (c == -2) ne_shutdown(ed);
                if (c == 0) break;               // Cancel: back to the note
                if (ed->name[0] && !notes_fs_delete(ed->dir, ed->name)) { *fail = "Delete failed"; break; }
            }
            gone = true;
            break;
        }
        if (act[r] == NE_ROW_MOVE) {
            const int p = nu_pick_target(&targets, ed->move_to, sizeof(ed->move_to));
            if (p == -2) ne_shutdown(ed);
            if (p == 0) { start = r; continue; }   // B: back to this menu, on Move
        }
        if (!ne_save(ed)) { *err = "Save failed"; break; }
        *err = NULL;
        bool ok;
        if (act[r] == NE_ROW_MOVE) {
            ok = notes_fs_move(ed->dir, ed->name, ed->move_to, ed->move_out, sizeof(ed->move_out));
            if (!ok) *fail = "Move failed";
        } else {
            ok = in_arch ? notes_fs_unarchive(ed->dir, ed->name) : notes_fs_archive(ed->dir, ed->name);
            if (!ok) *fail = in_arch ? "Unarchive failed" : "Archive failed";
        }
        gone = ok;
        break;
    }
    notes_list_free(&targets);
    if (gone) {                                  // nothing left here to save on the way out
        ed->name[0] = '\0';
        ed->doc.dirty = false;
    }
    return gone;
}

// Back from the menu with the note still open: the keyboard (if up) mustn't
// see the A that closed the menu as a press; the bar shows the editor's hints,
// or a one-off failure. The failures are at most 79 px, which fits beside
// "B: Back" (36) in the bar's 122.
static void ne_after_menu(nu_ed_t *ed, const nu_btn_t *live, const char *err, const char *fail) {
    if (ed->kb) nk_resync(live);
    ne_hints(ed, err);
    if (fail) lv_label_set_text(s_nu->hint_l, fail);
    ne_render(ed);
}

// Open `name` in `dir` (or a new note when NULL) and run the editor until B.
// The note's file name afterwards goes to `out_name` ("" = a new note that was
// discarded). False if the note couldn't be opened at all.
static bool nu_editor(const char *dir, const char *name, char *out_name, size_t cap) {
    out_name[0] = '\0';
    nu_ed_t *ed = (nu_ed_t *)calloc(1, sizeof(nu_ed_t));
    if (!ed) return false;
    snprintf(ed->dir, sizeof(ed->dir), "%s", dir);
    ed->field = -1;
    bool ok;
    if (name) {
        char *buf = NULL;
        uint32_t len = 0;
        ok = notes_fs_read(dir, name, &buf, &len) == NOTES_READ_OK && note_doc_load(&ed->doc, buf, len);
        free(buf);
        snprintf(ed->name, sizeof(ed->name), "%s", name);
    } else {
        ok = note_doc_new(&ed->doc, ne_today());   // §4.1: dated today, automatically
        ed->is_new = true;
    }
    if (!ok || !ne_relayout(ed)) {
        note_doc_free(&ed->doc);
        free(ed->rows);
        free(ed);
        return false;
    }

    ui_page_dots_update(s_nu->dots, 0, false);   // no pages in a note: hide the dots
    ne_hints(ed, NULL);

    nu_btn_t cur, prev;
    nu_btn_read(&cur, true);
    prev = cur;                                  // the A that opened us is not a fresh press
    if (ed->is_new && ext_kb_any_connected()) { ne_hw_open(ed); ne_render(ed); }   // §9: no tray needed
    else if (ed->is_new) ne_kb_open(ed, &cur);   // §5: a new note opens with the keyboard up
    else ne_render(ed);                          // an existing one doesn't, until A on a line
    ext_kb_flush();                              // keys typed before the note opened go nowhere
    menu_nav_hold_t hold = {0};
    const char *err = NULL;

    while (true) {
        if (nu_poll_system()) ne_shutdown(ed);
        nu_btn_read(&cur, false);
        bool up_e = NU_PRESSED(prev, cur, up), down_e = NU_PRESSED(prev, cur, down);
        bool left_e = NU_PRESSED(prev, cur, left), right_e = NU_PRESSED(prev, cur, right);
        bool a_e = NU_PRESSED(prev, cur, a), b_e = NU_PRESSED(prev, cur, b);
        bool start_e = NU_PRESSED(prev, cur, start);
        const bool select_e = NU_PRESSED(prev, cur, select);
        prev = cur;

#if EXT_KB
        // USB / Bluetooth keyboard (§9). While typing, every key goes in as an
        // edit op. Otherwise a key stands in for a button, one per loop so
        // the mode it lands in is the one the next key sees: in line select
        // the arrows move and Esc is B (save, back to the picker); in date
        // edit the arrows are the D-pad, Enter saves (Start), Esc exits (B).
        // Enter, a character or Backspace in line select starts hardware
        // typing at the end of the highlighted line (Enter on the date: A).
        {
            kb_ev_t kev;
            bool typed = false;
            while (ext_kb_pop(&kev)) {
                if (ed->kb) { typed |= ne_hw_key(ed, &kev); continue; }
                const bool dpad = ed->field >= 0;
                if (kev.kind == KB_K_UP)         up_e = true;
                else if (kev.kind == KB_K_DOWN)  down_e = true;
                else if (kev.kind == KB_K_LEFT)  { if (dpad) left_e = true; else continue; }
                else if (kev.kind == KB_K_RIGHT) { if (dpad) right_e = true; else continue; }
                else if (kev.kind == KB_K_ENTER) {
                    if (dpad) start_e = true;
                    else if (note_is_date_line(&ed->doc, ed->sel)) a_e = true;   // A: date edit
                    else { hold.dir = 0; ne_hw_open(ed); typed = true; continue; }   // edit this line
                }
                else if (kev.kind == KB_K_ESC)   b_e = true;
                else if (!dpad && !note_is_date_line(&ed->doc, ed->sel)) {
                    hold.dir = 0;
                    ne_hw_open(ed);              // a character: start typing on this line
                    typed |= ne_hw_key(ed, &kev);
                    continue;
                } else continue;                 // nothing for it here
                break;                           // a button edge: one per loop
            }
            if (typed) ne_render(ed);
        }
#endif

        if (ed->kb && ed->hw) {
            // ---- hardware typing (§9). The keys arrive above; the buttons
            // still work: A brings the tray up, B (like Esc) ends typing, the
            // D-pad moves the caret, Start is a space, Select is the menu.
            note_op_t op = NOTE_OP_INSERT;
            bool moved = false;
            if (up_e) op = NOTE_OP_UP;
            else if (down_e) op = NOTE_OP_DOWN;
            else if (left_e) op = NOTE_OP_LEFT;
            else if (right_e) op = NOTE_OP_RIGHT;
            if (op != NOTE_OP_INSERT) moved = ne_kb_apply(ed, op, 0);
            else if (start_e) moved = ne_kb_apply(ed, NOTE_OP_INSERT, ' ');
            if (moved) ne_render(ed);
            if (a_e) ne_hw_to_tray(ed, &cur);
            else if (b_e) { hold.dir = 0; ne_kb_close(ed); }
            else if (select_e) {
                const char *fail;
                const bool gone = ne_menu(ed, &err, &fail);
                nu_btn_read(&cur, true);
                prev = cur;
                if (gone) break;
                hold.dir = 0;
                ne_after_menu(ed, &cur, err, fail);
            }
        } else if (ed->kb) {
            // ---- typing (§5). The keyboard owns every button; a Select TAP
            // asks for the menu, Select HELD on its own hides the keyboard
            // (the menu's Hide Keyboard without the menu). The Select still
            // held after that is no press in line select (edges only).
            nk_input_t in = nu_to_nk(&cur);
            int out = nk_step(&s_nk, &in, time_us_64(), &ed->doc, ne_kb_apply, ed);
            if (out & NK_OUT_TEXT) ne_render(ed);
            if (out & NK_OUT_KB) lv_obj_invalidate(s_nu->tray);
            if (out & NK_OUT_HIDE) {
                hold.dir = 0;
                ne_kb_close(ed);
            } else if (out & NK_OUT_MENU) {
                const char *fail;
                const bool gone = ne_menu(ed, &err, &fail);
                nu_btn_read(&cur, true);
                prev = cur;
                if (gone) break;
                hold.dir = 0;
                ne_after_menu(ed, &cur, err, fail);
            }
        } else if (ed->field >= 0) {
            // ---- date edit (§4.4): a visible modal picker, so Left/Right move
            // between the fields and Up/Down change one, as in Time & Battery.
            int step = ne_hold_step(&hold, up_e, down_e, cur.up, cur.down);
            if (step) { notes_date_step(&ed->draft, ed->field, step); ne_render(ed); }
            else if (left_e || right_e) {
                ed->field = (ed->field + (right_e ? 1 : 2)) % 3;
                ne_render(ed);
            } else if (start_e) {
                if (note_doc_set_date(&ed->doc, ed->draft) && ed->doc.dirty) ed->edit_us = time_us_64();
                ed->field = -1;
                hold.dir = 0;                    // the two modes read `hold` differently
                err = ne_save(ed) ? NULL : "Save failed";   // Start: Save writes it now
                ne_hints(ed, err);
                ne_render(ed);
            } else if (b_e) {
                ed->field = -1;                  // B: Exit, the draft is dropped
                hold.dir = 0;
                ne_hints(ed, err);
                ne_render(ed);
            }
        } else {
            // ---- line select (§4.2). Up/Down stop at the ends (no wrap in a
            // note); Left/Right page by a screen; A edits; B saves and leaves.
            const uint32_t n = ed->doc.n;
            const uint32_t vis = ne_vis_rows(ed);
            int ns = menu_nav_next(&hold, (int)ed->sel, (int)n, up_e && ed->sel > 0,
                                   down_e && ed->sel + 1 < n, cur.up, cur.down);
            if ((uint32_t)ns != ed->sel) { ed->sel = (uint32_t)ns; ne_render(ed); }
            else if (left_e || right_e) {
                uint32_t row = ne_first_row(ed, ed->sel), total = ne_total_rows(ed);
                if (right_e) row += vis;
                else row = (row > vis) ? row - vis : 0;
                uint32_t to = ne_line_at_row(ed, row);
                if (to != ed->sel) {
                    ed->sel = to;
                    uint32_t fr = ne_first_row(ed, to);
                    uint32_t max_top = total > vis ? total - vis : 0;
                    ed->top = fr < max_top ? fr : max_top;   // the page lands at the top
                    ne_render(ed);
                }
            } else if (a_e) {
                if (note_is_date_line(&ed->doc, ed->sel)) {
                    ed->field = 0;               // month first, as it reads
                    ed->draft = ed->doc.date;
                    hold.dir = 0;
                    ne_hints(ed, NULL);
                    ne_render(ed);
                } else {
                    hold.dir = 0;
                    if (ext_kb_any_connected()) { ne_hw_open(ed); ne_render(ed); }   // §9: A there brings the tray
                    else ne_kb_open(ed, &cur);   // A on a text line: type at its end
                }
            } else if (b_e) {
                if (ne_save(ed)) break;
                err = "Save failed";             // stay; B tries again
                ne_hints(ed, err);
            } else if (select_e) {
                const char *fail;
                const bool gone = ne_menu(ed, &err, &fail);
                nu_btn_read(&cur, true);
                prev = cur;
                if (gone) break;
                hold.dir = 0;
                ne_after_menu(ed, &cur, err, fail);
            }
        }

        // Autosave (§2.4): 30 s after the note first changed since its last save.
        if (ed->doc.dirty && time_us_64() - ed->edit_us >= NE_AUTOSAVE_US) {
            err = ne_save(ed) ? NULL : "Save failed";
            ed->edit_us = time_us_64();          // a failure retries 30 s later
            if (!ed->kb && ed->field < 0) ne_hints(ed, err);
        }
        nu_tick();
    }

    snprintf(out_name, cap, "%s", ed->name);
    note_doc_free(&ed->doc);
    free(ed->rows);
    free(ed);
    return true;
}

// ================================================================ keyboards ==
//
// §9. "Keyboard ->" in the editor's menu: the USB keyboard (the port turns
// host for the rest of the session), the remembered Bluetooth keyboard
// (connect / disconnect), Pair Bluetooth Keyboard ->, and Forget Keyboard.
// Rows carry the Bluetooth menu's dots: filled = connected, grey = on and
// waiting for one.

#if EXT_KB
#define NU_KB_WAIT_PAIR_US  (60ULL * 1000ULL * 1000ULL)   // a passkey takes a while to type
#define NU_KB_WAIT_CONN_US  (30ULL * 1000ULL * 1000ULL)
#define NU_KB_HINT_KEY_US   (3ULL * 1000ULL * 1000ULL)    // then suggest waking it

// Two centred lines in the body, nu_confirm's layout, with text that changes.
static lv_obj_t *nu_panel(lv_obj_t **l0, lv_obj_t **l1) {
    lv_obj_t *p = lv_obj_create(s_nu->cont);
    lv_obj_remove_style_all(p);
    lv_obj_clear_flag(p, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(p, DISP_HOR_RES, NOTES_BODY_H);
    lv_obj_align(p, LV_ALIGN_TOP_MID, 0, 7);
    lv_obj_t **ls[2] = { l0, l1 };
    for (int k = 0; k < 2; k++) {
        lv_obj_t *l = nu_label(p, "", k ? NOTES_COL_GREY : NOTES_COL_TEXT);
        lv_obj_set_size(l, NE_TEXT_W, NOTES_ROW);
        lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_pos(l, NE_TEXT_X, NU_CONFIRM_Y + k * NOTES_ROW);
        lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
        *ls[k] = l;
    }
    return p;
}

#if ENABLE_BT_KEYBOARD
// Connect to `mac` (pairing it if it's new, `pair`) and wait with the controls
// locked but B, the way the Bluetooth menu does: "Connecting...", the passkey
// to type when the keyboard asks for one, "Press a key on it" when it's slow
// (a sleeping keyboard only answers once woken). 1 = connected, 0 = not
// (B, or the wait ran out: the session is ended, the ESP powered down),
// -2 = shut down.
static int nu_kb_bt_wait(const uint8_t mac[6], const char *name, uint8_t name_len, bool pair) {
    char nm[ESP_LINK_BT_NAME_MAX + 1];
    uint8_t nl = name_len > ESP_LINK_BT_NAME_MAX ? ESP_LINK_BT_NAME_MAX : name_len;
    memcpy(nm, name, nl);
    nm[nl] = '\0';
    if (!nl) snprintf(nm, sizeof(nm), "%02X:%02X:%02X", mac[3], mac[4], mac[5]);

    const bool kb = nu_modal_begin();
    lv_obj_t *l0, *l1;
    lv_obj_t *p = nu_panel(&l0, &l1);
    lv_label_set_text(l0, "Connecting...");
    lv_label_set_text(l1, nm);
    lv_label_set_text(s_nu->hint_l, "");
    lv_label_set_text(s_nu->hint_r, "B: Stop");
    lv_timer_handler();                          // on screen before the ESP's boot blocks us

    int result = 0;
    if (ext_kb_bt_connect(mac)) {
        const uint64_t t0 = time_us_64();
        const uint64_t limit = pair ? NU_KB_WAIT_PAIR_US : NU_KB_WAIT_CONN_US;
        uint32_t shown_key = ESP_LINK_KB_PASSKEY_NONE;
        uint8_t shown_tries = 1;
        bool woke_hint = false;
        nu_btn_t cur, prev;
        nu_btn_read(&cur, true);
        prev = cur;
        while (true) {
            if (nu_poll_system()) { result = -2; break; }
            nu_btn_read(&cur, false);
            const bool b_e = NU_PRESSED(prev, cur, b);
            prev = cur;
            if (ext_kb_bt_connected()) { result = 1; break; }
            if (b_e || time_us_64() - t0 >= limit) break;
            const uint32_t key = ext_kb_bt_passkey();
            if (key != shown_key) {
                shown_key = key;
                if (key != ESP_LINK_KB_PASSKEY_NONE) {
                    char d[24];
                    snprintf(d, sizeof(d), "%06lu then Enter", (unsigned long)key);
                    lv_label_set_text(l0, "On the keyboard, type");
                    lv_label_set_text(l1, d);
                } else {
                    lv_label_set_text(l0, "Connecting...");
                    lv_label_set_text(l1, nm);
                    shown_tries = 1;                 // re-show the retry line below
                }
            }
            // A failed page is retried (ext_kb_bt_service); say so, with the
            // ESP's code (0x80 set = pairing refused, else the HID open status).
            const uint8_t tries = ext_kb_bt_tries();
            if (key == ESP_LINK_KB_PASSKEY_NONE && tries != shown_tries) {
                shown_tries = tries;
                char d[24];
                snprintf(d, sizeof(d), "Try %u, error %02X", tries, ext_kb_bt_last_err());
                lv_label_set_text(l1, d);
            }
            if (!woke_hint && key == ESP_LINK_KB_PASSKEY_NONE && time_us_64() - t0 >= NU_KB_HINT_KEY_US) {
                woke_hint = true;
                lv_label_set_text(l0, pair ? "Connecting..." : "Press a key on it");
            }
            nu_tick();
        }
    }
    if (result == 1) {
        ext_kb_bt_stop_paging();
        if (pair) ext_kb_bt_remember(mac, name, name_len);
    } else if (result == 0) {
        ext_kb_bt_end();                         // never leave the radio up for nothing
    }
    ext_kb_flush();
    lv_obj_del(p);
    nu_modal_end(kb);
    return result;
}

// Pair Bluetooth Keyboard ->: the ESP searches for ESP_BT_SCAN_MS and lists
// the keyboards it hears (in pairing mode); A on one pairs and connects it,
// B steps back. 1 = paired, 0 = not, -2 = shut down.
static int nu_kb_bt_pair(void) {
    typedef struct {
        char              label[BT_FOUND_MAX][BT_UI_LABEL_LEN];
        ig_menu_item_t    items[BT_FOUND_MAX];
        esp_link_bt_dev_t dev[BT_FOUND_MAX];
    } scan_t;
    scan_t *sc = (scan_t *)calloc(1, sizeof(scan_t));   // heap: ~800 B for a rare screen
    if (!sc) return 0;

    if (ext_kb_bt_on()) ext_kb_bt_end();         // one keyboard at a time

    const bool kb = nu_modal_begin();
    lv_obj_t *list = ui_menu_list_create(s_nu->cont);
    lv_obj_move_background(list);
    lv_label_set_text(s_nu->hint_l, "Searching...");
    lv_label_set_text(s_nu->hint_r, "B: Back");
    lv_timer_handler();

    int result = 0, found_n = 0, sel = 0, page = 0, pick = -1;
    bool scanning = ext_kb_bt_esp_up() &&
                    esp_link_bt_inquiry_kind(true, ESP_LINK_BT_SCAN_KEYBOARD);
    if (!scanning) lv_label_set_text(s_nu->hint_l, "Bluetooth failed");
    const uint64_t t0 = time_us_64();
    uint64_t next_poll = 0;
    nu_btn_t cur, prev;
    nu_btn_read(&cur, true);
    prev = cur;
    menu_nav_hold_t hold = {0};
    while (true) {
        if (nu_poll_system()) { result = -2; break; }
        nu_btn_read(&cur, false);
        const bool up_e = NU_PRESSED(prev, cur, up), down_e = NU_PRESSED(prev, cur, down);
        const bool a_e = NU_PRESSED(prev, cur, a), b_e = NU_PRESSED(prev, cur, b);
        prev = cur;
        if (b_e) break;
        const uint64_t now = time_us_64();
        if (scanning && now >= next_poll) {
            // As the Bluetooth menu's scan (bluetooth.h): the ESP's list only
            // grows, so a smaller count is a failed read, never a shorter list.
            next_poll = now + 700ULL * 1000ULL;
            int n = esp_link_bt_found_count();
            if (n > BT_FOUND_MAX) n = BT_FOUND_MAX;
            if (n > found_n) {
                int got = found_n;
                for (int i = found_n; i < n; i++) {
                    if (!esp_link_bt_get_found((uint8_t)i, &sc->dev[i])) break;
                    esp_link_bt_dev_t *d = &sc->dev[i];
                    uint8_t nl = d->name_len > ESP_LINK_BT_NAME_MAX ? ESP_LINK_BT_NAME_MAX : d->name_len;
                    if (nl) { memcpy(sc->label[i], d->name, nl); sc->label[i][nl] = '\0'; }
                    else snprintf(sc->label[i], BT_UI_LABEL_LEN, "%02X:%02X:%02X:%02X:%02X:%02X",
                                  d->mac[0], d->mac[1], d->mac[2], d->mac[3], d->mac[4], d->mac[5]);
                    sc->items[i] = (ig_menu_item_t){ sc->label[i], IG_ITEM_ACTION,
                                                     NULL, NULL, NULL, NULL, IG_ACT_NONE };
                    got = i + 1;
                }
                if (got != found_n) {
                    found_n = got;
                    draw_options_list(list, sc->items, found_n, sel, page, NOTES_COL_HILITE);
                    lv_label_set_text(s_nu->hint_l, "A: Pair");
                }
            }
            if (now - t0 >= (uint64_t)ESP_BT_SCAN_MS * 1000ULL) {
                esp_link_bt_inquiry_kind(false, ESP_LINK_BT_SCAN_KEYBOARD);
                scanning = false;
                lv_label_set_text(s_nu->hint_l, found_n ? "A: Pair" : "Nothing found");
            }
        }
        if (found_n) {
            const int ns = menu_nav_next(&hold, sel, found_n, up_e, down_e, cur.up, cur.down);
            if (ns != sel) {
                sel = ns;
                page = menu_nav_page(sel, page);
                draw_options_list(list, sc->items, found_n, sel, page, NOTES_COL_HILITE);
            } else if (a_e) { pick = sel; break; }
        }
        nu_tick();
    }
    if (scanning) esp_link_bt_inquiry_kind(false, ESP_LINK_BT_SCAN_KEYBOARD);
    lv_obj_del(list);
    nu_modal_end(kb);

    if (pick >= 0) {
        const esp_link_bt_dev_t *d = &sc->dev[pick];
        result = nu_kb_bt_wait(d->mac, d->name, d->name_len, true);
    } else if (!ext_kb_bt_on()) {
        bt_link_release();                       // scanned for nothing: radio off
    }
    ext_kb_flush();
    free(sc);
    return result;
}
#endif /* ENABLE_BT_KEYBOARD */

enum { NU_KB_USB, NU_KB_BT_DEV, NU_KB_BT_PAIR, NU_KB_BT_FORGET };

static int nu_kb_page(void) {
    int start = 0;
    while (true) {
        char usb[40], dev[ESP_LINK_BT_NAME_MAX + 24];
        const char *rows[4];
        int act[4], n = 0;
        (void)usb; (void)dev;
#if ENABLE_USB_KEYBOARD
        snprintf(usb, sizeof(usb), "%s USB Keyboard",
                 !ext_kb_usb_on() ? "  " : ext_kb_usb_connected() ? "\xE2\x80\xA2" : "#808080 \xE2\x80\xA2#");
        rows[n] = usb; act[n++] = NU_KB_USB;
#endif
#if ENABLE_BT_KEYBOARD
        if (ext_kb_bt_paired()) {
            char nm[ESP_LINK_BT_NAME_MAX + 1];
            ext_kb_bt_name(nm, sizeof(nm));
            snprintf(dev, sizeof(dev), "%s %s",
                     !ext_kb_bt_on() ? "  " : ext_kb_bt_connected() ? "\xE2\x80\xA2" : "#808080 \xE2\x80\xA2#", nm);
            rows[n] = dev; act[n++] = NU_KB_BT_DEV;
        }
        rows[n] = "Pair Bluetooth Keyboard ->"; act[n++] = NU_KB_BT_PAIR;
        if (ext_kb_bt_paired()) { rows[n] = "Forget Keyboard"; act[n++] = NU_KB_BT_FORGET; }
#endif
        const int r = nu_menu_run(rows, n, start);
        if (r < 0) return r;                     // B, or -2: shut down
        start = r;
        int w = 0;
        switch (act[r]) {
#if ENABLE_USB_KEYBOARD
        case NU_KB_USB:
            if (!ext_kb_usb_on() && ext_kb_usb_start()) {
                // Give a keyboard that's already plugged in its enumeration
                // (~0.5 s) so the row comes back with its dot.
                const uint64_t t0 = time_us_64();
                while (!ext_kb_usb_connected() && time_us_64() - t0 < 1500ULL * 1000ULL) {
                    if (nu_poll_system()) return -2;
                    nu_tick();
                }
            }
            break;
#endif
#if ENABLE_BT_KEYBOARD
        case NU_KB_BT_DEV:
            if (ext_kb_bt_on()) ext_kb_bt_end();    // connected or waiting: off
            else w = nu_kb_bt_wait(s_btkb.mac, s_btkb.name, s_btkb.name_len, false);
            break;
        case NU_KB_BT_PAIR:
            w = nu_kb_bt_pair();
            if (w == 1) start = 0;                  // back on the keyboard's own row
            break;
        case NU_KB_BT_FORGET:
            ext_kb_bt_forget();
            start = 0;
            break;
#endif
        default: break;
        }
        if (w == -2) return -2;
        ext_kb_flush();
    }
}
#endif /* EXT_KB */

// =================================================================== picker ==

// List `dir` and show it. `keep` names the entry to put the cursor on (the
// folder just left, a note just saved); without it, or when it isn't there,
// the cursor goes to row `fallback` (clamped) -- 0 is the + cell. `keep` must
// not point into s_nu->list: the old list is freed before it's looked up.
static void nu_open_dir_at(const char *dir, const char *keep, int fallback) {
    if (dir != s_nu->dir) snprintf(s_nu->dir, sizeof(s_nu->dir), "%s", dir);
    notes_list_free(&s_nu->list);
    s_nu->listed = s_nu->mounted && notes_fs_list(s_nu->dir, &s_nu->list);
    notes_list_sort(&s_nu->list, s_nu->by_name);
    s_nu->sel = (fallback < nu_rows()) ? fallback : nu_rows() - 1;
    if (s_nu->sel < 0) s_nu->sel = 0;
    if (keep && keep[0]) {
        int32_t i = notes_list_find(&s_nu->list, keep);
        if (i >= 0) s_nu->sel = (int)i + 1;
    }
    s_nu->chooser = -1;
    nu_render();
}

static void nu_open_dir(const char *dir, const char *keep) { nu_open_dir_at(dir, keep, 0); }

// List `dir` again after the card changed under it (a save, an archive, move,
// delete or rename): the cursor on `keep` if it's there, else on the row it
// was on (`fallback`), where the next item has moved up into the gap. If a
// change inside the Archive pruned `dir` away, the nearest folder that's
// still there is shown instead, the cursor on `keep` if it landed there (an
// item unarchived to /notes), else on the + cell.
static __attribute__((noinline)) void nu_relist(const char *dir_in, const char *keep, int fallback) {
    typedef struct { char dir[NOTES_PATH_MAX], child[FF_MAX_LFN + 1]; } relist_t;   // heap, not stack
    relist_t *r = (relist_t *)malloc(sizeof(relist_t));
    if (!r) { nu_open_dir_at(dir_in, keep, fallback); return; }
    snprintf(r->dir, sizeof(r->dir), "%s", dir_in);
    if (s_nu->mounted && notes_fs_existing_dir(r->dir, r->child, sizeof(r->child))) fallback = 0;
    nu_open_dir_at(r->dir, keep, fallback);
    free(r);
}

// The picker's helpers below are noinline: each holds a path or two (up to
// ~600 B), and inlined into run_notes_app they'd all sit on its stack for the
// whole session (measured: 2968 B) instead of only while they run.

// Start: flip the sort, remember it, keep the cursor on the same item.
static __attribute__((noinline)) void nu_toggle_sort(void) {
    char keep[FF_MAX_LFN + 1] = "";
    if (s_nu->sel > 0) snprintf(keep, sizeof(keep), "%s", notes_list_name(&s_nu->list, (uint32_t)(s_nu->sel - 1)));
    s_nu->by_name = !s_nu->by_name;
    notes_fs_save_sort_by_name(s_nu->by_name);
    notes_list_sort(&s_nu->list, s_nu->by_name);
    if (keep[0]) {
        int32_t i = notes_list_find(&s_nu->list, keep);
        if (i >= 0) s_nu->sel = (int)i + 1;
    }
    nu_render();
}

// A on a folder (or the Archive): go in.
static __attribute__((noinline)) void nu_enter(uint32_t i) {
    char path[NOTES_PATH_MAX];
    int n = snprintf(path, sizeof(path), "%s/%s", s_nu->dir, notes_list_name(&s_nu->list, i));
    if (n > 0 && n < (int)sizeof(path)) nu_open_dir(path, NULL);
}

// B inside a folder: back up to the parent, cursor on the folder we were in.
static __attribute__((noinline)) void nu_go_up(void) {
    char parent[NOTES_PATH_MAX], child[FF_MAX_LFN + 1];
    snprintf(parent, sizeof(parent), "%s", s_nu->dir);
    char *slash = strrchr(parent, '/');
    if (!slash || slash == parent) return;
    snprintf(child, sizeof(child), "%s", slash + 1);
    *slash = '\0';
    nu_open_dir(parent, child);
}

// Run the editor on a note (`name`) or a new one (NULL), then come back to
// this folder's list, re-read so the cursor lands on the note as saved (its
// name follows its title). A note that left from the editor's menu (archived,
// moved, deleted) leaves the cursor on the row it had. A note that wouldn't
// open says so, ROM-picker style.
static __attribute__((noinline)) void nu_edit(const char *name) {
    char saved[FF_MAX_LFN + 1];
    char dir[NOTES_PATH_MAX];
    snprintf(dir, sizeof(dir), "%s", s_nu->dir);
    const int was = s_nu->sel;
    bool opened = nu_editor(dir, name, saved, sizeof(saved));
    if (s_nk_up) nk_show(false);
    if (!opened) {
        nu_render();
        lv_label_set_text(s_nu->hint_l, "SD read failed");
        return;
    }
    nu_relist(dir, saved, was);
}

// ---- naming a new folder (§3.5) ---------------------------------------------
// The keyboard comes up over the bottom of the picker and the + card's first
// line is the name field. ⏎ creates the folder; B on an EMPTY name cancels
// (a held B that has just emptied the name doesn't -- only a fresh press);
// otherwise B is backspace, as everywhere on the keyboard. ⏎ on an empty name
// does nothing: it would make a folder called "Untitled", and ⏎ is the P
// tile's centre key, one stray A away (a blank new note isn't saved either).

static bool nu_fn_apply(void *host, note_op_t op, uint32_t cp) {
    (void)host;
    note_doc_t *d = &s_nu->fname;
    switch (op) {
    case NOTE_OP_NEWLINE:
        if (d->ln[0].len == 0) return false;
        s_nu->naming_done = 1;
        return true;
    case NOTE_OP_UP:
    case NOTE_OP_DOWN:    return false;          // one line: nothing to move to
    case NOTE_OP_BACKSPACE:
        if (d->ln[0].len == 0) {
            if (s_nk.rep != 1) s_nu->naming_done = -1;
            return false;
        }
        break;
    case NOTE_OP_INSERT:
        if (d->ln[0].len >= NOTES_STEM_MAX) return false;   // the most a folder name keeps
        break;
    default: break;
    }
    return note_apply(d, op, cp);
}

// A new folder (`rename_i` < 0, in the + card) or Rename (§6: entry
// `rename_i`, on its own card, the field starting as its current name with the
// caret at the end). Rename follows the same rules: ⏎ renames, B on an empty
// name cancels -- so hold B to clear the name, then tap B.
static void nu_naming_start(const nu_btn_t *live, int rename_i) {
    const char *init = (rename_i >= 0) ? notes_list_name(&s_nu->list, (uint32_t)rename_i) : "";
    // A one-line doc: line 0 is the name.
    if (!note_doc_load(&s_nu->fname, init, (uint32_t)strlen(init))) return;
    snprintf(s_nu->rename_from, sizeof(s_nu->rename_from), "%s", init);
    s_nu->naming = true;
    s_nu->renaming = (rename_i >= 0);
    s_nu->naming_done = 0;
    s_nu->chooser = -1;
    s_nu->sel = s_nu->renaming ? rename_i + 1 : 0;
    nk_show(true);
    nk_input_t in = nu_to_nk(live);
    nk_reset(&s_nk, &s_nu->fname, &in);
    nu_render();
}

static __attribute__((noinline)) void nu_naming_end(void) {
    const bool create = (s_nu->naming_done == 1), rename = s_nu->renaming;
    const note_line_t *l = &s_nu->fname.ln[0];
    char out[FF_MAX_LFN + 1] = "";
    bool ok = true;
    if (create)
        ok = rename ? notes_fs_rename_folder(s_nu->dir, s_nu->rename_from, l->s, l->len, out, sizeof(out))
                    : notes_fs_mkdir(s_nu->dir, l->s, l->len, out, sizeof(out));
    note_doc_free(&s_nu->fname);
    s_nu->naming = false;
    s_nu->renaming = false;
    s_nu->naming_done = 0;
    nk_show(false);
    if (create && ok) {
        char dir[NOTES_PATH_MAX];
        snprintf(dir, sizeof(dir), "%s", s_nu->dir);
        nu_open_dir(dir, out);                   // the cursor on the new (or renamed) folder
        return;
    }
    nu_render();
    if (!ok) {
        lv_label_set_text(s_nu->hint_l, rename ? "Rename failed" : "Save failed");
        lv_label_set_text(s_nu->hint_r, "");     // the failure gets the bar (71 + 50 px won't fit 122)
    }
}

// ---- the item menu (§6) -------------------------------------------------------
// Select on a note: Archive (Unarchive inside the Archive), Move to Folder ->,
// Delete. On a folder: Rename first. Nothing on the + cell or the Archive's
// own card. Move is left out when there's nowhere to move to.

// Picker shutdown: nothing open to save.
static void nu_shutdown(void) {
    notes_lights_down();
    notes_power_off();
}

// The second Delete question for a folder that isn't empty: what goes with it.
// Widest case "Delete 999 notes + 999 files?" is 143 px, inside the 150.
static void nu_delete_more(char *q, size_t cap, uint32_t notes, uint32_t others) {
    const char *ns = (notes == 1) ? "" : "s", *os = (others == 1) ? "" : "s";
    if (notes && others) snprintf(q, cap, "Delete %lu note%s + %lu file%s?", (unsigned long)notes, ns,
                                  (unsigned long)others, os);
    else if (notes) snprintf(q, cap, "Delete %lu note%s too?", (unsigned long)notes, ns);
    else snprintf(q, cap, "Delete %lu file%s too?", (unsigned long)others, os);
}

enum { NU_ROW_RENAME, NU_ROW_ARCHIVE, NU_ROW_MOVE, NU_ROW_DELETE };

// The item menu's strings: copies, because the list is freed by the re-list at
// the end. ~1.5 KB, so on the heap (8 KB core stacks).
typedef struct {
    char dir[NOTES_PATH_MAX], path[NOTES_PATH_MAX], to[NOTES_PATH_MAX];
    char name[FF_MAX_LFN + 1], out[FF_MAX_LFN + 1], title[NOTES_TITLE_SHOWN + 1];
} nu_item_strs_t;

static __attribute__((noinline)) void nu_item_menu(void) {
    const uint32_t i = (uint32_t)(s_nu->sel - 1);
    const notes_entry_t *e = &s_nu->list.e[i];
    if (e->kind == NOTES_KIND_ARCHIVE) return;
    const bool folder = (e->kind == NOTES_KIND_FOLDER);
    const bool in_arch = nfs_is_under(s_nu->dir, NOTES_ARCHIVE);
    nu_item_strs_t *s = (nu_item_strs_t *)malloc(sizeof(nu_item_strs_t));
    if (!s) return;
    char *const dir = s->dir, *const name = s->name, *const title = s->title;
    snprintf(dir, sizeof(s->dir), "%s", s_nu->dir);
    snprintf(name, sizeof(s->name), "%s", notes_list_name(&s_nu->list, i));
    snprintf(title, sizeof(s->title), "%s", notes_list_title(&s_nu->list, i));
    notes_list_t targets;
    if (!nfs_join(s->path, dir, name) || !notes_fs_move_targets(dir, folder ? s->path : NULL, &targets))
        memset(&targets, 0, sizeof(targets));

    const char *rows[4];
    int act[4], n = 0;
    if (folder) { rows[n] = "Rename"; act[n++] = NU_ROW_RENAME; }
    rows[n] = in_arch ? "Unarchive" : "Archive";
    act[n++] = NU_ROW_ARCHIVE;
    if (targets.n) { rows[n] = "Move to Folder ->"; act[n++] = NU_ROW_MOVE; }
    rows[n] = "Delete";
    act[n++] = NU_ROW_DELETE;

    const int was = s_nu->sel;
    const char *fail = NULL;
    bool changed = false, rename = false;
    int start = 0;
    while (true) {
        const int r = nu_menu_run(rows, n, start);
        if (r == -2) nu_shutdown();
        if (r < 0) break;
        if (act[r] == NU_ROW_RENAME) { rename = true; break; }
        if (act[r] == NU_ROW_ARCHIVE) {
            changed = in_arch ? notes_fs_unarchive(dir, name) : notes_fs_archive(dir, name);
            if (!changed) fail = in_arch ? "Unarchive failed" : "Archive failed";
            break;
        }
        if (act[r] == NU_ROW_MOVE) {
            const int p = nu_pick_target(&targets, s->to, sizeof(s->to));
            if (p == -2) nu_shutdown();
            if (p == 0) { start = r; continue; }   // B: back to this menu, on Move
            changed = notes_fs_move(dir, name, s->to, s->out, sizeof(s->out));
            if (!changed) fail = "Move failed";
            break;
        }
        // Delete: asked first; a folder that isn't empty is asked again, naming
        // what goes with it (delete takes everything below).
        int c = nu_confirm(folder ? "Delete this folder?" : "Delete this note?", title);
        if (c == -2) nu_shutdown();
        if (c == 1 && folder) {
            uint32_t nn = 0, oo = 0;
            if (notes_fs_count_contents(dir, name, &nn, &oo) && (nn || oo)) {
                char q[48];
                nu_delete_more(q, sizeof(q), nn, oo);
                c = nu_confirm(q, title);
                if (c == -2) nu_shutdown();
            }
        }
        if (c == 1) {
            changed = notes_fs_delete(dir, name);
            if (!changed) fail = "Delete failed";
        }
        break;
    }
    notes_list_free(&targets);

    if (rename) {
        free(s);
        nu_btn_t live;
        nu_btn_read(&live, true);                // the A that chose Rename is not a key press
        nu_naming_start(&live, (int)i);
        return;
    }
    if (changed) nu_relist(dir, name, was);      // `name` only stays here when it's an unarchive to /notes
    else nu_render();
    free(s);
    if (fail) {
        lv_label_set_text(s_nu->hint_l, fail);
        lv_label_set_text(s_nu->hint_r, "");     // up to 79 px: the failure gets the bar
    }
}

// ================================================================
// Notes entry point -- dispatched from main.c (APP_NOTES). Never returns.
// ================================================================
void run_notes_app(void) {
    hold_power();
    watchdog_enable(WATCHDOG_TIMEOUT_MS, true);
    gpio_write(IOX_AUDIO_EN, 0);                 // no sound anywhere in the app

    s_nu = (notes_ui_t *)calloc(1, sizeof(notes_ui_t));
    if (!s_nu) notes_exit();
    s_nu->chooser = -1;

    // Recovering mount, same as Photos. Kept mounted for the session.
    s_nu->mounted = sd_mount_retry("notes");
    if (s_nu->mounted) {
        notes_fs_mkdirs(NOTES_ROOT);             // cards formatted before Notes existed
        s_nu->by_name = notes_fs_load_sort_by_name();
#if ENABLE_BT_KEYBOARD
        ext_kb_bt_load();                        // the remembered Bluetooth keyboard (§9)
#endif
    }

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

    s_nu->cont = lv_obj_create(lv_scr_act());
    lv_obj_set_size(s_nu->cont, DISP_HOR_RES, DISP_VER_RES);
    lv_obj_center(s_nu->cont);
    lv_obj_set_style_bg_color(s_nu->cont, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_scrollbar_mode(s_nu->cont, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_bg_color(lv_scr_act(), lv_color_hex(0xFFFFFF), 0);

    // The body sits exactly where the ROM list's rows do (ui_menu_list_create:
    // TOP_MID +7 in the padded container = screen y 22), stripped of the
    // theme's padding so the cards and the editor's rows are placed in plain
    // pixels. The picker and the editor take turns filling it.
    s_nu->body = lv_obj_create(s_nu->cont);
    lv_obj_remove_style_all(s_nu->body);
    lv_obj_clear_flag(s_nu->body, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(s_nu->body, DISP_HOR_RES, NOTES_BODY_H);
    lv_obj_align(s_nu->body, LV_ALIGN_TOP_MID, 0, 7);
    lv_obj_set_style_bg_color(s_nu->body, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_bg_opa(s_nu->body, LV_OPA_COVER, 0);

    g_step_flash_period_ms = STEP_FLASH_NOTES_PERIOD_MS;   // steps flash every 30 s here
    lv_obj_t *top = create_top_bar(s_nu->cont, &s_nu->status);
    update_status_label(s_nu->status);

    nk_tray_create();
    nu_open_dir(NOTES_ROOT, NULL);

    __atomic_store_n(&show_gui, true, __ATOMIC_RELEASE);
    lv_tick_inc(1);
    lv_timer_handler();

    // Seed every button from the live pins: a press still held from the
    // launcher (it hands off on the A press) is not a fresh edge here
    // (project_button_handoff_gate).
    nu_btn_t cur, prev;
    nu_btn_read(&cur, true);
    prev = cur;
    menu_nav_hold_t hold = {0};

    while (true) {
        if (nu_poll_system()) { notes_lights_down(); notes_power_off(); }
        nu_btn_read(&cur, false);
        bool up_e = NU_PRESSED(prev, cur, up), down_e = NU_PRESSED(prev, cur, down);
        bool left_e = NU_PRESSED(prev, cur, left), right_e = NU_PRESSED(prev, cur, right);
        bool a_e = NU_PRESSED(prev, cur, a), b_e = NU_PRESSED(prev, cur, b);
        const bool start_e = NU_PRESSED(prev, cur, start), select_e = NU_PRESSED(prev, cur, select);
        prev = cur;
        bool reseed = false;                     // a sub-screen ran its own loop

#if EXT_KB
        // A USB / Bluetooth keyboard (§9): a folder's name is typed straight
        // in (Enter makes it, Esc cancels); everywhere else in the picker the
        // arrows, Enter and Esc stand in for the D-pad, A and B.
        if (s_nu->naming) {
            kb_ev_t kev;
            bool typed = false;
            while (!s_nu->naming_done && ext_kb_pop(&kev)) {
                switch (kev.kind) {
                case KB_K_CHAR:      typed |= nu_fn_apply(NULL, NOTE_OP_INSERT, kev.cp); break;
                case KB_K_BACKSPACE: typed |= nu_fn_apply(NULL, NOTE_OP_BACKSPACE, 0); break;
                case KB_K_LEFT:      typed |= nu_fn_apply(NULL, NOTE_OP_LEFT, 0); break;
                case KB_K_RIGHT:     typed |= nu_fn_apply(NULL, NOTE_OP_RIGHT, 0); break;
                case KB_K_ENTER:     nu_fn_apply(NULL, NOTE_OP_NEWLINE, 0); break;
                case KB_K_ESC:       s_nu->naming_done = -1; break;
                default: break;
                }
            }
            if (typed && !s_nu->naming_done) nu_render();
        } else {
            nu_kb_as_buttons(&up_e, &down_e, &left_e, &right_e, &a_e, &b_e);
        }
#endif

        if (s_nu->naming) {
            // A new folder's name: the keyboard owns every button (no menu here,
            // and a held Select does nothing: the keyboard is the only way out).
            nk_input_t in = nu_to_nk(&cur);
            int out = nk_step(&s_nk, &in, time_us_64(), &s_nu->fname, nu_fn_apply, NULL);
            if (s_nu->naming_done) nu_naming_end();
            else {
                if (out & NK_OUT_TEXT) nu_render();
                if (out & NK_OUT_KB) lv_obj_invalidate(s_nu->tray);
            }
        } else if (s_nu->chooser >= 0) {
            // The Note | Folder chooser is modal: Left/Right pick, A takes it,
            // B backs out.
            if (left_e || right_e) {
                int c = left_e ? 0 : 1;
                if (c != s_nu->chooser) { s_nu->chooser = c; nu_render(); }
            }
            if (a_e) {
                if (s_nu->chooser == 0) {
                    s_nu->chooser = -1;
                    nu_edit(NULL);
                    reseed = true;
                } else {
                    nu_naming_start(&cur, -1);
                }
            } else if (b_e) {
                s_nu->chooser = -1;
                nu_render();
            }
        } else if (s_nu->mounted) {
            const int rows = nu_rows(), pages = nu_pages(), page = nu_page();
            int ns = menu_nav_next(&hold, s_nu->sel, rows, up_e, down_e, cur.up, cur.down);
            if (ns != s_nu->sel) { s_nu->sel = ns; nu_render(); }
            else if (left_e && page > 0) { s_nu->sel = (page - 1) * NOTES_PER_PAGE; nu_render(); }
            else if (right_e && page < pages - 1) { s_nu->sel = (page + 1) * NOTES_PER_PAGE; nu_render(); }
            else if (a_e) {
                if (s_nu->sel == 0) {
                    s_nu->chooser = 0;           // Note is picked first
                    hold.dir = 0;
                    nu_render();
                } else if (s_nu->listed) {
                    uint32_t i = (uint32_t)(s_nu->sel - 1);
                    const notes_entry_t *e = &s_nu->list.e[i];
                    if (e->kind != NOTES_KIND_NOTE) nu_enter(i);
                    else if (!(e->flags & NOTES_F_TOO_BIG)) {
                        char name[FF_MAX_LFN + 1];
                        snprintf(name, sizeof(name), "%s", notes_list_name(&s_nu->list, i));
                        nu_edit(name);
                        reseed = true;
                    }
                }
            }
            else if (b_e) {
                if (nu_at_root()) notes_exit();
                nu_go_up();
            }
            else if (start_e && s_nu->listed) nu_toggle_sort();
            else if (select_e && s_nu->listed && s_nu->sel > 0) {
                nu_item_menu();                  // Archive / Move / Delete, Rename on folders (§6)
                reseed = true;
            }
        } else if (b_e) {
            notes_exit();                        // no card: B is the only thing to do
        }

        if (reseed) {
            // The editor ran its own loop: start from the live levels so the B
            // that closed it isn't seen here as a second press.
            nu_btn_read(&cur, true);
            prev = cur;
            hold.dir = 0;
        }
        nu_tick();
    }
}

#endif /* NOTES_APP_H */

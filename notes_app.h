#ifndef NOTES_APP_H
#define NOTES_APP_H

// ============================================================================
// notes_app.h — the Notes home-screen app (APP_NOTES). docs/notes-app.md.
//
// Built so far:
//   phase 1  the launcher slot and the app shell
//   phase 3  the picker (§3): 3 cards a page, the + cell on page 1, page dots,
//            Start = sort (remembered), folders in and out with the folder's
//            name in the top bar, the Note | Folder chooser on +
// Still to come: the editor (phase 4: A on a note, Note in the chooser), the
// keyboard (phase 5: Folder in the chooser) and the item menu (phase 6: Select).
//
// Made of proven pieces, nothing new at the system level:
//   * session = Photos': power latched + watchdog armed for the whole app, the
//     card mounted once with sd_mount_retry(), ONE exit path for B, the power
//     switch and low battery (notes_exit, = photo_shutdown_and_reboot)
//   * RAM = the Steps / G-Meter trick: LVGL draws into the idle GB framebuffers
//   * chrome = the ROM picker's: create_top_bar + create_bottom_bar in a
//     default-padded container (zeroing that padding pushes the bars off-screen
//     -- see step_app.h), ui_page_dots_* in the bottom rule, ui_label_marquee
//     for the selected title, menu_nav_next for Up/Down with hold-to-repeat
//   * storage = notes_fs.h / notes_model.h, host-tested by
//     tools/notes_host/run_tests.sh
//
// Header-only; run_notes_app() is dispatched from main.c and never returns.
// Include AFTER sd.h, battery.h and in_game_menu.h (bars, power, LVGL glue,
// pressed_edge, menu_nav_next).
// ============================================================================

// Every directory walk pets the watchdog per entry: a big folder must not
// outlast WATCHDOG_TIMEOUT_MS (2 s) while it lists.
#define NOTES_FS_TICK() watchdog_update()
#include "notes_fs.h"

#ifndef NOTES_LOOP_MS
#define NOTES_LOOP_MS 16
#endif

// ---- picker geometry (docs/notes-app.md §3.1) -------------------------------
// The body is the ROM list's nine 11 px rows, y = 22..120 on screen, split
// 0.5 pad / cell 2 / gap 1 / cell 2 / gap 1 / cell 2 / 0.5 pad.
#define NOTES_ROW          11
#define NOTES_BODY_H       102                           // y 22..123, down to the bottom rule
#define NOTES_CARD_X       6
#define NOTES_CARD_W       (DISP_HOR_RES - 2 * NOTES_CARD_X)   // 148
#define NOTES_CARD_H       (2 * NOTES_ROW)               // two rows: title + date
#define NOTES_CARD_Y0      (NOTES_ROW / 2)               // the half-row of padding
#define NOTES_CARD_PITCH   (NOTES_CARD_H + NOTES_ROW)    // cell + one-row gap
#define NOTES_PER_PAGE     3
#define NOTES_CARD_RADIUS  4
#define NOTES_TEXT_X       5                             // text inset inside a card

#define NOTES_COL_CARD     0xF0F0F0
#define NOTES_COL_TEXT     0x101010
#define NOTES_COL_GREY     0x909090                      // dates, counts, the Archive
#define NOTES_COL_FOLDER   0xE0A000                      // folder glyph
#define NOTES_COL_BLUE     0x1E88E5                      // inner focus (chooser, keys)

typedef struct {
    char            dir[NOTES_PATH_MAX];   // the folder on screen
    notes_list_t    list;
    bool            mounted;
    bool            listed;                // list is valid (the folder could be read)
    bool            by_name;               // sort: false = Date, true = Name
    int             sel;                   // row: 0 = the + cell, row r = entry r - 1
    int             chooser;               // -1 closed, 0 = Note, 1 = Folder
    lv_obj_t       *cont, *body, *title, *status, *bar, *hint_l, *hint_r;
    ui_page_dots_t *dots;
    int             bar_pages;             // page count the bar's dots were built for
    lv_coord_t      title_w;               // width last given to the top bar's left label
} notes_ui_t;

static notes_ui_t *s_nu;

static inline int nu_rows(void)  { return (int)s_nu->list.n + 1; }
static inline int nu_pages(void) { return (nu_rows() + NOTES_PER_PAGE - 1) / NOTES_PER_PAGE; }
static inline int nu_page(void)  { return s_nu->sel / NOTES_PER_PAGE; }
static inline bool nu_at_root(void) { return !nm_casecmp(s_nu->dir, NOTES_ROOT); }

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

// ------------------------------------------------------------------ widgets --

static lv_obj_t *nu_label(lv_obj_t *parent, const char *text, uint32_t color) {
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, UI_FONT_10, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
    lv_label_set_text(l, text);
    return l;
}

static lv_coord_t nu_text_w(const char *s, lv_text_flag_t flag) {
    return lv_txt_get_width(s, (uint32_t)strlen(s), UI_FONT_10, 0, flag);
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

static void nu_plus_card(int slot, bool selected) {
    lv_obj_t *c = nu_card(slot, selected);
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
    // The chooser (§3.5): a small + on line 1, "Note  Folder" on line 2. The
    // picked one is a blue pill (inner focus); both carry the same padding so
    // the words don't shift as the pill moves.
    lv_obj_t *p = nu_label(c, "+", NOTES_COL_TEXT);
    lv_obj_align(p, LV_ALIGN_TOP_MID, 0, 0);
    static const char *const words[2] = { "Note", "Folder" };
    for (int i = 0; i < 2; i++) {
        bool on = (s_nu->chooser == i);
        lv_obj_t *w = nu_label(c, words[i], on ? 0xFFFFFF : NOTES_COL_TEXT);
        lv_obj_set_style_pad_hor(w, 4, 0);
        if (on) {
            lv_obj_set_style_bg_color(w, lv_color_hex(NOTES_COL_BLUE), 0);
            lv_obj_set_style_bg_opa(w, LV_OPA_COVER, 0);
            lv_obj_set_style_radius(w, 3, 0);
        }
        lv_coord_t tw = lv_txt_get_width(words[i], strlen(words[i]), UI_FONT_10, 0, LV_TEXT_FLAG_NONE);
        lv_coord_t cx = NOTES_CARD_W * (1 + 2 * i) / 4;
        lv_obj_set_pos(w, cx - tw / 2 - 4, NOTES_ROW - 1);
    }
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
    uint32_t text_col = arch ? NOTES_COL_GREY : NOTES_COL_TEXT;
    lv_obj_t *icon = nu_label(c, LV_SYMBOL_DIRECTORY, arch ? NOTES_COL_GREY : NOTES_COL_FOLDER);
    lv_obj_set_pos(icon, NOTES_TEXT_X, 1);
    lv_coord_t iw = lv_txt_get_width(LV_SYMBOL_DIRECTORY, strlen(LV_SYMBOL_DIRECTORY), UI_FONT_10, 0,
                                     LV_TEXT_FLAG_NONE);
    nu_line1(c, NOTES_TEXT_X + iw + 3, title, text_col, selected);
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
    // would overlap. Peter's pick (2026-12-01): "Start: Sort" (50 px) +
    // "Select: Menu" (63 px). The bar doesn't name the mode; the order shows it.
    lv_label_set_text(s_nu->hint_l, "Start: Sort");
    // Select (the item menu) does nothing on the + cell, so it isn't offered there.
    bool menu = s_nu->listed && s_nu->sel > 0 && s_nu->chooser < 0;
    lv_label_set_text(s_nu->hint_r, menu ? "Select: Menu" : "");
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
}

static void nu_render(void) {
    lv_obj_clean(s_nu->body);
    int first = nu_page() * NOTES_PER_PAGE;
    for (int slot = 0; s_nu->mounted && slot < NOTES_PER_PAGE; slot++) {
        int row = first + slot;
        if (row >= nu_rows()) break;
        bool selected = (row == s_nu->sel);
        if (row == 0) nu_plus_card(slot, selected);
        else nu_entry_card(slot, (uint32_t)(row - 1), selected);
    }
    nu_sync_bar();
}

// Inside a folder the top bar's left label shows the folder's name, which
// shares the bar with the clock on the right. The clock can be 82 px
// ("12:52PM  100%+"), the step count takes its place every few seconds, and
// a BT glyph can lead it -- so the name gets whatever the widest of those
// leaves (plus 6 px of air) and LONG_DOT cuts the rest. Re-run whenever the
// clock's strings change. At /notes it's just "Pico Pal", as everywhere else.
static void nu_fit_title(void) {
    lv_coord_t w = LV_SIZE_CONTENT;
    if (!nu_at_root()) {
        lv_obj_update_layout(s_nu->title);
        lv_area_t ta, sa;
        lv_obj_get_coords(s_nu->title, &ta);
        lv_obj_get_coords(s_nu->status, &sa);       // right-aligned: x2 doesn't move
        lv_coord_t sw = nu_text_w(g_status_time_str, LV_TEXT_FLAG_NONE);
        lv_coord_t s2 = nu_text_w(g_status_steps_str, LV_TEXT_FLAG_NONE);
        lv_coord_t s3 = nu_text_w(lv_label_get_text(s_nu->status), LV_TEXT_FLAG_RECOLOR);
        if (s2 > sw) sw = s2;
        if (s3 > sw) sw = s3;
        w = (lv_coord_t)(sa.x2 + 1 - sw - 6 - ta.x1);
        if (w < 16) w = 16;
    }
    if (w != s_nu->title_w) {
        s_nu->title_w = w;
        lv_obj_set_width(s_nu->title, w);
    }
}

// "Pico Pal" at /notes, the folder's own name inside one (§3.1).
static void nu_set_title(void) {
    const char *name = "Pico Pal";
    if (!nu_at_root()) {
        const char *slash = strrchr(s_nu->dir, '/');
        name = slash ? slash + 1 : s_nu->dir;
    }
    lv_label_set_text(s_nu->title, name);
    nu_fit_title();
}

// List `dir` and show it. `keep` names the entry to put the cursor on (the
// folder just left, when going up); NULL puts it on the + cell.
static void nu_open_dir(const char *dir, const char *keep) {
    snprintf(s_nu->dir, sizeof(s_nu->dir), "%s", dir);
    notes_list_free(&s_nu->list);
    s_nu->listed = s_nu->mounted && notes_fs_list(s_nu->dir, &s_nu->list);
    notes_list_sort(&s_nu->list, s_nu->by_name);
    s_nu->sel = 0;
    if (keep) {
        int32_t i = notes_list_find(&s_nu->list, keep);
        if (i >= 0) s_nu->sel = (int)i + 1;
    }
    s_nu->chooser = -1;
    nu_set_title();
    nu_render();
}

// Start: flip the sort, remember it, keep the cursor on the same item.
static void nu_toggle_sort(void) {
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
static void nu_enter(uint32_t i) {
    char path[NOTES_PATH_MAX];
    int n = snprintf(path, sizeof(path), "%s/%s", s_nu->dir, notes_list_name(&s_nu->list, i));
    if (n > 0 && n < (int)sizeof(path)) nu_open_dir(path, NULL);
}

// B inside a folder: back up to the parent, cursor on the folder we were in.
static void nu_go_up(void) {
    char parent[NOTES_PATH_MAX], child[FF_MAX_LFN + 1];
    snprintf(parent, sizeof(parent), "%s", s_nu->dir);
    char *slash = strrchr(parent, '/');
    if (!slash || slash == parent) return;
    snprintf(child, sizeof(child), "%s", slash + 1);
    *slash = '\0';
    nu_open_dir(parent, child);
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
    // theme's padding so the cards can be placed in plain pixels.
    s_nu->body = lv_obj_create(s_nu->cont);
    lv_obj_remove_style_all(s_nu->body);
    lv_obj_clear_flag(s_nu->body, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(s_nu->body, DISP_HOR_RES, NOTES_BODY_H);
    lv_obj_align(s_nu->body, LV_ALIGN_TOP_MID, 0, 7);
    lv_obj_set_style_bg_color(s_nu->body, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_bg_opa(s_nu->body, LV_OPA_COVER, 0);

    lv_obj_t *top = create_top_bar(s_nu->cont, &s_nu->status);
    update_status_label(s_nu->status);
    // create_top_bar's first child is its left label ("Pico Pal"). It shows the
    // folder's name inside one, so it gets a width and a "..." for long names
    // -- the height is pinned to one row because LONG_DOT only cuts a label
    // whose height is fixed.
    s_nu->title = lv_obj_get_child(top, 0);
    lv_label_set_long_mode(s_nu->title, LV_LABEL_LONG_DOT);
    lv_obj_set_height(s_nu->title, NOTES_ROW);
    s_nu->title_w = -1;                          // nu_fit_title sets the width

    nu_open_dir(NOTES_ROOT, NULL);

    __atomic_store_n(&show_gui, true, __ATOMIC_RELEASE);
    lv_tick_inc(1);
    lv_timer_handler();

    // Seed every button from the live pins: a press still held from the
    // launcher (it hands off on the A press) is not a fresh edge here
    // (project_button_handoff_gate).
    read_io_expander_states(0);
    bool up = gpio_read(IOX_B_UP), down = gpio_read(IOX_B_DOWN);
    bool left = gpio_read(IOX_B_LEFT), right = gpio_read(IOX_B_RIGHT);
    bool a = gpio_read(IOX_B_A), b = gpio_read(IOX_B_B), start = gpio_read(IOX_B_START);
    bool select = gpio_read(GPIO_B_SELECT);
    bool prev_up = up, prev_down = down, prev_left = left, prev_right = right;
    bool prev_a = a, prev_b = b, prev_start = start, prev_select = select;
    menu_nav_hold_t hold = {0};

    while (true) {
        watchdog_update();

        if (battery_task_flag) {
            battery_task_flag = false;
#if ENABLE_BAT_MONITORING
            process_bat_percent();
#endif
            update_status_label(s_nu->status);   // the bar's fade timer redraws it
            nu_fit_title();                      // the clock may have grown (12:59 -> 1:00)
        }
#if ENABLE_BAT_MONITORING
        battery_dead_park();
#endif
        if (!gpio_read(GPIO_SW_OUT) || low_power_shutdown) notes_exit();

        if (!gpio_read(GPIO_IOX_nINT)) {
            read_io_expander_states(0);
            up    = gpio_read(IOX_B_UP);    down  = gpio_read(IOX_B_DOWN);
            left  = gpio_read(IOX_B_LEFT);  right = gpio_read(IOX_B_RIGHT);
            a     = gpio_read(IOX_B_A);     b     = gpio_read(IOX_B_B);
            start = gpio_read(IOX_B_START);
        }
        select = gpio_read(GPIO_B_SELECT);       // a direct pin, not on the expander

        const bool up_e = pressed_edge(prev_up, up), down_e = pressed_edge(prev_down, down);
        const bool left_e = pressed_edge(prev_left, left), right_e = pressed_edge(prev_right, right);
        const bool a_e = pressed_edge(prev_a, a), b_e = pressed_edge(prev_b, b);
        const bool start_e = pressed_edge(prev_start, start);
        const bool select_e = pressed_edge(prev_select, select);
        prev_up = up; prev_down = down; prev_left = left; prev_right = right;
        prev_a = a; prev_b = b; prev_start = start; prev_select = select;

        if (s_nu->chooser >= 0) {
            // The Note | Folder chooser is modal: Left/Right pick, A takes it,
            // B backs out.
            if (left_e || right_e) {
                int c = left_e ? 0 : 1;
                if (c != s_nu->chooser) { s_nu->chooser = c; nu_render(); }
            }
            if (a_e) {
                // Phase 4 opens the editor on a new note here; phase 5 brings up
                // the keyboard to name a new folder.
                s_nu->chooser = -1;
                nu_render();
            } else if (b_e) {
                s_nu->chooser = -1;
                nu_render();
            }
        } else if (s_nu->mounted) {
            const int rows = nu_rows(), pages = nu_pages(), page = nu_page();
            int ns = menu_nav_next(&hold, s_nu->sel, rows, up_e, down_e, up, down);
            if (ns != s_nu->sel) { s_nu->sel = ns; nu_render(); }
            else if (left_e && page > 0) { s_nu->sel = (page - 1) * NOTES_PER_PAGE; nu_render(); }
            else if (right_e && page < pages - 1) { s_nu->sel = (page + 1) * NOTES_PER_PAGE; nu_render(); }
            else if (a_e) {
                if (s_nu->sel == 0) {
                    s_nu->chooser = 0;               // Note is picked first
                    hold.dir = 0;
                    nu_render();
                } else if (s_nu->listed) {
                    uint32_t i = (uint32_t)(s_nu->sel - 1);
                    if (s_nu->list.e[i].kind != NOTES_KIND_NOTE) nu_enter(i);
                    // A note opens in the editor in phase 4.
                }
            }
            else if (b_e) {
                if (nu_at_root()) notes_exit();
                nu_go_up();
            }
            else if (start_e && s_nu->listed) nu_toggle_sort();
            else if (select_e) {
                // Phase 6: the item menu (Archive / Move / Delete, Rename on folders).
            }
        } else if (b_e) {
            notes_exit();                        // no card: B is the only thing to do
        }

        lv_tick_inc(NOTES_LOOP_MS);
        lv_timer_handler();
        sleep_ms(NOTES_LOOP_MS);
    }
}

#endif /* NOTES_APP_H */

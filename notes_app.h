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
//   phase 4  the editor (§4): open a note or start a new one, line select
//            with the yellow highlight, the faux-bold title, word-wrapped
//            lines, the @ date editor, saving (on B, autosave, power-off)
// Still to come: the keyboard (phase 5: A on a text line, Folder in the
// chooser) and the item menu (phase 6: Select).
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
//   * text = LVGL's own line breaker (_lv_txt_get_next_line), so the editor's
//     rows are exactly the rows a wrapped label would draw
//   * storage = notes_fs.h / notes_model.h, host-tested by
//     tools/notes_host/run_tests.sh
//
// Header-only; run_notes_app() is dispatched from main.c and never returns.
// Include AFTER sd.h, battery.h, rtc.h and in_game_menu.h (bars, power, LVGL
// glue, the clock, pressed_edge, menu_nav_next).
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

// ---- editor geometry (§4.1) -------------------------------------------------
#define NE_TEXT_X          5                             // 5 px margins, 150 px of text
#define NE_TEXT_W          (DISP_HOR_RES - 2 * NE_TEXT_X)
#define NE_VIS_ROWS        (NOTES_BODY_H / NOTES_ROW)    // 9 whole rows (+ a 3 px sliver)
#define NE_AUTOSAVE_US     (30ULL * 1000ULL * 1000ULL)   // §2.4: at most 30 s of typing lost

#define NOTES_COL_CARD     0xF0F0F0
#define NOTES_COL_TEXT     0x101010
#define NOTES_COL_GREY     0x909090                      // dates, counts, the Archive
#define NOTES_COL_FOLDER   0xE0A000                      // folder glyph
#define NOTES_COL_BLUE     0x1E88E5                      // inner focus (chooser, date field, keys)
#define NOTES_COL_HILITE   0xFFE45C                      // the selected line: yellow highlighter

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

// The app's only way out: B, the power switch and a low battery all land here,
// after the editor (if open) has saved. Unmount, let the card finish any write
// before Vcc can drop (sd_settle_for_power_off -- see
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

static void nu_tick(void) {
    lv_tick_inc(NOTES_LOOP_MS);
    lv_timer_handler();
    sleep_ms(NOTES_LOOP_MS);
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
        lv_coord_t tw = nu_text_w(words[i], LV_TEXT_FLAG_NONE);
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
    lv_coord_t iw = nu_text_w(LV_SYMBOL_DIRECTORY, LV_TEXT_FLAG_NONE);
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
    // would overlap. Peter's pick (2026-12-01): "Select: Menu" (63 px) on the
    // LEFT -- Select is the left-most button -- and "Start: Sort" (50 px) on
    // the right. The bar doesn't name the sort; the order of the cards shows it.
    // Select (the item menu) does nothing on the + cell, so it isn't offered there.
    bool menu = s_nu->listed && s_nu->sel > 0 && s_nu->chooser < 0;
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

// Battery tick, clock refresh and the dead-battery park, shared by every loop
// in the app. True when the app must shut down (switch off / low battery);
// the caller saves first if it has something open.
static bool nu_poll_system(void) {
    watchdog_update();
    if (battery_task_flag) {
        battery_task_flag = false;
#if ENABLE_BAT_MONITORING
        process_bat_percent();
#endif
        update_status_label(s_nu->status);       // the bar's fade timer redraws it
        nu_fit_title();                          // the clock may have grown (12:59 -> 1:00)
    }
#if ENABLE_BAT_MONITORING
    battery_dead_park();
#endif
    return !gpio_read(GPIO_SW_OUT) || low_power_shutdown;
}

// =================================================================== editor ==
//
// §4. The note is a note_doc_t (notes_model.h); every change goes through
// note_apply() or note_doc_set_date(), and `dirty` decides whether there is
// anything to write. The screen is the picker's body, re-filled on every
// input (never per frame): a yellow bar behind the selected line, then one
// label per visible row.

typedef struct {
    note_doc_t   doc;
    char         dir[NOTES_PATH_MAX];
    char         name[FF_MAX_LFN + 1];   // the file on the card; "" until a new note's first save
    bool         is_new;
    uint16_t    *rows;                   // wrapped rows per line
    uint32_t     rows_cap;
    uint32_t     sel;                    // the highlighted line
    uint32_t     top;                    // first row on screen
    int          field;                  // date edit: -1 off, 0 month, 1 day, 2 year
    notes_date_t draft;                  // the date being edited
    uint64_t     edit_us;                // when the doc last became dirty (autosave)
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

// One row of text at body-y `y`. The row is a slice of the line's buffer:
// NUL-terminate it in place for the copy lv_label_set_text makes, then put the
// byte back (never touching a string literal's terminator).
static void ne_row_label(const char *s, uint32_t len, lv_coord_t x, lv_coord_t y, uint32_t color, bool bold) {
    char *p = (char *)s;
    char keep = p[len];
    if (keep) p[len] = '\0';
    lv_obj_t *l = nu_label(s_nu->body, s, color);
    if (keep) p[len] = keep;
    if (bold) {
        lv_obj_set_style_text_letter_space(l, 1, 0);
        lv_obj_add_event_cb(l, ne_bold_cb, LV_EVENT_ALL, NULL);
        lv_obj_refresh_ext_draw_size(l);
    }
    lv_obj_set_pos(l, x, y);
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
        ne_row_label("Title", 5, NE_TEXT_X, y0, NOTES_COL_GREY, true);
        return;
    }
    uint32_t off = 0;
    for (lv_coord_t y = y0; off < d->ln[i].len && y < NOTES_BODY_H; y += NOTES_ROW) {
        uint32_t n = ne_next_row(d, i, off);
        if (y + NOTES_ROW > 0) ne_row_label(d->ln[i].s + off, n, NE_TEXT_X, y, NOTES_COL_TEXT, bold);
        off += n;
    }
}

static void ne_render(nu_ed_t *ed) {
    lv_obj_clean(s_nu->body);
    // Keep the highlighted line on screen (its first rows, if it's taller).
    uint32_t first = ne_first_row(ed, ed->sel);
    uint32_t span = ed->rows[ed->sel] < NE_VIS_ROWS ? ed->rows[ed->sel] : NE_VIS_ROWS;
    if (first < ed->top) ed->top = first;
    else if (first + span > ed->top + NE_VIS_ROWS) ed->top = first + span - NE_VIS_ROWS;

    uint32_t row = 0;
    for (uint32_t i = 0; i < ed->doc.n && row <= ed->top + NE_VIS_ROWS; i++) {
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
}

static void ne_hints(const nu_ed_t *ed, const char *err) {
    if (err) {
        lv_label_set_text(s_nu->hint_l, err);
        lv_label_set_text(s_nu->hint_r, "B: Retry");
    } else if (ed->field >= 0) {                 // Time & Battery's date-edit hints
        lv_label_set_text(s_nu->hint_l, "Start: Save");
        lv_label_set_text(s_nu->hint_r, "B: Exit");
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
    ne_render(ed);

    nu_btn_t cur, prev;
    nu_btn_read(&cur, true);
    prev = cur;                                  // the A that opened us is not a fresh press
    menu_nav_hold_t hold = {0};
    const char *err = NULL;

    while (true) {
        if (nu_poll_system()) { ne_save(ed); notes_exit(); }
        nu_btn_read(&cur, false);
        const bool up_e = NU_PRESSED(prev, cur, up), down_e = NU_PRESSED(prev, cur, down);
        const bool left_e = NU_PRESSED(prev, cur, left), right_e = NU_PRESSED(prev, cur, right);
        const bool a_e = NU_PRESSED(prev, cur, a), b_e = NU_PRESSED(prev, cur, b);
        const bool start_e = NU_PRESSED(prev, cur, start);
        prev = cur;

        if (ed->field >= 0) {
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
            int ns = menu_nav_next(&hold, (int)ed->sel, (int)n, up_e && ed->sel > 0,
                                   down_e && ed->sel + 1 < n, cur.up, cur.down);
            if ((uint32_t)ns != ed->sel) { ed->sel = (uint32_t)ns; ne_render(ed); }
            else if (left_e || right_e) {
                uint32_t row = ne_first_row(ed, ed->sel), total = ne_total_rows(ed);
                if (right_e) row += NE_VIS_ROWS;
                else row = (row > NE_VIS_ROWS) ? row - NE_VIS_ROWS : 0;
                uint32_t to = ne_line_at_row(ed, row);
                if (to != ed->sel) {
                    ed->sel = to;
                    uint32_t fr = ne_first_row(ed, to);
                    uint32_t max_top = total > NE_VIS_ROWS ? total - NE_VIS_ROWS : 0;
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
                }
                // A on a text line brings up the keyboard: phase 5.
            } else if (b_e) {
                if (ne_save(ed)) break;
                err = "Save failed";             // stay; B tries again
                ne_hints(ed, err);
            }
        }

        // Autosave (§2.4): 30 s after the note last changed.
        if (ed->doc.dirty && time_us_64() - ed->edit_us >= NE_AUTOSAVE_US) {
            err = ne_save(ed) ? NULL : "Save failed";
            ed->edit_us = time_us_64();          // a failure retries 30 s later
            if (ed->field < 0) ne_hints(ed, err);
        }
        nu_tick();
    }

    snprintf(out_name, cap, "%s", ed->name);
    note_doc_free(&ed->doc);
    free(ed->rows);
    free(ed);
    return true;
}

// =================================================================== picker ==

// List `dir` and show it. `keep` names the entry to put the cursor on (the
// folder just left, a note just saved); NULL puts it on the + cell.
static void nu_open_dir(const char *dir, const char *keep) {
    if (dir != s_nu->dir) snprintf(s_nu->dir, sizeof(s_nu->dir), "%s", dir);
    notes_list_free(&s_nu->list);
    s_nu->listed = s_nu->mounted && notes_fs_list(s_nu->dir, &s_nu->list);
    notes_list_sort(&s_nu->list, s_nu->by_name);
    s_nu->sel = 0;
    if (keep && keep[0]) {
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

// Run the editor on a note (`name`) or a new one (NULL), then come back to
// this folder's list, re-read so the cursor lands on the note as saved (its
// name follows its title). A note that wouldn't open says so, ROM-picker style.
static void nu_edit(const char *name) {
    char saved[FF_MAX_LFN + 1];
    char dir[NOTES_PATH_MAX];
    snprintf(dir, sizeof(dir), "%s", s_nu->dir);
    if (!nu_editor(dir, name, saved, sizeof(saved))) {
        nu_render();
        lv_label_set_text(s_nu->hint_l, "SD read failed");
        return;
    }
    nu_open_dir(dir, saved);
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
    // theme's padding so the cards and the editor's rows are placed in plain
    // pixels. The picker and the editor take turns filling it.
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
    nu_btn_t cur, prev;
    nu_btn_read(&cur, true);
    prev = cur;
    menu_nav_hold_t hold = {0};

    while (true) {
        if (nu_poll_system()) notes_exit();
        nu_btn_read(&cur, false);
        const bool up_e = NU_PRESSED(prev, cur, up), down_e = NU_PRESSED(prev, cur, down);
        const bool left_e = NU_PRESSED(prev, cur, left), right_e = NU_PRESSED(prev, cur, right);
        const bool a_e = NU_PRESSED(prev, cur, a), b_e = NU_PRESSED(prev, cur, b);
        const bool start_e = NU_PRESSED(prev, cur, start), select_e = NU_PRESSED(prev, cur, select);
        prev = cur;
        bool reseed = false;                     // a sub-screen ran its own loop

        if (s_nu->chooser >= 0) {
            // The Note | Folder chooser is modal: Left/Right pick, A takes it,
            // B backs out.
            if (left_e || right_e) {
                int c = left_e ? 0 : 1;
                if (c != s_nu->chooser) { s_nu->chooser = c; nu_render(); }
            }
            if (a_e) {
                bool note = (s_nu->chooser == 0);
                s_nu->chooser = -1;
                if (note) { nu_edit(NULL); reseed = true; }
                else nu_render();                // Folder: named with the keyboard, phase 5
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
            else if (select_e) {
                // Phase 6: the item menu (Archive / Move / Delete, Rename on folders).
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

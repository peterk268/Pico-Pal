// archive.h — Settings > Archive: move games / songs out of sight and back.
//
// Archiving is a plain f_rename into an Archive sub-folder. Neither scanner
// recurses (the ROM prefetch reads "" + "GBC" + "GG" + "SMS", the music scan
// "music" + ""), so a file in GBC/Archive, GG/Archive, SMS/Archive or
// music/Archive simply drops out
// of both lists with no filter anywhere. A same-volume rename only rewrites the directory entry, so it
// is instant for any file size, and FatFs carries the entry's timestamps across
// -- a restored song keeps its "date added" for the Newest sort.
//
//   GB games  live: "" + GBC/       archive: GBC/Archive     restore -> GBC/
//   GG games  live: "" + GG/        archive: GG/Archive      restore -> GG/
//   SMS games live: "" + SMS/       archive: SMS/Archive     restore -> SMS/
//   NES games live: "" + NES/       archive: NES/Archive     restore -> NES/
//   Music     live: music/ + ""     archive: music/Archive   restore -> music/
// (Game Boy, Game Gear and Master System games are ONE list, as in the ROM picker; each goes
// to its own system's folders, picked by its extension.)
//
// Restores never go back to the card root; that is deliberate tidying. Saves are
// left where they are: build_save_path() keys <system>/Saves by the ROM's
// BASENAME, so a restored game finds its save again. Music resume/queue survive through
// the v5 name hashes in mp3_resume_t.
//
// UI: one list per kind on the ROM picker's model -- 9-row pages, page dots in
// the bottom bar, the selected row marqueed. Archived rows are grey.
//   Up/Down      move (within the page)   A        archive / restore the row
//   L/R tap      page                     SELECT   view: All / Archived / Unarchived
//   L/R hold     jump a letter (repeats)  B        apply every change, then back
// Nothing touches the card until B, which applies the lot in one pass with
// power latched.
//
// Include order: AFTER settings_app.h (run_prefs_submenu, settings_drain_b_release,
// SETTINGS_APP_ACCENT), which forward-declares run_archive_hub().
#pragma once

#define ARC_MAX_FILES     MP3_MAX_TRACKS      // live + archived together
#define ARC_POOL_START    (64u * 1024u)       // name pool; doubles as needed
#define ARC_PAGE_ROWS     MAX_FILES           // same 9-row page as the ROM picker
// 0 = Up/Down wrap inside the current page and only L/R change pages, exactly
// like the ROM picker. 1 = Up/Down run straight through the whole list.
#define ARC_UD_CROSSES_PAGES 0
#define ARC_HOLD_US       400000u             // L/R held this long = letter jump
#define ARC_REPEAT_US     250000u             // ...then one more every this long
// One f_rename looks the name up in BOTH folders (a linear walk of each) and,
// for a long name, may try several short names against the target. In a
// 20k-file music/ that is a couple of MB of directory reads per move, so the
// batch runs under the widest dog the RP2350 allows (~8.3 s max).
#define ARC_APPLY_WDT_MS  8000

_Static_assert(ARC_MAX_FILES <= 65535, "the view is a uint16_t index array");

#define ARC_MAX_DIRS      11

typedef struct {
    const char *dirs[ARC_MAX_DIRS];           // every folder this kind lives in
    uint8_t     ndirs;
    uint16_t    archive_mask;                 // bit d: dirs[d] is an archive folder
    bool      (*is_file)(const char *name);
    // dirs[] slot a file of this NAME is archived to / restored to.
    uint8_t   (*archive_dir)(const char *name);
    uint8_t   (*home_dir)(const char *name);
    uint32_t    accent;
    const char *empty;                        // the only row when there are no files
} arc_kind_t;

// Games: GB, Game Gear, Master System, NES and (ENABLE_GBA) GBA, each to its
// own system's folders. A GBA ROM moved and moved back keeps its flash cache:
// f_rename keeps the name, size and date the cache tag checks (gba_load.h).
static bool    arc_game_is_gba(const char *n)      { return ENABLE_GBA && has_gba_extension(n); }
static bool    arc_game_is_file(const char *n)     { return has_gb_extension(n) || has_gg_extension(n) ||
                                                            has_sms_extension(n) || has_nes_extension(n) ||
                                                            arc_game_is_gba(n); }
static uint8_t arc_game_archive_dir(const char *n) { return arc_game_is_gba(n) ? 10 : has_nes_extension(n) ? 8 :
                                                            has_sms_extension(n) ? 6 : has_gg_extension(n) ? 4 : 2; }
static uint8_t arc_game_home_dir(const char *n)    { return arc_game_is_gba(n) ? 9 : has_nes_extension(n) ? 7 :
                                                            has_sms_extension(n) ? 5 : has_gg_extension(n) ? 3 : 1; }
static const arc_kind_t arc_games = {
    { "", "GBC", "GBC/Archive", "GG", "GG/Archive", "SMS", "SMS/Archive", "NES", "NES/Archive",
      "GBA", "GBA/Archive" }, ENABLE_GBA ? 11 : 9,
    (1u << 2) | (1u << 4) | (1u << 6) | (1u << 8) | (1u << 10),
    arc_game_is_file, arc_game_archive_dir, arc_game_home_dir, IG_MENU_ACCENT, "No games"
};

static uint8_t arc_music_archive_dir(const char *n) { (void)n; return 2; }
static uint8_t arc_music_home_dir(const char *n)    { (void)n; return 0; }
static const arc_kind_t arc_music = {
    { MUSIC_DIR, "", MUSIC_DIR "/Archive" }, 3, (1u << 2),
    has_audio_extension, arc_music_archive_dir, arc_music_home_dir, MP3_MENU_ACCENT, "No music"
};

typedef struct {
    uint32_t name;                            // offset into s_arc_pool
    uint8_t  dir;                             // dirs[] slot the file is in NOW
    uint8_t  archived;                        // on the card: in the archive folder
    uint8_t  want;                            // what the user asked for (applied on B)
    uint8_t  pad;
} arc_entry_t;

enum { ARC_VIEW_ALL = 0, ARC_VIEW_ARCHIVED, ARC_VIEW_LIVE, ARC_VIEW_COUNT };
// Shown in the left hint beside "B: Save" -- 122px for both labels in the bar,
// so these stay at or under 76px (Nunito Medium 10) to keep the 10px gap the
// other screens' tightest pair has. "Show: Unarchived" was 87 and overlapped.
static const char *const arc_view_names[ARC_VIEW_COUNT] = {
    "All", "Archived", "Unarchived"
};

static const arc_kind_t *s_arc_kind     = NULL;
static arc_entry_t      *s_arc_ent      = NULL;
static int               s_arc_n        = 0;
static char             *s_arc_pool     = NULL;
static uint32_t          s_arc_pool_len = 0;
static uint32_t          s_arc_pool_cap = 0;
static uint16_t         *s_arc_view     = NULL;  // sorted entry indices passing the view
static int               s_arc_view_n   = 0;
static int               s_arc_pending  = 0;     // entries with want != archived

static inline const char *arc_name(const arc_entry_t *e) { return s_arc_pool + e->name; }

// Where the list lives. Settings > Archive leaves it on plain malloc (SRAM
// first). The alarm sound picker (alarm_sounds.h) sets this for its scan: it
// plays audio while the list is up, and the decoder has to get SRAM -- core0
// decoding out of PSRAM with the display live draws white lines. A 20k-track
// list is ~1.2 MB, which fits the explicit PSRAM heap the music playlist uses
// (the music app isn't running in the alarm). Set it only while no list exists:
// arc_free() releases to whichever heap the flag names.
static bool s_arc_in_psram = false;
static void *arc_mem_alloc(size_t n) { return s_arc_in_psram ? psram_malloc(n) : malloc(n); }
static void  arc_mem_free(void *p)   { if (!p) return; if (s_arc_in_psram) psram_free(p); else free(p); }

static void arc_free(void) {
    arc_mem_free(s_arc_ent);  s_arc_ent  = NULL;
    arc_mem_free(s_arc_pool); s_arc_pool = NULL;
    arc_mem_free(s_arc_view); s_arc_view = NULL;
    s_arc_n = s_arc_view_n = s_arc_pending = 0;
    s_arc_pool_len = s_arc_pool_cap = 0;
}

// Append a NUL-terminated name to the pool. Entries hold OFFSETS, so the pool
// can move when it grows. Returns UINT32_MAX when out of memory.
static uint32_t arc_pool_add(const char *s) {
    uint32_t len = (uint32_t)strlen(s) + 1;
    if (s_arc_pool_len + len > s_arc_pool_cap) {
        uint32_t cap = s_arc_pool_cap ? s_arc_pool_cap : ARC_POOL_START;
        while (s_arc_pool_len + len > cap) cap *= 2;
        char *p;
        if (s_arc_in_psram) {   // the explicit PSRAM heap has no realloc
            p = (char *)psram_malloc(cap);
            if (!p) return UINT32_MAX;
            if (s_arc_pool) { memcpy(p, s_arc_pool, s_arc_pool_len); psram_free(s_arc_pool); }
        } else {
            p = (char *)realloc(s_arc_pool, cap);
            if (!p) return UINT32_MAX;
        }
        s_arc_pool = p; s_arc_pool_cap = cap;
    }
    uint32_t off = s_arc_pool_len;
    memcpy(s_arc_pool + off, s, len);
    s_arc_pool_len += len;
    return off;
}

// Same order as the ROM picker and the music Songs list (mp3_name_cmp is the
// one both use), so a file sits where the user is used to finding it.
static int arc_cmp(const void *a, const void *b) {
    const arc_entry_t *ea = (const arc_entry_t *)a, *eb = (const arc_entry_t *)b;
    int c = mp3_name_cmp(arc_name(ea), arc_name(eb));
    return c ? c : (int)ea->dir - (int)eb->dir;
}

// "dir/name", or just "name" for the card root.
static void arc_join(char *out, size_t out_sz, const char *dir, const char *name) {
    if (dir[0]) snprintf(out, out_sz, "%s/%s", dir, name);
    else        snprintf(out, out_sz, "%s", name);
}

// Read all three folders into s_arc_ent and sort. SD-protected like every other
// card access in the Settings app (it runs power-unlatched with the dog off).
static bool arc_scan(const arc_kind_t *k) {
    arc_free();
    s_arc_kind = k;
    s_arc_ent  = (arc_entry_t *)arc_mem_alloc(ARC_MAX_FILES * sizeof(arc_entry_t));
    s_arc_view = (uint16_t *)arc_mem_alloc(ARC_MAX_FILES * sizeof(uint16_t));
    if (!s_arc_ent || !s_arc_view) { arc_free(); return false; }

    hold_power();
    watchdog_enable(WATCHDOG_TIMEOUT_MS, true);
    bool ok = sd_mount_retry("archive");
    if (ok) {
        static DIR     dir;
        static FILINFO fno;
        for (uint8_t d = 0; d < k->ndirs && s_arc_n < ARC_MAX_FILES; d++) {
            // A missing folder (no Archive yet, no GBC/ or GG/) is just empty.
            const uint8_t arch = (uint8_t)((k->archive_mask >> d) & 1u);
            if (f_opendir(&dir, k->dirs[d]) != FR_OK) continue;
            while (s_arc_n < ARC_MAX_FILES &&
                   f_readdir(&dir, &fno) == FR_OK && fno.fname[0]) {
                watchdog_update();
                if (fno.fattrib & AM_DIR)  continue;
                if (fno.fname[0] == '.')   continue;   // hidden / ._ metadata
                if (!k->is_file(fno.fname)) continue;
                uint32_t off = arc_pool_add(fno.fname);
                if (off == UINT32_MAX) break;
                s_arc_ent[s_arc_n++] = (arc_entry_t){ off, d, arch, arch, 0 };
            }
            f_closedir(&dir);
        }
        f_unmount(sd_get_by_num(0)->pcName);
    }
    watchdog_update();
    release_power();
    watchdog_disable();
    if (!ok) { arc_free(); return false; }

    qsort(s_arc_ent, (size_t)s_arc_n, sizeof(arc_entry_t), arc_cmp);
    printf("[archive] %d files (%u B of names)\n", s_arc_n, (unsigned)s_arc_pool_len);
    return true;
}

static void arc_build_view(int view) {
    s_arc_view_n = 0;
    for (int i = 0; i < s_arc_n; i++) {
        bool a = s_arc_ent[i].want;
        if (view == ARC_VIEW_ARCHIVED && !a) continue;
        if (view == ARC_VIEW_LIVE     &&  a) continue;
        s_arc_view[s_arc_view_n++] = (uint16_t)i;
    }
}

static inline arc_entry_t *arc_at(int v) { return &s_arc_ent[s_arc_view[v]]; }

// Letter-jump key: the lowercased first letter, or one shared key for anything
// else. Non-letters sort in several places (punctuation and digits sit both
// sides of the letters in ASCII), which only means a few separate '#' runs.
static char arc_key(int v) {
    unsigned char c = (unsigned char)arc_name(arc_at(v))[0];
    if (c >= 'A' && c <= 'Z') c += 32;
    return (c >= 'a' && c <= 'z') ? (char)c : '#';
}

// Start of the run of rows sharing row v's key.
static int arc_run_start(int v) {
    char k = arc_key(v);
    while (v > 0 && arc_key(v - 1) == k) v--;
    return v;
}

// Forward: the first row of the next letter (wrapping to the top). Back: the
// top of this letter, or of the previous one when already there.
static int arc_letter_jump(int sel, int dir) {
    const int n = s_arc_view_n;
    if (n == 0) return 0;
    if (dir > 0) {
        char k = arc_key(sel);
        for (int i = sel + 1; i < n; i++) if (arc_key(i) != k) return i;
        return 0;
    }
    int s = arc_run_start(sel);
    if (s < sel) return s;
    return arc_run_start(s > 0 ? s - 1 : n - 1);
}

static void arc_draw(lv_obj_t *list, int sel, const char *empty) {
    lv_obj_clean(list);
    if (s_arc_view_n == 0) {
        lv_obj_t *row = lv_list_add_text(list, empty);
        lv_obj_set_style_text_font(row, LV_FONT_DEFAULT, 0);
        lv_obj_set_style_bg_color(row, lv_color_hex(0xFFFFFF), 0);
        lv_obj_set_style_text_color(row, lv_color_hex(0x808080), 0);
        return;
    }
    const int page_start = sel - sel % ARC_PAGE_ROWS;
    for (int i = 0; i < ARC_PAGE_ROWS && page_start + i < s_arc_view_n; i++) {
        const int v = page_start + i;
        const arc_entry_t *e = arc_at(v);
        lv_obj_t *row = lv_list_add_text(list, arc_name(e));
        lv_obj_set_style_text_font(row, LV_FONT_DEFAULT, 0);
        lv_obj_set_style_bg_color(row, lv_color_hex(0xFFFFFF), 0);
        lv_obj_set_style_text_color(row, lv_color_hex(e->want ? 0x808080 : 0x000000), 0);
        if (v == sel) {
            lv_obj_set_style_bg_color(row, lv_color_hex(s_arc_kind->accent), LV_PART_MAIN);
            lv_obj_set_style_text_color(row, lv_color_black(), 0);
            ui_label_marquee(row, true, LV_LABEL_LONG_CLIP);
            // Curved at the top/bottom of the PAGE, as the ROM picker does (its
            // rows are counted per page), not only at the ends of the whole list.
            const int page_last = (page_start + ARC_PAGE_ROWS < s_arc_view_n)
                                  ? page_start + ARC_PAGE_ROWS - 1 : s_arc_view_n - 1;
            ui_list_row_edges(row, v == page_start, v == page_last,
                              lv_color_hex(s_arc_kind->accent));
        } else {
            lv_obj_set_width(row, DISP_HOR_RES - 30);
            ui_label_marquee(row, false, LV_LABEL_LONG_CLIP);
        }
    }
}

static void arc_hints(lv_obj_t *hint_left, lv_obj_t *hint_right, int sel) {
    if (s_arc_view_n == 0)    lv_label_set_text(hint_left, "");
    else if (arc_at(sel)->want) lv_label_set_text(hint_left, "A: Restore");
    else                      lv_label_set_text(hint_left, "A: Archive");
    lv_label_set_text(hint_right, s_arc_pending ? "B: Save" : "B: Back");
}

// The ui_page_dots_t helpers build once per picker session and leave their
// objects to the screen teardown. Here the page count changes with the view
// and the bar outlives this screen, so the pieces are deleted by hand.
static void arc_dots_destroy(ui_page_dots_t **ppd) {
    ui_page_dots_t *pd = *ppd;
    if (!pd) return;
    ui_page_dots_update(pd, 0, false);        // gives the bar its plain top rule back
    lv_obj_t *const parts[] = { pd->run_l, pd->run_r, pd->cap_l, pd->cap_r };
    for (uint8_t i = 0; i < 4; i++) if (parts[i]) lv_obj_del(parts[i]);
    for (uint16_t i = 0; i < pd->n_dot; i++) lv_obj_del(pd->dot[i]);
    ui_page_dots_free(ppd);
}

static ui_page_dots_t *arc_dots_create(lv_obj_t *bar, int sel) {
    uint16_t pages = (uint16_t)((s_arc_view_n + ARC_PAGE_ROWS - 1) / ARC_PAGE_ROWS);
    ui_page_dots_t *pd = ui_page_dots_create(bar, pages);
    ui_page_dots_update(pd, (uint16_t)(sel / ARC_PAGE_ROWS), true);
    return pd;
}

// Where `name` can land in `dir`: the name itself, or "base (2).ext" .. (99)
// when the folder already holds one. Returns false if every candidate is taken.
static bool arc_free_dest(char *out, size_t out_sz, const char *dir, const char *name) {
    static FILINFO fi;
    arc_join(out, out_sz, dir, name);
    if (f_stat(out, &fi) != FR_OK) return true;

    const char *dot = strrchr(name, '.');
    int base_len = dot ? (int)(dot - name) : (int)strlen(name);
    const char *ext = dot ? dot : "";
    static char alt[FF_MAX_LFN + 1];
    for (int n = 2; n <= 99; n++) {
        snprintf(alt, sizeof(alt), "%.*s (%d)%s", base_len, name, n, ext);
        arc_join(out, out_sz, dir, alt);
        if (f_stat(out, &fi) != FR_OK) return true;
    }
    return false;
}

// Apply every pending move. Returns how many failed. Power is latched for the
// whole batch; flipping the switch stops it between two renames (never inside
// one) and lets the card settle before the latch drops.
static int arc_apply(lv_obj_t *hint_left) {
    const arc_kind_t *k = s_arc_kind;
    const int todo = s_arc_pending;
    int done = 0, failed = 0;
    bool power_off = false;

    hold_power();
    watchdog_enable(ARC_APPLY_WDT_MS, true);
    if (!sd_mount_retry("archive")) {
        failed = todo;
    } else {
        static char src[2 * (FF_MAX_LFN + 1)], dst[2 * (FF_MAX_LFN + 1)];
        for (int i = 0; i < s_arc_n; i++) {
            arc_entry_t *e = &s_arc_ent[i];
            if (e->want == e->archived) continue;
            if (!gpio_read(GPIO_SW_OUT) || low_power_shutdown) { power_off = true; break; }

            lv_label_set_text_fmt(hint_left, "Moving %d/%d", done + failed + 1, todo);
            lv_refr_now(NULL);

            const uint8_t to = e->want ? k->archive_dir(arc_name(e)) : k->home_dir(arc_name(e));
            // Only the folders actually used get made (FR_EXIST is fine); a card
            // with no Game Gear games never grows an empty GG/Archive. A system
            // folder before its Archive, which lives inside it.
            if (e->want) f_mkdir(k->dirs[k->home_dir(arc_name(e))]);
            if (k->dirs[to][0]) f_mkdir(k->dirs[to]);
            arc_join(src, sizeof(src), k->dirs[e->dir], arc_name(e));
            FRESULT fr = arc_free_dest(dst, sizeof(dst), k->dirs[to], arc_name(e))
                         ? f_rename(src, dst) : FR_EXIST;
            watchdog_update();
            if (fr != FR_OK) {
                printf("[archive] %s -> %s: %s (%d)\n", src, dst, FRESULT_str(fr), fr);
                failed++;
                continue;
            }

            // The last-played game (START = resume in the picker, and the
            // battery-die resume) would now point at nothing.
            if (k == &arc_games && e->want && last_filename_raw[0] &&
                strcmp(basename_from_path(last_filename_raw), arc_name(e)) == 0) {
                last_filename_raw[0] = '\0';
                battery_resume_pending = false;
            }

            // Took a " (n)" name: remember it so the row says what's on the card.
            const char *landed = basename_from_path(dst);
            if (strcmp(landed, arc_name(e)) != 0) {
                uint32_t off = arc_pool_add(landed);
                if (off != UINT32_MAX) e->name = off;
            }
            e->dir = to;
            e->archived = e->want;
            s_arc_pending--;
            done++;
        }
        f_unmount(sd_get_by_num(0)->pcName);
    }
    printf("[archive] moved %d, failed %d of %d\n", done, failed, todo);

    watchdog_update();
    if (power_off) {
        sd_settle_for_power_off();
        release_power();
        sleep_ms(100);
        watchdog_reboot(0, 0, 0);
        while (1) tight_loop_contents();
    }
    release_power();
    watchdog_disable();
    return failed;
}

// One list (games or music). Shares the Settings app's list + bars like every
// other sub-screen; restores "B: Back" for the Archive hub on the way out.
static void run_archive_screen(lv_obj_t *list, lv_obj_t *hint_left, lv_obj_t *hint_right,
                               const arc_kind_t *k) {
    lv_obj_clean(list);
    lv_label_set_text(hint_left, "Loading...");
    lv_label_set_text(hint_right, "");
    lv_refr_now(NULL);

    const char *empty = k->empty;
    if (!arc_scan(k)) {
        s_arc_kind = k;
        empty = "SD read failed";
    }

    int view = ARC_VIEW_ALL;
    int sel  = 0;
    arc_build_view(view);
    lv_obj_t *bar = lv_obj_get_parent(hint_left);
    ui_page_dots_t *dots = arc_dots_create(bar, sel);
    arc_draw(list, sel, empty);
    arc_hints(hint_left, hint_right, sel);

    bool up=1, down=1, left=1, right=1, a=1, b=1, select=1;
    bool pu=1, pd=1, pl=1, pr=1, pa=1, pb=1, ps=1;
    uint64_t last_tick = time_us_64();

    // Held L/R: lr_dir is the direction being held (0 = none), lr_t0 when it
    // went down, lr_fired whether it has turned into letter jumps yet.
    int      lr_dir = 0;
    bool     lr_fired = false;
    uint64_t lr_t0 = 0, lr_next = 0;

    // Seed prev-state with the live buttons so the A that opened this screen
    // (still held) isn't read as a fresh press on the first row.
    read_io_expander_states(0);
    pa = a = gpio_read(IOX_B_A); pb = b = gpio_read(IOX_B_B);
    pu = up = gpio_read(IOX_B_UP); pd = down = gpio_read(IOX_B_DOWN);
    pl = left = gpio_read(IOX_B_LEFT); pr = right = gpio_read(IOX_B_RIGHT);
    ps = select = gpio_read(GPIO_B_SELECT);

    while (true) {
        select = gpio_read(GPIO_B_SELECT);
        if (!gpio_read(GPIO_IOX_nINT)) {
            read_io_expander_states(0);
            a     = gpio_read(IOX_B_A);
            b     = gpio_read(IOX_B_B);
            up    = gpio_read(IOX_B_UP);
            down  = gpio_read(IOX_B_DOWN);
            left  = gpio_read(IOX_B_LEFT);
            right = gpio_read(IOX_B_RIGHT);
        }

        // Power switch / low battery: leave without touching the card. Nothing
        // has been moved yet, and the app is unlatched, so the rail is going.
        if (!gpio_read(GPIO_SW_OUT) || low_power_shutdown) break;

        if (pressed_edge(pb, b)) {
            if (s_arc_pending) {
                arc_dots_destroy(&dots);
                lv_label_set_text(hint_right, "");
                int failed = arc_apply(hint_left);
                if (failed) {
                    // Stay on the list: rows that didn't move still show the
                    // state the user asked for, and B tries them again.
                    lv_label_set_text_fmt(hint_left, "%d failed", failed);
                    lv_label_set_text(hint_right, "B: Retry");
                    dots = arc_dots_create(bar, sel);
                    arc_draw(list, sel, empty);
                    pb = b;
                    continue;
                }
            }
            break;
        }

        const uint64_t now = time_us_64();
        bool ue = pressed_edge(pu, up),  de = pressed_edge(pd, down);
        bool le = pressed_edge(pl, left), re = pressed_edge(pr, right);
        bool ae = pressed_edge(pa, a),   se = pressed_edge(ps, select);
        bool moved = false, redraw = false, hints = true;
        const int n = s_arc_view_n;

#if ARC_UD_CROSSES_PAGES
        if (n > 0 && ue) { sel = (sel == 0) ? n - 1 : sel - 1; moved = true; }
        if (n > 0 && de) { sel = (sel >= n - 1) ? 0 : sel + 1; moved = true; }
#else
        if (n > 0 && (ue || de)) {
            const int first = sel - sel % ARC_PAGE_ROWS;
            const int last  = (first + ARC_PAGE_ROWS < n) ? first + ARC_PAGE_ROWS - 1 : n - 1;
            if (ue) sel = (sel == first) ? last  : sel - 1;
            if (de) sel = (sel == last)  ? first : sel + 1;
            moved = true;
        }
#endif

        // L/R: a TAP pages (on release, so a hold can become something else);
        // a HOLD jumps a letter, then keeps jumping while held.
        if (le || re) { lr_dir = le ? -1 : 1; lr_t0 = now; lr_fired = false; }
        if (lr_dir) {
            bool held = (lr_dir < 0) ? !left : !right;
            if (held && n > 0) {
                if ((!lr_fired && now - lr_t0 >= ARC_HOLD_US) || (lr_fired && now >= lr_next)) {
                    sel = arc_letter_jump(sel, lr_dir);
                    lr_next  = (lr_fired ? lr_next : now) + ARC_REPEAT_US;
                    lr_fired = true;
                    moved = true;
                }
            } else if (!held) {
                if (!lr_fired && n > 0) {
                    const int ps0 = sel - sel % ARC_PAGE_ROWS;
                    if (lr_dir > 0) sel = (ps0 + ARC_PAGE_ROWS < n) ? ps0 + ARC_PAGE_ROWS : sel;
                    else            sel = (ps0 >= ARC_PAGE_ROWS) ? ps0 - ARC_PAGE_ROWS : 0;
                    moved = true;
                }
                lr_dir = 0;
            }
        }

        if (n > 0 && ae) {
            arc_entry_t *e = arc_at(sel);
            e->want ^= 1;
            s_arc_pending += (e->want != e->archived) ? 1 : -1;
            redraw = true;
        }

        if (se) {
            // Keep the cursor on the same file if the new view still has it.
            const int keep = n > 0 ? (int)s_arc_view[sel] : -1;
            view = (view + 1) % ARC_VIEW_COUNT;
            arc_build_view(view);
            sel = 0;
            for (int v = 0; v < s_arc_view_n; v++)
                if ((int)s_arc_view[v] >= keep) { sel = v; break; }
            arc_dots_destroy(&dots);
            dots = arc_dots_create(bar, sel);
            redraw = true;
            hints = false;
            arc_hints(hint_left, hint_right, sel);
            lv_label_set_text(hint_left, arc_view_names[view]);
        }

        if (moved || redraw) {
            arc_draw(list, sel, (view == ARC_VIEW_ALL) ? empty : "Nothing here");
            ui_page_dots_update(dots, (uint16_t)(sel / ARC_PAGE_ROWS), true);
            if (hints) arc_hints(hint_left, hint_right, sel);
        }

        pu=up; pd=down; pl=left; pr=right; pa=a; pb=b; ps=select;

        lv_tick_inc((uint32_t)((now - last_tick) / 1000));
        last_tick = now;
        lv_timer_handler();
        watchdog_update();
        sleep_ms(5);
        tight_loop_contents();
    }

    arc_dots_destroy(&dots);
    arc_free();
    settings_drain_b_release();
    lv_label_set_text(hint_right, "B: Back");
}

// ================================================================
// Archive hub: "Games ->" / "Music ->". Runs on run_prefs_submenu(); the
// rows' press_a callbacks take no arguments, so the shared list + bars are
// parked here for them.
// ================================================================
static lv_obj_t *s_arc_hub_list, *s_arc_hub_hl, *s_arc_hub_hr;

static void arc_open_games(void) { run_archive_screen(s_arc_hub_list, s_arc_hub_hl, s_arc_hub_hr, &arc_games); }
static void arc_open_music(void) { run_archive_screen(s_arc_hub_list, s_arc_hub_hl, s_arc_hub_hr, &arc_music); }

static void run_archive_hub(lv_obj_t *list, lv_obj_t *hint_left, lv_obj_t *hint_right) {
    s_arc_hub_list = list; s_arc_hub_hl = hint_left; s_arc_hub_hr = hint_right;
    ig_menu_item_t items[] = {
        { "Games ->", IG_ITEM_ACTION, NULL, NULL, NULL, arc_open_games, IG_ACT_NONE },
        { "Music ->", IG_ITEM_ACTION, NULL, NULL, NULL, arc_open_music, IG_ACT_NONE },
    };
    run_prefs_submenu(list, hint_left, hint_right, items,
                      (int)(sizeof(items) / sizeof(items[0])), SETTINGS_APP_ACCENT);
}

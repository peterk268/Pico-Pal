#ifndef CART_APP_H
#define CART_APP_H

// ============================================================================
// Cart — dump the cartridge in the slot to the SD card, and write a save back.
// (docs/cart-dumping.md, docs/cart-saves-rtc.md phase P2; launcher icon after
// Settings.)
//
// This is the user-facing face of the ladder the serial harness in sd_handover.h
// proved out: steps D/E (dump ROM + save) and step F (restore a save). It shares
// that harness's helpers rather than re-implementing them — cart_job_wait(),
// cart_rom_verify(), cart_rom_halves_match() and cart_find_dumped() all live in
// sd_handover.h and are compiled on any board with ENABLE_CART_PORT. In
// particular the "what actually proves a dump" ranking exists ONCE; a second
// copy here is how the app and the harness would start disagreeing about
// whether a given cart dumped correctly.
//
// TWO SESSIONS PER OPERATION, and that is deliberate. A cart session means the
// card is leased to the ESP (our FatFs is unmounted) and the slot is at 5 V, so
// the app probes in one short session, ENDS it, and only opens a second one once
// the user has chosen what to do:
//
//   probe   : unmount -> SD_TAKE(MOUNT) -> power(CART) -> probe -> power(OFF)
//             -> GIVE -> mount
//   [the confirm sheet runs here, with the card mounted and OURS]
//   job     : the same again, with the dump/restore between probe and power(OFF)
//
// A single long session would be fewer round trips, but it would hold 5 V on the
// connector and the filesystem away from us for as long as the user takes to
// read the screen — and it would leave the app with nothing mounted at exactly
// the moment it needs to look at the card (to list restore sources, and to pick
// a backup folder that does not already exist). The second session re-probes,
// which also catches a cartridge swapped while the sheet was up.
//
// THE RULE THAT DESTROYS SAVES: cartridge SRAM must be disabled before the rail
// drops, on every path including aborts and errors (cart-dumping.md §5.2). The
// ESP does that inside cart_power(OFF), so cart_sess_close() is the only way a
// session ends here and every exit goes through it.
//
// THE SCREEN STAYS LIVE THROUGHOUT, for the same reason it does in the file
// transfer app: pixels reach the panel over the DPI path core1 scans out of
// lvgl_fb, and only ILI9488 COMMAND writes go over the shared SPI bus. This app
// issues none — no shutdown_lcd, no display_freeze, no start_lcd.
//
// B MEANS "LEAVE THE APP" ON EXACTLY ONE SCREEN: the sheet (and the no-cart
// screen that stands in for it). Everywhere else it either means "cancel this"
// — the restore confirm — or nothing at all: the result screen is an
// acknowledgement with A as its only way out, because a button that exits the
// app from the screen the user has just finished working on is a button that
// exits by accident.
//
// Header-only; run_cart_app() is dispatched from main.c (APP_CART) and never
// returns — leaving reboots back to the launcher, the same exit the Settings and
// Transfer apps use. Include AFTER sd.h, esp_link.h, sd_handover.h, bluetooth.h
// and battery.h.
// ============================================================================

#if ENABLE_CART_PORT

#ifndef CART_APP_LOOP_MS
#define CART_APP_LOOP_MS 33
#endif

// A dump is long and mostly spent waiting on the ESP, so the dog only has to
// cover ONE status round trip: cart_job_wait() feeds it on every poll and the
// tick callback below feeds it on every frame in between.
#ifndef CART_APP_WATCHDOG_MS
#define CART_APP_WATCHDOG_MS 8000
#endif

// How long the job loop spends inside one cart_job_wait() poll interval. The
// serial harness just sleeps ESP_CART_DUMP_POLL_MS here; the app runs its own
// frame loop instead so the clock, the battery and the buttons stay alive.
#ifndef CART_APP_POLL_MS
#define CART_APP_POLL_MS 250u
#endif

// Directories considered as restore sources / checked for backup-name
// collisions. Sized for the heap, not the stack ([[feedback_big_buffers_heap]]).
#ifndef CART_SAV_MAX
#define CART_SAV_MAX 64
#endif

// ---------------------------------------------------------------------- state

typedef enum {
    CART_ACT_DUMP = 0,      // ROM + save, one job (see the note in cart_run_job)
    CART_ACT_BACKUP,        // save only
    CART_ACT_RESTORE,       // save only, ONTO the cartridge
    // PLACEHOLDER. Writing a ROM onto a repro's flash is designed in
    // docs/cart-flashing.md and the ESP side exists (esp_link_cart_flash_rom),
    // but nothing here calls it: the row is listed, says so, and A does nothing.
    // It is here now so the sheet's spacing is laid out for its final row count
    // rather than being re-tuned when it lands.
    CART_ACT_FLASH,
    CART_ACT_MAX
} cart_action_t;

// A job's outcome. SWAPPED is its own answer rather than a failure because it
// is not one: the user pulled the cart out and put a different one in while the
// sheet was up, which is a NORMAL thing to do when dumping a stack of them --
// every screen they can act on has the slot powered down for exactly that
// reason. Nothing was written when it is returned (the re-probe that detects it
// happens before any job starts), so the app just loops round and re-probes.
typedef enum {
    CART_JOB_OK = 0,
    CART_JOB_FAIL,
    CART_JOB_SWAPPED,
} cart_job_result_t;

typedef struct {
    lv_obj_t *head;         // cart title, or the screen's title
    lv_obj_t *sub;          // MBC / type line
    lv_obj_t *info;         // ROM + save sizes
    lv_obj_t *rows[CART_ACT_MAX];
    lv_obj_t *msg;          // status, progress text, failure reason
    lv_obj_t *bar;          // job progress
    lv_obj_t *bl, *br;      // bottom-bar hints
    lv_obj_t *status_right; // top-bar clock/battery
} cart_ui_t;

// Names of every directory under GBC/Saves, plus whether each holds a save.sav.
// Collected while the card is OURS, because the restore screen needs it while
// the card is leased away. `has_sav` separates the two jobs it does: choosing a
// restore source (needs the file) and choosing a backup folder name that is not
// already taken (needs only the directory).
typedef struct {
    char (*name)[ESP_LINK_CART_NAME_MAX];
    uint8_t *has_sav;
    int n;
    bool truncated;         // more than CART_SAV_MAX dirs: collision test is no
                            // longer exhaustive, so backups get a warning
} cart_saves_t;

// The job loop's state, reached from cart_job_tick() through these statics
// because cart_job_wait()'s callback takes only the status. One job runs at a
// time and this app owns core0 for its whole session, so there is nothing to
// race with.
static cart_ui_t *s_cart_ui        = NULL;
static const char *s_cart_tag      = "Working";
static bool        s_cart_can_stop = false;  // false during a RESTORE (see below)
static bool        s_cart_stop     = false;  // B pressed
static bool        s_cart_power_off= false;  // switch flipped / battery gave up

// Opening a session is five blocking steps (mount, unmount, lease, rail, probe)
// and they are what the "working" indication is driven from.
//
// IT IS A BAR, NOT DOTS, AND THAT IS THE POINT. Dots appended to a CENTRED
// label change its width, so every step shoved the text sideways -- and because
// the SD lease takes most of the wait, the text sat still and then lurched once,
// which reads as a glitch rather than as progress. A bar moves without touching
// a single glyph.
#define CART_OPEN_STEPS 5
// What share of a job's bar the session open is worth. Small on purpose: it is
// a second or two against a dump that can run for minutes.
#define CART_OPEN_SPAN  12u
static uint8_t s_cart_step = 0;   // how many of them are done
static uint8_t s_cart_span = 0;   // percent of the bar they own (0 = no bar)

// ------------------------------------------------------------------- plumbing

// Advance LVGL by the time that ACTUALLY passed. Same reasoning as the file
// transfer app's ft_pump(): a flat lv_tick_inc(1) once per 33 ms frame runs
// LVGL's clock 33x slow and nothing redraws.
static void cart_pump(void) {
    static uint32_t last_ms = 0;
    const uint32_t now = to_ms_since_boot(get_absolute_time());
    if (last_ms == 0) last_ms = now;
    lv_tick_inc(now - last_ms);
    last_ms = now;
    lv_timer_handler();
}

// Put pending changes on the panel NOW, before blocking. lv_timer_handler()
// will not: its refresh timer only fires once a full period of ticks has
// accumulated, so a label set immediately before a blocking call never lands.
static void cart_paint(void) {
    cart_pump();
    lv_refr_now(NULL);
}

// One session step done: move the bar and repaint.
//
// Driven by REAL PROGRESS, not a timer -- a timer would need a thread this app
// does not have, and faking motion over a blocking call is exactly what makes a
// genuine hang look healthy.
//
// `span` is why a dump shows ONE continuous bar instead of a bar that fills,
// resets and fills again: opening the session owns the first slice of it and the
// job's own progress is mapped into what is left (cart_job_tick).
static void cart_step(void) {
    if (!s_cart_span || !s_cart_ui) return;
    if (s_cart_step < CART_OPEN_STEPS) s_cart_step++;
    lv_bar_set_value(s_cart_ui->bar,
                     (int32_t)((uint32_t)s_cart_step * s_cart_span / CART_OPEN_STEPS),
                     LV_ANIM_OFF);
    cart_paint();
}

// Battery + clock housekeeping. Returns true if the session must end NOW —
// either the switch was flipped or the pack gave up. Both have to end the
// session cleanly rather than just stopping, because the cartridge's SRAM is
// only locked by cart_power(OFF).
static bool cart_housekeeping(void) {
    if (battery_task_flag) {
        battery_task_flag = false;
#if ENABLE_BAT_MONITORING
        process_bat_percent();
#endif
        update_status_label(s_cart_ui->status_right);
        lv_label_set_text(s_cart_ui->status_right, g_status_time_str);
    }
#if ENABLE_BAT_MONITORING
    if (low_power_shutdown) return true;
#endif
    return !gpio_read(GPIO_SW_OUT);
}

static void cart_fmt_bytes(char *out, size_t n, uint32_t bytes) {
    if (bytes == 0)                   snprintf(out, n, "none");
    else if (bytes < 1024u)           snprintf(out, n, "%lu B", (unsigned long)bytes);
    else if (bytes < 1024u * 1024u)   snprintf(out, n, "%lu KB", (unsigned long)(bytes / 1024u));
    else                              snprintf(out, n, "%lu MB", (unsigned long)(bytes / (1024u * 1024u)));
}

static const char *cart_mbc_name(uint8_t mbc) {
    switch (mbc) {
        case ESP_LINK_CART_MBC_NONE: return "ROM only";
        case ESP_LINK_CART_MBC_MBC1: return "MBC1";
        case ESP_LINK_CART_MBC_MBC2: return "MBC2";
        case ESP_LINK_CART_MBC_MBC3: return "MBC3";
        case ESP_LINK_CART_MBC_MBC5: return "MBC5";
        default:                     return "Unknown MBC";
    }
}

// The header title, made safe to put on screen. `info.title` is NOT
// NUL-terminated and is raw cartridge bytes — a homebrew or a half-erased cart
// can hold anything in there, and the UI font has no glyph for most of it, so
// everything outside printable ASCII is dropped rather than drawn as a row of
// boxes. Trailing padding (spaces and NULs, which real headers are full of) goes
// too, or the title is centred with a tail of blanks.
static void cart_title_text(const esp_link_cart_info_t *info, char *out, size_t n) {
    size_t w = 0;
    const int len = info->title_len < 16 ? info->title_len : 16;
    for (int i = 0; i < len && w + 1 < n; i++) {
        const unsigned char c = (unsigned char)info->title[i];
        if (c >= 0x20 && c < 0x7F) out[w++] = (char)c;
    }
    while (w > 0 && out[w - 1] == ' ') w--;
    out[w] = '\0';
}

// The cart's title, sanitised into the name the dump will be written under.
// The console owns this choice (esp_link_proto.h): it derives a save FOLDER
// from the ROM's filename, so the side that knows that rule picks the name.
static void cart_base_name(const esp_link_cart_info_t *info, char *out, size_t n) {
    char title[17] = {0};
    memcpy(title, info->title, info->title_len < 16 ? info->title_len : 16);
    sd_sanitise_name(title, out, n);
    if (out[0] == '\0') snprintf(out, n, "CART");
}

// --------------------------------------------------------------- the SD scan

static cart_saves_t *cart_saves_alloc(void) {
    cart_saves_t *s = (cart_saves_t *)calloc(1, sizeof(*s));
    if (!s) return NULL;
    s->name    = malloc((size_t)CART_SAV_MAX * ESP_LINK_CART_NAME_MAX);
    s->has_sav = (uint8_t *)calloc(CART_SAV_MAX, 1);
    if (!s->name || !s->has_sav) {
        free(s->name); free(s->has_sav); free(s);
        return NULL;
    }
    return s;
}

static void cart_saves_free(cart_saves_t *s) {
    if (!s) return;
    free(s->name); free(s->has_sav); free(s);
}

// One readdir pass over GBC/Saves, then one f_stat per directory. Collected in
// two passes rather than statting inside the readdir loop, so the directory
// handle is closed before anything else touches the filesystem.
static void cart_scan_saves(cart_saves_t *s) {
    s->n = 0;
    s->truncated = false;

    DIR dir;
    if (f_opendir(&dir, "GBC/Saves") != FR_OK) return;
    FILINFO fno;
    while (f_readdir(&dir, &fno) == FR_OK && fno.fname[0] != '\0') {
        if (!(fno.fattrib & AM_DIR)) continue;
        if (fno.fname[0] == '.') continue;
        if (s->n >= CART_SAV_MAX) { s->truncated = true; break; }
        snprintf(s->name[s->n], ESP_LINK_CART_NAME_MAX, "%s", fno.fname);
        s->n++;
        watchdog_update();
    }
    f_closedir(&dir);

    for (int i = 0; i < s->n; i++) {
        char path[224];
        FILINFO st;
        snprintf(path, sizeof(path), "GBC/Saves/%s/save.sav", s->name[i]);
        s->has_sav[i] = (f_stat(path, &st) == FR_OK && st.fsize > 0) ? 1u : 0u;
        watchdog_update();
    }
}

static bool cart_saves_have(const cart_saves_t *s, const char *name) {
    if (!s) return false;
    for (int i = 0; i < s->n; i++) {
        if (strncmp(s->name[i], name, ESP_LINK_CART_NAME_MAX) == 0) return true;
    }
    return false;
}

// Pick a backup folder that does not already exist.
//
// THE CONSOLE HAS TO UNIQUIFY THIS, because the ESP will not: its uniquifier
// only runs when a ROM is being written, so a save-only job takes the name it is
// handed VERBATIM. Writing every backup to "<base>_BAK" therefore overwrites the
// previous one — and a re-run after a FAILED restore would replace the last good
// copy of the save with the damaged one. (That trap cost a phase of the serial
// ladder; see docs/cart-saves-rtc.md P1.)
//
// Returns false when all ten names are taken, which the caller surfaces rather
// than silently clobbering _BAK.
static bool cart_pick_backup(const cart_saves_t *s, const char *base,
                             char *out, size_t n) {
    for (int i = 1; i <= 10; i++) {
        if (i == 1) snprintf(out, n, "%.*s_BAK", (int)(n - 5), base);
        else        snprintf(out, n, "%.*s_BAK%d", (int)(n - 6), base, i);
        if (!cart_saves_have(s, out)) return true;
    }
    return false;
}

// ---------------------------------------------------------------- the session

typedef struct {
    sd_card_t *pSD;
    uint32_t   unix_time;
    bool       unmounted, leased, powered;
} cart_sess_t;

// Open a cart session: our filesystem away, the card leased to the ESP, the slot
// at 5 V. `why` is set to a short screen-ready reason on failure. On failure the
// caller STILL calls cart_sess_close() — it is written to unwind whatever
// actually got done.
static bool cart_sess_open(cart_sess_t *s, const char **why) {
    memset(s, 0, sizeof(*s));
    s->pSD = sd_get_by_num(0);

    cart_step();
    if (!sd_mount_retry("cart_app")) { *why = "SD card not readable"; return false; }
    // The wall clock has to be read BEFORE the lease: it comes from the RTC over
    // I2C, not the card, and the RTC block in an MBC3 save is stamped with it —
    // the ESP has no clock of its own in this mode.
    s->unix_time = sd_wall_clock_unix();
    f_unmount(s->pSD->pcName);
    s->unmounted = true;
    cart_step();

    if (!esp_link_sd_take_mode(ESP_LINK_SD_MODE_MOUNT, 0)) {
        printf("[cart_app] MOUNT-mode take refused:\n");
        esp_link_dump_sd_status();
        *why = "Could not hand over the card";
        return false;
    }
    s->leased = true;
    cart_step();

    // The timing knobs ride in this request on purpose — they are runtime wire
    // fields so a cart that needs slower strobes can be walked without a
    // firmware bump on either chip (cart-dumping.md §4.5). Hardcoding zeros here
    // would throw that away.
    int32_t err = 0;
    if (!esp_link_cart_power(ESP_LINK_CART_PWR_CART, ESP_CART_CLOCK_HZ,
                             ESP_CART_SETTLE_US, ESP_CART_ACCESS_US, &err)) {
        *why = "Co-processor not responding";
        return false;
    }
    if (err != 0) {
        printf("[cart_app] cart power REFUSED (err=%ld)\n", (long)err);
        *why = "Could not power the slot";
        return false;
    }
    s->powered = true;
    cart_step();
    return true;
}

// End a session. cart_power(OFF) is the SRAM disable, so it runs first and on
// every path — including the ones that got here by failing. Leaves the card
// mounted and ours.
static void cart_sess_close(cart_sess_t *s) {
    if (s->powered) {
        int32_t err = 0;
        if (!esp_link_cart_power(ESP_LINK_CART_PWR_OFF, 0, 0, 0, &err) || err != 0) {
            printf("[cart_app] WARNING: cart power OFF did not confirm (err=%ld)"
                   " — a rail dropping with SRAM unlocked is how saves die\n",
                   (long)err);
        }
        esp_link_dump_cart_status();
        s->powered = false;
    }
    if (s->leased) {
        if (!esp_link_sd_give()) {
            printf("[cart_app] give did not ACK cleanly (bus reclaimed anyway)\n");
        }
        s->leased = false;
    }
    if (s->unmounted) {
        // The ESP may have run CMD0 on this card, so redo our own full bring-up
        // rather than trusting the driver's cached state.
        sd_mark_uninitialized(s->pSD);
        if (!sd_mount_retry("cart_app-reclaim")) {
            printf("[cart_app] card did not come back after the lease\n");
        }
        s->unmounted = false;
    }
}

// ----------------------------------------------------------------- the screen

static void cart_rows_show(cart_ui_t *ui, int n) {
    for (int i = 0; i < CART_ACT_MAX; i++) {
        if (i < n) lv_obj_clear_flag(ui->rows[i], LV_OBJ_FLAG_HIDDEN);
        else       lv_obj_add_flag(ui->rows[i], LV_OBJ_FLAG_HIDDEN);
    }
}

static void cart_bar_show(cart_ui_t *ui, bool on) {
    if (on) lv_obj_clear_flag(ui->bar, LV_OBJ_FLAG_HIDDEN);
    else    lv_obj_add_flag(ui->bar, LV_OBJ_FLAG_HIDDEN);
}

// ---------------------------------------------------------------- the layouts
//
// `body` is a bare 160x104 canvas sitting exactly between the two bars (see
// run_cart_app), so a y here is a pixel offset from the bottom of the top bar
// and the last usable row starts at 104 - 13 = 91. Every screen lays the same
// objects out differently; only the alignment changes.
//
// UI_FONT_10 leads at 13 px. The numbers below are 13 or 14 apart for that
// reason -- anything less and rows touch, anything more and the last one falls
// off the bottom.
#define CART_LINE 13

static void cart_hide_rows(cart_ui_t *ui) {
    for (int i = 0; i < CART_ACT_MAX; i++) lv_obj_add_flag(ui->rows[i], LV_OBJ_FLAG_HIDDEN);
}

// Probe / no-cart: one statement in the middle of the screen, with the session
// bar under it. Deliberately NOT top-aligned -- there is no title to anchor to,
// and a lone line at the top of an empty screen reads as a layout bug.
static void cart_layout_status(cart_ui_t *ui) {
    lv_obj_align(ui->head, LV_ALIGN_TOP_MID, 0, 34);
    lv_obj_align(ui->sub,  LV_ALIGN_TOP_MID, 0, 34 + CART_LINE + 3);
    lv_obj_align(ui->bar,  LV_ALIGN_TOP_MID, 0, 58);
    cart_hide_rows(ui);
    lv_label_set_text(ui->msg, "");
}

// The sheet: title, one summary line, one context line, then the actions. The
// four rows end at 90 + 13 = 103, one pixel inside the canvas -- which is why
// the summary and the sizes were merged into a single line. Two header lines
// plus four rows does not fit, and the sizes belong next to the MBC anyway.
static void cart_layout_sheet(cart_ui_t *ui) {
    lv_obj_align(ui->head, LV_ALIGN_TOP_MID, 0, 1);
    lv_obj_align(ui->sub,  LV_ALIGN_TOP_MID, 0, 15);
    lv_obj_align(ui->info, LV_ALIGN_TOP_MID, 0, 29);
    for (int i = 0; i < CART_ACT_MAX; i++) {
        lv_obj_align(ui->rows[i], LV_ALIGN_TOP_MID, 0, 48 + i * 14);
    }
    lv_label_set_text(ui->msg, "");
}

// Running a job: the title and the cart summary STAY PUT from the sheet, so it
// is visible throughout which cartridge is being read, and the rows give way to
// the status line and the bar.
static void cart_layout_progress(cart_ui_t *ui) {
    lv_obj_align(ui->head, LV_ALIGN_TOP_MID, 0, 1);
    lv_obj_align(ui->sub,  LV_ALIGN_TOP_MID, 0, 15);
    lv_obj_align(ui->msg,  LV_ALIGN_TOP_MID, 0, 46);
    lv_obj_align(ui->bar,  LV_ALIGN_TOP_MID, 0, 64);
    cart_hide_rows(ui);
    lv_label_set_text(ui->info, "");
}

// The result: outcome, detail, then the swap affordance and any footnote.
static void cart_layout_result(cart_ui_t *ui) {
    lv_obj_align(ui->head,    LV_ALIGN_TOP_MID, 0, 6);
    lv_obj_align(ui->sub,     LV_ALIGN_TOP_MID, 0, 22);
    lv_obj_align(ui->info,    LV_ALIGN_TOP_MID, 0, 36);
    lv_obj_align(ui->rows[0], LV_ALIGN_TOP_MID, 0, 58);
    lv_obj_align(ui->msg,     LV_ALIGN_TOP_MID, 0, 76);
    for (int i = 1; i < CART_ACT_MAX; i++) lv_obj_add_flag(ui->rows[i], LV_OBJ_FLAG_HIDDEN);
}

static void cart_clear_sheet(cart_ui_t *ui) {
    lv_label_set_text(ui->sub,  "");
    lv_label_set_text(ui->info, "");
    lv_label_set_text(ui->msg,  "");
    cart_rows_show(ui, 0);
    cart_bar_show(ui, false);
}

// Progress, once per cart_job_wait() poll. Owns the delay: it runs the app's own
// ~33 ms frame loop for CART_APP_POLL_MS so the clock, the battery and the
// buttons stay alive across a multi-minute dump. Returning false stops the job.
static bool cart_job_tick(const esp_link_cart_status_t *st) {
    char line[48];
    const unsigned pct = st->total ? (unsigned)((uint64_t)st->done * 100u / st->total) : 0u;
    snprintf(line, sizeof(line), "%s  %u%%", s_cart_tag, pct);
    lv_label_set_text(s_cart_ui->msg, line);
    // Continues where cart_sess_open() left the bar rather than restarting it.
    lv_bar_set_value(s_cart_ui->bar,
                     (int32_t)(CART_OPEN_SPAN + pct * (100u - CART_OPEN_SPAN) / 100u),
                     LV_ANIM_OFF);

    const absolute_time_t deadline = make_timeout_time_ms(CART_APP_POLL_MS);
    do {
        watchdog_update();
        if (cart_housekeeping()) { s_cart_power_off = true; return false; }
        if (s_cart_can_stop && !gpio_read(GPIO_IOX_nINT)) {
            read_io_expander_states(0);
            // Level, not edge: B is only ever pressed DURING a job to stop it,
            // and the press that got us here was consumed by the sheet. A held
            // B simply stops it as soon as the next poll comes round.
            if (!gpio_read(IOX_B_B)) { s_cart_stop = true; return false; }
        }
        cart_pump();
        sleep_ms(CART_APP_LOOP_MS);
    } while (!time_reached(deadline));
    return true;
}

// ------------------------------------------------------------- the operations

// Tell the ESP to stop a job that did not reach DONE, before the rail drops.
// cart_power(OFF) would end it anyway, but a task still walking banks while its
// bus is taken away is the sort of thing that leaves the next session's first
// command answering for the last one.
static void cart_abort_job(void) {
    int32_t err = 0;
    esp_link_cart_abort(&err);
}


// What a finished ROM dump is worth, in the same descending order of evidence
// the serial harness uses. Returns a one-line verdict for the screen; *repro is
// set for the case that gets a quiet "(repro)" tag rather than a warning.
//
// `ok` false is the only hard failure: the ESP and the card disagree about bytes
// the ESP itself just wrote, so the fault is on the WRITE side, not the cart.
static const char *cart_rom_verdict(const esp_link_cart_info_t *info,
                                    const char *path, uint32_t size, uint32_t crc,
                                    uint16_t cksum, uint32_t esp_crc,
                                    bool *ok, bool *repro) {
    *ok = true;
    *repro = false;
    if (crc != esp_crc) {
        // The ESP and the card disagree about bytes the ESP itself just wrote.
        // Both CRCs go to the log because the pair is the diagnosis: if this
        // ever fires again, check FIRST that the file being verified is the one
        // the dump just created (cart_find_dumped) before suspecting the card.
        printf("[cart_app] MISMATCH: ESP read crc32=%08lX, the file on the card "
               "is %08lX\n", (unsigned long)esp_crc, (unsigned long)crc);
        *ok = false;
        return "SD copy differs from the cart";
    }
    if (size != info->rom_bytes) {
        *ok = false;
        return "Wrong size - dump incomplete";
    }
    if (cart_name_lookup(crc))                  return "Verified against No-Intro";
    if (cksum == info->global_checksum)         return "Checksum matches the header";
    if (cart_rom_halves_match(path, size))      return "Header over-declares the size";
    // Everything independently checkable passed and the only dissenting evidence
    // is a header field a repro cart has already shown it cannot be trusted on.
    // Settled policy (docs/cart-dumping.md): this is a PASS that LABELS the
    // cart, not a warning — most people never dump a repro, and calling their
    // good dump "inconclusive" is just alarming.
    *repro = true;
    return "Dumped (reproduction cart)";
}

// Run one operation, start to finish: open a session, re-probe, do the job, close
// the session, then verify/rename from OUR filesystem.
//
// Verifying after the lease rather than trusting status.crc32 is the point: the
// ESP's number only proves it READ the cartridge, while recomputing from the card
// proves the bytes LANDED. It is also what produces the CRC32 the canonical
// rename needs.
//
// `head`/`msg` are left holding the result.
static cart_job_result_t cart_run_job(cart_ui_t *ui, cart_action_t act,
                         const esp_link_cart_info_t *probed,
                         const char *restore_src, const cart_saves_t *saves,
                         char *result, size_t result_sz,
                         char *note, size_t note_sz) {
    cart_sess_t s;
    const char *why = "Something went wrong";
    esp_link_cart_info_t info = {0};
    esp_link_cart_status_t st = {0};
    bool ok = false, wrote = false, did_rom = false, swapped = false;
    char base[ESP_LINK_CART_NAME_MAX] = {0};
    char bak[ESP_LINK_CART_NAME_MAX]  = {0};
    char name[ESP_LINK_CART_NAME_MAX + 8] = {0};
    const char *ext = "gb";
    uint8_t what = 0;
    int32_t err = 0;
    note[0] = '\0';

    // Name and extension come from the sheet's probe, not the job's, so that
    // both of the things below can happen while the card is still OURS. The
    // re-probe inside the session then has to AGREE with it, which is checked.
    cart_base_name(probed, base, sizeof(base));
    ext = (probed->cgb_flag == 0x80 || probed->cgb_flag == 0xC0) ? "gbc" : "gb";

    // Snapshot which of the ESP's nine candidate names are already taken. This
    // is the ONLY moment it can be taken -- one line down the card belongs to
    // the ESP -- and without it the verify below picks the OLDEST dump of this
    // cart rather than the one about to be written. See cart_find_dumped().
    const uint16_t taken = (act == CART_ACT_DUMP)
                               ? cart_name_taken_mask(base, ext) : 0u;

    s_cart_ui = ui;
    s_cart_stop = false;
    s_cart_power_off = false;
    // A dump is read-only, so stopping it costs nothing but the time already
    // spent. A RESTORE is not: stopping half way leaves a save that is part old
    // and part new, which is worse than either. It is also over in a second or
    // two on a 32 KB cart, so there is nothing to escape from.
    s_cart_can_stop = (act != CART_ACT_RESTORE);

    // head and sub keep the sheet's title and cart summary, so it stays visible
    // throughout a two-minute dump WHICH cartridge is being read.
    cart_layout_progress(ui);
    cart_bar_show(ui, true);
    lv_bar_set_value(ui->bar, 0, LV_ANIM_OFF);
    lv_label_set_text(ui->bl, s_cart_can_stop ? "B: Stop" : "");
    lv_label_set_text(ui->br, "");
    lv_label_set_text(ui->msg, "Waking the slot");
    cart_paint();

    // Opening the session owns the first CART_OPEN_SPAN% of the bar and the job
    // maps into the rest, so the whole operation is ONE bar that only ever goes
    // forwards -- rather than one that fills, resets and fills again.
    s_cart_step = 0;
    s_cart_span = CART_OPEN_SPAN;

    if (!cart_sess_open(&s, &why)) goto finish;
    s_cart_span = 0;

    // Re-probe. Cheap, and it catches a cartridge swapped while the sheet was up
    // — which would otherwise write one game's save onto another game's cart.
    if (!esp_link_cart_probe(&info) || !info.logo_ok) {
        why = "Cartridge went away";
        goto finish;
    }
    if (info.hdr_checksum != info.hdr_checksum_calc) {
        // Kept separate from the swap check below on purpose: a header that no
        // longer reads cleanly is a CONTACT problem, and telling the user their
        // cart changed would send them looking for the wrong thing.
        why = "Bad read - reseat the cart";
        goto finish;
    }
    // cgb_flag is in here with the rest because it picks the EXTENSION, and the
    // snapshot above was taken against that extension -- a cart swap that
    // changed it would invalidate the snapshot as well as the name.
    if (info.cart_type != probed->cart_type ||
        info.cgb_flag != probed->cgb_flag ||
        info.title_len != probed->title_len ||
        memcmp(info.title, probed->title, info.title_len) != 0) {
        // NOT a failure. The slot has been powered down since the sheet went
        // up, so swapping a cart there is a supported move, not a mistake --
        // and it is what dumping a stack of them looks like. Nothing has been
        // written yet, so unwind and let the caller re-probe.
        swapped = true;
        goto finish;
    }

    if (act == CART_ACT_RESTORE) {
        // Back the cart's CURRENT save up before overwriting it, and REFUSE if
        // that fails: writing to a cart whose save could not be saved first is
        // the one move here with no way back.
        if (!cart_pick_backup(saves, base, bak, sizeof(bak))) {
            why = "Too many backups on the card";
            goto finish;
        }
        s_cart_tag = "Backing up";
        lv_label_set_text(ui->msg, "Backing up the cart's save...");
        cart_paint();
        if (!esp_link_cart_dump_start(ESP_LINK_CART_WHAT_SAV, s.unix_time, bak, &err) ||
            err != 0) {
            printf("[cart_app] backup refused (err=%ld)\n", (long)err);
            why = "Could not back the save up";
            goto finish;
        }
        if (!cart_job_wait(&st, "backup", cart_job_tick) ||
            st.state != ESP_LINK_CART_ST_DONE) {
            cart_abort_job();
            esp_link_dump_cart_status();
            why = s_cart_power_off ? "Stopped" : "Could not back the save up";
            goto finish;
        }

        s_cart_tag = "Restoring";
        wrote = true;
        if (!esp_link_cart_restore(ESP_LINK_CART_WHAT_SAV, s.unix_time,
                                   restore_src, &err) || err != 0) {
            printf("[cart_app] restore refused (err=%ld)\n", (long)err);
            why = (err == ESP_LINK_CART_ERR_NO_SAVE) ? "No save file to restore"
                                                     : "The cart refused the write";
            goto finish;
        }
        if (!cart_job_wait(&st, "restore", cart_job_tick) ||
            st.state != ESP_LINK_CART_ST_DONE) {
            cart_abort_job();
            esp_link_dump_cart_status();
            // The ESP reads every byte back as it writes it and fails the job on
            // the first mismatch, so ERR_VERIFY means the cartridge did not take
            // the data — a timing problem, not a transfer that merely stopped.
            why = (st.last_err == ESP_LINK_CART_ERR_VERIFY)
                      ? "The cart did not take the data"
                      : "The restore did not finish";
            goto finish;
        }
        ok = true;
        snprintf(result, result_sz, "Backup: Saves/%s", bak);
        goto finish;
    }

    // ROM and save go out as ONE job, and that is load-bearing rather than a
    // shortcut: the ESP settles the unique name once, and only when a ROM is
    // being written. A separate save-only job would take the name verbatim, so a
    // ROM that bumped to FOO_2 would orphan its save in Saves/FOO.
    if (act == CART_ACT_DUMP) {
        what = ESP_LINK_CART_WHAT_ROM;
        if (info.ram_bytes > 0 || info.has_rtc) what |= ESP_LINK_CART_WHAT_SAV;
        s_cart_tag = "Dumping";
        did_rom = true;
    } else {
        what = ESP_LINK_CART_WHAT_SAV;
        s_cart_tag = "Reading the save";
        if (!cart_pick_backup(saves, base, bak, sizeof(bak))) {
            why = "Too many backups on the card";
            goto finish;
        }
    }

    if (!esp_link_cart_dump_start(what, s.unix_time, did_rom ? base : bak, &err) ||
        err != 0) {
        printf("[cart_app] dump_start refused (err=%ld)\n", (long)err);
        why = (err == ESP_LINK_CART_ERR_UNSUP_MBC) ? "This cart type is not supported"
                                                   : "The cart refused the read";
        goto finish;
    }
    if (!cart_job_wait(&st, "dump", cart_job_tick) ||
        st.state != ESP_LINK_CART_ST_DONE) {
        cart_abort_job();
        esp_link_dump_cart_status();
        why = s_cart_stop ? "Stopped" : (s_cart_power_off ? "Stopped" : "The dump did not finish");
        goto finish;
    }
    ok = true;

finish:
    s_cart_span = 0;
    lv_label_set_text(ui->bl, "");
    lv_label_set_text(ui->msg, "Finishing...");
    cart_paint();
    cart_sess_close(&s);
    cart_layout_sheet(ui);

    if (swapped) return CART_JOB_SWAPPED;

    if (!ok) {
        snprintf(result, result_sz, "%s", why);
        if (wrote) {
            // The write started. Say so plainly and name the backup, because the
            // cart's save may now be part old and part new.
            printf("[cart_app] the cart WAS written to and the job did not "
                   "complete — the backup is at GBC/Saves/%s/save.sav\n", bak);
            snprintf(result, result_sz, "%s - restore Saves/%s", why, bak);
        }
        return CART_JOB_FAIL;
    }

    // A RESTORE is finished here and must NOT fall through. Everything below is
    // the ROM-dump tail -- locate the dump, CRC it off the card, compare against
    // what the ESP read. A restore wrote no ROM, so `st.crc32` is 0 while
    // cart_find_dumped() happily turns up some EARLIER dump of this cart, and
    // the comparison then reported a corrupt write on a restore that had just
    // succeeded ("ESP read crc32=00000000, the file on the card is 709214AE").
    // The cart itself already verified every byte as it was written, which is
    // the check that matters for this operation.
    if (act == CART_ACT_RESTORE) return CART_JOB_OK;

    if (act == CART_ACT_BACKUP) {
        char path[224];
        FILINFO fno = {0};
        const uint32_t want = info.ram_bytes +
                              (info.has_rtc ? ESP_LINK_CART_RTC_BYTES : 0u);
        snprintf(path, sizeof(path), "GBC/Saves/%s/save.sav", bak);
        if (f_stat(path, &fno) != FR_OK || (uint32_t)fno.fsize != want) {
            snprintf(result, result_sz, "Save did not land on the card");
            return CART_JOB_FAIL;
        }
        snprintf(result, result_sz, "Saves/%s", bak);
        return CART_JOB_OK;
    }

    // ---- a ROM dump: find what the ESP actually called it, then verify ----
    lv_label_set_text(ui->msg, "Checking the dump...");
    cart_bar_show(ui, false);
    cart_paint();

    if (!cart_find_dumped(base, ext, taken, name, sizeof(name))) {
        snprintf(result, result_sz, "Nothing landed on the card");
        return CART_JOB_FAIL;
    }

    char path[224];
    uint32_t size = 0, crc = 0;
    uint16_t cksum = 0;
    snprintf(path, sizeof(path), "GBC/%s.%s", name, ext);
    if (!cart_rom_verify(path, &size, &crc, &cksum)) {
        snprintf(result, result_sz, "Could not read the dump back");
        return CART_JOB_FAIL;
    }
    printf("[cart_app] %lu bytes, crc32=%08lX, global checksum=%04X "
           "(header says %04X)\n", (unsigned long)size, (unsigned long)crc,
           cksum, info.global_checksum);

    bool verdict_ok = false, repro = false;
    const char *verdict = cart_rom_verdict(&info, path, size, crc, cksum,
                                           st.crc32, &verdict_ok, &repro);
    if (!verdict_ok) {
        snprintf(result, result_sz, "%s", verdict);
        return CART_JOB_FAIL;
    }

    // The canonical rename is the app's job, not the harness's: it owns the
    // session, so it is the side holding a mounted card after sd_give(). On a
    // repro this never fires — a patched header is what invalidates the CRC32 in
    // the first place — so a dump keeping its header name is normal, not a miss.
    const char *pretty = cart_name_lookup(crc);
    const bool renamed = pretty && cart_rename_to_canonical(crc, name, ext);
    if (renamed) {
        snprintf(name, sizeof(name), "%.*s", (int)sizeof(name) - 1, pretty);
    }
    snprintf(result, result_sz, "%s", verdict);

#if REPRO_DEPATCH_ON_DUMP
    // ---- make the dump portable ----
    //
    // A repro's dump is useless off this console until its injected save hooks
    // are neutered, because nothing emulates the cartridge's flash
    // (docs/cart-batteryless-saves.md §5). Normally a no-op; on a patched
    // bootleg it rewrites ~20 bytes and leaves a .rpx sidecar holding the
    // originals and the ORIGINAL crc32.
    //
    // STRICTLY AFTER cart_rom_verify(). It MODIFIES the file, so a dump patched
    // before the compare would read back as "SD copy differs from the cart" --
    // which is the mistake a stale depatched file from an earlier run already
    // caused once. It also has to be after the rename, so the sidecar lands
    // beside the ROM under its final name.
    // Only when the rename really happened: cart_rename_to_canonical() is
    // best-effort and leaves the files under the old name when it fails.
    if (renamed) snprintf(path, sizeof(path), "GBC/%s.%s", pretty, ext);
    if (repro_depatch_file(path, crc)) {
        snprintf(note, note_sz, "Save patches removed");
    }
#endif

    // The save rode out in the SAME job, so check it landed too — a ROM on the
    // card with no save beside it is a silent half-success, and the emulator
    // would just open the game with an empty save. Checked AFTER the rename,
    // which moves the ROM and its save folder together, and under the SANITISED
    // name because that is the rule the console derives a save folder by.
    if ((what & ESP_LINK_CART_WHAT_SAV) && info.ram_bytes > 0) {
        char safe[ESP_LINK_CART_NAME_MAX + 8];
        FILINFO fno = {0};          // f_stat may not touch it; the log reads fsize
        const uint32_t want = info.ram_bytes +
                              (info.has_rtc ? ESP_LINK_CART_RTC_BYTES : 0u);
        sd_sanitise_name(name, safe, sizeof(safe));
        snprintf(path, sizeof(path), "GBC/Saves/%s/save.sav", safe);
        if (f_stat(path, &fno) != FR_OK || (uint32_t)fno.fsize != want) {
            // Still a success: the ROM is verified and on the card, and telling
            // the user the dump failed would push them into re-reading 2 MB that
            // are already known good. Say what is actually missing instead.
            printf("[cart_app] ROM ok but %s is missing or %lu bytes (want %lu)\n",
                   path, (unsigned long)fno.fsize, (unsigned long)want);
            snprintf(result, result_sz, "ROM ok - save did not land");
        }
    }

    // The repro tag is a quiet suffix on the TITLE, not a warning: those checks
    // failing together on a cart whose header checksum still validates is the
    // signature of a reproduction, and the dump is trusted.
    char shown[sizeof(name) + 12];
    snprintf(shown, sizeof(shown), "%s%s", name, repro ? "  (repro)" : "");
    lv_label_set_text(ui->head, shown);
    return CART_JOB_OK;
}

// ================================================================
// Cart entry point — dispatched from main.c (APP_CART). Never returns.
// ================================================================
void run_cart_app(void) {
    hold_power();                       // a switch flip mid-write must not cut Vcc
    watchdog_enable(CART_APP_WATCHDOG_MS, true);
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

    // ---- the body is EXACTLY the strip between the two bars ----
    //
    // Worked out rather than eyeballed, because eyeballing it is what produced
    // both a 15 px dead band under the title and two rows that were never
    // visible at all. With LV_DPI_DEF 130 the default theme's PAD_DEF is
    // lv_disp_dpx(130,16) = 13 and BORDER_WIDTH is 2, so:
    //
    //   cont's content starts 15 px in  (13 + 2)
    //   top bar    = TOP_MID    -15, h 20  -> screen   0..20
    //   bottom bar = BOTTOM_MID +15, h 20  -> screen 124..144
    //
    // which leaves screen 20..124. The old body was 124 tall at +7 and kept the
    // theme's 13 px padding, so its content began at screen 35 (the dead band)
    // and ran to 146 (under the bottom bar, and off the panel). Zeroing the pad
    // and sizing it to the gap makes a child's y a SCREEN OFFSET FROM THE TOP
    // BAR, so the numbers below mean what they look like.
    //
    // Only `body` is changed. `cont` keeps the theme padding the bars' own
    // +/-15 offsets are written against -- zeroing THAT is what puts the bars
    // off-screen (step_app.h says the same).
    #define CART_BODY_TOP 20
    #define CART_BODY_H   (DISP_VER_RES - 20 - CART_BODY_TOP)   /* 104 */
    lv_obj_t *body = lv_obj_create(cont);
    lv_obj_set_size(body, DISP_HOR_RES, CART_BODY_H);
    lv_obj_align(body, LV_ALIGN_TOP_MID, 0, CART_BODY_TOP - 15);
    lv_obj_set_style_bg_color(body, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_border_width(body, 0, 0);
    lv_obj_set_style_pad_all(body, 0, 0);
    lv_obj_set_scrollbar_mode(body, LV_SCROLLBAR_MODE_OFF);

    cart_ui_t ui;
    create_top_bar(cont, &ui.status_right);
    create_bottom_bar(cont, &ui.bl, &ui.br);
    lv_label_set_text(ui.bl, "");
    lv_label_set_text(ui.br, "");

    #define CART_ROW(var, y, colour)                                          \
        (var) = lv_label_create(body);                                        \
        lv_obj_set_style_text_font((var), UI_FONT_10, 0);                     \
        lv_obj_set_style_text_color((var), lv_color_hex(colour), 0);          \
        lv_label_set_long_mode((var), LV_LABEL_LONG_DOT);                     \
        lv_obj_set_width((var), DISP_HOR_RES - 8);                            \
        lv_obj_set_style_text_align((var), LV_TEXT_ALIGN_CENTER, 0);          \
        lv_obj_align((var), LV_ALIGN_TOP_MID, 0, (y));                        \
        lv_label_set_text((var), "")

    CART_ROW(ui.head, 0, 0x101010);
    CART_ROW(ui.sub,  0, 0x5D4037);
    CART_ROW(ui.info, 0, 0x909090);
    // Braces are load-bearing: CART_ROW is a multi-statement macro with no
    // do/while wrapper, so an unbraced loop body would only run its first line.
    for (int i = 0; i < CART_ACT_MAX; i++) { CART_ROW(ui.rows[i], 0, 0x101010); }
    CART_ROW(ui.msg,  0, 0x00796B);
    #undef CART_ROW

    ui.bar = lv_bar_create(body);
    lv_obj_set_size(ui.bar, DISP_HOR_RES - 44, 6);
    lv_bar_set_range(ui.bar, 0, 100);
    lv_bar_set_value(ui.bar, 0, LV_ANIM_OFF);
    // Styled rather than left to the theme: the default indicator is the theme
    // accent, which on this light theme is close enough to the track to read as
    // an empty bar at 8 px tall.
    lv_obj_set_style_bg_color(ui.bar, lv_color_hex(0xDCDCDC), LV_PART_MAIN);
    lv_obj_set_style_bg_color(ui.bar, lv_color_hex(0x8D6E63), LV_PART_INDICATOR);
    lv_obj_set_style_radius(ui.bar, 4, LV_PART_MAIN);
    lv_obj_set_style_radius(ui.bar, 4, LV_PART_INDICATOR);
    lv_obj_add_flag(ui.bar, LV_OBJ_FLAG_HIDDEN);

    // Published before the first cart_housekeeping() can run: the top-bar clock
    // is reached through this pointer.
    s_cart_ui = &ui;

    // No "Cart" heading anywhere in this app. `head` holds the SUBJECT on every
    // other screen -- the game's title on the sheet, the outcome on the result --
    // so spending it on the name of the icon the user just pressed is both
    // redundant and the one place that breaks the pattern. The state goes here
    // instead. (The top bar still reads "Pico Pal", as it does in every app; it
    // is the device's name, not a screen title.)
    // Says the SAME thing the loop's first screen says, on purpose. Two
    // different headings here just flash past each other on the way in, because
    // all that sits between them is the ESP power-up.
    lv_label_set_text(ui.head, "Checking the slot");
    lv_label_set_text(ui.msg, "");
    __atomic_store_n(&show_gui, true, __ATOMIC_RELEASE);
    cart_paint();

    // The ESP is powered only while it has a job, so at the home screen it is
    // normally OFF — and every UART call into an unpowered ESP costs a full
    // timeout and then reads exactly like a dead co-processor. Blocking is right
    // here: there is nothing to do until it can answer. No matching power-down:
    // this app always exits through watchdog_reboot().
    bt_esp_power_up_blocking();

    cart_saves_t *saves = cart_saves_alloc();

    // ---- the app loop: probe, offer, act, report, round again ----
    bool power_off = false;
    while (!power_off) {
        cart_sess_t s;
        const char *why = "Something went wrong";
        esp_link_cart_info_t info = {0};
        bool probed = false;

        // MOUNT FIRST. On the first pass through this loop the launcher has not
        // necessarily left us a mounted card, and cart_scan_saves() reads it
        // directly -- so the very first sheet listed no restore sources at all
        // and the Restore row read "none on card". It then fixed itself on the
        // next pass, because by then cart_sess_close() had remounted, which is
        // exactly the "press it once and it refreshes" symptom.
        if (saves && sd_mount_retry("cart_app-scan")) cart_scan_saves(saves);

        cart_clear_sheet(&ui);
        cart_layout_status(&ui);
        lv_label_set_text(ui.head, "Checking the slot");
        lv_label_set_text(ui.sub, "");
        lv_label_set_text(ui.bl, "");
        lv_label_set_text(ui.br, "");
        // The whole bar belongs to the probe here -- there is no job after it.
        cart_bar_show(&ui, true);
        lv_bar_set_value(ui.bar, 0, LV_ANIM_OFF);
        s_cart_step = 0;
        s_cart_span = 100u;
        cart_paint();

        const char *detail = "";
        if (cart_sess_open(&s, &why)) {
            cart_step();
            if (esp_link_cart_probe(&info) && info.logo_ok) {
                esp_link_dump_cart_info(&info);
                if (info.hdr_checksum == info.hdr_checksum_calc) {
                    probed = true;
                } else {
                    // The header itself is not reading cleanly, so a multi-minute
                    // dump could only produce garbage. Bad contacts, almost
                    // always - say the thing the user can act on.
                    why    = "Reseat the cartridge";
                    detail = "It didn't read cleanly";
                }
            } else {
                // logo_ok IS the cart-detect on this connector: there is no
                // detect pin, so "no logo at 0x0104" covers both an empty slot
                // and a cart that is not seated -- which is why this asks for the
                // cart back rather than announcing there isn't one.
                why = "Reinsert the cartridge";
            }
        }
        s_cart_span = 0;
        cart_bar_show(&ui, false);
        cart_sess_close(&s);

        if (!probed) {
            // `why` IS the heading here, and each one is the thing to DO about
            // it rather than a diagnosis -- an empty slot and a badly seated
            // cart are indistinguishable to this connector, so both ask for the
            // same action. `detail` is left empty unless it says something the
            // heading does not; how to put a cartridge in is not that.
            lv_label_set_text(ui.head, why);
            lv_label_set_text(ui.sub, detail);
            lv_label_set_text(ui.msg, "");
            lv_label_set_text(ui.bl, "B: Back");
            lv_label_set_text(ui.br, "A: Retry");
            cart_paint();

            read_io_expander_states(0);
            bool prev_a = !gpio_read(IOX_B_A);
            bool prev_b = !gpio_read(IOX_B_B);
            bool retry = false;
            while (true) {
                watchdog_update();
                if (cart_housekeeping()) { power_off = true; break; }
                if (!gpio_read(GPIO_IOX_nINT)) {
                    read_io_expander_states(0);
                    const bool a_now = !gpio_read(IOX_B_A);
                    const bool b_now = !gpio_read(IOX_B_B);
                    if (a_now && !prev_a) { retry = true; break; }
                    if (b_now && !prev_b) break;
                    prev_a = a_now;
                    prev_b = b_now;
                }
                cart_pump();
                sleep_ms(CART_APP_LOOP_MS);
            }
            if (power_off) break;
            if (retry) continue;
            break;                      // B: leave the app
        }

        // ---- the confirm sheet ----
        char base[ESP_LINK_CART_NAME_MAX];
        char title[17] = {0};
        char romsz[16], ramsz[16], line[64];
        cart_title_text(&info, title, sizeof(title));
        cart_base_name(&info, base, sizeof(base));

        // Backing up and restoring both need the folder listing: one to pick a
        // backup name nothing is using, the other to pick a source. Without it
        // the app can still dump (the ESP owns that name), so degrade to
        // dump-only rather than refusing to start.
        const bool has_save = (info.ram_bytes > 0 || info.has_rtc) && saves != NULL;

        // Restore sources: every folder under GBC/Saves that holds a save.sav,
        // with this cart's own name first so the common case needs no scrolling.
        int src_n = 0, src_sel = 0;
        int src_idx[CART_SAV_MAX];
        if (saves) {
            for (int i = 0; i < saves->n; i++) {
                if (!saves->has_sav[i]) continue;
                if (strncmp(saves->name[i], base, ESP_LINK_CART_NAME_MAX) == 0) {
                    // Move it to the front rather than just selecting it: L/R
                    // then walks away from the obvious choice in both directions.
                    for (int k = src_n; k > 0; k--) src_idx[k] = src_idx[k - 1];
                    src_idx[0] = i;
                } else {
                    src_idx[src_n] = i;
                }
                src_n++;
            }
        }

        // Actions, in order of how much they change: read, write the save,
        // write the ROM. Flash is offered on every cart because whether a cart
        // is flashable at all cannot be known without a JEDEC probe -- so it is
        // listed and says it is not ready, rather than appearing and vanishing.
        uint8_t acts[CART_ACT_MAX];
        int n_acts = 0;
        acts[n_acts++] = CART_ACT_DUMP;
        if (has_save) {
            acts[n_acts++] = CART_ACT_BACKUP;
            acts[n_acts++] = CART_ACT_RESTORE;
        }
        acts[n_acts++] = CART_ACT_FLASH;

        cart_layout_sheet(&ui);
        lv_label_set_text(ui.head, title[0] ? title : base);
        // ONE summary line, not two. Four action rows plus a title leave room
        // for exactly one, and the sizes read better beside the MBC than on a
        // line of their own anyway.
        cart_fmt_bytes(romsz, sizeof(romsz), info.rom_bytes);
        cart_fmt_bytes(ramsz, sizeof(ramsz), info.ram_bytes);
        if (info.ram_bytes > 0) {
            snprintf(line, sizeof(line), "%s   %s   %s save%s", cart_mbc_name(info.mbc),
                     romsz, ramsz, info.has_rtc ? "   RTC" : "");
        } else {
            snprintf(line, sizeof(line), "%s   %s%s", cart_mbc_name(info.mbc),
                     romsz, info.has_rtc ? "   RTC" : "");
        }
        lv_label_set_text(ui.sub, line);
        cart_rows_show(&ui, n_acts);
        lv_label_set_text(ui.bl, "B: Back");
        lv_label_set_text(ui.br, "A: Go");

        int sel = 0;
        bool redraw = true, run_it = false, leave = false;
        read_io_expander_states(0);
        // Seeded from what is held RIGHT NOW: arriving from the launcher leaves
        // A down, and an edge seeded false fires instantly and runs a dump the
        // user never asked for ([[project_button_handoff_gate]]).
        bool prev_a = !gpio_read(IOX_B_A);
        bool prev_b = !gpio_read(IOX_B_B);
        bool prev_u = !gpio_read(IOX_B_UP),    prev_d = !gpio_read(IOX_B_DOWN);
        bool prev_l = !gpio_read(IOX_B_LEFT),  prev_r = !gpio_read(IOX_B_RIGHT);

        while (true) {
            watchdog_update();
            if (cart_housekeeping()) { power_off = true; break; }

            if (redraw) {
                redraw = false;
                for (int i = 0; i < n_acts; i++) {
                    const char *cur = (i == sel) ? ">" : " ";
                    switch (acts[i]) {
                    case CART_ACT_DUMP:
                        snprintf(line, sizeof(line), "%s Dump game to SD", cur);
                        break;
                    case CART_ACT_BACKUP:
                        snprintf(line, sizeof(line), "%s Back up the save", cur);
                        break;
                    case CART_ACT_FLASH:
                        snprintf(line, sizeof(line), "%s Flash cartridge", cur);
                        break;
                    default:
                        // The one row with a VALUE, so L/R changes it — the same
                        // mapping every other menu on this device uses.
                        snprintf(line, sizeof(line), "%s Restore: %s", cur,
                                 src_n ? saves->name[src_idx[src_sel]] : "none on card");
                        break;
                    }
                    lv_label_set_text(ui.rows[i], line);
                    // Flash stays grey even when it is the cursor's row: it is
                    // the one entry here that cannot be pressed, and looking
                    // different is how that reads before you press it.
                    const bool live = (acts[i] != CART_ACT_FLASH);
                    lv_obj_set_style_text_color(ui.rows[i],
                        lv_color_hex((i == sel && live) ? 0x101010 : 0x909090), 0);
                }
                // The context line under the summary. It says what the SELECTED
                // row will do -- which is where the restore warning belongs, far
                // more visible there than on a footer row.
                switch (acts[sel]) {
                case CART_ACT_RESTORE:
                    lv_label_set_text(ui.info, "Writes to the cartridge");
                    lv_obj_set_style_text_color(ui.info, lv_color_hex(0xB26A00), 0);
                    break;
                case CART_ACT_FLASH:
                    lv_label_set_text(ui.info, "Not available yet");
                    lv_obj_set_style_text_color(ui.info, lv_color_hex(0x909090), 0);
                    break;
                case CART_ACT_BACKUP:
                    lv_label_set_text(ui.info, "Copies the save to SD");
                    lv_obj_set_style_text_color(ui.info, lv_color_hex(0x909090), 0);
                    break;
                default:
                    lv_label_set_text(ui.info, "Copies the game to SD");
                    lv_obj_set_style_text_color(ui.info, lv_color_hex(0x909090), 0);
                    break;
                }
            }

            if (!gpio_read(GPIO_IOX_nINT)) {
                read_io_expander_states(0);
                const bool a = !gpio_read(IOX_B_A),     b = !gpio_read(IOX_B_B);
                const bool u = !gpio_read(IOX_B_UP),    d = !gpio_read(IOX_B_DOWN);
                const bool l = !gpio_read(IOX_B_LEFT),  r = !gpio_read(IOX_B_RIGHT);

                if (u && !prev_u) { sel = (sel + n_acts - 1) % n_acts; redraw = true; }
                if (d && !prev_d) { sel = (sel + 1) % n_acts;          redraw = true; }
                if (src_n > 1 && acts[sel] == CART_ACT_RESTORE) {
                    if (l && !prev_l) { src_sel = (src_sel + src_n - 1) % src_n; redraw = true; }
                    if (r && !prev_r) { src_sel = (src_sel + 1) % src_n;         redraw = true; }
                }
                if (a && !prev_a) { run_it = true; }
                if (b && !prev_b) { leave = true; }

                prev_a = a; prev_b = b; prev_u = u; prev_d = d; prev_l = l; prev_r = r;
            }
            if (run_it || leave) break;

            cart_pump();
            sleep_ms(CART_APP_LOOP_MS);
        }
        if (power_off) break;
        if (leave) break;

        const cart_action_t act = (cart_action_t)acts[sel];
        // Inert by design (see cart_action_t). The row is already greyed and the
        // context line already reads "Not available yet", so swallowing the
        // press silently is the honest response -- a toast would only repeat
        // what is on screen.
        if (act == CART_ACT_FLASH) continue;
        if (act == CART_ACT_RESTORE && src_n == 0) {
            lv_label_set_text(ui.msg, "Dump the cart first");
            cart_paint();
            for (int i = 0; i < 40; i++) { sleep_ms(25); watchdog_update(); cart_pump(); }
            continue;
        }

        // ---- restore gets a confirm screen the dumps do not ----
        //
        // Dumping is read-only. Writing is the operation that can destroy a save
        // the user cannot get back, so it costs one more deliberate press.
        if (act == CART_ACT_RESTORE) {
            cart_clear_sheet(&ui);
            cart_layout_result(&ui);     // same four-line rhythm as the result
            lv_label_set_text(ui.head, "Overwrite the save?");
            lv_obj_set_style_text_color(ui.head, lv_color_hex(0xB26A00), 0);
            lv_label_set_text(ui.sub, title[0] ? title : base);
            snprintf(line, sizeof(line), "From Saves/%s", saves->name[src_idx[src_sel]]);
            lv_label_set_text(ui.info, line);
            lv_obj_set_style_text_color(ui.info, lv_color_hex(0x909090), 0);
            lv_label_set_text(ui.rows[0], "The cart's save is replaced");
            lv_obj_set_style_text_color(ui.rows[0], lv_color_hex(0x909090), 0);
            cart_rows_show(&ui, 1);
            lv_label_set_text(ui.bl, "B: Cancel");
            lv_label_set_text(ui.br, "A: Restore");
            cart_paint();

            read_io_expander_states(0);
            bool pa = !gpio_read(IOX_B_A), pb = !gpio_read(IOX_B_B);
            bool go = false;
            while (true) {
                watchdog_update();
                if (cart_housekeeping()) { power_off = true; break; }
                if (!gpio_read(GPIO_IOX_nINT)) {
                    read_io_expander_states(0);
                    const bool a = !gpio_read(IOX_B_A), b = !gpio_read(IOX_B_B);
                    if (a && !pa) { go = true; break; }
                    if (b && !pb) break;
                    pa = a; pb = b;
                }
                cart_pump();
                sleep_ms(CART_APP_LOOP_MS);
            }
            if (power_off) break;
            if (!go) continue;
        }

        // ---- do it ----
        char result[80] = {0}, note[48] = {0};
        const cart_job_result_t jr = cart_run_job(&ui, act, &info,
                                         src_n ? saves->name[src_idx[src_sel]] : "",
                                         saves, result, sizeof(result),
                                         note, sizeof(note));
        if (s_cart_power_off) { power_off = true; break; }

        // Cart swapped while the sheet was up. Nothing was written, so go
        // straight back round: the top of the loop re-probes and the sheet comes
        // back describing whatever is in the slot NOW. No result screen and no
        // error -- swapping is the expected move between dumps.
        if (jr == CART_JOB_SWAPPED) {
            lv_label_set_text(ui.msg, "Cart changed - reading it");
            cart_paint();
            continue;
        }

        // ---- the result screen ----
        cart_clear_sheet(&ui);
        cart_layout_result(&ui);
        lv_obj_set_style_text_color(ui.head, lv_color_hex(0x101010), 0);
        lv_obj_set_style_text_color(ui.info, lv_color_hex(0x909090), 0);
        if (jr == CART_JOB_OK) {
            switch (act) {
            case CART_ACT_DUMP:
                // head already holds the name it landed under (renamed if the
                // CRC32 matched a No-Intro release).
                lv_label_set_text(ui.sub, "Added to your library");
                break;
            case CART_ACT_BACKUP:
                lv_label_set_text(ui.head, "Save backed up");
                lv_label_set_text(ui.sub, result);
                break;
            default:
                lv_label_set_text(ui.head, "Save restored");
                lv_label_set_text(ui.sub, "The cart verified every byte");
                break;
            }
            // `result` is the dump's verdict, or for a restore the folder the
            // cart's PREVIOUS save was backed up to on the way in -- which is
            // the one thing the user needs if they want to undo this.
            if (act != CART_ACT_BACKUP) lv_label_set_text(ui.info, result);
            lv_label_set_text(ui.msg, note);
            // The rail came down inside cart_sess_close() before this screen was
            // drawn, so the slot really is dead right now. Saying so is what
            // turns dumping a stack of carts into swap / A / A per cart instead
            // of a guess about whether it is safe to pull one out.
            lv_label_set_text(ui.rows[0], "Slot is off - safe to swap");
            lv_obj_set_style_text_color(ui.rows[0], lv_color_hex(0x909090), 0);
            cart_rows_show(&ui, 1);
        } else {
            lv_label_set_text(ui.head, "Didn't finish");
            lv_label_set_text(ui.sub, result);
        }
        // ONE way out of the result screen, and B is not it. This screen is an
        // acknowledgement, not a fork: A dismisses it and lands back on the
        // sheet, which is where "B: Back" means leave the app. Giving B a second
        // meaning here would make the same button exit from one screen and step
        // back from another, and the screen it exits from is the one the user
        // just did something on.
        lv_label_set_text(ui.bl, "");
        lv_label_set_text(ui.br, "A: OK");
        cart_paint();

        read_io_expander_states(0);
        bool pa = !gpio_read(IOX_B_A);
        while (true) {
            watchdog_update();
            if (cart_housekeeping()) { power_off = true; break; }
            if (!gpio_read(GPIO_IOX_nINT)) {
                read_io_expander_states(0);
                const bool a = !gpio_read(IOX_B_A);
                if (a && !pa) break;
                pa = a;
            }
            cart_pump();
            sleep_ms(CART_APP_LOOP_MS);
        }
        if (power_off) break;
    }

    cart_saves_free(saves);

    // Every exit reboots into the launcher — the home screen is only reachable
    // through a fresh boot, the same as the Settings and Transfer apps.
    sd_settle_for_power_off();
    if (power_off) release_power();
    sleep_ms(100);
    watchdog_reboot(0, 0, 0);
    while (1) tight_loop_contents();
}

#endif /* ENABLE_CART_PORT */
#endif /* CART_APP_H */

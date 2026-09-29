#ifndef CART_APP_H
#define CART_APP_H

// ============================================================================
// Cart — dump the cartridge in the slot to the SD card, and write a save back.
// (docs/cart-dumping.md, docs/cart-saves-rtc.md phase P2; launcher icon after
// Settings.)
//
// This is the user-facing face of the ladder the serial harness in sd_handover.h
// proved out: steps D/E (dump the ROM, dump the save -- SEPARATE rows here, one
// job each) and step F (write a save back). It shares
// that harness's helpers rather than re-implementing them — cart_job_wait(),
// cart_rom_verify(), cart_rom_halves_match() and cart_find_dumped() all live in
// sd_handover.h and are compiled on any board with ENABLE_CART_PORT. In
// particular the "what actually proves a dump" ranking exists ONCE; a second
// copy here is how the app and the harness would start disagreeing about
// whether a given cart dumped correctly.
//
// NOTHING IS POWERED UNTIL THE USER SAYS SO. The app opens on a gate screen
// asking for a cartridge, and the ESP is not even woken until A is pressed.
// This connector is also the accessory port, and in cart mode it sits at 5 V:
// an app that started probing on launch would put that across whatever was
// already plugged in, off a launcher icon that gave no warning.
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
// B MEANS "LEAVE THE APP" ON THE SCREENS THAT HAVE NOTHING IN PROGRESS: the
// gate, the sheet, and the no-cart screen that stands in for the sheet.
// Everywhere else it either means "cancel this" — the restore confirm, the
// already-dumped prompt — or nothing at all: the result screen is an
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

// Play Cartridge's transfer folder (see the Play Cartridge section at the end).
// The ESP can only read or write a save as GBC/Saves/<folder>/save.sav, so every
// save that crosses between the cartridge and the card passes through this one
// folder -- and it never outlives the operation that made it. Defined up here
// because the restore-source list below has to skip it.
#ifndef CART_PLAY_STAGE
#define CART_PLAY_STAGE "_CARTSYNC"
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
    lv_obj_t *dot;          // genuine/reproduction pip, left of `head`
    lv_obj_t *sub;          // MBC / type line
    lv_obj_t *info;         // second detail line (result + confirm screens)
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

// The cart's title, turned into the FILENAME the dump will be written under.
// The console owns this choice (esp_link_proto.h): it derives a save FOLDER
// from the ROM's filename, so the side that knows that rule picks the name.
//
// sd_pretty_name(), NOT sd_sanitise_name(). The folder rule keeps only
// [A-Za-z0-9_-] because two chips have to agree on that string byte for byte; a
// filename has no such job, and applying the folder rule to it was what wrote
// "POKEMON_RED.gb" for a cart whose label reads POKEMON RED. The save folder is
// still the sanitised form -- of this name, derived at the point of use -- so
// the pair stays consistent: "POKEMON RED.gb" <-> "Saves/POKEMON_RED".
static void cart_base_name(const esp_link_cart_info_t *info, char *out, size_t n) {
    char title[17] = {0};
    memcpy(title, info->title, info->title_len < 16 ? info->title_len : 16);
    sd_pretty_name(title, out, n);
    if (out[0] == '\0') snprintf(out, n, "CART");
}

// The release name this cartridge's dump was renamed to, for the header.
//
// A dump whose CRC32 hit the No-Intro table lives on the card as "Pocket
// Monsters - Crystal Version (Japan).gbc", and only the cart index can tie that
// back to a header that says "PM_CRYSTAL". Play Cartridge always asked the
// index; the Cart app went by the header title alone, so the same cartridge
// showed under two different names depending on which door it came in by.
//
// Keyed to the header fingerprint (the index's own key, cart_index_key) rather
// than just held, because cart_draw_header() is reached from the sheet, the
// progress screen and Play Cartridge's prompt -- and a name left over from the
// previous cartridge must never be drawn above the next one. Set by the two
// places that look the cartridge up (the sheet, cart_play_find_rom).
//
// The same fingerprinted slot holds the header's own guess at a name
// (s_cart_guess, below), so one type serves both.
typedef struct {
    bool     ok;
    uint8_t  title[16];
    uint8_t  title_len;
    uint8_t  cgb_flag, cart_type, rom_size_code, ram_size_code, hdr_checksum;
    uint16_t global_checksum;
    char     name[64];      // a release name; display only, so a longer one is cut
} cart_label_t;

static cart_label_t s_cart_named;   // what the card calls this cart's dump
static cart_label_t s_cart_guess;   // what its header says it is ("" = no idea)

static bool cart_label_is(const cart_label_t *l, const esp_link_cart_info_t *info) {
    const uint8_t tl = info->title_len < 16 ? info->title_len : 16;
    return l->ok && l->title_len == tl &&
           memcmp(l->title, info->title, tl) == 0 &&
           l->cgb_flag == info->cgb_flag &&
           l->cart_type == info->cart_type &&
           l->rom_size_code == info->rom_size_code &&
           l->ram_size_code == info->ram_size_code &&
           l->hdr_checksum == info->hdr_checksum &&
           l->global_checksum == info->global_checksum;
}

static void cart_label_keep(cart_label_t *l, const esp_link_cart_info_t *info,
                            const char *name) {
    const uint8_t tl = info->title_len < 16 ? info->title_len : 16;
    memset(l->title, 0, sizeof(l->title));
    memcpy(l->title, info->title, tl);
    l->title_len       = tl;
    l->cgb_flag        = info->cgb_flag;
    l->cart_type       = info->cart_type;
    l->rom_size_code   = info->rom_size_code;
    l->ram_size_code   = info->ram_size_code;
    l->hdr_checksum    = info->hdr_checksum;
    l->global_checksum = info->global_checksum;
    snprintf(l->name, sizeof(l->name), "%s", name);
    l->ok = true;
}

static bool cart_named_is(const esp_link_cart_info_t *info) {
    return cart_label_is(&s_cart_named, info);
}

// `name` is the dump's bare filename (no "GBC/", no extension), or NULL to
// forget. A name that is just the header's own -- "POKEMON RED", its _2, the
// old underscored form -- is NOT kept: the header title already says that, and
// says it without a _2 tacked on.
static void cart_named_set(const esp_link_cart_info_t *info, const char *name) {
    s_cart_named.ok = false;
    if (!name || !*name) return;
    char base[ESP_LINK_CART_NAME_MAX], legacy[ESP_LINK_CART_NAME_MAX];
    cart_base_name(info, base, sizeof(base));
    sd_sanitise_name(base, legacy, sizeof(legacy));
    if (strncmp(name, base, strlen(base)) == 0 ||
        strncmp(name, legacy, strlen(legacy)) == 0) return;
    cart_label_keep(&s_cart_named, info, name);
}

// ------------------------------------------------ naming it from the header
//
// A cartridge that has never been dumped to this card has no CRC32 yet, so the
// only name there was to show was the header's: "PM_CRYSTAL". Two lookups do
// better, both against tables generated beside the CRC32 one (cart_name_db.h,
// tools/gen_cart_name_db.py). DISPLAY ONLY -- the dump is still named by its
// CRC32 once it has been read, which is the only thing that can tell Rev 0
// from Rev 1.
//
//   1. The product code a CGB-era header carries at 0x013F ("BXTJ"), from No-
//      Intro's serials. Exact, region and all -- but the serial DATs cover
//      ~42% of GBC releases, and not Gold/Silver/Crystal USA.
//   2. The header TITLE against every release title, both squashed to lower-
//      case letters and digits: "MARIOLAND2" inside "Super Mario Land 2 - 6
//      Golden Coins". Only a match that is UNIQUE at its tier (equal, then
//      prefix, then anywhere) among releases of the same ROM size and region
//      counts; anything else keeps the header name, because no name beats a
//      wrong one. Abbreviations ("POKEMON_GLD") stay unmatched.

// One Latin-1 letter as UTF-8 (0xC3 then `b`), folded to plain ASCII, or 0.
static char cart_fold_latin1(unsigned char b) {
    b |= 0x20;                                  // 0x80-0x9F capitals -> 0xA0-0xBF
    if (b >= 0xA0 && b <= 0xA5) return 'a';
    if (b == 0xA7)              return 'c';
    if (b >= 0xA8 && b <= 0xAB) return 'e';
    if (b >= 0xAC && b <= 0xAF) return 'i';
    if (b == 0xB1)              return 'n';
    if (b >= 0xB2 && b <= 0xB6) return 'o';
    if (b >= 0xB9 && b <= 0xBC) return 'u';
    return 0;
}

// `len` bytes of UTF-8 as lower-case letters and digits only, word by word:
// accents folded ("Pokémon" -> pokemon), a possessive 's dropped ("Kirby's
// Dream Land" -> kirbydreamland, as its header spells it), and a Roman II, III
// or IV standing alone as a digit ("Wario Land II" -> warioland2, as its header
// spells it). Returns the length written; `out` is NUL-terminated. `starts`,
// when given, receives where each word begins in `out` (up to `max_starts`),
// for the abbreviation match; `*nstarts` how many.
static size_t cart_squash(const char *s, size_t len, char *out, size_t n,
                          uint8_t *starts, int max_starts, int *nstarts) {
    size_t o = 0, i = 0;
    int ns = 0;
    if (nstarts) *nstarts = 0;
    if (n == 0) return 0;
    while (i < len) {
        char w[24];
        size_t wl = 0;
        while (i < len) {                       // one word
            const unsigned char c = (unsigned char)s[i];
            char f = 0;
            size_t adv = 1;
            if (c < 0x80) {
                if (isalnum(c)) f = (char)tolower(c);
            } else if (c == 0xC3 && i + 1 < len) {
                f = cart_fold_latin1((unsigned char)s[i + 1]);
                adv = 2;
            } else {
                while (i + adv < len && ((unsigned char)s[i + adv] & 0xC0) == 0x80) adv++;
            }
            if (f) {
                if (wl + 1 < sizeof(w)) w[wl++] = f;
                i += adv;
                continue;
            }
            if (c == '\'' && i + 1 < len && (s[i + 1] == 's' || s[i + 1] == 'S') &&
                (i + 2 >= len || !isalnum((unsigned char)s[i + 2]))) {
                adv = 2;                        // the 's goes with the word it ends
            }
            i += adv;
            break;
        }
        const char *put = w;
        if      (wl == 2 && w[0] == 'i' && w[1] == 'i')                 { put = "2"; wl = 1; }
        else if (wl == 3 && w[0] == 'i' && w[1] == 'i' && w[2] == 'i') { put = "3"; wl = 1; }
        else if (wl == 2 && w[0] == 'i' && w[1] == 'v')                 { put = "4"; wl = 1; }
        if (wl && starts && ns < max_starts && o <= 0xFF && o + 1 < n) starts[ns++] = (uint8_t)o;
        for (size_t k = 0; k < wl && o + 1 < n; k++) out[o++] = put[k];
    }
    out[o] = '\0';
    if (nstarts) *nstarts = ns;
    return o;
}

// Is the header an ABBREVIATION of this release title? Each header word must
// begin where a title word begins, and the rest of its letters follow in order
// -- across later words too, for an acronym. "POKEMON_GLD" is "Pokémon - Gold
// Version" (gld inside Gold), "PM_CRYSTAL" is "Pocket Monsters - Crystal
// Version" (P-ocket M-onsters). Anchoring on word starts is what keeps it from
// finding "gld" in any title that merely contains those letters somewhere:
// "SMB DX" is not "Supermarket Spree DX".
//
// Returns -1 for no, else how many letters the header LEFT OUT of the title
// words it used -- the tie-break when two titles both fit. "GLD" leaves one
// letter of "Gold" and four of "Goldene", so the English release wins over
// "Pokémon - Goldene Edition" rather than the two cancelling out.
static int cart_abbrev_of(const char *q, size_t ql, const uint8_t *qs, int qn,
                          const char *h, size_t hl, const uint8_t *hs, int hn) {
    size_t pos = 0;
    int w = 0, left = 0;
    for (int t = 0; t < hn; t++) {
        const size_t a = hs[t], b = (t + 1 < hn) ? hs[t + 1] : hl;
        while (w < qn && (qs[w] < pos || q[qs[w]] != h[a])) w++;
        if (w >= qn) return -1;
        const size_t from = qs[w];
        size_t j = from + 1, k = a + 1;
        for (; j < ql && k < b; j++) {
            if (q[j] == h[k]) k++;
        }
        if (k < b) return -1;
        pos = j;
        // To the end of the title word the last matched letter sits in.
        while (w < qn && qs[w] < pos) w++;
        const size_t end = (w < qn) ? qs[w] : ql;
        left += (int)(end - from) - (int)(b - a);
    }
    return left;
}

// 1. The product code. Binary search on (code, ROM size code).
static bool cart_code_lookup(const esp_link_cart_info_t *info, char *out, size_t n) {
    if (info->rom_size_code > 8) return false;
    for (int k = 0; k < 4; k++) {
        const char c = info->code[k];
        if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))) return false;
    }
    uint32_t lo = 0, hi = CART_CODE_DB_COUNT;
    while (lo < hi) {
        const uint32_t mid = lo + (hi - lo) / 2u;
        const cart_code_entry_t *e = &cart_code_index[mid];
        int d = memcmp(e->code, info->code, 4);
        if (d == 0) d = (int)e->rom_size_code - (int)info->rom_size_code;
        if (d == 0) {
            snprintf(out, n, "%s", cart_name_blob + e->off);
            return true;
        }
        if (d < 0) lo = mid + 1u;
        else       hi = mid;
    }
    return false;
}

// 2. The title. The whole list is walked (3,261 short titles, well under a
// millisecond) -- once per cartridge, since cart_guess_name() keeps the answer.
//
// Tiers, strongest first: 4 equal, 3 prefix, 2 anywhere inside, 1 abbreviation
// (cart_abbrev_of). Only the strongest tier anything reached is looked at, and
// it has to hold exactly one title.
static bool cart_title_lookup(const esp_link_cart_info_t *info, char *out, size_t n) {
    char h[40], q[160];
    uint8_t hs[16], qs[32];
    int hn = 0, qn = 0;
    const uint8_t tl = info->title_len < 16 ? info->title_len : 16;
    const size_t hl = cart_squash(info->title, tl, h, sizeof(h), hs, 16, &hn);
    if (hl < 4 || info->rom_size_code > 8) return false;    // "F1" names nothing
    const uint16_t size_bit = (uint16_t)(1u << info->rom_size_code);
    // An ESP older than 1.50 does not send the region: then either will do.
    const uint8_t region = info->dest == ESP_LINK_CART_DEST_JAPAN    ? 1u
                         : info->dest == ESP_LINK_CART_DEST_OVERSEAS ? 2u : 3u;

    // `score` only separates tier-1 hits (fewest letters left out wins); every
    // other tier scores 0, so a tie there stays a tie.
    int best = 0, best_score = 0, hits = 0;
    const cart_title_entry_t *pick = NULL;
    for (uint32_t i = 0; i < CART_TITLE_DB_COUNT; i++) {
        const cart_title_entry_t *e = &cart_title_list[i];
        if (!(e->size_mask & size_bit) || !(e->region & region)) continue;
        const size_t ql = cart_squash(cart_name_blob + e->off, e->len, q, sizeof(q),
                                      qs, 32, &qn);
        int tier = 0, score = 0;
        if (ql >= hl && memcmp(q, h, hl) == 0) {
            tier = (ql == hl) ? 4 : 3;
        } else {
            for (size_t k = 1; k + hl <= ql; k++) {
                if (memcmp(q + k, h, hl) == 0) { tier = 2; break; }
            }
        }
        // Five letters at least: a short header is an abbreviation of far too
        // many titles to single one out.
        if (!tier && best <= 1 && hl >= 5) {
            score = cart_abbrev_of(q, ql, qs, qn, h, hl, hs, hn);
            if (score >= 0) tier = 1;
        }
        if (!tier) continue;
        if (tier > best || (tier == best && score < best_score)) {
            best = tier; best_score = score; hits = 1; pick = e;
        } else if (tier == best && score == best_score) {
            hits++;
        }
    }
    if (!pick || hits != 1) return false;
    snprintf(out, n, "%.*s", (int)pick->len, cart_name_blob + pick->off);
    return true;
}

// The header's name for this cartridge, or NULL when it has none worth
// showing. Worked out once per cartridge and kept (fingerprinted like
// s_cart_named), so a redraw never repeats the walk.
static const char *cart_guess_name(const esp_link_cart_info_t *info) {
    if (!cart_label_is(&s_cart_guess, info)) {
        char name[sizeof(s_cart_guess.name)];
        const char *how = "product code";
        if (!cart_code_lookup(info, name, sizeof(name))) {
            how = "title match";
            if (!cart_title_lookup(info, name, sizeof(name))) name[0] = '\0';
        }
        if (name[0]) printf("[cart] header names it \"%s\" (%s)\n", name, how);
        cart_label_keep(&s_cart_guess, info, name);
    }
    return s_cart_guess.name[0] ? s_cart_guess.name : NULL;
}

// The name a screen shows for this cartridge: what the card calls its dump,
// else what its header says it is, else the header title itself. `title` is
// the caller's 17-byte scratch for that last case.
static const char *cart_shown_name(const esp_link_cart_info_t *info, char *title,
                                   size_t title_sz) {
    if (cart_named_is(info)) return s_cart_named.name;
    const char *guess = cart_guess_name(info);
    if (guess) return guess;
    cart_title_text(info, title, title_sz);
    return title[0] ? title : "CART";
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
        // Play Cartridge's transfer folder is empty between operations; one
        // left behind by a power cut holds nothing anyone chose to keep.
        if (strcmp(fno.fname, CART_PLAY_STAGE) == 0) continue;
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

// Remove a dump of this cart so the ESP's uniquifier lands back on that same
// name. THE ROM FILE ONLY.
//
// THE SAVE FOLDER IS NOT TOUCHED, and that is the whole point. This used to
// delete Saves/<name> as well -- every file in it, then the folder -- because
// the ESP's unique_name() treated a surviving folder as a taken name and would
// otherwise have bumped the fresh dump to <base>_2. So "Replace" on a ROM threw
// away the save, the save states and the screenshots for a game the user was
// re-dumping precisely BECAUSE they wanted to keep playing it. Destroying a save
// was never what the word meant on that prompt, which names one .gb file.
//
// The fix is on the other side: unique_name() and cart_name_taken_mask() now
// test the ROM FILE only. A save folder with no ROM is not a collision, it is an
// orphan waiting for its game to come back -- and re-adopting it is right,
// because a re-dump of a cartridge is the same cartridge.
static void cart_rm_dump(const char *name, const char *ext) {
    char path[224], side[224];
    snprintf(path, sizeof(path), "GBC/%s.%s", name, ext);
    repro_sidecar_path(path, side, sizeof(side));
    f_unlink(path);
    // Nothing writes .rpx any more, but a card that was dumped to by an older
    // build still has them. Sweeping one here is the only cleanup they get, and
    // it costs an FR_NO_FILE on every other dump.
    f_unlink(side);
}

// Has this cartridge been dumped to this card already, and under what name?
// Checks the ESP's own candidate list in its own order, so the name reported is
// the one a plain re-dump would collide with first.
//
// It only sees dumps that kept their HEADER name: a dump whose CRC32 matched
// the No-Intro table was renamed to the release title (ROM and save folder
// together), and only the cart index can tie that back to the cartridge in the
// slot -- which is why the sheet asks cart_index_dump_name() FIRST and falls
// back to this for dumps the index has never seen. Without an index hit this
// under-reports rather than over-reports, which is the right way round: the
// cost of a miss is a second copy on the card, not a lost one.
static bool cart_existing_dump(const char *base, const char *ext,
                               char *out, size_t n) {
    FILINFO fno;
    char path[224];
    for (int i = 1; i < 10; i++) {
        cart_candidate_name(base, i, out, n);
        snprintf(path, sizeof(path), "GBC/%s.%s", out, ext);
        if (f_stat(path, &fno) == FR_OK) return true;
        watchdog_update();
    }
    // Second pass under the OLD name, for a card dumped by a build that named
    // ROM files with the folder rule ("POKEMON_RED.gb"). Without it, re-dumping
    // a cart that is already on the card would find nothing, skip the "Already
    // dumped" prompt entirely and leave a second copy beside the first -- and
    // "Dump Save" would file the save next to a ROM that is not there. The name
    // it returns is what the caller then removes or derives a folder from, so
    // finding the legacy one is enough; nothing has to be renamed.
    char legacy[ESP_LINK_CART_NAME_MAX];
    sd_sanitise_name(base, legacy, sizeof(legacy));
    if (strcmp(legacy, base) != 0) {
        for (int i = 1; i < 10; i++) {
            cart_candidate_name(legacy, i, out, n);
            snprintf(path, sizeof(path), "GBC/%s.%s", out, ext);
            if (f_stat(path, &fno) == FR_OK) return true;
            watchdog_update();
        }
    }
    out[0] = '\0';
    return false;
}

// The name a dump would land under if nothing were deleted first -- i.e. what
// "keep both" produces. Mirrors unique_name()'s fall-through: with all nine
// taken it names the last one, which is the one that gets overwritten.
static void cart_next_free_name(const char *base, const char *ext,
                                char *out, size_t n) {
    const uint16_t taken = cart_name_taken_mask(base, ext);
    for (int i = 1; i < 10; i++) {
        if (!(taken & (1u << i))) { cart_candidate_name(base, i, out, n); return; }
    }
    cart_candidate_name(base, 9, out, n);
}

static bool cart_saves_have(const cart_saves_t *s, const char *name) {
    if (!s) return false;
    for (int i = 0; i < s->n; i++) {
        if (strncmp(s->name[i], name, ESP_LINK_CART_NAME_MAX) == 0) return true;
    }
    return false;
}

// Pick a save folder that does not already exist, for "keep both" -- the ONLY
// thing that makes a _BAK folder now. Nothing backs a save up behind the user's
// back any more: a restore no longer copies the cart's old save first, and
// dumping a save writes where the emulator looks.
//
// THE CONSOLE HAS TO UNIQUIFY THIS, because the ESP will not: its uniquifier
// only runs when a ROM is being written, so a save-only job takes the name it is
// handed VERBATIM. Writing every one to "<base>_BAK" would therefore overwrite
// the previous one, so "keep both" twice would keep one. (That trap cost a
// phase of the serial ladder; see docs/cart-saves-rtc.md P1.)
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

    if (!esp_link_sd_take_mode(ESP_LINK_SD_MODE_MOUNT, ESP_CART_SD_HZ)) {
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

// A menu row's look. The cursor is the SELECTION ITSELF -- a filled bar in the
// same brown the progress bar's indicator uses -- rather than a ">" glyph in
// column 0. Two reasons it is not both: the rows are centred, so a leading
// marker shifts every label sideways by the width of a space the moment it
// moves, and a highlight the user can see from across the room does not need a
// second, smaller thing agreeing with it.
//
// `live` false keeps the row unpressable-looking even under the cursor. That is
// the only signal "Write ROM" has, so it survives selection instead of being
// overwritten by it: the text goes muted against the brown rather than white.
#define CART_BROWN  0x8D6E63
static void cart_row_style(lv_obj_t *row, bool sel, bool live) {
    lv_obj_set_style_bg_opa(row, sel ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
    if (sel) {
        lv_obj_set_style_bg_color(row, lv_color_hex(CART_BROWN), 0);
        lv_obj_set_style_radius(row, 3, 0);
    }
    lv_obj_set_style_text_color(
        row, lv_color_hex(sel ? (live ? 0xFFFFFF : 0xD7C6C0)
                              : (live ? 0x101010 : 0x909090)), 0);
    // ONLY THE SELECTED ROW SCROLLS, on the device's shared marquee: 20 px/s
    // after a 500 ms hold, the same numbers the track list and the in-game menu
    // use (ui_label_marquee in sd.h). A row long enough to need it -- "Keep
    // both, as POKEMON_RED_2" -- is unreadable ellipsised, but two labels
    // crawling at once is worse than the clipping was.
    //
    // DOT when idle, not the lists' CLIP: these rows are CENTRE-aligned, so
    // clipping eats both ends of the text instead of just the tail.
    ui_label_marquee(row, sel, LV_LABEL_LONG_DOT);
}

// The genuine/reproduction pip, parked immediately left of `head`'s glyphs.
//
// It has to be POSITIONED from the text, not just placed once: `head` is a
// full-width centred label, so the glyphs move whenever the title changes and a
// fixed x would leave the dot floating in the gap. Measured in pixels for the
// same reason menu columns are ([[reference_menu_column_align]]) -- the UI font
// is proportional, so a character count is not a width.
//
// Hidden on FL_UNKNOWN, which is not a third kind of cartridge: it is an empty
// slot, a header that did not read, or an ESP too old to answer. Showing a
// grey dot there would invite reading it as a verdict.
#define CART_DOT_SZ  7      // the pip's diameter
#define CART_DOT_CAP 7      // cap height of the 10 px UI face, in pixels. NOT
                            // in lv_font_t -- LVGL stores line_height and
                            // base_line and nothing about where capitals stop
                            // -- so it is measured once and written down.
static void cart_dot_set(cart_ui_t *ui, const char *text, uint8_t is_flash,
                         lv_coord_t head_y) {
    if (is_flash != ESP_LINK_CART_FL_NO && is_flash != ESP_LINK_CART_FL_YES) {
        lv_obj_add_flag(ui->dot, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    lv_coord_t w = lv_txt_get_width(text, (uint32_t)strlen(text), UI_FONT_10, 0,
                                    LV_TEXT_FLAG_NONE);
    // A title long enough to be ellipsised is as wide as the label, and half of
    // that plus the gap puts the dot off the left edge. Clamp to what the label
    // can actually show.
    const lv_coord_t max_w = DISP_HOR_RES - 8 - 18;
    if (w > max_w) w = max_w;
    lv_obj_set_style_bg_color(ui->dot,
        lv_color_hex(is_flash == ESP_LINK_CART_FL_YES ? 0xC62828 : 0x2E7D32), 0);
    // CENTRED ON THE CAPITALS, not on the line box. A label's line box is
    // line_height tall (11 on the 10 px UI face) with the baseline base_line up
    // from its bottom, so the baseline is at 11 - 2 = 9 from the top and the
    // capitals of a cart title -- GB header titles are all caps -- sit in the
    // ~7 px above it, y = 2..9. Their middle is 5.5, so a 7 px dot starts at 2.
    // Centring it on the line box instead lands it at 3, and that one pixel is
    // what made it read as sitting below the text.
    //
    // ONE division, deliberately: (baseline - (cap + dot) / 2) truncates once,
    // where centring the cap band and then the dot truncates twice and rounds
    // the pixel straight back.
    const lv_coord_t baseline =
        (lv_coord_t)lv_font_get_line_height(UI_FONT_10) - UI_FONT_10->base_line;
    lv_obj_align(ui->dot, LV_ALIGN_TOP_MID, (lv_coord_t)(-(w / 2) - 7),
                 (lv_coord_t)(head_y + baseline - (CART_DOT_CAP + CART_DOT_SZ) / 2));
    lv_obj_clear_flag(ui->dot, LV_OBJ_FLAG_HIDDEN);
}

// A cart name too long for the heading SCROLLS rather than ellipsising -- a
// release name ("Pocket Monsters - Crystal Version (Japan)") loses exactly the
// part that tells two releases apart. Same marquee as every other long name in
// the UI ([[feedback_ui_match_existing_apps]]).
//
// The label is narrowed to the room cart_dot_set() already clamps the pip to,
// so scrolling text runs up to the pip and never underneath it. A title that
// fits keeps the full width and the plain centred label, so short names look
// exactly as they did. The way to put a cart name in `head`; cart_clear_sheet()
// puts it back for the screens that head with a sentence instead.
//
// MEASURES `text`, NEVER lv_label_get_text(). In LONG_DOT mode LVGL writes the
// ellipsis INTO the label's own buffer and cuts it short there, so reading the
// label back gives "Pocket Monsters - Crystal..." -- which fits, so the name
// never scrolled. The mode is set before the text for the same reason: the
// text then lands in the mode it will be shown in and is never dotted at all.
#define CART_HEAD_W      (DISP_HOR_RES - 8)
#define CART_HEAD_DOT_W  (CART_HEAD_W - 18)
static void cart_head_set(cart_ui_t *ui, const char *text) {
    const bool scroll = lv_txt_get_width(text, (uint32_t)strlen(text), UI_FONT_10, 0,
                                         LV_TEXT_FLAG_NONE) > CART_HEAD_DOT_W;
    lv_obj_set_width(ui->head, scroll ? CART_HEAD_DOT_W : CART_HEAD_W);
    ui_label_marquee(ui->head, scroll, LV_LABEL_LONG_DOT);
    lv_label_set_text(ui->head, text);
}

// Title + summary + pip, from the probe. ONE place, because it is drawn on two
// screens that are not adjacent: the sheet, and the progress screen a job runs
// behind.
//
// THE PROGRESS SCREEN CALLS IT TOO, and that is the point rather than a
// convenience. It used to just leave `head` and `sub` holding whatever the last
// screen put there, which was fine while that was always the sheet -- and
// stopped being fine the moment a confirm screen sat in between, because a dump
// then ran for two minutes under the heading "Already dumped".
//
// `head_y` is where the caller has aligned the title, which the pip needs in
// order to sit on the same line as it.
static void cart_draw_header(cart_ui_t *ui, const esp_link_cart_info_t *info,
                             lv_coord_t head_y) {
    char title[17] = {0};
    char romsz[16], ramsz[16], line[64];

    const char *shown = cart_shown_name(info, title, sizeof(title));
    cart_head_set(ui, shown);
    lv_obj_set_style_text_color(ui->head, lv_color_hex(0x101010), 0);
    cart_dot_set(ui, shown, info->is_flash, head_y);

    // ONE summary line, not two. The action rows plus a title leave room for
    // exactly one, and the sizes read better beside the MBC than on a line of
    // their own anyway.
    //
    // Three-space gaps where they fit, two where they do not -- MEASURED, not
    // counted ([[reference_menu_column_align]]). An MBC3 with a save AND a
    // clock (Gold, Silver, Crystal) is 155 px at three spaces against a 152 px
    // label, so the RTC tag was ellipsised; at two it is 146.
    cart_fmt_bytes(romsz, sizeof(romsz), info->rom_bytes);
    cart_fmt_bytes(ramsz, sizeof(ramsz), info->ram_bytes);
    for (const char *gap = "   "; ; gap = "  ") {
        if (info->ram_bytes > 0) {
            snprintf(line, sizeof(line), "%s%s%s%s%s save%s%s", cart_mbc_name(info->mbc),
                     gap, romsz, gap, ramsz, info->has_rtc ? gap : "",
                     info->has_rtc ? "RTC" : "");
        } else {
            snprintf(line, sizeof(line), "%s%s%s%s%s", cart_mbc_name(info->mbc),
                     gap, romsz, info->has_rtc ? gap : "", info->has_rtc ? "RTC" : "");
        }
        if (gap[2] == '\0' ||
            lv_txt_get_width(line, (uint32_t)strlen(line), UI_FONT_10, 0,
                             LV_TEXT_FLAG_NONE) <= DISP_HOR_RES - 8) break;
    }
    lv_label_set_text(ui->sub, line);
    lv_obj_set_style_text_color(ui->sub, lv_color_hex(0x101010), 0);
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

// Probe / no-cart / the opening gate: a centred block, with the session bar
// under it. Deliberately NOT top-aligned -- there is no title to anchor to, and
// a lone line at the top of an empty screen reads as a layout bug.
//
// EVERY screen that is only a statement uses this one, including the very first
// one drawn. That is the whole reason it exists as a function: setting a label
// before any layout ran left it at the y it was created with (0), so the app
// opened with its title glued to the top bar and then jumped to the middle one
// frame later.
#define CART_STATUS_Y 30
static void cart_layout_status(cart_ui_t *ui) {
    lv_obj_align(ui->head, LV_ALIGN_TOP_MID, 0, CART_STATUS_Y);
    lv_obj_align(ui->sub,  LV_ALIGN_TOP_MID, 0, CART_STATUS_Y + CART_LINE + 5);
    lv_obj_align(ui->info, LV_ALIGN_TOP_MID, 0, CART_STATUS_Y + 2 * CART_LINE + 8);
    lv_obj_align(ui->bar,  LV_ALIGN_TOP_MID, 0, CART_STATUS_Y + 28);
    cart_hide_rows(ui);
    lv_label_set_text(ui->msg, "");
}

// The sheet: title, one summary line, then the actions.
//
// NO CONTEXT LINE. There used to be a sentence under the summary restating what
// the highlighted row does ("Copies the game to SD" under "Dump ROM"), and it
// was reading the row back to the user -- the rows already say what they do.
// Dropping it is what pays for the 15 px row pitch below: the selected row is
// now a filled bar 13 px tall, and at the old 14 px pitch the bars would touch.
//
// CENTRED AS ONE BLOCK, and the arithmetic is why the numbers look arbitrary.
// The block is head(13) + 2 + sub(13) + 6 + four rows(3*15 + 13 = 58) = 92 tall
// in a 104 px canvas, so it starts at (104 - 92) / 2 = 6 and the last row ends
// at 98 -- six pixels clear of each bar. Starting at 1 instead left the title
// touching the top bar and eleven pixels of dead space under the last row.
#define CART_SHEET_HEAD_Y 6
static void cart_layout_sheet(cart_ui_t *ui) {
    lv_obj_align(ui->head, LV_ALIGN_TOP_MID, 0, CART_SHEET_HEAD_Y);
    lv_obj_align(ui->sub,  LV_ALIGN_TOP_MID, 0, CART_SHEET_HEAD_Y + 15);
    for (int i = 0; i < CART_ACT_MAX; i++) {
        lv_obj_align(ui->rows[i], LV_ALIGN_TOP_MID, 0,
                     CART_SHEET_HEAD_Y + 34 + i * 15);
    }
    lv_label_set_text(ui->info, "");
    lv_label_set_text(ui->msg, "");
}

// Running a job: the title and the cart summary sit where the sheet had them,
// so it is visible throughout which cartridge is being read, and the rows give
// way to the status line and the bar.
#define CART_PROG_HEAD_Y 6
static void cart_layout_progress(cart_ui_t *ui) {
    lv_obj_align(ui->head, LV_ALIGN_TOP_MID, 0, CART_PROG_HEAD_Y);
    lv_obj_align(ui->sub,  LV_ALIGN_TOP_MID, 0, CART_PROG_HEAD_Y + 15);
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

// "There is already one of these on the card" -- for a ROM and for a save, which
// are the same question about two different things and so are the same screen.
//
// Returns CART_EXISTS_REPLACE / _KEEP / _CANCEL; *off is set if the session has
// to end instead (switch flipped, battery gave up).
//
// `what` is the thing that already exists, on its OWN line. That split is the
// whole reason this is not one sentence: "POKEMON_RED.gb is already on the card"
// is 37 characters against a 152 px label, where the name alone can never
// overflow -- a header title is 16 bytes and the suffix is at most "_9.gbc".
// `keep_as` is the only string here the user cannot predict, so it is the only
// one that can need to scroll, and cart_row_style() scrolls just the row under
// the cursor.
enum { CART_EXISTS_CANCEL = 0, CART_EXISTS_REPLACE, CART_EXISTS_KEEP };
static int cart_exists_prompt(cart_ui_t *ui, const char *head, const char *what,
                              const char *keep_as, bool *off);

static void cart_clear_sheet(cart_ui_t *ui) {
    lv_label_set_text(ui->sub,  "");
    lv_label_set_text(ui->info, "");
    lv_label_set_text(ui->msg,  "");
    cart_rows_show(ui, 0);
    cart_bar_show(ui, false);
    lv_obj_add_flag(ui->dot, LV_OBJ_FLAG_HIDDEN);
    // Every screen after this heads with a sentence unless it re-fits a cart
    // name itself (cart_draw_header, the dump's result screen).
    lv_obj_set_width(ui->head, CART_HEAD_W);
    ui_label_marquee(ui->head, false, LV_LABEL_LONG_DOT);
    // Likewise the two detail lines, which a prompt or result turns on for a
    // file or folder name.
    ui_label_marquee(ui->sub,  false, LV_LABEL_LONG_DOT);
    ui_label_marquee(ui->info, false, LV_LABEL_LONG_DOT);
    // The rows double as plain text on the confirm and result screens, so the
    // sheet's selection highlight has to come OFF here -- otherwise whichever
    // row was under the cursor keeps its brown bar and white text on a screen
    // that has no cursor.
    for (int i = 0; i < CART_ACT_MAX; i++) cart_row_style(ui->rows[i], false, false);
}

static int cart_exists_prompt(cart_ui_t *ui, const char *head, const char *what,
                              const char *keep_as, bool *off) {
    char line[80];

    cart_clear_sheet(ui);
    cart_layout_result(ui);
    lv_obj_set_style_text_color(ui->head, lv_color_hex(0x101010), 0);
    lv_label_set_text(ui->head, head);
    // A file or folder name the user did not choose -- "Pocket Monsters -
    // Crystal Version (Japan).gbc" -- so it scrolls rather than ellipsising
    // away the part that says which one. cart_clear_sheet() turns it off again
    // for whatever screen comes next.
    ui_label_marquee(ui->sub, true, LV_LABEL_LONG_DOT);
    lv_label_set_text(ui->sub, what);
    lv_obj_set_style_text_color(ui->sub, lv_color_hex(0x101010), 0);
    lv_label_set_text(ui->info, "is already on the card");
    lv_obj_set_style_text_color(ui->info, lv_color_hex(0x909090), 0);
    lv_label_set_text(ui->bl, "B: Back");
    lv_label_set_text(ui->br, "A: Choose");

    // "Replace it" needs no name: the thing it replaces is the one named two
    // lines above it.
    lv_obj_align(ui->rows[0], LV_ALIGN_TOP_MID, 0, 58);
    lv_obj_align(ui->rows[1], LV_ALIGN_TOP_MID, 0, 73);
    lv_label_set_text(ui->rows[0], "Replace it");
    snprintf(line, sizeof(line), "Keep both, as %s", keep_as);
    lv_label_set_text(ui->rows[1], line);
    cart_rows_show(ui, 2);
    // ONE line scrolls at a time. The selected row scrolls when it is too long
    // (cart_row_style), and "Keep both, as <a save folder>_BAK" often is -- so
    // while that row is under the cursor the file name above it holds still.
    const bool keep_scrolls = lv_txt_get_width(line, (uint32_t)strlen(line), UI_FONT_10,
                                               0, LV_TEXT_FLAG_NONE) > CART_HEAD_W;
    bool sub_scrolling = true;          // set on above, with the text

    int sel = 0;                 // Replace: the cursor starts on the thing the
                                 // user pressed A to do, not on the safest one
    bool redraw = true;
    read_io_expander_states(0);
    bool pa = !gpio_read(IOX_B_A), pb = !gpio_read(IOX_B_B);
    bool pu = !gpio_read(IOX_B_UP), pd = !gpio_read(IOX_B_DOWN);
    for (;;) {
        watchdog_update();
        if (cart_housekeeping()) { *off = true; return CART_EXISTS_CANCEL; }
        if (redraw) {
            redraw = false;
            cart_row_style(ui->rows[0], sel == 0, true);
            cart_row_style(ui->rows[1], sel == 1, true);
            // Only on a CHANGE: re-setting the mode restarts the scroll, and
            // the name should not jump back to its start on every press.
            const bool sub_on = !(sel == 1 && keep_scrolls);
            if (sub_on != sub_scrolling) {
                ui_label_marquee(ui->sub, sub_on, LV_LABEL_LONG_DOT);
                sub_scrolling = sub_on;
            }
            cart_paint();
        }
        if (!gpio_read(GPIO_IOX_nINT)) {
            read_io_expander_states(0);
            const bool a = !gpio_read(IOX_B_A), b = !gpio_read(IOX_B_B);
            const bool u = !gpio_read(IOX_B_UP), d = !gpio_read(IOX_B_DOWN);
            if ((u && !pu) || (d && !pd)) { sel ^= 1; redraw = true; }
            if (a && !pa) return sel == 0 ? CART_EXISTS_REPLACE : CART_EXISTS_KEEP;
            if (b && !pb) return CART_EXISTS_CANCEL;
            pa = a; pb = b; pu = u; pd = d;
        }
        cart_pump();
        sleep_ms(CART_APP_LOOP_MS);
    }
}

// Progress, once per cart_job_wait() poll. Owns the delay: it runs the app's own
// ~33 ms frame loop for CART_APP_POLL_MS so the clock, the battery and the
// buttons stay alive across a multi-minute dump. Returning false stops the job.
static bool cart_job_tick(const esp_link_cart_status_t *st) {
    char line[48];
    const unsigned pct = st->total ? (unsigned)((uint64_t)st->done * 100u / st->total) : 0u;
    snprintf(line, sizeof(line), "%s  %u%%", s_cart_tag, pct);
    lv_label_set_text(s_cart_ui->msg, line);
    // The bar IS `pct`, with no offset folded in. It used to start at
    // CART_OPEN_SPAN so the session open could own a slice, which made the bar
    // and the percentage next to it say different things from the very first
    // frame.
    lv_bar_set_value(s_cart_ui->bar, (int32_t)pct, LV_ANIM_OFF);

    // Poll every frame once the job is nearly done. The whole-quarter-second
    // cadence noticed the finish up to 250 ms late (125 on average) -- a flat
    // tax on every dump, and one big enough to hide real ESP-side gains from
    // the "job" timing. The last 10% of a 1 MB dump is ~0.35 s, so this costs
    // about a dozen extra status round trips.
    const bool near_end = st->total &&
                          (uint64_t)st->done * 10u >= (uint64_t)st->total * 9u;
    const absolute_time_t deadline =
        make_timeout_time_ms(near_end ? CART_APP_LOOP_MS : CART_APP_POLL_MS);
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

// A headless job's tick (cart_run_job with no screen): a short wait and nothing
// else. With no tick at all cart_job_wait() sleeps ESP_CART_DUMP_POLL_MS -- a
// quarter of a second, right for a multi-minute dump on the serial harness and a
// flat tax on a 32 KB save that is over in well under a second. The poll itself
// is one short UART round trip, and cart_job_wait() feeds the dog on each.
#ifndef CART_HEADLESS_POLL_MS
#define CART_HEADLESS_POLL_MS 20u
#endif
static bool cart_job_tick_headless(const esp_link_cart_status_t *st) {
    (void)st;
    sleep_ms(CART_HEADLESS_POLL_MS);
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
// `img` is the whole file already in memory, or NULL to read it again for the
// halves check.
static const char *cart_rom_verdict(const esp_link_cart_info_t *info,
                                    const char *path, const uint8_t *img,
                                    uint32_t size, uint32_t crc,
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
    const bool halves = img ? (size >= 2u && !(size & 1u) &&
                               memcmp(img, img + size / 2u, size / 2u) == 0)
                            : cart_rom_halves_match(path, size);
    if (halves)                                 return "Header over-declares the size";
    // Everything independently checkable passed and the only dissenting evidence
    // is a header field a repro cart has already shown it cannot be trusted on.
    // Settled policy (docs/cart-dumping.md): this is a PASS that LABELS the
    // cart, not a warning — most people never dump a repro, and calling their
    // good dump "inconclusive" is just alarming.
    *repro = true;
    return "Dumped (reproduction cart)";
}

// ------------------------------------------------------------ the cart index
//
// Which ROM on the card is the dump of which cartridge. Play Cartridge asks on
// every launch, and the header TITLE cannot answer it alone: a dump whose CRC32
// hit the No-Intro table was renamed to the release name ("Pocket Monsters -
// Crystal Version (Japan).gbc"), and nothing short of reading the whole ROM
// again ties that back to a header that says "PM_CRYSTAL". So both the Cart
// app and Play Cartridge record every dump here under the cartridge's header
// fingerprint. Dumps older than this file are still found by name
// (cart_play_find_rom) and recorded the first time they are.
//
// It also remembers the one fact about a cartridge that costs a scan of the
// whole ROM to learn -- whether its save lives in flash (batteryless) -- so that
// scan runs once per cartridge rather than once per launch.
//
// A HINT, NEVER AN AUTHORITY. Every hit is re-checked against the file on the
// card (size and header) before it is trusted: ROMs get renamed, replaced and
// deleted on a PC, and nothing tells this file.
#define CART_INDEX_PATH     SETTINGS_DIR "/carts.bin"
#define CART_INDEX_MAGIC    0x58445243u     /* "CRDX" */
#define CART_INDEX_VERSION  1u
#define CART_INDEX_MAX      128u
#define CART_INDEX_ROM_MAX  200             /* "GBC/" + a release name + ".gbc" */

enum { CART_BL_UNKNOWN = 0, CART_BL_NO = 1, CART_BL_YES = 2 };

typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t rec_size;      // sizeof(cart_index_rec_t) when written
    uint32_t reserved;
} cart_index_hdr_t;

typedef struct {
    // The fingerprint: every header field the probe carries. The header
    // checksum at 0x014D covers 0x0134-0x014C, so together they pin the whole
    // header down -- a title alone would confuse two revisions of one game.
    uint8_t  title[16];
    uint8_t  title_len;
    uint8_t  cgb_flag;
    uint8_t  cart_type;
    uint8_t  rom_size_code;
    uint8_t  ram_size_code;
    uint8_t  hdr_checksum;
    uint16_t global_checksum;
    uint8_t  batteryless;               // CART_BL_*
    uint8_t  reserved[3];
    char     rom[CART_INDEX_ROM_MAX];   // from the card root: "GBC/NAME.gb"
} cart_index_rec_t;

static void cart_index_key(const esp_link_cart_info_t *info, cart_index_rec_t *r) {
    memset(r, 0, sizeof(*r));
    r->title_len       = info->title_len < 16 ? info->title_len : 16;
    memcpy(r->title, info->title, r->title_len);
    r->cgb_flag        = info->cgb_flag;
    r->cart_type       = info->cart_type;
    r->rom_size_code   = info->rom_size_code;
    r->ram_size_code   = info->ram_size_code;
    r->hdr_checksum    = info->hdr_checksum;
    r->global_checksum = info->global_checksum;
}

static bool cart_index_same(const cart_index_rec_t *a, const cart_index_rec_t *b) {
    return a->title_len == b->title_len &&
           memcmp(a->title, b->title, a->title_len) == 0 &&
           a->cgb_flag == b->cgb_flag && a->cart_type == b->cart_type &&
           a->rom_size_code == b->rom_size_code &&
           a->ram_size_code == b->ram_size_code &&
           a->hdr_checksum == b->hdr_checksum &&
           a->global_checksum == b->global_checksum;
}

static bool cart_index_hdr_ok(const cart_index_hdr_t *h) {
    return h->magic == CART_INDEX_MAGIC && h->version == CART_INDEX_VERSION &&
           h->rec_size == sizeof(cart_index_rec_t);
}

// This cartridge's record, if there is one. Card mounted.
static bool cart_index_find(const esp_link_cart_info_t *info, cart_index_rec_t *out) {
    cart_index_rec_t key;
    cart_index_key(info, &key);
    FIL *f = (FIL *)malloc(sizeof(FIL));        // ~560 bytes: not on the stack
    if (!f) return false;
    bool hit = false;
    if (f_open(f, CART_INDEX_PATH, FA_READ) == FR_OK) {
        cart_index_hdr_t h;
        UINT br = 0;
        if (f_read(f, &h, sizeof(h), &br) == FR_OK && br == sizeof(h) && cart_index_hdr_ok(&h)) {
            while (f_read(f, out, sizeof(*out), &br) == FR_OK && br == sizeof(*out)) {
                if (cart_index_same(out, &key)) {
                    out->rom[sizeof(out->rom) - 1] = '\0';
                    hit = true;
                    break;
                }
                watchdog_update();
            }
        }
        f_close(f);
    }
    free(f);
    return hit;
}

// Record (or re-record) where this cartridge's dump is. Card mounted. An
// UNKNOWN batteryless verdict never replaces a known one: re-dumping a cart
// under a new name must not throw away the scan's answer about the same cart.
static void cart_index_put(const esp_link_cart_info_t *info, const char *rom,
                           uint8_t batteryless) {
    cart_index_rec_t key, r;
    cart_index_key(info, &key);
    snprintf(key.rom, sizeof(key.rom), "%s", rom);
    key.batteryless = batteryless;

    if (!ensure_settings_dir()) return;
    FIL *f = (FIL *)malloc(sizeof(FIL));
    if (!f) return;
    if (f_open(f, CART_INDEX_PATH, FA_OPEN_ALWAYS | FA_READ | FA_WRITE) != FR_OK) {
        printf("[cart] index: cannot open %s\n", CART_INDEX_PATH);
        free(f);
        return;
    }

    cart_index_hdr_t h;
    UINT br = 0, bw = 0;
    if (f_read(f, &h, sizeof(h), &br) != FR_OK || br != sizeof(h) || !cart_index_hdr_ok(&h)) {
        // Missing, empty, or another layout: start it over.
        h.magic = CART_INDEX_MAGIC;
        h.version = CART_INDEX_VERSION;
        h.rec_size = sizeof(cart_index_rec_t);
        h.reserved = 0;
        f_lseek(f, 0);
        f_truncate(f);
        f_write(f, &h, sizeof(h), &bw);
    }

    // This cartridge's slot, or the end. A torn last record (power cut mid-write)
    // reads short and ends the walk, so the new record lands on top of it.
    FSIZE_t at = sizeof(h);
    uint32_t n = 0;
    bool found = false;
    f_lseek(f, at);
    while (f_read(f, &r, sizeof(r), &br) == FR_OK && br == sizeof(r)) {
        if (cart_index_same(&r, &key)) { found = true; break; }
        at += sizeof(r);
        n++;
        watchdog_update();
    }
    if (!found && n >= CART_INDEX_MAX) {
        printf("[cart] index full (%u carts) -- %s not recorded\n", (unsigned)n, rom);
    } else {
        if (found && batteryless == CART_BL_UNKNOWN) key.batteryless = r.batteryless;
        if (f_lseek(f, at) == FR_OK && f_write(f, &key, sizeof(key), &bw) == FR_OK &&
            bw == sizeof(key)) {
            printf("[cart] index: %s%s\n", key.rom,
                   key.batteryless == CART_BL_YES ? " (batteryless)" :
                   key.batteryless == CART_BL_NO  ? " (battery save)" : "");
        }
    }
    f_close(f);
    free(f);
}

static bool cart_play_rom_matches(const char *path, const esp_link_cart_info_t *info);
static bool cart_play_file_crc(const char *path, uint32_t len, bool mbc2, uint32_t *crc_out);

// Is the dump that just landed as GBC/<name>.<ext> a second copy of the release
// file GBC/<pretty>.<ext> already on the card? Card mounted.
//
// Only a file THIS dump created can be called a duplicate: `name` must be one
// of the header candidates that was free before the job (`taken`, snapshotted
// then). cart_find_dumped() can hand back a file that was already there, and
// that one may be a separate playthrough the user kept on purpose -- it is
// never touched. The release file must then match the cartridge's header and
// size AND hash to the same CRC32 as the dump: a release name is only ever
// given to the ROM with that CRC, but a file that merely carries the name is
// not taken on trust.
static bool cart_dump_is_duplicate(const esp_link_cart_info_t *info, const char *base,
                                   const char *ext, uint16_t taken, const char *name,
                                   const char *pretty, uint32_t crc) {
    char cand[ESP_LINK_CART_NAME_MAX + 8];
    bool fresh = false;
    for (int i = 1; i < 10 && !fresh; i++) {
        cart_candidate_name(base, i, cand, sizeof(cand));
        fresh = !(taken & (1u << i)) && strcmp(cand, name) == 0;
    }
    if (!fresh) return false;

    char path[224];
    uint32_t have = 0;
    snprintf(path, sizeof(path), "GBC/%s.%s", pretty, ext);
    return cart_play_rom_matches(path, info) &&
           cart_play_file_crc(path, info->rom_bytes, false, &have) && have == crc;
}

// This cartridge's dump as the INDEX knows it: the bare name ("Pocket Monsters
// - Crystal Version (Japan)") of a GBC/<name>.<ext> that is still there and
// still this cartridge. Card mounted.
//
// The Cart app's half of what cart_play_find_rom() does. cart_existing_dump()
// can only find dumps that kept their header name, so for a renamed one the
// sheet found nothing: no "Already dumped" prompt, and Dump Save / Write Save
// aimed at Saves/PM_CRYSTAL while the game's real save sat in the renamed
// folder.
//
// Refused -- and left to the name search -- when the save folder the name
// gives would not fit ESP_LINK_CART_NAME_MAX: every folder this app hands the
// ESP or lists from the card is bounded by it, so a longer one would be
// truncated into a folder no emulator looks in.
static bool cart_index_dump_name(const esp_link_cart_info_t *info, const char *ext,
                                 char *out, size_t n) {
    cart_index_rec_t *r = (cart_index_rec_t *)malloc(sizeof(*r));
    if (!r) return false;
    bool ok = cart_index_find(info, r) && cart_play_rom_matches(r->rom, info);
    if (ok) {
        const char *name = r->rom + 4;              // past "GBC/"
        const char *dot  = strrchr(name, '.');
        const size_t len = dot ? (size_t)(dot - name) : 0;
        ok = strncmp(r->rom, "GBC/", 4) == 0 && dot && strcmp(dot + 1, ext) == 0 &&
             !strchr(name, '/') && len > 0 && len < n && len < ESP_LINK_CART_NAME_MAX;
        if (ok) {
            memcpy(out, name, len);
            out[len] = '\0';
        } else {
            printf("[cart_app] index names %s, which this screen cannot use\n", r->rom);
        }
    }
    free(r);
    return ok;
}

// cart_rom_verify()'s pass -- size, CRC32, global checksum -- reading the file
// ONCE and keeping it in memory (PSRAM at this size), so the halves check and
// the de-patch that follow need no second and third pass over the card. Those
// three reads were ~1.6 s of a 1 MB Dump ROM. The CRC is the ESP's nibble-table
// form of the same IEEE CRC (checked against zlib there). *img_out is NULL when
// there was no memory for the image: this is then cart_rom_verify() exactly and
// the others read the file themselves, as before. noinline: its FIL stays off
// cart_rom_finish()'s frame.
static const uint32_t k_cart_crc_nib[16] = {
    0x00000000u, 0x1DB71064u, 0x3B6E20C8u, 0x26D930ACu,
    0x76DC4190u, 0x6B6B51F4u, 0x4DB26158u, 0x5005713Cu,
    0xEDB88320u, 0xF00F9344u, 0xD6D6A3E8u, 0xCB61B38Cu,
    0x9B64C2B0u, 0x86D3D2D4u, 0xA00AE278u, 0xBDBDF21Cu,
};

// Phase times of the last cart_rom_load(), for cart_rom_finish()'s timing line.
static uint32_t s_cart_load_read_ms, s_cart_load_crc_ms;

static __attribute__((noinline)) bool cart_rom_load(const char *path, uint8_t **img_out,
                                                    uint32_t *size_out, uint32_t *crc_out,
                                                    uint16_t *cksum_out) {
    *img_out = NULL;
    FIL f;
    if (f_open(&f, path, FA_READ) != FR_OK) {
        printf("[cart_dump] FAIL: %s not found after the lease\n", path);
        return false;
    }
    const uint32_t size = (uint32_t)f_size(&f);
    uint8_t *img = size ? (uint8_t *)malloc(size) : NULL;
    if (!img) {
        f_close(&f);
        return cart_rom_verify(path, size_out, crc_out, cksum_out);
    }
    // Read through an SRAM chunk and checksum it THERE, then copy it on to the
    // image. Summing the image afterwards was a second full pass over PSRAM --
    // 132 ms of cache misses per MB, measured -- where the chunk is in SRAM
    // already. The copy costs what the driver's own SRAM staging did (a PSRAM
    // destination is staged per sector; an SRAM one is not), so it is free.
    // No chunk (heap tight) = read straight into the image and sum it after.
    // Not the ROM loader's direct-to-PSRAM DMA: that is only safe with video
    // down, and this runs under the live Cart app UI.
    enum { CART_LOAD_CHUNK = 16384u };
    uint8_t *chunk = (uint8_t *)malloc(CART_LOAD_CHUNK);
    const bool chunked = (chunk != NULL);
    uint32_t crc = 0xFFFFFFFFu;
    uint16_t sum = 0;
    uint32_t crc_ms = 0;
    const uint32_t t_read = to_ms_since_boot(get_absolute_time());
    uint32_t got = 0;
    while (got < size) {
        UINT br = 0;
        const uint32_t cap = chunk ? CART_LOAD_CHUNK : 32768u;
        const UINT want = (size - got > cap) ? (UINT)cap : (UINT)(size - got);
        uint8_t *dst = chunk ? chunk : img + got;
        if (f_read(&f, dst, want, &br) != FR_OK || br == 0) break;
        if (chunk) {
            const uint32_t t_c = to_ms_since_boot(get_absolute_time());
            for (UINT i = 0; i < br; i++) {
                const uint32_t at = got + i;
                if (at != 0x014Eu && at != 0x014Fu) sum = (uint16_t)(sum + chunk[i]);
                crc ^= chunk[i];
                crc = (crc >> 4) ^ k_cart_crc_nib[crc & 0x0Fu];
                crc = (crc >> 4) ^ k_cart_crc_nib[crc & 0x0Fu];
            }
            crc_ms += to_ms_since_boot(get_absolute_time()) - t_c;
            memcpy(img + got, chunk, br);
        }
        got += br;
        watchdog_update();
    }
    f_close(&f);
    free(chunk);
    const uint32_t t_crc = to_ms_since_boot(get_absolute_time());
    s_cart_load_read_ms = t_crc - t_read - crc_ms;
    if (got != size) {
        printf("[cart_dump] FAIL: short read of %s (%lu/%lu)\n", path,
               (unsigned long)got, (unsigned long)size);
        free(img);
        return false;
    }
    for (uint32_t i = 0; !chunked && i < size; i++) {
        if (i != 0x014Eu && i != 0x014Fu) sum = (uint16_t)(sum + img[i]);
        crc ^= img[i];
        crc = (crc >> 4) ^ k_cart_crc_nib[crc & 0x0Fu];
        crc = (crc >> 4) ^ k_cart_crc_nib[crc & 0x0Fu];
        if ((i & 0xFFFFu) == 0) watchdog_update();
    }
    s_cart_load_crc_ms = crc_ms + (to_ms_since_boot(get_absolute_time()) - t_crc);
    *img_out   = img;
    *size_out  = size;
    *crc_out   = ~crc;
    *cksum_out = sum;
    return true;
}

// Everything after a ROM dump's lease has been given back: find what the ESP
// called it, prove it from OUR filesystem, give it its canonical name, make it
// portable, record it in the index. Shared by the Cart app's Dump ROM and by
// Play Cartridge, because "what proves a dump" must exist once.
//
// `base`/`ext`/`taken` are what the caller settled while the card was still its
// own (cart_name_taken_mask). On success `name` is what the ROM is called now
// (shortened to fit, for display), `rom_path` the full path from the card root,
// and `result` the verdict. On failure `result` says why, and `*landed` says
// whether the dump the ESP wrote is sitting on the card under `name`.
//
// Verifying from the card rather than trusting status.crc32 is the point: the
// ESP's number only proves it READ the cartridge, recomputing it proves the
// bytes LANDED. It is also what produces the CRC32 the canonical rename needs.
//
// noinline, measured: inlined into cart_run_job() (with the rename, the verify
// and the de-patch it calls) it made that frame ~2 KB for EVERY job, and Play
// Cartridge's write-back runs a Write Save from inside the in-game menu. Only a
// Dump ROM needs this, so only a Dump ROM pays for its stack.
static __attribute__((noinline)) bool cart_rom_finish(const esp_link_cart_info_t *info, const char *base,
                            const char *ext, uint16_t taken, uint32_t esp_crc,
                            char *name, size_t name_sz,
                            char *rom_path, size_t rom_path_sz,
                            char *result, size_t result_sz,
                            char *note, size_t note_sz, bool *landed) {
    if (landed) *landed = false;
    note[0] = '\0';
    // Phase timing, printed once at the end: the check is ~1.1 s of a ~4.9 s
    // Dump ROM and only a split says which part of it is worth attacking.
    const uint32_t t0 = to_ms_since_boot(get_absolute_time());
    uint32_t t_found = t0, t_loaded = t0, t_named = t0, t_patched = t0;
    s_cart_load_read_ms = s_cart_load_crc_ms = 0;
    if (!cart_find_dumped(base, ext, taken, name, name_sz)) {
        snprintf(result, result_sz, "Nothing landed on the card");
        return false;
    }
    if (landed) *landed = true;
    t_found = to_ms_since_boot(get_absolute_time());

    char path[224];
    uint32_t size = 0, crc = 0;
    uint16_t cksum = 0;
    uint8_t *img = NULL;                 // the file, read once; freed below
    snprintf(path, sizeof(path), "GBC/%s.%s", name, ext);
    if (!cart_rom_load(path, &img, &size, &crc, &cksum)) {
        snprintf(result, result_sz, "Could not read the dump back");
        return false;
    }
    t_loaded = to_ms_since_boot(get_absolute_time());
    printf("[cart_app] %lu bytes, crc32=%08lX, global checksum=%04X "
           "(header says %04X)\n", (unsigned long)size, (unsigned long)crc,
           cksum, info->global_checksum);

    bool verdict_ok = false, repro = false;
    const char *verdict = cart_rom_verdict(info, path, img, size, crc, cksum,
                                           esp_crc, &verdict_ok, &repro);
    if (!verdict_ok) {
        free(img);
        snprintf(result, result_sz, "%s", verdict);
        return false;
    }

    // The canonical rename is the console's job, not the harness's: it is the
    // side holding a mounted card after sd_give(). On a repro this never fires —
    // a patched header is what invalidates the CRC32 in the first place — so a
    // dump keeping its header name is normal, not a miss.
    const char *pretty = cart_name_lookup(crc);
    bool renamed = pretty && cart_rename_to_canonical(crc, name, ext);
    if (pretty && !renamed && strcmp(pretty, name) != 0 &&
        cart_dump_is_duplicate(info, base, ext, taken, name, pretty, crc)) {
        // The release is already on the card and this dump is byte-for-byte
        // the same ROM -- which is why the rename failed. Keeping a second copy
        // under the header name is what left the cart showing (and saving as)
        // "PM_CRYSTAL": the index would point at the copy. So the copy goes and
        // the release file is the dump.
        printf("[cart_app] %s.%s is the same ROM as \"%s.%s\" already on the card "
               "(crc32=%08lX) -- keeping that one\n", name, ext, pretty, ext,
               (unsigned long)crc);
        cart_rm_dump(name, ext);
        snprintf(name, name_sz, "%.*s", (int)name_sz - 1, pretty);
        renamed = true;
    }
    // The file is called `final_name` from here on. `name` may be too short to hold
    // a release name whole, which only matters for the screen; paths below use
    // `final_name` itself.
    const char *final_name = renamed ? pretty : name;
    snprintf(path, sizeof(path), "GBC/%s.%s", final_name, ext);
    if (renamed) {
        snprintf(name, name_sz, "%.*s", (int)name_sz - 1, pretty);
    }
    snprintf(result, result_sz, "%s", verdict);
    t_named = to_ms_since_boot(get_absolute_time());

#if REPRO_DEPATCH_ON_DUMP
    // ---- make the dump portable ----
    //
    // A repro's dump is useless off this console until its injected save hooks
    // are neutered, because nothing emulates the cartridge's flash
    // (docs/cart-batteryless-saves.md §5). Normally a no-op; on a patched
    // bootleg it rewrites ~20 bytes in place. It writes no second file -- the
    // old .rpx undo sidecar is gone.
    //
    // STRICTLY AFTER cart_rom_verify(). It MODIFIES the file, so a dump patched
    // before the compare would read back as "SD copy differs from the cart" --
    // which is the mistake a stale depatched file from an earlier run already
    // caused once. It also has to be after the rename, so it edits the ROM
    // under its final name (cart_rename_to_canonical() is best-effort and
    // leaves the files under the old name when it fails -- hence `final_name`).
    // The image in memory is still the file's bytes: the rename moved the file,
    // not its contents.
    if (img ? repro_depatch_image(path, crc, img, size)
            : repro_depatch_file(path, crc)) {
        // What actually happened, in the user's terms: the bootleg's injected
        // save hooks are gone and the file is the original game again.
        // "Save patches removed" described the edit, which only means anything
        // if you already know the cartridge had been tampered with.
        snprintf(note, note_sz, "Repro ROM repaired");
    }
#endif
    free(img);
    t_patched = to_ms_since_boot(get_absolute_time());

    // No "(repro)" suffix any more: the probe's JEDEC answer already coloured
    // the pip beside the title, it said so BEFORE the dump rather than after,
    // and two markers for one fact is one too many. `repro` still matters --
    // it is what makes a dump that no independent check confirmed a PASS
    // instead of a warning (cart_rom_verdict) -- it just no longer prints.
    (void)repro;

    // Recorded under its FINAL name -- a canonical rename is exactly the case
    // the index exists for, since the title can no longer find it.
    snprintf(rom_path, rom_path_sz, "%s", path);
    cart_index_put(info, path, CART_BL_UNKNOWN);
    printf("[cart_app] check phases: find %lu, read %lu, crc %lu, verdict+rename "
           "%lu, de-patch %lu, index %lu ms\n",
           (unsigned long)(t_found - t0), (unsigned long)s_cart_load_read_ms,
           (unsigned long)s_cart_load_crc_ms, (unsigned long)(t_named - t_loaded),
           (unsigned long)(t_patched - t_named),
           (unsigned long)(to_ms_since_boot(get_absolute_time()) - t_patched));
    return true;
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
// `ui` NULL runs the same job WITHOUT a screen -- no label, no bar, no paint, no
// B to stop it -- for Play Cartridge, which reads and writes saves behind the
// ordinary SD black screen, where the panel is shut down and LVGL must not
// paint (lvgl_flush_cb waits on a scanvideo vblank that never comes).
// `save_dest` is where a CART_ACT_BACKUP writes: the save FOLDER, chosen by the
// caller while the card was still ours, because that is the only side that can
// see what is already there. It is normally the folder the emulator will load
// this game's save from -- dumping a save is meant to make the game playable
// here, and a save filed under a name nothing loads is a backup, not a dump.
#if CART_RESTORE_READBACK
#define CART_RB_NAME "_CARTRB"
static int cart_play_save_same(const char *sd, const char *cart, uint32_t ram_bytes,
                               bool mbc2);
static bool cart_play_read_clock(const char *path, uint32_t ram_bytes,
                                 uint8_t out[GB_RTC_TAIL_BYTES]);
static void cart_play_log_clock(const char *who, const char *path, uint32_t ram_bytes);

// Seconds on a clock block's CURRENT registers (day counter included).
static int32_t cart_rb_clock_secs(const uint8_t t[GB_RTC_TAIL_BYTES]) {
    const int32_t day = (int32_t)t[12] | ((int32_t)(t[16] & 0x01u) << 8);
    return day * 86400 + (int32_t)t[8] * 3600 + (int32_t)t[4] * 60 + (int32_t)t[0];
}

// One read of the save into Saves/<name>, inside the restore's powered session.
static bool cart_rb_read(cart_sess_t *s, cart_tick_cb_t tick, const char *name) {
    esp_link_cart_status_t st2 = {0};
    int32_t err = 0;
    if (!esp_link_cart_dump_start(ESP_LINK_CART_WHAT_SAV, s->unix_time, name, &err) ||
        err != 0 || !cart_job_wait(&st2, "readback", tick) ||
        st2.state != ESP_LINK_CART_ST_DONE) {
        printf("[cart_rb] the read-back into %s did not finish (state=%u err=%ld)\n",
               name, st2.state, (long)(err ? err : st2.last_err));
        cart_abort_job();
        return false;
    }
    return true;
}

// CART_RESTORE_READBACK: inside the restore's powered session, read the save
// back AT ONCE (Saves/_CARTRB0), hold the rail, then read it again
// (Saves/_CARTRB). Two reads are what split the clock's failure modes: the
// first says whether the register write LANDED, the second whether it then
// KEPT and TICKED with 5 V up. True when the held read finished; the compare
// waits for the card to be ours again (cart_restore_readback_compare).
static bool cart_restore_readback(cart_sess_t *s, cart_tick_cb_t tick) {
    cart_rb_read(s, tick, CART_RB_NAME "0");
    printf("[cart_rb] holding 5 V for %u ms, then reading the save back again\n",
           (unsigned)CART_RESTORE_READBACK_HOLD_MS);
    for (uint32_t t = 0; t < CART_RESTORE_READBACK_HOLD_MS; t += 100) {
        sleep_ms(100);
        watchdog_update();
    }
    return cart_rb_read(s, tick, CART_RB_NAME);
}

static void cart_restore_readback_compare(const esp_link_cart_info_t *info,
                                          const char *restore_src) {
    char wrote[96];
    snprintf(wrote, sizeof(wrote), "GBC/Saves/%s/save.sav", restore_src);
    const char *read0 = "GBC/Saves/" CART_RB_NAME "0/save.sav";
    const char *read  = "GBC/Saves/" CART_RB_NAME "/save.sav";
    // "card" below is what was WRITTEN, "cartridge" is what the cart held
    // afterwards with 5 V never dropping.
    const int same = cart_play_save_same(wrote, read, info->ram_bytes,
                                         info->mbc == ESP_LINK_CART_MBC_MBC2);
    printf("[cart_rb] %s\n", same > 0
           ? "MATCH with the rail held: the write path is good -- a save lost by "
             "the next launch is the cartridge's battery"
           : "DIFFER with the rail held: the WRITE PATH is not landing the save");

    // The clock is not part of the RAM compare, so judge it on its own. With
    // the rail up it must read back as WRITTEN at once (+ the ~1 s RAM read in
    // front of it), then have TICKED through the hold. Read-back registers that
    // are BEHIND what was written were never set, or were reset -- a stopped
    // oscillator would read exactly what was written, not less.
    uint8_t cw[GB_RTC_TAIL_BYTES], c0[GB_RTC_TAIL_BYTES], c1[GB_RTC_TAIL_BYTES];
    if (info->has_rtc && cart_play_read_clock(wrote, info->ram_bytes, cw) &&
        cart_play_read_clock(read, info->ram_bytes, c1)) {
        const bool have0 = cart_play_read_clock(read0, info->ram_bytes, c0);
        cart_play_log_clock("written", wrote, info->ram_bytes);
        if (have0) cart_play_log_clock("at once", read0, info->ram_bytes);
        cart_play_log_clock("held", read, info->ram_bytes);
        const int32_t hold = (int32_t)(CART_RESTORE_READBACK_HOLD_MS / 1000u);
        const int32_t d0 = have0 ? cart_rb_clock_secs(c0) - cart_rb_clock_secs(cw) : 0;
        const int32_t d1 = cart_rb_clock_secs(c1) - cart_rb_clock_secs(cw);
        const bool landed = have0 && d0 >= 0 && d0 <= 3;
        const char *why =
            (c1[16] & 0x40u)                 ? "HALTED -- the halt bit was left set" :
            !have0                           ? "no immediate read to judge the write by" :
            // Ignores writes AND never ticks: the MBC3's clock runs off the
            // battery line, so with the cell flat it is simply unpowered even
            // with 5 V up -- the games' own "the clock will not work" case.
            (!landed && d1 == d0)            ? "DEAD -- ignores writes and does not tick: "
                                               "the dead-battery signature (the MBC3 "
                                               "clock runs off the battery)" :
            !landed                          ? "the write did NOT LAND -- the registers "
                                               "never took the written time" :
            d1 == d0                         ? "set, but NOT TICKING -- the oscillator "
                                               "is not running" :
            (d1 < d0 || d1 > d0 + hold + 10) ? "set, then LOST with 5 V up -- the clock "
                                               "reset during the hold" :
                                               "set and ticking -- the RTC write path is good";
        printf("[cart_rb] clock vs written: %+ld s at once, %+ld s after the %ld s "
               "hold: %s\n", (long)d0, (long)d1, (long)hold, why);
    }
    f_unlink(read0);
    f_unlink("GBC/Saves/" CART_RB_NAME "0");
    f_unlink(read);
    f_unlink("GBC/Saves/" CART_RB_NAME);
}
#endif

static cart_job_result_t cart_run_job(cart_ui_t *ui, cart_action_t act,
                         const esp_link_cart_info_t *probed,
                         const char *restore_src, const char *save_dest,
                         const cart_saves_t *saves,
                         char *result, size_t result_sz,
                         char *note, size_t note_sz) {
    cart_sess_t s;
    const char *why = "Something went wrong";
    esp_link_cart_info_t info = {0};
    esp_link_cart_status_t st = {0};
    bool ok = false, wrote = false, did_rom = false, swapped = false;
#if CART_RESTORE_READBACK
    bool rb_done = false;
#endif
    char base[ESP_LINK_CART_NAME_MAX] = {0};
    char bak[ESP_LINK_CART_NAME_MAX]  = {0};
    char name[ESP_LINK_CART_NAME_MAX + 8] = {0};
    const char *ext = "gb";
    uint8_t what = 0;
    int32_t err = 0;
    note[0] = '\0';
    // Phase timing, printed once at the end: which part of an operation is the
    // cartridge and which is the SD handover around it.
    const uint32_t t_start = to_ms_since_boot(get_absolute_time());
    uint32_t t_open = t_start;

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
    // No screen, no screen tick: the tick is the screen (and B), and it reaches
    // both through s_cart_ui. A headless job gets one that only waits, and
    // briefly -- see cart_job_tick_headless().
    const cart_tick_cb_t tick = ui ? cart_job_tick : cart_job_tick_headless;

    // The title and summary are REDRAWN here, not inherited. Whatever screen
    // the user came through -- the sheet, the restore confirm, the
    // already-dumped prompt -- this one is about the cartridge, so it says
    // which cartridge for the whole two minutes it is up.
    //
    // "<tag>  0%", NOT "Starting...". The job's label is decided here rather
    // than down in the branches below so the FIRST frame already reads the way
    // every later frame does -- cart_job_tick() prints this exact string with a
    // live percentage, so opening the slot no longer interrupts it with a
    // different sentence that then vanishes.
    s_cart_tag = (act == CART_ACT_RESTORE) ? "Restoring"
               : (act == CART_ACT_DUMP)    ? "Dumping"
                                           : "Reading the save";
    if (ui) {
        cart_layout_progress(ui);
        cart_draw_header(ui, probed, CART_PROG_HEAD_Y);
        cart_bar_show(ui, true);
        lv_bar_set_value(ui->bar, 0, LV_ANIM_OFF);
        lv_label_set_text(ui->bl, s_cart_can_stop ? "B: Stop" : "");
        lv_label_set_text(ui->br, "");
        char line[48];
        snprintf(line, sizeof(line), "%s  0%%", s_cart_tag);
        lv_label_set_text(ui->msg, line);
        cart_paint();
    }

    // THE BAR BELONGS TO THE JOB, AND ONLY TO THE JOB. Opening the session used
    // to own the first CART_OPEN_SPAN% of it, so that the whole operation read
    // as one bar that only ever went forwards. The cost was that the dump
    // announced "Dumping 0%" over a bar already a tenth of the way along, which
    // is simply not true and is the first thing anyone notices. A bar that
    // disagrees with the number beside it is worse than a bar that waits.
    //
    // So the open phase leaves it at zero (span 0 makes cart_step() a no-op)
    // under the job's own "<tag>  0%" label, set above. One bar and one sentence
    // for the whole operation, both starting where they say they are.
    s_cart_step = 0;
    s_cart_span = 0;

    if (!cart_sess_open(&s, &why)) goto finish;
    t_open = to_ms_since_boot(get_absolute_time());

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
        // NO AUTOMATIC BACKUP FIRST. This used to dump the cart's current save
        // to <base>_BAK before overwriting it, and refuse the whole write if
        // that failed. It is gone: "Dump Save" is one row above this one on the
        // same screen, so anyone who wants the old save has already been
        // offered it, and a _BAK folder per restore was piling up copies of
        // saves nobody asked to keep.
        wrote = true;
        if (!esp_link_cart_restore(ESP_LINK_CART_WHAT_SAV, s.unix_time,
                                   restore_src, &err) || err != 0) {
            printf("[cart_app] restore refused (err=%ld)\n", (long)err);
            why = (err == ESP_LINK_CART_ERR_NO_SAVE) ? "No save file to restore"
                                                     : "The cart refused the write";
            goto finish;
        }
        if (!cart_job_wait(&st, "restore", tick) ||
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
        snprintf(result, result_sz, "From Saves/%s", restore_src);
#if CART_RESTORE_READBACK
        rb_done = cart_restore_readback(&s, tick);
#endif
        goto finish;
    }

    // ROM ONLY. These used to go out as one job, and the reason was naming: the
    // ESP settles a unique name only when a ROM is being written, so a
    // save-only job takes its name verbatim and a ROM that bumped to FOO_2
    // would have orphaned its save in Saves/FOO. That is no longer a problem --
    // Dump Save derives its folder from the ROM actually on the card
    // (cart_existing_dump), so it follows the bump -- and "Dump ROM" quietly
    // writing a save file as well was a second operation the user did not ask
    // for, on a row that names exactly one thing.
    if (act == CART_ACT_DUMP) {
        what = ESP_LINK_CART_WHAT_ROM;
        did_rom = true;
    } else {
        what = ESP_LINK_CART_WHAT_SAV;
        // The caller settled the folder, collision and all. NOT cart_pick_backup
        // any more: that always produced <base>_BAK, so dumping a save filed it
        // somewhere the emulator does not look and the game still started with
        // an empty save. A _BAK name is now only what "keep both" picks.
        snprintf(bak, sizeof(bak), "%s", save_dest && *save_dest ? save_dest : base);
    }

    if (!esp_link_cart_dump_start(what, s.unix_time, did_rom ? base : bak, &err) ||
        err != 0) {
        printf("[cart_app] dump_start refused (err=%ld)\n", (long)err);
        why = (err == ESP_LINK_CART_ERR_UNSUP_MBC) ? "This cart type is not supported"
                                                   : "The cart refused the read";
        goto finish;
    }
    if (!cart_job_wait(&st, "dump", tick) ||
        st.state != ESP_LINK_CART_ST_DONE) {
        cart_abort_job();
        esp_link_dump_cart_status();
        why = s_cart_stop ? "Stopped" : (s_cart_power_off ? "Stopped" : "The dump did not finish");
        goto finish;
    }
    ok = true;

finish:;
    const uint32_t t_job = to_ms_since_boot(get_absolute_time());
    s_cart_span = 0;
    if (ui) {
        lv_label_set_text(ui->bl, "");
        lv_label_set_text(ui->msg, "Finishing...");
        cart_paint();
    }
    cart_sess_close(&s);
    if (ui) cart_layout_sheet(ui);
    {
        // "job" is the re-probe + the ESP's job; KB/s is over the job. stall is
        // the ESP's own count of the cartridge reader waiting on its SD writer
        // (ROM dumps, fw 1.44+): ~0 means the cartridge bus is the limit.
        const uint32_t t_closed = to_ms_since_boot(get_absolute_time());
        const uint32_t job_ms = t_job - t_open;
        printf("[cart_app] %s timing: open %lu ms, job %lu ms (%lu KB/s, "
               "stall %u ms), close %lu ms\n", s_cart_tag,
               (unsigned long)(t_open - t_start), (unsigned long)job_ms,
               (unsigned long)(job_ms ? (uint64_t)st.done * 1000u / 1024u / job_ms : 0u),
               (unsigned)st.wr_stall_ms, (unsigned long)(t_closed - t_job));
        if (did_rom) {
            // The ESP's own split of its reader (fw 1.47+). xfer is the SPI
            // clock floor; the rest is what a faster ESP could win back.
            printf("[cart_app] ESP reader: xfer %u, other %u, crc+sum %u, "
                   "yield %u ms\n", (unsigned)st.rd_xfer_ms,
                   (unsigned)st.rd_other_ms, (unsigned)st.sum_ms,
                   (unsigned)st.yield_ms);
            // The bus the ESP settled on at power-up (fw 1.49+). pass is a
            // bitmap, bit0 = 10 MHz ... bit4 = 20 MHz.
            printf("[cart_app] ESP bus: %u kHz, ladder pass 0x%02X flags 0x%02X; "
                   "xfer8 %u ns, xfer32 %u ns, reg read %u ns\n",
                   (unsigned)st.clk_khz, (unsigned)st.tune_pass,
                   (unsigned)st.tune_flags, (unsigned)st.xfer8_ns,
                   (unsigned)st.xfer32_ns, (unsigned)st.reg_ns);
        }
    }

    if (swapped) return CART_JOB_SWAPPED;

    if (!ok) {
        snprintf(result, result_sz, "%s", why);
        if (wrote) {
            // The write started, so the cart's save may now be part old and
            // part new. There is no automatic backup to point at any more --
            // say what happened and let them write it again.
            printf("[cart_app] the cart WAS written to and the job did not "
                   "complete — its save is part old, part new\n");
            snprintf(result, result_sz, "%s - save half written", why);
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
    if (act == CART_ACT_RESTORE) {
#if CART_RESTORE_READBACK
        if (rb_done) cart_restore_readback_compare(&info, restore_src);
#endif
        return CART_JOB_OK;
    }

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
    if (ui) {
        lv_label_set_text(ui->msg, "Checking the dump...");
        cart_bar_show(ui, false);
        cart_paint();
    }

    char rom_path[CART_INDEX_ROM_MAX];
    const uint32_t t_verify = to_ms_since_boot(get_absolute_time());
    const bool finished = cart_rom_finish(&info, base, ext, taken, st.crc32, name,
                                          sizeof(name), rom_path, sizeof(rom_path),
                                          result, result_sz, note, note_sz, NULL);
    const uint32_t t_end = to_ms_since_boot(get_absolute_time());
    printf("[cart_app] dump checked on our side in %lu ms; %lu ms in all\n",
           (unsigned long)(t_end - t_verify), (unsigned long)(t_end - t_start));
    if (!finished) {
        return CART_JOB_FAIL;
    }
    if (ui) cart_head_set(ui, name);
    return CART_JOB_OK;
}

// One probe session -- "Checking the slot": open a session (lease + 5 V), read
// the header, close it again. One function for the Cart app and Play Cartridge,
// so there is one way to ask what is in the slot. On false, `*why`/`*detail`
// are the screen-ready reason and `*opened` says whether the session itself came
// up -- which is what separates "nothing in the slot" from "could not look".
static bool cart_probe_session(esp_link_cart_info_t *info, const char **why,
                               const char **detail, bool *opened) {
    cart_sess_t s;
    bool probed = false;
    *detail = "";
    *opened = cart_sess_open(&s, why);
    if (*opened) {
        cart_step();
        if (esp_link_cart_probe(info) && info->logo_ok) {
            esp_link_dump_cart_info(info);
            if (info->hdr_checksum == info->hdr_checksum_calc) {
                probed = true;
            } else {
                // The header itself is not reading cleanly, so a multi-minute
                // dump could only produce garbage. Bad contacts, almost
                // always - say the thing the user can act on.
                *why    = "Reseat the cartridge";
                *detail = "It didn't read cleanly";
            }
        } else {
            // logo_ok IS the cart-detect on this connector: there is no
            // detect pin, so "no logo at 0x0104" covers both an empty slot
            // and a cart that is not seated -- which is why this asks for the
            // cart back rather than announcing there isn't one.
            *why = "Reinsert the cartridge";
        }
    }
    s_cart_span = 0;
    if (s_cart_ui) cart_bar_show(s_cart_ui, false);
    cart_sess_close(&s);
    return probed;
}

// The app's screen, empty: a white full-screen container holding the two bars
// and the body, every label blank, the bar and the pip hidden. Built on the
// ACTIVE screen and returned as that container, so it serves both the Cart app
// (which brings LVGL up itself) and Play Cartridge (which draws it over the ROM
// picker and deletes the container again when it is done).
static lv_obj_t *cart_ui_build(cart_ui_t *ui) {
    lv_obj_t *cont = lv_obj_create(lv_scr_act());
    lv_obj_set_size(cont, DISP_HOR_RES, DISP_VER_RES);
    lv_obj_center(cont);
    lv_obj_set_style_bg_color(cont, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_scrollbar_mode(cont, LV_SCROLLBAR_MODE_OFF);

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

    create_top_bar(cont, &ui->status_right);
    create_bottom_bar(cont, &ui->bl, &ui->br);
    lv_label_set_text(ui->bl, "");
    lv_label_set_text(ui->br, "");

    // ONE LINE TALL, FIXED. Left content-sized, a LONG_DOT label never dots:
    // LVGL wraps the text first and grows the label to fit, so a release name
    // ("Pocket Monsters - Crystal Version (Japan)") broke onto a second line and
    // ran into the label under it -- "Saves don't match", "is already on the
    // card". With the height pinned, too long means "..." (or the marquee),
    // never a second line. Every label here is one line by design.
    #define CART_ROW(var, y, colour)                                          \
        (var) = lv_label_create(body);                                        \
        lv_obj_set_style_text_font((var), UI_FONT_10, 0);                     \
        lv_obj_set_style_text_color((var), lv_color_hex(colour), 0);          \
        lv_label_set_long_mode((var), LV_LABEL_LONG_DOT);                     \
        lv_obj_set_width((var), DISP_HOR_RES - 8);                            \
        lv_obj_set_height((var), lv_font_get_line_height(UI_FONT_10));        \
        lv_obj_set_style_text_align((var), LV_TEXT_ALIGN_CENTER, 0);          \
        lv_obj_align((var), LV_ALIGN_TOP_MID, 0, (y));                        \
        lv_label_set_text((var), "")

    CART_ROW(ui->head, 0, 0x101010);
    // BLACK, not the brown it used to be. The brown is the app's ACCENT now --
    // it is the selected row's bar and the progress indicator -- and a line of
    // body text wearing the same colour reads as if it were selected too.
    CART_ROW(ui->sub,  0, 0x101010);
    CART_ROW(ui->info, 0, 0x909090);
    // Braces are load-bearing: CART_ROW is a multi-statement macro with no
    // do/while wrapper, so an unbraced loop body would only run its first line.
    for (int i = 0; i < CART_ACT_MAX; i++) { CART_ROW(ui->rows[i], 0, 0x101010); }
    CART_ROW(ui->msg,  0, 0x00796B);
    #undef CART_ROW

    ui->bar = lv_bar_create(body);
    lv_obj_set_size(ui->bar, DISP_HOR_RES - 44, 6);
    lv_bar_set_range(ui->bar, 0, 100);
    lv_bar_set_value(ui->bar, 0, LV_ANIM_OFF);
    // Styled rather than left to the theme: the default indicator is the theme
    // accent, which on this light theme is close enough to the track to read as
    // an empty bar at 8 px tall.
    lv_obj_set_style_bg_color(ui->bar, lv_color_hex(0xDCDCDC), LV_PART_MAIN);
    lv_obj_set_style_bg_color(ui->bar, lv_color_hex(0x8D6E63), LV_PART_INDICATOR);
    lv_obj_set_style_radius(ui->bar, 4, LV_PART_MAIN);
    lv_obj_set_style_radius(ui->bar, 4, LV_PART_INDICATOR);
    lv_obj_add_flag(ui->bar, LV_OBJ_FLAG_HIDDEN);

    // The genuine/reproduction pip. A plain round object rather than a glyph:
    // the UI font has no filled-circle character, and a coloured letter would
    // have to be a letter.
    ui->dot = lv_obj_create(body);
    lv_obj_set_size(ui->dot, CART_DOT_SZ, CART_DOT_SZ);
    lv_obj_set_style_radius(ui->dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(ui->dot, 0, 0);
    lv_obj_set_style_pad_all(ui->dot, 0, 0);
    lv_obj_clear_flag(ui->dot, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(ui->dot, LV_OBJ_FLAG_HIDDEN);

    return cont;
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
    lv_obj_set_style_bg_color(lv_scr_act(), lv_color_hex(0xFFFFFF), 0);

    cart_ui_t ui;
    cart_ui_build(&ui);

    // Published before the first cart_housekeeping() can run: the top-bar clock
    // is reached through this pointer.
    s_cart_ui = &ui;

    // ---- the gate ----
    //
    // THE FIRST THING THIS APP DOES IS ASK, and it asks BEFORE anything is
    // powered. The accessory port and the cartridge slot are the same
    // connector, and in cart mode it sits at 5 V -- so an app that started
    // probing on launch would put 5 V across whatever was already plugged in,
    // from an icon press that gave no hint of what it was about to do. One
    // deliberate press is the whole cost of never doing that by accident.
    //
    // ONE LINE. The bottom bar already says what A and B do, and a screen that
    // says "insert a cartridge" before anything is powered has made its point;
    // paragraphs about rails and accessories underneath it are the app talking
    // to itself.
    cart_layout_status(&ui);
    lv_label_set_text(ui.head, "Insert a cartridge");
    lv_label_set_text(ui.sub,  "");
    lv_label_set_text(ui.info, "");
    lv_label_set_text(ui.bl, "B: Back");
    lv_label_set_text(ui.br, "A: Continue");
    __atomic_store_n(&show_gui, true, __ATOMIC_RELEASE);
    cart_paint();

    read_io_expander_states(0);
    // Seeded from what is held RIGHT NOW. Arriving from the launcher leaves A
    // down, and an edge seeded false would fire instantly -- which on THIS
    // screen would mean the confirmation was never actually given
    // ([[project_button_handoff_gate]]).
    bool gate_pa = !gpio_read(IOX_B_A), gate_pb = !gpio_read(IOX_B_B);
    bool gate_go = false, gate_off = false;
    while (true) {
        watchdog_update();
        if (cart_housekeeping()) { gate_off = true; break; }
        if (!gpio_read(GPIO_IOX_nINT)) {
            read_io_expander_states(0);
            const bool a = !gpio_read(IOX_B_A), b = !gpio_read(IOX_B_B);
            if (a && !gate_pa) { gate_go = true; break; }
            if (b && !gate_pb) break;
            gate_pa = a; gate_pb = b;
        }
        cart_pump();
        sleep_ms(CART_APP_LOOP_MS);
    }
    cart_saves_t *saves = gate_go ? cart_saves_alloc() : NULL;
    bool power_off = gate_off;
    // The ESP is powered only while it has a job, so at the home screen it is
    // normally off, and waking it is a blocking second or two. It gets NO
    // SCREEN OF ITS OWN: it is one of the steps of "Checking the slot", drawn
    // below as one more notch on that screen's bar. A "Waking the slot" screen
    // in front of a "Checking the slot" screen is two headings for one wait.
    bool esp_up = false;

    // ---- the app loop: probe, offer, act, report, round again ----
    while (gate_go && !power_off) {
        const char *why = "Something went wrong";
        esp_link_cart_info_t info = {0};
        bool probed = false;

        // SCREEN UP FIRST, then the slow parts behind it. Everything below this
        // point blocks -- waking the ESP, mounting, leasing, the probe -- and
        // each one used to have somewhere different to say so.
        cart_clear_sheet(&ui);
        cart_layout_status(&ui);
        // Back to black. The restore confirm turns `head` amber to carry its
        // warning, and cancelling it lands straight back here -- so without
        // this, "Checking the slot" arrives wearing the warning colour of a
        // screen the user just backed out of.
        lv_obj_set_style_text_color(ui.head, lv_color_hex(0x101010), 0);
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

        // Waking the ESP is just the first notch on that bar. Once only: the
        // co-processor stays up for the rest of the app, and there is no
        // matching power-down because every exit here is a watchdog_reboot().
        // The LINK only: nothing here uses Bluetooth, which finishes coming up
        // on the ESP ~0.8 s after the link answers.
        if (!esp_up) {
            bt_esp_power_up_link_blocking();
            esp_up = true;
            cart_step();
        }

        // MOUNT BEFORE THE SHEET. On the first pass the launcher has not
        // necessarily left us a mounted card, and cart_scan_saves() reads it
        // directly -- so the very first sheet listed no restore sources at all
        // and the Restore row read "none on card". It then fixed itself on the
        // next pass, because by then cart_sess_close() had remounted, which is
        // exactly the "press it once and it refreshes" symptom.
        if (saves && sd_mount_retry("cart_app-scan")) cart_scan_saves(saves);

        const char *detail = "";
        bool opened = false;    // only Play Cartridge tells these apart
        probed = cart_probe_session(&info, &why, &detail, &opened);
        (void)opened;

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
        char line[80];
        cart_title_text(&info, title, sizeof(title));
        cart_base_name(&info, base, sizeof(base));

        // Backing up and restoring both need the folder listing: one to pick a
        // backup name nothing is using, the other to pick a source. Without it
        // the app can still dump (the ESP owns that name), so degrade to
        // dump-only rather than refusing to start.
        const bool has_save = (info.ram_bytes > 0 || info.has_rtc) && saves != NULL;

        // The cartridge's extension, and the save FOLDER the emulator derives
        // from a ROM's filename. `have_rom` is this cart's dump if one is
        // already on the card -- which is what makes the save land beside the
        // ROM that is actually there, including a dump that bumped to _2.
        //
        // COMPUTED HERE, ABOVE THE SOURCE LIST, because that list needs it too.
        // It used to sit below, after the action was picked, which was fine
        // while a ROM's filename and its save folder were the same string.
        // They are not any more -- the ROM is "POKEMON RED.gb" and the folder is
        // "Saves/POKEMON_RED" -- so a list that matched folders against `base`
        // stopped recognising this cart's own save and pre-selected whatever
        // happened to be first on the card. Match on `sav_dest`, the same value
        // Dump Save writes to, and the two can never disagree again.
        const char *dext = (info.cgb_flag == 0x80 || info.cgb_flag == 0xC0)
                               ? "gbc" : "gb";
        // The JEDEC verdict, kept where the confirm screen below can reach it.
        const uint8_t probed_is_flash = info.is_flash;
        char had[ESP_LINK_CART_NAME_MAX + 8] = {0};
        // The index first, as Play Cartridge does: it is the only thing that
        // still recognises a dump renamed to its No-Intro release.
        const bool have_indexed = cart_index_dump_name(&info, dext, had, sizeof(had));
        const bool have_rom = have_indexed ||
                              cart_existing_dump(base, dext, had, sizeof(had));
        cart_named_set(&info, have_indexed ? had : NULL);
        char sav_dest[ESP_LINK_CART_NAME_MAX + 8];
        sd_sanitise_name(have_rom ? had : base, sav_dest, sizeof(sav_dest));

        // Restore sources: every folder under GBC/Saves that holds a save.sav,
        // with this cart's own name first so the common case needs no scrolling.
        int src_n = 0, src_sel = 0;
        int src_idx[CART_SAV_MAX];
        if (saves) {
            for (int i = 0; i < saves->n; i++) {
                if (!saves->has_sav[i]) continue;
                if (strncmp(saves->name[i], sav_dest, ESP_LINK_CART_NAME_MAX) == 0) {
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

        // Title, summary and the green/red pip, from the one place that draws
        // them -- the progress screen uses the same call.
        cart_layout_sheet(&ui);
        cart_draw_header(&ui, &info, CART_SHEET_HEAD_Y);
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

        while (true) {
            watchdog_update();
            if (cart_housekeeping()) { power_off = true; break; }

            if (redraw) {
                redraw = false;
                for (int i = 0; i < n_acts; i++) {
                    const char *label;
                    switch (acts[i]) {
                    case CART_ACT_DUMP:    label = "Dump ROM";   break;
                    case CART_ACT_BACKUP:  label = "Dump Save";  break;
                    case CART_ACT_RESTORE: label = "Write Save"; break;
                    default:               label = "Write ROM";  break;
                    }
                    lv_label_set_text(ui.rows[i], label);
                    // Flash stays muted even when it is the cursor's row: it is
                    // the one entry here that cannot be pressed, and looking
                    // different is how that reads before you press it.
                    cart_row_style(ui.rows[i], i == sel, acts[i] != CART_ACT_FLASH);
                }
            }

            if (!gpio_read(GPIO_IOX_nINT)) {
                read_io_expander_states(0);
                const bool a = !gpio_read(IOX_B_A),     b = !gpio_read(IOX_B_B);
                const bool u = !gpio_read(IOX_B_UP),    d = !gpio_read(IOX_B_DOWN);

                if (u && !prev_u) { sel = (sel + n_acts - 1) % n_acts; redraw = true; }
                if (d && !prev_d) { sel = (sel + 1) % n_acts;          redraw = true; }
                // A does NOTHING on the flash row -- not "breaks out and gets
                // swallowed further down", which is what it used to do, and
                // which fell out of this loop and round the app loop into a
                // fresh probe. From the outside that is a screen that blinks
                // and redraws itself when you press an unavailable option.
                if (a && !prev_a && acts[sel] != CART_ACT_FLASH) { run_it = true; }
                if (b && !prev_b) { leave = true; }

                prev_a = a; prev_b = b; prev_u = u; prev_d = d;
            }
            if (run_it || leave) break;

            cart_pump();
            sleep_ms(CART_APP_LOOP_MS);
        }
        if (power_off) break;
        if (leave) break;

        // Never CART_ACT_FLASH: A does not set run_it on that row at all, so
        // the press never gets this far (see cart_action_t).
        const cart_action_t act = (cart_action_t)acts[sel];
        if (act == CART_ACT_RESTORE && src_n == 0) {
            lv_label_set_text(ui.msg, "Dump the cart first");
            cart_paint();
            for (int i = 0; i < 40; i++) { sleep_ms(25); watchdog_update(); cart_pump(); }
            continue;
        }

        // ---- something already on the card gets asked about ----
        //
        // Not stopped, asked. Re-dumping is a perfectly ordinary thing to want
        // -- a first read that came out badly, a cart re-seated -- and so is
        // keeping both. What is NOT ordinary is finding out afterwards that a
        // two-minute read landed in <name>_2, or that a save was quietly
        // overwritten, because nobody was asked.
        if (act == CART_ACT_DUMP && have_rom) {
            char keep[ESP_LINK_CART_NAME_MAX + 8];
            cart_next_free_name(base, dext, keep, sizeof(keep));
            snprintf(line, sizeof(line), "%s.%s", had, dext);

            const int choice = cart_exists_prompt(&ui, "Already dumped", line,
                                                  keep, &power_off);
            if (power_off) break;
            if (choice == CART_EXISTS_CANCEL) continue;
            if (choice == CART_EXISTS_REPLACE) {
                // Deleting is the ONLY thing that frees that index for the
                // ESP's uniquifier to land on again, and it has to happen
                // before the dump -- so a replace that then fails leaves
                // neither copy. That is the plain meaning of the word, and it
                // is why this screen names what it is about to remove.
                cart_rows_show(&ui, 0);     // `msg` sits where rows[1] was
                lv_label_set_text(ui.msg, "Removing the old dump...");
                cart_paint();
                cart_rm_dump(had, dext);
                // NOT rescanned here, deliberately. `src_idx` holds indices
                // into the list as it stands, and a rescan that dropped the
                // folder just deleted would leave them pointing past the end.
                // Nothing in a DUMP reads the list anyway -- the ESP owns that
                // name -- and the top of the loop rescans before the next sheet.
            }
        }

        // Dumping a save writes it where the EMULATOR will look for it, so the
        // game is playable here straight afterwards. It used to always go to
        // <name>_BAK, which no emulator loads -- that made "Dump Save" produce
        // a backup nobody asked for and a game that still started empty. A _BAK
        // name is now only what "keep both" picks.
        if (act == CART_ACT_BACKUP) {
            char path[224];
            FILINFO fno;
            snprintf(path, sizeof(path), "GBC/Saves/%s/save.sav", sav_dest);
            if (f_stat(path, &fno) == FR_OK && fno.fsize > 0) {
                char keep[ESP_LINK_CART_NAME_MAX + 8];
                if (!cart_pick_backup(saves, sav_dest, keep, sizeof(keep))) {
                    lv_label_set_text(ui.msg, "Too many backups on the card");
                    cart_paint();
                    for (int i = 0; i < 40; i++) { sleep_ms(25); watchdog_update(); cart_pump(); }
                    continue;
                }
                // The folder, not a sentence about it -- same rule as the ROM
                // prompt, and "Saves/" plus a 16-byte header title always fits.
                snprintf(line, sizeof(line), "Saves/%s", sav_dest);
                const int choice = cart_exists_prompt(&ui, "Save already there",
                                                      line, keep, &power_off);
                if (power_off) break;
                if (choice == CART_EXISTS_CANCEL) continue;
                // Replace needs no delete: the ESP opens save.sav "wb", so
                // naming the folder IS overwriting it.
                if (choice == CART_EXISTS_KEEP) {
                    snprintf(sav_dest, sizeof(sav_dest), "%s", keep);
                }
            }
        }

        // ---- writing to the cart gets a confirm screen the dumps do not ----
        //
        // Dumping is read-only. Writing is the operation that can destroy a save
        // the user cannot get back, so it costs one more deliberate press.
        //
        // THE SOURCE IS CHOSEN HERE, not on the sheet. It used to be a value on
        // the sheet's row ("Restore: POKEMON_RED"), which made one row look and
        // behave unlike the other three and put a folder name where the other
        // rows had a verb. It belongs on the screen that is already about this
        // one operation, where there is room to name it in full.
        if (act == CART_ACT_RESTORE) {
            cart_clear_sheet(&ui);
            cart_layout_result(&ui);     // same four-line rhythm as the result
            lv_label_set_text(ui.head, "Overwrite the save?");
            lv_obj_set_style_text_color(ui.head, lv_color_hex(0xB26A00), 0);
            // The cart by the name the header uses, release name included.
            char shown_buf[17];
            lv_label_set_text(ui.sub, cart_shown_name(&info, shown_buf, sizeof(shown_buf)));
            lv_label_set_text(ui.bl, "B: Cancel");
            lv_label_set_text(ui.br, "A: Write");
            cart_rows_show(&ui, 0);
            // ONE scrolling line on this screen, and it is the source folder:
            // it is the thing being chosen (L/R), so it is the one that has to
            // be readable in full. The cart name above it ellipsises -- two
            // lines crawling at once was tried and reads as noise. Put back on
            // the way out: `info` is a plain detail line everywhere else.
            ui_label_marquee(ui.info, true, LV_LABEL_LONG_DOT);

            read_io_expander_states(0);
            bool pa = !gpio_read(IOX_B_A), pb = !gpio_read(IOX_B_B);
            bool pl = !gpio_read(IOX_B_LEFT), pr = !gpio_read(IOX_B_RIGHT);
            bool go = false, sredraw = true;
            while (true) {
                watchdog_update();
                if (cart_housekeeping()) { power_off = true; break; }
                if (sredraw) {
                    sredraw = false;
                    snprintf(line, sizeof(line), "From Saves/%s",
                             saves->name[src_idx[src_sel]]);
                    lv_label_set_text(ui.info, line);
                    lv_obj_set_style_text_color(ui.info, lv_color_hex(0x101010), 0);
                    // A REPRODUCTION CART PROBABLY WILL NOT KEEP THIS, and
                    // saying so is the whole point of the line. These carts have
                    // no battery: the game's save is mirrored into the ROM
                    // flash and copied back to SRAM at power-on, so a restore
                    // into SRAM is gone the moment cart_power(OFF) drops the
                    // rail -- measured, the read-back after a power cycle is
                    // the chip's power-on random state with no statistical
                    // trace of what was written (docs/cart-batteryless-saves.md).
                    //
                    // `is_flash == FL_YES` is the only pre-dump evidence there
                    // is -- a mask ROM cannot answer a JEDEC unlock and a repro's
                    // flash can -- so the wording says REPRODUCTION, which is
                    // what was actually measured, and "may not", because a
                    // flash cart with a working battery is uncommon but not
                    // impossible. Claiming "this cart has no battery" would be
                    // asserting more than the probe knows.
                    //
                    // It takes the L/R hint's line rather than adding a fifth:
                    // the keys still work without being advertised, and a
                    // warning the user has not seen before outranks a hint
                    // about a control they can find by pressing it.
                    if (probed_is_flash == ESP_LINK_CART_FL_YES) {
                        // 135 px on the 160 px panel (tools/menu_width.py,
                        // lv_font_nunito_medium_10). The clearer "it may not
                        // keep this" measures 157 px -- it fits only by 3 px,
                        // where every other message on this screen clears 13+.
                        lv_label_set_text(ui.msg, "Repro cart - it may not stick");
                        lv_obj_set_style_text_color(ui.msg, lv_color_hex(0x909090), 0);
                    } else {
                        // Only worth saying when there is something to move to.
                        lv_label_set_text(ui.msg, src_n > 1 ? "L/R: another save" : "");
                        lv_obj_set_style_text_color(ui.msg, lv_color_hex(0x101010), 0);
                    }
                    cart_paint();
                }
                if (!gpio_read(GPIO_IOX_nINT)) {
                    read_io_expander_states(0);
                    const bool a = !gpio_read(IOX_B_A), b = !gpio_read(IOX_B_B);
                    const bool l = !gpio_read(IOX_B_LEFT), r = !gpio_read(IOX_B_RIGHT);
                    // L/R changes the value, the same mapping every other menu
                    // on this device uses ([[feedback_menu_dpad_mapping]]).
                    if (src_n > 1) {
                        if (l && !pl) { src_sel = (src_sel + src_n - 1) % src_n; sredraw = true; }
                        if (r && !pr) { src_sel = (src_sel + 1) % src_n;         sredraw = true; }
                    }
                    if (a && !pa) { go = true; break; }
                    if (b && !pb) break;
                    pa = a; pb = b; pl = l; pr = r;
                }
                cart_pump();
                sleep_ms(CART_APP_LOOP_MS);
            }
            ui_label_marquee(ui.info, false, LV_LABEL_LONG_DOT);
            if (power_off) break;
            if (!go) continue;
        }

        // ---- do it ----
        char result[80] = {0}, note[48] = {0};
        const cart_job_result_t jr = cart_run_job(&ui, act, &info,
                                         src_n ? saves->name[src_idx[src_sel]] : "",
                                         sav_dest, saves, result, sizeof(result),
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
        //
        // The name the dump landed under, copied OUT before cart_clear_sheet()
        // drops `head` back to LONG_DOT -- which cuts the label's own text short
        // at the ellipsis. cart_head_set() left it whole (scrolling, or short
        // enough to need no dots), so this is the full name.
        char landed[ESP_LINK_CART_NAME_MAX + 8];
        snprintf(landed, sizeof(landed), "%s", lv_label_get_text(ui.head));
        cart_clear_sheet(&ui);
        cart_layout_result(&ui);
        lv_obj_set_style_text_color(ui.head, lv_color_hex(0x101010), 0);
        lv_obj_set_style_text_color(ui.info, lv_color_hex(0x909090), 0);
        if (jr == CART_JOB_OK) {
            switch (act) {
            case CART_ACT_DUMP:
                // head already holds the name it landed under (renamed if the
                // CRC32 matched a No-Intro release), so the pip goes beside it
                // exactly as it did on the sheet -- this screen is showing the
                // same cartridge under a different name.
                lv_label_set_text(ui.sub, "Added to your library");
                cart_head_set(&ui, landed);
                cart_dot_set(&ui, landed, info.is_flash, 6);
                break;
            case CART_ACT_BACKUP:
                lv_label_set_text(ui.head, "Save backed up");
                ui_label_marquee(ui.sub, true, LV_LABEL_LONG_DOT);   // "Saves/<folder>"
                lv_label_set_text(ui.sub, result);
                break;
            default:
                // WHAT THIS SCREEN MUST NOT IMPLY. "The cart verified every
                // byte" is true -- restore_sav() reads every chunk back and
                // fails on the first mismatch -- but it is an immediate
                // read-back with the rail still up, so it proves the SRAM cells
                // took the bytes and says NOTHING about whether they survive
                // losing power. On a batteryless repro they do not, and this
                // screen was the last thing the user saw before finding the
                // save gone.
                //
                // A timed retention check lived here briefly and was removed:
                // it power-cycled the slot and re-read, but the decay cannot be
                // WATCHED (reading means powering back up, which stops it), so
                // it was one shot at a duration picked in advance. At 500 ms it
                // reported HELD on a cart whose save was gone 15 s later, and
                // the only way to make it more honest was to wait longer, which
                // is seconds added to every restore for an answer that still
                // proves nothing. The deterministic replacement is to detect the
                // batteryless MACHINERY in the ROM -- a cart carrying the boot
                // copier has no battery by construction.
                //
                // Until that lands, carry the same caveat the confirm screen
                // gives, on the same JEDEC evidence, so the warning is the last
                // word rather than the first.
                lv_label_set_text(ui.head, "Save restored");
                if (info.is_flash == ESP_LINK_CART_FL_YES) {
                    lv_label_set_text(ui.sub, "Repro cart - it may not stick");
                } else {
                    lv_label_set_text(ui.sub, "The cart verified every byte");
                }
                break;
            }
            // `result` is the dump's verdict, or for a restore the folder the
            // save came FROM -- which is what makes a screen saying "Save
            // restored" answerable if the user restored the wrong one.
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

// ============================================================================
// Play Cartridge -- the ROM picker's first row
// ============================================================================
//
// The Cart app's Dump ROM and Dump Save, then sd.h's load_cart_rom_file(), as
// one press -- and every save after that written back with the Cart app's Write
// Save. Nothing here talks to the ESP or the SD lease itself: the cartridge work
// is cart_probe_session() and cart_run_job(), the same calls behind the Cart
// app's rows, and the ROM comes off the card exactly as an SD pick's does.
//
// What the user sees:
//   - A cartridge the card already holds a dump of launches like any ROM on the
//     card: the ordinary SD black screen (shutdown_lcd, from the moment A goes
//     down), then the game. Reading the cartridge's save is part of loading and
//     has no screen of its own.
//   - One it has not seen is dumped first, on the Cart app's own Dump ROM
//     progress screen -- once, and it is how the user sees what is being read.
//   - The session plays the CARTRIDGE'S save. With none for the game on the
//     card it is simply taken; with both present and the same, nothing is asked;
//     only when they differ does "Saves don't match" ask which to keep.
//   - Every save of the session goes back onto the cartridge: every save path in
//     the firmware ends in write_cart_ram_file(), which calls
//     cart_play_write_back().
//
// THE SAVE CROSSES THE SLOT THROUGH ONE FOLDER, CART_PLAY_STAGE. Dump Save writes
// it there rather than over the card's save, which is only touched once it has
// been decided what goes where; Write Save reads it from there on the way back.
// Nothing is left in it afterwards.
//
// BATTERYLESS REPROS PLAY FROM THE CARD'S SAVE ONLY. Their SRAM has no battery
// behind it -- it reads back power-on noise and forgets what is written to it --
// and their real save lives in flash, which cannot be written yet
// (docs/cart-batteryless-saves.md, docs/cart-flashing.md). So after the one dump
// they play exactly like an SD ROM: no save read, no prompt, no write-back.
// Recognised from the ROM (the save copier plus a proven flash driver -- the
// machinery exists BECAUSE there is no battery), once, and kept in the index.
//
// OUR RTC IS THE CLOCK. Time is counted by the console's clock and never by the
// cartridge's crystal: the session starts from its save's own clock registers
// brought up to now by OUR clock (cart_play_apply_clock), the console's clock is
// what advances them while it runs (gb_rtc_wall_apply), and every write-back
// puts them onto the cartridge's RTC chip too (CART_PLAY_WRITE_RTC). That is
// also what keeps a clock game self-consistent: the offsets the game saves in
// RAM (Gen 2's wStart*, which Game Clock Sync sets from our clock) are measured
// against OUR registers, so ours are the ones that belong beside that RAM.
// Registers are never SET from the wall clock -- that broke Prism and Crystal
// ([[project_cart_rtc_wallclock]]); our clock only ever advances them.
//
// THE ONE RULE ABOUT THE PANEL: nothing is painted behind the SD black.
// lvgl_flush_cb() waits for a scanvideo vblank and shutdown_lcd() stops
// scanvideo, so a paint there blocks until the watchdog fires. That is why
// cart_run_job() runs here with NO screen for the save work, and why the two
// screens this flow does show come up through start_lcd() first -- the same
// thing load_cart_rom_file()'s own failure path does before the picker repaints.

// Write the clock registers onto the cartridge with every save (the 48-byte
// block after the RAM; the ESP's restore_sav() hands it to mbc3_rtc_write()).
// A switch for one reason only: mbc3_rtc_write() had never run on hardware when
// this went in (docs/cart-saves-rtc.md P5) -- 0 writes RAM alone, leaving the
// cartridge's clock chip to its own crystal.
#ifndef CART_PLAY_WRITE_RTC
#define CART_PLAY_WRITE_RTC 1
#endif

// TEST SWITCH -- put it back to 0 when done. Plays a batteryless repro as if it
// had a battery: its SRAM is read, compared, offered in "Saves don't match" and
// written back on every save, so the whole sync path can be exercised on the
// repros before a battery cart is on the bench (the clock excepted -- neither
// repro has one). Expect the prompt on EVERY launch: that SRAM is power-on noise
// seconds after the slot powers down, so it never matches. The index keeps the
// real verdict, so turning this off puts every repro straight back.
//
// "Keep cartridge save" would put that noise over the card's save, so under this
// switch the card's save is copied to save.sav.bak beside it first.
#ifndef CART_PLAY_TEST_REPRO_AS_BATTERY
#define CART_PLAY_TEST_REPRO_AS_BATTERY 0
#endif

// "Run cart save on its own" keeps its battery save and states in the game's
// save folder name plus this, so the card's own playthrough is never touched.
#define CART_PLAY_ONE_OFF_SUFFIX "_CART"

#define CART_PLAY_STAGE_DIR "GBC/Saves/" CART_PLAY_STAGE
#define CART_PLAY_STAGE_SAV CART_PLAY_STAGE_DIR "/save.sav"

// What the picker's hint bar says when a launch cannot go ahead -- the same
// place "SD read failed" goes when an SD pick fails. Short on purpose: the same
// bar carries "A: Retry" on its right.
#define CART_PLAY_WHY_NO_CART "No cartridge"
#define CART_PLAY_WHY_RESEAT  "Reseat the cart"
#define CART_PLAY_WHY_UNSUP   "Cart not supported"
#define CART_PLAY_WHY_PORT    "Cart port error"
#define CART_PLAY_WHY_SWAP    "Cart changed"
#define CART_PLAY_WHY_SD      "SD read failed"
#define CART_PLAY_WHY_DUMP    "Dump failed"
#define CART_PLAY_WHY_SAVE    "Save read failed"
#define CART_PLAY_WHY_MEM     "Out of memory"

// ------------------------------------------------------------ session state

typedef struct {
    bool     active;
    bool     one_off;       // "Run cart save on its own"
    bool     write_back;    // saves go back onto the cartridge
    bool     have_clock;    // `clock` is the session save's RTC block
    bool     retains;       // its SRAM keeps what is written (not batteryless)
    bool     have_cart_crc; // `cart_crc` is known
    uint32_t cart_crc;      // CRC32 of the RAM the cartridge holds, as far as we
                            // know: read at launch, then whatever was last written
    esp_link_cart_info_t info;              // the launch probe: WHICH cartridge
    uint8_t  clock[GB_RTC_TAIL_BYTES];
} cart_play_t;

static cart_play_t s_play;

bool cart_play_session_active(void) { return s_play.active; }
bool cart_play_one_off(void)        { return s_play.active && s_play.one_off; }

void cart_play_session_end(void) {
    if (s_play.active) printf("[cart_play] session over\n");
    memset(&s_play, 0, sizeof(s_play));
    g_save_dir_override[0] = '\0';
}

// Start the session's clock from its save's clock block, brought up to now by
// OUR clock -- gb_rtc_tail_load() adds the time since the block was written.
// After a .sav load this is what the load already did; after an auto-state it
// is the fix: a state's registers are as old as the state (it carries no
// timestamp), and every save of this session writes them onto the cartridge,
// so starting from them would set the cartridge's clock back by that much.
void cart_play_apply_clock(struct gb_s *gb) {
    if (!s_play.active || !s_play.have_clock) return;
    gb_rtc_tail_load(gb, s_play.clock);
    gen2_clock_arm();       // the registers just moved: re-check a Gen 2 clock now
    printf("[cart_play] clock: the save's, brought up to now by the console's\n");
}

// ---------------------------------------------------------------- the ROM

// Is the file at `path` a dump of the cartridge `info` describes? Its size must
// be the header's ROM size -- which also turns away a dump that stopped part
// way -- and its header must carry every field the probe read.
static bool cart_play_rom_matches(const char *path, const esp_link_cart_info_t *info) {
    FILINFO fno;
    if (f_stat(path, &fno) != FR_OK || (uint32_t)fno.fsize != info->rom_bytes) return false;

    FIL *f = (FIL *)malloc(sizeof(FIL));        // ~560 bytes: not on the stack
    if (!f) return false;
    uint8_t h[0x150 - 0x134];                   // 0x0134-0x014F
    UINT br = 0;
    bool ok = (f_open(f, path, FA_READ) == FR_OK);
    if (ok) {
        ok = f_lseek(f, 0x134) == FR_OK && f_read(f, h, sizeof(h), &br) == FR_OK &&
             br == sizeof(h);
        f_close(f);
    }
    free(f);
    if (!ok) return false;

    #define CART_H(a) h[(a) - 0x134]
    const uint8_t tl = info->title_len < 16 ? info->title_len : 16;
    return memcmp(h, info->title, tl) == 0 &&
           CART_H(0x143) == info->cgb_flag &&
           CART_H(0x147) == info->cart_type &&
           CART_H(0x148) == info->rom_size_code &&
           CART_H(0x149) == info->ram_size_code &&
           CART_H(0x14D) == info->hdr_checksum &&
           (uint16_t)((CART_H(0x14E) << 8) | CART_H(0x14F)) == info->global_checksum;
    #undef CART_H
}

// This cartridge's ROM on the card: the index first, then every name a dump of
// it would have been written under -- the header title, its _2.._9, and the
// underscored names older builds used (cart_existing_dump walks the same list).
// Card mounted. `*bl` is the index's batteryless verdict, UNKNOWN when the file
// was found by name; `*indexed` whether the index already names this file.
static bool cart_play_find_rom(const esp_link_cart_info_t *info, char *rom, size_t rom_sz,
                               uint8_t *bl, bool *indexed) {
    *bl = CART_BL_UNKNOWN;
    *indexed = false;
    cart_named_set(info, NULL);

    cart_index_rec_t *r = (cart_index_rec_t *)malloc(sizeof(*r));
    if (r && cart_index_find(info, r)) {
        if (cart_play_rom_matches(r->rom, info)) {
            snprintf(rom, rom_sz, "%s", r->rom);
            *bl = r->batteryless;
            *indexed = true;
            // The name the "Saves don't match" prompt heads with. Display
            // only, so a release name past the buffer is simply cut -- the
            // label ellipsises long before that anyway.
            char bare[ESP_LINK_CART_NAME_MAX];
            const char *slash = strrchr(r->rom, '/');
            snprintf(bare, sizeof(bare), "%s", slash ? slash + 1 : r->rom);
            char *dot = strrchr(bare, '.');
            if (dot) *dot = '\0';
            cart_named_set(info, bare);
            free(r);
            return true;
        }
        printf("[cart_play] index names %s, which is gone or not this cartridge\n", r->rom);
    }
    free(r);

    char base[ESP_LINK_CART_NAME_MAX], legacy[ESP_LINK_CART_NAME_MAX];
    char cand[ESP_LINK_CART_NAME_MAX + 8];
    const char *ext = (info->cgb_flag == 0x80 || info->cgb_flag == 0xC0) ? "gbc" : "gb";
    cart_base_name(info, base, sizeof(base));
    sd_sanitise_name(base, legacy, sizeof(legacy));
    for (int pass = 0; pass < 2; pass++) {
        if (pass == 1 && strcmp(legacy, base) == 0) break;
        for (int i = 1; i < 10; i++) {
            cart_candidate_name(pass ? legacy : base, i, cand, sizeof(cand));
            snprintf(rom, rom_sz, "GBC/%s.%s", cand, ext);
            if (cart_play_rom_matches(rom, info)) return true;
            watchdog_update();
        }
    }
    rom[0] = '\0';
    return false;
}

// The file a Dump ROM that just ran CREATED, if any: a candidate name that was
// free before it (`taken`, snapshotted then) and exists now. Only for taking a
// dump that failed off the card -- deliberately NOT cart_find_dumped(), whose
// fallbacks hand back files that were already there, and deleting one of those
// would throw away a ROM the user had.
static bool cart_play_new_dump(const char *base, const char *ext, uint16_t taken,
                               char *path, size_t path_sz) {
    char cand[ESP_LINK_CART_NAME_MAX + 8];
    FILINFO fno;
    for (int i = 1; i < 10; i++) {
        if (taken & (1u << i)) continue;
        cart_candidate_name(base, i, cand, sizeof(cand));
        snprintf(path, path_sz, "GBC/%s.%s", cand, ext);
        if (f_stat(path, &fno) == FR_OK) return true;
    }
    return false;
}

// Does this cartridge keep its save in flash rather than battery-backed SRAM?
// The evidence the de-patcher's own gate rests on (repro_scan_patches): a copy
// from a ROM window into cart SRAM, AND a flash driver proven by what is
// installed in WRAM or the boot stub's call into the copier. All of it survives
// de-patching -- only the CALLS are neutered -- so a dump from this console is
// recognised as readily as a raw one. A cartridge whose chip answered the JEDEC
// probe as mask ROM cannot carry any of it, so the scan is skipped for those.
static uint8_t cart_play_batteryless(const esp_link_cart_info_t *info,
                                     const uint8_t *img, uint32_t size) {
    if (info->is_flash == ESP_LINK_CART_FL_NO) return CART_BL_NO;
    if (!img || !repro_has_save_copier(img, size)) return CART_BL_NO;
    uint16_t drv[REPRO_MAX_DRIVERS];
    uint32_t boot_off = 0;
    if (repro_proven_drivers(img, size, drv, REPRO_MAX_DRIVERS) > 0 ||
        repro_find_boot_restore(img, size, &boot_off)) {
        return CART_BL_YES;
    }
    return CART_BL_NO;
}

// Does this launch leave the cartridge's save alone? True for a batteryless
// cartridge -- its SRAM holds nothing to read or keep -- unless the test switch
// above says to play it as if it had a battery.
static bool cart_play_skip_save(uint8_t bl) {
    return bl == CART_BL_YES && !CART_PLAY_TEST_REPRO_AS_BATTERY;
}

// ------------------------------------------------------------ the save files

// -1: the card holds no save for this game (missing or empty) -- nothing to
// protect, so the cartridge's is simply taken. 1: the same save. 0: different.
//
// Only the RAM counts. A clock block is live registers plus a timestamp, so it
// differs between any two reads by construction. MBC2 cells are four bits wide
// and the high nibble is whatever the bus held, so only the low one counts there.
//
// LOGGED IN FULL, because this is the one decision in a launch nobody can see:
// the serial log is where "why did it ask me" (or "why didn't it") gets
// answered. Both files and their sizes, a CRC32 of each side's RAM (the zlib/
// No-Intro one, so it can be checked on a PC), and on a mismatch how many bytes
// differ and the first of them. It runs to the end rather than stopping at the
// first difference for that reason -- 32 KB, a few milliseconds.
static int cart_play_save_same(const char *sd, const char *cart, uint32_t ram_bytes,
                               bool mbc2) {
    FILINFO fno_sd, fno_cart;
    const bool have_sd = (f_stat(sd, &fno_sd) == FR_OK);
    if (!have_sd || fno_sd.fsize == 0) {
        printf("[cart_play] compare: %s is %s -- nothing on the card to keep, "
               "taking the cartridge's\n", sd, have_sd ? "empty" : "not there");
        return -1;
    }
    if (f_stat(cart, &fno_cart) != FR_OK) fno_cart.fsize = 0;
    printf("[cart_play] compare: card %s (%lu B) vs cartridge %s (%lu B), "
           "first %lu B%s\n", sd, (unsigned long)fno_sd.fsize, cart,
           (unsigned long)fno_cart.fsize, (unsigned long)ram_bytes,
           mbc2 ? ", low nibbles only (MBC2)" : "");
    if ((uint32_t)fno_sd.fsize < ram_bytes) {
        printf("[cart_play] compare: the card's file is shorter than the "
               "cartridge's RAM -- a different save\n");
        return 0;                                   // cannot be this cart's save
    }

    const uint8_t mask = mbc2 ? 0x0F : 0xFF;
    FIL *f = (FIL *)malloc(2 * sizeof(FIL));
    uint8_t *buf = (uint8_t *)malloc(2 * 1024);
    bool open_a = false, open_b = false;
    uint32_t crc_sd = 0, crc_cart = 0, diffs = 0, first = 0;
    uint8_t first_sd = 0, first_cart = 0;
    int same = 0;
    if (!f || !buf) goto done;
    if (f_open(&f[0], sd, FA_READ) != FR_OK) goto done;
    open_a = true;
    if (f_open(&f[1], cart, FA_READ) != FR_OK) goto done;
    open_b = true;

    same = 1;
    for (uint32_t off = 0; off < ram_bytes; ) {
        const UINT n = (UINT)((ram_bytes - off) > 1024u ? 1024u : (ram_bytes - off));
        UINT na = 0, nb = 0;
        if (f_read(&f[0], buf, n, &na) != FR_OK || f_read(&f[1], buf + 1024, n, &nb) != FR_OK ||
            na != n || nb != n) {
            printf("[cart_play] compare: short read at 0x%05lX -- treating as different\n",
                   (unsigned long)off);
            same = 0;
            goto done;
        }
        for (UINT i = 0; i < n; i++) {
            buf[i] &= mask;                         // what is compared is what is hashed
            buf[1024 + i] &= mask;
            if (buf[i] != buf[1024 + i]) {
                if (diffs == 0) {
                    first = off + i;
                    first_sd = buf[i];
                    first_cart = buf[1024 + i];
                }
                diffs++;
            }
        }
        crc_sd   = crc32_update(crc_sd, buf, n);
        crc_cart = crc32_update(crc_cart, buf + 1024, n);
        off += n;
        watchdog_update();
    }
    same = (diffs == 0);
    printf("[cart_play] compare: card crc32=%08lX  cartridge crc32=%08lX\n",
           (unsigned long)crc_sd, (unsigned long)crc_cart);
    if (same) {
        printf("[cart_play] compare: the same save\n");
    } else {
        printf("[cart_play] compare: %lu of %lu bytes differ, first at 0x%05lX "
               "(card %02X, cartridge %02X)\n", (unsigned long)diffs,
               (unsigned long)ram_bytes, (unsigned long)first, first_sd, first_cart);
    }
done:
    if (open_a) f_close(&f[0]);
    if (open_b) f_close(&f[1]);
    free(buf);
    free(f);
    return same;
}

// Write `dst` as the first `ram_bytes` of `ram_src`, followed -- when
// `clock_src` is given and has one -- by the 48-byte clock block that follows
// the RAM in `clock_src`. Everything is read before anything is written, so
// `dst` may be `ram_src`. Card mounted, folder existing.
static bool cart_play_save_compose(const char *dst, const char *ram_src,
                                   const char *clock_src, uint32_t ram_bytes) {
    uint8_t *img = (uint8_t *)malloc(ram_bytes + GB_RTC_TAIL_BYTES);
    FIL *f = (FIL *)malloc(sizeof(FIL));
    bool ok = false;
    uint32_t len = 0;
    UINT br = 0, bw = 0;
    if (!img || !f) goto done;

    if (ram_bytes) {
        if (f_open(f, ram_src, FA_READ) != FR_OK) goto done;
        while (len < ram_bytes) {
            const UINT n = (UINT)((ram_bytes - len) > 4096u ? 4096u : (ram_bytes - len));
            if (f_read(f, img + len, n, &br) != FR_OK || br != n) break;
            len += br;
            watchdog_update();
        }
        f_close(f);
        if (len != ram_bytes) goto done;
    }
    if (clock_src && f_open(f, clock_src, FA_READ) == FR_OK) {
        if (f_lseek(f, ram_bytes) == FR_OK &&
            f_read(f, img + len, GB_RTC_TAIL_BYTES, &br) == FR_OK && br == GB_RTC_TAIL_BYTES) {
            len += GB_RTC_TAIL_BYTES;
        }
        f_close(f);
    }

    if (f_open(f, dst, FA_CREATE_ALWAYS | FA_WRITE) != FR_OK) goto done;
    ok = (len == 0) || (f_write(f, img, len, &bw) == FR_OK && bw == len);
    if (f_close(f) != FR_OK) ok = false;
done:
    free(f);
    free(img);
    if (!ok) printf("[cart_play] could not write %s\n", dst);
    return ok;
}

// The 48-byte clock block that follows the RAM in `path`.
static bool cart_play_read_clock(const char *path, uint32_t ram_bytes,
                                 uint8_t out[GB_RTC_TAIL_BYTES]) {
    FIL *f = (FIL *)malloc(sizeof(FIL));
    if (!f) return false;
    UINT br = 0;
    bool ok = false;
    if (f_open(f, path, FA_READ) == FR_OK) {
        ok = f_lseek(f, ram_bytes) == FR_OK &&
             f_read(f, out, GB_RTC_TAIL_BYTES, &br) == FR_OK && br == GB_RTC_TAIL_BYTES;
        f_close(f);
    }
    free(f);
    return ok;
}

// One clock block, for the log: day counter, time, the halt and day-overflow
// flags, and the Unix time it was stamped with.
static void cart_play_log_clock(const char *who, const char *path, uint32_t ram_bytes) {
    uint8_t t[GB_RTC_TAIL_BYTES];
    if (!cart_play_read_clock(path, ram_bytes, t)) {
        printf("[cart_play] clock: %-9s none in %s\n", who, path);
        return;
    }
    const unsigned day = (unsigned)t[12] | ((unsigned)(t[16] & 0x01u) << 8);
    const uint32_t ts = (uint32_t)t[40] | ((uint32_t)t[41] << 8) |
                        ((uint32_t)t[42] << 16) | ((uint32_t)t[43] << 24);
    printf("[cart_play] clock: %-9s day %3u %02u:%02u:%02u%s%s, stamped %lu\n",
           who, day, t[8], t[4], t[0], (t[16] & 0x40u) ? " HALTED" : "",
           (t[16] & 0x80u) ? " DAY-OVERFLOW" : "", (unsigned long)ts);
}

#if CART_PLAY_WRITE_RTC
// Bring the clock block after the RAM in `path` up to NOW by our clock, in place.
// The ESP writes a block's registers onto the cartridge exactly as it finds them
// (rtc_tail_parse ignores the timestamp), so a block that is hours old would set
// the cartridge's clock back by hours. The same arithmetic and the same rule --
// forward only, both ends known -- as gb_rtc_tail_load() on the console's loads.
// A file with no block is left alone and is not an error.
static void cart_play_clock_to_now(const char *path, uint32_t ram_bytes) {
    uint8_t t[GB_RTC_TAIL_BYTES];
    if (!cart_play_read_clock(path, ram_bytes, t)) return;
    const uint32_t saved = (uint32_t)t[40] | ((uint32_t)t[41] << 8) |
                           ((uint32_t)t[42] << 16) | ((uint32_t)t[43] << 24);
    const uint32_t now = sd_wall_clock_unix();
    if (saved == 0 || now == 0 || now <= saved) return;
    union cart_rtc r;
    for (unsigned i = 0; i < 5; i++) r.bytes[i] = t[i * 4];
    if (gb_rtc_regs_advance(&r, now - saved)) {
        for (unsigned i = 0; i < 5; i++) {
            t[i * 4]      = r.bytes[i];       // current
            t[20 + i * 4] = r.bytes[i];       // latched, in step (gb_rtc_advance)
        }
    }
    t[40] = (uint8_t)now;          t[41] = (uint8_t)(now >> 8);
    t[42] = (uint8_t)(now >> 16);  t[43] = (uint8_t)(now >> 24);

    FIL *f = (FIL *)malloc(sizeof(FIL));
    if (!f) return;
    UINT bw = 0;
    if (f_open(f, path, FA_WRITE) == FR_OK) {
        if (f_lseek(f, ram_bytes) != FR_OK || f_write(f, t, sizeof(t), &bw) != FR_OK ||
            bw != sizeof(t)) {
            printf("[cart_play] could not bring the clock in %s up to now\n", path);
        }
        f_close(f);
    }
    free(f);
}
#endif

// CRC32 of the first `len` bytes of `path`, masked the way cart_play_save_same()
// masks them -- so the number logged when a save goes ONTO the cartridge can be
// matched against the "cartridge crc32" the next launch logs. Equal means the
// cartridge kept what it was given, which is the whole question on a repro.
static bool cart_play_file_crc(const char *path, uint32_t len, bool mbc2, uint32_t *crc_out) {
    const uint8_t mask = mbc2 ? 0x0F : 0xFF;
    FIL *f = (FIL *)malloc(sizeof(FIL));
    uint8_t *buf = (uint8_t *)malloc(1024);
    uint32_t crc = 0, off = 0;
    bool ok = false;
    if (f && buf && f_open(f, path, FA_READ) == FR_OK) {
        while (off < len) {
            const UINT n = (UINT)((len - off) > 1024u ? 1024u : (len - off));
            UINT br = 0;
            if (f_read(f, buf, n, &br) != FR_OK || br != n) break;
            for (UINT i = 0; i < n; i++) buf[i] &= mask;
            crc = crc32_update(crc, buf, n);
            off += n;
        }
        f_close(f);
        ok = (off == len);
    }
    free(buf);
    free(f);
    if (ok) *crc_out = crc;
    return ok;
}

static void cart_play_stage_clear(void) {
    f_unlink(CART_PLAY_STAGE_SAV);
    f_unlink(CART_PLAY_STAGE_DIR);
}

// ------------------------------------------------------------ the screens

static lv_obj_t *s_play_cont = NULL;
static cart_ui_t s_play_ui;

// The Cart app's screen, over the ROM picker's. Built on first use; deleted by
// cart_play_ui_drop(), which leaves the picker's own objects as they were.
static cart_ui_t *cart_play_ui(void) {
    if (!s_play_cont) {
        // The bars take the picker's backdrop styling when they are created;
        // this is the Cart app's plain white screen.
        const bool had_bg = g_rom_selector_has_bg;
        g_rom_selector_has_bg = false;
        s_play_cont = cart_ui_build(&s_play_ui);
        g_rom_selector_has_bg = had_bg;
    }
    // cart_housekeeping() and cart_job_tick() reach the screen through this.
    s_cart_ui = &s_play_ui;
    return &s_play_ui;
}

static void cart_play_ui_drop(void) {
    if (s_play_cont) {
        lv_obj_del(s_play_cont);
        s_play_cont = NULL;
    }
    s_cart_ui = NULL;
}

// Put this flow's screen up. The panel is shut down behind the SD black, and
// LVGL must not paint there (see the section comment), so it comes back first
// -- onto a frame cleared to the screen's white, the clean frame run_cart_app()
// starts from too, rather than onto whatever the picker left in it -- and the
// screen is painted over that. Just a paint when the panel is already up.
//
// The clear goes behind LVGL's back, and LVGL repaints only what it knows is
// dirty -- so the whole screen is invalidated with it, or a screen LVGL had
// already drawn would come back as white holes around its changed labels.
static void cart_play_show(void) {
    if (!lcd_is_on()) {
        for (size_t i = 0; i < (lvgl_fb_bytes / 2); i++) ((uint16_t *)lvgl_fb)[i] = 0xFFFF;
        lv_obj_invalidate(lv_scr_act());
        start_lcd(false, false);
    }
    cart_paint();
}

enum { CART_PICK_CANCEL = 0, CART_PICK_CART, CART_PICK_SD, CART_PICK_ONE_OFF, CART_PICK_SAME };

// "Saves don't match": the one question this flow asks, and only when BOTH saves
// exist and differ. The slot is off while it is up, so nothing is waiting on
// it. Same loop as cart_exists_prompt(), one row longer. `*off`: the switch was
// flipped or the battery gave up, which the picker then handles.
//
// Centred as one block by the sheet's arithmetic (cart_layout_sheet) with three
// rows: head 13 + 2 + sub 13 + 6 + rows (2 * 15 + 13) = 77 of 104, from y 13.
#define CART_PLAY_PROMPT_Y 13
static int cart_play_prompt(cart_ui_t *ui, const esp_link_cart_info_t *info, bool *off) {
    static const char *const rows[3] = {
        "Keep cartridge save", "Keep SD card save", "Run cart save on its own",
    };
    *off = false;

    cart_clear_sheet(ui);
    lv_obj_align(ui->head, LV_ALIGN_TOP_MID, 0, CART_PLAY_PROMPT_Y);
    lv_obj_align(ui->sub,  LV_ALIGN_TOP_MID, 0, CART_PLAY_PROMPT_Y + 15);
    for (int i = 0; i < 3; i++) {
        lv_obj_align(ui->rows[i], LV_ALIGN_TOP_MID, 0, CART_PLAY_PROMPT_Y + 34 + i * 15);
        lv_label_set_text(ui->rows[i], rows[i]);
    }
    // Which cartridge, pip and all, from the one place that draws it.
    cart_draw_header(ui, info, CART_PLAY_PROMPT_Y);
    lv_label_set_text(ui->sub, "Saves don't match");
    cart_rows_show(ui, 3);
    lv_label_set_text(ui->bl, "B: Back");
    lv_label_set_text(ui->br, "A: Choose");

    // The cursor starts on the cartridge: it is what the user sat down to play.
    int sel = 0;
    bool redraw = true;
    read_io_expander_states(0);
    // Seeded from what is held RIGHT NOW ([[project_button_handoff_gate]]).
    bool pa = !gpio_read(IOX_B_A),  pb = !gpio_read(IOX_B_B);
    bool pu = !gpio_read(IOX_B_UP), pd = !gpio_read(IOX_B_DOWN);
    for (;;) {
        watchdog_update();
        if (cart_housekeeping()) { *off = true; return CART_PICK_CANCEL; }
        if (redraw) {
            redraw = false;
            for (int i = 0; i < 3; i++) cart_row_style(ui->rows[i], i == sel, true);
            cart_play_show();
        }
        if (!gpio_read(GPIO_IOX_nINT)) {
            read_io_expander_states(0);
            const bool a = !gpio_read(IOX_B_A),  b = !gpio_read(IOX_B_B);
            const bool u = !gpio_read(IOX_B_UP), d = !gpio_read(IOX_B_DOWN);
            if (u && !pu) { sel = (sel + 2) % 3; redraw = true; }
            if (d && !pd) { sel = (sel + 1) % 3; redraw = true; }
            if (a && !pa) return CART_PICK_CART + sel;
            if (b && !pb) return CART_PICK_CANCEL;
            pa = a; pb = b; pu = u; pd = d;
        }
        cart_pump();
        sleep_ms(CART_APP_LOOP_MS);
    }
}

// What is in the slot: slot to 5 V, read the header, slot off -- the calls the
// Cart app's "Checking the slot" makes, WITHOUT its SD handover. The probe never
// touches the card, and the handover is most of what a session costs (the card
// is brought up once by each chip), so this is ~0.6 s off every launch. The same
// three calls the bring-up ladder's step C made, which is where they were proven.
// The rail comes straight back down on every path -- that is the SRAM lock --
// and the jobs that follow open sessions of their own. `*answered` false = the
// co-processor never got as far as the cartridge.
static bool cart_play_probe(esp_link_cart_info_t *info, bool *answered) {
    int32_t err = 0;
    *answered = esp_link_cart_power(ESP_LINK_CART_PWR_CART, ESP_CART_CLOCK_HZ,
                                    ESP_CART_SETTLE_US, ESP_CART_ACCESS_US, &err) &&
                err == 0;
    const bool read = *answered && esp_link_cart_probe(info);
    if (!esp_link_cart_power(ESP_LINK_CART_PWR_OFF, 0, 0, 0, &err) || err != 0) {
        printf("[cart_play] WARNING: slot power-off did not confirm (err=%ld)\n",
               (long)err);
    }
    if (!read) {
        *answered = false;
        printf("[cart_play] the co-processor did not probe the slot\n");
        return false;
    }
    if (!info->logo_ok) {
        // logo_ok IS the cart-detect: an empty slot or an unseated cart.
        printf("[cart_play] no cartridge (no Nintendo logo at 0x0104)\n");
        return false;
    }
    esp_link_dump_cart_info(info);
    return info->hdr_checksum == info->hdr_checksum_calc;
}

// ------------------------------------------------------------ the launch

typedef struct {
    esp_link_cart_info_t info;
    char    rom[CART_INDEX_ROM_MAX];            // "GBC/NAME.ext", from the card root
    char    base[ESP_LINK_CART_NAME_MAX];       // what a first dump is written as
    char    sd_sav[256];                        // the game's save on the card
    char    folder[200];                        // a one-off session's save folder
    char    path[256];
    char    result[80];
    char    note[48];
    uint8_t clock[GB_RTC_TAIL_BYTES];
} cart_play_ctx_t;

bool cart_play_launch(const char **why_out) {
    const uint32_t t0 = to_ms_since_boot(get_absolute_time());
    *why_out = NULL;

    // Paths and the probe on the HEAP: this runs inside the ROM picker's frame,
    // on an 8 KB stack ([[feedback_big_buffers_heap]]).
    cart_play_ctx_t *c = (cart_play_ctx_t *)calloc(1, sizeof(*c));
    if (!c) {
        *why_out = CART_PLAY_WHY_MEM;
        return false;
    }

    const char *why = NULL;
    const char *ext = "gb";
    uint16_t taken = 0;
    uint8_t bl = CART_BL_UNKNOWN;
    bool opened = false, indexed = false, known = false, has_save = false, fits = false;
    bool read_save = false, ok = false, loaded = false, dumping = false;
    bool one_off = false, write_back = false, have_clock = false;
    bool have_cart_crc = false;
    uint32_t cart_crc = 0;          // CRC32 of the RAM on the cartridge (masked)
    int pick = CART_PICK_SAME;
    cart_job_result_t jr = CART_JOB_FAIL;
    uint32_t t_prompt = 0;          // ms spent waiting on the user, not on the work

    // No bar on anything below unless a screen asks for one.
    s_cart_ui   = NULL;
    s_cart_span = 0;

    // ---- the SD black screen, from the moment A goes down, as for any ROM ----
    shutdown_lcd(false, false);

    // ---- the co-processor, as the Cart app wakes it: the link, not BT ----
    const bool esp_was_on = bt_esp_is_powered();
    bt_esp_power_up_link_blocking();

    // ---- what is in the slot ----
    // Pressing A on this row is the user saying "use the slot", which is what
    // puts 5 V on the connector -- the thing the Cart app's gate screen asks for.
    if (!cart_play_probe(&c->info, &opened)) {
        why = !opened            ? CART_PLAY_WHY_PORT
            : !c->info.logo_ok   ? CART_PLAY_WHY_NO_CART
                                 : CART_PLAY_WHY_RESEAT;
        goto out;
    }
    if (c->info.mbc == ESP_LINK_CART_MBC_UNKNOWN) { why = CART_PLAY_WHY_UNSUP; goto out; }

    has_save = (c->info.ram_bytes > 0 || c->info.has_rtc);
    // The emulator's cart RAM is sized from the header, up to GB_CART_RAM_MAX
    // (global.h), so every legal header size fits -- 64 KB MBC30 included. The
    // ESP's mbc_set_ram_bank() masks MBC3 banks with 0x0F, so banks 4-7 reach
    // the cartridge on the way back too.
    fits = (c->info.ram_bytes <= GB_CART_RAM_MAX);
    ext  = (c->info.cgb_flag == 0x80 || c->info.cgb_flag == 0xC0) ? "gbc" : "gb";

    // ---- its ROM on the card (the probe never took it away) ----
    if (!sd_mount_retry("cart_play")) { why = CART_PLAY_WHY_SD; goto out; }
    known = cart_play_find_rom(&c->info, c->rom, sizeof(c->rom), &bl, &indexed);
    read_save = has_save && fits && !cart_play_skip_save(bl);
    printf("[cart_play] %s%s\n", known ? c->rom : "not on the card: dumping it",
           read_save ? ", reading its save" : "");
    // Every launch says what happens to the save, including when nothing does.
    if (!has_save) {
        printf("[cart_play] compare: skipped -- this cartridge has no save RAM\n");
    } else if (!fits) {
        printf("[cart_play] compare: skipped -- a %lu KB save is more than the "
               "emulator's cart RAM, so the card's is played and nothing is "
               "written back\n", (unsigned long)(c->info.ram_bytes / 1024u));
    } else if (cart_play_skip_save(bl)) {
        printf("[cart_play] compare: skipped -- batteryless cartridge (the index "
               "says so), so the card's save is the save\n");
    } else if (bl == CART_BL_YES) {
        printf("[cart_play] TEST: batteryless cartridge played as battery-backed "
               "(CART_PLAY_TEST_REPRO_AS_BATTERY) -- its SRAM is noise, expect "
               "\"Saves don't match\"\n");
    }

    // ---- first time: the Cart app's Dump ROM, progress screen and all ----
    if (!known) {
        cart_base_name(&c->info, c->base, sizeof(c->base));
        // The same snapshot cart_run_job() takes inside, so a dump that fails
        // can be told apart from files that were already on the card.
        taken = cart_name_taken_mask(c->base, ext);
        cart_play_ui();
        cart_play_show();
        dumping = true;
        jr = cart_run_job(&s_play_ui, CART_ACT_DUMP, &c->info, "", NULL, NULL,
                          c->result, sizeof(c->result), c->note, sizeof(c->note));
        if (jr != CART_JOB_OK) {
            printf("[cart_play] dump: %s\n", c->result);
            // Stopped on purpose (B, or the switch) is not a failure to report.
            why = (jr == CART_JOB_SWAPPED) ? CART_PLAY_WHY_SWAP
                : (s_cart_stop || s_cart_power_off) ? NULL : CART_PLAY_WHY_DUMP;
            goto out;
        }
        dumping = false;                    // a verified dump: it stays
        // cart_run_job() recorded it in the index under its final name.
        if (!sd_mount_retry("cart_play") ||
            !cart_play_find_rom(&c->info, c->rom, sizeof(c->rom), &bl, &indexed)) {
            why = CART_PLAY_WHY_SD;
            goto out;
        }
    } else if (!indexed) {
        cart_index_put(&c->info, c->rom, bl);   // a dump from before the index
    }

    // ---- the cartridge's save: the Cart app's Dump Save, into the transfer
    // folder, with no screen (it is part of loading) ----
    if (read_save) {
        jr = cart_run_job(NULL, CART_ACT_BACKUP, &c->info, "", CART_PLAY_STAGE, NULL,
                          c->result, sizeof(c->result), c->note, sizeof(c->note));
        if (jr != CART_JOB_OK) {
            printf("[cart_play] save: %s\n", c->result);
            why = (jr == CART_JOB_SWAPPED) ? CART_PLAY_WHY_SWAP : CART_PLAY_WHY_SAVE;
            goto out;
        }
    }

    // ---- the ROM into PSRAM: sd.h's load, exactly as for an SD pick ----
    if (!load_cart_rom_file(c->rom, true)) { why = CART_PLAY_WHY_SD; goto out; }
    loaded = true;

    // ---- which save this session plays ----
    if (read_save) {
        if (!sd_mount_retry("cart_play")) { why = CART_PLAY_WHY_SD; goto out; }
        if (bl == CART_BL_UNKNOWN) {
            // Once per cartridge -- the ROM is in PSRAM now -- and then the
            // index remembers, so later launches skip reading the save at all.
            bl = cart_play_batteryless(&c->info, rom, c->info.rom_bytes);
            cart_index_put(&c->info, c->rom, bl);
        }
    }
    if (read_save && cart_play_skip_save(bl)) {
        printf("[cart_play] compare: skipped -- batteryless cartridge (found by "
               "scanning the ROM just now): its SRAM keeps nothing, so the card's "
               "save is the save\n");
    } else if (read_save) {
        const uint32_t ram = c->info.ram_bytes;
        const bool mbc2 = (c->info.mbc == ESP_LINK_CART_MBC_MBC2);
        // The game's own save on the card: load_cart_rom_file() cleared any
        // one-off folder, so this is the ROM's own.
        if (build_save_path(c->rom, SAVE_BATTERY, 0, c->sd_sav, sizeof(c->sd_sav)) != 0) {
            why = CART_PLAY_WHY_SD;
            goto out;
        }
        const int same = cart_play_save_same(c->sd_sav, CART_PLAY_STAGE_SAV, ram, mbc2);
        if (c->info.has_rtc) {
            // Never part of the verdict (see cart_play_save_same), but the two
            // clocks side by side are what any clock question starts from.
            if (same >= 0) cart_play_log_clock("card", c->sd_sav, ram);
            cart_play_log_clock("cartridge", CART_PLAY_STAGE_SAV, ram);
        }
        if (same < 0) {
            pick = CART_PICK_CART;          // no save on the card: the cartridge's, unasked
        } else if (same > 0) {
            pick = CART_PICK_SAME;          // in step: nothing to do, nothing to ask
        } else {
            bool off = false;
            const uint32_t tp = to_ms_since_boot(get_absolute_time());
            pick = cart_play_prompt(cart_play_ui(), &c->info, &off);
            t_prompt = to_ms_since_boot(get_absolute_time()) - tp;
            if (pick == CART_PICK_CANCEL) goto out;     // B: back to the picker, quietly
            shutdown_lcd(false, false);     // the SD black again, for the rest of the load
        }
        // What the cartridge holds right now -- the save just read off it -- so a
        // later write-back can tell whether it has anything new to give it.
        have_cart_crc = cart_play_file_crc(CART_PLAY_STAGE_SAV, ram, mbc2, &cart_crc);
        printf("[cart_play] save: %s\n",
               pick == CART_PICK_SAME ? "cartridge and card agree" :
               pick == CART_PICK_CART ? (same < 0 ? "none on the card, taking the cartridge's"
                                                  : "keeping the cartridge's") :
               pick == CART_PICK_SD   ? "keeping the card's, writing it to the cartridge" :
                                        "the cartridge's, on its own");

        switch (pick) {
        case CART_PICK_CART:
#if CART_PLAY_TEST_REPRO_AS_BATTERY
            // Test switch only: a batteryless cartridge's "save" is noise, so
            // keep the card's before it is replaced (see the switch).
            // No copy, no overwrite.
            if (bl == CART_BL_YES && same >= 0) {
                snprintf(c->path, sizeof(c->path), "%s.bak", c->sd_sav);
                if (!cart_play_save_compose(c->path, c->sd_sav, c->sd_sav, ram)) {
                    why = CART_PLAY_WHY_SD;
                    goto out;
                }
                printf("[cart_play] TEST: the card's save is in %s\n", c->path);
            }
#endif
            // Clock and all: registers go with the RAM the game measured them
            // against -- and from here on, our clock is what moves them.
            if (!cart_play_save_compose(c->sd_sav, CART_PLAY_STAGE_SAV,
                                        c->info.has_rtc ? CART_PLAY_STAGE_SAV : NULL, ram)) {
                why = CART_PLAY_WHY_SD;
                goto out;
            }
            break;
        case CART_PICK_SD:
            // "Keep" means the cartridge takes it NOW, with the Cart app's Write
            // Save: the two then agree and the next launch is a quick one. A
            // write that fails does not stop the launch -- the card's save is the
            // one chosen, and every save in the session writes it again.
            if (cart_play_save_compose(CART_PLAY_STAGE_SAV, c->sd_sav,
                                       CART_PLAY_WRITE_RTC ? c->sd_sav : NULL, ram)) {
#if CART_PLAY_WRITE_RTC
                // The card's clock block is as old as the card's save; the
                // cartridge gets it as of now, by our clock.
                cart_play_clock_to_now(CART_PLAY_STAGE_SAV, ram);
#endif
                uint32_t wcrc = 0;
                const bool have_wcrc = cart_play_file_crc(CART_PLAY_STAGE_SAV, ram, mbc2, &wcrc);
                jr = cart_run_job(NULL, CART_ACT_RESTORE, &c->info, CART_PLAY_STAGE, NULL,
                                  NULL, c->result, sizeof(c->result),
                                  c->note, sizeof(c->note));
                if (jr != CART_JOB_OK) {
                    printf("[cart_play] write: %s\n", c->result);
                    // A write that did not finish leaves the cartridge's RAM
                    // unknown: the next write-back must not be skipped.
                    have_cart_crc = false;
                } else if (have_wcrc) {
                    printf("[cart_play] written to the cartridge: crc32=%08lX\n",
                           (unsigned long)wcrc);
                    cart_crc = wcrc;
                }
                sd_mount_retry("cart_play");
            }
            break;
        case CART_PICK_ONE_OFF: {
            // Its own folder, so nothing the session saves lands on the card's
            // playthrough (g_save_dir_override says why the states too).
            snprintf(c->path, sizeof(c->path), "%s", basename_from_path(c->rom));
            char *dot = strrchr(c->path, '.');
            if (dot) *dot = '\0';
            sd_sanitise_name(c->path, c->folder,
                             sizeof(c->folder) - sizeof(CART_PLAY_ONE_OFF_SUFFIX));
            strcat(c->folder, CART_PLAY_ONE_OFF_SUFFIX);
            snprintf(c->path, sizeof(c->path), "GBC/Saves/%s", c->folder);
            f_mkdir(c->path);
            snprintf(c->path, sizeof(c->path), "GBC/Saves/%s/save.sav", c->folder);
            if (!cart_play_save_compose(c->path, CART_PLAY_STAGE_SAV,
                                        c->info.has_rtc ? CART_PLAY_STAGE_SAV : NULL, ram)) {
                why = CART_PLAY_WHY_SD;
                goto out;
            }
            one_off = true;
            break;
        }
        default:
            break;                          // CART_PICK_SAME
        }
        // The clock the session starts from: the one in the save it is about
        // to load, whichever that turned out to be (cart_play_apply_clock).
        if (c->info.has_rtc) {
            have_clock = cart_play_read_clock(one_off ? c->path : c->sd_sav, ram, c->clock);
        }
        // An RTC-only cart (type 0x0F) has no RAM, so with the clock not written
        // back there would be nothing to write -- a lease for nothing.
        write_back = (ram > 0) || CART_PLAY_WRITE_RTC;
    }

    // ---- the session ----
    memset(&s_play, 0, sizeof(s_play));
    s_play.active     = true;
    s_play.one_off    = one_off;
    s_play.write_back = write_back;
    s_play.have_clock = have_clock;
    // A batteryless cartridge forgets whatever it is given, so "it already has
    // this" is never true of one (that only arises under the test switch).
    s_play.retains       = (bl != CART_BL_YES);
    s_play.have_cart_crc = have_cart_crc;
    s_play.cart_crc      = cart_crc;
    s_play.info       = c->info;
    memcpy(s_play.clock, c->clock, sizeof(s_play.clock));
    if (one_off) snprintf(g_save_dir_override, sizeof(g_save_dir_override), "%s", c->folder);
    ok = true;

out:
    if (sd_mount_retry("cart_play-tidy")) {
        if (dumping && c->base[0] &&
            cart_play_new_dump(c->base, ext, taken, c->path, sizeof(c->path))) {
            // A dump that did not finish, or did not prove itself, is not a ROM:
            // left there it would sit in the library as a game that cannot run.
            f_unlink(c->path);
            printf("[cart_play] removed the unfinished dump %s\n", c->path);
        }
        cart_play_stage_clear();            // the transfer folder never outlives this
        f_unmount(sd_get_by_num(0)->pcName);
    }
#if ENABLE_PSRAM && !ROM_FLASH
    if (!ok && loaded) {
        free(rom);                          // staying in the picker: the PSRAM goes back
        rom = NULL;
    }
#else
    (void)loaded;
#endif
    // The ESP goes back to how it was found: the power only, so a Bluetooth
    // job that had it up carries on, and one that had it down stays that way.
    if (!esp_was_on) bt_esp_power_down();

    // The panel. A launch leaves it shut down, as load_cart_rom_file() leaves
    // it for an SD pick -- main.c's first save read brings it back. Staying in
    // the picker puts the picker back up, the way a failed SD load does, and
    // repaints it over whatever this flow left in the frame.
    cart_play_ui_drop();
    if (ok) {
        if (lcd_is_on()) shutdown_lcd(false, false);
    } else {
        lv_obj_invalidate(lv_scr_act());
        if (!lcd_is_on()) start_lcd(false, false);
        lv_refr_now(NULL);
    }

    const uint32_t t_all = to_ms_since_boot(get_absolute_time()) - t0;
    if (t_prompt) {
        printf("[cart_play] %s after %lu ms (%lu on the work, %lu waiting on the prompt)\n",
               ok ? "launching" : "back to the picker", (unsigned long)t_all,
               (unsigned long)(t_all - t_prompt), (unsigned long)t_prompt);
    } else {
        printf("[cart_play] %s after %lu ms\n", ok ? "launching" : "back to the picker",
               (unsigned long)t_all);
    }
    *why_out = why;
    free(c);
    return ok;
}

// ------------------------------------------------------------ the write-back

// Called by write_cart_ram_file() once a save is safely on the card, which is
// where every save path in the firmware ends up. Stages that file -- the game's
// save, or a one-off session's -- and puts it on the cartridge with the Cart
// app's Write Save, whose re-probe refuses (SWAPPED) if the slot no longer holds
// the cartridge the session started from. No screen: the panel is shut down
// here, and the card is left unmounted, as write_cart_ram_file() leaves it.
//
// Low-battery shutdowns write back too, at the user's call: the gauge holds a
// reserve below its 0% ([[project_battery_cutoff_zero]]) and the write is short.
void cart_play_write_back(void) {
    if (!s_play.active || !s_play.write_back) return;
    const uint32_t t0 = to_ms_since_boot(get_absolute_time());
    char *src = (char *)malloc(PATH_MAX_LEN);
    char result[80] = {0}, note[48] = {0};
    cart_job_result_t jr = CART_JOB_FAIL;
    uint32_t wcrc = 0;
    bool have_wcrc = false;
    if (!src) return;

    const bool mbc2 = (s_play.info.mbc == ESP_LINK_CART_MBC_MBC2);
    bool skipped = false;
    if (sd_mount_retry("cart_play-save")) {
        // The file this session saves to: build_save_path() applies the one-off
        // folder when there is one.
        uint32_t now_crc = 0;
        const bool have_src =
            build_save_path_from_flash(SAVE_BATTERY, src, PATH_MAX_LEN, -1) == 0;
        // RAM to compare, too: a clock-only cart (type 0x0F) has none, and its
        // clock -- the one thing it has to write -- must not be skipped as
        // "unchanged" on the strength of an empty CRC.
        if (have_src && s_play.retains && s_play.have_cart_crc &&
            s_play.info.ram_bytes > 0 &&
            cart_play_file_crc(src, s_play.info.ram_bytes, mbc2, &now_crc) &&
            now_crc == s_play.cart_crc) {
            // NOTHING NEW FOR THE CARTRIDGE: the save is byte for byte what it
            // already holds -- typical of a switch-off or a sleep straight after
            // an in-game save, which is what made those feel slow. The clock is
            // not written on its own either: it goes with the RAM whose offsets
            // it matches, every time there IS a new save.
            skipped = true;
        } else if (have_src) {
            f_mkdir(CART_PLAY_STAGE_DIR);
            if (cart_play_save_compose(CART_PLAY_STAGE_SAV, src,
                                       CART_PLAY_WRITE_RTC ? src : NULL,
                                       s_play.info.ram_bytes)) {
                have_wcrc = cart_play_file_crc(CART_PLAY_STAGE_SAV, s_play.info.ram_bytes,
                                               s_play.info.mbc == ESP_LINK_CART_MBC_MBC2,
                                               &wcrc);
                const bool esp_was_on = bt_esp_is_powered();
                bt_esp_power_up_link_blocking();
                jr = cart_run_job(NULL, CART_ACT_RESTORE, &s_play.info, CART_PLAY_STAGE,
                                  NULL, NULL, result, sizeof(result), note, sizeof(note));
                if (!esp_was_on) bt_esp_power_down();
                sd_mount_retry("cart_play-save");
                // What the cartridge holds now: this, if it took it; unknown if
                // a write started and did not finish.
                if (jr == CART_JOB_OK) {
                    s_play.have_cart_crc = have_wcrc;
                    s_play.cart_crc      = wcrc;
                } else if (jr == CART_JOB_FAIL) {
                    s_play.have_cart_crc = false;
                }
            }
            cart_play_stage_clear();
        }
        f_unmount(sd_get_by_num(0)->pcName);
    }
    free(src);
    if (skipped) {
        printf("[cart_play] save unchanged since the cartridge got it (crc32=%08lX) "
               "-- nothing to write (%lu ms)\n", (unsigned long)s_play.cart_crc,
               (unsigned long)(to_ms_since_boot(get_absolute_time()) - t0));
        return;
    }
    printf("[cart_play] save %s the cartridge%s (%lu ms)\n",
           jr == CART_JOB_OK ? "written to" : "NOT written to",
           jr == CART_JOB_SWAPPED ? " -- it is not the one this game came from" : "",
           (unsigned long)(to_ms_since_boot(get_absolute_time()) - t0));
    if (jr == CART_JOB_OK && have_wcrc) {
        printf("[cart_play]   written to the cartridge: crc32=%08lX\n", (unsigned long)wcrc);
    }
    if (jr == CART_JOB_FAIL && result[0]) printf("[cart_play]   %s\n", result);
}

#endif /* ENABLE_CART_PORT */
#endif /* CART_APP_H */

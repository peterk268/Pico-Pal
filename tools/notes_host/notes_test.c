// Notes app host tests: notes_model.h + notes_fs.h (docs/notes-app.md §8).
// Built and run by tools/notes_host/run_tests.sh. Exit status 1 on any failure.

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "notes_fs.h"

void ram_disk_reset(void);
extern DWORD g_host_fattime;

static int s_checks, s_fails;

#define CHECK(cond) do { s_checks++; if (!(cond)) { s_fails++; \
    printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)
#define CHECK_STR(a, b) do { const char *a_ = (a), *b_ = (b); s_checks++; \
    if (!a_ || !b_ || strcmp(a_, b_)) { s_fails++; \
    printf("  FAIL %s:%d: \"%s\" != \"%s\"\n", __FILE__, __LINE__, a_ ? a_ : "(null)", b_ ? b_ : "(null)"); } } while (0)

static void section(const char *name) { printf("== %s\n", name); }

// ------------------------------------------------------------------ utils ---

static uint32_t utf8_decode(const char **p) {
    const uint8_t *s = (const uint8_t *)*p;
    uint32_t cp;
    int n;
    if (s[0] < 0x80) { cp = s[0]; n = 1; }
    else if (s[0] >= 0xF0) { cp = s[0] & 7; n = 4; }
    else if (s[0] >= 0xE0) { cp = s[0] & 15; n = 3; }
    else { cp = s[0] & 31; n = 2; }
    for (int i = 1; i < n; i++) cp = (cp << 6) | (s[i] & 63);
    *p += n;
    return cp;
}

// Type a string into the doc: '\n' is the ⏎ key, everything else a key press.
static void type(note_doc_t *d, const char *s) {
    while (*s) {
        if (*s == '\n') { note_apply(d, NOTE_OP_NEWLINE, 0); s++; continue; }
        note_apply(d, NOTE_OP_INSERT, utf8_decode(&s));
    }
}

static char *ser(const note_doc_t *d) {
    uint32_t n = 0;
    char *b = note_doc_serialize(d, &n);
    char *z = (char *)malloc(n + 1);
    memcpy(z, b, n);
    z[n] = '\0';
    free(b);
    return z;
}

static uint32_t doc_bytes_actual(const note_doc_t *d) {
    uint32_t t = 0;
    for (uint32_t i = 0; i < d->n; i++) t += d->ln[i].len + 1;
    return t;
}

static bool utf8_valid(const char *s, uint32_t len) {
    for (uint32_t i = 0; i < len;) {
        uint8_t c = (uint8_t)s[i];
        uint32_t n = c < 0x80 ? 1 : c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC0 ? 2 : 0;
        if (!n || i + n > len) return false;
        for (uint32_t k = 1; k < n; k++) if (!nm_is_cont((uint8_t)s[i + k])) return false;
        i += n;
    }
    return true;
}

static bool doc_invariants(const note_doc_t *d) {
    if (d->n <= note_body0(d) || d->cur >= d->n) return false;
    if (d->bytes != doc_bytes_actual(d)) return false;
    const note_line_t *l = &d->ln[d->cur];
    if (d->caret > l->len || (d->caret < l->len && nm_is_cont((uint8_t)l->s[d->caret]))) return false;
    for (uint32_t i = 0; i < d->n; i++) {
        if (d->ln[i].s[d->ln[i].len] != '\0') return false;
        if (!utf8_valid(d->ln[i].s, d->ln[i].len)) return false;
        if (memchr(d->ln[i].s, '\n', d->ln[i].len)) return false;
    }
    return true;
}

static notes_date_t D(int y, int m, int d) { notes_date_t r = { (uint16_t)y, (uint8_t)m, (uint8_t)d }; return r; }

static char *fmt_date(notes_date_t d) {
    static char buf[64];
    notes_date_format(d, buf, sizeof(buf));
    return buf;
}

// ---- files ----

static void put_file(const char *path, const char *data) {
    FIL f;
    UINT bw = 0;
    if (f_open(&f, path, FA_CREATE_ALWAYS | FA_WRITE) != FR_OK) { printf("  put_file %s failed\n", path); s_fails++; return; }
    f_write(&f, data, (UINT)strlen(data), &bw);
    f_close(&f);
}

static char *get_file(const char *path) {
    FIL f;
    if (f_open(&f, path, FA_READ) != FR_OK) return NULL;
    UINT n = (UINT)f_size(&f), br = 0;
    char *b = (char *)malloc(n + 1);
    f_read(&f, b, n, &br);
    b[br] = '\0';
    f_close(&f);
    return b;
}

static bool exists(const char *path) { FILINFO fi; return f_stat(path, &fi) == FR_OK; }

static bool exact_name(const char *dir, const char *name) {   // case-exact presence
    DIR dj;
    FILINFO fi;
    bool found = false;
    if (f_opendir(&dj, dir) != FR_OK) return false;
    while (f_readdir(&dj, &fi) == FR_OK && fi.fname[0]) if (!strcmp(fi.fname, name)) found = true;
    f_closedir(&dj);
    return found;
}

static bool check_get(const char *path, const char *want) {
    char *g = get_file(path);
    bool ok = g && !strcmp(g, want);
    if (!ok) printf("    %s: got \"%s\"\n", path, g ? g : "(missing)");
    free(g);
    return ok;
}

// A note on disk: make a doc, type into it, save it.
static bool save_new(const char *dir, const char *text, notes_date_t date, char *out) {
    note_doc_t d;
    note_doc_new(&d, date);
    type(&d, text);
    bool ok = notes_fs_save(dir, NULL, &d, out, FF_MAX_LFN + 1);
    note_doc_free(&d);
    return ok;
}

static void fresh_volume(FATFS *fs) {
    ram_disk_reset();
    static BYTE work[FF_MAX_SS * 4];
    MKFS_PARM opt = { FM_FAT | FM_SFD, 0, 0, 0, 0 };
    if (f_mkfs("", &opt, work, sizeof(work)) != FR_OK) { printf("mkfs failed\n"); exit(2); }
    if (f_mount(fs, "", 1) != FR_OK) { printf("mount failed\n"); exit(2); }
    CHECK(notes_fs_mkdirs(NOTES_ROOT));
}

// Every note under `dir`, recursively: count + a sum of content hashes, to
// prove a sequence of moves lost and duplicated nothing.
static void walk_notes(const char *dir, uint32_t *count, uint64_t *hsum) {
    DIR dj;
    FILINFO fi;
    if (f_opendir(&dj, dir) != FR_OK) return;
    while (f_readdir(&dj, &fi) == FR_OK && fi.fname[0]) {
        char p[NOTES_PATH_MAX];
        snprintf(p, sizeof(p), "%s/%s", dir, fi.fname);
        if (fi.fattrib & AM_DIR) { walk_notes(p, count, hsum); continue; }
        if (!notes_is_txt_name(fi.fname)) continue;
        char *c = get_file(p);
        uint64_t h = 1469598103934665603ull;
        for (const char *q = c; q && *q; q++) h = (h ^ (uint8_t)*q) * 1099511628211ull;
        free(c);
        (*count)++;
        *hsum += h;
    }
    f_closedir(&dj);
}

// ================================================================== model ===

static void test_dates(void) {
    section("dates");
    CHECK(notes_weekday(2026, 11, 29) == 0);
    CHECK(notes_weekday(2026, 11, 28) == 6);
    CHECK(notes_weekday(2026, 12, 1) == 2);
    CHECK(notes_weekday(2000, 1, 1) == 6);
    CHECK(notes_weekday(2024, 2, 29) == 4);
    CHECK(notes_weekday(2099, 12, 31) == 4);
    const char *ords[] = { "", "st", "nd", "rd", "th", "th", "th", "th", "th", "th", "th",
                           "th", "th", "th", "th", "th", "th", "th", "th", "th", "th",
                           "st", "nd", "rd", "th", "th", "th", "th", "th", "th", "th", "st" };
    for (int i = 1; i <= 31; i++) CHECK_STR(notes_ordinal(i), ords[i]);

    CHECK_STR(fmt_date(D(2026, 11, 29)), "@Sun Nov 29th 2026");
    CHECK_STR(fmt_date(D(2026, 12, 1)), "@Tue Dec 1st 2026");
    CHECK_STR(fmt_date(D(2026, 11, 22)), "@Sun Nov 22nd 2026");
    CHECK_STR(fmt_date(D(2026, 10, 23)), "@Fri Oct 23rd 2026");
    CHECK_STR(fmt_date(D(2026, 8, 11)), "@Tue Aug 11th 2026");
    char tmp[32];
    CHECK(notes_date_format(D(2026, 2, 29), tmp, sizeof(tmp)) < 0);
    CHECK(notes_date_format(D(1999, 12, 31), tmp, sizeof(tmp)) < 0);

    // Every day the RTC can hold round-trips.
    int bad = 0;
    for (int y = NOTES_YEAR_MIN; y <= NOTES_YEAR_MAX; y++)
        for (int m = 1; m <= 12; m++)
            for (int d = 1; d <= notes_days_in_month(y, m); d++) {
                char b[32];
                notes_date_t r;
                int n = notes_date_format(D(y, m, d), b, sizeof(b));
                if (n < 0 || !notes_date_parse(b, (size_t)n, &r) || r.year != y || r.mon != m || r.mday != d) bad++;
            }
    CHECK(bad == 0);

    notes_date_t r;
#define PARSE_OK(s, y, m, d) do { CHECK(notes_date_parse(s, strlen(s), &r) && r.year == (y) && r.mon == (m) && r.mday == (d)); } while (0)
#define PARSE_NO(s) CHECK(!notes_date_parse(s, strlen(s), &r))
    PARSE_OK("@sun nov 29TH 2026\r", 2026, 11, 29);
    PARSE_OK("@Sun  Nov  29  2026  ", 2026, 11, 29);
    PARSE_OK("@Mon Nov 29th 2026", 2026, 11, 29);      // wrong weekday: parses, format fixes it
    PARSE_OK("@Sun Nov 1st 2026", 2026, 11, 1);
    PARSE_NO("Sun Nov 29th 2026");
    PARSE_NO("@Sun Nov 29th 26");
    PARSE_NO("@Sun Nov 31st 2026");
    PARSE_NO("@Xyz Nov 29th 2026");
    PARSE_NO("@Sun Nov 29th 2026 extra");
    PARSE_NO("@Sun Nov 29th 1999");
    PARSE_NO("@Sun Nov 29th2026");
    PARSE_NO("@SunNov 29th 2026");
    PARSE_NO("");
    PARSE_NO("@");
    PARSE_NO("@Sun Nov 123 2026");

    notes_date_t f = notes_date_from_fat((uint16_t)(((2026 - 1980) << 9) | (11 << 5) | 29));
    CHECK(f.year == 2026 && f.mon == 11 && f.mday == 29);
    CHECK(notes_date_key(D(2026, 11, 29)) == 20261129u);
    CHECK(notes_date_key(D(2026, 2, 30)) == 0);

    notes_date_t s = D(2026, 1, 31);
    notes_date_step(&s, 0, +1); CHECK(s.mon == 2 && s.mday == 28);
    s = D(2028, 2, 29);
    notes_date_step(&s, 2, +1); CHECK(s.year == 2029 && s.mday == 28);
    s = D(2026, 12, 5);
    notes_date_step(&s, 0, +1); CHECK(s.mon == 1 && s.year == 2026);
    s = D(2026, 1, 1);
    notes_date_step(&s, 1, -1); CHECK(s.mday == 31 && s.mon == 1);
    s = D(2026, 1, 31);
    notes_date_step(&s, 1, +1); CHECK(s.mday == 1);
    s = D(2099, 6, 1);
    notes_date_step(&s, 2, +1); CHECK(s.year == 2000);
    notes_date_step(&s, 2, -1); CHECK(s.year == 2099);
    s = D(2026, 3, 1);
    notes_date_step(&s, 0, -1); CHECK(s.mon == 2);
}

static void test_names(void) {
    section("filenames");
    char o[NOTES_STEM_MAX + 2];
#define SAN(in, want) do { notes_sanitize_stem(in, strlen(in), o); CHECK_STR(o, want); } while (0)
    SAN("Groceries", "Groceries");
    SAN("Meeting: Q3?", "Meeting Q3");
    SAN("  ..hidden. ", "hidden");
    SAN("", "Untitled");
    SAN("   ", "Untitled");
    SAN("?:*", "Untitled");
    SAN("a/b\\c", "abc");
    SAN("two   spaces\there", "two spaces here");
    SAN("ends with dots...", "ends with dots");
    SAN("CON", "CON_");
    SAN("lpt1", "lpt1_");
    SAN("com", "com");
    SAN("ctl\x01" "char", "ctlchar");
    SAN("first line\nsecond", "first line");
    SAN("caf\xC3\xA9", "caf\xC3\xA9");
    SAN("bad \x80 byte", "bad byte");
    // 64-byte cap lands on a code-point boundary: 63 'a' + "é" (2 bytes) -> 63 'a'.
    char big[80];
    memset(big, 'a', 63);
    memcpy(big + 63, "\xC3\xA9xyz", 6);
    notes_sanitize_stem(big, strlen(big), o);
    CHECK(strlen(o) == 63 && o[62] == 'a');
    memset(big, 'b', 70);
    big[70] = '\0';
    notes_sanitize_stem(big, strlen(big), o);
    CHECK(strlen(o) == NOTES_STEM_MAX);

    CHECK(notes_is_txt_name("a.txt") && notes_is_txt_name("A.TXT") && !notes_is_txt_name(".txt") &&
          !notes_is_txt_name("a.md") && !notes_is_txt_name("a.txt.part"));
}

static const char *s_taken[8];
static bool fake_exists(const char *dir, const char *name, void *ctx) {
    (void)dir; (void)ctx;
    for (int i = 0; i < 8 && s_taken[i]; i++) if (!nm_casecmp(s_taken[i], name)) return true;
    return false;
}

static void test_unique(void) {
    section("unique names");
    char o[300];
    memset(s_taken, 0, sizeof(s_taken));
    CHECK(notes_unique_name("/n", "Groceries", ".txt", NULL, fake_exists, NULL, o, sizeof(o)));
    CHECK_STR(o, "Groceries.txt");
    s_taken[0] = "groceries.txt";
    CHECK(notes_unique_name("/n", "Groceries", ".txt", NULL, fake_exists, NULL, o, sizeof(o)));
    CHECK_STR(o, "Groceries (2).txt");
    s_taken[1] = "Groceries (2).txt";
    CHECK(notes_unique_name("/n", "Groceries", ".txt", NULL, fake_exists, NULL, o, sizeof(o)));
    CHECK_STR(o, "Groceries (3).txt");
    // Re-saving under the same title keeps the note's own name (and new case).
    CHECK(notes_unique_name("/n", "Groceries", ".txt", "groceries.txt", fake_exists, NULL, o, sizeof(o)));
    CHECK_STR(o, "Groceries.txt");
    CHECK(notes_unique_name("/n", "Life", "", NULL, fake_exists, NULL, o, sizeof(o)));
    CHECK_STR(o, "Life");
    CHECK(!notes_unique_name("/n", "Life", "", NULL, fake_exists, NULL, o, 4));
}

static void test_doc_basics(void) {
    section("note: new / load / save format");
    note_doc_t d;
    CHECK(note_doc_new(&d, D(2026, 11, 29)));
    CHECK(d.n == 3 && d.has_date && d.cur == 0 && d.caret == 0 && !d.dirty && note_doc_is_blank(&d));
    CHECK_STR(d.ln[1].s, "@Sun Nov 29th 2026");
    CHECK(doc_invariants(&d));
    char *s = ser(&d);
    CHECK_STR(s, "\n@Sun Nov 29th 2026\n");
    free(s);
    type(&d, "Groceries\nMilk, eggs, bread\nCoffee");
    CHECK(d.dirty && !note_doc_is_blank(&d));
    s = ser(&d);
    CHECK_STR(s, "Groceries\n@Sun Nov 29th 2026\nMilk, eggs, bread\nCoffee\n");
    free(s);
    note_doc_free(&d);

#define LOAD(txt) note_doc_load(&d, txt, (uint32_t)strlen(txt))
    CHECK(LOAD("Title\r\n@Sun Nov 29th 2026\r\nbody\r\n"));
    CHECK(d.has_date && d.n == 3 && !d.dirty && d.cur == 0 && d.caret == 5);
    CHECK_STR(d.ln[2].s, "body");
    s = ser(&d);
    CHECK_STR(s, "Title\n@Sun Nov 29th 2026\nbody\n");
    free(s);
    note_doc_free(&d);

    CHECK(LOAD("\xEF\xBB\xBFTitle\n@mon nov 29 2026\nbody"));   // BOM, odd date spelling
    CHECK_STR(d.ln[0].s, "Title");
    CHECK_STR(d.ln[1].s, "@Sun Nov 29th 2026");                  // canonical, weekday fixed
    CHECK(!d.dirty);
    note_doc_free(&d);

    CHECK(LOAD("Shopping list\nno date here\n"));
    CHECK(!d.has_date && d.n == 2 && note_body0(&d) == 1);
    note_doc_free(&d);

    CHECK(LOAD("Only a title"));
    CHECK(d.n == 2 && !d.has_date);                          // a body line is added to type into
    s = ser(&d);
    CHECK_STR(s, "Only a title\n");                          // ...and trimmed again on save
    free(s);
    note_doc_free(&d);

    CHECK(LOAD(""));
    CHECK(d.n == 2 && doc_invariants(&d));
    note_doc_free(&d);

    CHECK(LOAD("T\n@Sun Nov 29th 2026"));
    CHECK(d.has_date && d.n == 3);
    s = ser(&d);
    CHECK_STR(s, "T\n@Sun Nov 29th 2026\n");
    free(s);
    note_doc_free(&d);

    CHECK(LOAD("T\n@Sun Nov 29th 2026\na\n\nb\n\n\n"));     // inner blank kept, trailing dropped
    s = ser(&d);
    CHECK_STR(s, "T\n@Sun Nov 29th 2026\na\n\nb\n");
    free(s);
    note_doc_free(&d);

    // A serialised note loads back to the same text.
    const char *rt = "Journal\n@Tue Oct 27th 2026\nTrying to sleep at 9:23\n\nThought of this.\n";
    CHECK(LOAD(rt));
    s = ser(&d);
    CHECK_STR(s, rt);
    free(s);
    note_doc_free(&d);
}

static void test_doc_ops(void) {
    section("note: edit ops");
    note_doc_t d;
    note_doc_new(&d, D(2026, 11, 29));

    // ⏎ on the title goes to the (empty) first body line, not a new line.
    type(&d, "Groceries");
    CHECK(note_apply(&d, NOTE_OP_NEWLINE, 0));
    CHECK(d.cur == 2 && d.caret == 0 && d.n == 3);
    type(&d, "Milk");
    CHECK(note_doc_set_line(&d, 0));
    // ⏎ on the title with body text below inserts a blank line above it.
    CHECK(note_apply(&d, NOTE_OP_NEWLINE, 0));
    CHECK(d.cur == 2 && d.n == 4 && d.ln[2].len == 0);
    CHECK_STR(d.ln[3].s, "Milk");
    CHECK(doc_invariants(&d));

    // Backspace on that empty first body line removes it (more lines below).
    CHECK(note_apply(&d, NOTE_OP_BACKSPACE, 0));
    CHECK(d.n == 3 && d.cur == 2);
    CHECK_STR(d.ln[2].s, "Milk");
    // At the start of the first body line with text: nothing (never into the date).
    CHECK(!note_apply(&d, NOTE_OP_BACKSPACE, 0));

    // Split and join.
    CHECK(note_doc_set_line(&d, 2));
    type(&d, " and eggs");
    for (int i = 0; i < 9; i++) note_apply(&d, NOTE_OP_LEFT, 0);
    CHECK(d.caret == 4);
    CHECK(note_apply(&d, NOTE_OP_NEWLINE, 0));
    CHECK(d.n == 4 && d.cur == 3 && d.caret == 0);
    CHECK_STR(d.ln[2].s, "Milk");
    CHECK_STR(d.ln[3].s, " and eggs");
    CHECK(note_apply(&d, NOTE_OP_BACKSPACE, 0));
    CHECK(d.n == 3 && d.cur == 2 && d.caret == 4);
    CHECK_STR(d.ln[2].s, "Milk and eggs");
    CHECK(doc_invariants(&d));

    // UTF-8: the caret and backspace step whole code points.
    CHECK(note_doc_set_line(&d, 2));
    type(&d, " caf\xC3\xA9 \xF0\x9F\x98\x80");
    CHECK(note_apply(&d, NOTE_OP_LEFT, 0) && d.caret == d.ln[2].len - 4);
    CHECK(note_apply(&d, NOTE_OP_LEFT, 0) && d.caret == d.ln[2].len - 5);
    CHECK(note_apply(&d, NOTE_OP_LEFT, 0) && d.caret == d.ln[2].len - 7);
    CHECK(note_apply(&d, NOTE_OP_RIGHT, 0) && d.caret == d.ln[2].len - 5);
    CHECK(note_apply(&d, NOTE_OP_BACKSPACE, 0));        // drops "é" (2 bytes)
    CHECK_STR(d.ln[2].s, "Milk and eggs caf \xF0\x9F\x98\x80");
    CHECK(doc_invariants(&d));
    CHECK(!note_apply(&d, NOTE_OP_INSERT, '\n') && !note_apply(&d, NOTE_OP_INSERT, 0x7F) &&
          !note_apply(&d, NOTE_OP_INSERT, 0xD800));

    // ↑ / ↓ skip the date line; ↓ on the last line adds one, but never a second blank.
    CHECK(note_doc_set_line(&d, 2));
    CHECK(note_apply(&d, NOTE_OP_UP, 0) && d.cur == 0 && d.caret == d.ln[0].len);
    CHECK(!note_apply(&d, NOTE_OP_UP, 0));
    CHECK(note_apply(&d, NOTE_OP_DOWN, 0) && d.cur == 2);
    bool was_dirty = d.dirty;
    d.dirty = false;
    CHECK(note_apply(&d, NOTE_OP_DOWN, 0) && d.cur == 3 && d.n == 4 && d.ln[3].len == 0);
    CHECK(!d.dirty);                                     // a trailing blank isn't a change
    CHECK(!note_apply(&d, NOTE_OP_DOWN, 0) && d.n == 4);
    d.dirty = was_dirty;

    // The date line: not typed into; set_line refuses it; set_date rewrites it.
    CHECK(!note_doc_set_line(&d, 1));
    d.cur = 1; d.caret = 0;
    CHECK(!note_apply(&d, NOTE_OP_INSERT, 'x') && !note_apply(&d, NOTE_OP_BACKSPACE, 0) &&
          !note_apply(&d, NOTE_OP_NEWLINE, 0));
    d.cur = 0;
    d.dirty = false;
    CHECK(note_doc_set_date(&d, D(2026, 11, 29)) && !d.dirty);   // unchanged: not dirty
    CHECK(note_doc_set_date(&d, D(2026, 12, 25)) && d.dirty);
    CHECK_STR(d.ln[1].s, "@Fri Dec 25th 2026");
    CHECK(!note_doc_set_date(&d, D(2026, 2, 30)));
    CHECK(doc_invariants(&d));
    note_doc_free(&d);

    // A file with no date line: the body starts on line 1, nothing joins the title.
    CHECK(note_doc_load(&d, "Title\nfirst\nsecond", 18));
    CHECK(note_doc_set_line(&d, 1));
    d.caret = 0;
    CHECK(!note_apply(&d, NOTE_OP_BACKSPACE, 0));
    CHECK(note_apply(&d, NOTE_OP_UP, 0) && d.cur == 0);
    CHECK(note_apply(&d, NOTE_OP_DOWN, 0) && d.cur == 1);
    note_doc_free(&d);

    // The size cap holds.
    note_doc_new(&d, D(2026, 11, 29));
    note_apply(&d, NOTE_OP_NEWLINE, 0);
    uint32_t typed = 0;
    while (note_apply(&d, NOTE_OP_INSERT, 'x')) typed++;
    CHECK(typed == NOTES_MAX_BYTES - 21);               // date line 18 + 3 newlines
    CHECK(d.bytes == NOTES_MAX_BYTES && doc_invariants(&d));
    CHECK(!note_apply(&d, NOTE_OP_NEWLINE, 0) && !note_apply(&d, NOTE_OP_INSERT, 0xE9));
    uint32_t len = 0;
    char *b = note_doc_serialize(&d, &len);
    CHECK(len == NOTES_MAX_BYTES);
    free(b);
    note_doc_free(&d);
}

// Random keys at random spots; the invariants must hold after every op.
static void test_doc_fuzz(void) {
    section("note: fuzz (200k random ops)");
    srand(12345);
    static const uint32_t cps[] = { 'a', 'Z', ' ', '.', '!', 0xE9, 0x20AC, 0x1F600, 0x3042 };
    int bad = 0;
    for (int round = 0; round < 50 && !bad; round++) {
        note_doc_t d;
        note_doc_new(&d, D(2026, 11, 29));
        for (int i = 0; i < 4000; i++) {
            int r = rand() % 100;
            if (r < 55) note_apply(&d, NOTE_OP_INSERT, cps[rand() % 9]);
            else if (r < 67) note_apply(&d, NOTE_OP_BACKSPACE, 0);
            else if (r < 74) note_apply(&d, NOTE_OP_NEWLINE, 0);
            else if (r < 80) note_apply(&d, NOTE_OP_LEFT, 0);
            else if (r < 86) note_apply(&d, NOTE_OP_RIGHT, 0);
            else if (r < 91) note_apply(&d, NOTE_OP_UP, 0);
            else if (r < 96) note_apply(&d, NOTE_OP_DOWN, 0);
            else note_doc_set_line(&d, (uint32_t)rand() % d.n);
            if (!doc_invariants(&d)) { bad = 1; printf("  invariant broken at round %d op %d\n", round, i); break; }
        }
        // And whatever it typed survives a save + load.
        uint32_t len = 0;
        char *b = note_doc_serialize(&d, &len);
        note_doc_t e;
        if (!note_doc_load(&e, b, len)) bad = 1;
        else {
            uint32_t len2 = 0;
            char *b2 = note_doc_serialize(&e, &len2);
            if (len != len2 || memcmp(b, b2, len)) { bad = 1; printf("  round trip differs, round %d\n", round); }
            free(b2);
            note_doc_free(&e);
        }
        free(b);
        note_doc_free(&d);
    }
    CHECK(!bad);
}

static void test_keyboard_rules(void) {
    section("auto-capitals + shift layer");
    note_doc_t d;
    note_doc_new(&d, D(2026, 11, 29));
    CHECK(note_autocap_here(&d));                       // start of the title
    type(&d, "Hi");
    CHECK(!note_autocap_here(&d));
    note_apply(&d, NOTE_OP_NEWLINE, 0);
    CHECK(note_autocap_here(&d));                       // start of a line
    type(&d, "Done.");
    CHECK(!note_autocap_here(&d));                      // no space yet
    type(&d, " ");
    CHECK(note_autocap_here(&d));
    type(&d, "Really? ");
    CHECK(note_autocap_here(&d));
    type(&d, "Yes! ");
    CHECK(note_autocap_here(&d));
    type(&d, "ok, ");
    CHECK(!note_autocap_here(&d));
    d.cur = 1;
    CHECK(!note_autocap_here(&d));                      // the date line
    note_doc_free(&d);

    const char *in = "abcz1234567890,.-:!?", *want = "ABCZ!@#$%^&*()'\"/;!?";
    for (int i = 0; in[i]; i++) CHECK(notes_kb_shift((uint32_t)(unsigned char)in[i]) == (uint32_t)(unsigned char)want[i]);
}

static void test_list_sort(void) {
    section("picker list + sort");
    notes_list_t l;
    memset(&l, 0, sizeof(l));
    notes_list_add(&l, NOTES_KIND_NOTE, "b.txt", "banana", 6, 20261101, 0, NOTES_F_HAS_AT);
    notes_list_add(&l, NOTES_KIND_ARCHIVE, "Archive", "Archive", 7, 20260101, 3, 0);
    notes_list_add(&l, NOTES_KIND_NOTE, "a.txt", "Apple", 5, 20261129, 0, NOTES_F_HAS_AT);
    notes_list_add(&l, NOTES_KIND_FOLDER, "Work", "Work", 4, 20250101, 1, 0);
    notes_list_add(&l, NOTES_KIND_NOTE, "c.txt", "cherry", 6, 20261129, 0, NOTES_F_HAS_AT);
    notes_list_add(&l, NOTES_KIND_FOLDER, "life", "life", 4, 20270101, 2, 0);
    notes_list_sort(&l, false);
    const char *by_date[] = { "life", "Work", "a.txt", "c.txt", "b.txt", "Archive" };
    for (int i = 0; i < 6; i++) CHECK_STR(notes_list_name(&l, (uint32_t)i), by_date[i]);
    notes_list_sort(&l, true);
    const char *by_name[] = { "life", "Work", "a.txt", "b.txt", "c.txt", "Archive" };
    for (int i = 0; i < 6; i++) CHECK_STR(notes_list_name(&l, (uint32_t)i), by_name[i]);
    CHECK(notes_list_find(&l, "C.TXT") == 4 && notes_list_find(&l, "nope") == -1);
    CHECK_STR(notes_list_title(&l, 3), "banana");
    notes_list_free(&l);

    char title[8];
    notes_date_t dt;
    bool has;
    size_t tl = notes_head_parse("\xEF\xBB\xBFHello there\r\n@Sun Nov 29th 2026\r\nx", 39, title, sizeof(title), &dt, &has);
    CHECK(tl == 7 && !strcmp(title, "Hello t") && has && dt.mday == 29);
    tl = notes_head_parse("caf\xC3\xA9s!", 8, title, 5, &dt, &has);    // cut before the 2-byte é
    CHECK(tl == 3 && !strcmp(title, "caf") && !has);
}

// ===================================================================== fs ===

static void test_fs_save(void) {
    section("fs: save / rename-by-title / collisions");
    FATFS fs;
    fresh_volume(&fs);
    char name[FF_MAX_LFN + 1], name2[FF_MAX_LFN + 1];
    notes_list_t l;

    CHECK(notes_fs_list(NOTES_ROOT, &l) && l.n == 0);
    notes_list_free(&l);

    CHECK(save_new(NOTES_ROOT, "Groceries\nMilk", D(2026, 11, 29), name));
    CHECK_STR(name, "Groceries.txt");
    CHECK(check_get("/notes/Groceries.txt", "Groceries\n@Sun Nov 29th 2026\nMilk\n"));

    CHECK(save_new(NOTES_ROOT, "Groceries\nEggs", D(2026, 11, 30), name2));
    CHECK_STR(name2, "Groceries (2).txt");

    CHECK(notes_fs_list(NOTES_ROOT, &l) && l.n == 2);
    notes_list_sort(&l, false);
    CHECK_STR(notes_list_name(&l, 0), "Groceries (2).txt");       // newer first
    CHECK_STR(notes_list_title(&l, 0), "Groceries");
    CHECK(l.e[0].date_key == 20261130 && (l.e[0].flags & NOTES_F_HAS_AT));
    notes_list_free(&l);

    // Re-save with a new title: renamed, old file gone, no leftovers.
    char *buf;
    uint32_t len;
    CHECK(notes_fs_read(NOTES_ROOT, "Groceries.txt", &buf, &len) == NOTES_READ_OK);
    note_doc_t d;
    CHECK(note_doc_load(&d, buf, len));
    free(buf);
    note_doc_set_line(&d, 0);
    for (int i = 0; i < 9; i++) note_apply(&d, NOTE_OP_BACKSPACE, 0);
    type(&d, "Shopping");
    CHECK(notes_fs_save(NOTES_ROOT, "Groceries.txt", &d, name, sizeof(name)));
    CHECK_STR(name, "Shopping.txt");
    CHECK(!exists("/notes/Groceries.txt") && exists("/notes/Shopping.txt"));
    CHECK(!exists("/notes/Shopping.txt.part") && !exists("/notes/Shopping.txt.done"));

    // Same title again: keeps its name. Case-only change: the file follows.
    CHECK(notes_fs_save(NOTES_ROOT, "Shopping.txt", &d, name, sizeof(name)));
    CHECK_STR(name, "Shopping.txt");
    note_doc_set_line(&d, 0);
    for (int i = 0; i < 8; i++) note_apply(&d, NOTE_OP_LEFT, 0);
    note_apply(&d, NOTE_OP_RIGHT, 0);
    note_apply(&d, NOTE_OP_BACKSPACE, 0);
    note_apply(&d, NOTE_OP_INSERT, 's');
    CHECK(notes_fs_save(NOTES_ROOT, "Shopping.txt", &d, name, sizeof(name)));
    CHECK_STR(name, "shopping.txt");
    CHECK(exact_name(NOTES_ROOT, "shopping.txt") && !exact_name(NOTES_ROOT, "Shopping.txt"));
    note_doc_free(&d);

    // Sanitised name, untouched title.
    CHECK(save_new(NOTES_ROOT, "Meeting: Q3?\nagenda", D(2026, 11, 29), name));
    CHECK_STR(name, "Meeting Q3.txt");
    CHECK(check_get("/notes/Meeting Q3.txt", "Meeting: Q3?\n@Sun Nov 29th 2026\nagenda\n"));

    // An empty title saves as Untitled and lists under that name.
    CHECK(save_new(NOTES_ROOT, "\nbody only", D(2026, 11, 29), name));
    CHECK_STR(name, "Untitled.txt");
    CHECK(notes_fs_list(NOTES_ROOT, &l));
    int32_t u = notes_list_find(&l, "Untitled.txt");
    CHECK(u >= 0 && !strcmp(notes_list_title(&l, (uint32_t)u), "Untitled"));
    notes_list_free(&l);

    f_unmount("");
}

static void test_fs_recovery(void) {
    section("fs: crash recovery");
    FATFS fs;
    fresh_volume(&fs);
    notes_list_t l;
    put_file("/notes/X.txt.part", "half a no");                   // crashed mid-write
    put_file("/notes/Y.txt", "old\n");                             // crashed after step 2
    put_file("/notes/Y.txt.done", "new\n");
    put_file("/notes/Z.txt.done", "z\n");                          // crashed after step 3
    put_file("/notes/keep.part", "not ours");                      // a user's file: untouched
    CHECK(notes_fs_list(NOTES_ROOT, &l));
    CHECK(!exists("/notes/X.txt.part") && !exists("/notes/X.txt"));
    CHECK(check_get("/notes/Y.txt", "new\n") && !exists("/notes/Y.txt.done"));
    CHECK(check_get("/notes/Z.txt", "z\n") && !exists("/notes/Z.txt.done"));
    CHECK(exists("/notes/keep.part"));
    CHECK(l.n == 2);
    notes_list_free(&l);
    f_unmount("");
}

static void test_fs_listing(void) {
    section("fs: listing rules");
    FATFS fs;
    fresh_volume(&fs);
    notes_list_t l;
    g_host_fattime = ((DWORD)(2025 - 1980) << 25) | (3u << 21) | (14u << 16);
    put_file("/notes/Plain.txt", "Hello\nworld\n");                // no @ line: FAT date
    put_file("/notes/UPPER.TXT", "Shout\n@Sun Nov 29th 2026\n");
    put_file("/notes/._Plain.txt", "mac junk");
    put_file("/notes/.DS_Store", "mac junk");
    put_file("/notes/readme.md", "# not a note");
    char big[200];
    memset(big, 'x', sizeof(big) - 1);
    big[sizeof(big) - 1] = '\0';
    {
        FIL f;
        UINT bw;
        f_open(&f, "/notes/Huge.txt", FA_CREATE_ALWAYS | FA_WRITE);
        for (uint32_t i = 0; i <= NOTES_MAX_BYTES / 199; i++) f_write(&f, big, 199, &bw);
        f_close(&f);
    }
    f_mkdir("/notes/Life");
    put_file("/notes/Life/a.txt", "a\n");
    put_file("/notes/Life/b.txt", "b\n");
    put_file("/notes/Life/c.md", "c\n");
    f_mkdir("/notes/Life/Sub");
    f_mkdir("/notes/Archive");

    CHECK(notes_fs_list(NOTES_ROOT, &l));
    CHECK(l.n == 5);
    int32_t i;
    i = notes_list_find(&l, "Plain.txt");
    CHECK(i >= 0 && l.e[i].date_key == 20250314 && !(l.e[i].flags & NOTES_F_HAS_AT));
    i = notes_list_find(&l, "UPPER.TXT");
    CHECK(i >= 0 && l.e[i].date_key == 20261129);
    i = notes_list_find(&l, "Huge.txt");
    CHECK(i >= 0 && (l.e[i].flags & NOTES_F_TOO_BIG) && !strcmp(notes_list_title(&l, (uint32_t)i), "Huge"));
    i = notes_list_find(&l, "Life");
    CHECK(i >= 0 && l.e[i].kind == NOTES_KIND_FOLDER && l.e[i].notes == 2);
    i = notes_list_find(&l, "Archive");
    CHECK(i >= 0 && l.e[i].kind == NOTES_KIND_ARCHIVE);
    notes_list_sort(&l, false);
    CHECK_STR(notes_list_name(&l, 0), "Life");
    CHECK_STR(notes_list_name(&l, l.n - 1), "Archive");
    notes_list_free(&l);

    // "Archive" below the root is just a folder.
    f_mkdir("/notes/Life/Archive");
    CHECK(notes_fs_list("/notes/Life", &l));
    i = notes_list_find(&l, "Archive");
    CHECK(i >= 0 && l.e[i].kind == NOTES_KIND_FOLDER);
    notes_list_free(&l);

    char *buf = NULL;
    uint32_t len = 0;
    CHECK(notes_fs_read(NOTES_ROOT, "Huge.txt", &buf, &len) == NOTES_READ_TOO_BIG && !buf);
    CHECK(notes_fs_read(NOTES_ROOT, "Plain.txt", &buf, &len) == NOTES_READ_OK && len == 12 && !strcmp(buf, "Hello\nworld\n"));
    free(buf);
    CHECK(notes_fs_read(NOTES_ROOT, "missing.txt", &buf, &len) == NOTES_READ_ERR);

    CHECK(!notes_fs_load_sort_by_name());
    CHECK(notes_fs_save_sort_by_name(true) && notes_fs_load_sort_by_name());
    CHECK(notes_fs_save_sort_by_name(false) && !notes_fs_load_sort_by_name());
    CHECK(notes_fs_list(NOTES_ROOT, &l) && notes_list_find(&l, ".notes") < 0);   // hidden by its dot
    notes_list_free(&l);
    g_host_fattime = ((DWORD)(2026 - 1980) << 25) | (11u << 21) | (29u << 16);
    f_unmount("");
}

static void test_fs_folders(void) {
    section("fs: folders, rename, move, delete");
    FATFS fs;
    fresh_volume(&fs);
    char out[FF_MAX_LFN + 1], name[FF_MAX_LFN + 1];
    CHECK(notes_fs_mkdir(NOTES_ROOT, "Life", 4, out, sizeof(out)) && !strcmp(out, "Life"));
    CHECK(notes_fs_mkdir(NOTES_ROOT, "life", 4, out, sizeof(out)) && !strcmp(out, "life (2)"));
    CHECK(notes_fs_mkdir(NOTES_ROOT, "Archive", 7, out, sizeof(out)) && !strcmp(out, "Archive (2)"));
    CHECK(notes_fs_mkdir("/notes/Life", "Archive", 7, out, sizeof(out)) && !strcmp(out, "Archive"));
    CHECK(notes_fs_mkdir(NOTES_ROOT, "Songs: draft?", 13, out, sizeof(out)) && !strcmp(out, "Songs draft"));

    CHECK(notes_fs_rename_folder(NOTES_ROOT, "life (2)", "Work", 4, out, sizeof(out)) && !strcmp(out, "Work"));
    CHECK(exists("/notes/Work") && !exists("/notes/life (2)"));
    CHECK(notes_fs_rename_folder(NOTES_ROOT, "Work", "Life", 4, out, sizeof(out)) && !strcmp(out, "Life (2)"));
    CHECK(notes_fs_rename_folder(NOTES_ROOT, "Life (2)", "Life (2)", 8, out, sizeof(out)) && !strcmp(out, "Life (2)"));
    CHECK(notes_fs_rename_folder(NOTES_ROOT, "Life (2)", "Archive", 7, out, sizeof(out)) && strcmp(out, "Archive"));
    f_mkdir(NOTES_ARCHIVE);
    CHECK(!notes_fs_rename_folder(NOTES_ROOT, "Archive", "Old", 3, out, sizeof(out)));
    notes_fs_delete(NOTES_ROOT, "Archive");

    // Move a note into a folder, and a second one with the same name.
    CHECK(save_new(NOTES_ROOT, "Speech\nThanks all", D(2026, 11, 14), name));
    CHECK(notes_fs_move(NOTES_ROOT, name, "/notes/Life", out, sizeof(out)) && !strcmp(out, "Speech.txt"));
    CHECK(exists("/notes/Life/Speech.txt") && !exists("/notes/Speech.txt"));
    CHECK(save_new(NOTES_ROOT, "Speech\nv2", D(2026, 11, 15), name));
    CHECK(notes_fs_move(NOTES_ROOT, name, "/notes/Life", out, sizeof(out)) && !strcmp(out, "Speech (2).txt"));
    CHECK(notes_fs_move("/notes/Life", "Speech.txt", "/notes/Life", out, sizeof(out)) && !strcmp(out, "Speech.txt"));

    // A folder can't go into itself or below itself; the Archive can't move.
    f_mkdir("/notes/Life/Deep");
    CHECK(!notes_fs_move(NOTES_ROOT, "Life", "/notes/Life", out, sizeof(out)));
    CHECK(!notes_fs_move(NOTES_ROOT, "Life", "/notes/Life/Deep", out, sizeof(out)));
    CHECK(notes_fs_move("/notes/Life", "Deep", NOTES_ROOT, out, sizeof(out)) && !strcmp(out, "Deep"));
    f_mkdir(NOTES_ARCHIVE);
    CHECK(!notes_fs_move(NOTES_ROOT, "Archive", "/notes/Life", out, sizeof(out)));

    // Delete a note, then a folder with nested content.
    CHECK(notes_fs_delete("/notes/Life", "Speech (2).txt") && !exists("/notes/Life/Speech (2).txt"));
    f_mkdir("/notes/Deep/Deeper");
    put_file("/notes/Deep/Deeper/x.txt", "x\n");
    put_file("/notes/Deep/._x.txt", "junk");
    CHECK(notes_fs_delete(NOTES_ROOT, "Deep") && !exists("/notes/Deep"));
    CHECK(!notes_fs_delete(NOTES_ROOT, "nothing-here.txt"));
    f_unmount("");
}

static void test_fs_archive(void) {
    section("fs: archive / unarchive");
    FATFS fs;
    fresh_volume(&fs);
    char name[FF_MAX_LFN + 1], out[FF_MAX_LFN + 1];
    notes_list_t l;
    notes_fs_mkdir(NOTES_ROOT, "Life", 4, out, sizeof(out));
    save_new("/notes/Life", "Groceries\nmilk", D(2026, 11, 29), name);
    save_new("/notes/Life", "Gym\nlegs", D(2026, 11, 2), name);
    save_new(NOTES_ROOT, "Loose\nnote", D(2026, 11, 1), name);

    // A note from a folder lands in the mirrored folder.
    CHECK(notes_fs_archive("/notes/Life", "Groceries.txt"));
    CHECK(exists("/notes/Archive/Life/Groceries.txt") && !exists("/notes/Life/Groceries.txt"));
    CHECK(notes_fs_list(NOTES_ROOT, &l));
    notes_list_sort(&l, false);
    CHECK(l.e[l.n - 1].kind == NOTES_KIND_ARCHIVE);
    CHECK(l.e[l.n - 1].notes == 1);                      // counted inside Archive/Life
    notes_list_free(&l);

    // Archiving the folder itself MERGES into Archive/Life.
    CHECK(notes_fs_archive(NOTES_ROOT, "Life"));
    CHECK(!exists("/notes/Life") && exists("/notes/Archive/Life/Groceries.txt") &&
          exists("/notes/Archive/Life/Gym.txt") && !exists("/notes/Archive/Life (2)"));

    // Unarchive one note: Life is recreated for it.
    CHECK(notes_fs_unarchive("/notes/Archive/Life", "Gym.txt"));
    CHECK(exists("/notes/Life/Gym.txt") && exists("/notes/Archive/Life/Groceries.txt"));
    // Unarchive the folder: merges back, and the emptied Archive goes away.
    put_file("/notes/Archive/.DS_Store", "mac");
    CHECK(notes_fs_unarchive(NOTES_ARCHIVE, "Life"));
    CHECK(exists("/notes/Life/Groceries.txt") && exists("/notes/Life/Gym.txt"));
    CHECK(!exists(NOTES_ARCHIVE));

    // A root note goes to the top of the archive and back.
    CHECK(notes_fs_archive(NOTES_ROOT, "Loose.txt") && exists("/notes/Archive/Loose.txt"));
    CHECK(notes_fs_unarchive(NOTES_ARCHIVE, "Loose.txt") && exists("/notes/Loose.txt") && !exists(NOTES_ARCHIVE));

    // Same name archived twice: the second becomes "(2)" -- both kept.
    CHECK(notes_fs_archive("/notes/Life", "Groceries.txt"));
    save_new("/notes/Life", "Groceries\nround two", D(2026, 12, 1), name);
    CHECK(notes_fs_archive("/notes/Life", "Groceries.txt"));
    CHECK(exists("/notes/Archive/Life/Groceries.txt") && exists("/notes/Archive/Life/Groceries (2).txt"));

    // Unarchive into a folder that was deleted meanwhile.
    notes_fs_delete(NOTES_ROOT, "Life");
    CHECK(notes_fs_unarchive("/notes/Archive/Life", "Groceries (2).txt"));
    CHECK(exists("/notes/Life/Groceries (2).txt"));

    // Refusals: the Archive itself, and archiving from inside it.
    CHECK(!notes_fs_archive(NOTES_ROOT, "Archive"));
    CHECK(!notes_fs_archive("/notes/Archive/Life", "Groceries.txt"));
    CHECK(!notes_fs_unarchive("/notes/Life", "Groceries (2).txt"));

    // Deleting the last archived item removes the archive folders it emptied.
    CHECK(notes_fs_delete("/notes/Archive/Life", "Groceries.txt"));
    CHECK(!exists(NOTES_ARCHIVE));
    f_unmount("");
}

// Many random archive / unarchive / move / folder operations: the set of
// notes (by content) must come out exactly as it went in.
static void test_fs_shuffle(void) {
    section("fs: shuffle (nothing lost, nothing duplicated)");
    FATFS fs;
    fresh_volume(&fs);
    char name[FF_MAX_LFN + 1], out[FF_MAX_LFN + 1];
    const char *folders[] = { NOTES_ROOT, "/notes/Life", "/notes/Life/Sub", "/notes/Work" };
    notes_fs_mkdirs("/notes/Life/Sub");
    notes_fs_mkdirs("/notes/Work");
    srand(777);
    for (int i = 0; i < 40; i++) {
        char text[64];
        snprintf(text, sizeof(text), "Note %d\nbody %d", i % 7, i);     // repeated titles on purpose
        save_new(folders[rand() % 4], text, D(2026, 1 + i % 12, 1 + i % 28), name);
    }
    uint32_t c0 = 0, c1 = 0;
    uint64_t h0 = 0, h1 = 0;
    walk_notes(NOTES_ROOT, &c0, &h0);
    CHECK(c0 == 40);
    int done = 0;
    for (int step = 0; step < 400; step++) {
        // Pick a random item from a random existing folder (archive side too).
        char dir[NOTES_PATH_MAX];
        int k = rand() % 8;
        if (k < 4) snprintf(dir, sizeof(dir), "%s", folders[k]);
        else snprintf(dir, sizeof(dir), "%s%s", NOTES_ARCHIVE, folders[k - 4] + strlen(NOTES_ROOT));
        notes_list_t l;
        if (!notes_fs_list(dir, &l) || !l.n) { notes_list_free(&l); continue; }
        uint32_t pick = (uint32_t)rand() % l.n;
        char item[FF_MAX_LFN + 1];
        snprintf(item, sizeof(item), "%s", notes_list_name(&l, pick));
        uint8_t kind = l.e[pick].kind;
        notes_list_free(&l);
        if (kind == NOTES_KIND_ARCHIVE) continue;
        bool in_arch = nfs_is_under(dir, NOTES_ARCHIVE);
        int op = rand() % 3;
        if (op == 0) in_arch ? notes_fs_unarchive(dir, item) : notes_fs_archive(dir, item);
        else if (op == 1 && !in_arch) notes_fs_move(dir, item, folders[rand() % 4], out, sizeof(out));
        else if (!in_arch && kind == NOTES_KIND_NOTE) {
            char *buf;
            uint32_t len;
            note_doc_t d;
            if (notes_fs_read(dir, item, &buf, &len) == NOTES_READ_OK) {
                if (note_doc_load(&d, buf, len)) {
                    notes_fs_save(dir, item, &d, out, sizeof(out));    // re-save: same content
                    note_doc_free(&d);
                }
                free(buf);
            }
        }
        done++;
        // Restore any folder a folder-move took away so the folder list stays valid.
        notes_fs_mkdirs("/notes/Life/Sub");
        notes_fs_mkdirs("/notes/Work");
    }
    walk_notes(NOTES_ROOT, &c1, &h1);
    CHECK(done > 200);
    CHECK(c1 == c0 && h1 == h0);
    if (c1 != c0 || h1 != h0) printf("    before %u notes, after %u\n", (unsigned)c0, (unsigned)c1);
    f_unmount("");
}

int main(void) {
    test_dates();
    test_names();
    test_unique();
    test_doc_basics();
    test_doc_ops();
    test_doc_fuzz();
    test_keyboard_rules();
    test_list_sort();
    test_fs_save();
    test_fs_recovery();
    test_fs_listing();
    test_fs_folders();
    test_fs_archive();
    test_fs_shuffle();
    printf("\n%d checks, %d failed\n", s_checks, s_fails);
    return s_fails ? 1 : 0;
}

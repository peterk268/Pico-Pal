#ifndef NOTES_MODEL_H
#define NOTES_MODEL_H

// ============================================================================
// notes_model.h — the Notes app's pure-C core (docs/notes-app.md §8).
//
// Nothing in here touches LVGL, FatFs or the hardware, so all of it is unit-
// tested on the host by tools/notes_host/run_tests.sh. What lives here:
//
//   * the @ date line: format, parse, weekday, ordinals, the date editor's
//     field stepping, and FAT-date conversion            (§2.2, §4.4)
//   * filename rules: sanitise a title into a FAT-safe stem, and pick a
//     collision-free "<stem> (2).txt" name                (§2.3)
//   * the note being edited: a line array with the edit ops every input
//     source shares (on-screen keyboard now, USB/BT keyboards on v6), the
//     title/date-line rules, parse from and serialise to the .txt format
//                                                         (§4.3, §5.7)
//   * auto-capitals and the Shift layer                   (§5.4)
//   * the picker's entry list and both sorts              (§2.5)
//
// Word wrap is NOT here on purpose: the editor breaks rows with LVGL's own
// _lv_txt_get_next_line(), so the rows it lays out are exactly the rows a
// wrapped LVGL label would draw.
//
// Header-only, all functions static, like the rest of the firmware.
// ============================================================================

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NOTES_MAX_BYTES   (64u * 1024u)   // a note held in RAM, as the file stores it
#define NOTES_STEM_MAX    64              // filename stem cap, bytes (cut on a UTF-8 boundary)
#define NOTES_YEAR_MIN    2000            // the MCP7940N's range, so a date can always be today
#define NOTES_YEAR_MAX    2099
#define NOTES_UNTITLED    "Untitled"

// ---------------------------------------------------------------- helpers ---

static inline bool nm_is_cont(uint8_t c) { return (c & 0xC0) == 0x80; }

static inline char nm_lower(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c; }

// ASCII case-insensitive compare (FAT names and sort keys). Bytes >= 0x80 compare raw.
static int nm_casecmp(const char *a, const char *b) {
    for (;; a++, b++) {
        int ca = (unsigned char)nm_lower(*a), cb = (unsigned char)nm_lower(*b);
        if (ca != cb || !ca) return ca - cb;
    }
}

// Byte offset of the code point before / after `off` in s[0..len).
static uint32_t nm_utf8_prev(const char *s, uint32_t off) {
    if (!off) return 0;
    do { off--; } while (off && nm_is_cont((uint8_t)s[off]));
    return off;
}
static uint32_t nm_utf8_next(const char *s, uint32_t len, uint32_t off) {
    if (off >= len) return len;
    off++;
    while (off < len && nm_is_cont((uint8_t)s[off])) off++;
    return off;
}

// Encode one code point; 0 = not encodable (surrogate / out of range).
static int nm_utf8_encode(uint32_t cp, char out[4]) {
    if (cp < 0x80) { out[0] = (char)cp; return 1; }
    if (cp < 0x800) { out[0] = (char)(0xC0 | (cp >> 6)); out[1] = (char)(0x80 | (cp & 0x3F)); return 2; }
    if (cp >= 0xD800 && cp <= 0xDFFF) return 0;
    if (cp < 0x10000) {
        out[0] = (char)(0xE0 | (cp >> 12)); out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (char)(0x80 | (cp & 0x3F)); return 3;
    }
    if (cp < 0x110000) {
        out[0] = (char)(0xF0 | (cp >> 18)); out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
        out[2] = (char)(0x80 | ((cp >> 6) & 0x3F)); out[3] = (char)(0x80 | (cp & 0x3F)); return 4;
    }
    return 0;
}

// Length of the UTF-8 sequence a lead byte announces (1 for ASCII and for a
// stray continuation byte, which is then treated as one opaque byte).
static inline uint32_t nm_utf8_seq_len(uint8_t c) {
    return c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC0 ? 2 : 1;
}

// ================================================================== dates ===

typedef struct { uint16_t year; uint8_t mon; uint8_t mday; } notes_date_t;   // mon 1-12

static const char *const nm_wday_names[7] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
static const char *const nm_mon_names[12] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                              "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };

static bool notes_is_leap(int y) { return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0; }

static int notes_days_in_month(int y, int m) {
    static const uint8_t dim[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    if (m < 1 || m > 12) return 31;
    return (m == 2 && notes_is_leap(y)) ? 29 : dim[m - 1];
}

// 0 = Sunday. Sakamoto's method; valid for any Gregorian date.
static int notes_weekday(int y, int m, int d) {
    static const int t[12] = { 0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4 };
    if (m < 3) y -= 1;
    return (y + y / 4 - y / 100 + y / 400 + t[m - 1] + d) % 7;
}

static const char *notes_ordinal(int d) {
    if (d % 100 >= 11 && d % 100 <= 13) return "th";
    switch (d % 10) { case 1: return "st"; case 2: return "nd"; case 3: return "rd"; default: return "th"; }
}

static bool notes_date_valid(notes_date_t d) {
    return d.year >= NOTES_YEAR_MIN && d.year <= NOTES_YEAR_MAX && d.mon >= 1 && d.mon <= 12 &&
           d.mday >= 1 && d.mday <= notes_days_in_month(d.year, d.mon);
}

// Sort key, yyyymmdd. 0 for an invalid date, so it sorts as the oldest.
static uint32_t notes_date_key(notes_date_t d) {
    return notes_date_valid(d) ? (uint32_t)d.year * 10000u + d.mon * 100u + d.mday : 0;
}

// "@Sun Nov 29th 2026". The weekday is always computed, never stored, so it
// can't disagree with the date. Returns the length, or -1 for a bad date.
static int notes_date_format(notes_date_t d, char *out, size_t n) {
    if (!notes_date_valid(d)) { if (n) out[0] = '\0'; return -1; }
    return snprintf(out, n, "@%s %s %d%s %d", nm_wday_names[notes_weekday(d.year, d.mon, d.mday)],
                    nm_mon_names[d.mon - 1], d.mday, notes_ordinal(d.mday), d.year);
}

static int nm_match3(const char *s, const char *const *names, int count) {
    for (int i = 0; i < count; i++)
        if (nm_lower(s[0]) == nm_lower(names[i][0]) && nm_lower(s[1]) == nm_lower(names[i][1]) &&
            nm_lower(s[2]) == nm_lower(names[i][2]))
            return i;
    return -1;
}

// Parse the note's second line. Accepts exactly the shape notes_date_format()
// writes, case-insensitively, with any run of spaces between the parts, an
// optional (and unchecked) ordinal suffix and trailing spaces or a CR. The
// weekday must be a real day NAME but is not checked against the date: a
// computer-edited "@Mon Nov 29th 2026" parses, and the next format fixes it.
static bool notes_date_parse(const char *s, size_t len, notes_date_t *out) {
    size_t i = 0;
    if (len < 1 || s[0] != '@') return false;
    i = 1;
    if (i + 3 > len || nm_match3(s + i, nm_wday_names, 7) < 0) return false;
    i += 3;
    if (i >= len || s[i] != ' ') return false;
    while (i < len && s[i] == ' ') i++;
    if (i + 3 > len) return false;
    int m = nm_match3(s + i, nm_mon_names, 12);
    if (m < 0) return false;
    i += 3;
    if (i >= len || s[i] != ' ') return false;
    while (i < len && s[i] == ' ') i++;
    int d = 0, nd = 0;
    while (i < len && nd < 2 && s[i] >= '0' && s[i] <= '9') { d = d * 10 + (s[i++] - '0'); nd++; }
    if (!nd) return false;
    if (i + 2 <= len) {
        char a = nm_lower(s[i]), b = nm_lower(s[i + 1]);
        if ((a == 's' && b == 't') || (a == 'n' && b == 'd') || (a == 'r' && b == 'd') ||
            (a == 't' && b == 'h'))
            i += 2;
    }
    if (i >= len || s[i] != ' ') return false;
    while (i < len && s[i] == ' ') i++;
    int y = 0, ny = 0;
    while (i < len && ny < 4 && s[i] >= '0' && s[i] <= '9') { y = y * 10 + (s[i++] - '0'); ny++; }
    if (ny != 4) return false;
    while (i < len && (s[i] == ' ' || s[i] == '\r')) i++;
    if (i != len) return false;
    notes_date_t r = { (uint16_t)y, (uint8_t)(m + 1), (uint8_t)d };
    if (!notes_date_valid(r)) return false;
    *out = r;
    return true;
}

// A FAT directory-entry date (bits 15-9 year-1980, 8-5 month, 4-0 day).
static notes_date_t notes_date_from_fat(uint16_t fdate) {
    notes_date_t d = { (uint16_t)(1980 + (fdate >> 9)), (uint8_t)((fdate >> 5) & 15), (uint8_t)(fdate & 31) };
    return d;
}

// The date editor (§4.4): field 0 = month, 1 = day, 2 = year, in the order they
// are shown. Month and day wrap, the year wraps inside the RTC's range, and the
// day is clamped whenever the month or year changes under it.
static void notes_date_step(notes_date_t *d, int field, int delta) {
    if (field == 0) {
        int m = ((d->mon - 1 + delta) % 12 + 12) % 12;
        d->mon = (uint8_t)(m + 1);
    } else if (field == 1) {
        int dim = notes_days_in_month(d->year, d->mon);
        int x = ((d->mday - 1 + delta) % dim + dim) % dim;
        d->mday = (uint8_t)(x + 1);
        return;
    } else {
        int span = NOTES_YEAR_MAX - NOTES_YEAR_MIN + 1;
        int y = ((d->year - NOTES_YEAR_MIN + delta) % span + span) % span;
        d->year = (uint16_t)(NOTES_YEAR_MIN + y);
    }
    int dim = notes_days_in_month(d->year, d->mon);
    if (d->mday > dim) d->mday = (uint8_t)dim;
}

// ============================================================== filenames ===

static bool nm_reserved_dos_name(const char *s) {
    static const char *const fixed[] = { "con", "prn", "aux", "nul" };
    for (int i = 0; i < 4; i++) if (!nm_casecmp(s, fixed[i])) return true;
    if (strlen(s) == 4 && s[3] >= '1' && s[3] <= '9') {
        char p[4] = { nm_lower(s[0]), nm_lower(s[1]), nm_lower(s[2]), 0 };
        if (!strcmp(p, "com") || !strcmp(p, "lpt")) return true;
    }
    return false;
}

// Turn a title into a FAT-safe filename stem (§2.3). Only the first line of
// `in` is used. Drops \ / : * ? " < > | and control bytes, collapses runs of
// spaces/tabs, strips leading and trailing spaces and dots (a leading dot would
// also hide the note from our own scanner), caps at NOTES_STEM_MAX bytes on a
// code-point boundary, and suffixes '_' onto a DOS device name. Empty ->
// "Untitled". `out` must hold NOTES_STEM_MAX + 2 bytes. Returns the length.
static size_t notes_sanitize_stem(const char *in, size_t len, char *out) {
    size_t o = 0;
    bool pend_space = false;
    for (size_t i = 0; i < len && in[i] && in[i] != '\n';) {
        uint8_t c = (uint8_t)in[i];
        if (c < 0x20 || c == 0x7F || (c < 0x80 && strchr("\\/:*?\"<>|", c))) {
            if (c == '\t') pend_space = (o > 0);
            i++;
            continue;
        }
        if (c == ' ') { pend_space = (o > 0); i++; continue; }
        if (nm_is_cont(c)) { i++; continue; }          // stray continuation byte
        uint32_t n = nm_utf8_seq_len(c);
        if (i + n > len) break;                          // truncated sequence at the end
        size_t need = n + (pend_space ? 1 : 0);
        if (o + need > NOTES_STEM_MAX) break;
        if (pend_space) { out[o++] = ' '; pend_space = false; }
        memcpy(out + o, in + i, n);
        o += n;
        i += n;
    }
    out[o] = '\0';
    size_t lead = 0;
    while (lead < o && (out[lead] == '.' || out[lead] == ' ')) lead++;
    if (lead) { memmove(out, out + lead, o - lead + 1); o -= lead; }
    while (o && (out[o - 1] == '.' || out[o - 1] == ' ')) out[--o] = '\0';
    if (!o) { memcpy(out, NOTES_UNTITLED, sizeof(NOTES_UNTITLED)); return sizeof(NOTES_UNTITLED) - 1; }
    if (nm_reserved_dos_name(out)) { out[o++] = '_'; out[o] = '\0'; }
    return o;
}

// Does `dir` already hold `name`? (The caller's filesystem check.)
typedef bool (*notes_exists_fn)(const char *dir, const char *name, void *ctx);

// Pick "<stem><ext>", else "<stem> (2)<ext>", "(3)" ... — the same collision
// convention as Settings > Archive. `self` is the item's current name (or
// NULL): it counts as free, so re-saving a note under an unchanged title keeps
// its name, and a case-only change keeps the new case. FAT names are case-
// insensitive, hence the case-insensitive compare.
static bool notes_unique_name(const char *dir, const char *stem, const char *ext, const char *self,
                              notes_exists_fn exists, void *ctx, char *out, size_t cap) {
    for (int k = 1; k < 1000; k++) {
        int n = (k == 1) ? snprintf(out, cap, "%s%s", stem, ext)
                         : snprintf(out, cap, "%s (%d)%s", stem, k, ext);
        if (n < 0 || (size_t)n >= cap) return false;
        if (self && !nm_casecmp(out, self)) return true;
        if (!exists(dir, out, ctx)) return true;
    }
    return false;
}

// True if `name` ends in ".txt" (any case).
static bool notes_is_txt_name(const char *name) {
    size_t n = strlen(name);
    return n > 4 && !nm_casecmp(name + n - 4, ".txt");
}

// ============================================================ the note ======
//
// A note is an array of lines. Line 0 is the title. Line 1 is the @ date when
// the file has one (has_date) — the template always does, a file dropped in
// from a computer may not — and the body starts after it (body0). There is
// always at least one body line, so there is always somewhere to type.

typedef struct {
    char    *s;          // UTF-8, always NUL-terminated (s[len] == 0) for LVGL
    uint32_t len, cap;
} note_line_t;

typedef struct {
    note_line_t *ln;
    uint32_t     n, cap;     // lines in use / allocated
    uint32_t     bytes;      // size of the file this would serialise to (before trimming)
    uint32_t     cur;        // line the caret is on
    uint32_t     caret;      // byte offset in ln[cur], always on a code-point boundary
    bool         has_date;
    notes_date_t date;
    bool         dirty;
} note_doc_t;

typedef enum {
    NOTE_OP_INSERT,          // type `cp` at the caret
    NOTE_OP_BACKSPACE,
    NOTE_OP_NEWLINE,         // the ⏎ key
    NOTE_OP_LEFT,            // caret one code point left / right, within the line
    NOTE_OP_RIGHT,
    NOTE_OP_UP,              // the ↑ / ↓ keys: previous / next line, caret at its end
    NOTE_OP_DOWN,
} note_op_t;

static inline uint32_t note_body0(const note_doc_t *d) { return d->has_date ? 2u : 1u; }
static inline bool note_is_date_line(const note_doc_t *d, uint32_t i) { return d->has_date && i == 1; }

static bool nm_line_reserve(note_line_t *l, uint32_t need) {
    if (need + 1 <= l->cap) return true;
    uint32_t cap = (need + 1 + 31u) & ~31u;
    char *s = (char *)realloc(l->s, cap);
    if (!s) return false;
    l->s = s;
    l->cap = cap;
    return true;
}

static bool nm_line_set(note_line_t *l, const char *s, uint32_t len) {
    if (!nm_line_reserve(l, len)) return false;
    if (len) memcpy(l->s, s, len);
    l->s[len] = '\0';
    l->len = len;
    return true;
}

// Insert a line holding s[0..len) at index `at`.
static bool nm_doc_insert_line(note_doc_t *d, uint32_t at, const char *s, uint32_t len) {
    if (d->n == d->cap) {
        uint32_t cap = d->cap ? d->cap * 2 : 16;
        note_line_t *ln = (note_line_t *)realloc(d->ln, cap * sizeof(note_line_t));
        if (!ln) return false;
        d->ln = ln;
        d->cap = cap;
    }
    note_line_t l = { NULL, 0, 0 };
    if (!nm_line_set(&l, s, len)) return false;
    memmove(&d->ln[at + 1], &d->ln[at], (d->n - at) * sizeof(note_line_t));
    d->ln[at] = l;
    d->n++;
    d->bytes += len + 1;
    return true;
}

static void nm_doc_remove_line(note_doc_t *d, uint32_t at) {
    d->bytes -= d->ln[at].len + 1;
    free(d->ln[at].s);
    memmove(&d->ln[at], &d->ln[at + 1], (d->n - at - 1) * sizeof(note_line_t));
    d->n--;
}

static void note_doc_free(note_doc_t *d) {
    for (uint32_t i = 0; i < d->n; i++) free(d->ln[i].s);
    free(d->ln);
    memset(d, 0, sizeof(*d));
}

static bool nm_doc_set_date_line(note_doc_t *d) {
    char buf[32];
    int n = notes_date_format(d->date, buf, sizeof(buf));
    if (n < 0) return false;
    d->bytes -= d->ln[1].len;
    if (!nm_line_set(&d->ln[1], buf, (uint32_t)n)) return false;
    d->bytes += (uint32_t)n;
    return true;
}

// A brand-new note (§4.1): empty title (the UI shows the grey "Title"
// placeholder), today's date, one empty body line. Caret on the title. Not
// dirty: a new note nobody typed into is discarded, not saved as "Untitled".
static bool note_doc_new(note_doc_t *d, notes_date_t today) {
    memset(d, 0, sizeof(*d));
    d->has_date = true;
    d->date = today;
    char buf[32];
    int n = notes_date_format(today, buf, sizeof(buf));
    if (n < 0 || !nm_doc_insert_line(d, 0, "", 0) || !nm_doc_insert_line(d, 1, buf, (uint32_t)n) ||
        !nm_doc_insert_line(d, 2, "", 0)) {
        note_doc_free(d);
        return false;
    }
    return true;
}

// Parse a .txt file's bytes. LF or CRLF; a UTF-8 BOM is skipped; one final
// newline ends the last line rather than starting an empty one. Line 2 counts
// as the date when it parses, and is then rewritten in canonical form (so the
// weekday is always right). Caret on the title, end of line. Not dirty.
static bool note_doc_load(note_doc_t *d, const char *buf, uint32_t len) {
    memset(d, 0, sizeof(*d));
    if (len >= 3 && (uint8_t)buf[0] == 0xEF && (uint8_t)buf[1] == 0xBB && (uint8_t)buf[2] == 0xBF) {
        buf += 3;
        len -= 3;
    }
    uint32_t start = 0;
    for (uint32_t i = 0; i <= len; i++) {
        if (i < len && buf[i] != '\n') continue;
        if (i == len && start == len && d->n > 0) break;   // the file's final newline
        uint32_t e = i;
        if (e > start && buf[e - 1] == '\r') e--;
        if (!nm_doc_insert_line(d, d->n, buf + start, e - start)) { note_doc_free(d); return false; }
        start = i + 1;
    }
    if (d->n >= 2 && notes_date_parse(d->ln[1].s, d->ln[1].len, &d->date)) {
        d->has_date = true;
        if (!nm_doc_set_date_line(d)) { note_doc_free(d); return false; }
    }
    if (d->n <= note_body0(d) && !nm_doc_insert_line(d, d->n, "", 0)) { note_doc_free(d); return false; }
    d->cur = 0;
    d->caret = d->ln[0].len;
    d->dirty = false;
    return true;
}

// Lines the file keeps: trailing empty lines are dropped, but never the title
// or the date line.
static uint32_t nm_doc_kept_lines(const note_doc_t *d) {
    uint32_t keep = d->n;
    while (keep > note_body0(d) && d->ln[keep - 1].len == 0) keep--;
    return keep;
}

// Serialise to the .txt format: LF line ends, a single final newline.
// Returns a malloc'd buffer (caller frees) and its length.
static char *note_doc_serialize(const note_doc_t *d, uint32_t *out_len) {
    uint32_t keep = nm_doc_kept_lines(d), total = 0;
    for (uint32_t i = 0; i < keep; i++) total += d->ln[i].len + 1;
    char *buf = (char *)malloc(total ? total : 1);
    if (!buf) return NULL;
    uint32_t o = 0;
    for (uint32_t i = 0; i < keep; i++) {
        memcpy(buf + o, d->ln[i].s, d->ln[i].len);
        o += d->ln[i].len;
        buf[o++] = '\n';
    }
    *out_len = o;
    return buf;
}

// Nothing typed anywhere: title and body all empty (the date doesn't count).
static bool note_doc_is_blank(const note_doc_t *d) {
    for (uint32_t i = 0; i < d->n; i++)
        if (!note_is_date_line(d, i) && d->ln[i].len) return false;
    return true;
}

// Put the caret at the end of line `i` (A on a line in line-select mode).
// The date line isn't typed into — A there opens the date editor instead.
static bool note_doc_set_line(note_doc_t *d, uint32_t i) {
    if (i >= d->n || note_is_date_line(d, i)) return false;
    d->cur = i;
    d->caret = d->ln[i].len;
    return true;
}

static bool note_doc_set_date(note_doc_t *d, notes_date_t date) {
    if (!d->has_date || !notes_date_valid(date)) return false;
    if (date.year == d->date.year && date.mon == d->date.mon && date.mday == d->date.mday) return true;
    d->date = date;
    if (!nm_doc_set_date_line(d)) return false;
    d->dirty = true;
    return true;
}

static bool nm_op_insert(note_doc_t *d, uint32_t cp) {
    char enc[4];
    if (cp < 0x20 || cp == 0x7F) return false;
    int n = nm_utf8_encode(cp, enc);
    if (!n || d->bytes + (uint32_t)n > NOTES_MAX_BYTES) return false;
    note_line_t *l = &d->ln[d->cur];
    if (!nm_line_reserve(l, l->len + (uint32_t)n)) return false;
    memmove(l->s + d->caret + n, l->s + d->caret, l->len - d->caret + 1);
    memcpy(l->s + d->caret, enc, (size_t)n);
    l->len += (uint32_t)n;
    d->caret += (uint32_t)n;
    d->bytes += (uint32_t)n;
    d->dirty = true;
    return true;
}

static bool nm_op_backspace(note_doc_t *d) {
    note_line_t *l = &d->ln[d->cur];
    if (d->caret > 0) {
        uint32_t p = nm_utf8_prev(l->s, d->caret);
        memmove(l->s + p, l->s + d->caret, l->len - d->caret + 1);
        d->bytes -= d->caret - p;
        l->len -= d->caret - p;
        d->caret = p;
        d->dirty = true;
        return true;
    }
    uint32_t b0 = note_body0(d);
    if (d->cur == 0) return false;
    if (d->cur == b0) {
        // Never join the first body line into the date line (or, with no date
        // line, into the title). An EMPTY first body line with more below just
        // goes away, so a stray blank at the top of the body can be removed.
        if (l->len == 0 && d->n > b0 + 1) { nm_doc_remove_line(d, d->cur); d->dirty = true; return true; }
        return false;
    }
    note_line_t *p = &d->ln[d->cur - 1];
    uint32_t plen = p->len;
    if (!nm_line_reserve(p, plen + l->len)) return false;
    memcpy(p->s + plen, l->s, l->len + 1);
    p->len += l->len;
    d->bytes += l->len;                 // the text moved; nm_doc_remove_line takes off len + 1
    nm_doc_remove_line(d, d->cur);
    d->cur--;
    d->caret = plen;
    d->dirty = true;
    return true;
}

static bool nm_op_newline(note_doc_t *d) {
    uint32_t b0 = note_body0(d);
    if (d->cur == 0) {
        // ⏎ on the title goes to the body (the date line must stay line 2):
        // onto the first body line if it's empty, else a new empty line above it.
        if (d->ln[b0].len != 0) {
            if (d->bytes + 1 > NOTES_MAX_BYTES || !nm_doc_insert_line(d, b0, "", 0)) return false;
            d->dirty = true;
        }
        d->cur = b0;
        d->caret = 0;
        return true;
    }
    if (d->bytes + 1 > NOTES_MAX_BYTES) return false;
    note_line_t *l = &d->ln[d->cur];
    uint32_t tail = l->len - d->caret;
    if (!nm_doc_insert_line(d, d->cur + 1, l->s + d->caret, tail)) return false;
    l = &d->ln[d->cur];                 // the array may have moved
    l->len = d->caret;
    l->s[l->len] = '\0';
    d->bytes -= tail;                   // the tail moved to the new line, counted there
    d->cur++;
    d->caret = 0;
    d->dirty = true;
    return true;
}

// Apply one edit op. Returns false when it did nothing (start of line, date
// line, note full ...), so the caller can skip the redraw. `dirty` is set only
// when the SAVED text changes -- moving the caret, or ↓ adding a blank last
// line (which the save trims), leaves it alone. Every input source goes
// through here: the on-screen keyboard, and the v6 USB/BT keyboards.
static bool note_apply(note_doc_t *d, note_op_t op, uint32_t cp) {
    if (!d->n) return false;
    bool on_date = note_is_date_line(d, d->cur);
    switch (op) {
    case NOTE_OP_INSERT:    return !on_date && nm_op_insert(d, cp);
    case NOTE_OP_BACKSPACE: return !on_date && nm_op_backspace(d);
    case NOTE_OP_NEWLINE:   return !on_date && nm_op_newline(d);
    case NOTE_OP_LEFT:
        if (d->caret == 0) return false;
        d->caret = nm_utf8_prev(d->ln[d->cur].s, d->caret);
        return true;
    case NOTE_OP_RIGHT:
        if (d->caret >= d->ln[d->cur].len) return false;
        d->caret = nm_utf8_next(d->ln[d->cur].s, d->ln[d->cur].len, d->caret);
        return true;
    case NOTE_OP_UP: {
        if (d->cur == 0) return false;
        uint32_t t = d->cur - 1;
        if (note_is_date_line(d, t)) t--;          // the keyboard skips the date line
        d->cur = t;
        d->caret = d->ln[t].len;
        return true;
    }
    case NOTE_OP_DOWN: {
        uint32_t t = d->cur + 1;
        if (note_is_date_line(d, t)) t++;
        if (t >= d->n) {
            // ↓ on the last line starts a new one (Peter's rule) — unless the
            // last line is already empty, so blanks can't be stacked up.
            if (d->ln[d->cur].len == 0 || d->bytes + 1 > NOTES_MAX_BYTES) return false;
            if (!nm_doc_insert_line(d, d->n, "", 0)) return false;
        }
        d->cur = t;
        d->caret = d->ln[t].len;
        return true;
    }
    }
    return false;
}

// ================================================================ keyboard ===

// Should Shift arm itself here (§5.4)? At the start of the title or any line
// (spaces only before the caret), and after a sentence end followed by at
// least one space: ". ", "! " or "? ".
static bool note_autocap_here(const note_doc_t *d) {
    if (!d->n || note_is_date_line(d, d->cur)) return false;
    const note_line_t *l = &d->ln[d->cur];
    uint32_t i = d->caret;
    while (i > 0 && l->s[i - 1] == ' ') i--;
    if (i == 0) return true;
    if (i == d->caret) return false;
    char p = l->s[i - 1];
    return p == '.' || p == '!' || p == '?';
}

// The Shift layer (§5.4): capitals, the US number-row symbols, and four
// punctuation keys that carry the characters the layout has no key for.
static uint32_t notes_kb_shift(uint32_t cp) {
    if (cp >= 'a' && cp <= 'z') return cp - 32;
    switch (cp) {
    case '1': return '!'; case '2': return '@'; case '3': return '#'; case '4': return '$';
    case '5': return '%'; case '6': return '^'; case '7': return '&'; case '8': return '*';
    case '9': return '('; case '0': return ')';
    case ',': return '\''; case '.': return '"'; case '-': return '/'; case ':': return ';';
    default:  return cp;
    }
}

// ============================================================ picker list ===

enum { NOTES_KIND_FOLDER = 0, NOTES_KIND_NOTE = 1, NOTES_KIND_ARCHIVE = 2 };   // = list order

#define NOTES_F_HAS_AT   0x01   // the date came from the file's @ line (else FAT creation date)
#define NOTES_F_TOO_BIG  0x02   // over NOTES_MAX_BYTES: listed, but won't open

typedef struct {
    uint32_t name;       // pool offset: the name on the card
    uint32_t title;      // pool offset: what the card shows (note line 1, folder name)
    uint32_t date_key;   // yyyymmdd (notes_date_key)
    uint16_t notes;      // folders: .txt notes directly inside
    uint8_t  kind;       // NOTES_KIND_*
    uint8_t  flags;      // NOTES_F_*
} notes_entry_t;

// One folder's listing. Names and titles are packed into one pool instead of
// fixed slots (the archive.h approach), so a long filename costs only itself.
typedef struct {
    notes_entry_t *e;
    uint32_t       n, cap;
    char          *pool;
    uint32_t       pool_len, pool_cap;
} notes_list_t;

static inline const char *notes_list_name(const notes_list_t *l, uint32_t i)  { return l->pool + l->e[i].name; }
static inline const char *notes_list_title(const notes_list_t *l, uint32_t i) { return l->pool + l->e[i].title; }

static void notes_list_free(notes_list_t *l) {
    free(l->e);
    free(l->pool);
    memset(l, 0, sizeof(*l));
}

static bool nm_pool_add(notes_list_t *l, const char *s, size_t len, uint32_t *off) {
    if (l->pool_len + len + 1 > l->pool_cap) {
        uint32_t cap = l->pool_cap ? l->pool_cap : 2048;
        while (l->pool_len + len + 1 > cap) cap *= 2;
        char *p = (char *)realloc(l->pool, cap);
        if (!p) return false;
        l->pool = p;
        l->pool_cap = cap;
    }
    *off = l->pool_len;
    memcpy(l->pool + l->pool_len, s, len);
    l->pool[l->pool_len + len] = '\0';
    l->pool_len += (uint32_t)len + 1;
    return true;
}

static bool notes_list_add(notes_list_t *l, uint8_t kind, const char *name, const char *title,
                           size_t title_len, uint32_t date_key, uint16_t notes, uint8_t flags) {
    if (l->n == l->cap) {
        uint32_t cap = l->cap ? l->cap * 2 : 32;
        notes_entry_t *e = (notes_entry_t *)realloc(l->e, cap * sizeof(notes_entry_t));
        if (!e) return false;
        l->e = e;
        l->cap = cap;
    }
    notes_entry_t *e = &l->e[l->n];
    if (!nm_pool_add(l, name, strlen(name), &e->name)) return false;
    if (!nm_pool_add(l, title, title_len, &e->title)) return false;
    e->date_key = date_key;
    e->notes = notes;
    e->kind = kind;
    e->flags = flags;
    l->n++;
    return true;
}

// The display title from a file's first bytes: line 1 without BOM / CR, cut
// to `cap` - 1 bytes on a code-point boundary. Also parses line 2 as the @
// date. Returns the title length.
static size_t notes_head_parse(const char *buf, size_t len, char *title, size_t cap,
                               notes_date_t *date, bool *has_date) {
    if (len >= 3 && (uint8_t)buf[0] == 0xEF && (uint8_t)buf[1] == 0xBB && (uint8_t)buf[2] == 0xBF) {
        buf += 3;
        len -= 3;
    }
    size_t e = 0;
    while (e < len && buf[e] != '\n') e++;
    size_t t = e;
    if (t && buf[t - 1] == '\r') t--;
    if (t > cap - 1) {
        t = cap - 1;
        while (t && nm_is_cont((uint8_t)buf[t])) t--;
    }
    memcpy(title, buf, t);
    title[t] = '\0';
    *has_date = false;
    if (e < len) {
        size_t s2 = e + 1, e2 = s2;
        while (e2 < len && buf[e2] != '\n') e2++;
        *has_date = notes_date_parse(buf + s2, e2 - s2, date);
    }
    return t;
}

// Sort (§2.5): folders first by name, then notes, then Archive pinned last.
// Notes by date, NEWEST first, ties by title — or all by title (case-
// insensitive) in name mode. Titles tie-break on the filename so the order is
// total and a re-sort never shuffles equal entries.
static const notes_list_t *s_nm_sort_list;
static bool s_nm_sort_by_name;

static int nm_entry_cmp(const void *pa, const void *pb) {
    const notes_entry_t *a = (const notes_entry_t *)pa, *b = (const notes_entry_t *)pb;
    const char *pool = s_nm_sort_list->pool;
    if (a->kind != b->kind) return (int)a->kind - (int)b->kind;
    if (a->kind == NOTES_KIND_NOTE && !s_nm_sort_by_name && a->date_key != b->date_key)
        return a->date_key > b->date_key ? -1 : 1;
    int c = nm_casecmp(pool + a->title, pool + b->title);
    if (c) return c;
    return strcmp(pool + a->name, pool + b->name);
}

// The list lives in SRAM (plain malloc), never PSRAM: the launcher's qsort over
// PSRAM data is what glitched a scanline once (project_render_ram_resident).
static void notes_list_sort(notes_list_t *l, bool by_name) {
    if (l->n < 2) return;
    s_nm_sort_list = l;
    s_nm_sort_by_name = by_name;
    qsort(l->e, l->n, sizeof(notes_entry_t), nm_entry_cmp);
    s_nm_sort_list = NULL;
}

// Index of the entry named `name`, or -1 (to keep the cursor on an item
// across a re-sort or a return from the editor).
static int32_t notes_list_find(const notes_list_t *l, const char *name) {
    for (uint32_t i = 0; i < l->n; i++)
        if (!nm_casecmp(notes_list_name(l, i), name)) return (int32_t)i;
    return -1;
}

#endif /* NOTES_MODEL_H */

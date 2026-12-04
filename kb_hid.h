#ifndef KB_HID_H
#define KB_HID_H

// ============================================================================
// kb_hid.h — physical keyboards: an 8-byte HID BOOT report in, key events out.
//
// One parser for both keyboards Notes can use (docs/notes-app.md §5.7, §9):
//   * USB  — TinyUSB host puts a boot-interface keyboard in boot protocol, so
//            its reports are this format (ext_keyboard.h);
//   * Bluetooth — the ESP's Classic HID host does the same and forwards the
//            bytes untouched (esp_link_bt.c, BT_KB_POLL).
//
// Boot report: [0] modifiers (bit 0 LCtrl, 1 LShift, 2 LAlt, 3 LGUI, 4-7 the
// right-hand ones), [1] reserved, [2..7] up to six held key usages.
//
// Pure C, like notes_kb.h: no hardware, no clock of its own (the caller passes
// the time in). Host-tested by tools/kb_host/run_tests.sh.
//
// What it does on top of decoding: US layout, Shift and Caps Lock, and the
// typematic repeat a keyboard leaves to the host (a held key reports once).
// Ctrl / Alt / GUI chords type nothing: there are no shortcuts, and a chord
// typing its letter would be a surprise. The keypad types as if Num Lock is on.
// ============================================================================

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define KB_HID_REPORT_LEN    8
#define KB_HID_REPEAT_DELAY_US (450ULL * 1000ULL)   // a held key starts repeating...
#define KB_HID_REPEAT_US       (40ULL * 1000ULL)    // ...at 25 a second

typedef enum {
    KB_K_CHAR = 0,       // type `cp`
    KB_K_BACKSPACE,
    KB_K_DELETE,         // forward delete
    KB_K_ENTER,
    KB_K_TAB,
    KB_K_ESC,
    KB_K_LEFT,
    KB_K_RIGHT,
    KB_K_UP,
    KB_K_DOWN,
    KB_K_HOME,
    KB_K_END,
} kb_key_kind_t;

typedef struct { uint8_t kind; uint32_t cp; } kb_ev_t;

// The event queue the parsers write and the app drains. Single core, single
// thread (TinyUSB's callbacks run inside tuh_task(), called from the app loop),
// so no locking. Full = the newest event is dropped: the user sees it didn't
// type, rather than something earlier vanishing from the middle.
#define KB_EVQ_LEN 32
typedef struct { kb_ev_t ev[KB_EVQ_LEN]; uint8_t r, n; } kb_evq_t;

static inline void kb_evq_clear(kb_evq_t *q) { q->r = 0; q->n = 0; }

static inline bool kb_evq_push(kb_evq_t *q, uint8_t kind, uint32_t cp) {
    if (q->n >= KB_EVQ_LEN) return false;
    kb_ev_t *e = &q->ev[(q->r + q->n) % KB_EVQ_LEN];
    e->kind = kind;
    e->cp = cp;
    q->n++;
    return true;
}

static inline bool kb_evq_pop(kb_evq_t *q, kb_ev_t *out) {
    if (!q->n) return false;
    *out = q->ev[q->r];
    q->r = (uint8_t)((q->r + 1) % KB_EVQ_LEN);
    q->n--;
    return true;
}

// One keyboard's state: what it held last report, Caps Lock, the repeat.
typedef struct {
    uint8_t  prev[KB_HID_REPORT_LEN];
    bool     caps;
    uint8_t  rep_usage;        // the key repeating (0 = none)
    uint64_t rep_due;
} kb_hid_t;

static inline void kb_hid_reset(kb_hid_t *k) { memset(k, 0, sizeof(*k)); }

#define KB_MOD_CTRL  0x11
#define KB_MOD_SHIFT 0x22
#define KB_MOD_ALT   0x44
#define KB_MOD_GUI   0x88

// US layout, usages 0x1E..0x38 (after the letters): unshifted, shifted.
static const char kb_hid_us[][2] = {
    {'1','!'}, {'2','@'}, {'3','#'}, {'4','$'}, {'5','%'}, {'6','^'}, {'7','&'},   // 1E-24
    {'8','*'}, {'9','('}, {'0',')'},                                              // 25-27
    {0,0}, {0,0}, {0,0}, {0,0}, {' ',' '},                                        // 28-2C: Enter Esc Bksp Tab Space
    {'-','_'}, {'=','+'}, {'[','{'}, {']','}'}, {'\\','|'}, {'#','~'},            // 2D-32
    {';',':'}, {'\'','"'}, {'`','~'}, {',','<'}, {'.','>'}, {'/','?'},           // 33-38
};

// Usage -> event. False for keys that do nothing here (F-keys, modifiers,
// media keys...). `mods` is the report's modifier byte.
static bool kb_hid_map(const kb_hid_t *k, uint8_t u, uint8_t mods, kb_ev_t *out) {
    const bool shift = (mods & KB_MOD_SHIFT) != 0;
    out->cp = 0;
    if (u >= 0x04 && u <= 0x1D) {                                // a-z
        out->kind = KB_K_CHAR;
        out->cp = (uint32_t)('a' + (u - 0x04));
        if (shift != k->caps) out->cp -= 32;
        return true;
    }
    if (u >= 0x1E && u <= 0x38 && kb_hid_us[u - 0x1E][0]) {      // digits, space, punctuation
        out->kind = KB_K_CHAR;
        out->cp = (uint8_t)kb_hid_us[u - 0x1E][shift ? 1 : 0];
        return true;
    }
    switch (u) {
    case 0x28: case 0x58: out->kind = KB_K_ENTER;     return true;   // Enter, keypad Enter
    case 0x29:            out->kind = KB_K_ESC;       return true;
    case 0x2A:            out->kind = KB_K_BACKSPACE; return true;
    case 0x2B:            out->kind = KB_K_TAB;       return true;
    case 0x4A:            out->kind = KB_K_HOME;      return true;
    case 0x4C:            out->kind = KB_K_DELETE;    return true;
    case 0x4D:            out->kind = KB_K_END;       return true;
    case 0x4F:            out->kind = KB_K_RIGHT;     return true;
    case 0x50:            out->kind = KB_K_LEFT;      return true;
    case 0x51:            out->kind = KB_K_DOWN;      return true;
    case 0x52:            out->kind = KB_K_UP;        return true;
    case 0x54: out->kind = KB_K_CHAR; out->cp = '/'; return true;    // keypad
    case 0x55: out->kind = KB_K_CHAR; out->cp = '*'; return true;
    case 0x56: out->kind = KB_K_CHAR; out->cp = '-'; return true;
    case 0x57: out->kind = KB_K_CHAR; out->cp = '+'; return true;
    case 0x62: out->kind = KB_K_CHAR; out->cp = '0'; return true;
    case 0x63: out->kind = KB_K_CHAR; out->cp = '.'; return true;
    case 0x64: out->kind = KB_K_CHAR; out->cp = shift ? '|' : '\\'; return true;   // ISO key by L-Shift
    default: break;
    }
    if (u >= 0x59 && u <= 0x61) {                                // keypad 1-9
        out->kind = KB_K_CHAR;
        out->cp = (uint32_t)('1' + (u - 0x59));
        return true;
    }
    return false;
}

// Typing, not a chord: Shift is the only modifier that may be down.
static inline bool kb_hid_chord(uint8_t mods) {
    return (mods & (KB_MOD_CTRL | KB_MOD_ALT | KB_MOD_GUI)) != 0;
}

static inline bool kb_hid_held(const uint8_t *r, uint8_t u) {
    for (int i = 2; i < KB_HID_REPORT_LEN; i++) if (r[i] == u) return true;
    return false;
}

// One report. Every key that is down now and wasn't before is a press (in
// report order); the last of them becomes the repeating key. Caps Lock toggles
// on its press. A phantom-state report (more keys than it can carry: every
// slot 0x01, ErrorRollOver) is ignored whole, as the HID spec asks.
static void kb_hid_report(kb_hid_t *k, const uint8_t *r, uint64_t now, kb_evq_t *q) {
    if (r[2] == 0x01) return;
    const uint8_t mods = r[0];
    for (int i = 2; i < KB_HID_REPORT_LEN; i++) {
        const uint8_t u = r[i];
        if (u < 0x04 || kb_hid_held(k->prev, u)) continue;
        if (u == 0x39) { k->caps = !k->caps; continue; }         // Caps Lock
        kb_ev_t e;
        if (kb_hid_chord(mods) || !kb_hid_map(k, u, mods, &e)) continue;
        kb_evq_push(q, e.kind, e.cp);
        k->rep_usage = (e.kind == KB_K_ESC) ? 0 : u;              // Esc never repeats
        k->rep_due = now + KB_HID_REPEAT_DELAY_US;
    }
    // The repeating key let go (or a chord began): stop.
    if (k->rep_usage && (!kb_hid_held(r, k->rep_usage) || kb_hid_chord(mods))) k->rep_usage = 0;
    memcpy(k->prev, r, KB_HID_REPORT_LEN);
}

// Typematic repeat, once a loop. Re-maps with the modifiers as they are NOW,
// as a real keyboard does (hold 'a', press Shift: 'A's). Catches up at most a
// few repeats after a long stall rather than dumping a burst into the note.
static void kb_hid_tick(kb_hid_t *k, uint64_t now, kb_evq_t *q) {
    if (!k->rep_usage || now < k->rep_due) return;
    int burst = 0;
    while (now >= k->rep_due && burst < 3) {
        kb_ev_t e;
        if (!kb_hid_map(k, k->rep_usage, k->prev[0], &e)) { k->rep_usage = 0; return; }
        kb_evq_push(q, e.kind, e.cp);
        k->rep_due += KB_HID_REPEAT_US;
        burst++;
    }
    if (now >= k->rep_due) k->rep_due = now + KB_HID_REPEAT_US;   // dropped the backlog
}

#endif /* KB_HID_H */

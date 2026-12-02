#ifndef NOTES_KB_H
#define NOTES_KB_H

// ============================================================================
// notes_kb.h — the Notes on-screen keyboard's logic (docs/notes-app.md §5).
//
// Pure C like notes_model.h: no LVGL, no hardware, no clock of its own (the
// caller passes the time in). The app draws the tray from nk_state_t and feeds
// button levels in; everything the keyboard DOES goes out through one apply()
// callback as a note_op_t, so the editor and the folder-name field can each
// decide what an op means. Host-tested by tools/notes_host/run_tests.sh.
//
//  1 2 3   4 5 6   7 8 9   ← 0 →      four 3x1 number tiles  (tile row 0)
//  q w e   r t y   u i o   p ! ?      four 3x3 letter tiles  (tile row 1)
//  a s d   f g h   j k l   : ⏎ ↑
//  z x c   v b n   m , .   - ⇧ ↓
//
// Tile select: the D-pad moves between tiles (clamped), A goes into the tile on
// its centre key, B is backspace (hold repeats), Start is space. Key select:
// the D-pad moves inside the tile (clamped -- over-pressing is harmless, which
// is what lets you type without looking), A types the key and drops back to
// the ORIGIN tile (r t y / f g h / v b n) so every key always has the same
// path -- held, the key repeats -- B steps back out, Start types a space and
// drops back. The cursor keys ← → ↑ ↓ keep you in the tile, and holding A on
// them repeats. Either level: a Select TAP asks for the menu, Select HELD on
// its own closes the keyboard (§5.5).
// ============================================================================

#include "notes_model.h"

#define NK_REPEAT_DELAY_US (400ULL * 1000ULL)   // = MENU_NAV_REPEAT_DELAY_MS, the menus' hold feel
#define NK_REPEAT_US       (150ULL * 1000ULL)   // = MENU_NAV_REPEAT_MS
// A held letter repeats slower than backspace / the cursor keys: at 150 ms the
// characters ran away (Peter, 2026-12-01: "a bit too fast on the repeated
// characters"). The 400 ms wait before it starts is unchanged.
#define NK_REPEAT_TYPED_US (250ULL * 1000ULL)
// A held button that reads "released" for less than this is contact chatter,
// not a release: the hold carries on, and the bounce back is not a new press.
// This board's A contact is known to chatter (project_button_handoff_gate),
// and one bounce mid-hold used to cancel the repeat and restart its 400 ms wait.
// 40 ms covers a bounce seen across one 16-25 ms loop and stays under a
// thumb's release between quick taps (so rapid backspacing isn't merged).
// Any OTHER button pressed meanwhile ends the hold at once.
#define NK_CHATTER_US      (40ULL * 1000ULL)
// Select held on its own this long closes the keyboard (Peter, 2026-12-02).
// The same 450 ms as Music's Select-hold (SELECT_HOLD_JUMP_MS), so the two
// holds feel alike; well clear of a tap, which opens the menu.
#define NK_SELECT_HOLD_US  (450ULL * 1000ULL)

enum { NK_CHAR, NK_LEFT, NK_RIGHT, NK_UP, NK_DOWN, NK_ENTER, NK_SHIFT };
typedef struct { uint8_t kind; char ch; } nk_key_t;

#define NK_C(c) { NK_CHAR, (c) }
static const nk_key_t nk_num_tiles[4][3] = {
    { NK_C('1'), NK_C('2'), NK_C('3') },
    { NK_C('4'), NK_C('5'), NK_C('6') },
    { NK_C('7'), NK_C('8'), NK_C('9') },
    { { NK_LEFT, 0 }, NK_C('0'), { NK_RIGHT, 0 } },
};
static const nk_key_t nk_let_tiles[4][3][3] = {
    { { NK_C('q'), NK_C('w'), NK_C('e') }, { NK_C('a'), NK_C('s'), NK_C('d') },
      { NK_C('z'), NK_C('x'), NK_C('c') } },
    { { NK_C('r'), NK_C('t'), NK_C('y') }, { NK_C('f'), NK_C('g'), NK_C('h') },
      { NK_C('v'), NK_C('b'), NK_C('n') } },
    { { NK_C('u'), NK_C('i'), NK_C('o') }, { NK_C('j'), NK_C('k'), NK_C('l') },
      { NK_C('m'), NK_C(','), NK_C('.') } },
    { { NK_C('p'), NK_C('!'), NK_C('?') }, { NK_C(':'), { NK_ENTER, 0 }, { NK_UP, 0 } },
      { NK_C('-'), { NK_SHIFT, 0 }, { NK_DOWN, 0 } } },
};
#undef NK_C

#define NK_TILE_COLS   4
#define NK_ORIGIN_TR   1       // the r t y / f g h / v b n tile
#define NK_ORIGIN_TC   1

static inline int nk_tile_rows(int tr) { return tr == 0 ? 1 : 3; }

static inline const nk_key_t *nk_key_at(int tr, int tc, int kr, int kc) {
    return tr == 0 ? &nk_num_tiles[tc][kc] : &nk_let_tiles[tc][kr][kc];
}

// Shift (§5.4). ONCE = tapped: capitals AND the symbol layer, for one key.
// LOCK = tapped twice: capitals until tapped again (numbers stay numbers).
// AUTO = armed by itself at a sentence start: one capital letter, no symbols
// (a "3" at the start of a line must not become "#").
enum { NK_SHIFT_OFF, NK_SHIFT_ONCE, NK_SHIFT_LOCK, NK_SHIFT_AUTO };

typedef struct { bool up, down, left, right, a, b, start, select; } nk_input_t;   // true = held

typedef struct {
    bool       in_key;                  // false = tile select, true = inside a tile
    uint8_t    tr, tc;                  // the tile (row 0 = numbers, 1 = letters)
    uint8_t    kr, kc;                  // the key inside it
    uint8_t    shift;                   // NK_SHIFT_*
    bool       veto;                    // Shift tapped OFF an auto-arm here: don't re-arm here
    uint32_t   veto_line, veto_caret;
    bool       sel_spent;               // this Select press is neither a tap nor a hold any more
    uint64_t   sel_us;                  // when Select went down
    uint8_t    rep;                     // hold-repeat: 0 none, 1 = B backspace, 2 = A on a cursor
                                        // key, 3 = A still held after typing a key
    uint64_t   rep_due;
    uint32_t   rep_cp;                  // rep 3: what that key typed (0 = ⏎)
    uint8_t    rep_tr, rep_tc, rep_kr, rep_kc;   // rep 3: the key, to put the focus back on it
    bool       rep_live;                // rep 3: repeating has begun (the focus is back on the key)
    bool       rep_gap;                 // the held button reads released: chatter, or a real release?
    uint64_t   rep_gap_us;              // ...since when
    nk_input_t prev;
} nk_state_t;

// apply(): do one op on the host's text; true if it did anything.
typedef bool (*nk_apply_fn)(void *host, note_op_t op, uint32_t cp);

#define NK_OUT_KB    0x01   // the tray changed: redraw it
#define NK_OUT_TEXT  0x02   // the text or the caret changed: redraw the text
#define NK_OUT_MENU  0x04   // Select was tapped: open the menu
#define NK_OUT_HIDE  0x08   // Select was held on its own: close the keyboard

// What a character key types right now.
static uint32_t nk_key_cp(const nk_state_t *k, const nk_key_t *key) {
    uint32_t cp = (uint8_t)key->ch;
    bool letter = (cp >= 'a' && cp <= 'z');
    if (letter) return k->shift != NK_SHIFT_OFF ? cp - 32 : cp;
    return k->shift == NK_SHIFT_ONCE ? notes_kb_shift(cp) : cp;
}

static void nk_origin(nk_state_t *k) {
    k->in_key = false;
    k->tr = NK_ORIGIN_TR;
    k->tc = NK_ORIGIN_TC;
}

// Auto-capitals (§5.4): arm at a sentence start unless Shift was tapped off
// right here. A manual ONCE or LOCK is the user's and is left alone.
static void nk_auto(nk_state_t *k, const note_doc_t *d) {
    if (k->shift == NK_SHIFT_ONCE || k->shift == NK_SHIFT_LOCK) return;
    bool vetoed = k->veto && k->veto_line == d->cur && k->veto_caret == d->caret;
    k->shift = (!vetoed && note_autocap_here(d)) ? NK_SHIFT_AUTO : NK_SHIFT_OFF;
}

// The keyboard coming up: origin tile, Shift worked out for the caret.
static void nk_reset(nk_state_t *k, const note_doc_t *d, const nk_input_t *live) {
    memset(k, 0, sizeof(*k));
    nk_origin(k);
    k->prev = *live;                        // whatever is held now is not a fresh press
    k->sel_spent = live->select;            // nor is a Select released or held later
    nk_auto(k, d);
}

static void nk_shift_tap(nk_state_t *k, const note_doc_t *d) {
    switch (k->shift) {
    case NK_SHIFT_OFF:  k->shift = NK_SHIFT_ONCE; break;
    case NK_SHIFT_ONCE: k->shift = NK_SHIFT_LOCK; break;
    case NK_SHIFT_LOCK: k->shift = NK_SHIFT_OFF;  break;
    case NK_SHIFT_AUTO:                     // turn the auto-arm off, and keep it off here
        k->shift = NK_SHIFT_OFF;
        k->veto = true;
        k->veto_line = d->cur;
        k->veto_caret = d->caret;
        break;
    }
}

// The focused key, pressed. `repeating` = a held A firing again on a cursor key.
static int nk_press_key(nk_state_t *k, uint64_t now, const note_doc_t *d, nk_apply_fn apply, void *host,
                        bool repeating) {
    const nk_key_t *key = nk_key_at(k->tr, k->tc, k->kr, k->kc);
    int out = NK_OUT_KB;
    switch (key->kind) {
    case NK_CHAR:
    case NK_ENTER: {
        const uint32_t cp = (key->kind == NK_CHAR) ? nk_key_cp(k, key) : 0;
        if (cp ? apply(host, NOTE_OP_INSERT, cp) : apply(host, NOTE_OP_NEWLINE, 0)) out |= NK_OUT_TEXT;
        if (k->shift == NK_SHIFT_ONCE || k->shift == NK_SHIFT_AUTO) k->shift = NK_SHIFT_OFF;
        // Hold A to repeat the key (§5.2). The focus still jumps back to the
        // origin on the PRESS, so a tap is exactly as snappy as before; only
        // A still held after NK_REPEAT_DELAY_US brings it back onto this key
        // and repeats what it typed (the same character, even if Shift has
        // since dropped). Any other button before then cancels it, so typing
        // that rolls straight into the next D-pad press is untouched.
        k->rep = 3;
        k->rep_due = now + NK_REPEAT_DELAY_US;
        k->rep_gap = false;
        k->rep_live = false;
        k->rep_cp = cp;
        k->rep_tr = k->tr; k->rep_tc = k->tc; k->rep_kr = k->kr; k->rep_kc = k->kc;
        nk_origin(k);
        break;
    }
    case NK_SHIFT:
        nk_shift_tap(k, d);
        nk_origin(k);
        break;
    default: {                              // ← → ↑ ↓: stay in the tile, hold to repeat
        static const note_op_t ops[] = { [NK_LEFT] = NOTE_OP_LEFT, [NK_RIGHT] = NOTE_OP_RIGHT,
                                         [NK_UP] = NOTE_OP_UP, [NK_DOWN] = NOTE_OP_DOWN };
        if (apply(host, ops[key->kind], 0)) out |= NK_OUT_TEXT;
        if (!repeating) { k->rep = 2; k->rep_due = now + NK_REPEAT_DELAY_US; k->rep_gap = false; }
        break;
    }
    }
    nk_auto(k, d);
    return out;
}

static int nk_backspace(nk_state_t *k, const note_doc_t *d, nk_apply_fn apply, void *host) {
    int out = apply(host, NOTE_OP_BACKSPACE, 0) ? NK_OUT_TEXT | NK_OUT_KB : 0;
    nk_auto(k, d);
    return out | NK_OUT_KB;
}

// rep 3 firing: the first time, the focus goes back onto the held key.
static int nk_repeat_typed(nk_state_t *k, const note_doc_t *d, nk_apply_fn apply, void *host) {
    if (!k->rep_live) {
        k->rep_live = true;
        k->in_key = true;
        k->tr = k->rep_tr; k->tc = k->rep_tc; k->kr = k->rep_kr; k->kc = k->rep_kc;
    }
    int out = NK_OUT_KB;
    if (k->rep_cp ? apply(host, NOTE_OP_INSERT, k->rep_cp) : apply(host, NOTE_OP_NEWLINE, 0))
        out |= NK_OUT_TEXT;
    nk_auto(k, d);
    return out;
}

// A hold is over (the button really was released). A repeat that had moved
// the focus onto its key hands it back to the origin.
static int nk_end_hold(nk_state_t *k) {
    int out = 0;
    if (k->rep == 3 && k->rep_live) { nk_origin(k); out = NK_OUT_KB; }
    k->rep = 0;
    k->rep_gap = false;
    k->rep_live = false;
    return out;
}

// One loop's worth of input. `d` is the text the keyboard types into (read
// only, for auto-capitals); apply() changes it.
static int nk_step(nk_state_t *k, const nk_input_t *in, uint64_t now, const note_doc_t *d,
                   nk_apply_fn apply, void *host) {
#define NK_PRESS(f)   (in->f && !k->prev.f)
#define NK_RELEASE(f) (!in->f && k->prev.f)
    int out = 0;
    const bool up_e = NK_PRESS(up), down_e = NK_PRESS(down);
    const bool left_e = NK_PRESS(left), right_e = NK_PRESS(right);
    bool a_e = NK_PRESS(a), b_e = NK_PRESS(b);
    const bool start_e = NK_PRESS(start);

    // Hold-repeat: B backspacing in tile select, A on a cursor key, A still
    // held after typing a key. A "release" shorter than NK_CHATTER_US is a
    // bouncing contact: the hold goes on, and the button closing again is
    // swallowed rather than taken as a fresh press. Any other button ends the
    // hold where it stands (the focus stays wherever it's showing).
    if (k->rep) {
        const bool other = up_e || down_e || left_e || right_e || start_e || NK_PRESS(select) ||
                           (k->rep == 1 ? a_e : b_e);
        if (other) { k->rep = 0; k->rep_gap = false; k->rep_live = false; }
    }
    if (k->rep) {
        const bool held = (k->rep == 1) ? in->b : in->a;
        if (!held) {
            if (!k->rep_gap) { k->rep_gap = true; k->rep_gap_us = now; }
            else if (now - k->rep_gap_us >= NK_CHATTER_US) out |= nk_end_hold(k);
        } else if (k->rep_gap) {
            // Closed again. Measured now, so a loop that never ran during the
            // gap can't turn a real release into a "bounce".
            k->rep_gap = false;
            if (now - k->rep_gap_us >= NK_CHATTER_US) out |= nk_end_hold(k);   // WAS released: a new press
            else if (k->rep == 1) b_e = false;                                  // a bounce: the same hold
            else a_e = false;
        }
        if (k->rep && !k->rep_gap && now >= k->rep_due) {
            k->rep_due = now + (k->rep == 3 ? NK_REPEAT_TYPED_US : NK_REPEAT_US);
            if (k->rep == 1) out |= nk_backspace(k, d, apply, host);
            else if (k->rep == 2) out |= nk_press_key(k, now, d, apply, host, true);
            else out |= nk_repeat_typed(k, d, apply, host);
        }
    }

    // Select (§5.5): a TAP opens the menu, on release. HELD on its own for
    // NK_SELECT_HOLD_US it closes the keyboard -- at once, while still held,
    // like Music's Select-hold -- and the release after that is nothing. Any
    // other button held with it makes it neither (that button still does its
    // own thing below). A Select already down when the keyboard came up is
    // neither either (nk_reset).
    if (NK_PRESS(select)) { k->sel_spent = false; k->sel_us = now; }
    if (in->select && !k->sel_spent) {
        if (in->a || in->b || in->up || in->down || in->left || in->right || in->start) {
            k->sel_spent = true;
        } else if (now - k->sel_us >= NK_SELECT_HOLD_US) {
            k->sel_spent = true;
            k->prev = *in;
            return out | NK_OUT_HIDE;
        }
    }
    if (NK_RELEASE(select) && !k->sel_spent) out |= NK_OUT_MENU;

    if (!k->in_key) {
        if (up_e && k->tr > 0) { k->tr--; out |= NK_OUT_KB; }
        else if (down_e && k->tr < 1) { k->tr++; out |= NK_OUT_KB; }
        else if (left_e && k->tc > 0) { k->tc--; out |= NK_OUT_KB; }
        else if (right_e && k->tc < NK_TILE_COLS - 1) { k->tc++; out |= NK_OUT_KB; }
        else if (a_e) {
            k->in_key = true;
            k->kr = (uint8_t)(nk_tile_rows(k->tr) / 2);     // the centre key
            k->kc = 1;
            out |= NK_OUT_KB;
        } else if (b_e) {
            out |= nk_backspace(k, d, apply, host);
            k->rep = 1;
            k->rep_due = now + NK_REPEAT_DELAY_US;
            k->rep_gap = false;
        } else if (start_e) {
            if (apply(host, NOTE_OP_INSERT, ' ')) out |= NK_OUT_TEXT;
            nk_auto(k, d);
            out |= NK_OUT_KB;
        }
    } else {
        const int rows = nk_tile_rows(k->tr);
        if (up_e && k->kr > 0) { k->kr--; out |= NK_OUT_KB; }
        else if (down_e && k->kr < rows - 1) { k->kr++; out |= NK_OUT_KB; }
        else if (left_e && k->kc > 0) { k->kc--; out |= NK_OUT_KB; }
        else if (right_e && k->kc < 2) { k->kc++; out |= NK_OUT_KB; }
        else if (a_e) out |= nk_press_key(k, now, d, apply, host, false);
        else if (b_e) { k->in_key = false; k->rep = 0; k->rep_live = false; out |= NK_OUT_KB; }
        else if (start_e) {
            if (apply(host, NOTE_OP_INSERT, ' ')) out |= NK_OUT_TEXT;
            k->rep = 0;
            k->rep_live = false;
            nk_origin(k);
            nk_auto(k, d);
            out |= NK_OUT_KB;
        }
    }
    k->prev = *in;
    return out;
#undef NK_PRESS
#undef NK_RELEASE
}

#endif /* NOTES_KB_H */

// Host tests for kb_hid.h (the physical-keyboard parser). tools/kb_host/run_tests.sh.
#include <stdio.h>
#include "kb_hid.h"

static int fails, checks;
#define CHECK(c) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); } } while (0)

static kb_hid_t k;
static kb_evq_t q;

static void rpt(uint64_t t, uint8_t mods, uint8_t k0, uint8_t k1, uint8_t k2) {
    uint8_t r[8] = { mods, 0, k0, k1, k2, 0, 0, 0 };
    kb_hid_report(&k, r, t, &q);
}

// Drain the queue into a string of chars; specials become <B> <E> etc.
static const char *drain(void) {
    static char s[256];
    size_t n = 0;
    kb_ev_t e;
    while (kb_evq_pop(&q, &e) && n < sizeof(s) - 4) {
        switch (e.kind) {
        case KB_K_CHAR:      s[n++] = (char)e.cp; break;
        case KB_K_BACKSPACE: s[n++] = '<'; s[n++] = 'B'; s[n++] = '>'; break;
        case KB_K_ENTER:     s[n++] = '<'; s[n++] = 'E'; s[n++] = '>'; break;
        case KB_K_ESC:       s[n++] = '<'; s[n++] = 'X'; s[n++] = '>'; break;
        case KB_K_LEFT:      s[n++] = '<'; s[n++] = 'L'; s[n++] = '>'; break;
        case KB_K_RIGHT:     s[n++] = '<'; s[n++] = 'R'; s[n++] = '>'; break;
        case KB_K_UP:        s[n++] = '<'; s[n++] = 'U'; s[n++] = '>'; break;
        case KB_K_DOWN:      s[n++] = '<'; s[n++] = 'D'; s[n++] = '>'; break;
        case KB_K_TAB:       s[n++] = '<'; s[n++] = 'T'; s[n++] = '>'; break;
        case KB_K_DELETE:    s[n++] = '<'; s[n++] = 'd'; s[n++] = '>'; break;
        case KB_K_HOME:      s[n++] = '<'; s[n++] = 'h'; s[n++] = '>'; break;
        case KB_K_END:       s[n++] = '<'; s[n++] = 'e'; s[n++] = '>'; break;
        }
    }
    s[n] = 0;
    return s;
}

#define EQ(a, b) CHECK(strcmp((a), (b)) == 0)
#define MS 1000ULL

int main(void) {
    // Letters, Shift, release.
    kb_hid_reset(&k); kb_evq_clear(&q);
    rpt(0, 0, 0x0B, 0, 0);            // h
    rpt(10 * MS, 0, 0, 0, 0);
    rpt(20 * MS, 0x02, 0x0C, 0, 0);   // LShift+i
    rpt(30 * MS, 0x00, 0, 0, 0);
    rpt(40 * MS, 0x20, 0x1E, 0, 0);   // RShift+1
    rpt(50 * MS, 0, 0, 0, 0);
    EQ(drain(), "hI!");

    // Rollover: second key pressed while the first is held -> both, in order,
    // and the held first one doesn't type again.
    rpt(0, 0, 0x04, 0, 0);            // a
    rpt(5 * MS, 0, 0x04, 0x05, 0);    // a+b
    rpt(10 * MS, 0, 0x05, 0, 0);      // a up
    rpt(15 * MS, 0, 0, 0, 0);
    EQ(drain(), "ab");

    // Caps Lock: letters only; Shift inverts it; digits unaffected.
    kb_hid_reset(&k);
    rpt(0, 0, 0x39, 0, 0); rpt(1, 0, 0, 0, 0);       // Caps on
    rpt(2, 0, 0x04, 0, 0); rpt(3, 0, 0, 0, 0);       // A
    rpt(4, 0x02, 0x04, 0, 0); rpt(5, 0, 0, 0, 0);    // Shift+a -> a
    rpt(6, 0, 0x1F, 0, 0); rpt(7, 0, 0, 0, 0);       // 2
    rpt(8, 0, 0x39, 0, 0); rpt(9, 0, 0, 0, 0);       // Caps off
    rpt(10, 0, 0x04, 0, 0); rpt(11, 0, 0, 0, 0);     // a
    EQ(drain(), "Aa2a");

    // Specials and punctuation.
    kb_hid_reset(&k);
    const uint8_t seq[] = { 0x28, 0x2A, 0x29, 0x50, 0x4F, 0x52, 0x51, 0x2B, 0x4C, 0x4A, 0x4D,
                            0x2C, 0x2D, 0x2F, 0x30, 0x33, 0x34, 0x36, 0x37, 0x38, 0x58, 0x59, 0x62 };
    for (size_t i = 0; i < sizeof(seq); i++) { rpt(i * 2, 0, seq[i], 0, 0); rpt(i * 2 + 1, 0, 0, 0, 0); }
    EQ(drain(), "<E><B><X><L><R><U><D><T><d><h><e> -[];',./<E>10");
    rpt(0, 0x02, 0x2F, 0, 0); rpt(1, 0, 0, 0, 0);    // {
    rpt(2, 0x02, 0x34, 0, 0); rpt(3, 0, 0, 0, 0);    // "
    rpt(4, 0x02, 0x38, 0, 0); rpt(5, 0, 0, 0, 0);    // ?
    EQ(drain(), "{\"?");

    // Chords type nothing; F-keys / media do nothing.
    rpt(0, 0x01, 0x06, 0, 0); rpt(1, 0, 0, 0, 0);    // Ctrl+c
    rpt(2, 0x08, 0x19, 0, 0); rpt(3, 0, 0, 0, 0);    // GUI+v
    rpt(4, 0x40, 0x04, 0, 0); rpt(5, 0, 0, 0, 0);    // RAlt+a
    rpt(6, 0, 0x3A, 0, 0);    rpt(7, 0, 0, 0, 0);    // F1
    EQ(drain(), "");

    // ErrorRollOver report is ignored whole (no presses, no releases).
    rpt(0, 0, 0x04, 0, 0);
    uint8_t ovf[8] = { 0, 0, 1, 1, 1, 1, 1, 1 };
    kb_hid_report(&k, ovf, 1, &q);
    rpt(2, 0, 0x04, 0, 0);             // still held: not a new press
    rpt(3, 0, 0, 0, 0);
    EQ(drain(), "a");

    // Typematic: nothing before the delay, then one per period; stops on release.
    kb_hid_reset(&k); kb_evq_clear(&q);
    rpt(0, 0, 0x07, 0, 0);             // d
    kb_hid_tick(&k, 400 * MS, &q);
    EQ(drain(), "d");
    kb_hid_tick(&k, 450 * MS, &q);
    kb_hid_tick(&k, 470 * MS, &q);     // not due yet
    kb_hid_tick(&k, 490 * MS, &q);
    kb_hid_tick(&k, 530 * MS, &q);
    EQ(drain(), "ddd");
    rpt(540 * MS, 0x02, 0x07, 0, 0);   // Shift joins mid-repeat
    kb_hid_tick(&k, 570 * MS, &q);
    EQ(drain(), "D");
    rpt(580 * MS, 0, 0, 0, 0);         // release
    kb_hid_tick(&k, 2000 * MS, &q);
    EQ(drain(), "");

    // A long stall catches up 3 at most, then carries on from now.
    rpt(0, 0, 0x2A, 0, 0);             // Backspace held
    kb_hid_tick(&k, 5000 * MS, &q);
    EQ(drain(), "<B><B><B><B>");
    kb_hid_tick(&k, 5030 * MS, &q);
    EQ(drain(), "");
    kb_hid_tick(&k, 5040 * MS, &q);
    EQ(drain(), "<B>");
    rpt(5050 * MS, 0, 0, 0, 0);

    // Rolling to a second key moves the repeat onto it; releasing the FIRST
    // key leaves the second repeating.
    rpt(0, 0, 0x04, 0, 0);             // a
    rpt(100 * MS, 0, 0x04, 0x05, 0);   // b too
    rpt(200 * MS, 0, 0x05, 0, 0);      // a up
    kb_hid_tick(&k, 560 * MS, &q);
    EQ(drain(), "abb");
    rpt(600 * MS, 0, 0, 0, 0);

    // Esc never repeats; a chord stops a repeat.
    rpt(0, 0, 0x29, 0, 0);
    kb_hid_tick(&k, 2000 * MS, &q);
    EQ(drain(), "<X>");
    rpt(2001 * MS, 0, 0, 0, 0);
    rpt(0, 0, 0x04, 0, 0);
    rpt(10 * MS, 0x01, 0x04, 0, 0);    // Ctrl joins
    kb_hid_tick(&k, 2000 * MS, &q);
    EQ(drain(), "a");
    rpt(2001 * MS, 0, 0, 0, 0);

    // Queue full: the newest is dropped, the order kept.
    kb_evq_clear(&q);
    for (int i = 0; i < KB_EVQ_LEN + 5; i++) CHECK(kb_evq_push(&q, KB_K_CHAR, 'a' + (i % 26)) == (i < KB_EVQ_LEN));
    const char *s = drain();
    CHECK(strlen(s) == KB_EVQ_LEN && s[0] == 'a' && s[KB_EVQ_LEN - 1] == 'a' + ((KB_EVQ_LEN - 1) % 26));

    printf("%d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}

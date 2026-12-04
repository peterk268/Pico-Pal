// FAAD2 out-of-memory test. RP2350-GBC, GPLv3.
//
//   test_oom <in.m4a>
//
// FAAD2 and its shim are compiled with oom.h, which routes malloc / calloc /
// free through the counters here. Run once to count the allocations an open +
// six packets make, then once per allocation with exactly that one failing.
// The shim must return NULL or 0 frames, never crash (ASan), and free
// everything it allocated. Packets come from the file through inc/m4a.h, whose
// own allocations are not counted (it is compiled without oom.h).
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "ff.h"
#include "m4a.h"

static long g_count, g_fail_at = -1, g_live;
static size_t g_largest;   // biggest single block: the heap hole the decoder needs
void *oom_malloc(size_t n) { if (++g_count == g_fail_at) return NULL; void *p = malloc(n); if (p) g_live++; if (n > g_largest) g_largest = n; return p; }
void *oom_calloc(size_t a, size_t b) { if (++g_count == g_fail_at) return NULL; void *p = calloc(a, b); if (p) g_live++; if (a * b > g_largest) g_largest = a * b; return p; }
void oom_free(void *p) { if (p) { g_live--; free(p); } }

#define NPKT 6
static uint8_t *s_pkt[NPKT];
static uint32_t s_len[NPKT];
static int16_t s_pcm[1024 * 2];

static void run(long fail_at, uint32_t rate, uint32_t chans, int *created, uint32_t *frames)
{
    g_count = 0; g_fail_at = fail_at; g_live = 0;
    aac_ctx *c = aac_create(rate, chans);
    *created = c != NULL; *frames = 0;
    if (c) {
        for (int i = 0; i < NPKT; i++) *frames += aac_decode(c, s_pkt[i], s_len[i], s_pcm);
        aac_destroy(c);
    }
}

int main(int argc, char **argv)
{
    if (argc < 2) { fprintf(stderr, "usage: test_oom <in.m4a>\n"); return 2; }
    FIL f; struct stat st;
    if (stat(argv[1], &st) != 0 || !(f.fp = fopen(argv[1], "rb"))) { perror(argv[1]); return 2; }
    f.size = (FSIZE_t)st.st_size;
    static m4a_t m;
    if (!m4a_open(&m, &f)) { printf("FAIL open %s\n", argv[1]); return 1; }
    uint32_t rate = m.sample_rate, chans = m.channels;
    for (int i = 0; i < NPKT; i++) {                      // the file's first packets, raw
        s_len[i] = m4a_size_of(&m, m.cur_sample);
        if (!m4a_fetch_packet(&m, m.cur_offset, s_len[i])) { printf("FAIL read\n"); return 1; }
        s_pkt[i] = malloc(s_len[i]);
        memcpy(s_pkt[i], m.pkt_buf, s_len[i]);
        m4a_cursor_advance(&m, s_len[i]);
    }
    m4a_close(&m); fclose(f.fp);

    int created; uint32_t frames;
    run(-1, rate, chans, &created, &frames);
    long total = g_count;
    int bad = !created || frames != NPKT * 1024 || g_live != 0;
    printf("no failure: %ld allocations, largest %zu B, created %d, %u frames, %ld left allocated\n", total, g_largest, created, frames, g_live);
    for (long k = 1; k <= total; k++) {
        run(k, rate, chans, &created, &frames);
        printf("  fail allocation %2ld: created %d, %5u frames, %ld left allocated%s\n", k, created, frames, g_live,
               g_live ? "  <-- LEAK" : "");
        if (g_live) bad++;
    }
    for (int i = 0; i < NPKT; i++) free(s_pkt[i]);
    printf(bad ? "FAIL out-of-memory test\n" : "ok   out-of-memory test\n");
    return bad ? 1 : 0;
}

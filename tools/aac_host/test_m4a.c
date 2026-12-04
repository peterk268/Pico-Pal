// AAC host test: the real inc/m4a.h + the FAAD2 shim (ext/faad2), over a
// stdio stand-in for FatFs (stub/ff.h). RP2350-GBC, GPLv3.
//
//   test_m4a <in.m4a> <out.pcm>
//
// Decodes the whole file to <out.pcm> (int16, interleaved), then seeks into the
// middle of packets and checks the audio read after each seek against the
// whole-file decode. Exit 1 on an open failure or an inexact seek.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "ff.h"
#include "m4a.h"

int main(int argc, char **argv)
{
    if (argc < 3) { fprintf(stderr, "usage: test_m4a <in.m4a> <out.pcm>\n"); return 2; }
    FIL f; struct stat st;
    if (stat(argv[1], &st) != 0 || !(f.fp = fopen(argv[1], "rb"))) { perror(argv[1]); return 2; }
    f.size = (FSIZE_t)st.st_size;

    static m4a_t m;
    if (!m4a_open(&m, &f)) { printf("FAIL open %s\n", argv[1]); return 1; }
    uint32_t ch = m.channels;
    size_t cap = (size_t)(m.sample_count + 2) * m.frames_per_packet, n = 0;
    int16_t *all = malloc(cap * ch * sizeof(int16_t));
    for (;;) {
        if (n + 4096 > cap) break;
        uint64_t got = m4a_read_pcm_frames_s16(&m, 4096, all + n * ch);
        if (!got) break;
        n += got;
    }
    FILE *o = fopen(argv[2], "wb");
    if (!o) { perror(argv[2]); return 2; }
    fwrite(all, 2 * ch, n, o); fclose(o);
    printf("%s: %u Hz, %u ch, %u packets, %zu frames (%.2f s)\n", argv[1], m.sample_rate, ch,
           m.sample_count, n, (double)n / m.sample_rate);

    // Seek into the middle of packets. Neither decoder pre-rolls after a seek, so
    // the packet decoded at the seek point overlaps with stale state: compare from
    // 2048 frames on, against the whole-file decode at the same frame.
    int bad = 0;
    uint64_t targets[] = { 1000, n / 3 + 517, n / 2, n - 20000 };
    int16_t *buf = malloc(8192 * ch * sizeof(int16_t));
    for (int t = 0; t < 4; t++) {
        if (!m4a_seek_to_pcm_frame(&m, targets[t])) { printf("  FAIL seek %llu\n", (unsigned long long)targets[t]); bad++; continue; }
        uint64_t got = m4a_read_pcm_frames_s16(&m, 8192, buf);
        int mx = 0;
        for (uint64_t i = 2048; i < got; i++)
            for (uint32_t c = 0; c < ch; c++) {
                int e = abs(buf[i * ch + c] - all[(targets[t] + i) * ch + c]);
                if (e > mx) mx = e;
            }
        int ok = got == 8192 && mx == 0;
        printf("  %s seek to %llu: read %llu, max diff from the whole-file decode %d\n", ok ? "ok  " : "FAIL",
               (unsigned long long)targets[t], (unsigned long long)got, mx);
        bad += !ok;
    }
    m4a_close(&m); fclose(f.fp); free(all); free(buf);
    return bad ? 1 : 0;
}

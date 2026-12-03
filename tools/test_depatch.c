// Offline harness for the repro de-patch engine in sd.h.
//
// Compiles the repro_* functions VERBATIM out of sd.h -- extracted by
// test_depatch.sh, never copy-pasted -- and prints the patch list so it can be
// diffed against `tools/repro_analyze.py --depatch`, which is the reference.
//
// Why this exists: the Python tool is where the detection rules were MEASURED
// against real dumps and real clean ROMs, and its output is what was confirmed
// saving in an emulator. The console carries a C port of the same rules. If the
// two drift, the hardware silently starts writing ROMs that nobody validated.
// This harness is the thing that catches that, and it is cheap to run.
//
// Build and run via tools/test_depatch.sh.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>

// sd.h calls this inside its long scans; irrelevant off-target.
static void watchdog_update(void) { }

#include "extracted.inc"

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: test_depatch ROM\n"); return 2; }

    FILE *fh = fopen(argv[1], "rb");
    if (!fh) { perror(argv[1]); return 2; }
    fseek(fh, 0, SEEK_END);
    long size = ftell(fh);
    fseek(fh, 0, SEEK_SET);
    uint8_t *img = (uint8_t *)malloc(size);
    if (!img || fread(img, 1, size, fh) != (size_t)size) {
        fprintf(stderr, "read failed\n");
        return 2;
    }
    fclose(fh);

    repro_patch_t p[REPRO_MAX_PATCHES];
    const int n = repro_scan_patches(img, (uint32_t)size, p, REPRO_MAX_PATCHES);
    printf("patches %d\n", n);
    for (int i = 0; i < n; i++) {
        printf("%08lX %u ", (unsigned long)p[i].off, p[i].len);
        for (int b = 0; b < p[i].len; b++) printf("%02X", p[i].was[b]);
        printf(" ");
        for (int b = 0; b < p[i].len; b++) printf("%02X", p[i].now[b]);
        printf("\n");
    }

    // Idempotency: applying the patches must leave a second scan with nothing
    // to do. This is the check that caught the manufactured `00 CD 00 6n 00`
    // shapes on the Red repro -- our own NOPs creating what looks like a fresh
    // patch site. See docs/cart-batteryless-saves.md §5c.
    for (int i = 0; i < n; i++) memcpy(img + p[i].off, p[i].now, p[i].len);
    printf("second-pass %d\n", repro_scan_patches(img, (uint32_t)size, p, REPRO_MAX_PATCHES));

    free(img);
    return 0;
}

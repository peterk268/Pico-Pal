#ifndef STACK_PROBE_H
#define STACK_PROBE_H

// ============================================================================
// Stack high-water probe (debug utility, disabled by default).
//
// Paints both core stacks with a sentinel, then reports the peak (high-water)
// usage per core. Use it to tell a REAL stack overflow (usage climbs toward 8 KB)
// apart from memory corruption tripping the PICO_USE_STACK_GUARDS guard (usage
// stays flat while it still faults).
//
// Enable by defining STACK_PROBE_DEBUG=1 (build flag, or `#define` before the
// include). When off, both calls compile to nothing.
//
// Usage:
//   stack_probe_paint();                 // once, early, while SP is shallow
//   ...
//   stack_probe_report("tag");           // anywhere; prints peak usage per core
//
// core0 is measured precisely (its whole free region is painted below the SP at
// paint time). core1's lower STACK_PROBE_C1_WIN bytes are watched — its normal
// work lives near the top of its stack, so any disturbance in that window means
// core1 is growing toward its guard. Call stack_probe_report() after each wake /
// each iteration to see whether usage ACCUMULATES across cycles.
//
// Stack layout comes from linker_custom.ld (two adjacent 8 KB regions). Override
// the STACK_PROBE_C0/C1_* macros if that layout changes. PICO_USE_STACK_GUARDS
// reserves the bottom of each stack, so we skip STACK_PROBE_GUARD bytes above the
// bottom to avoid faulting on the paint/scan.
// ============================================================================

#ifndef STACK_PROBE_DEBUG
#define STACK_PROBE_DEBUG 0
#endif

#if STACK_PROBE_DEBUG
#include <stdint.h>
#include <stdio.h>

#ifndef STACK_PROBE_SENT
#define STACK_PROBE_SENT   0xA5A5A5A5u
#endif
// Core stack regions (linker_custom.ld: two adjacent 8 KB regions, grow down).
#ifndef STACK_PROBE_C0_BOT
#define STACK_PROBE_C0_BOT 0x2007E000u   // core0 stack: [bot, top)
#define STACK_PROBE_C0_TOP 0x20080000u
#endif
#ifndef STACK_PROBE_C1_BOT
#define STACK_PROBE_C1_BOT 0x2007C000u   // core1 stack: [bot, top)
#define STACK_PROBE_C1_TOP 0x2007E000u
#endif
#ifndef STACK_PROBE_GUARD
#define STACK_PROBE_GUARD  0x100u        // skip the MPU stack-guard region at the bottom
#endif
#ifndef STACK_PROBE_C1_WIN
#define STACK_PROBE_C1_WIN 0x1800u       // paint core1's lower 6 KB (top 2 KB left live)
#endif

static inline uint32_t stack_probe_sp(void) {
    uint32_t sp; __asm volatile ("mov %0, sp" : "=r"(sp)); return sp;
}

// Paint the FREE region of both stacks with the sentinel. Call once, early, while
// SP is shallow so we cover almost the whole free region.
static inline void stack_probe_paint(void) {
    uint32_t sp = stack_probe_sp();
    // Core0: paint below the current SP, leaving a margin so a nested IRQ mid-paint
    // isn't clobbered.
    for (uint32_t a = STACK_PROBE_C0_BOT + STACK_PROBE_GUARD; a + 0x200 < sp; a += 4)
        *(volatile uint32_t *)a = STACK_PROBE_SENT;
    // Core1: paint its lower window. core1's live work stays in its top ~1 KB, so
    // this window is untouched unless core1 grows toward its guard — safe to paint
    // while core1 runs, and exactly where an overflow shows.
    for (uint32_t a = STACK_PROBE_C1_BOT + STACK_PROBE_GUARD; a < STACK_PROBE_C1_BOT + STACK_PROBE_C1_WIN; a += 4)
        *(volatile uint32_t *)a = STACK_PROBE_SENT;
}

// Scan up from each stack bottom to the first overwritten word = deepest reached.
static inline void stack_probe_report(const char *tag) {
    uint32_t a = STACK_PROBE_C0_BOT + STACK_PROBE_GUARD;
    while (a < STACK_PROBE_C0_TOP && *(volatile uint32_t *)a == STACK_PROBE_SENT) a += 4;
    uint32_t c0_used = STACK_PROBE_C0_TOP - a, c0_free = a - STACK_PROBE_C0_BOT;

    uint32_t b = STACK_PROBE_C1_BOT + STACK_PROBE_GUARD;
    while (b < STACK_PROBE_C1_BOT + STACK_PROBE_C1_WIN && *(volatile uint32_t *)b == STACK_PROBE_SENT) b += 4;

    unsigned cap = (unsigned)(STACK_PROBE_C0_TOP - STACK_PROBE_C0_BOT);
    if (b >= STACK_PROBE_C1_BOT + STACK_PROBE_C1_WIN)
        printf("[STACK %s] core0 used=%u free=%u/%u | core1 used<%u (window clean)\n",
               tag, (unsigned)c0_used, (unsigned)c0_free, cap,
               (unsigned)(STACK_PROBE_C1_TOP - (STACK_PROBE_C1_BOT + STACK_PROBE_C1_WIN)));
    else
        printf("[STACK %s] core0 used=%u free=%u/%u | core1 used~%u reached=0x%08x (guard 0x%08x)\n",
               tag, (unsigned)c0_used, (unsigned)c0_free, cap,
               (unsigned)(STACK_PROBE_C1_TOP - b), (unsigned)b, (unsigned)STACK_PROBE_C1_BOT);
}
#else
static inline void stack_probe_paint(void) {}
static inline void stack_probe_report(const char *tag) { (void)tag; }
#endif

#endif /* STACK_PROBE_H */

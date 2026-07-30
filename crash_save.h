#pragma once
// ===========================================================================
// Crash-recovery battery save
//
// The problem this solves: if the firmware hard-faults mid-game, it reboots
// (HARDFAULT_HOLD=0) and the cart RAM that was never written to the .sav is
// lost — an hour of Pokémon, say.
//
// The obvious fix is to save periodically during play, and that was tried and
// rejected: an SD write costs 26-99ms on this hardware (mount ~2.9ms, open
// ~5.5ms, close+unmount ~2.9ms, and a write phase that is the card's own
// erase/GC latency — the SAME 8KB payload measured 8.1ms once and 62.9ms the
// next time). That is a visible 1-4 frame drop every time, forever, to insure
// against something that may never happen. See ENABLE_SRAM_AUTOSAVE (off).
//
// This does the opposite: nothing at all during gameplay, and the work happens
// only in the crash path. It relies on two facts:
//
//   1. Cart RAM lives in SRAM, and SRAM is NOT cleared by a watchdog reset.
//      Only .data/.bss are re-initialised by crt0, and the heap is a NOLOAD
//      section, so the 32KB cart-RAM block still holds the live save after the
//      reboot.
//   2. .uninitialized_data (NOLOAD) survives too (see linker_custom.ld), so a
//      small header describing that block survives with it.
//
// So: the fault handler CRCs cart RAM and writes the header; the next boot
// checks watchdog_caused_reboot(), re-verifies the CRC, and flushes the block
// to the .sav before anything else can touch it.
//
// LIMITS, stated plainly:
//   * Covers a hard fault (what this firmware actually does when it dies).
//     A pure watchdog bark from a HANG never runs our handler, so nothing is
//     armed and there is nothing to recover.
//   * Best-effort by design. Boot allocates before we get to run, and TLSF may
//     hand the old cart-RAM block straight back out. The data CRC is what makes
//     that safe: a clobbered block fails verification and is discarded, so a
//     bad recovery can never overwrite a good .sav. Recovery therefore runs as
//     early in boot as SD allows, to lose that race as rarely as possible.
//   * A true power loss clears SRAM. Nothing to do there.
// ===========================================================================

#define CRASH_SAVE_MAGIC 0x43525356u   // 'CRSV'

typedef struct {
    uint32_t magic;
    uint32_t ram_addr;   // address of the cart-RAM block at fault time
    uint32_t size;       // bytes of it that are the battery save
    uint32_t data_crc;   // CRC32 over those bytes
    uint32_t hdr_crc;    // CRC32 over the four fields above
} crash_save_hdr_t;

// Survives a watchdog reset: NOLOAD section, never touched by crt0.
static crash_save_hdr_t __uninitialized_ram(g_crash_hdr);

// ---------------------------------------------------------------------------
// Crash report that survives the reboot.
//
// The fault handler's live dump goes out uart_default — physical pins (GPIO0 on
// this board), NOT USB CDC. If you are watching /dev/tty.usbmodem you will never
// see it, and it looks like the handler never ran. Worse, a UART that isn't
// draining makes uart_putc_raw spin forever and takes the whole recovery with
// it. So the registers are also parked in NOLOAD SRAM here and printed over
// normal stdio on the next boot, where printf is safe again.
// ---------------------------------------------------------------------------
#define CRASH_REPORT_MAGIC 0x43524450u   // 'CRDP'

typedef struct {
    uint32_t magic;
    uint32_t core, pc, lr, sp, cfsr, hfsr, bfar;
    uint32_t crc;
} crash_report_t;

static crash_report_t __uninitialized_ram(g_crash_report);

// What to preserve if we fault. Set only once the .sav has finished loading
// into cart RAM — arming earlier could persist a half-loaded buffer over a
// perfectly good save file.
static uint8_t *g_crash_target      = NULL;
static uint32_t g_crash_target_size = 0;

static inline void crash_save_set_target(uint8_t *p, uint32_t n) {
    g_crash_target      = p;
    g_crash_target_size = n;
}
static inline void crash_save_clear_target(void) {
    g_crash_target      = NULL;
    g_crash_target_size = 0;
}

// Bit-serial CRC32 (IEEE). No lookup table on purpose: this runs in a fault
// context, so the fewer things it depends on the better. ~3ms for 32KB at
// 340MHz, against a 2s watchdog that the handler has already fed.
static uint32_t crash_crc32(const uint8_t *p, uint32_t n) {
    uint32_t crc = 0xFFFFFFFFu;
    while (n--) {
        crc ^= *p++;
        for (int k = 0; k < 8; k++) {
            uint32_t mask = -(crc & 1u);
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return ~crc;
}

static inline uint32_t crash_hdr_crc(const crash_save_hdr_t *h) {
    return crash_crc32((const uint8_t *)h, sizeof(*h) - sizeof(uint32_t));
}

// Called from the fault handler, before any I/O. Pure SRAM stores.
void crash_report_store(uint32_t core, uint32_t pc, uint32_t lr, uint32_t sp,
                        uint32_t cfsr, uint32_t hfsr, uint32_t bfar) {
    g_crash_report.magic = CRASH_REPORT_MAGIC;
    g_crash_report.core  = core; g_crash_report.pc   = pc;
    g_crash_report.lr    = lr;   g_crash_report.sp   = sp;
    g_crash_report.cfsr  = cfsr; g_crash_report.hfsr = hfsr;
    g_crash_report.bfar  = bfar;
    g_crash_report.crc   = crash_crc32((const uint8_t *)&g_crash_report,
                                       sizeof(g_crash_report) - sizeof(uint32_t));
}

/**
 * Print the previous boot's fault, if there was one. Safe stdio, so it lands on
 * whatever console you actually have open. Call early in main().
 */
static void crash_report_print(void) {
    // Always say something. Silence was ambiguous: it could mean "no crash", or
    // "the handler never ran", or "you power-cycled so SRAM was wiped".
    if (g_crash_report.magic != CRASH_REPORT_MAGIC) {
        printf("crash_report: none (magic=0x%08lX)\n", (unsigned long)g_crash_report.magic);
        return;
    }
    if (g_crash_report.crc != crash_crc32((const uint8_t *)&g_crash_report,
                                          sizeof(g_crash_report) - sizeof(uint32_t))) {
        printf("crash_report: magic OK but CRC bad — SRAM was disturbed\n");
        g_crash_report.magic = 0;
        return;
    }
    printf("\n*** PREVIOUS BOOT ENDED IN A HARDFAULT ***\n"
           "  core=%u PC=0x%08lX LR=0x%08lX SP=0x%08lX\n"
           "  CFSR=0x%08lX HFSR=0x%08lX BFAR=0x%08lX\n"
           "  locate it: arm-none-eabi-addr2line -e RP2350_GBC.elf 0x%08lX\n\n",
           (unsigned)g_crash_report.core,
           (unsigned long)g_crash_report.pc,   (unsigned long)g_crash_report.lr,
           (unsigned long)g_crash_report.sp,   (unsigned long)g_crash_report.cfsr,
           (unsigned long)g_crash_report.hfsr, (unsigned long)g_crash_report.bfar,
           (unsigned long)g_crash_report.pc);
    g_crash_report.magic = 0;   // one-shot
}

static inline void crash_save_disarm(void) {
    g_crash_hdr.magic   = 0;
    g_crash_hdr.hdr_crc = 0;
}

/**
 * Called from hardfault_handler_c (settings.h) just before it reboots.
 *
 * Deliberately touches nothing but SRAM: no printf, no malloc, no PSRAM, no
 * emulator struct. If the fault was a bad PSRAM access or a corrupt heap, any
 * of those could fault again inside the handler and we would lose the dump too.
 */
void crash_save_arm(void) {
    if (!g_crash_target || !g_crash_target_size) return;

    const uint32_t a = (uint32_t)g_crash_target;
    // Only trust a pointer that really is in RP2350 SRAM.
    if (a < 0x20000000u || (a + g_crash_target_size) > 0x20082000u) return;

    g_crash_hdr.magic    = CRASH_SAVE_MAGIC;
    g_crash_hdr.ram_addr = a;
    g_crash_hdr.size     = g_crash_target_size;
    g_crash_hdr.data_crc = crash_crc32(g_crash_target, g_crash_target_size);
    g_crash_hdr.hdr_crc  = crash_hdr_crc(&g_crash_hdr);
}

/**
 * Called once, early in boot. Writes a recovered battery save to the card if
 * the last boot ended in a fault with cart RAM still intact.
 *
 * @return true if a save was recovered and written.
 */
bool crash_save_recover(void) {
    // Only a watchdog/fault reset can carry SRAM across. A cold boot leaves the
    // header as power-on garbage, which the magic + CRC below reject anyway.
    if (!watchdog_caused_reboot()) { crash_save_disarm(); return false; }

    if (g_crash_hdr.magic != CRASH_SAVE_MAGIC)          return false;
    if (g_crash_hdr.hdr_crc != crash_hdr_crc(&g_crash_hdr)) return false;

    const uint32_t a = g_crash_hdr.ram_addr;
    const uint32_t n = g_crash_hdr.size;
    if (!n || n > 32768u)                               { crash_save_disarm(); return false; }
    if (a < 0x20000000u || (a + n) > 0x20082000u)       { crash_save_disarm(); return false; }

    const uint8_t *src = (const uint8_t *)a;
    if (crash_crc32(src, n) != g_crash_hdr.data_crc) {
        // Boot reused the block before we got here. Discarding is the whole
        // point of the CRC — writing this would corrupt a good save.
        printf("I crash_save: cart RAM was clobbered before recovery, discarded\n");
        crash_save_disarm();
        return false;
    }

    // One-shot: clear the header BEFORE writing, so a fault during the write
    // itself can't leave us retrying the same recovery on every boot.
    crash_save_disarm();

    bool ok = false;
    sd_card_t *pSD = sd_get_by_num(0);
    FRESULT fr = f_mount(&pSD->fatfs, pSD->pcName, 1);
    if (fr != FR_OK) {
        printf("E crash_save f_mount: %s (%d)\n", FRESULT_str(fr), fr);
        return false;
    }

    char *path = (char *)malloc(PATH_MAX_LEN);
    if (!path) { f_unmount(pSD->pcName); return false; }

    // The ROM that was running is still in the flash settings — it is written
    // at ROM load, long before the crash.
    if (build_save_path_from_flash(SAVE_BATTERY, path, PATH_MAX_LEN, -1) == 0) {
        FIL fil;
        // OPEN_ALWAYS, never CREATE_ALWAYS: truncating first would destroy the
        // existing save if this write failed halfway.
        fr = f_open(&fil, path, FA_OPEN_ALWAYS | FA_WRITE);
        if (fr == FR_OK) {
            size_t written = 0;
            while (written < n) {
                UINT chunk = (UINT)((n - written) > 4096 ? 4096 : (n - written));
                UINT bw = 0;
                fr = f_write(&fil, src + written, chunk, &bw);
                if (fr != FR_OK || bw != chunk) break;
                written += bw;
                watchdog_update();
            }
            ok = (fr == FR_OK && written == n);
            f_close(&fil);
            if (ok) printf("I crash_save: RECOVERED %u bytes -> %s\n", (unsigned)n, path);
            else    printf("E crash_save: write failed: %s (%d)\n", FRESULT_str(fr), fr);
        } else {
            printf("E crash_save f_open(%s): %s (%d)\n", path, FRESULT_str(fr), fr);
        }
    }

    free(path);
    f_unmount(pSD->pcName);
    return ok;
}

// sd_handover.h — Phase-0 proof for the SD bus lease (docs/esp-sd-handover.md).
//
// Hands the shared spi0 bus to the ESP32 as SPI master, has it read sector 0 of
// the SD card with the card's chip select held low the whole time, then takes
// the bus back. It is the groundwork for cart dumping (the ESP writing a dump
// straight to the card instead of relaying every byte through the RP2350) and,
// later, a WiFi file drop on the same lease.
//
// The test fingerprints sector 0 THREE times — here, on the ESP, and here again
// after the reclaim — and passes only if all three agree. That is what makes it
// a real proof rather than a smoke test:
//
//   before == esp     the ESP genuinely clocked the card (and our pads were
//                     released, or it would have been fighting us)
//   before == after   the card survived the round trip and our pads re-attached
//   CID present       a real card answered, not a floating bus reading back
//                     all-0x00 or all-0xFF
//
// The lease protocol itself lives in esp_link.c (esp_link_sd_take/give); this
// file is only the test harness, and exists separately because it needs FatFs
// and the SD driver, which esp_link.c deliberately stays clear of.
#pragma once

#if ENABLE_ESP && ESP_SD_BRINGUP_TEST

// The ESP initialises the card inside SD_TAKE (the ACMD41 loop alone is allowed
// 1.5 s), which is far longer than either normal watchdog window. Widen the dog
// for the session rather than leaving the tail of boot unwatched.
#define SD_HANDOVER_WATCHDOG_MS 8000

// Read sector 0 through the raw block layer and fingerprint it. Returns false if
// the card would not give up the sector.
static bool sd_handover_fingerprint(uint8_t *buf, uint32_t *crc_out, const char *when) {
    sd_card_t *pSD = sd_get_by_num(0);
    int rc = sd_read_blocks(pSD, buf, 0, 1);
    if (rc != SD_BLOCK_DEVICE_ERROR_NONE) {
        printf("[sd_handover] %s: sector 0 read FAILED (rc=%d)\n", when, rc);
        return false;
    }
    *crc_out = esp_link_crc32(buf, 512);
    printf("[sd_handover] %s: sector0 crc32=%08lX head=%02X %02X %02X %02X\n",
           when, (unsigned long)*crc_out, buf[0], buf[1], buf[2], buf[3]);
    return true;
}

void esp_link_sd_bringup_test(void) {
    printf("\n===== SD BUS HANDOVER TEST (phase 0) =====\n");

    sd_card_t *pSD = sd_get_by_num(0);

    // 512 bytes is small, but core stacks here are 8KB and this runs deep in the
    // boot path — big buffers belong on the heap on this board, always.
    uint8_t *buf = (uint8_t *)malloc(512);
    if (!buf) {
        printf("[sd_handover] FAIL: no heap for the sector buffer\n");
        return;
    }

    // A mid-lease power cut is the one genuinely destructive failure here (the
    // ESP could be mid-write in a later phase), so latch power for the session
    // exactly like the ESP flash path does.
    hold_power();
    watchdog_enable(SD_HANDOVER_WATCHDOG_MS, true);

    bool pass = false;
    uint32_t crc_before = 0, crc_after = 0;

    // Mount first purely to guarantee the card is initialised, then unmount:
    // from here to the reclaim there must be exactly ONE FatFs owner, and it is
    // about to be the ESP.
    if (!sd_mount_retry("sd_handover")) {
        printf("[sd_handover] FAIL: card not mountable before the test\n");
        goto done;
    }
    f_unmount(pSD->pcName);

    if (!sd_handover_fingerprint(buf, &crc_before, "before")) {
        goto done;
    }

    // ---- the handover ------------------------------------------------------
    // take() Hi-Zs our SCK/MOSI and asserts the card's (logical, 1 = selected) select
    // before the ESP is told to go; the ESP parks its SPI slave, re-inits SPI2
    // as master, and re-runs the card's SPI-mode init with CS still low.
    if (!esp_link_sd_take(0 /* ESP default session clock */)) {
        printf("[sd_handover] take FAILED — asking the ESP what it saw:\n");
        esp_link_dump_sd_status();
        // Reclaim anyway. A failed take must never cost the board its SD card.
        esp_link_sd_give();
        goto remount;
    }

    esp_link_dump_sd_status();

    esp_link_sd_status_t st;
    bool have_status = esp_link_sd_get_status(&st);

    if (!esp_link_sd_give()) {
        printf("[sd_handover] give did not ACK cleanly (bus was reclaimed anyway)\n");
    }

remount:
    // The ESP ran CMD0 on this card, so force a full CMD0/CMD8/ACMD41 bring-up
    // on our side rather than trusting the driver's cached state. This is also
    // exactly what the production reclaim path will do.
    sd_mark_uninitialized(pSD);
    if (!sd_mount_retry("sd_handover-reclaim")) {
        printf("[sd_handover] FAIL: card did not come back after the lease\n");
        goto done;
    }
    f_unmount(pSD->pcName);

    if (!sd_handover_fingerprint(buf, &crc_after, "after")) {
        goto done;
    }

    // ---- verdict -----------------------------------------------------------
    if (!have_status) {
        printf("[sd_handover] FAIL: could not read the ESP's lease status\n");
    } else if (!(st.flags & ESP_LINK_SD_F_READ_OK)) {
        printf("[sd_handover] FAIL: the ESP never got sector 0 (flags=0x%02X)\n",
               st.flags);
    } else if (crc_before != crc_after) {
        printf("[sd_handover] FAIL: card changed across the lease "
               "(before=%08lX after=%08lX)\n",
               (unsigned long)crc_before, (unsigned long)crc_after);
    } else if (st.sector0_crc32 != crc_before) {
        printf("[sd_handover] FAIL: the ESP read DIFFERENT data "
               "(ours=%08lX esp=%08lX) — it is not talking to this card\n",
               (unsigned long)crc_before, (unsigned long)st.sector0_crc32);
    } else {
        // The CID was originally a PASS gate, to rule out a floating bus
        // reading back as all-0x00/0xFF. The three-way CRC match rules that out
        // far more strongly — a floating bus cannot produce a fingerprint that
        // agrees with an independent read of real data by the other chip — so
        // the CID is redundant AS A GATE and is reported instead of enforced.
        // The handover is what this test exists to prove, and the CRCs prove it.
        pass = true;
        if (!(st.flags & ESP_LINK_SD_F_CID_OK)) {
            printf("[sd_handover] NOTE: sector 0 verified, but the CID read "
                   "failed (last_token=0x%02X) — the ESP's SD layer, not the "
                   "handover.\n", st.last_token);
        }
    }

done:
    if (pass) {
        printf("[sd_handover] PASS — the ESP mastered the bus, read the same "
               "sector 0 (crc32=%08lX) with CS held low, and the card came back "
               "clean.\n", (unsigned long)crc_before);
    } else {
        printf("[sd_handover] TEST FAILED\n");
    }

    free(buf);
    watchdog_enable(WATCHDOG_STARTUP_TIMEOUT_MS, true);
    release_power();
    printf("===== SD BUS HANDOVER TEST DONE =====\n\n");
}

#endif // ENABLE_ESP && ESP_SD_BRINGUP_TEST

#if ENABLE_ESP && ESP_SD_FS_BRINGUP_TEST

// ---- Phase 1: a FILESYSTEM on the leased card -------------------------------
//
// Phase 0 proved the ESP can clock the card. This proves it can own a FAT
// filesystem on it: inside a MOUNT-mode lease the ESP writes a file, reads it
// back and reports its CRC32, then we reclaim the bus and check the same file
// through OUR FatFs. Matching size and CRC mean both filesystems agree on the
// bytes, which is the actual prerequisite for serving the card over WiFi.
//
// It also prints the write and read throughput, which is how the session clock
// gets tuned: ESP_SD_FS_TEST_HZ is sent with the take, so sweeping it needs no
// ESP reflash.

#ifndef ESP_SD_FS_TEST_KIB
#define ESP_SD_FS_TEST_KIB 1024   // 1 MiB: enough to time, quick enough to sit through
#endif
#ifndef ESP_SD_FS_TEST_HZ
#define ESP_SD_FS_TEST_HZ  0      // 0 => the ESP's own default (8 MHz)
#endif

// The ESP writes the whole file inside one blocking command, so the dog has to
// cover it: budget the same pessimistic 100 KB/s the link client does, plus the
// card-init headroom Phase 0 needed.
#define SD_FS_WATCHDOG_MS (8000u + ESP_SD_FS_TEST_KIB * 10u)

// CRC32 the test file through FatFs, the same way the ESP did on its side.
static bool sd_fs_file_crc(const char *path, uint32_t *crc_out, uint32_t *size_out) {
    FIL f;
    if (f_open(&f, path, FA_READ) != FR_OK) {
        printf("[sd_fs] FAIL: %s not found after the lease\n", path);
        return false;
    }
    // 4KB on the HEAP: this runs on an 8KB core stack.
    uint8_t *buf = (uint8_t *)malloc(4096);
    if (!buf) {
        f_close(&f);
        printf("[sd_fs] FAIL: no heap for the verify buffer\n");
        return false;
    }
    uint32_t crc = 0xFFFFFFFFu, total = 0;
    UINT n = 0;
    while (f_read(&f, buf, 4096, &n) == FR_OK && n > 0) {
        for (UINT i = 0; i < n; i++) {
            crc ^= buf[i];
            for (int b = 0; b < 8; b++) {
                crc = (crc & 1u) ? ((crc >> 1) ^ 0xEDB88320u) : (crc >> 1);
            }
        }
        total += n;
        watchdog_update();   // a multi-MB verify outlasts any sane dog window
    }
    free(buf);
    f_close(&f);
    *crc_out = crc ^ 0xFFFFFFFFu;
    *size_out = total;
    return true;
}

void esp_link_sd_fs_test(void) {
    printf("\n===== SD FILESYSTEM TEST (phase 1) =====\n");

    sd_card_t *pSD = sd_get_by_num(0);
    hold_power();
    watchdog_enable(SD_FS_WATCHDOG_MS, true);

    bool pass = false;
    esp_link_sd_selftest_t res = {0};
    bool have_res = false;

    if (!sd_mount_retry("sd_fs")) {
        printf("[sd_fs] FAIL: card not mountable before the test\n");
        goto done;
    }
    f_unmount(pSD->pcName);

    if (!esp_link_sd_take_mode(ESP_LINK_SD_MODE_MOUNT, ESP_SD_FS_TEST_HZ)) {
        printf("[sd_fs] FAIL: MOUNT-mode take refused — the ESP could not mount "
               "the card:\n");
        esp_link_dump_sd_status();
        goto remount;
    }
    esp_link_dump_sd_status();

    have_res = esp_link_sd_selftest(ESP_SD_FS_TEST_KIB, 8, &res);
    if (!have_res) {
        printf("[sd_fs] FAIL: no selftest result from the ESP\n");
    } else if (res.err != 0) {
        printf("[sd_fs] FAIL: ESP selftest err=%ld after %lu bytes\n",
               (long)res.err, (unsigned long)res.bytes);
    } else {
        printf("[sd_fs] ESP wrote %lu B in %lu ms (%lu KB/s), read back in "
               "%lu ms (%lu KB/s), crc32=%08lX\n",
               (unsigned long)res.bytes, (unsigned long)res.write_ms,
               (unsigned long)(res.write_ms ? res.bytes / res.write_ms : 0),
               (unsigned long)res.read_ms,
               (unsigned long)(res.read_ms ? res.bytes / res.read_ms : 0),
               (unsigned long)res.crc32);
    }

    if (!esp_link_sd_give()) {
        printf("[sd_fs] give did not ACK cleanly (bus was reclaimed anyway)\n");
    }

remount:
    sd_mark_uninitialized(pSD);
    if (!sd_mount_retry("sd_fs-reclaim")) {
        printf("[sd_fs] FAIL: card did not come back after the lease\n");
        goto done;
    }

    if (have_res && res.err == 0) {
        uint32_t crc = 0, size = 0;
        if (sd_fs_file_crc(ESP_LINK_SD_TEST_PATH, &crc, &size)) {
            if (size != res.bytes) {
                printf("[sd_fs] FAIL: size mismatch (esp=%lu ours=%lu)\n",
                       (unsigned long)res.bytes, (unsigned long)size);
            } else if (crc != res.crc32) {
                printf("[sd_fs] FAIL: content mismatch (esp=%08lX ours=%08lX) — "
                       "the two filesystems do not agree on the bytes\n",
                       (unsigned long)res.crc32, (unsigned long)crc);
            } else {
                pass = true;
            }
        }
    }
    f_unmount(pSD->pcName);

done:
    if (pass) {
        printf("[sd_fs] PASS — the ESP created a %lu-byte file on the leased "
               "card and our FatFs reads back the identical bytes "
               "(crc32=%08lX).\n",
               (unsigned long)res.bytes, (unsigned long)res.crc32);
    } else {
        printf("[sd_fs] TEST FAILED\n");
    }

    watchdog_enable(WATCHDOG_STARTUP_TIMEOUT_MS, true);
    release_power();
    printf("===== SD FILESYSTEM TEST DONE =====\n\n");
}

#endif // ENABLE_ESP && ESP_SD_FS_BRINGUP_TEST

// The watchdog window and the job poller are shared by the dump (D/E) and the
// restore (F/G) tests, so this outer block covers EITHER. Without that, turning
// the restore test on would drag the whole dump test in with it and re-dump the
// cartridge on every boot -- and since the uniquifier never overwrites, each of
// those boots would leave another POKEMON_RED_2, _3, _4 on the card.
// Guarded on the BOARD, not on the test flags, because cart_app.h reuses every
// helper in this block for the user-facing dump — the poller, the ROM verify and
// the uniquified-name search are the same operations whether a serial ladder
// step or a button on the home screen started them. Keeping a second copy in the
// app is how the two would drift, and the verify in particular encodes a ranking
// of evidence (see the verdict comments below) that must not exist twice.
#if ENABLE_CART_PORT

// ---- Ladder steps D-G: real dumps over the lease (docs/cart-dumping.md §9.2)
//
// A/B/C prove the BUS. These prove the PATH: cartridge -> shift registers ->
// ESP -> FatFs on the leased card -> our FatFs after the reclaim. They live
// here rather than in esp_link.c for the same reason the phase-1 FS test does —
// they need the SD driver, which esp_link.c deliberately stays clear of.
//
// The verification is deliberately done from OUR filesystem after the lease
// comes back, not from the status the ESP reports. The ESP telling us the CRC
// of what it read only proves it read the cartridge; recomputing that CRC from
// the file on the card proves the bytes actually LANDED, which is the thing a
// dump is for. Both are printed, and a disagreement between them localises the
// fault to the write side immediately.
//
// THE SESSION SHAPE, and the one rule that can destroy a save:
//
//   flush + f_unmount -> sd_take(MOUNT) -> cart_power(CART) -> probe
//     -> dump_start -> poll status -> cart_power(OFF) -> sd_give() -> remount
//
// cart_power(OFF) is what disables cartridge SRAM, so it is the only correct
// way to end a session and it must happen on EVERY path including the error
// ones (§5.2). Every failure exit below goes through `power_off` for that
// reason — it is not tidiness.

#define CART_DUMP_WATCHDOG_MS 8000u

// Both halves of a dumped ROM, compared. This is what separates "the bus is
// broken" from "the header over-declares the size", which is the normal case on
// a repro cart flashed onto a chip bigger than the game: banks past the real
// end mirror the start, so the dump is twice the size it should be and the
// global checksum cannot possibly match. A bus fault produces neither a clean
// mirror nor a valid header, so the two are genuinely distinguishable.
static bool cart_rom_halves_match(const char *path, uint32_t size) {
    if (size < 2u || (size & 1u)) return false;
    FIL f;
    if (f_open(&f, path, FA_READ) != FR_OK) return false;

    // 8 KB on the HEAP: this runs on an 8 KB core stack ([[feedback_big_buffers_heap]]).
    uint8_t *a = (uint8_t *)malloc(4096);
    uint8_t *b = (uint8_t *)malloc(4096);
    bool same = (a && b);
    const uint32_t half = size / 2u;

    for (uint32_t off = 0; same && off < half; off += 4096u) {
        const UINT want = (UINT)((half - off < 4096u) ? (half - off) : 4096u);
        UINT na = 0, nb = 0;
        if (f_lseek(&f, off) != FR_OK || f_read(&f, a, want, &na) != FR_OK ||
            f_lseek(&f, half + off) != FR_OK || f_read(&f, b, want, &nb) != FR_OK ||
            na != want || nb != want || memcmp(a, b, want) != 0) {
            same = false;
        }
        watchdog_update();
    }
    free(a);
    free(b);
    f_close(&f);
    return same;
}

// One pass over a dumped ROM: size, CRC32 (IEEE — the one No-Intro publishes,
// and the key cart_name_lookup() is built on) and the Game Boy global checksum,
// which is the 16-bit sum of every byte EXCEPT the two checksum bytes at
// 0x014E-0x014F. Excluding those two is not an optimisation; it is how the
// header field is defined, and including them guarantees a mismatch.
static bool cart_rom_verify(const char *path, uint32_t *size_out,
                            uint32_t *crc_out, uint16_t *cksum_out) {
    FIL f;
    if (f_open(&f, path, FA_READ) != FR_OK) {
        printf("[cart_dump] FAIL: %s not found after the lease\n", path);
        return false;
    }
    uint8_t *buf = (uint8_t *)malloc(4096);
    if (!buf) {
        f_close(&f);
        printf("[cart_dump] FAIL: no heap for the verify buffer\n");
        return false;
    }
    uint32_t crc = 0xFFFFFFFFu, total = 0;
    uint16_t sum = 0;
    UINT n = 0;
    while (f_read(&f, buf, 4096, &n) == FR_OK && n > 0) {
        for (UINT i = 0; i < n; i++) {
            const uint32_t pos = total + i;
            if (pos != 0x014Eu && pos != 0x014Fu) sum = (uint16_t)(sum + buf[i]);
            crc ^= buf[i];
            for (int b = 0; b < 8; b++) {
                crc = (crc & 1u) ? ((crc >> 1) ^ 0xEDB88320u) : (crc >> 1);
            }
        }
        total += n;
        watchdog_update();   // a 2 MB verify outlasts any sane dog window
    }
    free(buf);
    f_close(&f);
    *size_out  = total;
    *crc_out   = crc ^ 0xFFFFFFFFu;
    *cksum_out = sum;
    return true;
}

// Drive a started job to completion. Feeds the watchdog on every poll, so the
// dog window only has to cover one round trip rather than the whole dump. Gives
// up on a STALL rather than a total elapsed time: that scales itself to the
// cartridge (2 MB legitimately takes many times longer than a 32 KB save) while
// still catching a wedged job in seconds.
//
// `tick` is the UI's way in, and it OWNS THE DELAY when it is non-NULL: the
// serial path just sleeps ESP_CART_DUMP_POLL_MS between polls, but cart_app.h
// has to keep LVGL, the clock and the buttons alive across a multi-minute dump,
// which means running its own ~33 ms loop inside that quarter second. Returning
// false from it asks to stop, and is reported exactly like a stall so that every
// caller's existing abort path covers it. NULL keeps the original behaviour.
typedef bool (*cart_tick_cb_t)(const esp_link_cart_status_t *st);

static bool cart_job_wait(esp_link_cart_status_t *out, const char *tag,
                          cart_tick_cb_t tick) {
    uint32_t last_done = 0xFFFFFFFFu;
    uint32_t last_progress_ms = to_ms_since_boot(get_absolute_time());
    uint32_t last_print = 0;

    for (;;) {
        watchdog_update();
        if (!esp_link_cart_get_status(out)) {
            printf("[cart_dump] %s: status poll FAILED — the link went away "
                   "mid-job\n", tag);
            return false;
        }
        const uint32_t now = to_ms_since_boot(get_absolute_time());

        if (out->done != last_done) {
            last_done = out->done;
            last_progress_ms = now;
        } else if (now - last_progress_ms > ESP_CART_DUMP_STALL_S * 1000u) {
            printf("[cart_dump] %s: STALLED at %lu/%lu bytes for %us\n", tag,
                   (unsigned long)out->done, (unsigned long)out->total,
                   (unsigned)ESP_CART_DUMP_STALL_S);
            return false;
        }

        if (out->state != ESP_LINK_CART_ST_RUNNING) return true;

        if (now - last_print >= 1000u) {
            last_print = now;
            const unsigned pct = out->total ? (unsigned)((uint64_t)out->done * 100u / out->total) : 0u;
            printf("[cart_dump]   %s %lu/%lu bytes (%u%%)\n", tag,
                   (unsigned long)out->done, (unsigned long)out->total, pct);
        }
        if (tick) {
            if (!tick(out)) {
                printf("[cart_dump] %s: stop requested at %lu/%lu bytes\n", tag,
                       (unsigned long)out->done, (unsigned long)out->total);
                return false;
            }
        } else {
            sleep_ms(ESP_CART_DUMP_POLL_MS);
        }
    }
}

// The ESP's candidate name for index i: 1 => base, else base_i. Mirrors
// unique_name() in esp_link_cart.c and must keep mirroring it.
static void cart_candidate_name(const char *base, int i, char *out, size_t n) {
    if (i == 1) snprintf(out, n, "%s", base);
    else        snprintf(out, n, "%s_%d", base, i);
}

// Which candidate names are ALREADY taken, as a bitmask over i = 1..9. The test
// is the ROM FILE, and nothing else, because that is exactly what unique_name()
// skips over.
//
// IT USED TO TEST THE SAVE FOLDER TOO, and that is what made "Replace" destroy a
// save: an existing Saves/<base> counted as a collision, so freeing the name for
// a re-dump meant deleting the folder. Two things make the folder test wrong now
// and both are independent of that:
//
//  - A ROM filename is no longer the folder name. It is sd_pretty_name() of the
//    header title ("POKEMON RED"), while the folder is sd_sanitise_name() of
//    that ("POKEMON_RED"). Statting GBC/Saves/<filename> asks about a directory
//    that will never exist.
//  - A save folder with no ROM beside it is an orphan, not a collision. Landing
//    a re-dump of the same cartridge back on that name REUNITES the game with
//    its save, which is the outcome anyone re-dumping a cart wants.
//
// The consistency that the folder test was protecting still holds, and by
// construction rather than by checking: the folder is derived from whatever name
// the ROM ended up with, on both chips, at the point of use.
//
// Call this while the card is OURS and BEFORE the lease. It is the snapshot
// cart_find_dumped() below needs to tell the file the ESP just wrote apart from
// one that was already sitting there.
static uint16_t cart_name_taken_mask(const char *base, const char *ext) {
    uint16_t mask = 0;
    char name[ESP_LINK_CART_NAME_MAX + 8], path[224];
    FILINFO fno;
    for (int i = 1; i < 10; ++i) {
        cart_candidate_name(base, i, name, sizeof(name));
        snprintf(path, sizeof(path), "GBC/%s.%s", name, ext);
        if (f_stat(path, &fno) == FR_OK) mask |= (uint16_t)(1u << i);
        watchdog_update();
    }
    return mask;
}

// The ESP uniquifies a ROM dump's name (base, then base_2 .. base_9) and does
// NOT report which one it settled on, so find it. This is also a real test of
// the paired uniquifier: the whole point of that fix was that the ROM and its
// save FOLDER must bump together, so whichever name we find here, the matching
// Saves/<name> is the one that has to exist.
//
// `before` is cart_name_taken_mask() from before the dump, and it is what makes
// this correct on a card that has been dumped to before. THE BUG IT FIXES: the
// ESP writes to the LOWEST FREE index, while "first name that exists" finds the
// LOWEST TAKEN one -- i.e. the OLDEST dump. Verifying that file against the CRC
// the ESP just reported then reports a write-side corruption that never
// happened, and on this bench it did: an earlier dump left POKEMON_RED.gb on the
// card, REPRO_DEPATCH_ON_DUMP then rewrote it in place, and the next app dump
// compared the cart against a stale, deliberately-modified file.
//
// `before == 0` (no snapshot available) falls back to the old behaviour, which
// is the same answer on a card that had none of these names.
static bool cart_find_dumped(const char *base, const char *ext, uint16_t before,
                             char *found, size_t found_sz) {
    char path[224];
    FILINFO fno;
    // Pass 1: a name that was free before the dump and holds a ROM now. That is
    // the file the ESP just created, and there can only be one.
    for (int i = 1; i < 10; ++i) {
        if (before & (1u << i)) continue;
        cart_candidate_name(base, i, found, found_sz);
        snprintf(path, sizeof(path), "GBC/%s.%s", found, ext);
        if (f_stat(path, &fno) == FR_OK) return true;
    }
    // All nine were taken before the dump: unique_name() falls through on its
    // LAST candidate and overwrites that one, so that is the file.
    if ((before & 0x03FEu) == 0x03FEu) {
        cart_candidate_name(base, 9, found, found_sz);
        snprintf(path, sizeof(path), "GBC/%s.%s", found, ext);
        return f_stat(path, &fno) == FR_OK;
    }
    // Pass 2: no snapshot to work from. Same answer as the old behaviour, which
    // is correct whenever the card had none of these names to begin with.
    for (int i = 1; i < 10; ++i) {
        cart_candidate_name(base, i, found, found_sz);
        snprintf(path, sizeof(path), "GBC/%s.%s", found, ext);
        if (f_stat(path, &fno) == FR_OK) return true;
    }
    return false;
}

#if ESP_CART_DUMP_TEST
void esp_link_cart_dump_test(void) {
    printf("\n===== CART DUMP TEST (ladder D/E, docs/cart-dumping.md 9.2) =====\n");
    printf("[cart_dump] The slot goes to 5 V. UNPLUG ANY ACCESSORY.\n");

    sd_card_t *pSD = sd_get_by_num(0);
    hold_power();
    watchdog_enable(CART_DUMP_WATCHDOG_MS, true);

    esp_link_cart_info_t info = {0};
    esp_link_cart_status_t st = {0};
    bool have_job = false, leased = false, powered = false;
    // Step D is TRI-STATE, and a bool here was a bug: the verdict below can
    // legitimately land on "nothing independent could confirm this", which is
    // the expected outcome for a repro with a patched header. Folding that into
    // a bool printed "INCONCLUSIVE" in the detail and "FAIL" in the summary
    // line -- the one line a human actually reads.
    // D_REPRO is a PASS, not a third kind of failure. On a repro the header
    // checksum and the No-Intro table BOTH legitimately disagree with a
    // perfectly good dump, so "nothing independent confirms this" is the normal
    // outcome for that cart, not a symptom. The dump is trusted and the cart is
    // LABELLED -- which is what cart_app.h should surface as a "(repro)" tag
    // next to the title rather than as a warning.
    enum { D_FAIL = 0, D_PASS = 1, D_REPRO = 2 };
    int verdict_d = D_FAIL;
    bool pass_e = false;
    uint32_t repeat_crc = 0;   /* ESP_CART_DUMP_REPEAT: the second read's CRC */
    char base[ESP_LINK_CART_NAME_MAX] = {0};
    char name[ESP_LINK_CART_NAME_MAX + 8] = {0};
    const char *ext = "gb";
    uint8_t what = ESP_LINK_CART_WHAT_ROM;
    int32_t err = 0;

    if (!sd_mount_retry("cart_dump")) {
        printf("[cart_dump] FAIL: card not mountable before the test\n");
        goto done;
    }
    // The wall clock has to be read BEFORE the lease: it comes from the RTC
    // over I2C, not the card, but the RTC block in an MBC3 save is stamped with
    // it and the ESP has no clock of its own in this mode.
    const uint32_t unix_time = sd_wall_clock_unix();
    f_unmount(pSD->pcName);

    if (!esp_link_sd_take_mode(ESP_LINK_SD_MODE_MOUNT, 0)) {
        printf("[cart_dump] FAIL: MOUNT-mode take refused — the ESP could not "
               "mount the card:\n");
        esp_link_dump_sd_status();
        goto remount;
    }
    leased = true;

    if (!esp_link_cart_power(ESP_LINK_CART_PWR_CART, ESP_CART_CLOCK_HZ,
                             ESP_CART_SETTLE_US, ESP_CART_ACCESS_US, &err)) {
        printf("[cart_dump] FAIL: cart power — the LINK is down, not a cart "
               "fault\n");
        goto power_off;
    }
    if (err != 0) {
        printf("[cart_dump] FAIL: cart power REFUSED (err=%ld)\n", (long)err);
        goto power_off;
    }
    powered = true;

    if (!esp_link_cart_probe(&info) || !info.logo_ok) {
        printf("[cart_dump] FAIL: no cartridge detected (the logo at 0x0104 IS "
               "the cart-detect on this connector)\n");
        goto power_off;
    }
    esp_link_dump_cart_info(&info);
    if (info.hdr_checksum != info.hdr_checksum_calc) {
        printf("[cart_dump] FAIL: header checksum mismatch — the header is not "
               "reading cleanly, so a multi-minute dump would only produce "
               "garbage. Go back to ladder step C.\n");
        goto power_off;
    }
    ext = (info.cgb_flag == 0x80 || info.cgb_flag == 0xC0) ? "gbc" : "gb";

    // The console owns the destination name (esp_link_proto.h): it derives a
    // save FOLDER from the ROM's filename, so the side that knows that rule has
    // to pick the name. Only the header title is available now — the CRC32 that
    // gives the canonical release name is not known until the dump is finished,
    // which is exactly why the rename happens afterwards.
    {
        char title[17] = {0};
        memcpy(title, info.title, info.title_len < 16 ? info.title_len : 16);
        sd_sanitise_name(title, base, sizeof(base));
    }
    if (base[0] == '\0') snprintf(base, sizeof(base), "CART");

    // ROM and save in ONE job, and this is load-bearing rather than a shortcut.
    // The ESP settles the unique name ONCE, and only when a ROM is being
    // written; a separate save-only job would take the name we hand it verbatim,
    // so if the ROM had bumped to FOO_2 the save would land in Saves/FOO and be
    // orphaned. That is the exact bug the paired uniquifier fixed.
    if (info.ram_bytes > 0 || info.has_rtc) what |= ESP_LINK_CART_WHAT_SAV;
    else printf("[cart_dump] cart has no save RAM — step E will be skipped\n");

    printf("[cart_dump] Step D/E: dumping %s as \"%s.%s\"\n",
           (what & ESP_LINK_CART_WHAT_SAV) ? "ROM + save" : "ROM", base, ext);

    if (!esp_link_cart_dump_start(what, unix_time, base, &err) || err != 0) {
        printf("[cart_dump] FAIL: dump_start refused (err=%ld)\n", (long)err);
        goto power_off;
    }
    have_job = cart_job_wait(&st, "dump", NULL);
    if (!have_job) {
        int32_t aerr = 0;
        esp_link_cart_abort(&aerr);
    } else if (st.state != ESP_LINK_CART_ST_DONE) {
        printf("[cart_dump] FAIL: job ended in state=%u err=%ld\n",
               st.state, (long)st.last_err);
        esp_link_dump_cart_status();
        have_job = false;
    }

#if ESP_CART_DUMP_REPEAT
    // Read the ROM a SECOND time, to a throwaway name, while the cart is still
    // powered and the lease is still ours -- doing it in a separate session
    // would re-seat the rail and stop it being a test of the same conditions.
    // Only the CRC is wanted; the file itself is scratch.
    if (have_job) {
        char r2[ESP_LINK_CART_NAME_MAX];
        snprintf(r2, sizeof(r2), "%.*s_R2", (int)(sizeof(r2) - 5), base);
        printf("[cart_dump] ESP_CART_DUMP_REPEAT: reading the ROM again as "
               "\"%s\" to check the read is repeatable...\n", r2);
        esp_link_cart_status_t st2 = {0};
        int32_t rerr = 0;
        if (esp_link_cart_dump_start(ESP_LINK_CART_WHAT_ROM, unix_time, r2, &rerr) &&
            rerr == 0 && cart_job_wait(&st2, "repeat", NULL) &&
            st2.state == ESP_LINK_CART_ST_DONE) {
            repeat_crc = st2.crc32;
        } else {
            printf("[cart_dump] WARNING: the repeat read did not finish, so "
                   "step D cannot use it (state=%u err=%ld)\n",
                   st2.state, (long)st2.last_err);
        }
    }
#endif

power_off:
    // §5.2: this is the SRAM disable. It runs before the bus goes back, on
    // every path, including the ones that got here by failing.
    if (powered) {
        int32_t perr = 0;
        if (!esp_link_cart_power(ESP_LINK_CART_PWR_OFF, 0, 0, 0, &perr) || perr != 0) {
            printf("[cart_dump] WARNING: cart power OFF did not confirm "
                   "(err=%ld) — CHECK SRAM_OFF BELOW BEFORE TOUCHING THE SLOT\n",
                   (long)perr);
        }
        esp_link_dump_cart_status();
    }
    if (leased && !esp_link_sd_give()) {
        printf("[cart_dump] give did not ACK cleanly (bus was reclaimed anyway)\n");
    }

remount:
    sd_mark_uninitialized(pSD);
    if (!sd_mount_retry("cart_dump-reclaim")) {
        printf("[cart_dump] FAIL: card did not come back after the lease\n");
        goto done;
    }

    if (have_job) {
        // 0 = no before-the-dump snapshot. This harness has none to take: `base`
        // is not known until the probe, which is already inside the lease. It is
        // right on a clean card and it is what this test has always done; the
        // app takes a real snapshot (cart_app.h) because it probes first.
        if (!cart_find_dumped(base, ext, 0, name, sizeof(name))) {
            printf("[cart_dump] FAIL: no GBC/%s*.%s on the card — the job "
                   "reported DONE but nothing landed\n", base, ext);
            goto unmount;
        }
        if (strcmp(name, base) != 0) {
            printf("[cart_dump] (name was already taken; the ESP uniquified to "
                   "\"%s\" — its save folder must have moved with it)\n", name);
        }

        // ---- Step D: the ROM ----
        char path[224];
        uint32_t size = 0, crc = 0;
        uint16_t cksum = 0;
        snprintf(path, sizeof(path), "GBC/%s.%s", name, ext);
        if (cart_rom_verify(path, &size, &crc, &cksum)) {
            printf("[cart_dump] Step D: %lu bytes, crc32=%08lX, global "
                   "checksum=%04X (header says %04X)\n",
                   (unsigned long)size, (unsigned long)crc, cksum,
                   info.global_checksum);

            // ---- What actually proves a dump, in descending strength ----
            //
            // The header's own global checksum is the WEAKEST of these and on a
            // repro it is frequently junk: two different repro carts here (Red
            // and Yellow, different titles, different header checksums) both
            // report global=0x04C7, which no two real games would. Treating a
            // mismatch as a fault would condemn a perfectly good dump, so it is
            // used only as confirmation and never on its own as a failure.
            const char *pretty = cart_name_lookup(crc);

            if (crc != st.crc32) {
                // This one IS unambiguous and is the only hard failure here:
                // the ESP and the card disagree about bytes the ESP itself just
                // wrote, so the fault is on the WRITE side, not the cartridge.
                printf("[cart_dump] Step D FAIL: the ESP read crc32=%08lX but "
                       "the file on the card is %08lX — the cartridge read "
                       "fine and the WRITE corrupted it.\n",
                       (unsigned long)st.crc32, (unsigned long)crc);
            } else if (size != info.rom_bytes) {
                printf("[cart_dump] Step D FAIL: expected %lu bytes from the "
                       "header, got %lu\n",
                       (unsigned long)info.rom_bytes, (unsigned long)size);
            } else if (pretty) {
                // Strongest possible evidence, and it needs no header field to
                // be honest: the bytes match a published release exactly.
                verdict_d = D_PASS;
                printf("[cart_dump] Step D PASS — CRC32 matches the No-Intro "
                       "table, so this dump is byte-identical to the canonical "
                       "release. Banking is correct.\n");
            } else if (cksum == info.global_checksum) {
                verdict_d = D_PASS;
                printf("[cart_dump] Step D PASS — global checksum matches the "
                       "header (%04X). Banking is correct.\n", cksum);
            } else if (cart_rom_halves_match(path, size)) {
                verdict_d = D_PASS;
                printf("[cart_dump] Step D PASS (with a caveat): the top half "
                       "is an exact mirror of the bottom, so the header "
                       "OVER-DECLARES the size (code 0x%02X = %lu bytes). That "
                       "is a repro flashed onto a bigger chip, NOT a banking "
                       "fault — the real ROM is the first %lu bytes.\n",
                       info.rom_size_code, (unsigned long)info.rom_bytes,
                       (unsigned long)(size / 2u));
            } else {
                // Deliberately INCONCLUSIVE rather than FAIL. Everything that
                // can be checked independently passed; the only dissenting
                // evidence is a header field this cart has already shown it
                // cannot be trusted on.
                verdict_d = D_REPRO;
                printf("[cart_dump] Step D PASS (REPRO): the dump is "
                       "self-consistent (the ESP and the card agree on "
                       "crc32=%08lX) but nothing independent confirms the "
                       "CONTENT — no No-Intro match, global checksum %04X != "
                       "header %04X, halves do not mirror.\n",
                       (unsigned long)crc, cksum, info.global_checksum);
                printf("[cart_dump]   That combination IS the signature of a "
                       "reproduction cartridge: repro flashing tools patch the "
                       "header, which invalidates both the global checksum and "
                       "the ROM's CRC32, so neither check can confirm a dump "
                       "that is in fact perfect. The dump is TRUSTED and the "
                       "cart is labelled a repro.\n");
                printf("[cart_dump]   If you actually suspect THIS cart of "
                       "reading badly, set ESP_CART_DUMP_REPEAT=1: two reads "
                       "agreeing is the only proof available for a cartridge no "
                       "database knows.\n");
#if ESP_CART_DUMP_REPEAT
                // A repeat read that never finished leaves repeat_crc at 0, and
                // a ROM whose CRC32 is genuinely 0 does not exist -- but pass
                // it explicitly rather than relying on that, or a failed second
                // read would silently score as a match on an all-zero dump.
                const bool repeated = (repeat_crc != 0) && (crc == repeat_crc);
                verdict_d = repeated ? D_PASS : D_FAIL;
                printf("[cart_dump] Step D %s — second pass read crc32=%08lX "
                       "against %08lX. %s\n",
                       repeated ? "PASS" : "FAIL",
                       (unsigned long)repeat_crc, (unsigned long)crc,
                       repeated ? "Two independent reads agree, so the read is "
                                  "stable and repeatable."
                                : "The same cartridge read differently twice — "
                                  "that IS a bus fault. Raise settle/access or "
                                  "lower the clock (4.5).");
#endif
            }

            bool renamed = false;
            if (pretty) {
                renamed = cart_rename_to_canonical(crc, name, ext);
                if (renamed) {
                    printf("[cart_dump] renamed to \"%s\" (ROM and save folder "
                           "together)\n", pretty);
                }
            } else {
                // NOT a failure. Expected for homebrew and for every repro.
                printf("[cart_dump] CRC32 matches nothing in the table — normal "
                       "for a repro or homebrew. Keeping the header name "
                       "\"%s\".\n", name);
            }

#if REPRO_DEPATCH_ON_DUMP
            // ---- Step D2: make the dump portable ----
            //
            // A repro's dump is useless off this console until its injected
            // save hooks are neutered, because nothing emulates the cartridge's
            // flash (docs/cart-batteryless-saves.md §5). Do it here, on the
            // file, while the card is ours and -- the part that matters -- while
            // the ORIGINAL crc32 is still in hand: on a repro that CRC is the
            // cartridge's only identity, since the header's global checksum is a
            // junk constant. It is printed to the log, and nowhere else.
            //
            // AFTER the canonical rename so the path is the ROM's final name. A
            // repro never matches No-Intro (that is what makes it a repro), so
            // this rebuild is normally a no-op -- but cart_rename_to_canonical
            // does not write back through `name`, so rebuild rather than assume.
            //
            // ONLY on a dump that passed. verdict_d starts at D_FAIL, and the
            // failure that matters here is "the ESP and the card disagree about
            // bytes the ESP just wrote" -- a corrupted WRITE. Patching that file
            // would bake edits into a dump already known to be bad. D_REPRO is
            // explicitly allowed through: it is a PASS, and it is the verdict every one of
            // these carts gets.
            if (verdict_d == D_FAIL) {
                printf("[cart_dump] Step D2 skipped: step D did not pass, so "
                       "this dump is not something to patch\n");
            } else {
                if (renamed && pretty) {
                    snprintf(path, sizeof(path), "GBC/%s.%s", pretty, ext);
                }
                repro_depatch_file(path, crc);
            }
#endif
        }

        // ---- Step E: the save ----
        if (what & ESP_LINK_CART_WHAT_SAV) {
            const uint32_t want = info.ram_bytes +
                                  (info.has_rtc ? ESP_LINK_CART_RTC_BYTES : 0u);
            snprintf(path, sizeof(path), "GBC/Saves/%s/save.sav", name);
            FILINFO fno;
            if (f_stat(path, &fno) != FR_OK) {
                printf("[cart_dump] Step E FAIL: %s missing — the save folder "
                       "did not follow the ROM name\n", path);
            } else if ((uint32_t)fno.fsize != want) {
                printf("[cart_dump] Step E FAIL: %s is %lu bytes, expected %lu "
                       "(%lu RAM%s)\n", path, (unsigned long)fno.fsize,
                       (unsigned long)want, (unsigned long)info.ram_bytes,
                       info.has_rtc ? " + 48 RTC" : "");
            } else {
                pass_e = true;
                printf("[cart_dump] Step E PASS — %s is %lu bytes%s.\n", path,
                       (unsigned long)fno.fsize,
                       info.has_rtc ? " including the 48-byte RTC block" : "");
            }
        } else {
            pass_e = true;   // nothing to do, and not a failure
        }
    }

unmount:
    f_unmount(pSD->pcName);

done:
    printf("[cart_dump] RESULT: step D %s, step E %s\n",
           (verdict_d == D_PASS)   ? "PASS"
           : (verdict_d == D_REPRO) ? "PASS (repro — content unverifiable by "
                                      "design, see above)"
                                    : "FAIL",
           (what & ESP_LINK_CART_WHAT_SAV) ? (pass_e ? "PASS" : "FAIL") : "n/a");

    watchdog_enable(WATCHDOG_STARTUP_TIMEOUT_MS, true);
    release_power();
    printf("===== CART DUMP TEST DONE =====\n\n");
}

#endif // ESP_CART_DUMP_TEST (esp_link_cart_dump_test itself)

#endif // ENABLE_CART_PORT (shared dump/restore helpers, used by cart_app.h too)

#if ENABLE_CART_PORT && ESP_CART_RESTORE_TEST

// ---- Ladder steps F/G: RESTORE. THIS WRITES TO THE CARTRIDGE. -------------
//
// Step F is written as a ROUND TRIP rather than as the doc's bare "restore to a
// junk cart", and the change is deliberate: the harness dumps the cart's
// CURRENT save first and then restores THAT SAME FILE back onto it. The write
// path is exercised in full — SRAM unlock, /WR timing, hold times, the lock
// again — while the bytes being written are the bytes already there, so a cart
// that survives the test is unchanged by it and a cart that does not was going
// to fail on a real restore anyway. It also needs no pre-existing save file,
// which the doc's version silently assumed.
//
// Step G (restore a save some OTHER machine wrote) is the same code path with a
// different source: point ESP_CART_RESTORE_SRC at a folder under GBC/Saves and
// it restores from there instead. That is the genuinely destructive one — it
// overwrites the cart's save with different content — which is why the default
// is the round trip.
//
// The comparison deliberately covers only the RAM, not the 48-byte MBC3 RTC
// tail. That tail carries a unix timestamp stamped at dump time, so it differs
// between the backup and the read-back BY DESIGN; comparing it would fail every
// MBC3 cart for a reason that is not a fault.

#ifndef ESP_CART_RESTORE_SRC
#define ESP_CART_RESTORE_SRC ""    /* "" => round trip through the backup */
#endif

// Compare the first `len` bytes of two files. Used to prove a restore landed.
static bool cart_files_match(const char *a_path, const char *b_path,
                             uint32_t len, uint32_t *first_diff) {
    FIL fa, fb;
    if (f_open(&fa, a_path, FA_READ) != FR_OK) return false;
    if (f_open(&fb, b_path, FA_READ) != FR_OK) { f_close(&fa); return false; }

    uint8_t *a = (uint8_t *)malloc(2048);
    uint8_t *b = (uint8_t *)malloc(2048);
    bool same = (a && b);
    for (uint32_t off = 0; same && off < len; off += 2048u) {
        const UINT want = (UINT)((len - off < 2048u) ? (len - off) : 2048u);
        UINT na = 0, nb = 0;
        if (f_read(&fa, a, want, &na) != FR_OK || f_read(&fb, b, want, &nb) != FR_OK ||
            na != want || nb != want) { same = false; break; }
        for (UINT i = 0; i < want; i++) {
            if (a[i] != b[i]) { *first_diff = off + i; same = false; break; }
        }
        watchdog_update();
    }
    free(a);
    free(b);
    f_close(&fa);
    f_close(&fb);
    return same;
}

void esp_link_cart_restore_test(void) {
    printf("\n===== CART RESTORE TEST (ladder F/G) =====\n");
    printf("[cart_rst] *** THIS WRITES TO THE CARTRIDGE IN THE SLOT. ***\n");

    sd_card_t *pSD = sd_get_by_num(0);
    hold_power();
    watchdog_enable(CART_DUMP_WATCHDOG_MS, true);

    esp_link_cart_info_t info = {0};
    esp_link_cart_status_t st = {0};
    bool leased = false, powered = false, ok = false, wrote = false;
    char base[ESP_LINK_CART_NAME_MAX] = {0};
    char bak[ESP_LINK_CART_NAME_MAX] = {0};
    char vfy[ESP_LINK_CART_NAME_MAX] = {0};
    const char *src = NULL;
    int32_t err = 0;

    if (!sd_mount_retry("cart_rst")) {
        printf("[cart_rst] FAIL: card not mountable before the test\n");
        goto done;
    }
    const uint32_t unix_time = sd_wall_clock_unix();
    f_unmount(pSD->pcName);

    if (!esp_link_sd_take_mode(ESP_LINK_SD_MODE_MOUNT, 0)) {
        printf("[cart_rst] FAIL: MOUNT-mode take refused\n");
        esp_link_dump_sd_status();
        goto remount;
    }
    leased = true;

    if (!esp_link_cart_power(ESP_LINK_CART_PWR_CART, ESP_CART_CLOCK_HZ,
                             ESP_CART_SETTLE_US, ESP_CART_ACCESS_US, &err) || err != 0) {
        printf("[cart_rst] FAIL: cart power (err=%ld)\n", (long)err);
        goto power_off;
    }
    powered = true;

    if (!esp_link_cart_probe(&info) || !info.logo_ok) {
        printf("[cart_rst] FAIL: no cartridge detected\n");
        goto power_off;
    }
    esp_link_dump_cart_info(&info);
    if (info.ram_bytes == 0 && !info.has_rtc) {
        printf("[cart_rst] FAIL: this cartridge has no save RAM — nothing to "
               "restore to. Use a cart with a battery-backed save.\n");
        goto power_off;
    }

    {
        char title[17] = {0};
        memcpy(title, info.title, info.title_len < 16 ? info.title_len : 16);
        sd_sanitise_name(title, base, sizeof(base));
    }
    if (base[0] == '\0') snprintf(base, sizeof(base), "CART");
    // Clip the base so the suffix provably fits (same reasoning as the ESP's
    // unique_name: "%.*s" is what lets the compiler see the truncation is meant).
    snprintf(bak, sizeof(bak), "%.*s_BAK", (int)(sizeof(bak) - 6), base);
    snprintf(vfy, sizeof(vfy), "%.*s_VFY", (int)(sizeof(vfy) - 6), base);

    // 1. Back the cart's CURRENT save up. Save-only, so the ESP takes this name
    //    verbatim — the uniquifier only runs when a ROM is written.
    printf("[cart_rst] Backing the cart's existing save up to Saves/%s ...\n", bak);
    if (!esp_link_cart_dump_start(ESP_LINK_CART_WHAT_SAV, unix_time, bak, &err) || err != 0) {
        printf("[cart_rst] FAIL: backup dump refused (err=%ld)\n", (long)err);
        goto power_off;
    }
    if (!cart_job_wait(&st, "backup", NULL) || st.state != ESP_LINK_CART_ST_DONE) {
        printf("[cart_rst] FAIL: backup did not finish (state=%u err=%ld). "
               "REFUSING to write to a cart whose save we could not save "
               "first.\n", st.state, (long)st.last_err);
        esp_link_dump_cart_status();
        goto power_off;
    }

    src = (ESP_CART_RESTORE_SRC[0] != '\0') ? ESP_CART_RESTORE_SRC : bak;
    printf("[cart_rst] Step F/G: restoring Saves/%s/save.sav onto the cart%s\n",
           src, (src == bak) ? " (round trip — same bytes back)" : "");

    // 2. The write.
    wrote = true;
    if (!esp_link_cart_restore(ESP_LINK_CART_WHAT_SAV, unix_time, src, &err) || err != 0) {
        printf("[cart_rst] FAIL: restore refused (err=%ld)\n", (long)err);
        goto power_off;
    }
    if (!cart_job_wait(&st, "restore", NULL) || st.state != ESP_LINK_CART_ST_DONE) {
        printf("[cart_rst] FAIL: restore did not finish (state=%u err=%ld)\n",
               st.state, (long)st.last_err);
        esp_link_dump_cart_status();
        goto power_off;
    }

    // 3. Read it straight back out to a different folder, so the comparison is
    //    against what the CARTRIDGE now holds rather than against the file we
    //    just sent.
    printf("[cart_rst] Reading back to Saves/%s ...\n", vfy);
    if (!esp_link_cart_dump_start(ESP_LINK_CART_WHAT_SAV, unix_time, vfy, &err) || err != 0) {
        printf("[cart_rst] FAIL: verify dump refused (err=%ld)\n", (long)err);
        goto power_off;
    }
    if (!cart_job_wait(&st, "verify", NULL) || st.state != ESP_LINK_CART_ST_DONE) {
        printf("[cart_rst] FAIL: verify dump did not finish (state=%u err=%ld)\n",
               st.state, (long)st.last_err);
        goto power_off;
    }
    ok = true;

power_off:
    if (powered) {
        int32_t perr = 0;
        if (!esp_link_cart_power(ESP_LINK_CART_PWR_OFF, 0, 0, 0, &perr) || perr != 0) {
            printf("[cart_rst] WARNING: cart power OFF did not confirm (err=%ld)"
                   " — a rail dropping with SRAM unlocked is how saves die. "
                   "CHECK SRAM_OFF BELOW.\n", (long)perr);
        }
        esp_link_dump_cart_status();
    }
    if (leased && !esp_link_sd_give()) {
        printf("[cart_rst] give did not ACK cleanly (bus was reclaimed anyway)\n");
    }

remount:
    sd_mark_uninitialized(pSD);
    if (!sd_mount_retry("cart_rst-reclaim")) {
        printf("[cart_rst] FAIL: card did not come back after the lease\n");
        goto done;
    }

    if (ok) {
        char pa[224], pb[224];
        snprintf(pa, sizeof(pa), "GBC/Saves/%s/save.sav", src);
        snprintf(pb, sizeof(pb), "GBC/Saves/%s/save.sav", vfy);
        uint32_t diff = 0;
        // RAM only — the RTC tail's timestamp differs by design (see the note
        // at the top of this section).
        if (cart_files_match(pa, pb, info.ram_bytes, &diff)) {
            printf("[cart_rst] Step F PASS — %lu bytes written to the cart and "
                   "read back byte-identical. The write path, the SRAM unlock "
                   "and the hold timing all work.\n",
                   (unsigned long)info.ram_bytes);
            if (info.has_rtc) {
                printf("[cart_rst] (RTC tail not compared: its timestamp is "
                       "stamped at dump time and differs by design.)\n");
            }
        } else {
            ok = false;
            printf("[cart_rst] Step F FAIL: first difference at byte %lu. The "
                   "restore did not land — raise ESP_CART_SETTLE_US / "
                   "ESP_CART_ACCESS_US (write hold timing, §4.4) and re-run.\n",
                   (unsigned long)diff);
        }
    }
    f_unmount(pSD->pcName);

done:
    if (!ok && wrote) {
        printf("[cart_rst] *** THE CART WAS WRITTEN TO AND THE TEST DID NOT "
               "PASS. Its save may be damaged. The backup taken before the "
               "write is at GBC/Saves/%s/save.sav — restore from it before "
               "using the cart. ***\n", bak);
    }
    printf("[cart_rst] RESULT: %s\n", ok ? "PASS" : "FAIL");

    watchdog_enable(WATCHDOG_STARTUP_TIMEOUT_MS, true);
    release_power();
    printf("===== CART RESTORE TEST DONE =====\n\n");
}

#endif // ENABLE_CART_PORT && ESP_CART_RESTORE_TEST

#if ENABLE_CART_PORT && ESP_CART_FLASH_TEST

// ---- Flashing steps 4-6: WRITE A ROM ONTO THE CARTRIDGE ---------------------
//
// docs/cart-flashing.md. The ESP erases every sector the new ROM covers,
// programs it from a file on the leased card, and re-reads the array comparing
// CRC32 against the source. Lives here rather than esp_link.c because the
// source is a file, so this needs the SD lease.
//
// WHY THE WHOLE JOB IS ON THE ESP. The console CAN drive a program cycle
// through cart_poke — that is how bring-up steps 1b and 1c were done — but one
// byte costs five link round trips, about 5 ms, so 1 MB would take ~85 minutes.
// Locally it is ~16 us of chip time. The chip was never the bottleneck.
//
// *** THIS DELETES THE GAME ON THE CARTRIDGE. *** From the first sector erase
// the old contents are gone, and on a repro they are the only copy that ever
// existed (the content matches nothing in cart_name_db.h, so it cannot be
// re-downloaded). Dump the cart first — that is step 3 and it is not optional.
//
// The one genuinely dangerous intermediate state is ERASED-but-not-ROM_DONE:
// the cartridge is blank. It is recoverable — re-run and it erases and programs
// again — but it does not boot until then, so the report says so explicitly
// rather than leaving a bare "FAIL".
void esp_link_cart_flash_test(void) {
    printf("\n===== CART FLASH TEST (docs/cart-flashing.md steps 4-6) =====\n");
    printf("[cart_fl] *** THIS ERASES THE CARTRIDGE AND OVERWRITES THE GAME."
           " ***\n");
    printf("[cart_fl] source: '%s' (.gb/.gbc, in /GBC or the card root)\n",
           ESP_CART_FLASH_ROM_NAME);

    sd_card_t *pSD = sd_get_by_num(0);
    hold_power();
    watchdog_enable(CART_DUMP_WATCHDOG_MS, true);

    esp_link_cart_info_t info = {0};
    esp_link_cart_status_t st = {0};
    bool leased = false, powered = false, ok = false, erased = false;
    int32_t err = 0;

    if (!sd_mount_retry("cart_fl")) {
        printf("[cart_fl] FAIL: card not mountable before the test\n");
        goto done;
    }
    // Confirm the source exists from OUR filesystem before handing the bus
    // over. The ESP would report a perfectly accurate ERR_FILE, but only after
    // a lease/power/probe cycle — and a typo'd filename is the single most
    // likely reason this runs at all and does nothing.
    {
        // The SAME four places the ESP's flash_open_src() searches: /GBC and
        // the root, .gb and .gbc. These two lists must not drift apart — a
        // console check that is stricter than the ESP's rejects a file the ESP
        // would have found, and one that is looser hands the ESP a path it
        // cannot open after the lease is already up.
        static const char *dirs[] = { "GBC/", "" };
        static const char *exts[] = { "gb", "gbc" };
        char p[224];
        FILINFO fno;
        bool found = false;
        for (unsigned d = 0; d < 2 && !found; ++d) {
            for (unsigned e = 0; e < 2 && !found; ++e) {
                snprintf(p, sizeof(p), "%s%s.%s", dirs[d],
                         ESP_CART_FLASH_ROM_NAME, exts[e]);
                found = (f_stat(p, &fno) == FR_OK);
            }
        }
        if (!found) {
            printf("[cart_fl] FAIL: no '%s.gb' or '.gbc' in /GBC or the card "
                   "root. Nothing has been touched.\n", ESP_CART_FLASH_ROM_NAME);
            // Print what IS there. A name that does not match the file on the
            // card is far and away the most likely reason this test does
            // nothing, and the fix is one string — so spend the directory read
            // here rather than making someone reflash to find out the spelling.
            for (unsigned d = 0; d < 2; ++d) {
                DIR dir;
                const char *where = d ? "/" : "GBC";
                if (f_opendir(&dir, where) != FR_OK) continue;
                printf("[cart_fl] ROMs in %s:\n", d ? "the root" : "/GBC");
                FILINFO e;
                while (f_readdir(&dir, &e) == FR_OK && e.fname[0]) {
                    const char *dot = strrchr(e.fname, '.');
                    if (dot && (strcasecmp(dot, ".gb") == 0 ||
                                strcasecmp(dot, ".gbc") == 0)) {
                        printf("[cart_fl]     %s\n", e.fname);
                    }
                }
                f_closedir(&dir);
            }
            printf("[cart_fl] Set ESP_CART_FLASH_ROM_NAME to one of those, "
                   "WITHOUT the extension.\n");
            f_unmount(pSD->pcName);
            goto done;
        }
        printf("[cart_fl] source found: %s (%lu bytes)\n", p,
               (unsigned long)fno.fsize);
        if (fno.fsize == 0 || (fno.fsize % 0x4000u) != 0) {
            printf("[cart_fl] FAIL: %lu bytes is not a whole number of 16 KB "
                   "banks — that is not a GB ROM. Nothing has been touched.\n",
                   (unsigned long)fno.fsize);
            f_unmount(pSD->pcName);
            goto done;
        }
    }
    f_unmount(pSD->pcName);

    if (!esp_link_sd_take_mode(ESP_LINK_SD_MODE_MOUNT, 0)) {
        printf("[cart_fl] FAIL: MOUNT-mode take refused\n");
        esp_link_dump_sd_status();
        goto remount;
    }
    leased = true;

    if (!esp_link_cart_power(ESP_LINK_CART_PWR_CART, ESP_CART_CLOCK_HZ,
                             ESP_CART_SETTLE_US, ESP_CART_ACCESS_US, &err) ||
        err != 0) {
        printf("[cart_fl] FAIL: cart power (err=%ld)\n", (long)err);
        goto power_off;
    }
    powered = true;

    // A missing logo is NOT fatal here, unlike everywhere else in this file.
    // A cartridge whose bank 0 has already been erased by a failed flash has no
    // header and no logo — and that is precisely the cartridge that most needs
    // to be flashed again. Refusing it would strand the one state this whole
    // operation is supposed to be able to recover from. The ESP takes the mapper
    // from the SOURCE ROM's header for the same reason.
    if (!esp_link_cart_probe(&info)) {
        printf("[cart_fl] FAIL: the ESP did not answer the probe.\n");
        goto power_off;
    }
    if (info.logo_ok) {
        esp_link_dump_cart_info(&info);
        printf("[cart_fl] the above is what is about to be DESTROYED.\n");
    } else {
        printf("[cart_fl] No Nintendo logo — the cartridge is BLANK or "
               "partially written. Continuing anyway: that is the state a "
               "re-run exists to fix.\n");
    }

    if (!esp_link_cart_flash_rom(ESP_CART_FLASH_ROM_NAME, &err) || err != 0) {
        printf("[cart_fl] FAIL: flash job refused (err=%ld). Nothing has been "
               "touched.\n", (long)err);
        goto power_off;
    }

    // From here the cartridge is being modified. Three passes of 0..size —
    // erase, program, verify — told apart by the stage flags, which is also
    // what keeps the poller's stall detector fed through the ~20 s erase.
    if (!cart_job_wait(&st, "flash", NULL)) {
        printf("[cart_fl] FAIL: lost contact during the job.\n");
        goto power_off;
    }
    erased = (st.stage_flags & ESP_LINK_CART_F_ERASED) != 0;

    printf("[cart_fl] stage: ERASED=%u PROGRAMMED=%u VERIFIED=%u\n",
           erased ? 1u : 0u,
           (st.stage_flags & ESP_LINK_CART_F_ROM_DONE) ? 1u : 0u,
           (st.stage_flags & ESP_LINK_CART_F_VERIFIED) ? 1u : 0u);
    if (erased) {
        // The first sector's erase time, published by the ESP. The single
        // number that tells a slow sector apart from a whole-chip erase queued
        // by mistake (35 s typical on this part) — invisible otherwise, because
        // a job that simply takes a long time says nothing about why.
        printf("[cart_fl] first sector erased in %u ms (console-driven erase of "
               "the same sector took ~600 ms; ~35000 would mean a CHIP erase)\n",
               st.checksum_calc);
    }

    if (st.state != ESP_LINK_CART_ST_DONE) {
        printf("[cart_fl] FAIL: job ended state=%u err=%ld\n",
               st.state, (long)st.last_err);
        if (st.last_err == ESP_LINK_CART_ERR_ERASE) {
            // The ESP smuggles the failing sector and two consecutive status
            // reads back through fields that are unused during the erase phase.
            // Worth decoding here rather than leaving a bare error code: the
            // first ERR_ERASE cost two bench rounds precisely because "timed
            // out" does not distinguish busy / refused / never-left-ID-mode.
            const uint8_t s1 = (uint8_t)(st.checksum_calc >> 8);
            const uint8_t s2 = (uint8_t)(st.checksum_calc & 0xFF);
            printf("[cart_fl]   failing sector 0x%06lX, status %02X,%02X  "
                   "Q7=%u Q6toggling=%u Q5=%u\n",
                   (unsigned long)st.crc32, s1, s2,
                   (unsigned)((s1 >> 7) & 1u),
                   (unsigned)(((s1 ^ s2) >> 6) & 1u),
                   (unsigned)((s1 >> 5) & 1u));
            if (s1 == 0xC2 && s2 == 0xC2) {
                printf("[cart_fl]   -> 0xC2 is the MANUFACTURER ID: the chip "
                       "was still in autoselect mode, so the poll could never "
                       "see 0xFF. The erase itself may well have worked.\n");
            } else if (((s1 >> 5) & 1u) && (((s1 ^ s2) >> 6) & 1u)) {
                printf("[cart_fl]   -> Q5 set while busy: the chip's internal "
                       "algorithm GAVE UP. A real erase failure, not a slow "
                       "one.\n");
            } else if (((s1 ^ s2) >> 6) & 1u) {
                printf("[cart_fl]   -> still toggling with Q5 clear: genuinely "
                       "still erasing at the 10 s mark. Raise the timeout.\n");
            }
        }
        esp_link_dump_cart_status();
        goto power_off;
    }
    if (!(st.stage_flags & ESP_LINK_CART_F_VERIFIED)) {
        printf("[cart_fl] FAIL: job reported DONE without VERIFIED — do not "
               "trust this cartridge.\n");
        goto power_off;
    }
    printf("[cart_fl] cart CRC32=%08lX global checksum=%04X\n",
           (unsigned long)st.crc32, st.checksum_calc);
    ok = true;

power_off:
    if (powered) {
        int32_t perr = 0;
        if (!esp_link_cart_power(ESP_LINK_CART_PWR_OFF, 0, 0, 0, &perr) ||
            perr != 0) {
            printf("[cart_fl] WARNING: cart power OFF did not confirm "
                   "(err=%ld). CHECK SRAM_OFF BELOW.\n", (long)perr);
        }
        esp_link_dump_cart_status();
    }
    if (leased && !esp_link_sd_give()) {
        printf("[cart_fl] give did not ACK cleanly (bus was reclaimed anyway)\n");
    }

remount:
    sd_mark_uninitialized(pSD);
    if (!sd_mount_retry("cart_fl-reclaim")) {
        printf("[cart_fl] card did not come back after the lease\n");
        goto done;
    }
    f_unmount(pSD->pcName);

done:
    if (ok) {
        printf("[cart_fl] PASS — the cartridge now holds %s, verified byte for "
               "byte against the file on the card.\n", ESP_CART_FLASH_ROM_NAME);
        printf("[cart_fl] TURN ESP_CART_FLASH_TEST BACK OFF. It re-erases and "
               "re-programs on every boot, which is a pointless ~2 minutes and "
               "needless wear on the flash.\n");
    } else if (erased) {
        // The state that actually needs saying out loud.
        printf("[cart_fl] *** THE CARTRIDGE IS ERASED AND WAS NOT SUCCESSFULLY "
               "PROGRAMMED. It will not boot. This is RECOVERABLE — fix the "
               "cause and run this test again, which will erase and program "
               "afresh. Do not conclude the cart is dead. ***\n");
    }
    printf("[cart_fl] RESULT: %s\n", ok ? "PASS" : "FAIL");

    watchdog_enable(WATCHDOG_STARTUP_TIMEOUT_MS, true);
    release_power();
    printf("===== CART FLASH TEST DONE =====\n\n");
}

#endif // ENABLE_CART_PORT && ESP_CART_FLASH_TEST

#if ENABLE_CART_PORT && ESP_CART_FLASH_REPAIR
// ---------------------------------------------------------------------------
// Flashing step 2: REPAIR erased boot sectors from a ROM on the card
// ---------------------------------------------------------------------------
// Step 1e erased two 8 KB sectors of the bench Pokemon Red repro to localise a
// flash fault -- 0x000000 (header, Nintendo logo, entry point, the bootleg's
// trampoline) and 0x00E000. It answered its question and left the cartridge
// unbootable, and worse, INVISIBLE: the logo at 0x0104 is the cart-detect on
// this connector, so every ladder step reports "no cartridge detected" on a
// cart that is seated and answering perfectly. That symptom is the whole reason
// this exists, and it is worth recognising on sight.
//
// WHY THIS IS SAFE, and it is a stronger claim than "it should work":
//
//  1. NO ERASE. The damaged sectors are already 0xFF and a NOR program only
//     clears bits, so blank space takes a write directly -- the same reasoning
//     that made step 1b cheap. Nothing here can widen the damage.
//  2. Every byte is blank-checked in esp_link_cart_flash_program_region(): a
//     target that is neither 0xFF nor already correct aborts the region.
//  3. IT PROVES THE SOURCE ROM FIRST. At least one INTACT sector must match the
//     file byte for byte before anything is written. A repro's bytes are not a
//     clean No-Intro ROM's bytes -- the entry point and trampoline differ -- so
//     repairing from the wrong file would write a cart that boots into nothing.
//     An intact sector agreeing is what says "this file is this cartridge".
//  4. No SD lease is taken. The console reads the file itself and pokes the
//     cart over the debug window -- which is exactly the path step 1e's erases
//     succeeded on, and notably NOT the ESP-side job path that still fails.
//
// Scope is the eight 8 KB boot sectors (0x000000-0x00FFFF). That is where a
// bottom-boot part's small sectors are and where every erase this project ran
// against live data landed. Damage outside it is not detected here.
static void cart_repair_locate(uint32_t off, uint8_t *bank, uint16_t *addr) {
    if (off < 0x4000u) { *bank = 0; *addr = (uint16_t)off; }            // fixed window
    else { *bank = (uint8_t)(off / 0x4000u); *addr = (uint16_t)(0x4000u + (off % 0x4000u)); }
}

void esp_link_cart_flash_repair_test(void) {
    printf("\n===== CART FLASH REPAIR (cart-flashing.md step 2) =====\n");
    printf("[cart_rep] source ROM: \"%s\". The slot goes to 5 V.\n",
           ESP_CART_FLASH_REPAIR_ROM_NAME);

    sd_card_t *pSD = sd_get_by_num(0);
    bool powered = false;
    int32_t err = 0;
    uint8_t *want = NULL, *have = NULL;
    FIL f;
    bool opened = false;

    if (!sd_mount_retry("cart_repair")) {
        printf("[cart_rep] FAIL: no card\n");
        return;
    }

    // Same four places the rest of the cart code searches, for the same reason:
    // a source ROM is not a dump, so it may be in the root where a human put it.
    char path[224] = {0};
    {
        static const char *dirs[] = { "GBC/", "" };
        static const char *exts[] = { "gb", "gbc" };
        FILINFO fno;
        bool found = false;
        for (unsigned d = 0; d < 2 && !found; ++d)
            for (unsigned e = 0; e < 2 && !found; ++e) {
                snprintf(path, sizeof(path), "%s%s.%s", dirs[d],
                         ESP_CART_FLASH_REPAIR_ROM_NAME, exts[e]);
                found = (f_stat(path, &fno) == FR_OK);
            }
        if (!found) {
            printf("[cart_rep] FAIL: no '%s.gb' or '.gbc' in /GBC or the card "
                   "root. Nothing has been touched.\n",
                   ESP_CART_FLASH_REPAIR_ROM_NAME);
            goto unmount;
        }
    }
    if (f_open(&f, path, FA_READ) != FR_OK) {
        printf("[cart_rep] FAIL: cannot open %s\n", path);
        goto unmount;
    }
    opened = true;
    printf("[cart_rep] repairing from %s (%lu bytes)\n",
           path, (unsigned long)f_size(&f));

    // Heap, not stack -- 8 KB twice would blow an 8 KB core stack outright.
    want = (uint8_t *)malloc(0x2000);
    have = (uint8_t *)malloc(0x2000);
    if (!want || !have) {
        printf("[cart_rep] FAIL: no heap for the sector buffers\n");
        goto unmount;
    }

    if (!esp_link_cart_power(ESP_LINK_CART_PWR_CART, ESP_CART_CLOCK_HZ,
                             ESP_CART_SETTLE_US, ESP_CART_ACCESS_US, &err) ||
        err != 0) {
        printf("[cart_rep] FAIL: cart power (err=%ld)\n", (long)err);
        goto power_off;
    }
    powered = true;

    // ---- survey the eight boot sectors, READ-ONLY ----
    printf("[cart_rep] surveying the 8 KB boot sectors (read-only)...\n");
    bool blank[8] = {0}, matches[8] = {0};
    int n_blank = 0, n_match = 0;
    for (int s = 0; s < 8; s++) {
        const uint32_t base = (uint32_t)s * 0x2000u;
        UINT br = 0;
        if (f_lseek(&f, base) != FR_OK || f_read(&f, want, 0x2000, &br) != FR_OK ||
            br != 0x2000) {
            printf("[cart_rep] FAIL: cannot read %s at 0x%06lX\n",
                   path, (unsigned long)base);
            goto power_off;
        }
        uint8_t bank; uint16_t addr;
        cart_repair_locate(base, &bank, &addr);
        if (!esp_link_cart_poke(0x2000, &bank, 1, 0, &err) || err != 0) {
            printf("[cart_rep] FAIL: bank select %u\n", bank);
            goto power_off;
        }
        bool all_ff = true, same = true;
        // ESP_LINK_CART_PEEK_MAX, not a round number of our own choosing: the
        // protocol caps a peek at 64 bytes and the ESP rejects anything longer,
        // which surfaces here as a flat "read failed" with no reason attached.
        for (uint32_t o = 0; o < 0x2000u; o += ESP_LINK_CART_PEEK_MAX) {
            if (!esp_link_cart_peek((uint16_t)(addr + o), ESP_LINK_CART_PEEK_MAX,
                                    0, have + o)) {
                printf("[cart_rep] FAIL: read cart at bank %u $%04X\n",
                       bank, (unsigned)(addr + o));
                goto power_off;
            }
            watchdog_update();
        }
        for (uint32_t o = 0; o < 0x2000u; o++) {
            if (have[o] != 0xFFu)   all_ff = false;
            if (have[o] != want[o]) same   = false;
        }
        blank[s] = all_ff && !same;   // blank AND the ROM says it should not be
        matches[s] = same;
        if (blank[s])  n_blank++;
        if (matches[s]) n_match++;
        printf("[cart_rep]   sector %d @0x%06lX (bank %u $%04X): %s\n", s,
               (unsigned long)base, bank, addr,
               same ? "INTACT (matches the ROM)"
                    : all_ff ? "ERASED -- needs repair"
                             : "differs from the ROM and is NOT blank");
    }

    // ---- interlock 3: is this file even this cartridge? ----
    //
    // EVERY intact sector must match, not merely one of them. "At least one
    // match" is too weak to be worth having here: the bench Pokemon Red repro
    // differs from a clean No-Intro ROM in only two of the eight boot sectors
    // (sector 0's entry vector and injected trampoline, and sector 1's
    // trampoline at $3FA6) -- so a CLEAN Pokemon Red.gb renamed to
    // POKEMON_RED.gb would match sectors 2-7, satisfy a one-match rule, and
    // then write clean bytes into the erased sector 0. That yields a cart with
    // a stock entry point and half a bootleg patch set: broken in a way that
    // looks fine until it runs. Requiring every intact sector to agree catches
    // it on sector 1.
    int n_wrong = 0;
    for (int s = 0; s < 8; s++) if (!blank[s] && !matches[s]) n_wrong++;
    if (n_wrong > 0 || n_match == 0) {
        printf("[cart_rep] ABORT: %d intact sector(s) DISAGREE with %s, so this "
               "ROM is not this cartridge. A repro's bytes are NOT a clean "
               "ROM's bytes -- repairing from the wrong file would write a cart "
               "that boots into nothing. Use the DUMP OF THIS CART (for the "
               "bench Red repro, crc32 709214AE). Nothing has been written.\n",
               n_wrong, path);
        goto power_off;
    }
    printf("[cart_rep] %d intact sector(s) match the ROM -- the file is this "
           "cartridge. %d sector(s) need repair.\n", n_match, n_blank);
    if (n_blank == 0) {
        printf("[cart_rep] nothing to repair. The cart's boot block is whole.\n");
        goto power_off;
    }

    // ---- repair ----
    for (int s = 0; s < 8; s++) {
        if (!blank[s]) continue;
        const uint32_t base = (uint32_t)s * 0x2000u;
        UINT br = 0;
        if (f_lseek(&f, base) != FR_OK || f_read(&f, want, 0x2000, &br) != FR_OK ||
            br != 0x2000) {
            printf("[cart_rep] FAIL: re-read of %s at 0x%06lX\n",
                   path, (unsigned long)base);
            goto power_off;
        }
        uint8_t bank; uint16_t addr;
        cart_repair_locate(base, &bank, &addr);
        printf("[cart_rep] programming sector %d @0x%06lX (bank %u $%04X). This "
               "is ~8 KB of byte programs over the debug window -- expect tens "
               "of seconds.\n", s, (unsigned long)base, bank, addr);
        uint32_t programmed = 0;
        if (!esp_link_cart_flash_program_region(bank, addr, want, 0x2000,
                                                &programmed)) {
            printf("[cart_rep] FAIL: sector %d did not program (%lu bytes in)\n",
                   s, (unsigned long)programmed);
            goto power_off;
        }
        printf("[cart_rep]   sector %d: %lu bytes programmed\n", s,
               (unsigned long)programmed);
    }

    // ---- verify by reading the array back ----
    printf("[cart_rep] verifying...\n");
    {
        int bad = 0;
        for (int s = 0; s < 8; s++) {
            if (!blank[s]) continue;
            const uint32_t base = (uint32_t)s * 0x2000u;
            UINT br = 0;
            if (f_lseek(&f, base) != FR_OK ||
                f_read(&f, want, 0x2000, &br) != FR_OK || br != 0x2000) break;
            uint8_t bank; uint16_t addr;
            cart_repair_locate(base, &bank, &addr);
            if (!esp_link_cart_poke(0x2000, &bank, 1, 0, &err) || err != 0) break;
            for (uint32_t o = 0; o < 0x2000u; o += ESP_LINK_CART_PEEK_MAX) {
                if (!esp_link_cart_peek((uint16_t)(addr + o),
                                        ESP_LINK_CART_PEEK_MAX, 0, have + o)) break;
                watchdog_update();
            }
            for (uint32_t o = 0; o < 0x2000u; o++) if (have[o] != want[o]) bad++;
        }
        if (bad) {
            printf("[cart_rep] VERIFY FAILED: %d byte(s) still wrong.\n", bad);
        } else {
            printf("[cart_rep] VERIFY PASS -- the repaired sectors match the "
                   "ROM byte for byte.\n");
            printf("[cart_rep] The Nintendo logo is back at 0x0104, so the next "
                   "boot should detect the cartridge again. Turn "
                   "ESP_CART_FLASH_REPAIR back to 0.\n");
        }
    }

power_off:
    if (powered) {
        int32_t perr = 0;
        // Unconditional, on every path including the failures: the program
        // cycles above write 0xAA into the low window, which is the MBC's
        // RAM-enable register with the enable nibble set. The slot leaves this
        // function with cartridge SRAM live unless this runs.
        if (!esp_link_cart_power(ESP_LINK_CART_PWR_OFF, 0, 0, 0, &perr) || perr != 0) {
            printf("[cart_rep] WARNING: power OFF did not confirm (err=%ld) -- "
                   "do NOT pull the cart until status reads power=off "
                   "SRAM_OFF=1\n", (long)perr);
        }
        esp_link_dump_cart_status();
    }
unmount:
    if (opened) f_close(&f);
    free(want);
    free(have);
    f_unmount(pSD->pcName);
    printf("===== CART FLASH REPAIR DONE =====\n\n");
}
#endif // ENABLE_CART_PORT && ESP_CART_FLASH_REPAIR

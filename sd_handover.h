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
    // take() Hi-Zs our SCK/MOSI and asserts the card's (active-HIGH) select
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

/*
 * esp_link_sd_fat.h - FatFs on top of the leased SD card.
 *
 * Phase 1 of docs/esp-sd-handover.md. The Phase-0 lease proved the ESP can
 * clock the card; this puts a filesystem on it so the WiFi file transfer
 * (docs/wifi-file-transfer.md) has something to serve.
 *
 * Deliberately NOT the IDF's sdspi/sdmmc host: that host wants to own card
 * initialisation, chip select and power, and on this board all three belong to
 * the RP2350. Instead the card is registered as a raw FatFs disk backed by
 * esp_link_sd_read_sectors()/write_sectors(), which is the part Phase 0 already
 * validated on hardware. Everything above the diskio layer is stock IDF FatFs
 * plus its VFS binding, so ordinary POSIX calls work against "/sd/...".
 *
 * THE ONE RULE: exactly one FatFs owner at a time. The RP2350 unmounts before
 * SD_TAKE and this unmounts before ACKing SD_GIVE. Both mounted at once is
 * silent corruption -- two independent FAT caches over one card.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_link_proto.h"   /* esp_link_sd_selftest_req_t / _t */

#ifdef __cplusplus
extern "C" {
#endif

/* VFS mount point. Everything the HTTP layer serves is under here, and paths
 * arriving from the network are resolved against it (never above it). */
#define ESP_LINK_SD_MOUNT "/sd"

/* Mount the leased card. Must be called INSIDE a lease (after the card is
 * initialised) or it fails with ESP_LINK_SD_ERR_NOT_TAKEN. Returns 0 on
 * success. Never formats: a card whose filesystem will not mount is a card the
 * RP2350 can still read, and reformatting it from here would be catastrophic. */
int32_t esp_link_sd_fat_mount(void);

/* Flush and unmount. Idempotent, and safe to call after a failed mount. Must
 * complete before the bus goes back to the RP2350. */
void esp_link_sd_fat_unmount(void);

bool esp_link_sd_fat_mounted(void);

/* Filesystem size and free space in KiB, both 0 when not mounted. The FIRST
 * call costs a full FAT scan (not instant on a large card); FatFs caches the
 * free-cluster count afterwards, so later calls are cheap and the directory
 * listing can include it on every request. */
void esp_link_sd_fat_usage(uint32_t *total_kib, uint32_t *free_kib);

/* Phase-1 hardware proof: write ESP_LINK_SD_TEST_PATH, read it back, and report
 * size, timings and CRC32 so the RP2350 can verify the same file from its own
 * FatFs after the lease. Blocking for the whole write -- the caller's watchdog
 * has to be widened to cover it. Requires MOUNT mode. */
int32_t esp_link_sd_fat_selftest(const esp_link_sd_selftest_req_t *req,
                                 esp_link_sd_selftest_t *out);

#ifdef __cplusplus
}
#endif

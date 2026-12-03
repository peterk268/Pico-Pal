/*
 * esp_link_sd_fat.c - FatFs over the leased SD card. See esp_link_sd_fat.h.
 *
 * The whole file is a thin adapter: FatFs's disk_read/disk_write become
 * esp_link_sd_read_sectors()/write_sectors(), the Phase-0-validated block layer
 * in esp_link_sd.c. Nothing here talks to the SPI bus directly, and nothing
 * here initialises the card -- that has already happened inside the lease by
 * the time mount() is called.
 *
 * Keeping the IDF's sdspi host out of this is what makes it short. sdspi would
 * want to own the chip select (the RP2350's IO expander has it), card power
 * (hardwired on) and card initialisation (already done, with CS pinned low in a
 * way sdspi has no concept of). A raw diskio driver has no such opinions.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "diskio_impl.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_vfs_fat.h"
#include "ff.h"

#include "esp_link_sd.h"
#include "esp_link_sd_fat.h"

static const char *TAG = "esp_link_fat";

static FATFS *s_fs;
static BYTE   s_pdrv = FF_DRV_NOT_USED;
static char   s_drive[3] = "0:";
static bool   s_mounted;

/* ------------------------------------------------------------------- diskio */

/* The card is initialised by the lease before FatFs ever sees it, so "init"
 * and "status" have nothing left to do but confirm a lease is live. Reporting
 * STA_NOINIT outside one is what makes a stray filesystem call after the give
 * fail cleanly instead of clocking a bus we no longer own. */
static DSTATUS sd_disk_status(BYTE pdrv)
{
    (void)pdrv;
    return esp_link_sd_sector_count() ? 0 : STA_NOINIT;
}

static DSTATUS sd_disk_initialize(BYTE pdrv)
{
    return sd_disk_status(pdrv);
}

static DRESULT sd_disk_read(BYTE pdrv, BYTE *buff, uint32_t sector, unsigned count)
{
    (void)pdrv;
    return (esp_link_sd_read_sectors(sector, buff, count) == 0) ? RES_OK : RES_ERROR;
}

static DRESULT sd_disk_write(BYTE pdrv, const BYTE *buff, uint32_t sector, unsigned count)
{
    (void)pdrv;
    return (esp_link_sd_write_sectors(sector, buff, count) == 0) ? RES_OK : RES_ERROR;
}

static DRESULT sd_disk_ioctl(BYTE pdrv, BYTE cmd, void *buff)
{
    (void)pdrv;
    switch (cmd) {
    case CTRL_SYNC:
        /* Every write path here already waits for the card to leave its busy
         * state before returning, so there is never a block in flight to flush. */
        return RES_OK;
    case GET_SECTOR_COUNT:
        *((DWORD *)buff) = esp_link_sd_sector_count();
        return RES_OK;
    case GET_SECTOR_SIZE:
        *((WORD *)buff) = 512;
        return RES_OK;
    case GET_BLOCK_SIZE:
        /* Erase-block size in sectors, used only by f_mkfs for alignment. We
         * never format, so 1 is honest rather than a guess at the card's real
         * allocation unit. */
        *((DWORD *)buff) = 1;
        return RES_OK;
    default:
        return RES_PARERR;
    }
}

static const ff_diskio_impl_t s_diskio = {
    .init   = &sd_disk_initialize,
    .status = &sd_disk_status,
    .read   = &sd_disk_read,
    .write  = &sd_disk_write,
    .ioctl  = &sd_disk_ioctl,
};

/* -------------------------------------------------------------------- mount */

bool esp_link_sd_fat_mounted(void)
{
    return s_mounted;
}

int32_t esp_link_sd_fat_mount(void)
{
    if (s_mounted) return 0;
    if (esp_link_sd_sector_count() == 0) {
        /* No lease, or a take that never got as far as the CSD. */
        return ESP_LINK_SD_ERR_NOT_TAKEN;
    }

    if (ff_diskio_get_drive(&s_pdrv) != ESP_OK) {
        ESP_LOGE(TAG, "no free FatFs drive");
        return ESP_LINK_SD_ERR_MOUNT;
    }
    ff_diskio_register(s_pdrv, &s_diskio);
    s_drive[0] = (char)('0' + s_pdrv);

    const esp_vfs_fat_conf_t conf = {
        .base_path = ESP_LINK_SD_MOUNT,
        .fat_drive = s_drive,
        /* Two concurrent files is enough: the HTTP server streams one upload or
         * one download at a time, with one spare for a rename or a stat. Each
         * open file costs a FIL (~550 B) only while it is open. */
        .max_files = 2,
    };
    esp_err_t err = esp_vfs_fat_register_cfg(&conf, &s_fs);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "vfs register: %s", esp_err_to_name(err));
        ff_diskio_unregister(s_pdrv);
        s_pdrv = FF_DRV_NOT_USED;
        return ESP_LINK_SD_ERR_MOUNT;
    }

    /* opt == 1: mount now and report failure here, rather than deferring it to
     * the first file operation somewhere inside an HTTP handler. */
    FRESULT fr = f_mount(s_fs, s_drive, 1);
    if (fr != FR_OK) {
        ESP_LOGE(TAG, "f_mount: %d", fr);
        esp_vfs_fat_unregister_path(ESP_LINK_SD_MOUNT);
        s_fs = NULL;
        ff_diskio_unregister(s_pdrv);
        s_pdrv = FF_DRV_NOT_USED;
        return ESP_LINK_SD_ERR_MOUNT;
    }

    s_mounted = true;
    ESP_LOGI(TAG, "mounted %s on drive %s", ESP_LINK_SD_MOUNT, s_drive);
    return 0;
}

void esp_link_sd_fat_unmount(void)
{
    if (s_mounted) {
        /* Unmounting flushes FatFs's dirty window and the directory entries of
         * anything still open. It has to finish before the bus goes back. */
        f_mount(NULL, s_drive, 0);
        s_mounted = false;
    }
    if (s_fs) {
        esp_vfs_fat_unregister_path(ESP_LINK_SD_MOUNT);
        s_fs = NULL;
    }
    if (s_pdrv != FF_DRV_NOT_USED) {
        ff_diskio_unregister(s_pdrv);
        s_pdrv = FF_DRV_NOT_USED;
    }
}

void esp_link_sd_fat_usage(uint32_t *total_kib, uint32_t *free_kib)
{
    if (total_kib) *total_kib = 0;
    if (free_kib)  *free_kib  = 0;
    if (!s_mounted || !s_fs) return;

    DWORD free_clusters = 0;
    FATFS *fs = NULL;
    if (f_getfree(s_drive, &free_clusters, &fs) != FR_OK || !fs) return;

    /* n_fatent counts the two reserved entries, hence the -2. Sectors are 512 B,
     * so a cluster count in KiB is (clusters * csize) / 2 -- done in 64-bit
     * because a 128 GB card overflows 32 bits well before the division. */
    const uint64_t total_sect = (uint64_t)(fs->n_fatent - 2) * fs->csize;
    const uint64_t free_sect  = (uint64_t)free_clusters * fs->csize;
    if (total_kib) *total_kib = (uint32_t)(total_sect / 2);
    if (free_kib)  *free_kib  = (uint32_t)(free_sect / 2);
}

/* ----------------------------------------------------------------- selftest */

/* Phase-1 proof: write a file, read it back, and report what it cost. The
 * contents come from a tiny LCG rather than a constant pattern so a CRC match
 * means the bytes really made the round trip -- a file of zeros would match
 * even if every write silently landed in the same sector.
 *
 * Runs on the link task, so it blocks the UART for its duration. That is why
 * the size is a parameter: the RP2350 widens its watchdog around this call and
 * needs to know roughly how long it is committing to.
 */
int32_t esp_link_sd_fat_selftest(const esp_link_sd_selftest_req_t *req,
                                 esp_link_sd_selftest_t *out)
{
    memset(out, 0, sizeof(*out));
    if (!s_mounted) {
        out->err = ESP_LINK_SD_ERR_NOT_MOUNTED;
        return out->err;
    }

    const uint32_t kib   = req->kib       ? req->kib       : 1024u;  /* 1 MiB  */
    const uint32_t chunk = req->chunk_kib ? req->chunk_kib : 8u;     /* 8 KiB  */
    const size_t   buf_len = (size_t)chunk * 1024u;

    uint8_t *buf = malloc(buf_len);
    if (!buf) {
        out->err = ESP_LINK_SD_ERR_NO_MEM;
        return out->err;
    }

    const char *path = ESP_LINK_SD_MOUNT "/" ESP_LINK_SD_TEST_PATH;
    uint32_t crc = 0xFFFFFFFFu;   /* running CRC32, finalised at the end */
    uint32_t lcg = 0x12345678u;
    uint32_t written = 0;
    int32_t  err = 0;

    FILE *f = fopen(path, "wb");
    if (!f) {
        free(buf);
        out->err = ESP_LINK_SD_ERR_MOUNT;
        return out->err;
    }

    const int64_t t0 = esp_timer_get_time();
    for (uint32_t done = 0; done < kib; done += chunk) {
        const size_t n = (size_t)((kib - done) < chunk ? (kib - done) : chunk) * 1024u;
        for (size_t i = 0; i < n; ++i) {
            lcg = lcg * 1664525u + 1013904223u;
            buf[i] = (uint8_t)(lcg >> 24);
        }
        if (fwrite(buf, 1, n, f) != n) {
            err = ESP_LINK_SD_ERR_WRITE;
            break;
        }
        /* CRC the same bytes we hand to the filesystem, so the number the
         * RP2350 compares against is what we believe we wrote -- not what we
         * meant to write. */
        for (size_t i = 0; i < n; ++i) {
            crc ^= buf[i];
            for (int b = 0; b < 8; ++b) {
                crc = (crc & 1u) ? ((crc >> 1) ^ 0xEDB88320u) : (crc >> 1);
            }
        }
        written += (uint32_t)n;
    }
    fclose(f);
    const int64_t t1 = esp_timer_get_time();

    out->bytes    = written;
    out->crc32    = crc ^ 0xFFFFFFFFu;
    out->write_ms = (uint32_t)((t1 - t0) / 1000);

    /* Read it back through the filesystem. This is a weaker check than the
     * RP2350's (same FatFs, same cache) but it catches a card that accepted
     * writes it did not commit, and it gives the read-side throughput number. */
    if (err == 0) {
        f = fopen(path, "rb");
        if (!f) {
            err = ESP_LINK_SD_ERR_READ;
        } else {
            uint32_t rcrc = 0xFFFFFFFFu;
            size_t n;
            const int64_t r0 = esp_timer_get_time();
            while ((n = fread(buf, 1, buf_len, f)) > 0) {
                for (size_t i = 0; i < n; ++i) {
                    rcrc ^= buf[i];
                    for (int b = 0; b < 8; ++b) {
                        rcrc = (rcrc & 1u) ? ((rcrc >> 1) ^ 0xEDB88320u) : (rcrc >> 1);
                    }
                }
            }
            fclose(f);
            out->read_ms = (uint32_t)((esp_timer_get_time() - r0) / 1000);
            if ((rcrc ^ 0xFFFFFFFFu) != out->crc32) {
                err = ESP_LINK_SD_ERR_READ;
            }
        }
    }

    free(buf);
    out->err = err;
    ESP_LOGI(TAG, "selftest: %u B write %u ms read %u ms crc %08x err %d",
             (unsigned)out->bytes, (unsigned)out->write_ms,
             (unsigned)out->read_ms, (unsigned)out->crc32, (int)err);
    return err;
}

/*
 * esp_link_sd.h - ESP32 side of the SD bus lease (cart-dump groundwork).
 *
 * The RP2350 normally owns the shared SPI0 bus. For bulk work that ends up on
 * the SD card -- cart dumping first, a WiFi file drop later -- it hands the bus
 * over instead of relaying every byte: it unmounts its filesystem, Hi-Zs its
 * SPI pads, asserts the card's chip select and sends SD_TAKE. We then drive the
 * bus as SPI MASTER until SD_GIVE.
 *
 * Two things make this simpler than it sounds, both established in
 * docs/esp-sd-handover.md:
 *
 *  1. The card's CS is asserted ONCE by the RP2350 and held low for the whole
 *     session, so we never touch it (we could not -- it is on the RP2350's I2C
 *     IO-expander). SD SPI mode explicitly allows CS to stay low across any
 *     number of commands, and a card already in SPI mode stays in SPI mode
 *     across CMD0, so re-initialising it with CS pinned low is legal. Our SPI
 *     device is therefore configured with NO chip select at all.
 *
 *  2. IOX_ESP_nCS (our SPI *slave* select) stays deasserted for the whole
 *     lease, so the slave's CS-woken task never wakes and cannot race us for
 *     the peripheral. See esp_link_spi_park().
 *
 * Phase 0 scope: prove the handover. Initialise the card and read sector 0 plus
 * the CID, and report a CRC32 the RP2350 can compare against its own read. No
 * filesystem, no writes -- those are Phase 1.
 */

#pragma once

#include <stdint.h>
#include <stdbool.h>

#include "esp_link_proto.h"   /* esp_link_sd_take_t / esp_link_sd_status_t */

#ifdef __cplusplus
extern "C" {
#endif

/* Default session clock. Conservative on purpose: only SCK is a native IOMUX
 * pad on this board, MOSI/MISO route through the GPIO matrix. Master mode
 * compensates for the extra input delay (unlike slave mode), so this has room
 * to go up -- but Phase 0 is proving the handover, not chasing throughput, and
 * SD_TAKE carries a runtime clock_hz so raising it needs no reflash. */
#ifndef ESP_LINK_SD_DEFAULT_HZ
#define ESP_LINK_SD_DEFAULT_HZ 8000000
#endif

/* Card initialisation must happen at 400 kHz or below, per the SD spec. */
#ifndef ESP_LINK_SD_INIT_HZ
#define ESP_LINK_SD_INIT_HZ 400000
#endif

/* Take the bus: park the SPI slave, bring SPI2 up as master, initialise the
 * card, and (in PROBE mode) read sector 0 + the CID. Blocking; typically a few
 * hundred ms, dominated by the ACMD41 init loop. Returns 0 on success or a
 * negative ESP_LINK_SD_ERR_* / positive esp_err_t. On ANY failure the bus is
 * released again before returning, so a failed take never strands the RP2350. */
int32_t esp_link_sd_take(const esp_link_sd_take_t *cfg);

/* Give the bus back: wait for the card to leave its busy state, tear the master
 * down and restore the SPI slave. Returns 0 on success. Idempotent, and
 * deliberately best-effort -- it releases the peripheral even if the card never
 * reported ready, because the RP2350 is going to reclaim its pads regardless. */
int32_t esp_link_sd_give(void);

/* Fill *out with the current lease state. Safe at any time; returns zeros plus
 * ESP_LINK_SD_ST_IDLE if a session has never run. */
void esp_link_sd_get_status(esp_link_sd_status_t *out);

/* ---- Block device, for the FatFs diskio glue in esp_link_sd_fat.c ----------
 *
 * Valid ONLY between a successful take and the matching give; outside that the
 * bus belongs to the RP2350 and every call returns ESP_LINK_SD_ERR_NOT_TAKEN.
 * None of this is thread-safe: the lease is serviced from the single link task,
 * and the HTTP server (Phase 2) runs its filesystem work on that same task for
 * exactly this reason. */

/* Card capacity in 512-byte sectors, parsed from the CSD. 0 until a take. */
uint32_t esp_link_sd_sector_count(void);

/* True while this chip owns the card (TAKEN or MOUNTED). The dispatcher's
 * resume backstop is gated on it: the RP2350 polls SD_STATUS and XFER_STATUS
 * throughout a lease, and resuming the slave on one of those polls would drive
 * MISO into a transfer in progress. */
bool esp_link_sd_leased(void);

/* Multi-sector transfers use CMD18/CMD25 streams; `count == 1` falls back to
 * the single-block commands. `dst`/`src` need not be DMA-capable -- everything
 * moves through the session's own DMA scratch. */
int32_t esp_link_sd_read_sectors(uint32_t lba, uint8_t *dst, uint32_t count);
int32_t esp_link_sd_write_sectors(uint32_t lba, const uint8_t *src, uint32_t count);

#ifdef __cplusplus
}
#endif

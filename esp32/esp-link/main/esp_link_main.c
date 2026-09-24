/*
 * esp-link - resident ESP32 co-processor firmware (step 1).
 *
 * Sole job for now: service the RP2350 link over UART0 (ping / info /
 * reboot-to-download). Everything co-processor (SPI high-speed data, IR,
 * wireless, SD-bus handoff) comes later and builds on this.
 *
 * Version is reported to the RP2350 via GET_INFO. Build a distinct image to
 * make a successful reflash visible:  idf.py -DESP_LINK_FW_MINOR=2 build
 */

#include <stddef.h>   /* NULL */

#include "esp_link_device.h"
#include "esp_link_spi.h"
#include "esp_link_bt.h"

#ifndef ESP_LINK_FW_MAJOR
#define ESP_LINK_FW_MAJOR 1
#endif
#ifndef ESP_LINK_FW_MINOR
#define ESP_LINK_FW_MINOR 0
#endif

/* Start the high-speed SPI slave. Gated so we can build a slave-OFF image to
 * isolate shared-spi0-bus contention with the SD card:
 *   idf.py -DESP_LINK_SPI_SLAVE_ENABLE=0 -DESP_LINK_FW_MINOR=4 build   */
#ifndef ESP_LINK_SPI_SLAVE_ENABLE
#define ESP_LINK_SPI_SLAVE_ENABLE 1
#endif

/* Phase 0 feasibility gate: bring up the BT Classic A2DP source. Default OFF so
 * normal images link the stack (bigger binary) but never start it — identical
 * runtime behaviour to before. Build the BT test image with:
 *   idf.py -DESP_LINK_BT_ENABLE=1 -DESP_LINK_FW_MINOR=12 build   */
#ifndef ESP_LINK_BT_ENABLE
#define ESP_LINK_BT_ENABLE 0
#endif

void app_main(void)
{
    static const esp_link_device_cfg_t cfg = {
        .fw_major   = ESP_LINK_FW_MAJOR,
        .fw_minor   = ESP_LINK_FW_MINOR,
        .on_command = NULL,
    };

    /* Bring up the high-speed SPI slave (its own task on core 1) BEFORE we
     * enter the blocking UART link loop on core 0. */
#if ESP_LINK_SPI_SLAVE_ENABLE
    esp_link_spi_start();
#endif

#if ESP_LINK_BT_ENABLE
    /* In the background (fw 1.43): the link loop below answers straight away
     * and Bluetooth comes up behind it, reading OFF until it has. The cart port
     * never needs it, and made every cold wake wait ~0.8 s for it. */
    esp_link_bt_start_async();
#endif

    esp_link_device_run(&cfg);   /* never returns */
}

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

#ifndef ESP_LINK_FW_MAJOR
#define ESP_LINK_FW_MAJOR 1
#endif
#ifndef ESP_LINK_FW_MINOR
#define ESP_LINK_FW_MINOR 0
#endif

void app_main(void)
{
    static const esp_link_device_cfg_t cfg = {
        .fw_major   = ESP_LINK_FW_MAJOR,
        .fw_minor   = ESP_LINK_FW_MINOR,
        .on_command = NULL,
    };
    esp_link_device_run(&cfg);   /* never returns */
}

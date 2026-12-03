/*
 * esp_link_device.h - ESP32 side of the RP2350 co-processor link.
 *
 * Implements the shared esp_link_proto.h framing over UART0 (the chip's
 * ROM/download UART, wired to RP2350 uart1). Used by both the frozen
 * factory stub and the experimental OTA app.
 */

#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint8_t fw_major;
    uint8_t fw_minor;
    /* Optional: called after each command is serviced (cmd is the request
     * code, e.g. ESP_LINK_CMD_PING). May be NULL. Lets the OTA app mark
     * itself valid only once the link is proven. */
    void (*on_command)(uint8_t cmd);
} esp_link_device_cfg_t;

/* Configure UART0 @115200 and service link commands forever.
 * Never returns. REBOOT_TO_DOWNLOAD is handled internally: it ACKs, then
 * sets RTC_CNTL_FORCE_DOWNLOAD_BOOT and performs an RTC-preserving system
 * reset so the mask ROM enters UART download mode (no GPIO0 needed). */
void esp_link_device_run(const esp_link_device_cfg_t *cfg);

/* Ring the ESP->RP2350 event line (toggle GPIO0, wired to the RP2350's IOX P16
 * doorbell). One call == one edge == one nINT on the RP2350. GPIO0 is lazily
 * configured as an output on the first call (see esp_link_device.c). Later BT
 * phases call this to nudge the RP2350 to poll status over UART. */
void esp_link_event_signal(void);

#ifdef __cplusplus
}
#endif

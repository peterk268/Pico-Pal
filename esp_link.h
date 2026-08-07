/*
 * esp_link.h - RP2350 side of the ESP32 co-processor link.
 *
 * Step 1 scope (see /Users/peter/.claude/plans/i-have-an-esp32-glimmering-pretzel.md):
 *   - bring up the uart1 link to the ESP32 (GPIO8 TX / GPIO9 RX -> ESP UART0)
 *   - runtime ping / info
 *   - software-triggered ROM download entry (no GPIO0 strap pin wired)
 *   - reflash the ESP32 over UART via esp-serial-flasher
 *
 * SPI high-speed path and SD-bus handoff are intentionally out of scope here.
 */

#ifndef ESP_LINK_H
#define ESP_LINK_H

#include <stdint.h>
#include <stdbool.h>
#include "hardware/uart.h"
#include "esp_loader.h"
#include "esp_link_proto.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Hardware wiring (mirrors gpio.h; kept here so esp_link.c need not
 *      include the non-header-guarded gpio.h translation unit) ---- */
#define ESP_LINK_UART          uart1
#define ESP_LINK_UART_TX_PIN   8     /* RP2350 GPIO8  -> ESP UART0 RX (GPIO3) */
#define ESP_LINK_UART_RX_PIN   9     /* RP2350 GPIO9  <- ESP UART0 TX (GPIO1) */
#define ESP_LINK_BAUD          ESP_LINK_BAUD_HINT /* shared, see esp_link_proto.h */

/* IO-expander pins, value-identical to gpio.h IOX_ESP_EN / IOX_ESP_nCS. */
#define ESP_LINK_IOX_ESP_EN    (14 + 48)  /* 62 - active-high ESP enable/reset */
#define ESP_LINK_IOX_ESP_nCS   (12 + 48)  /* 60 - ESP SPI CS (unused in step 1) */

typedef struct {
    uint8_t proto_ver;
    uint8_t running_part;   /* ESP_LINK_PART_FACTORY / ESP_LINK_PART_OTA0 */
    uint8_t fw_major;
    uint8_t fw_minor;
    uint8_t ota_pending;
    uint8_t mac[6];
} esp_link_info_t;

/* Power the ESP32 (IOX_ESP_EN high), bring up uart1, wait for ESP boot.
 * Safe to call once after init_i2c()/config_iox_ports(). */
void esp_link_init(void);

/* Runtime link checks against the resident comms-stub / app. */
bool esp_link_ping(void);
bool esp_link_get_info(esp_link_info_t *out);

/* Ask the running ESP firmware to reboot into ROM UART download mode by
 * setting RTC_CNTL_FORCE_DOWNLOAD_BOOT (no GPIO0 strap needed).
 * Returns true if the stub ACK'd before resetting. */
bool esp_link_request_download(void);

/* Full reflash: connect (triggers download entry) -> erase -> write ->
 * MD5 verify -> reset to run. `offset` must match the ESP partition table.
 * Returns ESP_LOADER_SUCCESS on success. */
esp_loader_error_t esp_link_flash_image(const uint8_t *img, uint32_t len, uint32_t offset);

/* Guarded end-to-end bring-up test (see ESP_LINK_BRINGUP_TEST in settings.h). */
void esp_link_bringup_test(void);

/* Debug: query the ESP's high-speed SPI slave counters over the UART link and
 * print them. Used to diagnose the SPI echo path since the ESP console is off. */
void esp_link_dump_spi_stats(void);

/* Phase A: ask the ESP to pulse its GPIO0 event line (the ESP->RP2350 doorbell,
 * wired to IOX P16). The ESP toggles the pin then ACKs. The RP2350 detects the
 * edge via the IOX nINT + an IOX read (see esp_event_poll() in gpio.h). Returns
 * true if the ESP ACK'd the request. */
bool esp_link_test_event(void);

/* Phase 0: query the ESP's free internal heap + BT state and print them. This is
 * the RAM feasibility gate — how much heap survives the A2DP source running
 * alongside the SPI slave. Returns the BT state (0=off..5=streaming, 0xFF if the
 * query failed) so the caller can watch the connection progress. */
uint8_t esp_link_dump_heap(void);

/* ---- Phase 1: Bluetooth control over the UART link ----
 * All are simple request/response round-trips. Connect/disconnect are
 * fire-and-forget: the ACK means the ESP accepted the command; the real result
 * is observed by polling esp_link_bt_get_status() (state -> CONNECTED/STREAMING
 * or back to READY). States are ESP_LINK_BT_* (esp_link_proto.h). */
bool    esp_link_bt_inquiry(bool start);                       /* start/stop scan */
uint8_t esp_link_bt_found_count(void);                         /* sinks found     */
bool    esp_link_bt_get_found(uint8_t idx, esp_link_bt_dev_t *out);
bool    esp_link_bt_connect(const uint8_t mac[6]);
bool    esp_link_bt_disconnect(void);
bool    esp_link_bt_forget(const uint8_t mac[6]);
bool    esp_link_bt_get_status(esp_link_bt_status_t *out);
/* Same, with the reply timeout spelled out. This is the ONLY BT command that is
 * safe to aim at an ESP which may not be up yet: it is answered straight from
 * the link task with no Bluedroid call behind it, so a short timeout means "not
 * answering", never "busy starting a connect". Used as the wake path's probe --
 * see the BOOTING phase in audio.h. */
bool    esp_link_bt_get_status_ex(esp_link_bt_status_t *out, uint32_t timeout_ms);

/* Optional on-screen progress hook. When a flash (first-install or update) is
 * about to run, esp_link fires BEGIN; on success it fires DONE just before it
 * reboots the whole device to verify; on failure it fires FAIL. Register a
 * callback (from the main.c translation unit, where the display lives) to draw
 * an "Updating Co-Processor" screen. NULL (default) = serial-log only. The
 * up-to-date path fires nothing, so normal boots stay silent. */
typedef enum {
    ESP_LINK_UI_BEGIN,   /* flash starting - show "Updating Co-Processor" */
    ESP_LINK_UI_DONE,    /* flash OK - show "Restarting"; a reboot follows */
    ESP_LINK_UI_FAIL,    /* flash failed - show an error; no reboot        */
} esp_link_ui_evt_t;
typedef void (*esp_link_ui_cb_t)(esp_link_ui_evt_t evt);
void esp_link_set_ui_cb(esp_link_ui_cb_t cb);

/* ---- Hooks called by esp_serial_flasher_port.c (the esp-serial-flasher
 *      USER_DEFINED port). Not intended for general use. ---- */
void esp_link_port_enter_bootloader(void);  /* -> loader_port_enter_bootloader */
void esp_link_port_reset_target(void);      /* -> loader_port_reset_target    */

#ifdef __cplusplus
}
#endif

#endif /* ESP_LINK_H */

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

/* Shared SPI0 pins + the SD card's chip select, mirrored from gpio.h for the
 * bus lease (see esp_link_sd_take). NOTE the polarity: IOX_SD_CS is an
 * ACTIVE-HIGH select -- the board inverts it to the card's nCS, which is why
 * the SD driver's sd_spi_select() writes a 1. Getting this backwards makes
 * every command the ESP sends time out, so it is spelled out here. */
#define ESP_LINK_SPI0_SCK_PIN  2
#define ESP_LINK_SPI0_MOSI_PIN 3
#define ESP_LINK_SPI0_MISO_PIN 4
#define ESP_LINK_IOX_SD_CS     (10 + 48)  /* 58 - active-HIGH SD card select   */

typedef struct {
    uint8_t proto_ver;
    uint8_t running_part;   /* ESP_LINK_PART_FACTORY / ESP_LINK_PART_OTA0 */
    uint8_t fw_major;
    uint8_t fw_minor;
    uint8_t ota_pending;
    uint8_t reset_reason;   /* esp_reset_reason() of the ESP's current boot */
    uint8_t mac[6];
} esp_link_info_t;

/* Decodes esp_link_info_t.reset_reason. The ESP's console is disabled (UART0
 * carries this protocol), so this is the only way a panic, brownout or watchdog
 * on that chip is ever visible from here. */
const char *esp_link_reset_reason_name(uint8_t r);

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

/* ---- IR: transmit-only SIR path over the ESP's IR LED (GPIO32) ----
 * docs/ir-and-pokewalker.md §7 Phase 0. Transmit only: the board's TSOP77438
 * is a 38 kHz demodulator and cannot decode SIR, so there is no RX half yet.
 *
 * esp_link_ir_enable() must be called before any transmit. `invert` flips the
 * SIR line polarity at the ESP's GPIO matrix — a RUNTIME knob because the LED
 * lights on a HIGH pin, so guessing wrong is the difference between a working
 * link and the emitter sitting on at 35 mA. `baud` 0 means 115200 (the
 * Pokéwalker's rate). Between transmits the ESP parks the pad low, so an
 * enabled-but-idle IR path draws nothing.
 *
 * esp_link_ir_tx() blocks on the ESP until the last pulse has left the pin, so
 * a true return means the bytes are actually in the air — which matters for the
 * Phase 1 probe, where the only other feedback is the walker's own screen.
 * `len` is capped at ESP_LINK_MAX_PAYLOAD (128), enough for one 112-byte
 * Pokéwalker packet in a single frame.
 *
 * IR state lives on the ESP, so it does NOT survive an ESP power cycle — and
 * the ESP is powered down on sleep and in extreme battery save
 * (ESP_SLEEP_POWER_DOWN / ESP_BT_OFF_IN_POWERSAVE). Anything holding an IR
 * session open across those must re-enable afterwards, the same way BT
 * reconnects in bt_link_resume(). */
bool esp_link_ir_enable(bool on, bool invert, uint32_t baud);
bool esp_link_ir_tx(const uint8_t *data, uint8_t len);
bool esp_link_ir_get_stats(esp_link_ir_stats_t *out);

/* Print the IR counters + live config (the ESP has no console of its own). */
void esp_link_dump_ir_stats(void);

/* Guarded bring-up test (ESP_IR_BRINGUP_TEST): enable the SIR encoder, emit a
 * known byte pattern, and read the counters back. Proves the command path and
 * that the encoder accepted the config; it CANNOT prove light left the LED —
 * that is what Phase 1 Test A against the real walker is for. */
void esp_link_ir_bringup_test(void);

/* Blast `fill` bytes as SIR for `ms` so the emitter can be seen with a phone
 * camera. `fill` picks the pulse density: 0x00 is ~17% duty (brightest), 0xFF
 * is ~1.9% (nearly dark) — inverting swaps each for its complement, which is
 * what makes a camera able to settle the line polarity. Blocking, feeds the
 * watchdog, and leaves IR disabled on return. Bench tool, not for production. */
void esp_link_ir_beacon(uint32_t ms, bool invert, uint8_t fill);

/* ---- SD bus lease (docs/esp-sd-handover.md) --------------------------------
 * Hand the shared spi0 bus to the ESP as MASTER so it can reach the SD card
 * directly -- the groundwork for cart dumping, and later a WiFi file drop.
 *
 * CALLER CONTRACT for esp_link_sd_take(): the SD card must already be FLUSHED
 * and f_unmount()ed, and nothing may touch spi0 (no LCD writes, no SD, no game
 * or music) until esp_link_sd_give() returns. Exactly one FatFs owner at a
 * time. The panel keeps showing whatever is in its GRAM, so a static session
 * screen survives with no bus traffic at all.
 *
 * take() Hi-Zs the RP2350's SPI pads, asserts the card's chip select and holds
 * it for the whole session, then tells the ESP to go. give() reverses that. On
 * ANY failure -- including the ESP never answering -- give() still performs the
 * full reclaim, because the alternative is a board with no SD card until it is
 * power-cycled. Both return true on a clean round trip.
 *
 * `clock_hz` of 0 uses the ESP's default session clock. */
bool esp_link_sd_take(uint32_t clock_hz);   /* PROBE mode (handover proof)     */

/* Same lease, with a mode: ESP_LINK_SD_MODE_PROBE reads sector 0 and stops,
 * ESP_LINK_SD_MODE_MOUNT additionally mounts FatFs on the ESP and -- if the AP
 * is already up -- starts the web file manager on it. Returns false if the ESP
 * refused, having already put our pads and the card's chip select back. */
bool esp_link_sd_take_mode(uint8_t mode, uint32_t clock_hz);
bool esp_link_sd_give(void);

/* Read the ESP's view of the lease (state, card type, stage flags, the sector-0
 * fingerprint). Valid after a take, and after a give until the next take. */
bool esp_link_sd_get_status(esp_link_sd_status_t *out);

/* Phase-1 proof: inside a MOUNT-mode lease, have the ESP write a file of `kib`
 * KiB, read it back and report timings plus its CRC32, which this side then
 * verifies from its own FatFs after the lease. Blocking for the whole write --
 * widen the watchdog around it. */
bool esp_link_sd_selftest(uint32_t kib, uint32_t chunk_kib,
                          esp_link_sd_selftest_t *out);

/* ---- WiFi file transfer (docs/wifi-file-transfer.md) ----------------------
 * The handheld hosts its own network rather than joining one -- there is no
 * keyboard to type a WiFi password on, and the phone that joins the AP has one.
 *
 * Order for a session: wifi_start -> draw the static session screen -> unmount
 * -> esp_link_sd_take_mode(MOUNT) -> poll status while the user transfers ->
 * esp_link_sd_give() -> remount -> wifi_stop.
 *
 * wifi_start stops Bluetooth on the ESP (the two stacks cannot share its RAM)
 * and wifi_stop starts it again, so both calls take seconds, not milliseconds. */
bool esp_link_xfer_wifi_start(const char *ssid, const char *pass, uint8_t channel);
bool esp_link_xfer_wifi_stop(void);
bool esp_link_xfer_get_status(esp_link_xfer_status_t *out);

/* Print that status, decoded. The ESP has no console of its own. */
void esp_link_dump_sd_status(void);

/* The Phase-0 handover proof lives in sd_handover.h, not here: it has to mount
 * and read the card, and this translation unit deliberately stays clear of
 * FatFs and the gpio.h/settings.h units that main.c owns. */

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

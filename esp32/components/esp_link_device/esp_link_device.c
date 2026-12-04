/*
 * esp_link_device.c - classic ESP32 implementation of the RP2350 link.
 *
 * Talks the shared esp_link_proto.h framing over UART0 (the ROM/download
 * UART, default pins GPIO1 TX / GPIO3 RX), which is wired to RP2350 uart1.
 *
 * IMPORTANT: the IDF console MUST be disabled on UART0
 * (CONFIG_ESP_CONSOLE_UART_NONE=y) so log text cannot corrupt the binary
 * protocol. The ROM bootloader's own banner is unavoidable but the RP2350
 * parser resynchronises on the SYNC preamble.
 */

#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/uart.h"
#include "driver/gpio.h"
#include "esp_mac.h"
#include "esp_rom_sys.h"
#include "esp_heap_caps.h"
#include "soc/rtc_cntl_reg.h"

#include "esp_link_device.h"
#include "esp_link_proto.h"
#include "esp_system.h"   /* esp_reset_reason() */
#include "esp_link_spi.h"   /* esp_link_spi_get_stats() */
#include "esp_link_bt.h"    /* esp_link_bt_state() */
#include "esp_link_ir.h"    /* IR (SIR) transmit path */
#include "esp_link_sd.h"      /* SD bus lease (cart-dump groundwork) */
#include "esp_link_sd_fat.h"  /* Phase 1: FatFs on the leased card */
#include "esp_link_wifi.h"    /* Phase 2: SoftAP for file transfer */
#include "esp_link_http.h"    /* Phase 2: the web file manager     */
#include "esp_link_cart.h"    /* Game Boy cartridge bus            */

#define LINK_UART       UART_NUM_0
#define LINK_RX_BUFSZ   512
#define LINK_TX_BUFSZ   512

/* ------------------------------------------------------- event line (doorbell)
 * GPIO0 is the ESP boot strap, wired to the RP2350's IOX P16. After boot the
 * strap is don't-care (the RP2350 owns ESP reset, so it only matters at the next
 * reset which the RP2350 orchestrates), so we reuse GPIO0 as a runtime OUTPUT:
 * an ESP->RP2350 "doorbell". Toggling it trips the RP2350's IOX nINT, which the
 * RP2350 services by reading the IOX (the only way that clears nINT) and edge-
 * detecting P16, then polls us over UART for the detail.
 *
 * LAZY init on first signal is DELIBERATE: while the RP2350 still drives IOX P16
 * as an output (its strap), the ESP must NOT drive GPIO0 or the two fight on the
 * wire. The RP2350 flips P16 to INPUT and only THEN sends the first TEST_EVENT,
 * so initialising GPIO0 as an output on first signal guarantees no contention. */
#define ESP_LINK_EVENT_GPIO 0
static bool s_event_ready;
static int  s_event_level = 1;   /* idle high (matches the strap pull-up) */

static void event_line_init(void)
{
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << ESP_LINK_EVENT_GPIO,
        .mode         = GPIO_MODE_OUTPUT,
        .pull_up_en   = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    gpio_config(&io);
    gpio_set_level(ESP_LINK_EVENT_GPIO, s_event_level);
    s_event_ready = true;
}

/* Signal the RP2350: toggle GPIO0 (one edge == one doorbell). Edge-based, so
 * the level itself carries no meaning -- "something changed, go poll". */
void esp_link_event_signal(void)
{
    if (!s_event_ready) event_line_init();
    s_event_level ^= 1;
    gpio_set_level(ESP_LINK_EVENT_GPIO, s_event_level);
}

/* Classic ESP32: FORCE_DOWNLOAD_BOOT is bit 0 of RTC_CNTL_OPTION1_REG
 * (RTC_CNTL base 0x3ff48000 + 0x0128, per the ESP32 TRM). Recent IDF (v5.4)
 * dropped these two macros from the esp32 soc headers, so define them if the
 * header didn't. This is the software (no-GPIO0-strap) download-mode entry;
 * the RP2350's IOX P16 -> GPIO0 strap is the primary path and doesn't need it. */
#ifndef RTC_CNTL_OPTION1_REG
#define RTC_CNTL_OPTION1_REG          (DR_REG_RTCCNTL_BASE + 0x0128)
#endif
#ifndef RTC_CNTL_FORCE_DOWNLOAD_BOOT
#define RTC_CNTL_FORCE_DOWNLOAD_BOOT  BIT(0)
#endif

static const esp_link_device_cfg_t *s_cfg;

/* ------------------------------------------------------------- framing */

static bool rx_byte(uint8_t *b, uint32_t timeout_ms)
{
    return uart_read_bytes(LINK_UART, b, 1, pdMS_TO_TICKS(timeout_ms)) == 1;
}

static void send_frame(uint8_t cmd, const uint8_t *payload, uint8_t len)
{
    uint8_t frame[ESP_LINK_MAX_FRAME];
    size_t i = 0;
    frame[i++] = ESP_LINK_SYNC0;
    frame[i++] = ESP_LINK_SYNC1;
    frame[i++] = cmd;
    frame[i++] = len;
    for (uint8_t k = 0; k < len; ++k) {
        frame[i++] = payload[k];
    }
    frame[i] = esp_link_crc8(&frame[2], (size_t)(2 + len));
    i++;
    uart_write_bytes(LINK_UART, frame, i);
}

/* Hunt for a complete, CRC-valid request frame. Blocks (1s byte timeout). */
static bool recv_frame(uint8_t *cmd_out, uint8_t *payload, uint8_t *len_out)
{
    uint8_t b;

    for (;;) {
        if (!rx_byte(&b, 1000)) return false;
        if (b != ESP_LINK_SYNC0) continue;
        if (!rx_byte(&b, 50)) continue;
        if (b != ESP_LINK_SYNC1) continue;

        uint8_t cmd, len;
        if (!rx_byte(&cmd, 50)) continue;
        if (!rx_byte(&len, 50)) continue;
        if (len > ESP_LINK_MAX_PAYLOAD) continue;

        uint8_t buf[ESP_LINK_MAX_PAYLOAD];
        bool ok = true;
        for (uint8_t k = 0; k < len; ++k) {
            if (!rx_byte(&buf[k], 50)) { ok = false; break; }
        }
        if (!ok) continue;

        uint8_t crc;
        if (!rx_byte(&crc, 50)) continue;

        uint8_t chk[2 + ESP_LINK_MAX_PAYLOAD];
        chk[0] = cmd;
        chk[1] = len;
        memcpy(&chk[2], buf, len);
        if (esp_link_crc8(chk, (size_t)(2 + len)) != crc) {
            continue;
        }

        *cmd_out = cmd;
        *len_out = len;
        memcpy(payload, buf, len);
        return true;
    }
}

/* ------------------------------------------------------- command impl */

static void handle_get_info(void)
{
    /* Single-slot design: always the factory app, never pending rollback. */
    esp_link_info_payload_t info = {0};
    info.proto_ver    = ESP_LINK_PROTO_VERSION;
    info.running_part = ESP_LINK_PART_FACTORY;
    info.fw_major     = s_cfg->fw_major;
    info.fw_minor     = s_cfg->fw_minor;
    info.ota_pending  = 0;
    /* The only channel a spontaneous reset on this chip has: the console is
     * disabled (UART0 is this protocol), so a panic or brownout is otherwise
     * completely silent and the RP2350 just sees state that went virgin. */
    info.reset_reason = (uint8_t)esp_reset_reason();
    esp_read_mac(info.mac, ESP_MAC_WIFI_STA);
    send_frame(ESP_LINK_RESP_INFO, (const uint8_t *)&info, sizeof(info));
}

static void handle_get_spi_stats(void)
{
    esp_link_spi_stats_payload_t st = {0};
    esp_link_spi_get_stats(&st);   /* returns zeros if the slave never ran */
    send_frame(ESP_LINK_RESP_SPI_STATS, (const uint8_t *)&st, sizeof(st));
}

static void handle_get_heap(void)
{
    esp_link_heap_payload_t h = {0};
    h.free_internal     = (uint32_t)heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    h.min_free_internal = (uint32_t)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL);
    h.largest_block     = (uint32_t)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
    h.bt_state          = esp_link_bt_state();
    send_frame(ESP_LINK_RESP_HEAP, (const uint8_t *)&h, sizeof(h));
}

/* ---- Phase 1: Bluetooth control ---- */

static void handle_bt_inquiry(const uint8_t *payload, uint8_t len)
{
    /* payload[1] (fw 1.63) picks what to list; a 1-byte inquiry from an
     * older console is the audio scan it always was. */
    esp_link_bt_inquiry(len >= 1 && payload[0] != 0,
                        len >= 2 ? payload[1] : ESP_LINK_BT_SCAN_AUDIO);
    send_frame(ESP_LINK_RESP_BT_INQUIRY, NULL, 0);
}

/* ---- Bluetooth keyboard (fw 1.63) ---- */

static void handle_bt_kb_connect(const uint8_t *payload, uint8_t len)
{
    if (len >= 6 && esp_link_bt_kb_connect(payload)) {
        send_frame(ESP_LINK_RESP_BT_KB_CONNECT, NULL, 0);
    } else {
        send_frame(ESP_LINK_RESP_NACK, NULL, 0);
    }
}

static void handle_bt_kb_disconnect(void)
{
    esp_link_bt_kb_disconnect();
    send_frame(ESP_LINK_RESP_BT_KB_DISCONNECT, NULL, 0);
}

static void handle_bt_kb_poll(void)
{
    uint8_t buf[ESP_LINK_MAX_PAYLOAD];
    size_t n = esp_link_bt_kb_poll(buf, sizeof(buf));
    send_frame(ESP_LINK_RESP_BT_KB_POLL, buf, (uint8_t)n);
}

static void handle_bt_list_found(void)
{
    uint8_t n = esp_link_bt_found_count();
    send_frame(ESP_LINK_RESP_BT_LIST_FOUND, &n, 1);
}

static void handle_bt_get_found(const uint8_t *payload, uint8_t len)
{
    esp_link_bt_dev_t d;
    uint8_t idx = (len >= 1) ? payload[0] : 0;
    if (esp_link_bt_copy_found(idx, &d)) {
        send_frame(ESP_LINK_RESP_BT_GET_FOUND, (const uint8_t *)&d, sizeof(d));
    } else {
        send_frame(ESP_LINK_RESP_NACK, NULL, 0);
    }
}

static void handle_bt_connect(const uint8_t *payload, uint8_t len)
{
    if (len >= 6 && esp_link_bt_connect(payload)) {
        send_frame(ESP_LINK_RESP_BT_CONNECT, NULL, 0);
    } else {
        send_frame(ESP_LINK_RESP_NACK, NULL, 0);
    }
}

static void handle_bt_disconnect(void)
{
    esp_link_bt_disconnect();
    send_frame(ESP_LINK_RESP_BT_DISCONNECT, NULL, 0);
}

static void handle_bt_forget(const uint8_t *payload, uint8_t len)
{
    if (len >= 6 && esp_link_bt_forget(payload)) {
        send_frame(ESP_LINK_RESP_BT_FORGET, NULL, 0);
    } else {
        send_frame(ESP_LINK_RESP_NACK, NULL, 0);
    }
}

static void handle_bt_get_status(void)
{
    esp_link_bt_status_t st;
    esp_link_bt_copy_status(&st);
    send_frame(ESP_LINK_RESP_BT_GET_STATUS, (const uint8_t *)&st, sizeof(st));
}

/* ---- IR: transmit-only SIR path (docs/ir-and-pokewalker.md §7 Phase 0) ----
 * No compile-time gate on this feature ON PURPOSE. The code is small and inert
 * until the RP2350 sends IR_ENABLE, and every ESP build flag we have added so
 * far has eventually been left stuck in CMakeCache.txt and silently shipped the
 * wrong image (see project_esp_spi_link). One less flag is one less way to lose
 * a day. */

static void handle_ir_enable(const uint8_t *payload, uint8_t len)
{
    if (len < sizeof(esp_link_ir_cfg_t)) {
        send_frame(ESP_LINK_RESP_NACK, NULL, 0);
        return;
    }
    esp_link_ir_cfg_t cfg;
    memcpy(&cfg, payload, sizeof(cfg));   /* payload[] alignment is not ours */
    int32_t err = esp_link_ir_configure(cfg.on, cfg.invert, cfg.baud);
    /* Report the esp_err_t rather than a bare ACK: a failed IrDA setup is
     * otherwise completely invisible on a chip with no console. */
    send_frame(ESP_LINK_RESP_IR_ENABLE, (const uint8_t *)&err, sizeof(err));
}

static void handle_ir_tx_bytes(const uint8_t *payload, uint8_t len)
{
    int32_t err = esp_link_ir_tx(payload, len);
    send_frame(ESP_LINK_RESP_IR_TX_BYTES, (const uint8_t *)&err, sizeof(err));
}

static void handle_ir_get_stats(void)
{
    esp_link_ir_stats_t st;
    esp_link_ir_get_stats(&st);
    send_frame(ESP_LINK_RESP_IR_GET_STATS, (const uint8_t *)&st, sizeof(st));
}

/* ---- SD bus lease (docs/esp-sd-handover.md) --------------------------------
 * Like the IR handlers, TAKE/GIVE report the actual result code rather than a
 * bare ACK: on a chip with no console, a framed reply that silently carried a
 * failure would be indistinguishable from a working handover. */

static void handle_sd_take(const uint8_t *payload, uint8_t len)
{
    if (len < sizeof(esp_link_sd_take_t)) {
        send_frame(ESP_LINK_RESP_NACK, NULL, 0);
        return;
    }
    esp_link_sd_take_t cfg;
    memcpy(&cfg, payload, sizeof(cfg));   /* payload[] alignment is not ours */
    int32_t err = esp_link_sd_take(&cfg);

    /* Start the file manager only once the card is actually mounted, and only
     * if there is a network to serve it on. Tying its lifetime to the lease
     * this way is what makes a filesystem mutex unnecessary: no HTTP handler
     * can exist at a moment when the RP2350 owns the bus. */
    if (err == 0 && cfg.mode == ESP_LINK_SD_MODE_MOUNT && esp_link_wifi_ap_up()) {
        const int32_t herr = esp_link_http_start();
        if (herr != 0) {
            /* A lease with no server is useless to the user, and leaving it
             * open would strand the RP2350's card. Undo it and report why. */
            esp_link_sd_give();
            err = herr;
        }
    }
    send_frame(ESP_LINK_RESP_SD_TAKE, (const uint8_t *)&err, sizeof(err));
}

static void handle_sd_give(void)
{
    /* Stop the server FIRST. httpd_stop() joins the server task, so once it
     * returns there is provably no handler part-way through a write. */
    esp_link_http_stop();
    int32_t err = esp_link_sd_give();
    send_frame(ESP_LINK_RESP_SD_GIVE, (const uint8_t *)&err, sizeof(err));
}

/* Second half of the split give (docs/esp-sd-handover.md 6.1). SD_GIVE drops
 * the master and leaves the slave parked; this is what brings the fat pipe
 * back, and the RP2350 only sends it once the card is deselected and its own
 * pads are re-attached, so the MISO net is free before we drive it. */
static void handle_spi_resume(void)
{
    int32_t err = esp_link_spi_resume();
    send_frame(ESP_LINK_RESP_SPI_RESUME, (const uint8_t *)&err, sizeof(err));
}

static void handle_sd_status(void)
{
    esp_link_sd_status_t st;
    esp_link_sd_get_status(&st);
    send_frame(ESP_LINK_RESP_SD_STATUS, (const uint8_t *)&st, sizeof(st));
}

static void handle_sd_selftest(const uint8_t *payload, uint8_t len)
{
    if (len < sizeof(esp_link_sd_selftest_req_t)) {
        send_frame(ESP_LINK_RESP_NACK, NULL, 0);
        return;
    }
    esp_link_sd_selftest_req_t req;
    memcpy(&req, payload, sizeof(req));
    esp_link_sd_selftest_t res;
    /* Deliberately blocking on this task: the whole point is to measure the
     * filesystem, and nothing else may touch the card while it runs. The
     * RP2350 sizes its response timeout from the requested KiB. */
    (void)esp_link_sd_fat_selftest(&req, &res);
    send_frame(ESP_LINK_RESP_SD_SELFTEST, (const uint8_t *)&res, sizeof(res));
}

/* ---- WiFi file transfer (docs/wifi-file-transfer.md) ---------------------- */

static void handle_xfer_wifi_start(const uint8_t *payload, uint8_t len)
{
    if (len < sizeof(esp_link_xfer_wifi_t)) {
        send_frame(ESP_LINK_RESP_NACK, NULL, 0);
        return;
    }
    esp_link_xfer_wifi_t cfg;
    memcpy(&cfg, payload, sizeof(cfg));
    /* The RP2350 builds these strings, but they cross a wire; a missing
     * terminator here would run the AP config off the end of the struct. */
    cfg.ssid[sizeof(cfg.ssid) - 1] = '\0';
    cfg.pass[sizeof(cfg.pass) - 1] = '\0';

    /* Bluetooth first. The ESP32 cannot hold the BT host, the BT controller and
     * a WiFi SoftAP in internal RAM at the same time -- and does not need to: a
     * transfer session has no audio, because the RP2350 has just handed away
     * the card the music lives on. Stopping BT here is what makes the AP fit.
     * XFER_WIFI_STOP brings it back. */
    esp_link_bt_stop();

    int32_t err = esp_link_wifi_ap_start(cfg.ssid, cfg.pass, cfg.channel);
    if (err != 0) {
        /* The AP never came up, so nothing is using that RAM. Put Bluetooth
         * back rather than leaving the device with neither radio. */
        esp_link_bt_start();
    }
    send_frame(ESP_LINK_RESP_XFER_WIFI_START, (const uint8_t *)&err, sizeof(err));
}

static void handle_xfer_wifi_stop(void)
{
    /* Order matters: the server has to be gone before the network it is served
     * on, or a client can be mid-request when the AP disappears. */
    esp_link_http_stop();
    esp_link_wifi_ap_stop();

    /* Restore Bluetooth. Answering the RP2350 FIRST would be faster, but the
     * link is synchronous and the RP2350 is already waiting -- and a caller
     * that gets an ACK before BT is actually back could try to play music into
     * a stack that is still initialising. */
    esp_link_bt_start();

    int32_t err = 0;
    send_frame(ESP_LINK_RESP_XFER_WIFI_STOP, (const uint8_t *)&err, sizeof(err));
}

static void handle_xfer_status(void)
{
    esp_link_http_stats_t hs;
    esp_link_http_get_stats(&hs);

    esp_link_xfer_status_t st = {0};
    st.ap_up      = esp_link_wifi_ap_up() ? 1 : 0;
    st.http_up    = esp_link_http_running() ? 1 : 0;
    st.stations   = esp_link_wifi_sta_count();
    st.fs_mounted = esp_link_sd_fat_mounted() ? 1 : 0;
    st.files_up   = hs.files_up;
    st.files_down = hs.files_down;
    st.kib_up     = (uint32_t)(hs.bytes_up   / 1024u);
    st.kib_down   = (uint32_t)(hs.bytes_down / 1024u);
    st.requests   = hs.requests;
    st.errors     = hs.errors;
    st.free_heap  = (uint32_t)heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    send_frame(ESP_LINK_RESP_XFER_STATUS, (const uint8_t *)&st, sizeof(st));
}

static void handle_test_event(void)
{
    /* Ring the doorbell first, then ACK. The RP2350's UART round-trip is
     * blocking, so by the time it reads our ACK the edge has already reached
     * its IOX nINT and it can service the event right after. */
    esp_link_event_signal();
    send_frame(ESP_LINK_RESP_TEST_EVENT, NULL, 0);
}

/* ---------------------------------------------------------------- cart -- *
 * docs/cart-dumping.md.  Every one of these is cheap and non-blocking: the
 * multi-minute work happens in the driver's own task so this loop keeps
 * answering CART_STATUS while a dump runs. */

static void handle_cart_power(const uint8_t *payload, uint8_t len)
{
    if (len < sizeof(esp_link_cart_power_t)) {
        send_frame(ESP_LINK_RESP_NACK, NULL, 0);
        return;
    }
    esp_link_cart_power_t req;
    memcpy(&req, payload, sizeof(req));   /* payload[] alignment is not ours */
    int32_t err = esp_link_cart_power(&req);
    send_frame(ESP_LINK_RESP_CART_POWER, (const uint8_t *)&err, sizeof(err));
}

static void handle_cart_selftest(void)
{
    esp_link_cart_selftest_t st;
    esp_link_cart_selftest(&st);
    send_frame(ESP_LINK_RESP_CART_SELFTEST, (const uint8_t *)&st, sizeof(st));
}

static void handle_cart_probe(void)
{
    esp_link_cart_info_t info;
    /* Send the block even on failure: logo_ok == 0 with a plausible-looking
     * header is a very different bug report from all-0xFF. */
    esp_link_cart_probe(&info);
    send_frame(ESP_LINK_RESP_CART_PROBE, (const uint8_t *)&info, sizeof(info));
}

static void handle_cart_gba_probe(void)
{
    esp_link_cart_gba_info_t info;
    /* The block goes back even on failure, like CART_PROBE's: first_word says
     * whether the bus read anything at all. */
    esp_link_cart_gba_probe(&info);
    send_frame(ESP_LINK_RESP_CART_GBA_PROBE, (const uint8_t *)&info, sizeof(info));
}

static void handle_cart_dump_start(const uint8_t *payload, uint8_t len)
{
    if (len < sizeof(esp_link_cart_dump_t)) {
        send_frame(ESP_LINK_RESP_NACK, NULL, 0);
        return;
    }
    esp_link_cart_dump_t req;
    memcpy(&req, payload, sizeof(req));
    int32_t err = esp_link_cart_dump_start(&req);
    send_frame(ESP_LINK_RESP_CART_DUMP, (const uint8_t *)&err, sizeof(err));
}

static void handle_cart_restore(const uint8_t *payload, uint8_t len)
{
    if (len < sizeof(esp_link_cart_dump_t)) {
        send_frame(ESP_LINK_RESP_NACK, NULL, 0);
        return;
    }
    esp_link_cart_dump_t req;
    memcpy(&req, payload, sizeof(req));
    int32_t err = esp_link_cart_restore_start(&req);
    send_frame(ESP_LINK_RESP_CART_RESTORE, (const uint8_t *)&err, sizeof(err));
}

static void handle_cart_flash(const uint8_t *payload, uint8_t len)
{
    if (len < sizeof(esp_link_cart_dump_t)) {
        send_frame(ESP_LINK_RESP_NACK, NULL, 0);
        return;
    }
    esp_link_cart_dump_t req;
    memcpy(&req, payload, sizeof(req));
    int32_t err = esp_link_cart_flash_start(&req);
    send_frame(ESP_LINK_RESP_CART_FLASH, (const uint8_t *)&err, sizeof(err));
}

static void handle_cart_status(void)
{
    esp_link_cart_status_t st;
    esp_link_cart_status(&st);
    send_frame(ESP_LINK_RESP_CART_STATUS, (const uint8_t *)&st, sizeof(st));
}

static void handle_cart_abort(void)
{
    int32_t err = esp_link_cart_abort();
    send_frame(ESP_LINK_RESP_CART_ABORT, (const uint8_t *)&err, sizeof(err));
}

static void handle_cart_peek(const uint8_t *payload, uint8_t len)
{
    uint8_t out[ESP_LINK_CART_PEEK_MAX];
    esp_link_cart_peek_t req;

    if (len < sizeof(req)) {
        send_frame(ESP_LINK_RESP_NACK, NULL, 0);
        return;
    }
    memcpy(&req, payload, sizeof(req));
    if (req.len > ESP_LINK_CART_PEEK_MAX) {
        send_frame(ESP_LINK_RESP_NACK, NULL, 0);
        return;
    }
    if (esp_link_cart_peek(&req, out) != 0) {
        send_frame(ESP_LINK_RESP_NACK, NULL, 0);
        return;
    }
    send_frame(ESP_LINK_RESP_CART_PEEK, out, req.len);
}

static void handle_cart_poke(const uint8_t *payload, uint8_t len)
{
    esp_link_cart_poke_t req;

    if (len < sizeof(req)) {
        send_frame(ESP_LINK_RESP_NACK, NULL, 0);
        return;
    }
    memcpy(&req, payload, sizeof(req));
    if (req.len > ESP_LINK_CART_PEEK_MAX ||
        (uint32_t)sizeof(req) + req.len > len) {
        send_frame(ESP_LINK_RESP_NACK, NULL, 0);
        return;
    }
    int32_t err = esp_link_cart_poke(&req, payload + sizeof(req));
    send_frame(ESP_LINK_RESP_CART_POKE, (const uint8_t *)&err, sizeof(err));
}

static void handle_ping(void)
{
    const uint8_t pong[5] = {
        ESP_LINK_MAGIC0, ESP_LINK_MAGIC1, ESP_LINK_MAGIC2, ESP_LINK_MAGIC3,
        ESP_LINK_PROTO_VERSION
    };
    send_frame(ESP_LINK_RESP_PONG, pong, sizeof(pong));
}

static void handle_reboot_to_download(void)
{
    /* ACK first - an ACK tells the host "I am entering download mode now". */
    send_frame(ESP_LINK_RESP_ACK, NULL, 0);
    uart_wait_tx_done(LINK_UART, pdMS_TO_TICKS(200));
    vTaskDelay(pdMS_TO_TICKS(20));

    /* Force the mask ROM into UART download mode WITHOUT the GPIO0 strap:
     * the FORCE_DOWNLOAD_BOOT flag lives in the RTC domain, and an RTC
     * software *system* reset (esp_rom_software_reset_system) preserves it.
     * NOTE: do NOT use esp_restart() here - recent IDF clears OPTION1 on
     * that path. */
    REG_SET_BIT(RTC_CNTL_OPTION1_REG, RTC_CNTL_FORCE_DOWNLOAD_BOOT);
    esp_rom_software_reset_system();

    for (;;) { } /* unreachable */
}

/* ---------------------------------------------------------------- run */

void esp_link_device_run(const esp_link_device_cfg_t *cfg)
{
    s_cfg = cfg;

    const uart_config_t uc = {
        .baud_rate = ESP_LINK_BAUD_HINT,
        .data_bits = UART_DATA_8_BITS,
        .parity    = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    uart_driver_install(LINK_UART, LINK_RX_BUFSZ, LINK_TX_BUFSZ, 0, NULL, 0);
    uart_param_config(LINK_UART, &uc);
    /* Default UART0 pins on classic ESP32: TX=GPIO1, RX=GPIO3. */
    uart_set_pin(LINK_UART, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE,
                 UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);

    uint8_t cmd, len;
    uint8_t payload[ESP_LINK_MAX_PAYLOAD];

    for (;;) {
        if (!recv_frame(&cmd, payload, &len)) {
            continue;
        }
        /* Backstop for the split give: the slave is meant to come back on
         * SPI_RESUME, but if the RP2350 resets between the give and that
         * command nothing would ever send it and the fat pipe would stay dead
         * until the next ESP power cycle. Any other command proves the RP2350
         * is alive and not mid-lease, so bring it back then.
         *
         * The lease check is load-bearing, not defensive: SD_STATUS and
         * XFER_STATUS are polled every 500 ms THROUGHOUT a session, and
         * resuming on one of those would drive MISO straight into a transfer in
         * progress -- the exact fault the split exists to prevent. */
        if (cmd != ESP_LINK_CMD_SD_TAKE && cmd != ESP_LINK_CMD_SPI_RESUME &&
            esp_link_spi_is_parked() && !esp_link_sd_leased()) {
            esp_link_spi_resume();
        }
        switch (cmd) {
        case ESP_LINK_CMD_PING:
            handle_ping();
            break;
        case ESP_LINK_CMD_GET_INFO:
            handle_get_info();
            break;
        case ESP_LINK_CMD_REBOOT_TO_DOWNLOAD:
            handle_reboot_to_download();
            break;
        case ESP_LINK_CMD_GET_SPI_STATS:
            handle_get_spi_stats();
            break;
        case ESP_LINK_CMD_TEST_EVENT:
            handle_test_event();
            break;
        case ESP_LINK_CMD_GET_HEAP:
            handle_get_heap();
            break;
        case ESP_LINK_CMD_BT_INQUIRY:
            handle_bt_inquiry(payload, len);
            break;
        case ESP_LINK_CMD_BT_LIST_FOUND:
            handle_bt_list_found();
            break;
        case ESP_LINK_CMD_BT_GET_FOUND:
            handle_bt_get_found(payload, len);
            break;
        case ESP_LINK_CMD_BT_CONNECT:
            handle_bt_connect(payload, len);
            break;
        case ESP_LINK_CMD_BT_DISCONNECT:
            handle_bt_disconnect();
            break;
        case ESP_LINK_CMD_BT_FORGET:
            handle_bt_forget(payload, len);
            break;
        case ESP_LINK_CMD_BT_KB_CONNECT:
            handle_bt_kb_connect(payload, len);
            break;
        case ESP_LINK_CMD_BT_KB_DISCONNECT:
            handle_bt_kb_disconnect();
            break;
        case ESP_LINK_CMD_BT_KB_POLL:
            handle_bt_kb_poll();
            break;
        case ESP_LINK_CMD_BT_GET_STATUS:
            handle_bt_get_status();
            break;
        case ESP_LINK_CMD_IR_ENABLE:
            handle_ir_enable(payload, len);
            break;
        case ESP_LINK_CMD_IR_TX_BYTES:
            handle_ir_tx_bytes(payload, len);
            break;
        case ESP_LINK_CMD_IR_GET_STATS:
            handle_ir_get_stats();
            break;
        case ESP_LINK_CMD_SD_TAKE:
            handle_sd_take(payload, len);
            break;
        case ESP_LINK_CMD_SD_GIVE:
            handle_sd_give();
            break;
        case ESP_LINK_CMD_SD_STATUS:
            handle_sd_status();
            break;
        case ESP_LINK_CMD_SD_SELFTEST:
            handle_sd_selftest(payload, len);
            break;
        case ESP_LINK_CMD_SPI_RESUME:
            handle_spi_resume();
            break;
        case ESP_LINK_CMD_XFER_WIFI_START:
            handle_xfer_wifi_start(payload, len);
            break;
        case ESP_LINK_CMD_XFER_WIFI_STOP:
            handle_xfer_wifi_stop();
            break;
        case ESP_LINK_CMD_XFER_STATUS:
            handle_xfer_status();
            break;
        case ESP_LINK_CMD_CART_POWER:
            handle_cart_power(payload, len);
            break;
        case ESP_LINK_CMD_CART_SELFTEST:
            handle_cart_selftest();
            break;
        case ESP_LINK_CMD_CART_PROBE:
            handle_cart_probe();
            break;
        case ESP_LINK_CMD_CART_DUMP_START:
            handle_cart_dump_start(payload, len);
            break;
        case ESP_LINK_CMD_CART_STATUS:
            handle_cart_status();
            break;
        case ESP_LINK_CMD_CART_ABORT:
            handle_cart_abort();
            break;
        case ESP_LINK_CMD_CART_RESTORE:
            handle_cart_restore(payload, len);
            break;
        case ESP_LINK_CMD_CART_FLASH_START:
            handle_cart_flash(payload, len);
            break;
        case ESP_LINK_CMD_CART_PEEK:
            handle_cart_peek(payload, len);
            break;
        case ESP_LINK_CMD_CART_POKE:
            handle_cart_poke(payload, len);
            break;
        case ESP_LINK_CMD_CART_GBA_PROBE:
            handle_cart_gba_probe();
            break;
        default:
            send_frame(ESP_LINK_RESP_NACK, NULL, 0);
            break;
        }
        if (s_cfg->on_command) {
            s_cfg->on_command(cmd);
        }
    }
}

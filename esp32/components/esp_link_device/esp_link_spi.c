/*
 * esp_link_spi.c - ESP32 (slave) side of the high-speed RP2350 SPI link.
 *
 * Runs a dedicated task that arms fixed-length (ESP_SPI_XFER_LEN) slave
 * transactions on the shared SPI0 bus and services them with the shared
 * esp_link_spi_proto.h framing. Shell milestone: ECHO loopback.
 *
 * Handshake-less protocol (no data-ready GPIO): the response to transaction N
 * is presented on MISO during transaction N+1. So the loop is simply
 *   present <pending response> | capture <request> | build <next response>.
 * The pending response starts as a NOP frame.
 *
 * DMA note: the classic-ESP32 SPI-slave DMA engine needs word-aligned buffers
 * in internal (DMA-capable) RAM. The static WORD_ALIGNED_ATTR buffers below
 * satisfy that. ESP_SPI_XFER_LEN is a multiple of 4 by contract.
 */

#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/spi_slave.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "soc/gpio_reg.h"        /* GPIO_ENABLE_W1TS/W1TC/IN, FUNC_OUT_SEL */
#include "soc/gpio_sig_map.h"    /* SIG_GPIO_OUT_IDX */
#include "esp_rom_gpio.h"        /* esp_rom_gpio_connect_out_signal (ROM/IRAM-safe) */

#include "esp_link_spi.h"
#include "esp_link_spi_proto.h"
#include "esp_link_bt.h"        /* esp_link_bt_audio_push/free/state (Phase 2) */

static const char *TAG = "esp_link_spi";

/* ---- Debug counters, reported to the RP2350 over the UART link (the ESP
 * console is disabled, so this is our only window). Updated from the slave
 * task (core 1) and the CS ISR; plain volatile is fine for coarse debug. */
static volatile uint32_t s_dbg_xfers;      /* real (full-length) transactions */
static volatile uint32_t s_dbg_raw_xfers;  /* every spi_slave_transmit return  */
static volatile uint32_t s_dbg_cs_falls;
static volatile uint32_t s_dbg_cs_rises;
static volatile int32_t  s_dbg_init_err = -9999;  /* until start() runs */
static volatile uint16_t s_dbg_last_trans_len;
static volatile uint8_t  s_dbg_flags;
static volatile uint8_t  s_dbg_last_cmd;
static volatile uint8_t  s_dbg_last_len;
static volatile uint8_t  s_dbg_last_rx[6];

void esp_link_spi_get_stats(esp_link_spi_stats_payload_t *out)
{
    out->xfers          = s_dbg_xfers;
    out->raw_xfers      = s_dbg_raw_xfers;
    out->cs_falls       = s_dbg_cs_falls;
    out->cs_rises       = s_dbg_cs_rises;
    out->init_err       = s_dbg_init_err;
    out->last_trans_len = s_dbg_last_trans_len;
    out->flags          = s_dbg_flags;
    out->last_rx_cmd    = s_dbg_last_cmd;
    out->last_rx_len    = s_dbg_last_len;
    out->reserved       = 0;
    for (int i = 0; i < 6; ++i) out->last_rx[i] = s_dbg_last_rx[i];
}

/* ---- Shared-bus MISO tri-state (CS-gated) --------------------------------
 * spi0 is SHARED with the RP2350's SD card. The ESP32 SPI slave drives its
 * MISO pad continuously (even when CS is de-asserted), so it fights the SD
 * card's MISO and corrupts SD traffic (confirmed on hardware: slave ON -> SD
 * init fails; slave OFF -> SD works).
 *
 * Fix: gate MISO on the CS pin ourselves. NOTE (learned the hard way): merely
 * clearing the pad's GPIO_ENABLE bit does NOT Hi-Z a pad whose output is routed
 * to a peripheral through the GPIO matrix -- the pad OE follows the SPI
 * peripheral's OEN, not GPIO_ENABLE (v1.8 tried OE-only gating; SD still broke).
 * So we RE-ROUTE the pad's output signal instead:
 *   deselect: point the pad at plain GPIO out (SIG_GPIO_OUT_IDX) and clear OE
 *             -> now GPIO_ENABLE governs it, and it is 0 -> true Hi-Z.
 *   select:   reconnect the captured SPI Q-out signal and set OE
 *             -> the SPI peripheral drives MISO for the transaction.
 * esp_rom_gpio_connect_out_signal() is a ROM function (safe from an IRAM ISR).
 *
 * Race-free ONLY because the RP2350 asserts CS over the slow I2C IO-expander:
 * CS is low ~100us before the first SCK edge, far longer than ISR latency, so
 * MISO is reconnected before the first bit ships. A future direct/fast CS line
 * would need HW CS-gating or a master setup delay. */
#if ESP_SPI_SLAVE_MISO_GPIO >= 32
#error "esp_link_spi MISO tri-state gating assumes GPIO < 32 (low W1TS/ENABLE reg)"
#endif
#define ESP_SPI_MISO_BIT (1u << ESP_SPI_SLAVE_MISO_GPIO)
/* CS is only ever READ here, so it may sit on either input register: GPIO38 on
 * the real v6 board (esp_link_spi.h). */
#if ESP_SPI_SLAVE_CS_GPIO >= 32
#define ESP_SPI_CS_IN_REG GPIO_IN1_REG
#define ESP_SPI_CS_BIT    (1u << (ESP_SPI_SLAVE_CS_GPIO - 32))
#else
#define ESP_SPI_CS_IN_REG GPIO_IN_REG
#define ESP_SPI_CS_BIT    (1u << ESP_SPI_SLAVE_CS_GPIO)
#endif

/* The SPI-slave Q (MISO) output signal index the driver routed to the MISO pad,
 * captured once at init so we can reconnect it on every select. */
static uint32_t s_miso_out_sig = SIG_GPIO_OUT_IDX;

static inline void IRAM_ATTR miso_release(void)
{
    esp_rom_gpio_connect_out_signal(ESP_SPI_SLAVE_MISO_GPIO, SIG_GPIO_OUT_IDX, false, false);
    REG_WRITE(GPIO_ENABLE_W1TC_REG, ESP_SPI_MISO_BIT);   /* OE off -> Hi-Z */
}
static inline void IRAM_ATTR miso_drive(void)
{
    esp_rom_gpio_connect_out_signal(ESP_SPI_SLAVE_MISO_GPIO, s_miso_out_sig, false, false);
    REG_WRITE(GPIO_ENABLE_W1TS_REG, ESP_SPI_MISO_BIT);   /* OE on  -> SPI drives */
}

/* Slave task handle: the CS ISR wakes it on select so the SPI engine is armed
 * ONLY while we're actually selected (no free-running, no CPU burned and no
 * spurious transactions from SD/LCD clocking the shared bus while deselected). */
static TaskHandle_t s_task;

/* Set while the SPI2 peripheral is handed to the SD master (see
 * esp_link_spi_park). The task checks it so it can never arm a transaction on a
 * freed peripheral, even if a stray CS edge slipped through before the CS
 * interrupt was disabled. */
static volatile bool s_parked;

/* CS-edge ISR: MISO follows CS, and a CS-assert wakes the slave task.
 * IRAM-safe (raw register ops + a FreeRTOS FromISR notify). */
static void IRAM_ATTR cs_edge_isr(void *arg)
{
    (void)arg;
    if (REG_READ(ESP_SPI_CS_IN_REG) & ESP_SPI_CS_BIT) {
        miso_release();   /* CS high -> deselected -> let SD own MISO */
        s_dbg_cs_rises++;
    } else {
        miso_drive();     /* CS low  -> selected   -> drive our response */
        s_dbg_cs_falls++;
        if (s_task) {
            BaseType_t hpw = pdFALSE;
            vTaskNotifyGiveFromISR(s_task, &hpw);   /* wake the slave task */
            if (hpw) portYIELD_FROM_ISR();
        }
    }
}

/* Big enough for one audio burst (Phase 2). Command frames use only the first
 * ESP_SPI_XFER_LEN bytes; the slave always arms the full buffer and a short
 * command transaction just completes early on CS deassert. */
static WORD_ALIGNED_ATTR uint8_t s_rxbuf[ESP_SPI_SLAVE_BUF];
static WORD_ALIGNED_ATTR uint8_t s_txbuf[ESP_SPI_SLAVE_BUF];

/* Build the response for a recognized request. Returns true if it wrote `resp`.
 * Returns FALSE for NOP / unrecognized / corrupt input WITHOUT touching `resp`,
 * so a prepared response is never clobbered by junk on the shared bus. */
static bool build_response(const uint8_t *req, uint8_t *resp)
{
    uint8_t cmd, len;
    const uint8_t *pay;

    if (esp_spi_frame_check(req, &cmd, &pay, &len) != 0) {
        return false;   /* not a valid frame (all-zero readback, SD junk, ...) */
    }

    switch (cmd) {
    case ESP_SPI_CMD_ECHO:
        esp_spi_frame_pack(resp, ESP_SPI_RESP_ECHO, pay, len);
        return true;
    case ESP_SPI_CMD_NOP:
        return false;   /* NOP = master's read-back filler; keep our response */
    default:
        esp_spi_frame_pack(resp, ESP_SPI_RESP_NACK, NULL, 0);
        return true;
    }
}

/* Service one SPI transaction that just completed into s_rxbuf. */
static void handle_transaction(uint32_t trans_len)
{
    s_dbg_raw_xfers++;
    s_dbg_last_trans_len = (uint16_t)trans_len;
    for (int i = 0; i < 6; ++i) s_dbg_last_rx[i] = s_rxbuf[i];

    if (trans_len == ESP_SPI_XFER_LEN * 8) {
        s_dbg_xfers++;   /* a fully-clocked transaction */
    }

    /* Audio fast-path (Phase 2, no CRC): [sync][sync][CMD_AUDIO][nframes][PCM..].
     * Push the 16-bit stereo PCM into the BT ring and prepare a flow-control
     * status on MISO (ring free space + BT state) for the NEXT transaction. Kept
     * ahead of the CRC'd command path since this is the hot streaming loop. */
    if (s_rxbuf[0] == ESP_LINK_SYNC0 && s_rxbuf[1] == ESP_LINK_SYNC1 &&
        s_rxbuf[2] == ESP_SPI_CMD_AUDIO) {
        uint32_t nframes = (uint32_t)s_rxbuf[4] | ((uint32_t)s_rxbuf[5] << 8);
        /* Never read past what was actually clocked in (CS may have ended the
         * burst early) or past the buffer. */
        uint32_t bytes = trans_len / 8u;
        uint32_t avail = (bytes > ESP_SPI_AUDIO_HDR) ? (bytes - ESP_SPI_AUDIO_HDR) / 4u : 0u;
        if (nframes > avail) nframes = avail;
        if (nframes > ESP_SPI_AUDIO_MAX_FRAMES) nframes = ESP_SPI_AUDIO_MAX_FRAMES;
        esp_link_bt_audio_push((const int16_t *)&s_rxbuf[ESP_SPI_AUDIO_HDR], (uint16_t)nframes);
        uint16_t freef = esp_link_bt_audio_free();
        s_txbuf[0] = ESP_LINK_SYNC0;
        s_txbuf[1] = ESP_LINK_SYNC1;
        s_txbuf[2] = ESP_SPI_RESP_AUDIO;
        s_txbuf[3] = (uint8_t)(freef & 0xFFu);
        s_txbuf[4] = (uint8_t)(freef >> 8);
        s_txbuf[5] = esp_link_bt_state();
        s_dbg_last_cmd = ESP_SPI_CMD_AUDIO;
        return;
    }

    /* Only a valid, recognized, non-NOP command replaces the response. Junk
     * (partial clocking, all-zero read-backs) leaves the prepared response
     * intact, so the request->response handshake can't be desynced. */
    uint8_t c, l; const uint8_t *p;
    bool valid = (esp_spi_frame_check(s_rxbuf, &c, &p, &l) == 0);
    s_dbg_last_cmd = valid ? c : 0xFE;
    s_dbg_last_len = valid ? l : 0;

    build_response(s_rxbuf, s_txbuf);
}

static void spi_slave_task(void *arg)
{
    (void)arg;

    /* Start idle: present a NOP frame until the first request arrives. */
    esp_spi_frame_pack(s_txbuf, ESP_SPI_CMD_NOP, NULL, 0);
    s_dbg_flags |= ESP_LINK_SPI_F_TASK_LOOPED;

    for (;;) {
        /* Sleep with ZERO CPU until the CS ISR signals a select. While
         * deselected the SPI engine is NOT armed, so shared-bus traffic from
         * the SD card / LCD cannot clock a spurious transaction into us. */
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

        /* Arm ONE big transaction per selection (CS low). A short command (256B)
         * or a whole audio burst (up to ESP_SPI_SLAVE_BUF) both complete when the
         * master deasserts CS; trans_len tells us how many bits actually arrived.
         * One arm per CS = no between-transaction re-arm for the master to race. */
        while (!s_parked && !(REG_READ(ESP_SPI_CS_IN_REG) & ESP_SPI_CS_BIT)) {
            spi_slave_transaction_t t = {0};
            t.length    = ESP_SPI_SLAVE_BUF * 8;  /* in bits (max; CS ends early) */
            t.tx_buffer = s_txbuf;
            t.rx_buffer = s_rxbuf;

            /* CS is asserted (and stays low ~100us via slow-I2C), so this arms
             * the DMA well before the first SCK edge. Completes on full length
             * or CS deassert. */
            esp_err_t err = spi_slave_transmit(ESP_SPI_SLAVE_HOST, &t, portMAX_DELAY);
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "spi_slave_transmit: %s", esp_err_to_name(err));
                break;
            }
            handle_transaction(t.trans_len);
        }
    }
}

/* Bring up the SPI2 slave peripheral and capture the MISO out-signal the driver
 * routed to the pad. Shared by esp_link_spi_start() and esp_link_spi_resume()
 * so a resumed slave is bit-for-bit the same as a freshly started one. */
static esp_err_t slave_periph_init(void)
{
    spi_bus_config_t bus = {
        .mosi_io_num     = ESP_SPI_SLAVE_MOSI_GPIO,
        .miso_io_num     = ESP_SPI_SLAVE_MISO_GPIO,
        .sclk_io_num     = ESP_SPI_SLAVE_SCK_GPIO,
        .quadwp_io_num   = -1,
        .quadhd_io_num   = -1,
        .max_transfer_sz = ESP_SPI_SLAVE_BUF,
    };

    spi_slave_interface_config_t slv = {
        .mode          = ESP_SPI_MODE,
        .spics_io_num  = ESP_SPI_SLAVE_CS_GPIO,
        .queue_size    = 2,
        .flags         = 0,
        .post_setup_cb = NULL,
        .post_trans_cb = NULL,
    };

    /* NOTE: no pull-ups on the shared SCK/MOSI/CS lines -- they are driven by
     * the RP2350 master (CS via the IO-expander), and extra pulls on a shared
     * bus only fight the other devices (SD/LCD). */

    esp_err_t err = spi_slave_initialize(ESP_SPI_SLAVE_HOST, &bus, &slv,
                                         SPI_DMA_CH_AUTO);
    s_dbg_init_err = (int32_t)err;
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "spi_slave_initialize failed: %s", esp_err_to_name(err));
        return err;
    }
    s_dbg_flags |= ESP_LINK_SPI_F_INIT_OK;

    /* Capture whatever output signal the SPI driver routed to the MISO pad,
     * BEFORE we ever re-route it, so miso_drive() can restore it exactly. Read
     * from the pad's GPIO_FUNCn_OUT_SEL_CFG register (contiguous, one per GPIO;
     * signal index is the low 9 bits). Re-read on every init: the driver is
     * free to pick a different signal when the peripheral is re-created. */
    s_miso_out_sig = REG_READ(GPIO_FUNC0_OUT_SEL_CFG_REG +
                              ESP_SPI_SLAVE_MISO_GPIO * 4) & 0x1FFu;
    return ESP_OK;
}

/* ---- Bus lease: hand SPI2 to the SD master and take it back ---------------
 * Only the peripheral is released. The slave task stays alive (blocked on its
 * notify) and the CS ISR stays installed (just masked), so resuming cannot
 * regress the CS-woken arming or the MISO signal-reroute gating. */
int32_t esp_link_spi_park(void)
{
    if (s_parked) {
        return ESP_OK;   /* idempotent: a re-park is not an error */
    }
    s_parked = true;

    /* Mask CS first, so nothing can wake the task once the peripheral is gone.
     * The RP2350 keeps IOX_ESP_nCS deasserted for the whole lease anyway; this
     * is belt-and-braces against a glitch on a shared bus we no longer drive. */
    gpio_intr_disable(ESP_SPI_SLAVE_CS_GPIO);

    /* Let a transaction that was already in flight finish and the task fall out
     * of its while loop before the peripheral disappears underneath it. */
    vTaskDelay(pdMS_TO_TICKS(2));

    /* Leave MISO truly Hi-Z: as SPI master we need that pad as an INPUT, and
     * the SD card is about to drive it. */
    miso_release();

    esp_err_t err = spi_slave_free(ESP_SPI_SLAVE_HOST);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "spi_slave_free: %s", esp_err_to_name(err));
        s_parked = false;
        gpio_intr_enable(ESP_SPI_SLAVE_CS_GPIO);
        return (int32_t)err;
    }
    return ESP_OK;
}

int32_t esp_link_spi_resume(void)
{
    if (!s_parked) {
        return ESP_OK;
    }

    /* WINDOW CLOSED -- do not move this call back inside the give.
     *
     * spi_slave_initialize() routes the SPI Q signal to the MISO pad and
     * enables its output, so between it and the miso_release() below this chip
     * DRIVES MISO. An SD card in SPI mode drives that same net push-pull for as
     * long as its chip select is asserted -- it does not tristate between
     * commands -- so while the resume lived inside esp_link_sd_give() (which
     * returns before the RP2350 has seen the ACK, let alone deasserted the
     * card) two push-pull outputs fought over one wire for a few microseconds
     * on every single session. Nothing was clocking SCK, so nothing corrupted,
     * but it was contention on real silicon, every time.
     *
     * The give is now split: SD_GIVE drops the master and leaves the slave
     * parked, the RP2350 deasserts the card and re-attaches its own pads, and
     * only then does SPI_RESUME land here. The pad is free before we drive it.
     * (docs/esp-sd-handover.md 6.1) */
    esp_err_t err = slave_periph_init();
    if (err != ESP_OK) {
        return (int32_t)err;   /* stay parked; the stats will show init_err */
    }

    /* Order matters, same as at start: release MISO before the CS interrupt is
     * live, so the first edge finds the pad in its idle (deselected) state. */
    miso_release();
    s_parked = false;
    gpio_intr_enable(ESP_SPI_SLAVE_CS_GPIO);
    return ESP_OK;
}

bool esp_link_spi_is_parked(void)
{
    return s_parked;
}

void esp_link_spi_start(void)
{
    s_dbg_flags |= ESP_LINK_SPI_F_START_REACHED;

    esp_err_t err = slave_periph_init();

    /* Create the slave task (and publish s_task) BEFORE enabling the CS
     * interrupt, so the ISR's wake-notify always has a valid target. Only
     * meaningful if the peripheral came up. */
    if (err == ESP_OK) {
        xTaskCreatePinnedToCore(spi_slave_task, "esp_link_spi", 4096, NULL,
                                configMAX_PRIORITIES - 2, &s_task,
                                ESP_SPI_SLAVE_TASK_CORE);
    }

    /* CS-gate the MISO pad (never fight the SD card) AND wake the slave task on
     * select. Start released (CS idles high), then follow CS on every edge.
     * Install the ISR EVEN IF init failed, so the stats can still show whether
     * CS edges reach the ESP at all (isolates init-failure from a dead CS wire;
     * the ISR's notify is guarded by s_task, which stays NULL on failure). */
    miso_release();
    esp_err_t ie = gpio_install_isr_service(0);
    if (ie != ESP_OK && ie != ESP_ERR_INVALID_STATE) {   /* may be pre-installed */
        ESP_LOGW(TAG, "gpio_install_isr_service: %s", esp_err_to_name(ie));
    }
    if (gpio_set_intr_type(ESP_SPI_SLAVE_CS_GPIO, GPIO_INTR_ANYEDGE) == ESP_OK &&
        gpio_isr_handler_add(ESP_SPI_SLAVE_CS_GPIO, cs_edge_isr, NULL) == ESP_OK) {
        gpio_intr_enable(ESP_SPI_SLAVE_CS_GPIO);
        s_dbg_flags |= ESP_LINK_SPI_F_ISR_OK;
    }

    if (err == ESP_OK) {
        ESP_LOGI(TAG, "SPI slave up: host=%d sck=%d mosi=%d miso=%d cs=%d xfer=%u (CS-woken, CS-gated MISO)",
                 (int)ESP_SPI_SLAVE_HOST, ESP_SPI_SLAVE_SCK_GPIO,
                 ESP_SPI_SLAVE_MOSI_GPIO, ESP_SPI_SLAVE_MISO_GPIO,
                 ESP_SPI_SLAVE_CS_GPIO, (unsigned)ESP_SPI_XFER_LEN);
    }
}

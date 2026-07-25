/*
 * esp_link_spi.c - RP2350 (master) side of the high-speed ESP32 SPI link.
 *
 * See esp_link_spi.h for scope. Shell milestone: framed loopback ECHO.
 *
 * The SPI0 pins (SCK/MOSI/MISO) are already put into GPIO_FUNC_SPI and the
 * spi0 peripheral is already spi_init()'d by the SD driver's my_spi_init(), so
 * we only ever (re)set the baud/format and toggle CS per transaction -- the
 * same lightweight bus-claim the SD path uses. CS (IOX_ESP_nCS) is driven
 * through the externally-linked gpio_write() helper (I2C IO-expander), so it is
 * asserted ONCE around a whole fixed-length burst, never per byte.
 */

#include <stdio.h>
#include <string.h>

#include "pico/stdlib.h"
#include "pico/time.h"
#include "hardware/spi.h"

#include "esp_link.h"          /* ESP_LINK_IOX_ESP_nCS */
#include "esp_link_spi.h"
#include "settings_esp_link.h" /* ESP_SPI_* tunables */

/* Provided by gpio.h (external linkage, defined in the main.c translation unit)
 * -- writes native GPIOs and IO-expander pins (>=48) alike. Same extern the
 * UART link (esp_link.c) uses so we needn't pull in the non-guarded gpio.h. */
extern void gpio_write(uint8_t gpio_num, bool value);

/* spi0 is the shared SD/LCD/ESP bus (== gpio.h ESP_SPI). Named locally so this
 * TU stays independent of gpio.h. */
#define ESP_SPI_HW spi0

/* IOX_ESP_nCS is active-low. */
static inline void esp_cs_assert(void)   { gpio_write(ESP_LINK_IOX_ESP_nCS, 0); }
static inline void esp_cs_deassert(void) { gpio_write(ESP_LINK_IOX_ESP_nCS, 1); }

/* Reconfigure the shared bus to the ESP's baud + SPI mode 0. Cheap; the SD
 * driver likewise re-sets baud on every op, so no state needs restoring. */
static void esp_spi_claim_format(void)
{
    spi_set_baudrate(ESP_SPI_HW, ESP_SPI_BAUD_HINT);
    spi_set_format(ESP_SPI_HW, 8, SPI_CPOL_0, SPI_CPHA_0, SPI_MSB_FIRST);
}

void esp_link_spi_init(void)
{
    /* Leave the ESP deselected. The pins/peripheral are owned by the SD
     * driver's init; we don't re-init spi0 here to avoid disturbing it. */
    esp_cs_deassert();
    printf("esp_link_spi: init (spi0 shared, CS=IOX_ESP_nCS, %u Hz, %u-byte xfers)\n",
           (unsigned)ESP_SPI_BAUD_HINT, (unsigned)ESP_SPI_XFER_LEN);
}

void esp_link_spi_xfer(const uint8_t *tx, uint8_t *rx)
{
    static uint8_t zeros[ESP_SPI_XFER_LEN];
    static uint8_t sink[ESP_SPI_XFER_LEN];

    esp_spi_claim_format();
    esp_cs_assert();
    /* Let the CS-woken ESP slave wake its task and arm the DMA before we clock,
     * otherwise the first bytes ship into an unarmed slave and are lost. */
    sleep_us(ESP_SPI_CS_SETUP_US);
    spi_write_read_blocking(ESP_SPI_HW,
                            tx ? tx : zeros,
                            rx ? rx : sink,
                            ESP_SPI_XFER_LEN);
    esp_cs_deassert();
}

bool esp_link_spi_request(uint8_t cmd, const uint8_t *payload, uint8_t len,
                          uint8_t expect_resp, uint8_t *resp, uint8_t *resp_len)
{
    uint8_t txbuf[ESP_SPI_XFER_LEN];
    uint8_t rxbuf[ESP_SPI_XFER_LEN];

    if (esp_spi_frame_pack(txbuf, cmd, payload, len) != 0) {
        return false;
    }

    /* txn A: push the request (slave arms its response afterwards). */
    esp_link_spi_xfer(txbuf, NULL);

    /* Give the slave time to build its response (no data-ready line). */
    sleep_us(ESP_SPI_TURNAROUND_US);

    /* txn B: clock NOPs, read the response back. */
    esp_link_spi_xfer(NULL, rxbuf);

    uint8_t rcmd, rlen;
    const uint8_t *rpay;
    if (esp_spi_frame_check(rxbuf, &rcmd, &rpay, &rlen) != 0) {
        return false;
    }
    if (rcmd != expect_resp) {
        return false;
    }
    if (resp) {
        memcpy(resp, rxbuf, ESP_SPI_XFER_LEN);
    }
    if (resp_len) {
        *resp_len = rlen;
    }
    return true;
}

/* Mono downmix flag for the tee (see esp_link_spi.h). The DAC does this in
 * hardware when it owns the audio; it's off during BT, so we sum here. */
static bool s_audio_mono = false;

void esp_link_spi_audio_set_mono(bool mono) { s_audio_mono = mono; }

/* Shared burst engine: pack `nframes` of the source PCM into 16-bit stereo AUDIO
 * chunks and clock them to the ESP ring. `src_is_s32` selects the source layout:
 *   false -> int16 stereo, interleaved L,R      (GBC `stream`, native int16)
 *   true  -> int32 (int16<<16), `channels`-packed (Music PCM buffers); a mono
 *            source (channels==1) is duplicated to both output channels.
 * `gain_q8` is a Q8 amplitude scale (256 == unity, 0 == silence); applied on the
 * RP side because over BT the DAC (which normally does volume) is powered off.
 * Reads the ring free-space off MISO and stops early when it can't hold another
 * full frame (intentional slow-drift/overflow drop). Returns frames sent. */
static size_t audio_stream_core(const void *pcm, size_t nframes,
                                bool src_is_s32, uint8_t channels,
                                uint16_t gain_q8)
{
    // The burst scratch buffers (8 KB total) are heap-allocated ON FIRST USE
    // rather than pinned in .bss. BT streaming only starts well after the app has
    // laid out its big buffers (e.g. the 64 KB MP3 `pData`), so keeping these out
    // of static SRAM leaves the low heap free for those SRAM-first allocations to
    // win a contiguous block -- .bss here would just lower the heap ceiling and
    // could be the 8 KB that tips a decode buffer into slow PSRAM. If SRAM is
    // tight these may themselves land in PSRAM, which is the right trade: they
    // only feed programmed-I/O SPI, far cheaper there than a hot decode buffer.
    static uint8_t *tx = NULL;
    static uint8_t *rx = NULL;

    if (!pcm || nframes == 0) {
        return 0;
    }
    if (!tx) tx = (uint8_t *)malloc(ESP_SPI_SLAVE_BUF);
    if (!rx) rx = (uint8_t *)malloc(ESP_SPI_SLAVE_BUF);
    if (!tx || !rx) {
        return 0;   // no scratch -> skip this burst (audio just drops; no crash)
    }

    const int16_t *src16 = (const int16_t *)pcm;
    const int32_t *src32 = (const int32_t *)pcm;
    const bool     unity = (gain_q8 >= 256u);

    size_t sent = 0;
    while (sent < nframes) {
        size_t burst = nframes - sent;
        if (burst > ESP_SPI_AUDIO_MAX_FRAMES) {
            burst = ESP_SPI_AUDIO_MAX_FRAMES;
        }

        /* One burst = one CS assertion = one slave DMA transaction. Clock the
         * 8-byte header + burst*4 PCM bytes contiguously, then deassert CS to end
         * the slave's transaction. No mid-burst re-arm, so nothing to race. */
        tx[0] = ESP_LINK_SYNC0;
        tx[1] = ESP_LINK_SYNC1;
        tx[2] = ESP_SPI_CMD_AUDIO;
        tx[3] = 0;
        tx[4] = (uint8_t)(burst & 0xFFu);
        tx[5] = (uint8_t)(burst >> 8);
        tx[6] = 0;
        tx[7] = 0;

        /* Convert + (optionally) attenuate this burst into the tx payload as
         * 16-bit stereo. Scaling by gain_q8<=256 can only shrink magnitude, so
         * the result always fits int16 -> no clamp needed. */
        int16_t *out = (int16_t *)&tx[ESP_SPI_AUDIO_HDR];
        for (size_t i = 0; i < burst; ++i) {
            int32_t l, r;
            if (src_is_s32) {
                const int32_t *f = &src32[(sent + i) * channels];
                l = f[0] >> 16;
                r = (channels >= 2) ? (f[1] >> 16) : l;
            } else {
                const int16_t *f = &src16[(sent + i) * 2];
                l = f[0];
                r = f[1];
            }
            if (s_audio_mono) {
                l = r = (l + r) >> 1;
            }
            if (!unity) {
                l = (l * (int32_t)gain_q8) >> 8;
                r = (r * (int32_t)gain_q8) >> 8;
            }
            *out++ = (int16_t)l;
            *out++ = (int16_t)r;
        }
        size_t nbytes = ESP_SPI_AUDIO_HDR + burst * 4u;   /* always 4-aligned */

        esp_spi_claim_format();
        esp_cs_assert();
        sleep_us(ESP_SPI_CS_SETUP_US);
        spi_write_read_blocking(ESP_SPI_HW, tx, rx, nbytes);
        esp_cs_deassert();

        sent += burst;

        /* MISO carries the status the slave prepared during the PREVIOUS burst
         * (lags one frame — fine for a slowly-changing fill level). If the ring
         * can't even hold another full frame, stop: drop the rest so the ring
         * drains back down (bounds latency + is the slow clock-drift release). */
        if (rx[0] == ESP_LINK_SYNC0 && rx[1] == ESP_LINK_SYNC1 &&
            rx[2] == ESP_SPI_RESP_AUDIO) {
            uint16_t freef = (uint16_t)(rx[3] | (rx[4] << 8));
            if (freef < burst) {
                break;
            }
        }
    }

    return sent;
}

size_t esp_link_spi_audio_stream(const int16_t *pcm, size_t nframes,
                                 uint16_t gain_q8)
{
    return audio_stream_core(pcm, nframes, false, 2, gain_q8);
}

size_t esp_link_spi_audio_stream_s32(const int32_t *pcm, size_t nframes,
                                     uint8_t channels, uint16_t gain_q8)
{
    return audio_stream_core(pcm, nframes, true,
                             channels ? channels : 2, gain_q8);
}

static void hexdump(const char *tag, const uint8_t *b, unsigned n)
{
    printf("esp_link_spi: %s[0..%u]:", tag, n - 1);
    for (unsigned i = 0; i < n; ++i) printf(" %02X", b[i]);
    printf("\n");
}

bool esp_link_spi_bringup_test(void)
{
    static const uint8_t pattern[] = {
        0xDE, 0xAD, 0xBE, 0xEF, 0x00, 0x11, 0x22, 0x33,
        0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0xAA, 0xBB,
    };

    printf("esp_link_spi: ECHO loopback test @ %u Hz...\n",
           (unsigned)ESP_SPI_BAUD_HINT);

    uint8_t txbuf[ESP_SPI_XFER_LEN];
    uint8_t rxbuf[ESP_SPI_XFER_LEN];

    /* txn A: push the ECHO request. */
    esp_spi_frame_pack(txbuf, ESP_SPI_CMD_ECHO, pattern, sizeof(pattern));
    esp_link_spi_xfer(txbuf, NULL);

    sleep_us(ESP_SPI_TURNAROUND_US);

    /* txn B: clock NOPs, read what the slave presents on MISO. */
    esp_link_spi_xfer(NULL, rxbuf);

    /* Always dump so we can see the failure MODE from the master (the ESP's
     * own console is disabled -- UART0 is the protocol link). */
    hexdump("resp", rxbuf, 24);

    /* Decode the raw bytes into a precise reason. */
    if (rxbuf[0] != ESP_LINK_SYNC0 || rxbuf[1] != ESP_LINK_SYNC1) {
        /* All 0xFF => MISO never driven (CS-gate/timing). All 0x00 => driven
         * but silent. Anything else => garbled bits (mode/clock). */
        printf("esp_link_spi: ECHO FAIL - bad sync (got %02X %02X, want %02X %02X)\n",
               rxbuf[0], rxbuf[1], ESP_LINK_SYNC0, ESP_LINK_SYNC1);
        return false;
    }

    uint8_t rcmd, rlen;
    const uint8_t *rpay;
    if (esp_spi_frame_check(rxbuf, &rcmd, &rpay, &rlen) != 0) {
        printf("esp_link_spi: ECHO FAIL - sync OK but CRC bad (cmd=%02X len=%u)\n",
               rxbuf[2], rxbuf[3]);
        return false;
    }
    if (rcmd != ESP_SPI_RESP_ECHO) {
        printf("esp_link_spi: ECHO FAIL - valid frame but cmd=%02X (want %02X); "
               "slave likely mis-RX'd the request in txn A\n",
               rcmd, ESP_SPI_RESP_ECHO);
        return false;
    }
    if (rlen != sizeof(pattern) || memcmp(rpay, pattern, sizeof(pattern)) != 0) {
        printf("esp_link_spi: ECHO FAIL - payload mismatch (got %u bytes)\n",
               (unsigned)rlen);
        return false;
    }

    printf("esp_link_spi: ECHO PASS (%u bytes round-tripped)\n", (unsigned)rlen);
    return true;
}

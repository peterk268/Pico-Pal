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
#include <stdlib.h>   /* malloc for the tee burst scratch */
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

/* ------------------------------------------------------------------------- *
 * Audio streaming to the ESP BT ring.
 *
 * A "tee" packs `nframes` of source PCM into 16-bit stereo AUDIO chunks and
 * clocks them to the ESP over CS-bounded bursts (<= ESP_SPI_AUDIO_MAX_FRAMES
 * frames each; one CS assertion = one slave DMA transaction). `src_is_s32`
 * selects the source layout:
 *   false -> int16 stereo, interleaved L,R       (GBC `stream`, native int16)
 *   true  -> int32 (int16<<16), `channels`-packed (Music PCM buffers); a mono
 *            source (channels==1) is duplicated to both output channels.
 * `gain_q8` is a Q8 amplitude scale (256 == unity, 0 == silence); applied on the
 * RP side because over BT the DAC (which normally does volume) is powered off.
 *
 * Both live callers use the demand-driven chunk form, which hands back the ring
 * free-space + BT state the ESP reported on MISO so the caller can pace itself
 * off the real drain and spot disconnects:
 *   - Music-over-BT: esp_link_spi_audio_send_chunk_s32(), one chunk per ESP
 *     refill doorbell so the playback loop stays responsive (mp3.h).
 *   - GBC game audio: esp_link_spi_audio_send_chunk_s16(), one frame's worth per
 *     emulated frame, with the loop's next deadline derived from the reported
 *     ring level (gb_bt_audio_push() in audio.h).
 * esp_link_spi_audio_stream*() are the older fire-and-forget full drains: they
 * push everything regardless of ring level, so the caller gets no back-pressure
 * and no state byte. Kept for one-shot/diagnostic use only.
 *
 * Each burst is one atomic, self-contained CS transaction, so the shared spi0 bus
 * is free between bursts (an SD read can slot in) -- no DMA, no bus read-master.
 * Every burst also reads the ring free-space back off MISO and clears the tee
 * when it can't hold another full burst (overflow drop = back-pressure). */

typedef struct {
    const void *pcm;        /* source buffer                                   */
    size_t      nframes;    /* total frames to send                            */
    size_t      sent;       /* frames already sent                             */
    bool        src_is_s32;
    uint8_t     channels;   /* s32 packing (mono dup'd to L,R)                  */
    uint16_t    gain_q8;
    bool        active;     /* frames remain AND ring not full                 */
    /* Last MISO status seen (the ESP's RESP_AUDIO reply: ring free-space in
     * frames + coarse BT state byte). Valid only if status_valid. */
    bool        status_valid;
    uint16_t    last_free;
    uint8_t     last_state;
} audio_tee_t;

/* Burst scratch, heap-allocated ON FIRST USE rather than pinned in .bss. BT
 * streaming only starts well after the app has laid out its big buffers (e.g.
 * the 64 KB MP3 pData), so keeping these out of static SRAM leaves the low heap
 * free for those SRAM-first allocations. If SRAM is tight they may land in
 * PSRAM, which is fine -- they only feed programmed-I/O SPI. Shared by every
 * tee: the blocking and incremental drains all run on core0 and never nest. */
static uint8_t *s_tee_tx = NULL;
static uint8_t *s_tee_rx = NULL;

static bool tee_scratch_ready(void)
{
    if (!s_tee_tx) s_tee_tx = (uint8_t *)malloc(ESP_SPI_SLAVE_BUF);
    if (!s_tee_rx) s_tee_rx = (uint8_t *)malloc(ESP_SPI_SLAVE_BUF);
    return s_tee_tx && s_tee_rx;
}

/* Send ONE CS-bounded burst of the tee. Clears t->active when the source is
 * exhausted or the ring signals it can't hold another burst. */
static void tee_send_burst(audio_tee_t *t)
{
    uint8_t *tx = s_tee_tx, *rx = s_tee_rx;

    size_t burst = t->nframes - t->sent;
    if (burst > ESP_SPI_AUDIO_MAX_FRAMES) {
        burst = ESP_SPI_AUDIO_MAX_FRAMES;
    }

    /* header: sync sync cmd rsv n_lo n_hi rsv rsv */
    tx[0] = ESP_LINK_SYNC0;
    tx[1] = ESP_LINK_SYNC1;
    tx[2] = ESP_SPI_CMD_AUDIO;
    tx[3] = 0;
    tx[4] = (uint8_t)(burst & 0xFFu);
    tx[5] = (uint8_t)(burst >> 8);
    tx[6] = 0;
    tx[7] = 0;

    /* Convert + (optionally) attenuate this burst into the tx payload as 16-bit
     * stereo. gain_q8 <= 256 can only shrink magnitude -> always fits int16. */
    const bool unity = (t->gain_q8 >= 256u);
    int16_t *out = (int16_t *)&tx[ESP_SPI_AUDIO_HDR];
    if (t->src_is_s32) {
        const int32_t *src = (const int32_t *)t->pcm;
        const uint8_t  ch  = t->channels;
        for (size_t i = 0; i < burst; ++i) {
            const int32_t *f = &src[(t->sent + i) * ch];
            int32_t l = f[0] >> 16;
            int32_t r = (ch >= 2) ? (f[1] >> 16) : l;
            if (s_audio_mono) { l = r = (l + r) >> 1; }
            if (!unity) { l = (l * (int32_t)t->gain_q8) >> 8;
                          r = (r * (int32_t)t->gain_q8) >> 8; }
            *out++ = (int16_t)l;
            *out++ = (int16_t)r;
        }
    } else {
        const int16_t *src = (const int16_t *)t->pcm;
        for (size_t i = 0; i < burst; ++i) {
            const int16_t *f = &src[(t->sent + i) * 2];
            int32_t l = f[0], r = f[1];
            if (s_audio_mono) { l = r = (l + r) >> 1; }
            if (!unity) { l = (l * (int32_t)t->gain_q8) >> 8;
                          r = (r * (int32_t)t->gain_q8) >> 8; }
            *out++ = (int16_t)l;
            *out++ = (int16_t)r;
        }
    }
    size_t nbytes = ESP_SPI_AUDIO_HDR + burst * 4u;   /* always 4-aligned */

    esp_spi_claim_format();
    esp_cs_assert();
    sleep_us(ESP_SPI_CS_SETUP_US);
    spi_write_read_blocking(ESP_SPI_HW, tx, rx, nbytes);
    esp_cs_deassert();

    t->sent += burst;

    /* Capture the MISO status the slave prepared during the PREVIOUS transaction
     * (lags one -- fine for a slowly-changing level/state): ring free-space in
     * frames [3..4] + coarse BT state byte [5]. */
    if (rx[0] == ESP_LINK_SYNC0 && rx[1] == ESP_LINK_SYNC1 &&
        rx[2] == ESP_SPI_RESP_AUDIO) {
        t->last_free    = (uint16_t)(rx[3] | (rx[4] << 8));
        t->last_state   = rx[5];
        t->status_valid = true;
    }

    if (t->sent >= t->nframes) {
        t->active = false;                       /* whole source sent */
    } else if (t->status_valid && t->last_free < burst) {
        t->active = false;                       /* ring full: drop the rest */
    }
}

/* Blocking full drain (GBC): send every burst in one call. Returns frames sent. */
static size_t audio_stream_blocking(const void *pcm, size_t nframes,
                                    bool src_is_s32, uint8_t channels,
                                    uint16_t gain_q8)
{
    if (!pcm || nframes == 0 || !tee_scratch_ready()) {
        return 0;
    }
    audio_tee_t t = { .pcm = pcm, .nframes = nframes, .sent = 0,
                      .src_is_s32 = src_is_s32,
                      .channels = channels ? channels : 2,
                      .gain_q8 = gain_q8, .active = true };
    while (t.active) {
        tee_send_burst(&t);
    }
    return t.sent;
}

size_t esp_link_spi_audio_stream(const int16_t *pcm, size_t nframes,
                                 uint16_t gain_q8)
{
    return audio_stream_blocking(pcm, nframes, false, 2, gain_q8);
}

size_t esp_link_spi_audio_stream_s32(const int32_t *pcm, size_t nframes,
                                     uint8_t channels, uint16_t gain_q8)
{
    return audio_stream_blocking(pcm, nframes, true, channels, gain_q8);
}

/* Demand-driven chunk send: blocking-send `nframes` (proven path, = the
 * GBC-validated tee), and hand back the ring free-space + BT state the ESP
 * reported on MISO. Call it with a small nframes so the caller's loop stays
 * responsive between chunks. nframes==0 sends a header-only "peek" to read
 * status without pushing PCM (used to detect disconnect when there is nothing
 * to send). *free_out is frames of ring space; *state_out is ESP_LINK_BT_*
 * (from the shared proto). Both default to 0xFFFF/0xFF if the ESP didn't
 * present a valid status this call. */
static size_t audio_send_chunk(const void *pcm, size_t nframes, bool src_is_s32,
                               uint8_t channels, uint16_t gain_q8,
                               uint16_t *free_out, uint8_t *state_out)
{
    if (nframes > 0 && !pcm) nframes = 0;        /* null src -> peek, never deref */

    audio_tee_t t = { .pcm = pcm, .nframes = nframes, .sent = 0,
                      .src_is_s32 = src_is_s32, .channels = channels ? channels : 2,
                      .gain_q8 = gain_q8, .active = true, .status_valid = false };

    if (tee_scratch_ready()) {
        /* active starts true so a 0-frame tee still clocks ONE header-only
         * transaction (burst computes to 0) -- that's the peek. */
        while (t.active) {
            tee_send_burst(&t);
        }
    }
    if (free_out)  *free_out  = t.status_valid ? t.last_free  : 0xFFFFu;
    if (state_out) *state_out = t.status_valid ? t.last_state : 0xFFu;
    return t.sent;
}

/* Music-over-BT: int32 (int16<<16), `channels`-packed source. */
size_t esp_link_spi_audio_send_chunk_s32(const int32_t *pcm, size_t nframes,
                                         uint8_t channels, uint16_t gain_q8,
                                         uint16_t *free_out, uint8_t *state_out)
{
    return audio_send_chunk(pcm, nframes, true, channels, gain_q8,
                            free_out, state_out);
}

/* GBC-over-BT: int16 stereo interleaved source (the APU's native `stream`). */
size_t esp_link_spi_audio_send_chunk_s16(const int16_t *pcm, size_t nframes,
                                         uint16_t gain_q8,
                                         uint16_t *free_out, uint8_t *state_out)
{
    return audio_send_chunk(pcm, nframes, false, 2, gain_q8,
                            free_out, state_out);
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

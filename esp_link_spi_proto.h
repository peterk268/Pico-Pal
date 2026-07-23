/*
 * esp_link_spi_proto.h - Shared RP2350 <-> ESP32 high-speed SPI framing.
 *
 * SECOND link between the two chips, alongside the low-speed UART control link
 * (esp_link_proto.h). This one is the FAT PIPE: bulk data (audio to be sent out
 * over Bluetooth, IR capture/replay blobs, cart dumps, ...). RP2350 = SPI
 * master, ESP32 = SPI slave, target clock ~10 MHz on the shared SPI0 bus.
 *
 * Compiled by BOTH sides (repo-root header, exposed to the ESP build through
 * the esp_link_proto IDF component's include dir, exactly like esp_link_proto.h).
 *
 * -------------------------------------------------------------------------
 * Why FIXED-LENGTH transactions
 * -------------------------------------------------------------------------
 * The ESP32 is an SPI *slave*: the master owns the clock, so the slave must
 * have its DMA buffers armed BEFORE the master starts clocking. There is (by
 * design, this board) NO data-ready / handshake GPIO from the ESP back to the
 * Pico, and CS is driven over the slow I2C IO-expander (IOX_ESP_nCS) -- so we
 * cannot afford tiny per-byte transactions or slave-driven length negotiation.
 *
 * Every SPI transaction is therefore EXACTLY ESP_SPI_XFER_LEN bytes. The slave
 * always arms one fixed-size RX+TX buffer; the master always clocks that many
 * bytes. The logical frame lives INSIDE that fixed buffer and the tail is
 * zero-padded (padding parses as ESP_SPI_CMD_NOP and is ignored).
 *
 * -------------------------------------------------------------------------
 * Request / response timing (no handshake line)
 * -------------------------------------------------------------------------
 * A slave cannot answer within the same transaction that carries the request
 * (it hasn't seen the bytes yet). So a round-trip is TWO transactions:
 *
 *   txn A:  master clocks out a REQUEST frame; slave captures it into RX and,
 *           once the transaction completes, builds its RESPONSE into the TX
 *           buffer it will present on the NEXT transaction.
 *   (gap):  master waits ESP_SPI_TURNAROUND_US for the slave to prepare.
 *   txn B:  master clocks out NOPs; slave presents the RESPONSE on MISO;
 *           master reads and verifies it.
 *
 * The slave's MISO during txn A is stale (previous response / NOPs) and is
 * discarded by the master. This is the classic handshake-less SPI-slave dance.
 *
 * Frame layout inside the fixed buffer (little-endian payloads):
 *
 *   +------+------+-----+-----+------------------+------+----- pad -----+
 *   | 0xA5 | 0x5A | CMD | LEN | PAYLOAD[LEN]     | CRC8 | 0x00 ...      |
 *   +------+------+-----+-----+------------------+------+---------------+
 *
 *   CRC8 covers CMD, LEN and PAYLOAD (poly 0x07, init 0x00) -- reuses
 *   esp_link_crc8() and the SYNC bytes from esp_link_proto.h so the two links
 *   share one framing vocabulary.
 */

#ifndef ESP_LINK_SPI_PROTO_H
#define ESP_LINK_SPI_PROTO_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>

#include "esp_link_proto.h"   /* ESP_LINK_SYNC0/1, esp_link_crc8() */

#define ESP_LINK_SPI_PROTO_VERSION 1

/* SPI clock (master-driven; the slave just follows). Classic ESP32 SPI slave
 * tops out ~10 MHz on IOMUX pads but LOWER through the GPIO matrix, and on this
 * board only SCK is an IOMUX pad (MOSI/MISO/CS are matrix-routed). Proven at
 * 2 MHz; now trying 10 MHz. If the echo garbles or shortens at 10 MHz, step
 * down (8/6/4 MHz) -- only the RP2350 (master) uses this value, so it is a
 * Pico-only rebuild. clk_peri=340MHz: 340/34=10.0MHz, 340/68=5.0MHz, etc. */
#define ESP_SPI_BAUD_HINT   (10u * 1000u * 1000u)

/* SPI mode 0 (CPOL=0, CPHA=0), 8-bit, MSB-first -- both sides must agree. */
#define ESP_SPI_MODE        0

/* Fixed transaction size in bytes. 4-byte aligned & a multiple of 4 to keep
 * the ESP32 SPI-slave DMA happy. Bump later for bigger audio blocks. */
#define ESP_SPI_XFER_LEN    256u

/* sync0 sync1 cmd len ... crc */
#define ESP_SPI_FRAME_OVERHEAD 5u
#define ESP_SPI_MAX_PAYLOAD    (ESP_SPI_XFER_LEN - ESP_SPI_FRAME_OVERHEAD)

/* Turnaround the master waits between the request txn and the readback txn,
 * giving the slave time to build its response. Generous for the shell; tighten
 * (or replace with a real data-ready GPIO) once profiled on hardware. */
#define ESP_SPI_TURNAROUND_US 2000u

/* Setup delay the master waits AFTER asserting CS, BEFORE it starts clocking.
 * The ESP slave is CS-WOKEN: its CS-edge ISR wakes the slave task, which then
 * arms the SPI-slave DMA. That wake+arm takes tens of us, and CS only drops at
 * the END of the ~100us I2C IO-expander write (right before we'd clock), so
 * without this pause the first bytes are clocked before the DMA is armed and
 * are lost (observed: 8 bytes @2MHz). This gives the slave time to get ready. */
#define ESP_SPI_CS_SETUP_US 300u

/* ---- Commands (master -> slave) ---- */
#define ESP_SPI_CMD_NOP     0x00u  /* idle / zero-padding; slave ignores      */
#define ESP_SPI_CMD_ECHO    0x10u  /* slave must echo PAYLOAD back verbatim   */
#define ESP_SPI_CMD_AUDIO   0x20u  /* PCM chunk for BT (Phase 2), see below   */

/* ---- Responses (slave -> master): request cmd OR'd with 0x80 ---- */
#define ESP_SPI_RESP_FLAG   0x80u
#define ESP_SPI_RESP_ECHO   (ESP_SPI_CMD_ECHO  | ESP_SPI_RESP_FLAG) /* 0x90 */
#define ESP_SPI_RESP_AUDIO  (ESP_SPI_CMD_AUDIO | ESP_SPI_RESP_FLAG) /* 0xA0 */
#define ESP_SPI_RESP_NACK   0xFFu

/* ---------------------------------------------------------------------------
 * Audio streaming (Phase 2): PCM -> ESP ring -> A2DP source
 * ---------------------------------------------------------------------------
 * An audio burst is ONE variable-length transaction per CS assertion (ended by
 * the master deasserting CS), NOT many small back-to-back transactions. The
 * CS-woken slave arms a SINGLE big DMA buffer per wake, so chaining many 256-byte
 * chunks under one CS would race the slave's between-transaction re-arm and
 * corrupt the stream. One big transaction per CS sidesteps that entirely.
 *
 * NO CRC: audio tolerates a rare click and the link is a short clean PCB trace.
 *
 *   MOSI burst:  [A5][5A][CMD_AUDIO][0][n_lo][n_hi][0][0][ L0 R0 L1 R1 ... ]
 *                8-byte header (4-aligned); nframes = uint16 LE at [4..5];
 *                then nframes*4 bytes of 16-bit stereo PCM. Up to
 *                ESP_SPI_AUDIO_MAX_FRAMES per burst (split into more CS bursts
 *                above that).
 *
 * Full-duplex, the slave presents a status frame on MISO (prepared during the
 * PREVIOUS burst, so it lags one — fine for a slowly-changing fill level):
 *
 *   MISO status: [A5][5A][RESP_AUDIO][free_lo][free_hi][bt_state][ ... ]
 *                free = ring free space in FRAMES (uint16 LE); bt_state = ESP_LINK_BT_*
 *
 * The master uses `free` to skip a burst when the ESP ring is nearly full
 * (overflow guard + slow-drift latency release). The ESP data callback drains
 * the ring at the A2DP/SBC rate and pads silence on underflow. */
#define ESP_SPI_AUDIO_HDR        8u      /* sync sync cmd rsv n_lo n_hi rsv rsv   */
#define ESP_SPI_SLAVE_BUF        4096u   /* ESP slave RX/TX DMA buffer, per burst */
#define ESP_SPI_AUDIO_MAX_FRAMES ((ESP_SPI_SLAVE_BUF - ESP_SPI_AUDIO_HDR) / 4u)  /* 1022 */

/* Pack a frame into a fixed ESP_SPI_XFER_LEN buffer, zero-padding the tail.
 * `buf` MUST be at least ESP_SPI_XFER_LEN bytes. Returns 0 on success, -1 if
 * the payload is too large to fit. */
static inline int esp_spi_frame_pack(uint8_t *buf, uint8_t cmd,
                                     const uint8_t *payload, uint8_t len)
{
    if (len > ESP_SPI_MAX_PAYLOAD) {
        return -1;
    }
    memset(buf, 0, ESP_SPI_XFER_LEN);
    buf[0] = ESP_LINK_SYNC0;
    buf[1] = ESP_LINK_SYNC1;
    buf[2] = cmd;
    buf[3] = len;
    if (len && payload) {
        memcpy(&buf[4], payload, len);
    }
    buf[4 + len] = esp_link_crc8(&buf[2], (size_t)(2 + len));
    return 0;
}

/* Validate + unpack a frame from a fixed ESP_SPI_XFER_LEN buffer. On success
 * fills cmd_out/len_out and points payload_out at &buf[4]; returns 0. Returns
 * -1 on bad sync, over-long len, or CRC mismatch. */
static inline int esp_spi_frame_check(const uint8_t *buf, uint8_t *cmd_out,
                                      const uint8_t **payload_out,
                                      uint8_t *len_out)
{
    if (buf[0] != ESP_LINK_SYNC0 || buf[1] != ESP_LINK_SYNC1) {
        return -1;
    }
    uint8_t cmd = buf[2];
    uint8_t len = buf[3];
    if (len > ESP_SPI_MAX_PAYLOAD) {
        return -1;
    }
    if (esp_link_crc8(&buf[2], (size_t)(2 + len)) != buf[4 + len]) {
        return -1;
    }
    if (cmd_out)     *cmd_out = cmd;
    if (len_out)     *len_out = len;
    if (payload_out) *payload_out = &buf[4];
    return 0;
}

#endif /* ESP_LINK_SPI_PROTO_H */

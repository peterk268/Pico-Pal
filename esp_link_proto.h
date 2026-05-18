/*
 * esp_link_proto.h - Shared RP2350 <-> ESP32 UART framing/command protocol.
 *
 * This header is the single source of truth for the runtime link protocol and
 * is compiled by BOTH sides:
 *   - RP2350 firmware (esp_link.c)
 *   - ESP-IDF firmware (esp32/components/esp_link_proto -> symlink/copy of this file)
 *
 * It is intentionally tiny, fixed-layout and dependency-free so the frozen
 * factory comms-stub can be trivially audited and never needs to change.
 *
 * Frame layout (little-endian payloads):
 *
 *   +------+------+-----+-----+------------------+------+
 *   | 0xA5 | 0x5A | CMD | LEN | PAYLOAD[LEN]     | CRC8 |
 *   +------+------+-----+-----+------------------+------+
 *
 *   CRC8 is computed over CMD, LEN and PAYLOAD (poly 0x07, init 0x00).
 *   Two sync bytes are used to reduce false framing on a noisy line.
 */

#ifndef ESP_LINK_PROTO_H
#define ESP_LINK_PROTO_H

#include <stdint.h>
#include <stddef.h>

#define ESP_LINK_PROTO_VERSION   1

/* Agreed link baud. Matches the classic-ESP32 ROM download default so the
 * same rate works for both the runtime protocol and esp-serial-flasher. */
#define ESP_LINK_BAUD_HINT       115200

#define ESP_LINK_SYNC0           0xA5u
#define ESP_LINK_SYNC1           0x5Au
#define ESP_LINK_MAX_PAYLOAD     64u
#define ESP_LINK_FRAME_OVERHEAD  5u   /* sync0 sync1 cmd len crc */
#define ESP_LINK_MAX_FRAME       (ESP_LINK_FRAME_OVERHEAD + ESP_LINK_MAX_PAYLOAD)

/* Host (RP2350) -> ESP32 commands */
#define ESP_LINK_CMD_PING               0x01u
#define ESP_LINK_CMD_GET_INFO           0x02u
#define ESP_LINK_CMD_REBOOT_TO_DOWNLOAD 0x03u

/* ESP32 -> Host responses: request cmd OR'd with 0x80 */
#define ESP_LINK_RESP_FLAG   0x80u
#define ESP_LINK_RESP_PONG   (ESP_LINK_CMD_PING               | ESP_LINK_RESP_FLAG) /* 0x81 */
#define ESP_LINK_RESP_INFO   (ESP_LINK_CMD_GET_INFO           | ESP_LINK_RESP_FLAG) /* 0x82 */
#define ESP_LINK_RESP_ACK    (ESP_LINK_CMD_REBOOT_TO_DOWNLOAD | ESP_LINK_RESP_FLAG) /* 0x83 */
#define ESP_LINK_RESP_NACK   0xFFu

/* PING/PONG payload: 4-byte magic + proto version */
#define ESP_LINK_MAGIC0 'E'
#define ESP_LINK_MAGIC1 'L'
#define ESP_LINK_MAGIC2 'N'
#define ESP_LINK_MAGIC3 'K'

/* Which partition the ESP firmware is currently running from. */
#define ESP_LINK_PART_FACTORY 0u
#define ESP_LINK_PART_OTA0    1u

/* Fixed 12-byte GET_INFO response payload. */
typedef struct {
    uint8_t proto_ver;     /* == ESP_LINK_PROTO_VERSION */
    uint8_t running_part;  /* ESP_LINK_PART_* */
    uint8_t fw_major;
    uint8_t fw_minor;
    uint8_t ota_pending;   /* 1 if running image is pending rollback validation */
    uint8_t reserved;
    uint8_t mac[6];        /* base MAC */
} esp_link_info_payload_t;

/* CRC-8, poly 0x07, init 0x00 (a.k.a. CRC-8/SMBus minus the final XOR). */
static inline uint8_t esp_link_crc8(const uint8_t *data, size_t len)
{
    uint8_t crc = 0x00u;
    for (size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (int b = 0; b < 8; ++b) {
            crc = (crc & 0x80u) ? (uint8_t)((crc << 1) ^ 0x07u)
                                : (uint8_t)(crc << 1);
        }
    }
    return crc;
}

#endif /* ESP_LINK_PROTO_H */

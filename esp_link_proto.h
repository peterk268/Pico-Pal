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
/* 128, not 64: a Pokéwalker IR packet is 8 B header + 104 B payload = 112 B and
 * must fit ONE frame (splitting it would put reassembly on both sides for no
 * reason). Costs ~130 B more stack in esp_link_recv()/recv_frame() and the ESP
 * link task's payload[] — measured against 8 KB core stacks and the ESP main
 * task, both fine. See docs/ir-and-pokewalker.md §7 Phase 0. */
#define ESP_LINK_MAX_PAYLOAD     128u
#define ESP_LINK_FRAME_OVERHEAD  5u   /* sync0 sync1 cmd len crc */
#define ESP_LINK_MAX_FRAME       (ESP_LINK_FRAME_OVERHEAD + ESP_LINK_MAX_PAYLOAD)

/* Host (RP2350) -> ESP32 commands */
#define ESP_LINK_CMD_PING               0x01u
#define ESP_LINK_CMD_GET_INFO           0x02u
#define ESP_LINK_CMD_REBOOT_TO_DOWNLOAD 0x03u
#define ESP_LINK_CMD_GET_SPI_STATS      0x04u  /* debug: high-speed SPI counters */
#define ESP_LINK_CMD_TEST_EVENT         0x05u  /* pulse the ESP->RP2350 event line (GPIO0 doorbell) */
#define ESP_LINK_CMD_GET_HEAP           0x06u  /* free heap + BT state (Phase 0 RAM gate) */
/* ---- Phase 1: Bluetooth control (all low-rate, over this UART link) ---- */
#define ESP_LINK_CMD_BT_INQUIRY         0x08u  /* payload[0]: 1=start scan, 0=stop */
#define ESP_LINK_CMD_BT_LIST_FOUND      0x09u  /* -> 1 byte: count of rendering devices found */
#define ESP_LINK_CMD_BT_GET_FOUND       0x0Au  /* payload[0]=index -> esp_link_bt_dev_t   */
#define ESP_LINK_CMD_BT_CONNECT         0x0Bu  /* payload: mac[6] -> ACK (async result via STATUS) */
#define ESP_LINK_CMD_BT_DISCONNECT      0x0Cu  /* -> ACK */
#define ESP_LINK_CMD_BT_FORGET          0x0Du  /* payload: mac[6] (remove bond) -> ACK/NACK */
#define ESP_LINK_CMD_BT_GET_STATUS      0x0Eu  /* -> esp_link_bt_status_t */
/* ---- IR: infrared TRANSMIT over the board's IR LED (ESP GPIO32) ----------
 * Transmit only. The board's receiver is a TSOP demodulator that physically
 * cannot decode IrDA SIR (or anything unmodulated) -- see
 * docs/ir-and-pokewalker.md §0. These carry the Pokéwalker probe (§7 Phase 1).
 * Deliberately on THIS low-rate UART link, not the SPI fat pipe, so BT audio
 * keeps the fat pipe and the two features can be live at once (§1). */
#define ESP_LINK_CMD_IR_ENABLE          0x10u  /* payload: esp_link_ir_cfg_t   */
#define ESP_LINK_CMD_IR_TX_BYTES        0x11u  /* payload: raw bytes to emit   */
#define ESP_LINK_CMD_IR_GET_STATS       0x12u  /* -> esp_link_ir_stats_t       */

/* ESP32 -> Host responses: request cmd OR'd with 0x80 */
#define ESP_LINK_RESP_FLAG   0x80u
#define ESP_LINK_RESP_PONG   (ESP_LINK_CMD_PING               | ESP_LINK_RESP_FLAG) /* 0x81 */
#define ESP_LINK_RESP_INFO   (ESP_LINK_CMD_GET_INFO           | ESP_LINK_RESP_FLAG) /* 0x82 */
#define ESP_LINK_RESP_ACK    (ESP_LINK_CMD_REBOOT_TO_DOWNLOAD | ESP_LINK_RESP_FLAG) /* 0x83 */
#define ESP_LINK_RESP_SPI_STATS (ESP_LINK_CMD_GET_SPI_STATS   | ESP_LINK_RESP_FLAG) /* 0x84 */
#define ESP_LINK_RESP_TEST_EVENT (ESP_LINK_CMD_TEST_EVENT     | ESP_LINK_RESP_FLAG) /* 0x85 */
#define ESP_LINK_RESP_HEAP   (ESP_LINK_CMD_GET_HEAP           | ESP_LINK_RESP_FLAG) /* 0x86 */
#define ESP_LINK_RESP_BT_INQUIRY    (ESP_LINK_CMD_BT_INQUIRY    | ESP_LINK_RESP_FLAG) /* 0x88 */
#define ESP_LINK_RESP_BT_LIST_FOUND (ESP_LINK_CMD_BT_LIST_FOUND | ESP_LINK_RESP_FLAG) /* 0x89 */
#define ESP_LINK_RESP_BT_GET_FOUND  (ESP_LINK_CMD_BT_GET_FOUND  | ESP_LINK_RESP_FLAG) /* 0x8A */
#define ESP_LINK_RESP_BT_CONNECT    (ESP_LINK_CMD_BT_CONNECT    | ESP_LINK_RESP_FLAG) /* 0x8B */
#define ESP_LINK_RESP_BT_DISCONNECT (ESP_LINK_CMD_BT_DISCONNECT | ESP_LINK_RESP_FLAG) /* 0x8C */
#define ESP_LINK_RESP_BT_FORGET     (ESP_LINK_CMD_BT_FORGET     | ESP_LINK_RESP_FLAG) /* 0x8D */
#define ESP_LINK_RESP_BT_GET_STATUS (ESP_LINK_CMD_BT_GET_STATUS | ESP_LINK_RESP_FLAG) /* 0x8E */
#define ESP_LINK_RESP_IR_ENABLE     (ESP_LINK_CMD_IR_ENABLE     | ESP_LINK_RESP_FLAG) /* 0x90 */
#define ESP_LINK_RESP_IR_TX_BYTES   (ESP_LINK_CMD_IR_TX_BYTES   | ESP_LINK_RESP_FLAG) /* 0x91 */
#define ESP_LINK_RESP_IR_GET_STATS  (ESP_LINK_CMD_IR_GET_STATS  | ESP_LINK_RESP_FLAG) /* 0x92 */
#define ESP_LINK_RESP_NACK   0xFFu

/* ---- Bluetooth link types (Phase 1) ---------------------------------------
 * Coarse BT state, shared by both chips (GET_HEAP.bt_state and BT_GET_STATUS).
 * Kept small + ordered so the RP2350 can gate UI on `>= CONNECTED` etc. */
enum {
    ESP_LINK_BT_OFF         = 0,  /* not compiled in / not started            */
    ESP_LINK_BT_READY       = 1,  /* controller+bluedroid up, idle            */
    ESP_LINK_BT_DISCOVERING = 2,  /* inquiry scan running                     */
    ESP_LINK_BT_CONNECTING  = 3,  /* A2DP connect in progress                 */
    ESP_LINK_BT_CONNECTED   = 4,  /* A2DP link up, media not started          */
    ESP_LINK_BT_STREAMING   = 5,  /* media started (audio flowing)            */
};

/* Truncated device name carried in link payloads (full BT names can be 248B;
 * we only need enough to show the user). Names are NOT null-terminated on the
 * wire — use name_len. */
#define ESP_LINK_BT_NAME_MAX 24u

/* One discovered / connected device. 32 bytes, fits one UART frame payload. */
typedef struct {
    uint8_t mac[6];
    int8_t  rssi;                          /* signed dBm, 0 if unknown         */
    uint8_t name_len;                      /* 0..ESP_LINK_BT_NAME_MAX          */
    char    name[ESP_LINK_BT_NAME_MAX];
} esp_link_bt_dev_t;

/* BT_GET_STATUS payload: current state + the connected/target peer. 32 bytes. */
typedef struct {
    uint8_t state;                         /* ESP_LINK_BT_*                    */
    uint8_t mac[6];                        /* peer, all-zero if none           */
    uint8_t name_len;
    char    name[ESP_LINK_BT_NAME_MAX];
} esp_link_bt_status_t;

/* GET_HEAP response payload (16 bytes, little-endian). The RAM feasibility gate:
 * the RP2350 reads this after asking the ESP to bring up the BT stack, to see
 * how much internal heap survives the A2DP source alongside the SPI slave. */
typedef struct {
    uint32_t free_internal;      /* current free internal (DMA-capable) heap    */
    uint32_t min_free_internal;  /* low-water mark of the above since boot       */
    uint32_t largest_block;      /* largest allocatable internal block           */
    uint8_t  bt_state;           /* ESP_LINK_BT_* (0=off..5=streaming)           */
    uint8_t  reserved[3];
} esp_link_heap_payload_t;

/* GET_SPI_STATS response payload (fixed 20 bytes, little-endian). Lets the
 * RP2350 see what the ESP's high-speed SPI slave actually observed, since the
 * ESP console (UART0) is the protocol link and cannot print. */
/* Stage flags in .flags, so a zero-traffic result still tells us how far the
 * slave bring-up got (init failure vs no signal on the wire). */
#define ESP_LINK_SPI_F_START_REACHED 0x01u  /* esp_link_spi_start() entered      */
#define ESP_LINK_SPI_F_INIT_OK       0x02u  /* spi_slave_initialize() == ESP_OK  */
#define ESP_LINK_SPI_F_ISR_OK        0x04u  /* CS interrupt handler installed    */
#define ESP_LINK_SPI_F_TASK_LOOPED   0x08u  /* slave task reached its wait loop  */

typedef struct {
    uint32_t xfers;        /* FULL-length transactions accepted as real       */
    uint32_t cs_falls;     /* CS falling edges seen by the CS ISR (selects)   */
    uint32_t cs_rises;     /* CS rising  edges seen by the CS ISR (deselects) */
    int32_t  init_err;     /* esp_err_t from spi_slave_initialize (0 = ESP_OK)*/
    uint8_t  flags;        /* ESP_LINK_SPI_F_* bring-up stage bitmask         */
    uint8_t  last_rx_cmd;  /* cmd byte of last RX'd frame, 0xFE if frame bad  */
    uint8_t  last_rx_len;  /* len byte of last RX'd frame                     */
    uint8_t  last_rx[6];   /* first 6 raw MOSI bytes of the last transaction  */
    uint32_t raw_xfers;    /* ALL spi_slave_transmit completions (incl. junk) */
    uint16_t last_trans_len; /* bits actually clocked in the last transaction */
    uint16_t reserved;
} esp_link_spi_stats_payload_t;

/* ---- IR link types ---------------------------------------------------------
 * IR_ENABLE payload (8 bytes, little-endian). Configures the ESP's UART2 in
 * hardware IrDA (SIR) mode on the IR LED pin.
 *
 * `invert` exists because the SIR line polarity is the one thing we cannot
 * verify without a scope, and getting it wrong is not a subtle failure: the
 * board's LED lights when its pin is HIGH, so an idle-high encoder would sit
 * the LED on at 35 mA and blind the link. Making it a RUNTIME field means both
 * polarities can be tried without reflashing the ESP (which costs a version
 * bump on both sides -- see project_esp_link). Default 0.
 *
 * `baud` is a field rather than a constant purely so the Pokéwalker's 115200
 * can be varied during bring-up if the walker turns out to be fussy. */
typedef struct {
    uint8_t  on;        /* 1 = configure + park the LED low, 0 = release      */
    uint8_t  invert;    /* 1 = invert TX at the GPIO matrix (see above)       */
    uint16_t reserved;
    uint32_t baud;      /* 0 => ESP_LINK_IR_SIR_BAUD                          */
} esp_link_ir_cfg_t;

/* The Pokéwalker's physical layer: IrDA SIR, 115200 8N1 (Dmitry Grinberg /
 * mamba2410). Every byte on the wire is additionally XOR'd with 0xAA, but that
 * is a PROTOCOL concern and is applied by the RP2350 before handing bytes here,
 * not by the ESP -- the ESP stays a dumb modem. */
#define ESP_LINK_IR_SIR_BAUD 115200u

/* IR_GET_STATS response payload (16 bytes, little-endian). The ESP console is
 * off (UART0 is this link), so the ESP is otherwise blind -- same reasoning as
 * the SPI stats block above. */
typedef struct {
    uint32_t bytes_tx;    /* total bytes handed to the SIR encoder            */
    uint32_t packets_tx;  /* total IR_TX_BYTES commands actually transmitted  */
    int32_t  last_err;    /* esp_err_t of the last configure/write (0 == OK)  */
    uint8_t  enabled;     /* 1 if the IR UART is currently configured         */
    uint8_t  invert;      /* polarity actually in force                       */
    uint8_t  tx_gpio;     /* pin the SIR encoder is routed to (sanity check)  */
    uint8_t  reserved;
} esp_link_ir_stats_t;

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

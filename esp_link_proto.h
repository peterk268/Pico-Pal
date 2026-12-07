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
/* ---- SD bus lease: hand the shared spi0 bus to the ESP as MASTER ----------
 * Cart dumping (and later a WiFi file drop) wants the ESP writing to the SD
 * card directly instead of every byte round-tripping through the RP2350. The
 * RP2350 stays the lease MANAGER because it is the only side that can reach
 * the IO-expander where every chip select lives. See docs/esp-sd-handover.md. */
#define ESP_LINK_CMD_SD_TAKE            0x13u  /* payload: esp_link_sd_take_t  */
#define ESP_LINK_CMD_SD_GIVE            0x14u  /* -> int32 esp_err_t           */
#define ESP_LINK_CMD_SD_STATUS          0x15u  /* -> esp_link_sd_status_t      */
#define ESP_LINK_CMD_SD_SELFTEST        0x16u  /* payload: esp_link_sd_selftest_req_t */

/* Second half of the split give: bring the ESP's SPI SLAVE back up.
 *
 * SD_GIVE drops the master and leaves the slave parked; it does NOT restore
 * the fat pipe. That separation exists because spi_slave_initialize() drives
 * the MISO pad, and the SD card drives that same net push-pull for as long as
 * its chip select is asserted -- which it still is when the give is ACKed.
 * Resuming inside the give therefore put two outputs on one wire for a few
 * microseconds every session. The RP2350 now deasserts the card and re-attaches
 * its own pads BETWEEN the two commands, so the pad is free before the ESP ever
 * drives it. Send it after every lease, successful or not.
 * (docs/esp-sd-handover.md 6.1) */
#define ESP_LINK_CMD_SPI_RESUME         0x1Au  /* -> int32 esp_err_t           */

/* ---- WiFi file transfer (docs/wifi-file-transfer.md) ---- */
#define ESP_LINK_CMD_XFER_WIFI_START    0x17u  /* payload: esp_link_xfer_wifi_t */
#define ESP_LINK_CMD_XFER_WIFI_STOP     0x18u  /* -> int32 esp_err_t            */
#define ESP_LINK_CMD_XFER_STATUS        0x19u  /* -> esp_link_xfer_status_t     */

/* ---- Cartridge dumper / accessory port (docs/cart-dumping.md) -------------
 * The ESP drives a real DMG/CGB cartridge through shift registers and writes
 * the dump to the SD card ITSELF, over the lease above -- cart dumping is the
 * reason that lease exists. The RP2350 orchestrates and renders progress; it
 * never sees the ROM bytes.
 *
 * On this low-rate link and not the fat pipe, for the same reason IR is: the
 * payloads are all tiny (a header, a status block), the bulk never crosses the
 * link at all, and keeping it here leaves the fat pipe free. */
#define ESP_LINK_CMD_CART_POWER         0x1Bu  /* payload: esp_link_cart_power_t   */
#define ESP_LINK_CMD_CART_SELFTEST      0x1Cu  /* -> esp_link_cart_selftest_t      */
#define ESP_LINK_CMD_CART_PROBE         0x1Du  /* -> esp_link_cart_info_t          */
#define ESP_LINK_CMD_CART_DUMP_START    0x1Eu  /* payload: esp_link_cart_dump_t    */
#define ESP_LINK_CMD_CART_STATUS        0x1Fu  /* -> esp_link_cart_status_t        */
#define ESP_LINK_CMD_CART_ABORT         0x20u  /* -> int32 esp_err_t               */
#define ESP_LINK_CMD_CART_RESTORE       0x21u  /* payload: esp_link_cart_dump_t    */
#define ESP_LINK_CMD_CART_PEEK          0x22u  /* payload: esp_link_cart_peek_t    */
#define ESP_LINK_CMD_CART_POKE          0x23u  /* payload: esp_link_cart_poke_t    */
#define ESP_LINK_CMD_CART_FLASH_START   0x24u  /* payload: esp_link_cart_dump_t    */
#define ESP_LINK_CMD_CART_GBA_PROBE     0x25u  /* -> esp_link_cart_gba_info_t (fw 1.61+) */

/* ---- Bluetooth keyboard: Classic HID host (fw 1.63+, docs/notes-app.md §9) --
 * A second Bluetooth role beside the A2DP source. The keyboard is put in BOOT
 * protocol, so every key report is the standard 8 bytes (modifiers, reserved,
 * six key codes) -- the same bytes a USB boot keyboard sends, and the console
 * parses both with one parser (kb_hid.h).
 *
 * Finding one uses BT_INQUIRY with a second payload byte, ESP_LINK_BT_SCAN_*
 * (an ESP older than 1.63 ignores it and lists audio sinks). The reports are
 * queued on the ESP and drained by BT_KB_POLL; the event doorbell rings on
 * each one, so the console polls on the edge rather than on a timer. */
#define ESP_LINK_CMD_BT_KB_CONNECT      0x26u  /* payload: mac[6] -> ACK/NACK (result via BT_KB_POLL) */
#define ESP_LINK_CMD_BT_KB_DISCONNECT   0x27u  /* -> ACK */
#define ESP_LINK_CMD_BT_KB_POLL         0x28u  /* -> esp_link_bt_kb_poll_t + count x 8-byte reports */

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
#define ESP_LINK_RESP_SD_TAKE       (ESP_LINK_CMD_SD_TAKE       | ESP_LINK_RESP_FLAG) /* 0x93 */
#define ESP_LINK_RESP_SD_GIVE       (ESP_LINK_CMD_SD_GIVE       | ESP_LINK_RESP_FLAG) /* 0x94 */
#define ESP_LINK_RESP_SD_STATUS     (ESP_LINK_CMD_SD_STATUS     | ESP_LINK_RESP_FLAG) /* 0x95 */
#define ESP_LINK_RESP_SD_SELFTEST   (ESP_LINK_CMD_SD_SELFTEST   | ESP_LINK_RESP_FLAG) /* 0x96 */
#define ESP_LINK_RESP_XFER_WIFI_START (ESP_LINK_CMD_XFER_WIFI_START | ESP_LINK_RESP_FLAG) /* 0x97 */
#define ESP_LINK_RESP_XFER_WIFI_STOP  (ESP_LINK_CMD_XFER_WIFI_STOP  | ESP_LINK_RESP_FLAG) /* 0x98 */
#define ESP_LINK_RESP_XFER_STATUS     (ESP_LINK_CMD_XFER_STATUS     | ESP_LINK_RESP_FLAG) /* 0x99 */
#define ESP_LINK_RESP_SPI_RESUME    (ESP_LINK_CMD_SPI_RESUME    | ESP_LINK_RESP_FLAG) /* 0x9A */
#define ESP_LINK_RESP_CART_POWER    (ESP_LINK_CMD_CART_POWER    | ESP_LINK_RESP_FLAG) /* 0x9B */
#define ESP_LINK_RESP_CART_SELFTEST (ESP_LINK_CMD_CART_SELFTEST | ESP_LINK_RESP_FLAG) /* 0x9C */
#define ESP_LINK_RESP_CART_PROBE    (ESP_LINK_CMD_CART_PROBE    | ESP_LINK_RESP_FLAG) /* 0x9D */
#define ESP_LINK_RESP_CART_DUMP     (ESP_LINK_CMD_CART_DUMP_START | ESP_LINK_RESP_FLAG) /* 0x9E */
#define ESP_LINK_RESP_CART_STATUS   (ESP_LINK_CMD_CART_STATUS   | ESP_LINK_RESP_FLAG) /* 0x9F */
#define ESP_LINK_RESP_CART_ABORT    (ESP_LINK_CMD_CART_ABORT    | ESP_LINK_RESP_FLAG) /* 0xA0 */
#define ESP_LINK_RESP_CART_RESTORE  (ESP_LINK_CMD_CART_RESTORE  | ESP_LINK_RESP_FLAG) /* 0xA1 */
#define ESP_LINK_RESP_CART_PEEK     (ESP_LINK_CMD_CART_PEEK     | ESP_LINK_RESP_FLAG) /* 0xA2 */
#define ESP_LINK_RESP_CART_POKE     (ESP_LINK_CMD_CART_POKE     | ESP_LINK_RESP_FLAG) /* 0xA3 */
#define ESP_LINK_RESP_CART_FLASH    (ESP_LINK_CMD_CART_FLASH_START | ESP_LINK_RESP_FLAG) /* 0xA4 */
#define ESP_LINK_RESP_CART_GBA_PROBE (ESP_LINK_CMD_CART_GBA_PROBE | ESP_LINK_RESP_FLAG) /* 0xA5 */
#define ESP_LINK_RESP_BT_KB_CONNECT    (ESP_LINK_CMD_BT_KB_CONNECT    | ESP_LINK_RESP_FLAG) /* 0xA6 */
#define ESP_LINK_RESP_BT_KB_DISCONNECT (ESP_LINK_CMD_BT_KB_DISCONNECT | ESP_LINK_RESP_FLAG) /* 0xA7 */
#define ESP_LINK_RESP_BT_KB_POLL       (ESP_LINK_CMD_BT_KB_POLL       | ESP_LINK_RESP_FLAG) /* 0xA8 */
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

/* BT_INQUIRY payload[1]: what the scan lists. Absent = audio sinks. */
#define ESP_LINK_BT_SCAN_AUDIO     0u   /* rendering devices (headphones, speakers) */
#define ESP_LINK_BT_SCAN_KEYBOARD  1u   /* peripherals with the keyboard bit         */

/* Keyboard link state (BT_KB_POLL.state). Independent of the A2DP state above. */
enum {
    ESP_LINK_KB_OFF        = 0,  /* HID host not up (BT stack still starting)    */
    ESP_LINK_KB_IDLE       = 1,  /* up, no keyboard                              */
    ESP_LINK_KB_CONNECTING = 2,  /* paging / pairing / opening the HID channels  */
    ESP_LINK_KB_CONNECTED  = 3,  /* reports flowing                              */
};

#define ESP_LINK_KB_PASSKEY_NONE   0xFFFFFFFFu
#define ESP_LINK_KB_REPORT_LEN     8u    /* HID boot keyboard report             */
/* Reports one BT_KB_POLL answer carries; the ESP keeps the rest for the next. */
#define ESP_LINK_KB_POLL_MAX       14u

/* BT_KB_POLL answer header (8 bytes); `count` 8-byte reports follow it.
 * `passkey` is the six digits the keyboard asks to have typed during an SSP
 * "passkey entry" pairing (ESP_LINK_KB_PASSKEY_NONE when none is pending).
 * `more` = reports still queued after these: poll again straight away. */
typedef struct {
    uint8_t  state;              /* ESP_LINK_KB_*                                */
    uint8_t  count;              /* reports following this header               */
    uint8_t  more;               /* 1 = the queue still holds reports           */
    uint8_t  last_err;           /* esp_hidh_status_t of the last failed open   */
    uint32_t passkey;            /* ESP_LINK_KB_PASSKEY_NONE when none           */
} esp_link_bt_kb_poll_t;

_Static_assert(sizeof(esp_link_bt_kb_poll_t) + ESP_LINK_KB_POLL_MAX * ESP_LINK_KB_REPORT_LEN
                   <= ESP_LINK_MAX_PAYLOAD, "BT_KB_POLL must fit one frame");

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

/* ---- SD bus lease types ----------------------------------------------------
 * The lease is strictly master-driven and strictly one-owner-at-a-time: the
 * RP2350 flushes and UNMOUNTS its FatFs, Hi-Zs its SPI pads and ASSERTS the
 * card's chip select before it sends SD_TAKE, and does the reverse after
 * SD_GIVE. The ESP only ever touches the bus between those two commands.
 *
 * The card's real CS (IOX P10) is asserted ONCE at TAKE and held for the whole
 * session -- SD SPI mode allows CS to stay low across any number of commands,
 * and a card that has already entered SPI mode stays there until a power cycle,
 * even across CMD0. So the ESP re-initialises the card with CS pinned low and
 * never needs a per-operation round trip through the RP2350's I2C expander,
 * which is what would otherwise make this unusably slow. */

/* SD_TAKE payload (8 bytes, little-endian). `clock_hz` is a field rather than a
 * constant so the session clock can be tuned during bring-up without reflashing
 * the ESP (which costs a lockstep version bump on both sides -- see
 * project_esp_link); same reasoning as esp_link_ir_cfg_t.invert. */
typedef struct {
    uint8_t  mode;       /* ESP_LINK_SD_MODE_*                                */
    uint8_t  flags;      /* reserved for later phases                         */
    uint16_t reserved;
    uint32_t clock_hz;   /* post-init session clock; 0 => ESP default         */
} esp_link_sd_take_t;

/* TAKE modes. PROBE is the Phase-0 handover proof: initialise the card and read
 * sector 0 + the CID, nothing else. MOUNT (Phase 1+) additionally brings up a
 * filesystem on the ESP side. */
#define ESP_LINK_SD_MODE_PROBE  0u
#define ESP_LINK_SD_MODE_MOUNT  1u

/* Lease state, reported by SD_STATUS. */
enum {
    ESP_LINK_SD_ST_IDLE    = 0,  /* not leased; ESP is not touching the bus   */
    ESP_LINK_SD_ST_TAKEN   = 1,  /* SPI master up, card initialised           */
    ESP_LINK_SD_ST_MOUNTED = 2,  /* filesystem mounted on the ESP (phase 1+)  */
    ESP_LINK_SD_ST_ERROR   = 3,  /* take failed; the ESP has released the bus */
};

/* Card addressing/type as the ESP determined it from CMD8 + the OCR. */
#define ESP_LINK_SD_CARD_UNKNOWN 0u
#define ESP_LINK_SD_CARD_SDSC_V1 1u  /* byte-addressed, pre-2.0               */
#define ESP_LINK_SD_CARD_SDSC_V2 2u  /* byte-addressed, 2.0+                  */
#define ESP_LINK_SD_CARD_SDHC    3u  /* block-addressed (SDHC/SDXC)           */

/* How far the session got. A zero-traffic failure still says WHERE it stopped,
 * which is the whole debug window on a chip with no console (same trick as the
 * SPI stats flags above). */
#define ESP_LINK_SD_F_SLAVE_PARKED 0x01u  /* SPI slave torn down, bus free    */
#define ESP_LINK_SD_F_MASTER_OK    0x02u  /* SPI2 re-inited as master         */
#define ESP_LINK_SD_F_CMD0_OK      0x04u  /* card answered GO_IDLE (CS low!)  */
#define ESP_LINK_SD_F_CMD8_OK      0x08u  /* SEND_IF_COND echoed correctly    */
#define ESP_LINK_SD_F_ACMD41_OK    0x10u  /* card left idle (init complete)   */
#define ESP_LINK_SD_F_OCR_OK       0x20u  /* READ_OCR gave the CCS bit        */
#define ESP_LINK_SD_F_READ_OK      0x40u  /* sector 0 read back               */
#define ESP_LINK_SD_F_CID_OK       0x80u  /* CID read back                    */

/* SD-layer failures, reported in .last_err. Negative so they can share the
 * field with a positive esp_err_t from the SPI driver. */
#define ESP_LINK_SD_ERR_NO_CMD0     (-1)
#define ESP_LINK_SD_ERR_NO_ACMD41   (-2)
#define ESP_LINK_SD_ERR_NO_OCR      (-3)
#define ESP_LINK_SD_ERR_READ        (-4)
#define ESP_LINK_SD_ERR_NOT_TAKEN   (-5)
#define ESP_LINK_SD_ERR_NO_MEM      (-6)
#define ESP_LINK_SD_ERR_BAD_MODE    (-7)
#define ESP_LINK_SD_ERR_WRITE       (-8)   /* data response / busy timeout     */
#define ESP_LINK_SD_ERR_NO_CSD      (-9)   /* capacity unknown -- refuse to FS */
#define ESP_LINK_SD_ERR_MOUNT      (-10)   /* f_mount / VFS registration failed*/
#define ESP_LINK_SD_ERR_NOT_MOUNTED (-11)  /* op needs MOUNT mode              */

/* Second stage bitmask, in the status byte that used to be padding. Phase 1
 * ran out of room in `flags` (all eight bits are Phase-0 stages). */
#define ESP_LINK_SD_F2_CSD_OK      0x01u  /* capacity parsed from the CSD     */
#define ESP_LINK_SD_F2_FS_MOUNTED  0x02u  /* FatFs mounted on /sd             */
#define ESP_LINK_SD_F2_WROTE       0x04u  /* at least one block written       */

/* SD_STATUS response payload (68 bytes, little-endian). Grows only at the END,
 * and only in lockstep with ESP_LINK_FW_EXPECTED_MINOR -- the RP2350 rejects a
 * reply shorter than its own sizeof, so an ESP built before a field exists must
 * never be talking to a RP2350 built after it. */
typedef struct {
    uint8_t  state;            /* ESP_LINK_SD_ST_*                            */
    uint8_t  card_type;        /* ESP_LINK_SD_CARD_*                          */
    uint8_t  flags;            /* ESP_LINK_SD_F_* stage bitmask               */
    uint8_t  last_cmd;         /* last SD command index attempted             */
    int32_t  last_err;         /* ESP_LINK_SD_ERR_* or esp_err_t (0 == OK)    */
    uint32_t r1_history;       /* last 4 R1 response bytes, newest in [7:0]   */
    uint32_t sectors_read;
    uint32_t sectors_written;
    uint32_t bytes_done;       /* progress numerator   (phase 1+)             */
    uint32_t bytes_total;      /* progress denominator (phase 1+, 0 if n/a)   */
    uint32_t sector0_crc32;    /* CRC32 of the whole 512-byte sector 0        */
    uint8_t  last_token;       /* last byte seen while awaiting a data token  */
    uint8_t  flags2;           /* ESP_LINK_SD_F2_* (was padding)              */
    uint8_t  reserved[2];
    uint8_t  sector0_head[16]; /* its first 16 bytes, for eyeballing          */
    uint8_t  cid[16];          /* raw CID register                            */
    uint32_t sector_count;     /* card capacity in 512-byte sectors (CSD)     */
    uint32_t fs_total_kib;     /* filesystem size, MOUNT mode only (0 if n/a) */
    uint32_t fs_free_kib;
    /* The clock the session ACTUALLY ran at, after bus_up()'s clamp. Not the
     * value the RP2350 asked for: IDF caps a full-duplex device at a frequency
     * that needs no dummy cycles, which on these GPIO-matrix pins is 16 MHz, so
     * a faster request is silently lowered rather than refused. Without this
     * field there is no way to tell a clamp from a compliant ESP. */
    uint32_t actual_hz;
} esp_link_sd_status_t;

/* SD_SELFTEST (Phase 1 throughput + filesystem proof). The ESP writes a file of
 * `kib` KiB to ESP_LINK_SD_TEST_PATH inside a MOUNT-mode lease, reads it back,
 * and reports both timings plus the CRC32 of what it wrote. The RP2350 then
 * reclaims the bus and checks the same file from its own FatFs: matching size
 * and CRC prove the two filesystems agree on the bytes, which is the actual
 * deliverable -- the timings are just how the session clock gets tuned. */
typedef struct {
    uint32_t kib;        /* file size in KiB; 0 => ESP default             */
    uint32_t chunk_kib;  /* write chunk size in KiB; 0 => ESP default      */
} esp_link_sd_selftest_req_t;

typedef struct {
    int32_t  err;        /* 0 == OK, else ESP_LINK_SD_ERR_* / FRESULT      */
    uint32_t bytes;      /* bytes actually written                         */
    uint32_t write_ms;
    uint32_t read_ms;
    uint32_t crc32;      /* CRC32 of the file contents, as the ESP saw them*/
} esp_link_sd_selftest_t;

/* Written at the root so the RP2350 can find it with a fixed path, and named
 * so it is obvious what it is if a user ever sees it on their card. */
#define ESP_LINK_SD_TEST_PATH "esptest.bin"

/* ---- WiFi file transfer -----------------------------------------------------
 * The handheld has no keyboard, so it never joins a network -- it HOSTS one.
 * The ESP raises a WPA2 SoftAP whose credentials the RP2350 chooses and puts on
 * screen, and serves the leased card as a web file manager at 192.168.4.1.
 *
 * Credentials come from the RP2350 because it owns the screen that displays
 * them: deriving them anywhere else risks showing the user one password while
 * the AP uses another. */
/* Fixed by the IDF's default SoftAP netif, and printed on the device's own
 * screen, so both firmwares have to agree on it. */
#define ESP_LINK_AP_IP "192.168.4.1"

/* The same page by name (fw 1.62+, esp_link_names.c): mDNS answers
 * "<this>.local", plain DNS answers "<this>" and "<this>.local". Lower case,
 * one DNS label. The screen shows http://<this>.local with the IP under it as
 * the fallback for a client that resolves neither. */
#define ESP_LINK_AP_HOSTNAME "picopal"

typedef struct {
    char    ssid[33];    /* NUL-terminated, 1..32 chars                       */
    char    pass[33];    /* NUL-terminated, 8..63 chars (WPA2's own limit)    */
    uint8_t channel;     /* 1..13; 0 => ESP default                          */
    uint8_t reserved[3];
} esp_link_xfer_wifi_t;

/* XFER_STATUS: everything the session screen and the result screen need. Byte
 * counters are in KiB so a long session cannot overflow 32 bits (4 TiB of
 * headroom), which also keeps the struct free of 64-bit alignment surprises
 * across the two compilers. */
typedef struct {
    uint8_t  ap_up;
    uint8_t  http_up;
    uint8_t  stations;     /* clients currently associated to the AP         */
    uint8_t  fs_mounted;
    uint32_t files_up;
    uint32_t files_down;
    uint32_t kib_up;
    uint32_t kib_down;
    uint32_t requests;
    uint32_t errors;
    uint32_t free_heap;    /* the RAM gate: WiFi + BT are tight together     */
} esp_link_xfer_status_t;

/* CRC-32 (IEEE 802.3, reflected, poly 0xEDB88320) -- the sector-0 fingerprint
 * both chips compute independently so the RP2350 can prove the ESP read the
 * same bytes it did. Bitwise on purpose: one 512-byte sector is 4096 iterations,
 * far too cheap to justify a 1 KB table in either firmware. */
static inline uint32_t esp_link_crc32(const uint8_t *data, size_t len)
{
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (int b = 0; b < 8; ++b) {
            crc = (crc & 1u) ? ((crc >> 1) ^ 0xEDB88320u) : (crc >> 1);
        }
    }
    return crc ^ 0xFFFFFFFFu;
}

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
    /* esp_reset_reason() of the CURRENT boot. The ESP has no console, so a
     * spontaneous reset used to be invisible from this side -- it looked like a
     * dead link, or (worse) like a live one whose state had silently gone
     * virgin. ESP_RST_POWERON here after a lease attempt means the chip
     * restarted underneath us. Fits the byte that was already reserved, so the
     * 12-byte payload is unchanged and the size gate is untouched. */
    uint8_t reset_reason;
    uint8_t mac[6];        /* base MAC */
} esp_link_info_payload_t;

/* ---- Cartridge dumper types (docs/cart-dumping.md) -------------------------
 * Rail/mux state. Before v6 there are only three reachable states, because
 * MODE_SELECT drives BOTH the TPS2116 rail select and the data-bus mux select --
 * one pin, two jobs, welded together in hardware (cart-dumping.md §3). So there
 * is no "cart at 3.3 V" and no "powered but isolated"; asking for one is a bug,
 * not a configuration.
 *
 * The real v6 board splits the rail onto its own pin (RAIL_SELECT,
 * ESP_LINK_CART_PWRF_RAIL_SPLIT), which adds the fourth: 3.3 V with the data
 * pins on the shift registers, the GBA cartridge bus (cart-dumping.md §7.6). An
 * ESP or a board without the split refuses it with ERR_WRONG_MODE. */
#define ESP_LINK_CART_PWR_OFF       0u  /* TPS2116 shutdown, mux disabled      */
#define ESP_LINK_CART_PWR_ACCESSORY 1u  /* 3.3 V, D0-D7 -> RP2350 SPI + I2C    */
#define ESP_LINK_CART_PWR_CART      2u  /* 5.0 V, D0-D7 -> shift registers     */
#define ESP_LINK_CART_PWR_GBA       3u  /* 3.3 V, D0-D7 -> shift registers (fw 1.61+, rail split only) */

/* CART_POWER payload (8 bytes, little-endian). `clock_hz` tunes the shift
 * register SPI clock at RUNTIME on purpose: this bus is bodge-wired for its
 * first life, and finding its ceiling must not cost a lockstep firmware version
 * bump on both chips (same reasoning as esp_link_sd_take_t.clock_hz). 0 => the
 * ESP default. Ignored for PWR_OFF. */
/* CART_POWER flags (fw 1.57+; an older ESP ignores the byte, so the accessory
 * simply stays disabled on one). ACC_EN is the accessory enable, whichever pin
 * carries it: D0 (pin 22) high before v6, nACC_EN (pin 30) LOW on v6. */
#define ESP_LINK_CART_PWRF_ACC_EN   0x01u  /* ACCESSORY mode: enable accessory   */
/* fw 1.58+: the board has the PR1 inverter rework, so MODE_SELECT LOW (not
 * high) parks the TPS2116 in shutdown. A board constant (board_rev.h
 * BOARD_CART_PR1_INVERTED), sent on EVERY CART_POWER. */
#define ESP_LINK_CART_PWRF_PR1_INV  0x02u
/* fw 1.59+: the board has the BQ25616J OTG boost on ESP GPIO4, so the cart's
 * nRD is on GPIO5 instead (docs/usb-c-otg.md). fw 1.60+ also raises the boost
 * for CART mode and drops it on the way back to OFF. A board constant
 * (board_rev.h BOARD_HAS_OTG), sent on EVERY CART_POWER. The ESP drives neither
 * pin until the first one arrives. Was ESP_LINK_CART_PWRF_NRD_GPIO5; same bit,
 * so a 1.59 ESP still places nRD from it (it just never boosts). */
#define ESP_LINK_CART_PWRF_OTG      0x04u
/* fw 1.61+: the real v6 board. RAIL_SELECT (ESP GPIO13, through the PR1
 * inverter) picks the rail and MODE_SELECT only steers the mux; ADD_OE (GPIO15)
 * gates the address drivers; CART_EN moved to GPIO12; nCS_SRAM2 (GPIO32,
 * through U4D) drives cart pin 30, which is also the accessory enable (active
 * low); DATA_OE (GPIO27) enables U6; pin 22 is ACC_GPIO (bidirectional) on
 * GPIO22, shared with LATCH_OUT; the fat-pipe CS moved to GPIO38. A board constant
 * (board_rev.h BOARD_CART_RAIL_SPLIT), sent on EVERY CART_POWER.
 *
 * Unlike PR1_INV and OTG this one is ALSO compiled into the ESP image
 * (the ESP build reads board_rev.h too), because the fat-pipe CS is claimed at boot,
 * before any CART_POWER can say which board this is. The ESP refuses every
 * CART_POWER whose flag disagrees with its build (ERR_BOARD) and drives none of
 * the moved pins until one agrees. */
#define ESP_LINK_CART_PWRF_RAIL_SPLIT 0x08u

typedef struct {
    uint8_t  mode;       /* ESP_LINK_CART_PWR_*                               */
    uint8_t  flags;      /* ESP_LINK_CART_PWRF_*                              */
    /* Bus cycle shaping, microseconds, 0 => the ESP default. Runtime for the
     * same reason clock_hz is: these two numbers are most of the dump time
     * (they are paid once per BYTE), and finding how low a given cartridge
     * tolerates them is a bench exercise, not a firmware release. */
    uint8_t  settle_us;  /* address latched -> strobe asserted                */
    uint8_t  access_us;  /* strobe asserted -> data latched                   */
    uint32_t clock_hz;
} esp_link_cart_power_t;

/* Decoded memory-bank controller, from header byte 0x0147. Kept as our own
 * small enum rather than the raw byte so the dump logic switches on the FAMILY
 * (which decides the banking sequence) and not on 30-odd type codes. */
#define ESP_LINK_CART_MBC_NONE    0u
#define ESP_LINK_CART_MBC_MBC1    1u
#define ESP_LINK_CART_MBC_MBC2    2u
#define ESP_LINK_CART_MBC_MBC3    3u
#define ESP_LINK_CART_MBC_MBC5    5u
/* fw 1.56+. The save is a 93LC56/66 serial EEPROM behind the 0xAx8x register,
 * not RAM on the bus; an older ESP reports these carts as UNKNOWN. */
#define ESP_LINK_CART_MBC_MBC7    7u
#define ESP_LINK_CART_MBC_UNKNOWN 0xFFu  /* MBC6, TAMA5, HuC*, cameras...      */

/* CART_PROBE response (40 bytes; 36 before the flash fields were appended).
 * Everything the UI needs to draw a confirm screen, plus both checksums so
 * "did this read correctly" is answerable before committing to a multi-minute
 * dump.
 *
 * `logo_ok` IS the cart-detect: there is no detect pin on this connector, so
 * presence is "the 48 bytes at 0x0104 are the Nintendo logo". That one test
 * also proves the address bus, nRD, the mux B path and the 5 V translation --
 * see cart-dumping.md §9.2 step C. */
typedef struct {
    uint8_t  logo_ok;          /* 1 = Nintendo logo matched at 0x0104         */
    uint8_t  cgb_flag;         /* header 0x0143 (0x80/0xC0 => write .gbc)     */
    uint8_t  cart_type;        /* header 0x0147, raw                          */
    uint8_t  mbc;              /* ESP_LINK_CART_MBC_*                         */
    uint8_t  rom_size_code;    /* header 0x0148                               */
    uint8_t  ram_size_code;    /* header 0x0149                               */
    uint8_t  hdr_checksum;     /* header 0x014D as read                       */
    uint8_t  hdr_checksum_calc;/* recomputed; equal => the header read clean   */
    uint32_t rom_bytes;        /* decoded from rom_size_code                  */
    uint32_t ram_bytes;        /* decoded; MBC2's 512 nibbles and MBC7's
                                * EEPROM (256, or 512 on Command Master)
                                * special-cased                               */
    uint16_t global_checksum;  /* header 0x014E-0x014F, byte-swapped to LE    */
    uint8_t  title_len;
    uint8_t  has_rtc;          /* MBC3+TIMER: the save carries an RTC block    */
    char     title[16];        /* NOT null-terminated; use title_len          */
    /* --- appended after the original 36-byte response. An ESP that predates
     * these fields answers 36 bytes and the console zeroes them, which reads as
     * is_flash = FL_UNKNOWN. Anything added here must keep that property: grow
     * the tail, never reorder the head. --- */
    uint8_t  is_flash;         /* ESP_LINK_CART_FL_*                          */
    uint8_t  flash_mfr;        /* JEDEC manufacturer, valid iff is_flash==YES  */
    uint8_t  flash_dev;        /* JEDEC device id, same condition             */
    uint8_t  reserved0;        /* pads the struct to 40; keeps the wire size
                                * equal to sizeof() on both sides            */
    /* --- fw 1.50+. Header 0x013F-0x0142 RAW: on a CGB-era cart the 4-char
     * product code ("BXTJ" = Pocket Monsters Crystal, Japan) that `title`
     * deliberately stops short of; on an older cart, the tail of its 16-byte
     * title or padding. The ESP does not judge which -- the console only
     * trusts it when it names a release in its serial table (cart_name_db.h)
     * with the same ROM size. All zero from an older ESP. --- */
    char     code[4];
    uint8_t  dest;             /* ESP_LINK_CART_DEST_*: header 0x014A, for the
                                * console's title match (MARIOLAND2 is "6 Golden
                                * Coins" overseas, "6-tsu no Kinka" in Japan) */
    uint8_t  reserved1[3];     /* pads to 48 */
} esp_link_cart_info_t;

/* CART_GBA_PROBE response (28 bytes, fw 1.61+). Requires PWR_GBA. The first
 * 0xC0 bytes of a GBA cartridge, read with the GBA protocol at 3.3 V
 * (cart-dumping.md §7.6, accessory-port.md §3.3.1 step 1).
 *
 * `hdr_ok` IS the GBA cart-detect, as logo_ok is for a GB cart: the fixed 0x96
 * at 0xB2, the header complement at 0xBD (which the GBA BIOS itself refuses to
 * boot without) and the first eight logo bytes, all three. An empty slot reads
 * open bus, and a GB cartridge reads nothing at all (its ROM stays deselected,
 * A15 floats high), so neither passes by accident. */
typedef struct {
    uint8_t  hdr_ok;           /* 1 = all three checks below passed           */
    uint8_t  fixed_96;         /* 0xB2 as read (must be 0x96)                 */
    uint8_t  complement;       /* 0xBD as read                                */
    uint8_t  complement_calc;  /* recomputed over 0xA0-0xBC                   */
    char     title[12];        /* 0xA0, NOT null-terminated, NUL padded       */
    char     code[4];          /* 0xAC game code, e.g. "BPEE"                 */
    char     maker[2];         /* 0xB0                                        */
    uint8_t  version;          /* 0xBC                                        */
    uint8_t  logo_ok;          /* first 8 bytes at 0x04 matched               */
    uint32_t first_word;       /* bytes 0x00-0x03 raw: a diagnosis aid -- the
                                * ARM branch over the header on a good read,
                                * all-ones or an address pattern on open bus */
} esp_link_cart_gba_info_t;

/* 0 is "nobody said" -- an ESP older than 1.50 -- so it cannot also mean Japan,
 * which is what the header's own 0x00 means. */
#define ESP_LINK_CART_DEST_UNKNOWN   0u
#define ESP_LINK_CART_DEST_JAPAN     1u   /* header 0x014A == 0x00 */
#define ESP_LINK_CART_DEST_OVERSEAS  2u   /* header 0x014A == 0x01 */

/* Mask ROM or NOR flash, from the JEDEC autoselect probe the flasher already
 * uses (esp_link_cart.c flash_probe). This is the ONLY real-vs-reproduction
 * test available before a dump: a mask ROM cannot answer an unlock sequence,
 * a repro's flash can. The post-dump verdict (No-Intro CRC32 + global checksum)
 * is more thorough but costs the whole dump first.
 *
 * UNKNOWN is not a third cartridge type — it means nobody asked, which is what
 * an empty slot, a failed header read or an older ESP all produce. */
#define ESP_LINK_CART_FL_UNKNOWN  0u
#define ESP_LINK_CART_FL_NO       1u   /* silent: mask ROM => genuine cart     */
#define ESP_LINK_CART_FL_YES      2u   /* answered: flash => reproduction      */

/* What a DUMP_START / RESTORE acts on. Bitmask so "dump both" is one command
 * and one progress bar. */
#define ESP_LINK_CART_WHAT_ROM 0x01u
#define ESP_LINK_CART_WHAT_SAV 0x02u

/* An MBC3+TIMER cartridge's save is the cart RAM followed by a 48-byte real
 * time clock block, in the layout every desktop emulator agrees on: ten 32-bit
 * little-endian registers (sec/min/hour/days-low/days-high, then the same five
 * as latched) and a 64-bit unix timestamp. Dumping without it produces a save
 * that plays but whose in-game clock restarts.
 *
 * READ ONLY. A dump appends it; a restore ignores it (fw 1.56+). Writing the
 * MBC3/MBC30 clock needs PHI on cart pin 2, which this board does not drive,
 * so the console's clock is the game's clock -- see cart_app.h, OUR RTC IS THE
 * CLOCK. */
#define ESP_LINK_CART_RTC_BYTES 48u

/* Longest destination name the console may hand down. Header titles are 16
 * bytes, but this also carries a looked-up release name, which is longer. */
#define ESP_LINK_CART_NAME_MAX 48u

typedef struct {
    uint8_t  what;       /* ESP_LINK_CART_WHAT_* bitmask                      */
    uint8_t  flags;      /* reserved                                          */
    uint16_t reserved;
    /* Unix time, for the timestamp field of an MBC3 RTC block. The ESP has no
     * clock of its own and no network in this mode; the RP2350 owns the
     * MCP7940N, so the time comes down with the request. 0 => write zero,
     * which emulators read as "no elapsed-time correction". */
    uint32_t unix_time;
    /* Destination base name, NUL-terminated, WITHOUT extension or directory.
     * Empty => the ESP falls back to deriving one from the header title.
     *
     * The console sends this because the console is the side that OWNS the
     * naming rule: it derives a ROM's save folder from the ROM's FILENAME, so
     * whoever picks the name has to be the one that knows that rule. Having the
     * ESP re-implement the sanitiser is what let the two drift apart once
     * already (see the collision-suffix bug in docs/cart-dumping.md 8.2).
     *
     * UTF-8, and it may legitimately contain non-ASCII (a release name with an
     * accent). Both FatFs ends are configured for UTF-8 filenames -- FF_LFN_
     * UNICODE 2 on the RP2350, CONFIG_FATFS_API_ENCODING_UTF_8 on the ESP -- so
     * the bytes survive the round trip. The SAVE FOLDER is still the sanitised
     * ASCII form of this, because that is what the console will look for. */
    char     name[ESP_LINK_CART_NAME_MAX];
} esp_link_cart_dump_t;

/* Dump-task state, reported by CART_STATUS. */
enum {
    ESP_LINK_CART_ST_IDLE    = 0,
    ESP_LINK_CART_ST_RUNNING = 1,
    ESP_LINK_CART_ST_DONE    = 2,
    ESP_LINK_CART_ST_ERROR   = 3,
    ESP_LINK_CART_ST_ABORTED = 4,
};

/* How far a session got, in the same spirit as the SPI and SD stage flags: on a
 * chip with no console, a failure has to say WHERE it stopped or it says
 * nothing at all. */
#define ESP_LINK_CART_F_POWERED   0x01u  /* rail up, mux enabled              */
#define ESP_LINK_CART_F_PROBED    0x02u  /* header read, logo matched         */
#define ESP_LINK_CART_F_FILE_OPEN 0x04u  /* destination opened on the SD      */
#define ESP_LINK_CART_F_ROM_DONE  0x08u  /* ROM written and closed            */
#define ESP_LINK_CART_F_SAV_DONE  0x10u  /* save written and closed           */
/* SRAM is NOT write-enabled (see §5.2!). An INVARIANT, not an event: it is set
 * whenever the save is locked, including when it was never unlocked in the
 * first place (a probe, or the A/B/C bring-up ladder). Reporting it only after
 * an actual disable write made "never needed locking" and "left unlocked" look
 * identical on the one status line a human reads before touching the slot. */
#define ESP_LINK_CART_F_SRAM_OFF  0x20u
/* Flash-a-ROM-onto-the-cart phases (CART_FLASH_START). Deliberately new STAGE
 * FLAGS rather than new status fields: esp_link_cart_status_t is a fixed-size
 * wire struct, so growing it is a protocol break that costs a lockstep firmware
 * bump on both chips, while spare flag bits are free (docs/cart-flashing.md §5).
 *
 * They also matter more than usual here, because this is the one job where
 * stopping half way leaves the cartridge WORSE than when it started: ERASED
 * without FLASHED means the game is gone and the new one never landed. */
#define ESP_LINK_CART_F_ERASED    0x40u  /* target sectors erased to 0xFF     */
#define ESP_LINK_CART_F_VERIFIED  0x80u  /* read back and CRC32 matched       */

/* CART_STATUS response (44 bytes since fw 1.49). Polled ~4x/second during a
 * dump. The console accepts any reply AT LEAST its own size. */
typedef struct {
    uint8_t  state;            /* ESP_LINK_CART_ST_*                          */
    uint8_t  what;             /* what the running/last job covered           */
    uint8_t  stage_flags;      /* ESP_LINK_CART_F_*                           */
    uint8_t  power_mode;       /* ESP_LINK_CART_PWR_* currently in force      */
    uint32_t done;             /* bytes written so far                        */
    uint32_t total;            /* bytes expected, 0 if not yet known          */
    int32_t  last_err;         /* 0 = OK, else esp_err_t or ESP_LINK_CART_ERR_*/
    uint16_t checksum_calc;    /* running global checksum of the ROM read     */
    /* ROM dump only (fw 1.44+, was `reserved`, a 1.43 ESP reports 0): ms the
     * cartridge reader spent WAITING for the card writer. ~0 = the dump is
     * bound by the cartridge bus; large = by the SD card. Capped at 65535. */
    uint16_t wr_stall_ms;
    /* CRC32 (IEEE, the one No-Intro publishes) of the ROM bytes read so far.
     * Final once state is DONE, and it is how the console puts a NAME to the
     * cartridge: 36% of releases share a header with another release, so the
     * header cannot tell Rev 0 from Rev 1 and this is the only thing that can.
     * A match against the table also proves the dump is byte-identical to the
     * canonical release -- much stronger than the header's own checksum. */
    uint32_t crc32;
    /* ROM dump only (fw 1.47+): where the cartridge reader's time went, in ms,
     * so the next speed-up is picked from a measurement. Each capped at 65535.
     *   rd_xfer_ms  -- inside the per-byte SPI transfers (the clock floor)
     *   rd_other_ms -- the rest of cart_read_block(): latches, strobes, loop
     *   sum_ms      -- global checksum + CRC32 over each block. Since fw 1.48
 *                  this runs on the card WRITER's core, off the reader's
 *                  critical path, so it no longer adds to `job`
     *   yield_ms    -- the once-per-bank vTaskDelay for the idle task
     * Bank switching and the status publish are what is left of `job`. */
    uint16_t rd_xfer_ms;
    uint16_t rd_other_ms;
    uint16_t sum_ms;
    uint16_t yield_ms;
    /* The shift-register bus as the last cart power-up left it (fw 1.49+).
     * Power-up walks the clock up from 10 MHz, reading the Nintendo logo at
     * each step, and settles one step BELOW the fastest that read cleanly
     * (esp_link_cart.c bus_tune). The rest is a microbenchmark of that bus, to
     * tell a transfer's clocks apart from its fixed cost:
     *   clk_khz    -- the clock actually in use (driver's own figure)
     *   tune_pass  -- bit k set: 80 MHz / (8 - k) read the logo cleanly, i.e.
     *                 bit0 10, bit1 11.43, bit2 13.33, bit3 16, bit4 20 MHz
     *   tune_flags -- ESP_LINK_CART_TUNE_*
     *   xfer8_ns / xfer32_ns -- one 8- / 32-bit transfer, start to done.
     *                 (xfer32 - xfer8) / 24 is the real bit time; xfer8 minus
     *                 8 bit times is the fixed per-transfer cost
     *   reg_ns     -- one read of an SPI register (the done-poll's unit) */
    uint16_t clk_khz;
    uint8_t  tune_pass;
    uint8_t  tune_flags;
    uint16_t xfer8_ns;
    uint16_t xfer32_ns;
    uint16_t reg_ns;
    /* Accessory-port pin levels, sampled when the status is built (fw 1.57+,
     * was `reserved2`, so a 1.56 ESP answers 0 -- i.e. ACC_PIN_VALID clear).
     * Raw logic levels, NOT asserted-ness: ACC_nINT reads 1 when idle. The
     * one exception is ACC_PIN_EN, which means "accessory enabled" whichever
     * pin and polarity the board uses (v6: pin 30 LOW). */
    uint16_t acc_pins;
} esp_link_cart_status_t;

#define ESP_LINK_CART_ACC_PIN_EN     0x0001u  /* accessory ENABLED, as driven:   */
                                               /* pin 22 high, v6 pin 30 low    */
#define ESP_LINK_CART_ACC_PIN_nINT   0x0002u  /* ACC_nINT level (D1, pin 23)     */
/* Named before the schematic settled; the schematic (and the docs) call pin 2
 * ACC_ID1 and pin 31 ACC_ID0, so the strap code "ID1 ID0" reads IN0 then IN1. */
#define ESP_LINK_CART_ACC_PIN_IN0    0x0004u  /* ACC_ID1 level (pin 2)           */
#define ESP_LINK_CART_ACC_PIN_IN1    0x0008u  /* ACC_ID0 level (pin 31)          */
#define ESP_LINK_CART_ACC_PIN_GPIO   0x0010u  /* ACC_GPIO level (pin 22): v6, in */
                                               /* ACCESSORY mode only, else 0   */
#define ESP_LINK_CART_ACC_PIN_VALID  0x8000u  /* the ESP sampled these at all    */

#define ESP_LINK_CART_TUNE_RAN       0x01u  /* the ladder ran (max clock > 10 MHz) */
#define ESP_LINK_CART_TUNE_NONE      0x02u  /* nothing read the logo: 10 MHz fallback */
#define ESP_LINK_CART_TUNE_HALFCLK   0x04u  /* MISO sampled half a clock late (forced) */
#define ESP_LINK_CART_TUNE_CS_HOLD   0x08u  /* the peripheral's cs_hold phase is on    */

/* CART_SELFTEST response (16 bytes).
 *
 * The self-test writes patterns through the data-OUT register (U6) and reads
 * them back through the data-IN register (U5) -- they share the SHIFT_D0..D7
 * net, so this closes the loop with NO CARTRIDGE INSERTED. Run it in ACCESSORY
 * mode: the mux then routes the connector's data pins to the RP2350 side, so
 * U6's outputs never reach the cart edge at all (cart-dumping.md §9.2 step B).
 * A pass proves SPI, the shared clock, both latch strobes and both data
 * registers in one command. */
typedef struct {
    uint32_t patterns;         /* patterns attempted                          */
    uint32_t mismatches;       /* patterns that read back wrong               */
    uint8_t  first_bad_wrote;  /* first failing pattern: what we drove         */
    uint8_t  first_bad_read;   /* ...and what came back. XOR = stuck bits      */
    uint8_t  power_mode;       /* mode it actually ran in (must be ACCESSORY)  */
    uint8_t  reserved;
    int32_t  last_err;
} esp_link_cart_selftest_t;

/* CART_PEEK request. `len` is capped at ESP_LINK_CART_PEEK_MAX. flags bit0
 * asserts CS_SRAM for the access (i.e. read cartridge SRAM at 0xA000 rather
 * than ROM), which is the only bit of cycle shaping the debug window needs. */
#define ESP_LINK_CART_PEEK_MAX  64u
#define ESP_LINK_CART_ACC_SRAM  0x01u  /* assert CS_SRAM during the access    */

typedef struct {
    uint16_t addr;
    uint8_t  len;
    uint8_t  flags;      /* ESP_LINK_CART_ACC_*                               */
} esp_link_cart_peek_t;

/* CART_POKE request: same header, then `len` bytes.
 *
 * This is a DEBUG tool for interrogating memory bank controllers by hand, not a
 * flasher -- there is no command here that writes ROM. It is also the sharpest
 * edge in the command set: a poke into 0x0000-0x1FFF enables cartridge SRAM,
 * and a rail that drops while SRAM is enabled is how real save files die
 * (cart-dumping.md §5.2). */
typedef struct {
    uint16_t addr;
    uint8_t  len;
    uint8_t  flags;      /* ESP_LINK_CART_ACC_*                               */
    /* uint8_t data[len] follows */
} esp_link_cart_poke_t;

/* Cart-layer failures, in .last_err. Negative so they share the field with a
 * positive esp_err_t, matching the SD layer's convention. */
#define ESP_LINK_CART_ERR_NOT_POWERED  (-1)  /* command needs the rail up      */
#define ESP_LINK_CART_ERR_WRONG_MODE   (-2)  /* e.g. cart op in accessory mode */
#define ESP_LINK_CART_ERR_NO_CART      (-3)  /* Nintendo logo did not match    */
#define ESP_LINK_CART_ERR_BAD_HEADER   (-4)  /* header checksum mismatch       */
#define ESP_LINK_CART_ERR_UNSUP_MBC    (-5)  /* MBC6, TAMA5, camera...         */
#define ESP_LINK_CART_ERR_NO_SD        (-6)  /* not inside a MOUNTed SD lease  */
#define ESP_LINK_CART_ERR_FILE         (-7)  /* open/write/close failed        */
#define ESP_LINK_CART_ERR_BUSY         (-8)  /* a dump is already running      */
#define ESP_LINK_CART_ERR_NO_SAVE      (-9)  /* restore: no .sav on the card   */
#define ESP_LINK_CART_ERR_VERIFY      (-10)  /* write-back read-back mismatch  */
#define ESP_LINK_CART_ERR_ABORTED     (-11)
#define ESP_LINK_CART_ERR_NO_FLASH    (-12)  /* no JEDEC answer: not writable  */
#define ESP_LINK_CART_ERR_ERASE       (-13)  /* sector erase did not complete  */
#define ESP_LINK_CART_ERR_PROGRAM     (-14)  /* a byte never settled           */
#define ESP_LINK_CART_ERR_TOO_BIG     (-15)  /* ROM exceeds flash or the MBC   */
#define ESP_LINK_CART_ERR_BOARD       (-16)  /* PWRF_* disagree with the ESP build (fw 1.61+) */
/* CONSOLE-side only, never sent by the ESP: on a rail-split board the probe
 * ladder (esp_link_cart_identify) did not clear the slot for 5 V, so the
 * console never sent the CART_POWER. esp_link_cart_slot_last() says why. */
#define ESP_LINK_CART_ERR_NOT_GB      (-17)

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

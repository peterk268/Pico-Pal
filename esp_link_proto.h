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

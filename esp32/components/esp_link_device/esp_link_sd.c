/*
 * esp_link_sd.c - ESP32 side of the SD bus lease. See esp_link_sd.h for the
 * contract and docs/esp-sd-handover.md for the whole design.
 *
 * A deliberately small, hand-rolled SD-over-SPI layer rather than the IDF's
 * sdspi host: Phase 0 is proving the HANDOVER (can we clock the card at all
 * with its chip select pinned low by the other chip?), and a raw driver has no
 * opinions about chip selects, bus locks or card power to fight us on. A
 * filesystem, and the choice of whether to move to sdspi + esp_vfs_fat for it,
 * is Phase 1's problem.
 *
 * Every transaction here is FULL DUPLEX with an explicit all-0xFF transmit
 * buffer, because an SD card requires MOSI held high while it drives data back
 * -- a tx_buffer of NULL would not guarantee that. Full duplex also keeps the
 * IDF master driver off its dummy-bit path, which it cannot combine with
 * full-duplex transfers; that costs some clock headroom we do not need here.
 */

#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/spi_master.h"
#include "esp_heap_caps.h"
#include "esp_log.h"

#include "esp_link_sd.h"
#include "esp_link_sd_fat.h"  /* MOUNT mode: FatFs over this block layer */
#include "esp_link_spi.h"     /* ESP_SPI_SLAVE_*_GPIO, park/resume */

static const char *TAG = "esp_link_sd";

/* SD command indices used here. */
#define SD_CMD_GO_IDLE       0
#define SD_CMD_SEND_IF_COND  8
#define SD_CMD_SEND_CSD      9
#define SD_CMD_SEND_CID     10
#define SD_CMD_STOP_TRANS   12
#define SD_CMD_SET_BLOCKLEN 16
#define SD_CMD_READ_BLOCK   17
#define SD_CMD_READ_MULTI   18
#define SD_CMD_WRITE_BLOCK  24
#define SD_CMD_WRITE_MULTI  25
#define SD_CMD_APP          55
#define SD_CMD_READ_OCR     58
#define SD_ACMD_SEND_OP_COND 41
#define SD_ACMD_SET_WR_ERASE 23

#define SD_BLOCK_LEN   512u
#define SD_DATA_TOKEN  0xFEu
/* Multi-block WRITES use a different start token, and the stream is terminated
 * by a stop-tran token instead of a command -- CMD12 stops a multi-block READ
 * only. Getting these two mixed up leaves the card streaming into the void. */
#define SD_WRITE_MULTI_TOKEN 0xFCu
#define SD_STOP_TRAN_TOKEN   0xFDu

/* The data-response byte after every written block: xxx0sss1, where sss==010
 * means accepted. Anything else is a CRC or write error and the stream is dead. */
#define SD_DATA_RESP_MASK   0x1Fu
#define SD_DATA_RESP_ACCEPT 0x05u

/* Busy waits. A card may take a long time to commit a write -- the spec allows
 * up to 250 ms for a single block and 500 ms after a multi-block stream, and a
 * card doing internal wear levelling can sit at the top of that. */
#define SD_WRITE_BUSY_MS 600

/* One command transaction: a lead-in idle byte, 6 command bytes, then a
 * response window. R1 arrives within 8 bytes (Ncr) on any sane card; the window
 * is longer so that the four trailing bytes of an R3/R7 are always inside the
 * same transaction, whatever the latency.
 *
 * SD_CMD_LEAD is NOT decoration. A card needs 8 clocks of separation to finish
 * an operation and realign to a byte boundary before the next command, and
 * without it CMD10 -- the only command in this flow that directly follows a
 * data block -- came back as 0x3F on hardware: two zero bits then six ones,
 * i.e. the tail of the card's last output sampled off the byte boundary. Every
 * other command happened to be preceded by a previous command's trailing idle
 * bytes and so worked by luck. Leading every command with an idle byte makes
 * that separation unconditional instead of incidental. */
#define SD_CMD_LEAD     1u
#define SD_CMD_BYTES    6u
/* Ncr, the command-to-response gap, is at most 8 byte times per the spec. Poll
 * a little past that before declaring the card mute. */
#define SD_NCR_MAX     16u

/* DMA scratch, sized for the largest single transfer (a 512-byte block plus its
 * two CRC bytes). Allocated for the length of a session only. */
#define SD_SCRATCH_LEN (SD_BLOCK_LEN + 32u)

static uint8_t *s_tx;
static uint8_t *s_rx;
static spi_device_handle_t s_dev;      /* session clock                        */
static spi_device_handle_t s_dev_slow; /* <=400 kHz, card initialisation only  */
static bool s_bus_up;

static esp_link_sd_status_t s_st;

/* Card capacity in 512-byte sectors, from the CSD. FatFs asks for this via
 * GET_SECTOR_COUNT and will happily format or corrupt past the end of a card it
 * is told is bigger than it is, so a failed CSD read must fail the session
 * rather than fall back to a guess. */
static uint32_t s_sectors;

void esp_link_sd_get_status(esp_link_sd_status_t *out)
{
    *out = s_st;
}

uint32_t esp_link_sd_sector_count(void)
{
    return s_sectors;
}

bool esp_link_sd_leased(void)
{
    return s_st.state == ESP_LINK_SD_ST_TAKEN ||
           s_st.state == ESP_LINK_SD_ST_MOUNTED;
}

/* ------------------------------------------------------------ SPI plumbing */

static esp_err_t sd_txrx(spi_device_handle_t dev, size_t n)
{
    spi_transaction_t t = {0};
    t.length    = n * 8;
    t.tx_buffer = s_tx;
    t.rx_buffer = s_rx;
    return spi_device_polling_transmit(dev, &t);
}

/* Clock `n` idle bytes (MOSI high) and leave what came back in s_rx. */
static esp_err_t sd_clock_idle(spi_device_handle_t dev, size_t n)
{
    memset(s_tx, 0xFF, n);
    return sd_txrx(dev, n);
}

/* CRC7 (poly 0x09) over the command frame, shifted into its wire position with
 * the end bit set. Computed rather than hardcoded: only CMD0 and CMD8 are
 * checked by the card, but getting those two constants wrong is a silent
 * bring-up failure and the routine is ten lines. */
static uint8_t sd_crc7(const uint8_t *d, int n)
{
    uint8_t crc = 0;
    for (int i = 0; i < n; ++i) {
        uint8_t b = d[i];
        for (int j = 0; j < 8; ++j) {
            crc <<= 1;
            if ((b ^ crc) & 0x80u) crc ^= 0x09u;
            b <<= 1;
        }
    }
    return (uint8_t)((crc << 1) | 1u);
}

/* Send one command and return its R1 byte (0xFF == no answer). `trail`, if
 * given, receives the four bytes after R1 (the payload of an R3 or R7).
 *
 * R1 is polled ONE BYTE AT A TIME and this stops the instant it arrives. It is
 * tempting to clock a fixed response window and scan it, but that OVER-CLOCKS:
 * a register read (CMD10/CMD9) can present its 0xFE data token within a few
 * byte times of R1, and a trailing window swallows that token, leaving the
 * caller's data-phase read to poll a card that has already started streaming.
 * That is exactly what happened on hardware -- the sector read (CMD17) survived
 * only because a real block read has flash latency far longer than the window,
 * while the CID read did not. Clock precisely what is needed and no more. */
static uint8_t sd_cmd(spi_device_handle_t dev, uint8_t cmd, uint32_t arg,
                      uint8_t *trail)
{
    s_st.last_cmd = cmd;

    /* s_tx[0] stays 0xFF: the lead-in idle byte (see SD_CMD_LEAD). */
    memset(s_tx, 0xFF, SD_CMD_LEAD + SD_CMD_BYTES);
    uint8_t *f = &s_tx[SD_CMD_LEAD];
    f[0] = (uint8_t)(0x40u | (cmd & 0x3Fu));
    f[1] = (uint8_t)(arg >> 24);
    f[2] = (uint8_t)(arg >> 16);
    f[3] = (uint8_t)(arg >> 8);
    f[4] = (uint8_t)arg;
    f[5] = sd_crc7(f, 5);

    if (sd_txrx(dev, SD_CMD_LEAD + SD_CMD_BYTES) != ESP_OK) {
        s_st.r1_history = (s_st.r1_history << 8) | 0xFFu;
        return 0xFF;
    }

    for (unsigned i = 0; i < SD_NCR_MAX; ++i) {
        if (sd_clock_idle(dev, 1) != ESP_OK) break;
        if (!(s_rx[0] & 0x80u)) {
            uint8_t r1 = s_rx[0];
            if (trail) {
                if (sd_clock_idle(dev, 4) == ESP_OK) {
                    memcpy(trail, s_rx, 4);
                } else {
                    memset(trail, 0xFF, 4);
                }
            }
            s_st.r1_history = (s_st.r1_history << 8) | r1;
            return r1;
        }
    }
    s_st.r1_history = (s_st.r1_history << 8) | 0xFFu;
    return 0xFF;
}

/* CMD55-prefixed application command. */
static uint8_t sd_acmd(spi_device_handle_t dev, uint8_t acmd, uint32_t arg)
{
    (void)sd_cmd(dev, SD_CMD_APP, 0, NULL);
    return sd_cmd(dev, acmd, arg, NULL);
}

/* Wait for a data token and read `len` bytes plus the two CRC bytes after it. */
static int32_t sd_read_data(spi_device_handle_t dev, uint8_t *dst, size_t len)
{
    for (int tries = 0; tries < 4000; ++tries) {
        if (sd_clock_idle(dev, 1) != ESP_OK) return ESP_LINK_SD_ERR_READ;
        /* Record what we are seeing: with no console on this chip, "the data
         * phase failed" is useless without the byte that caused it. */
        s_st.last_token = s_rx[0];
        if (s_rx[0] == SD_DATA_TOKEN) {
            /* len data bytes + the 2-byte CRC, then 8 more clocks so the card
             * can finish the transfer and return to the command state. The
             * lead-in byte of the next command would also supply these, but a
             * data block is not always followed by a command (multi-block reads
             * in Phase 1 are not), so the read owns its own end-of-transfer. */
            if (sd_clock_idle(dev, len + 2) != ESP_OK) return ESP_LINK_SD_ERR_READ;
            memcpy(dst, s_rx, len);
            (void)sd_clock_idle(dev, 1);
            return 0;
        }
        /* Anything other than idle-high before the token is an error token. */
        if (s_rx[0] != 0xFF) return ESP_LINK_SD_ERR_READ;
    }
    return ESP_LINK_SD_ERR_READ;
}

/* Clock until the card stops holding MISO low (it signals busy that way after a
 * write or an internal commit). Best-effort. */
static bool sd_wait_not_busy(spi_device_handle_t dev, int timeout_ms)
{
    for (int i = 0; i < timeout_ms * 10; ++i) {
        if (sd_clock_idle(dev, 1) != ESP_OK) return false;
        if (s_rx[0] == 0xFF) return true;
        if ((i % 100) == 99) vTaskDelay(1);
    }
    return false;
}

/* ------------------------------------------------------------- bus lifetime */

static esp_err_t bus_up(uint32_t session_hz)
{
    spi_bus_config_t bus = {
        .mosi_io_num     = ESP_SPI_SLAVE_MOSI_GPIO,
        .miso_io_num     = ESP_SPI_SLAVE_MISO_GPIO,
        .sclk_io_num     = ESP_SPI_SLAVE_SCK_GPIO,
        .quadwp_io_num   = -1,
        .quadhd_io_num   = -1,
        .max_transfer_sz = SD_SCRATCH_LEN,
    };
    esp_err_t err = spi_bus_initialize(ESP_SPI_SLAVE_HOST, &bus, SPI_DMA_CH_AUTO);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "spi_bus_initialize: %s", esp_err_to_name(err));
        return err;
    }
    s_bus_up = true;

    /* spics_io_num = -1: the card's real chip select is on the RP2350's I2C
     * IO-expander and is already asserted for the whole session. Nothing on this
     * chip may drive it. */
    spi_device_interface_config_t dev = {
        .clock_speed_hz = ESP_LINK_SD_INIT_HZ,
        .mode           = 0,
        .spics_io_num   = -1,
        .queue_size     = 1,
        .input_delay_ns = 25,   /* MOSI/MISO are GPIO-matrix routed, not IOMUX */
    };
    err = spi_bus_add_device(ESP_SPI_SLAVE_HOST, &dev, &s_dev_slow);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "add_device(slow): %s", esp_err_to_name(err));
        return err;
    }

    /* CLAMP -- do not remove, and do not "fix" it by raising the request.
     *
     * Every transfer on this bus is FULL DUPLEX on purpose (SD needs MOSI held
     * high while reading). IDF refuses a full-duplex device whose clock is fast
     * enough to require dummy cycles, and on the classic ESP32 that ceiling
     * comes from the pin routing: SCK (14) is the HSPI IOMUX pin but MOSI (25)
     * and MISO (26) are not, so the bus is GPIO-matrix routed and pays
     * GPIO_MATRIX_DELAY_NS (25) on top of our input_delay_ns (25).
     * spi_hal_cal_timing() then works out delay_apb_n = 4 APB clocks, and needs
     * 80 MHz / clk > 4 -- i.e. anything at or above 20 MHz needs a dummy cycle
     * and is rejected. 16 MHz (80/5) is the fastest legal rate here.
     *
     * Asking for 20 MHz did NOT come back as a clean error on hardware
     * (2026-09-01): the chip panicked and rebooted mid-take, which reached this
     * side only as an unexplained SD_TAKE timeout. So the range check happens
     * HERE, before IDF ever sees the value -- an over-fast request now costs
     * speed instead of the whole session. */
    const int limit = spi_get_freq_limit(true /* GPIO-matrix routed */,
                                         dev.input_delay_ns);
    uint32_t hz = session_hz;
    if (limit > 0 && hz > (uint32_t)limit) {
        ESP_LOGW(TAG, "clamping %u Hz -> %d Hz (full-duplex limit)",
                 (unsigned)hz, limit);
        hz = (uint32_t)limit;
    }
    s_st.actual_hz = hz;

    dev.clock_speed_hz = (int)hz;
    err = spi_bus_add_device(ESP_SPI_SLAVE_HOST, &dev, &s_dev);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "add_device(fast): %s", esp_err_to_name(err));
        return err;
    }
    return ESP_OK;
}

static void bus_down(void)
{
    if (s_dev)      { spi_bus_remove_device(s_dev);      s_dev = NULL; }
    if (s_dev_slow) { spi_bus_remove_device(s_dev_slow); s_dev_slow = NULL; }
    if (s_bus_up)   { spi_bus_free(ESP_SPI_SLAVE_HOST);  s_bus_up = false; }
}

static void scratch_free(void)
{
    if (s_tx) { heap_caps_free(s_tx); s_tx = NULL; }
    if (s_rx) { heap_caps_free(s_rx); s_rx = NULL; }
}

/* Release everything and hand the peripheral back to the SPI slave. */
/* Drop the SD master and free its scratch. Deliberately does NOT resume the SPI
 * slave: that is the RP2350's SPI_RESUME command, sent once it has deasserted
 * the card, because resuming here would drive MISO against a card that is still
 * selected. See esp_link_spi_resume() and docs/esp-sd-handover.md 6.1. */
static void session_teardown(void)
{
    bus_down();
    scratch_free();
}

/* ------------------------------------------------------------- card bring-up */

/* Initialise the card with its chip select already held low by the RP2350. The
 * usual "74 clocks with CS HIGH" preamble is a POWER-UP requirement, and this
 * card powered up long ago -- the RP2350 cannot boot without it (sd_boot_gate).
 * A card that has entered SPI mode stays in SPI mode until it loses power, even
 * across CMD0, so this is legal. That is the whole premise of the lease. */
static int32_t card_init(void)
{
    /* Idle clocks to let the card resynchronise on a byte boundary. */
    if (sd_clock_idle(s_dev_slow, 10) != ESP_OK) {
        return ESP_LINK_SD_ERR_NO_CMD0;
    }

    /* CMD0: back to idle. R1 == 0x01 means "idle, ready for init". */
    uint8_t r1 = 0xFF;
    for (int tries = 0; tries < 16; ++tries) {
        r1 = sd_cmd(s_dev_slow, SD_CMD_GO_IDLE, 0, NULL);
        if (r1 == 0x01) break;
        vTaskDelay(pdMS_TO_TICKS(2));
    }
    if (r1 != 0x01) {
        return ESP_LINK_SD_ERR_NO_CMD0;
    }
    s_st.flags |= ESP_LINK_SD_F_CMD0_OK;

    /* CMD8: 2.7-3.6V, check pattern 0xAA. An illegal-command bit means a v1
     * card, which is fine -- it just changes the ACMD41 argument. */
    bool v2 = false;
    uint8_t trail[4];
    r1 = sd_cmd(s_dev_slow, SD_CMD_SEND_IF_COND, 0x000001AAu, trail);
    if (r1 == 0x01 && trail[3] == 0xAA) {
        v2 = true;
        s_st.flags |= ESP_LINK_SD_F_CMD8_OK;
    }

    /* ACMD41 until the card leaves idle. HCS bit only means anything on v2. */
    const uint32_t op_arg = v2 ? 0x40000000u : 0u;
    bool ready = false;
    for (int ms = 0; ms < 1500; ms += 10) {
        if (sd_acmd(s_dev_slow, SD_ACMD_SEND_OP_COND, op_arg) == 0x00) {
            ready = true;
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (!ready) {
        return ESP_LINK_SD_ERR_NO_ACMD41;
    }
    s_st.flags |= ESP_LINK_SD_F_ACMD41_OK;

    /* CMD58: the OCR's CCS bit distinguishes block- from byte-addressing. */
    s_st.card_type = v2 ? ESP_LINK_SD_CARD_SDSC_V2 : ESP_LINK_SD_CARD_SDSC_V1;
    if (v2) {
        if (sd_cmd(s_dev_slow, SD_CMD_READ_OCR, 0, trail) != 0x00) {
            return ESP_LINK_SD_ERR_NO_OCR;
        }
        s_st.flags |= ESP_LINK_SD_F_OCR_OK;
        if (trail[0] & 0x40u) {
            s_st.card_type = ESP_LINK_SD_CARD_SDHC;
        }
    }

    /* Byte-addressed cards need their block length pinned to 512. */
    if (s_st.card_type != ESP_LINK_SD_CARD_SDHC) {
        (void)sd_cmd(s_dev_slow, SD_CMD_SET_BLOCKLEN, SD_BLOCK_LEN, NULL);
    }
    return 0;
}

/* SDHC/SDXC address in blocks; everything older addresses in bytes. */
static inline uint32_t card_addr(uint32_t lba)
{
    return (s_st.card_type == ESP_LINK_SD_CARD_SDHC) ? lba : (lba * SD_BLOCK_LEN);
}

/* Read one 512-byte sector at the session clock. */
static int32_t card_read_sector(uint32_t lba, uint8_t *dst)
{
    if (sd_cmd(s_dev, SD_CMD_READ_BLOCK, card_addr(lba), NULL) != 0x00) {
        return ESP_LINK_SD_ERR_READ;
    }
    int32_t err = sd_read_data(s_dev, dst, SD_BLOCK_LEN);
    if (err == 0) {
        s_st.sectors_read++;
    }
    return err;
}

/* The card's capacity, from the CSD. FatFs needs it for GET_SECTOR_COUNT, and
 * a wrong answer is not a cosmetic problem -- an over-reported size lets the
 * filesystem address sectors that do not exist. So a CSD that will not read or
 * parse fails the session instead of falling back to an assumption. */
static int32_t card_read_csd(void)
{
    uint8_t csd[16];
    if (sd_cmd(s_dev, SD_CMD_SEND_CSD, 0, NULL) != 0x00) {
        return ESP_LINK_SD_ERR_NO_CSD;
    }
    if (sd_read_data(s_dev, csd, sizeof(csd)) != 0) {
        return ESP_LINK_SD_ERR_NO_CSD;
    }

    /* Byte i of the register holds bits (127-8i) down to (120-8i). */
    if ((csd[0] >> 6) == 1) {
        /* CSD v2 (SDHC/SDXC): C_SIZE is bits 69:48, capacity = (C_SIZE+1)*512KB. */
        const uint32_t c_size = ((uint32_t)(csd[7] & 0x3Fu) << 16) |
                                ((uint32_t)csd[8] << 8) | csd[9];
        s_sectors = (c_size + 1u) * 1024u;
    } else {
        /* CSD v1: (C_SIZE+1) * 2^(C_SIZE_MULT+2) blocks of 2^READ_BL_LEN bytes. */
        const uint32_t read_bl_len = csd[5] & 0x0Fu;
        const uint32_t c_size = ((uint32_t)(csd[6] & 0x03u) << 10) |
                                ((uint32_t)csd[7] << 2) | (uint32_t)(csd[8] >> 6);
        const uint32_t c_mult = ((uint32_t)(csd[9] & 0x03u) << 1) |
                                (uint32_t)(csd[10] >> 7);
        const uint64_t bytes = (uint64_t)(c_size + 1u) << (c_mult + 2u + read_bl_len);
        s_sectors = (uint32_t)(bytes / SD_BLOCK_LEN);
    }

    if (s_sectors == 0) {
        return ESP_LINK_SD_ERR_NO_CSD;
    }
    s_st.flags2 |= ESP_LINK_SD_F2_CSD_OK;
    return 0;
}

/* Send one data block and collect its data-response byte.
 *
 * The response is POLLED rather than read at a fixed offset after the CRC:
 * the spec puts it "immediately" after the block, but cards differ on whether
 * that means the very next byte, and a misread response looks exactly like a
 * write error. Its shape is unmistakable (bit 0 set, bit 4 clear), so scan for
 * it instead of counting bytes -- the same lesson as the R1 polling above. */
static int32_t sd_write_data(spi_device_handle_t dev, uint8_t token,
                             const uint8_t *src)
{
    s_tx[0] = token;
    memcpy(&s_tx[1], src, SD_BLOCK_LEN);
    /* Two dummy CRC bytes: CRC is off in SPI mode for everything but CMD0/CMD8,
     * but the card still clocks the field in and would misframe without it. */
    s_tx[SD_BLOCK_LEN + 1] = 0xFFu;
    s_tx[SD_BLOCK_LEN + 2] = 0xFFu;
    if (sd_txrx(dev, SD_BLOCK_LEN + 3) != ESP_OK) {
        return ESP_LINK_SD_ERR_WRITE;
    }

    for (int i = 0; i < 8; ++i) {
        if (sd_clock_idle(dev, 1) != ESP_OK) return ESP_LINK_SD_ERR_WRITE;
        if ((s_rx[0] & 0x11u) == 0x01u) {
            s_st.last_token = s_rx[0];
            if ((s_rx[0] & SD_DATA_RESP_MASK) != SD_DATA_RESP_ACCEPT) {
                return ESP_LINK_SD_ERR_WRITE;
            }
            /* The card pulls MISO low while it commits. Nothing else may be
             * clocked at it until it lets go. */
            if (!sd_wait_not_busy(dev, SD_WRITE_BUSY_MS)) {
                return ESP_LINK_SD_ERR_WRITE;
            }
            return 0;
        }
    }
    s_st.last_token = s_rx[0];
    return ESP_LINK_SD_ERR_WRITE;
}

/* End a CMD25 stream. A multi-block WRITE is terminated by a stop-tran TOKEN,
 * not by CMD12 -- CMD12 stops a multi-block read. The idle byte before the
 * token is the same byte-boundary separation SD_CMD_LEAD gives commands. */
static int32_t sd_stop_write(spi_device_handle_t dev)
{
    s_tx[0] = 0xFFu;
    s_tx[1] = SD_STOP_TRAN_TOKEN;
    s_tx[2] = 0xFFu;
    if (sd_txrx(dev, 3) != ESP_OK) {
        return ESP_LINK_SD_ERR_WRITE;
    }
    if (!sd_wait_not_busy(dev, SD_WRITE_BUSY_MS)) {
        return ESP_LINK_SD_ERR_WRITE;
    }
    return 0;
}

/* ------------------------------------------------- block device (FatFs glue) */

int32_t esp_link_sd_read_sectors(uint32_t lba, uint8_t *dst, uint32_t count)
{
    if (!s_dev || count == 0) return ESP_LINK_SD_ERR_NOT_TAKEN;
    if (s_sectors && (lba + count) > s_sectors) return ESP_LINK_SD_ERR_READ;

    if (count == 1) {
        return card_read_sector(lba, dst);
    }

    if (sd_cmd(s_dev, SD_CMD_READ_MULTI, card_addr(lba), NULL) != 0x00) {
        return ESP_LINK_SD_ERR_READ;
    }
    int32_t rc = 0;
    for (uint32_t i = 0; i < count; ++i) {
        rc = sd_read_data(s_dev, dst + (size_t)i * SD_BLOCK_LEN, SD_BLOCK_LEN);
        if (rc != 0) break;
        s_st.sectors_read++;
    }
    /* CMD12 always goes out, even after a failed block: the card is streaming
     * and would keep doing so. Its R1 is deliberately not checked -- a card
     * answers CMD12 with a stuff byte first, and the busy wait is what actually
     * establishes that the stream is over. */
    (void)sd_cmd(s_dev, SD_CMD_STOP_TRANS, 0, NULL);
    if (!sd_wait_not_busy(s_dev, SD_WRITE_BUSY_MS)) {
        return ESP_LINK_SD_ERR_READ;
    }
    return rc;
}

int32_t esp_link_sd_write_sectors(uint32_t lba, const uint8_t *src, uint32_t count)
{
    if (!s_dev || count == 0) return ESP_LINK_SD_ERR_NOT_TAKEN;
    if (s_sectors && (lba + count) > s_sectors) return ESP_LINK_SD_ERR_WRITE;

    if (count == 1) {
        if (sd_cmd(s_dev, SD_CMD_WRITE_BLOCK, card_addr(lba), NULL) != 0x00) {
            return ESP_LINK_SD_ERR_WRITE;
        }
        int32_t rc = sd_write_data(s_dev, SD_DATA_TOKEN, src);
        if (rc == 0) s_st.sectors_written++;
        return rc;
    }

    /* ACMD23 tells the card how many blocks are coming so it can pre-erase
     * them. Purely an optimisation -- a card that rejects it still writes
     * correctly, just slower -- so its result is not checked. */
    (void)sd_acmd(s_dev, SD_ACMD_SET_WR_ERASE, count);

    if (sd_cmd(s_dev, SD_CMD_WRITE_MULTI, card_addr(lba), NULL) != 0x00) {
        return ESP_LINK_SD_ERR_WRITE;
    }
    int32_t rc = 0;
    for (uint32_t i = 0; i < count; ++i) {
        rc = sd_write_data(s_dev, SD_WRITE_MULTI_TOKEN,
                           src + (size_t)i * SD_BLOCK_LEN);
        if (rc != 0) break;
        s_st.sectors_written++;
    }
    /* Close the stream either way: a half-written multi-block left open is how
     * a card ends up busy forever with the RP2350 waiting to reclaim. */
    const int32_t stop_rc = sd_stop_write(s_dev);
    return (rc != 0) ? rc : stop_rc;
}

/* ------------------------------------------------------------------- public */

int32_t esp_link_sd_take(const esp_link_sd_take_t *cfg)
{
    if (cfg->mode != ESP_LINK_SD_MODE_PROBE &&
        cfg->mode != ESP_LINK_SD_MODE_MOUNT) {
        s_st.state    = ESP_LINK_SD_ST_ERROR;
        s_st.last_err = ESP_LINK_SD_ERR_BAD_MODE;
        return ESP_LINK_SD_ERR_BAD_MODE;
    }

    /* Fresh session: keep nothing but the counters the RP2350 may still read. */
    memset(&s_st, 0, sizeof(s_st));
    s_sectors  = 0;
    s_st.state = ESP_LINK_SD_ST_ERROR;   /* until we get all the way through */

    s_tx = heap_caps_malloc(SD_SCRATCH_LEN, MALLOC_CAP_DMA);
    s_rx = heap_caps_malloc(SD_SCRATCH_LEN, MALLOC_CAP_DMA);
    if (!s_tx || !s_rx) {
        scratch_free();
        s_st.last_err = ESP_LINK_SD_ERR_NO_MEM;
        return ESP_LINK_SD_ERR_NO_MEM;
    }

    int32_t perr = esp_link_spi_park();
    if (perr != 0) {
        scratch_free();
        s_st.last_err = perr;
        return perr;
    }
    s_st.flags |= ESP_LINK_SD_F_SLAVE_PARKED;

    const uint32_t hz = cfg->clock_hz ? cfg->clock_hz : ESP_LINK_SD_DEFAULT_HZ;
    esp_err_t err = bus_up(hz);
    if (err != ESP_OK) {
        session_teardown();
        s_st.last_err = (int32_t)err;
        return (int32_t)err;
    }
    s_st.flags |= ESP_LINK_SD_F_MASTER_OK;

    int32_t rc = card_init();
    if (rc != 0) {
        session_teardown();
        s_st.last_err = rc;
        return rc;
    }

    /* Capacity, before anything can write: FatFs decides what is addressable
     * from this number. */
    rc = card_read_csd();
    if (rc != 0) {
        session_teardown();
        s_st.last_err = rc;
        return rc;
    }
    s_st.sector_count = s_sectors;

    /* The handover fingerprint, taken in BOTH modes: sector 0 (which the RP2350
     * compares against its own read to prove we clocked the same card) and the
     * CID (which proves a real card answered, not a floating bus returning
     * 0x00/0xFF). It costs one sector read and it is the only evidence that
     * survives a session where everything else went wrong. */
    uint8_t *sector = heap_caps_malloc(SD_BLOCK_LEN, MALLOC_CAP_DEFAULT);
    if (!sector) {
        session_teardown();
        s_st.last_err = ESP_LINK_SD_ERR_NO_MEM;
        return ESP_LINK_SD_ERR_NO_MEM;
    }
    rc = card_read_sector(0, sector);
    if (rc == 0) {
        s_st.flags |= ESP_LINK_SD_F_READ_OK;
        s_st.sector0_crc32 = esp_link_crc32(sector, SD_BLOCK_LEN);
        memcpy(s_st.sector0_head, sector, sizeof(s_st.sector0_head));
    }
    heap_caps_free(sector);
    if (rc != 0) {
        session_teardown();
        s_st.last_err = rc;
        return rc;
    }

    if (sd_cmd(s_dev, SD_CMD_SEND_CID, 0, NULL) == 0x00 &&
        sd_read_data(s_dev, s_st.cid, sizeof(s_st.cid)) == 0) {
        s_st.flags |= ESP_LINK_SD_F_CID_OK;
    }

    s_st.state = ESP_LINK_SD_ST_TAKEN;

    if (cfg->mode == ESP_LINK_SD_MODE_MOUNT) {
        rc = esp_link_sd_fat_mount();
        if (rc != 0) {
            /* A card that will not mount here is still perfectly readable by
             * the RP2350 -- most likely we are looking at a filesystem it has
             * open. Hand the bus straight back rather than sitting on it. */
            session_teardown();
            s_st.state    = ESP_LINK_SD_ST_ERROR;
            s_st.last_err = rc;
            return rc;
        }
        s_st.flags2 |= ESP_LINK_SD_F2_FS_MOUNTED;
        s_st.state   = ESP_LINK_SD_ST_MOUNTED;
        esp_link_sd_fat_usage(&s_st.fs_total_kib, &s_st.fs_free_kib);
    }

    s_st.last_err = 0;
    ESP_LOGI(TAG, "lease taken: type=%u %u Hz %u sectors crc32=%08x state=%u",
             s_st.card_type, (unsigned)s_st.actual_hz, (unsigned)s_sectors,
             (unsigned)s_st.sector0_crc32, s_st.state);
    return 0;
}

int32_t esp_link_sd_give(void)
{
    if (s_st.state != ESP_LINK_SD_ST_TAKEN &&
        s_st.state != ESP_LINK_SD_ST_MOUNTED) {
        /* Not ours to give -- a failed take already tore down. Nothing to do
         * here; the slave comes back on the RP2350's SPI_RESUME, which it sends
         * after every lease attempt, successful or not. */
        s_st.state = ESP_LINK_SD_ST_IDLE;
        return 0;
    }

    /* Flush and unmount FIRST: the coherence rule is exactly one FatFs owner,
     * and the RP2350 remounts the instant it gets its pads back. Anything still
     * in FatFs's write-back window has to reach the card before then, while we
     * still have a bus to put it on. */
    esp_link_sd_fat_unmount();
    s_st.flags2 &= (uint8_t)~ESP_LINK_SD_F2_FS_MOUNTED;

    /* Then let the card finish its own internal commit before the bus goes
     * away -- the unmount above may have left it writing. */
    if (!sd_wait_not_busy(s_dev, SD_WRITE_BUSY_MS)) {
        ESP_LOGW(TAG, "card still busy at give");
    }

    session_teardown();
    s_sectors  = 0;
    s_st.state = ESP_LINK_SD_ST_IDLE;
    return 0;
}

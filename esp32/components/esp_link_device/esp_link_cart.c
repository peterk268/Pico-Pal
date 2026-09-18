/*
 * esp_link_cart.c - Game Boy cartridge bus master.  See esp_link_cart.h and
 * docs/cart-dumping.md.
 *
 * Layering, bottom up:
 *   bus_*      raw shift-register plumbing (SPI + three latch strobes)
 *   cart_*     one Game Boy bus cycle: read a byte, write a byte
 *   mbc_*      what to poke to make a given bank visible
 *   job_*      the background task that turns the above into files on the SD
 *
 * NOT VALIDATED ON HARDWARE.  Every delay here is a first guess chosen to be
 * absurdly slack: a real Game Boy runs this bus at 1 MHz and mask ROMs have no
 * minimum cycle time, so being slow is free and being fast is the only way to
 * be wrong.  Tighten only with a scope on the bench.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_rom_sys.h"
#include "soc/gpio_reg.h"

#include "esp_link_cart.h"
#include "esp_link_sd_fat.h"

#define CART_SPI_HOST   SPI3_HOST      /* VSPI. SPI2 is the fat-pipe slave.  */

#define CART_RAIL_SETTLE_MS  10  /* TPS2116 soft start is ~1.3 ms; be lazy    */

#define CART_JOB_BUF        4096u   /* HEAP, never the stack                  */
#define CART_JOB_STACK      6144u   /* FatFs + VFS underneath us              */

/* --------------------------------------------------------------- state -- */

static bool     s_pins_ready;
static bool     s_bus_up;                 /* SPI3 claimed                     */
static uint8_t  s_power = ESP_LINK_CART_PWR_OFF;
static bool     s_sram_enabled;           /* we wrote 0x0A to 0x0000          */
static uint8_t  s_mbc = ESP_LINK_CART_MBC_NONE;
static uint32_t s_clock_hz = CART_DEFAULT_CLOCK_HZ;

/* Paid once per byte, so these two ARE the dump time.  Runtime-settable from
 * the link (esp_link_cart_power_t) because walking them down is a bench job. */
static uint32_t s_settle_us = CART_DEFAULT_SETTLE_US;
static uint32_t s_access_us = CART_DEFAULT_ACCESS_US;

static spi_device_handle_t s_dev;

static TaskHandle_t      s_job;
static volatile bool     s_job_abort;
static esp_link_cart_status_t s_st;

/* ---------------------------------------------------------------- pins -- *
 * Every pin in the hot loop is below 32, so the single-cycle set/clear
 * registers cover all of them.  gpio_set_level() is ~1 us of function call and
 * this loop runs a few million times per dump; REG_WRITE is ~40 ns. */
#define PIN_HI(p) REG_WRITE(GPIO_OUT_W1TS_REG, 1u << (p))
#define PIN_LO(p) REG_WRITE(GPIO_OUT_W1TC_REG, 1u << (p))

#if CART_PIN_LATCH_IN >= 32 || CART_PIN_LATCH_ADD >= 32 || \
    CART_PIN_LATCH_OUT >= 32 || CART_PIN_nRD >= 32 || \
    CART_PIN_nWR >= 32 || CART_PIN_CS_SRAM >= 32
#error "hot-loop pins must be < 32 for the W1TS/W1TC fast path"
#endif

/* The parked state, and the ONLY state the bus may be in when CART_VCC moves.
 * Strobes deasserted, latches low, so nothing is asserted into a rail that is
 * coming up or going down.  Note GPIO4 (nRD) resets with an internal PULL-DOWN,
 * i.e. the ESP wakes with the read strobe asserted -- parking before the rail
 * is not defensive, it is required. */
static void bus_park(void)
{
    PIN_HI(CART_PIN_nRD);
    PIN_HI(CART_PIN_nWR);          /* also floats U6's outputs (OE = nWR)     */
    PIN_HI(CART_PIN_CS_SRAM);
    PIN_HI(CART_PIN_LATCH_IN);     /* '165 PL is active low: high = shifting  */
    PIN_LO(CART_PIN_LATCH_ADD);
    PIN_LO(CART_PIN_LATCH_OUT);
}

static void pins_init(void)
{
    if (s_pins_ready) {
        return;
    }
    const uint64_t outs = (1ULL << CART_PIN_LATCH_IN)  |
                          (1ULL << CART_PIN_LATCH_ADD) |
                          (1ULL << CART_PIN_LATCH_OUT) |
                          (1ULL << CART_PIN_nRD)       |
                          (1ULL << CART_PIN_nWR)       |
                          (1ULL << CART_PIN_CS_SRAM)   |
                          (1ULL << CART_PIN_CART_EN)   |
                          (1ULL << CART_PIN_MODE_SEL)  |
                          (1ULL << CART_PIN_ACC_EN);

    /* Levels BEFORE direction: an output pin briefly driving its reset level is
     * a glitch on the cart connector, and CART_EN's glitch is "5 V for a few
     * microseconds".  Same ordering rule as the RP2350 side's LED bring-up. */
    gpio_set_level(CART_PIN_CART_EN,  0);   /* TPS2116 MODE low  = shutdown   */
    gpio_set_level(CART_PIN_MODE_SEL, 1);   /* TPS2116 PR1 high  = not "auto" */
    gpio_set_level(CART_PIN_ACC_EN,   0);   /* active high: not enabled       */

    gpio_config_t oc = {
        .pin_bit_mask = outs,
        .mode         = GPIO_MODE_OUTPUT,
        .pull_up_en   = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    gpio_config(&oc);

    gpio_config_t ic = {
        .pin_bit_mask = (1ULL << CART_PIN_ACC_nINT) |
                        (1ULL << CART_PIN_ACC_IN0) |
                        (1ULL << CART_PIN_ACC_IN1),
        .mode         = GPIO_MODE_INPUT,
        /* 34/36/39 are input-only pads with NO internal pulls available at all
         * -- an accessory that can float these must carry its own resistors.
         * That requirement is published in docs/accessory-port.md §3.2. */
        .pull_up_en   = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    gpio_config(&ic);

    bus_park();
    s_pins_ready = true;
}

/* ----------------------------------------------------------------- SPI -- */

static int32_t bus_up(uint32_t clock_hz)
{
    if (s_bus_up) {
        return 0;
    }
    spi_bus_config_t bus = {
        .mosi_io_num     = CART_PIN_SHF_MOSI,
#if CART_SPLIT_MISO
        .miso_io_num     = CART_PIN_SHF_MISO,
#else
        .miso_io_num     = -1,
#endif
        .sclk_io_num     = CART_PIN_SHF_CLK,
        .quadwp_io_num   = -1,
        .quadhd_io_num   = -1,
        .max_transfer_sz = 32,
    };
    esp_err_t err = spi_bus_initialize(CART_SPI_HOST, &bus, SPI_DMA_DISABLED);
    if (err != ESP_OK) {
        return (int32_t)err;
    }
    spi_device_interface_config_t dev = {
        .clock_speed_hz = (int)clock_hz,
        .mode           = 0,        /* '595 and '165 both clock on the rise   */
        .spics_io_num   = -1,       /* nothing on this bus has a chip select  */
        .queue_size     = 1,
#if CART_SPLIT_MISO
        .flags          = 0,
#else
        /* One wire for both directions: the pad is driven for the write phase
         * and released for the read phase.  Without 3-wire mode the ESP would
         * drive MOSI while the '165 drives the same net -- see F2. */
        .flags          = SPI_DEVICE_HALFDUPLEX | SPI_DEVICE_3WIRE,
#endif
    };
    err = spi_bus_add_device(CART_SPI_HOST, &dev, &s_dev);
    if (err != ESP_OK) {
        spi_bus_free(CART_SPI_HOST);
        return (int32_t)err;
    }
    s_bus_up = true;
    return 0;
}

static void bus_down(void)
{
    if (!s_bus_up) {
        return;
    }
    spi_bus_remove_device(s_dev);
    spi_bus_free(CART_SPI_HOST);
    s_dev = NULL;
    s_bus_up = false;
}

static void bus_write(const uint8_t *tx, int nbits)
{
    spi_transaction_t t = { 0 };
    t.length    = (size_t)nbits;
    t.tx_buffer = tx;
    spi_device_polling_transmit(s_dev, &t);
}

#if CART_SPLIT_MISO
/* Full duplex: send and receive on the same clocks.  This is the whole reason
 * the split-MISO wiring is worth a pin -- see cart_read_block(). */
static void bus_xfer(const uint8_t *tx, uint8_t *rx, int nbits)
{
    spi_transaction_t t = { 0 };
    t.length    = (size_t)nbits;
    t.rxlength  = (size_t)nbits;
    t.tx_buffer = tx;
    t.rx_buffer = rx;
    spi_device_polling_transmit(s_dev, &t);
}
#endif

static void bus_read(uint8_t *rx, int nbits)
{
    spi_transaction_t t = { 0 };
#if CART_SPLIT_MISO
    /* Full duplex: clock out zeros, keep what comes back. */
    t.length    = (size_t)nbits;
    t.rxlength  = (size_t)nbits;
    t.rx_buffer = rx;
#else
    /* Half duplex read-only phase: no write phase, MOSI released.
     *
     * FIRST THING TO CHECK AT BRING-UP: this leans on the IDF master accepting
     * length == 0 with rxlength > 0 as "read only" in 3-wire mode.  If the
     * driver objects, the fallback is length == rxlength with a dummy tx
     * buffer -- but that would drive MOSI during the read, which is exactly the
     * contention F2 is about, so it needs the split-MISO wiring first. */
    t.length    = 0;
    t.rxlength  = (size_t)nbits;
    t.rx_buffer = rx;
#endif
    spi_device_polling_transmit(s_dev, &t);
}

/* --------------------------------------------------- one bus transaction -- *
 *
 * Bit order falls out correctly with plain MSB-first SPI and must not be
 * "fixed": after 16 clocks into the U7->U8 chain the FIRST bit sent has walked
 * 16 stages into U8's QH = A15, and the last sits in U7's QA = A0.  The '165
 * mirrors it -- its H input (SHIFT_D7) leaves QH first.  See §4.1. */

static void addr_set(uint16_t addr)
{
    const uint8_t tx[2] = { (uint8_t)(addr >> 8), (uint8_t)addr };
    bus_write(tx, 16);
    PIN_HI(CART_PIN_LATCH_ADD);        /* rising edge latches                 */
    PIN_LO(CART_PIN_LATCH_ADD);
}

/* One read strobe against whatever address is currently LATCHED, leaving the
 * byte sitting in U5.  Split out from cart_read() because the pipelined block
 * reader interleaves it with the SPI transaction rather than following it. */
static inline void cart_strobe_capture(bool sram)
{
    if (sram) {
        PIN_LO(CART_PIN_CS_SRAM);
    }
    esp_rom_delay_us(s_settle_us);

    PIN_LO(CART_PIN_nRD);
    esp_rom_delay_us(s_access_us);

    /* Snapshot WHILE the read strobe is still asserted.  The bus is only valid
     * during the strobe; latching after nRD rises captures a floating bus. */
    PIN_LO(CART_PIN_LATCH_IN);
    PIN_HI(CART_PIN_LATCH_IN);

    PIN_HI(CART_PIN_nRD);
    if (sram) {
        PIN_HI(CART_PIN_CS_SRAM);
    }
}

static uint8_t cart_read(uint16_t addr, bool sram)
{
    uint8_t v = 0xFF;

    addr_set(addr);
    cart_strobe_capture(sram);
    bus_read(&v, 8);
    return v;
}

/* Sequential read of `n` bytes from `base`.  This is where a dump spends its
 * life, so it is the one loop worth being clever in.
 *
 * With split MISO each byte is ONE full-duplex 24-bit transaction: the 8 bits
 * coming back are the byte U5 captured for the current address, while the 24
 * bits going out leave the NEXT address sitting in the '595 chain.  The address
 * chain is 16 stages, so after 24 clocks it holds the last 16 bits sent -- which
 * is why the junk byte goes FIRST and the address last.  One transaction and
 * one strobe per byte instead of two transactions and a strobe.
 *
 * (The read clocks are also what corrupt the address chain, which is why there
 * is no "increment the address" shortcut to be had here -- see doc 4.2.) */
static void cart_read_block(uint16_t base, uint32_t n, uint8_t *dst, bool sram)
{
#if CART_SPLIT_MISO
    addr_set(base);
    cart_strobe_capture(sram);

    for (uint32_t i = 0; i < n; ++i) {
        const uint16_t next = (uint16_t)(base + i + 1u);
        const uint8_t  tx[3] = { 0x00u, (uint8_t)(next >> 8), (uint8_t)next };
        uint8_t rx[3];

        bus_xfer(tx, rx, 24);
        dst[i] = rx[0];

        if (i + 1u < n) {
            PIN_HI(CART_PIN_LATCH_ADD);
            PIN_LO(CART_PIN_LATCH_ADD);
            cart_strobe_capture(sram);
        }
    }
#else
    for (uint32_t i = 0; i < n; ++i) {
        dst[i] = cart_read((uint16_t)(base + i), sram);
    }
#endif
}

static void cart_write(uint16_t addr, uint8_t val, bool sram)
{
    addr_set(addr);

    bus_write(&val, 8);
    PIN_HI(CART_PIN_LATCH_OUT);        /* byte now on U6's pins, still Hi-Z   */
    PIN_LO(CART_PIN_LATCH_OUT);

    if (sram) {
        PIN_LO(CART_PIN_CS_SRAM);
    }
    esp_rom_delay_us(s_settle_us);

    /* nWR is U6's output enable as well as the cart's write strobe, so this one
     * edge both presents the data and asks the cart to take it.  The buffer
     * delay in front of the cart is what buys the (thin, ~7 ns) hold time on
     * the release -- see §4.4. */
    PIN_LO(CART_PIN_nWR);
    esp_rom_delay_us(s_access_us);
    PIN_HI(CART_PIN_nWR);

    if (sram) {
        PIN_HI(CART_PIN_CS_SRAM);
    }
}

/* ----------------------------------------------------------------- MBC -- *
 *
 * Getting these sequences wrong does not produce an obvious failure -- it
 * produces a dump that is the right SIZE and the wrong CONTENTS.  The global
 * checksum in the header is the only thing that catches it, which is why the
 * dump computes it. */

static uint8_t s_mbc1_mode;   /* MBC1 0x6000 register, shadowed              */

static void mbc1_set_mode(uint8_t mode)
{
    if (s_mbc1_mode != mode) {
        s_mbc1_mode = mode;
        cart_write(0x6000, mode, false);
    }
}

static void mbc_set_rom_bank(uint32_t bank)
{
    switch (s_mbc) {
    case ESP_LINK_CART_MBC_MBC1:
        cart_write(0x2000, (uint8_t)(bank & 0x1Fu), false);
        cart_write(0x4000, (uint8_t)((bank >> 5) & 0x03u), false);
        break;
    case ESP_LINK_CART_MBC_MBC2:
        /* Address bit 8 picks the register: A8=1 is the ROM bank, A8=0 is the
         * RAM enable.  0x2100 has A8 set; 0x2000 does NOT and would silently
         * toggle the SRAM gate instead. */
        cart_write(0x2100, (uint8_t)(bank & 0x0Fu), false);
        break;
    case ESP_LINK_CART_MBC_MBC3:
        cart_write(0x2000, (uint8_t)(bank & 0x7Fu), false);
        break;
    case ESP_LINK_CART_MBC_MBC5:
        cart_write(0x2000, (uint8_t)(bank & 0xFFu), false);
        cart_write(0x3000, (uint8_t)((bank >> 8) & 0x01u), false);
        break;
    default:
        break;
    }
}

static void mbc_set_ram_bank(uint8_t bank)
{
    switch (s_mbc) {
    case ESP_LINK_CART_MBC_MBC1:
        /* MBC1 can only reach RAM banks 1-3 in mode 1; in mode 0 the same
         * register is the high ROM bank bits and RAM stays on bank 0. */
        mbc1_set_mode(1);
        cart_write(0x4000, (uint8_t)(bank & 0x03u), false);
        break;
    case ESP_LINK_CART_MBC_MBC3:
    case ESP_LINK_CART_MBC_MBC5:
        cart_write(0x4000, (uint8_t)(bank & 0x0Fu), false);
        break;
    default:
        break;   /* MBC2 has exactly one 512-nibble bank */
    }
}

/* Keep F_SRAM_OFF in step with s_sram_enabled.
 *
 * The flag reports the INVARIANT "cartridge SRAM is not write-enabled", not the
 * fact that a disable write was issued.  That distinction is the whole point:
 * this is the field a human reads to decide the save is safe, and a run that
 * never unlocked SRAM (the A/B/C bring-up ladder, or any probe-only session)
 * used to report SRAM_OFF=0 -- indistinguishable from "we forgot to lock it".
 * "Never needed locking" and "left unlocked" must not look the same. */
static void sram_flag_sync(void)
{
    if (s_sram_enabled) {
        s_st.stage_flags &= (uint8_t)~ESP_LINK_CART_F_SRAM_OFF;
    } else {
        s_st.stage_flags |= ESP_LINK_CART_F_SRAM_OFF;
    }
}

/* Write-enable the cartridge's SRAM.  s_sram_enabled is not bookkeeping for its
 * own sake: esp_link_cart_power() consults it so that NO path -- abort, error,
 * link timeout, anything -- can drop the rail with the save still unlocked. */
static void mbc_ram_enable(bool on)
{
    if (s_mbc == ESP_LINK_CART_MBC_NONE || s_mbc == ESP_LINK_CART_MBC_UNKNOWN) {
        /* Nothing to unlock, so SRAM is definitionally locked. */
        sram_flag_sync();
        return;
    }
    /* MBC2 wants A8 clear here, which 0x0000 satisfies for every MBC. */
    cart_write(0x0000, on ? 0x0Au : 0x00u, false);
    s_sram_enabled = on;
    sram_flag_sync();
}

/* ----------------------------------------------------------- MBC3 clock --
 *
 * The five clock registers live behind RAM bank selects 0x08-0x0C, i.e. they
 * are read and written exactly like cartridge SRAM once selected -- and they
 * need the same 0x0A unlock.  Reading them requires a LATCH first: the counter
 * free-runs, and 0x00 then 0x01 to 0x6000 copies it into the readable set, so
 * a read cannot catch the seconds rolling over mid-byte.
 *
 * Skipping the clock is what makes a Gold/Silver/Crystal dump play fine but
 * restart its in-game clock, which is a subtle enough failure that people ship
 * it by accident. */
#define RTC_REG_BASE 0x08u   /* S, M, H, DL, DH at 0x08..0x0C                 */
#define RTC_HALT_BIT 0x40u   /* bit 6 of DH stops the counter                 */

static void mbc3_rtc_latch(void)
{
    cart_write(0x6000, 0x00, false);
    cart_write(0x6000, 0x01, false);
}

/* Caller must have SRAM enabled (mbc_ram_enable) -- the clock is behind the
 * same gate.  Restores the RAM bank selection afterwards is the CALLER's job. */
static void mbc3_rtc_read(uint8_t out[5])
{
    mbc3_rtc_latch();
    for (unsigned i = 0; i < 5; ++i) {
        cart_write(0x4000, (uint8_t)(RTC_REG_BASE + i), false);
        out[i] = cart_read(0xA000, true);
    }
}

static void mbc3_rtc_write(const uint8_t in[5])
{
    /* Halt before writing and release after: an un-halted counter can tick
     * between the seconds write and the minutes write, which is how a restore
     * lands a minute off (or, at a rollover, an hour). */
    cart_write(0x4000, RTC_REG_BASE + 4u, false);
    cart_write(0xA000, (uint8_t)(in[4] | RTC_HALT_BIT), true);

    for (unsigned i = 0; i < 4; ++i) {
        cart_write(0x4000, (uint8_t)(RTC_REG_BASE + i), false);
        cart_write(0xA000, in[i], true);
    }

    cart_write(0x4000, RTC_REG_BASE + 4u, false);
    cart_write(0xA000, (uint8_t)(in[4] & (uint8_t)~RTC_HALT_BIT), true);
    mbc3_rtc_latch();
}

/* The 48-byte tail every desktop emulator agrees on: ten 32-bit little-endian
 * registers (current five, then latched five), then a 64-bit unix timestamp.
 * Each register's value lives in the low byte of its word. */
static void rtc_tail_build(const uint8_t r[5], uint32_t unix_time,
                           uint8_t out[ESP_LINK_CART_RTC_BYTES])
{
    memset(out, 0, ESP_LINK_CART_RTC_BYTES);
    for (unsigned i = 0; i < 5; ++i) {
        out[i * 4]        = r[i];   /* current  */
        out[20 + i * 4]   = r[i];   /* latched  */
    }
    out[40] = (uint8_t)(unix_time      );
    out[41] = (uint8_t)(unix_time >>  8);
    out[42] = (uint8_t)(unix_time >> 16);
    out[43] = (uint8_t)(unix_time >> 24);
}

static void rtc_tail_parse(const uint8_t in[ESP_LINK_CART_RTC_BYTES],
                           uint8_t r[5])
{
    for (unsigned i = 0; i < 5; ++i) {
        r[i] = in[i * 4];           /* the CURRENT set, not the latched one   */
    }
}

/* Present a ROM bank and say where to read it from.
 *
 * The MBC1 hole: writing 0 to its low bank register yields bank 1, so banks
 * 0x20/0x40/0x60 can never appear at 0x4000.  Dumping naively duplicates their
 * neighbours into those slots -- a wrong dump that looks right.  Mode 1 makes
 * BANK2 bank the LOW window instead, which is where those four live. */
static uint16_t rom_bank_window(uint32_t bank)
{
    if (bank == 0) {
        if (s_mbc == ESP_LINK_CART_MBC_MBC1) {
            mbc1_set_mode(0);
        }
        return 0x0000;
    }
    if (s_mbc == ESP_LINK_CART_MBC_MBC1 && (bank & 0x1Fu) == 0) {
        mbc1_set_mode(1);
        cart_write(0x4000, (uint8_t)((bank >> 5) & 0x03u), false);
        return 0x0000;
    }
    if (s_mbc == ESP_LINK_CART_MBC_MBC1) {
        mbc1_set_mode(0);
    }
    mbc_set_rom_bank(bank);
    return 0x4000;
}

/* --------------------------------------------------------------- power -- */

int32_t esp_link_cart_power(const esp_link_cart_power_t *req)
{
    if (!req || req->mode > ESP_LINK_CART_PWR_CART) {
        return ESP_LINK_CART_ERR_WRONG_MODE;
    }
    pins_init();

    const uint32_t want_hz = req->clock_hz ? req->clock_hz
                                          : CART_DEFAULT_CLOCK_HZ;
    if (req->mode == s_power && s_power != ESP_LINK_CART_PWR_OFF &&
        want_hz == s_clock_hz) {
        return 0;
    }

    /* Down first, always.  MODE_SELECT is the TPS2116's PR1 AND the data mux's
     * SEL; toggling it live break-before-makes the rail under whatever is
     * plugged in, and swings the data bus mid-cycle.  Transiting through OFF
     * costs 10 ms and removes the whole class of problem. */
    if (s_power != ESP_LINK_CART_PWR_OFF) {
        if (s_sram_enabled) {
            mbc_ram_enable(false);          /* §5.2 -- never skip this        */
        }
        bus_park();
        gpio_set_level(CART_PIN_CART_EN, 0);
        vTaskDelay(pdMS_TO_TICKS(CART_RAIL_SETTLE_MS));
        s_power = ESP_LINK_CART_PWR_OFF;
        s_st.stage_flags &= (uint8_t)~ESP_LINK_CART_F_POWERED;
    }

    if (req->mode == ESP_LINK_CART_PWR_OFF) {
        bus_down();
        s_st.power_mode = ESP_LINK_CART_PWR_OFF;
        return 0;
    }

    s_clock_hz  = want_hz;
    s_settle_us = req->settle_us ? req->settle_us : CART_DEFAULT_SETTLE_US;
    s_access_us = req->access_us ? req->access_us : CART_DEFAULT_ACCESS_US;
    bus_down();                              /* clock may have changed        */
    int32_t err = bus_up(s_clock_hz);
    if (err) {
        return err;
    }

    bus_park();
    /* PR1 high selects VIN1 (5 V, cart); low selects VIN2 (3.3 V, accessory).
     * The mux SEL rides along: high = B side = shift registers. */
    gpio_set_level(CART_PIN_MODE_SEL,
                   req->mode == ESP_LINK_CART_PWR_CART ? 1 : 0);
    gpio_set_level(CART_PIN_CART_EN, 1);
    vTaskDelay(pdMS_TO_TICKS(CART_RAIL_SETTLE_MS));

    s_power = req->mode;
    s_mbc1_mode = 0;
    /* A cartridge that has just been powered up has its MBC's RAM-enable latch
     * reset, so SRAM is locked without us writing anything. */
    s_sram_enabled = false;
    sram_flag_sync();

    /* The address '595s power up with undefined storage contents and their OE
     * tied low, so they drive SOMETHING at A0-A15 the moment the rail is up.
     * Latch zero immediately: in cart mode it is a harmless ROM address, and in
     * accessory mode it turns 16 undefined pins on the connector into 16 pins
     * sitting at 0 V. They are still not part of the accessory contract
     * (docs/cart-dumping.md F3) -- this just makes "not part of the contract"
     * mean a defined level rather than a leftover one. */
    addr_set(0x0000);
    s_st.power_mode = req->mode;
    s_st.stage_flags |= ESP_LINK_CART_F_POWERED;
    return 0;
}

/* ------------------------------------------------------------ self-test -- *
 *
 * Runs with no cartridge and, more importantly, with nothing reaching the
 * connector: in ACCESSORY mode the mux points the cart's data pins at the
 * RP2350's SPI and I2C, so U6's outputs terminate at U5's inputs and nowhere
 * else.  The address stays parked at 0x2000 -- a bank register -- so that even
 * if somebody has left a cartridge in the slot, the worst this can do is select
 * a ROM bank. */
int32_t esp_link_cart_selftest(esp_link_cart_selftest_t *out)
{
    static const uint8_t patterns[] = {
        0x00, 0xFF, 0xAA, 0x55, 0x01, 0x02, 0x04, 0x08,
        0x10, 0x20, 0x40, 0x80, 0x5A, 0xA5, 0x3C, 0xC3,
    };
    memset(out, 0, sizeof(*out));
    out->power_mode = s_power;

    if (s_power != ESP_LINK_CART_PWR_ACCESSORY) {
        out->last_err = ESP_LINK_CART_ERR_WRONG_MODE;
        return ESP_LINK_CART_ERR_WRONG_MODE;
    }

    addr_set(0x2000);

    for (unsigned i = 0; i < sizeof(patterns); ++i) {
        uint8_t v = patterns[i];
        uint8_t got = 0;

        bus_write(&v, 8);
        PIN_HI(CART_PIN_LATCH_OUT);
        PIN_LO(CART_PIN_LATCH_OUT);

        /* nWR low is what enables U6's outputs onto SHIFT_D0..D7 -- there is no
         * other way to make the data-out register drive. */
        PIN_LO(CART_PIN_nWR);
        esp_rom_delay_us(s_access_us);
        PIN_LO(CART_PIN_LATCH_IN);
        PIN_HI(CART_PIN_LATCH_IN);
        PIN_HI(CART_PIN_nWR);

        bus_read(&got, 8);

        out->patterns++;
        if (got != v) {
            if (out->mismatches == 0) {
                out->first_bad_wrote = v;
                out->first_bad_read  = got;
            }
            out->mismatches++;
        }
    }
    return out->mismatches ? ESP_LINK_CART_ERR_VERIFY : 0;
}

/* --------------------------------------------------------------- probe -- */

/* The 48 bytes at 0x0104.  A cartridge that does not match these is either
 * absent, not seated, or not being read correctly -- and since there is no
 * detect pin, this IS the presence test. */
static const uint8_t k_logo[48] = { 0 /* the logo's bytes are not published */ };

static uint8_t mbc_from_type(uint8_t type)
{
    switch (type) {
    case 0x00: case 0x08: case 0x09:            return ESP_LINK_CART_MBC_NONE;
    case 0x01: case 0x02: case 0x03:            return ESP_LINK_CART_MBC_MBC1;
    case 0x05: case 0x06:                       return ESP_LINK_CART_MBC_MBC2;
    case 0x0F: case 0x10: case 0x11:
    case 0x12: case 0x13:                       return ESP_LINK_CART_MBC_MBC3;
    case 0x19: case 0x1A: case 0x1B:
    case 0x1C: case 0x1D: case 0x1E:            return ESP_LINK_CART_MBC_MBC5;
    default:                                    return ESP_LINK_CART_MBC_UNKNOWN;
    }
}

static uint32_t ram_bytes_from_code(uint8_t code, uint8_t mbc)
{
    /* MBC2's 512x4 bits are INTERNAL to the controller, so its header says
     * "no RAM" while it very much has a save. */
    if (mbc == ESP_LINK_CART_MBC_MBC2) {
        return 512u;
    }
    switch (code) {
    case 0x02: return 8u   * 1024u;
    case 0x03: return 32u  * 1024u;
    case 0x04: return 128u * 1024u;
    case 0x05: return 64u  * 1024u;
    default:   return 0u;    /* 0x00 none, 0x01 unused/2 KB (never shipped)   */
    }
}

int32_t esp_link_cart_probe(esp_link_cart_info_t *out)
{
    uint8_t hdr[0x50];      /* 0x0100..0x014F */

    memset(out, 0, sizeof(*out));
    if (s_power != ESP_LINK_CART_PWR_CART) {
        return ESP_LINK_CART_ERR_WRONG_MODE;
    }

    if (s_mbc == ESP_LINK_CART_MBC_MBC1) {
        mbc1_set_mode(0);
    }
    for (unsigned i = 0; i < sizeof(hdr); ++i) {
        hdr[i] = cart_read((uint16_t)(0x0100u + i), false);
    }

    out->logo_ok = (memcmp(&hdr[0x04], k_logo, sizeof(k_logo)) == 0) ? 1 : 0;
    out->cgb_flag       = hdr[0x43];
    out->cart_type      = hdr[0x47];
    out->rom_size_code  = hdr[0x48];
    out->ram_size_code  = hdr[0x49];
    out->hdr_checksum   = hdr[0x4D];
    out->mbc            = mbc_from_type(hdr[0x47]);
    /* 0x0F MBC3+TIMER+BATTERY, 0x10 MBC3+TIMER+RAM+BATTERY. */
    out->has_rtc        = (hdr[0x47] == 0x0F || hdr[0x47] == 0x10) ? 1 : 0;
    out->rom_bytes      = (hdr[0x48] <= 8) ? (32u * 1024u) << hdr[0x48] : 0u;
    out->ram_bytes      = ram_bytes_from_code(hdr[0x49], out->mbc);
    /* Stored big-endian in the ROM; the link is little-endian throughout. */
    out->global_checksum = (uint16_t)((hdr[0x4E] << 8) | hdr[0x4F]);

    uint8_t sum = 0;
    for (unsigned i = 0x34; i <= 0x4C; ++i) {
        sum = (uint8_t)(sum - hdr[i] - 1u);
    }
    out->hdr_checksum_calc = sum;

    /* The title field SHRANK mid-generation.  On an original DMG cartridge it is
     * the 16 bytes 0x0134-0x0143.  On a CGB-era one, 0x013F-0x0142 became a
     * 4-character manufacturer code and 0x0143 the CGB flag, leaving 11.
     *
     * That manufacturer code is printable ASCII, so a scan that just runs until
     * it hits a non-printable byte walks straight through it and glues 4 junk
     * characters onto the name.  It hides on most carts because shorter titles
     * are NUL-padded and the scan stops there -- it only bites when a title
     * fills its field, which is exactly when you least want a wrong name, since
     * the console derives the save FOLDER from this. */
    const unsigned title_max =
        (out->cgb_flag == 0x80 || out->cgb_flag == 0xC0) ? 11u : 16u;

    unsigned n = 0;
    while (n < title_max && hdr[0x34 + n] >= 0x20 && hdr[0x34 + n] < 0x7F) {
        ++n;
    }
    while (n > 0 && hdr[0x34 + n - 1] == ' ') {
        --n;
    }
    out->title_len = (uint8_t)n;
    memcpy(out->title, &hdr[0x34], n);

    s_mbc = out->mbc;
    if (!out->logo_ok) {
        return ESP_LINK_CART_ERR_NO_CART;
    }
    s_st.stage_flags |= ESP_LINK_CART_F_PROBED;
    return 0;
}

/* ----------------------------------------------------------- SD naming -- *
 *
 * A dump has to land where the console already looks, so that finishing one
 * means "it is in your library", not "now go and file it".
 *
 *   ROM  -> /sd/GBC/<NAME>.gb|.gbc
 *   save -> /sd/GBC/Saves/<NAME>/save.sav
 *
 * <NAME> MUST be produced by the same rule as the RP2350's sd_build_save_path()
 * in sd.h: keep [A-Za-z0-9_-], turn everything else into '_'.  That is not a
 * stylistic choice -- the emulator derives the save FOLDER from the ROM
 * FILENAME, so if the two sanitisers ever disagree, dumped saves land in a
 * folder nothing ever opens. */
static void title_to_name(const esp_link_cart_info_t *info, char *out, size_t n)
{
    size_t o = 0;
    for (unsigned i = 0; i < info->title_len && o + 1 < n; ++i) {
        char c = info->title[i];
        bool keep = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                    (c >= '0' && c <= '9') || c == '_' || c == '-';
        out[o++] = keep ? c : '_';
    }
    if (o == 0 && n > 4) {
        memcpy(out, "CART", 4);
        o = 4;
    }
    out[o] = '\0';
}

/* CRC32, IEEE 802.3 / zlib -- the one No-Intro publishes, and so the one the
 * console's name table is keyed on (docs/cart-dumping.md 8.2).
 *
 * Written out rather than calling esp_rom_crc32_le(): the ROM helper's
 * init/final-XOR convention is easy to get subtly wrong, and a CRC that is
 * wrong by a convention matches NOTHING in the table while looking perfectly
 * plausible. This version is verifiable against zlib on a desktop, which is
 * exactly what was done. The nibble table costs 64 bytes and the dump is
 * bus-bound by orders of magnitude, so the speed difference is irrelevant.
 */
static const uint32_t k_crc32_nib[16] = {
    0x00000000u, 0x1DB71064u, 0x3B6E20C8u, 0x26D930ACu,
    0x76DC4190u, 0x6B6B51F4u, 0x4DB26158u, 0x5005713Cu,
    0xEDB88320u, 0xF00F9344u, 0xD6D6A3E8u, 0xCB61B38Cu,
    0x9B64C2B0u, 0x86D3D2D4u, 0xA00AE278u, 0xBDBDF21Cu,
};

/* Running CRC is held INVERTED between calls (the usual trick), so the caller
 * seeds with 0xFFFFFFFF and inverts once at the end. */
static uint32_t crc32_update(uint32_t crc, const uint8_t *buf, uint32_t len)
{
    while (len--) {
        crc ^= *buf++;
        crc = (crc >> 4) ^ k_crc32_nib[crc & 0x0Fu];
        crc = (crc >> 4) ^ k_crc32_nib[crc & 0x0Fu];
    }
    return crc;
}

static bool path_exists(const char *p)
{
    struct stat st;
    return stat(p, &st) == 0;
}

/* .gbc if the header says the game is CGB-aware, else .gb.  The console picks
 * its save folder from the ROM's FILENAME, so this choice is part of the path
 * contract, not cosmetic. */
static const char *cart_ext(const esp_link_cart_info_t *info)
{
    return (info->cgb_flag == 0x80 || info->cgb_flag == 0xC0) ? "gbc" : "gb";
}

/* Find a name that is free for BOTH the ROM file and the save folder, and
 * rewrite `name` in place.
 *
 * This has to happen ONCE, before anything is written, because the two paths
 * must agree: the console derives a ROM's save folder from the ROM's filename
 * (build_save_path() in sd.h strips the extension and sanitises), so
 * `FOO_2.gbc` looks for `Saves/FOO_2`.  Uniquifying only the ROM -- which is
 * what this code did before -- gave the second dump of a cartridge a ROM at
 * `FOO_2.gbc` whose save went to `Saves/FOO`: the new ROM had no save at all,
 * AND it silently overwrote the first dump's.
 *
 * Both are tested even though only one may be about to be written, so the pair
 * stays consistent no matter which half already exists (a ROM deleted but its
 * save kept, say). */
static void unique_name(char *name, size_t n, const char *ext)
{
    char rom[256], dir[256];
    /* Deliberately NAME_MAX and not the caller's NAME_MAX+4: `base` is the part
     * the "_N" suffix gets appended TO, so it has to be the smaller of the two
     * or the concatenation cannot be shown to fit. The names that reach here
     * are bounded by NAME_MAX anyway (s_job_name is that size, and so is the
     * wire field), so nothing is actually being clipped -- this just lets the
     * compiler prove it, which -Werror=format-truncation requires. */
    char base[ESP_LINK_CART_NAME_MAX];

    /* "%.*s" rather than "%s": the clip to NAME_MAX is intended, and spelling
     * it out is what tells the compiler so. */
    snprintf(base, sizeof(base), "%.*s", (int)(sizeof(base) - 1), name);
    for (int i = 1; i < 10; ++i) {
        if (i == 1) {
            snprintf(name, n, "%s", base);
        } else {
            snprintf(name, n, "%s_%d", base, i);
        }
        snprintf(rom, sizeof(rom), ESP_LINK_SD_MOUNT "/GBC/%s.%s", name, ext);
        snprintf(dir, sizeof(dir), ESP_LINK_SD_MOUNT "/GBC/Saves/%s", name);
        if (!path_exists(rom) && !path_exists(dir)) {
            return;
        }
    }
    /* Ten taken: fall through on the last one and overwrite.  Better than
     * failing the dump outright after the user has already sat through it. */
}

static void ensure_dirs(void)
{
    mkdir(ESP_LINK_SD_MOUNT "/GBC", 0777);
    mkdir(ESP_LINK_SD_MOUNT "/GBC/Saves", 0777);
}

/* ----------------------------------------------------------- dump jobs -- */

#define JOB_DUMP    0
#define JOB_RESTORE 1

static uint8_t  s_job_kind;
static uint8_t  s_job_what;
static uint32_t s_job_unix;   /* wall clock, supplied by the RP2350          */
static char     s_job_name[ESP_LINK_CART_NAME_MAX];  /* "" => derive it here */

static void job_fail(int32_t err)
{
    s_st.last_err = err;
    s_st.state    = ESP_LINK_CART_ST_ERROR;
}

static int32_t dump_rom(const esp_link_cart_info_t *info, const char *name,
                        uint8_t *buf)
{
    char path[256];

    /* `name` is already unique for BOTH this file and the save folder --
     * job_task settled that before any writing started.  Do NOT re-derive a
     * suffix here: the save folder would not follow it (see unique_name). */
    snprintf(path, sizeof(path), ESP_LINK_SD_MOUNT "/GBC/%s.%s",
             name, cart_ext(info));

    FILE *f = fopen(path, "wb");
    if (!f) {
        return ESP_LINK_CART_ERR_FILE;
    }
    s_st.stage_flags |= ESP_LINK_CART_F_FILE_OPEN;

    const uint32_t banks = info->rom_bytes / 0x4000u;
    uint16_t sum = 0;
    uint32_t crc = 0xFFFFFFFFu;

    for (uint32_t bank = 0; bank < banks; ++bank) {
        const uint16_t base = rom_bank_window(bank);

        for (uint32_t off = 0; off < 0x4000u; off += CART_JOB_BUF) {
            if (s_job_abort) {
                fclose(f);
                return ESP_LINK_CART_ERR_ABORTED;
            }
            cart_read_block((uint16_t)(base + off), CART_JOB_BUF, buf, false);

            /* The global checksum is the sum of every byte EXCEPT the two that
             * store it.  Getting this right is what turns "2 MB came out" into
             * "2 MB came out correctly", with no PC involved. */
            for (uint32_t i = 0; i < CART_JOB_BUF; ++i) {
                const uint32_t abs = bank * 0x4000u + off + i;
                if (abs != 0x014Eu && abs != 0x014Fu) {
                    sum = (uint16_t)(sum + buf[i]);
                }
            }
            if (fwrite(buf, 1, CART_JOB_BUF, f) != CART_JOB_BUF) {
                fclose(f);
                return ESP_LINK_CART_ERR_FILE;
            }
            crc = crc32_update(crc, buf, CART_JOB_BUF);
            s_st.done += CART_JOB_BUF;
            s_st.checksum_calc = sum;
            /* Published every block so a progress screen can show it settling,
             * but only MEANINGFUL once the state reaches DONE. */
            s_st.crc32 = ~crc;
        }
        /* Once per 16 KB bank, sleep for a tick.  Not for the link task -- that
         * runs on the other core -- but for THIS core's idle task, which has to
         * be scheduled or the task watchdog fires partway through a dump.  Per
         * bank rather than per block keeps the cost near 4%. */
        vTaskDelay(1);
    }
    if (fclose(f) != 0) {
        return ESP_LINK_CART_ERR_FILE;
    }
    s_st.stage_flags |= ESP_LINK_CART_F_ROM_DONE;
    return 0;
}

/* Where the save lives, and how big a window of it is visible at once.  MBC2 is
 * the odd one: 512 nibbles at 0xA000-0xA1FF, one bank, no bank register. */
static void sav_geometry(const esp_link_cart_info_t *info,
                         uint32_t *bank_bytes, uint32_t *banks)
{
    if (info->mbc == ESP_LINK_CART_MBC_MBC2) {
        *bank_bytes = 512u;
        *banks      = 1u;
        return;
    }
    if (info->ram_bytes <= 0x2000u) {
        *bank_bytes = info->ram_bytes;
        *banks      = info->ram_bytes ? 1u : 0u;
        return;
    }
    *bank_bytes = 0x2000u;
    *banks      = info->ram_bytes / 0x2000u;
}

static int32_t dump_sav(const esp_link_cart_info_t *info, const char *name,
                        uint8_t *buf)
{
    char dir[256], path[320];
    uint32_t bank_bytes, banks;

    sav_geometry(info, &bank_bytes, &banks);
    if (banks == 0 && !info->has_rtc) {
        return 0;              /* no battery RAM: not an error, just nothing  */
    }
    /* Cartridge type 0x0F is MBC3+TIMER+BATTERY with NO ram at all -- the save
     * is nothing but the clock.  Falling through on banks == 0 is deliberate. */

    snprintf(dir,  sizeof(dir),  ESP_LINK_SD_MOUNT "/GBC/Saves/%s", name);
    mkdir(dir, 0777);
    snprintf(path, sizeof(path), "%s/save.sav", dir);

    FILE *f = fopen(path, "wb");
    if (!f) {
        return ESP_LINK_CART_ERR_FILE;
    }
    s_st.stage_flags |= ESP_LINK_CART_F_FILE_OPEN;

    mbc_ram_enable(true);

    for (uint32_t b = 0; b < banks; ++b) {
        mbc_set_ram_bank((uint8_t)b);
        for (uint32_t off = 0; off < bank_bytes; ) {
            uint32_t n = bank_bytes - off;
            if (n > CART_JOB_BUF) {
                n = CART_JOB_BUF;
            }
            if (s_job_abort) {
                mbc_ram_enable(false);
                fclose(f);
                return ESP_LINK_CART_ERR_ABORTED;
            }
            cart_read_block((uint16_t)(0xA000u + off), n, buf, true);
            if (fwrite(buf, 1, n, f) != n) {
                mbc_ram_enable(false);
                fclose(f);
                return ESP_LINK_CART_ERR_FILE;
            }
            off += n;
            s_st.done += n;
            vTaskDelay(1);
        }
    }

    if (info->has_rtc) {
        uint8_t r[5], tail[ESP_LINK_CART_RTC_BYTES];

        mbc3_rtc_read(r);
        rtc_tail_build(r, s_job_unix, tail);
        if (fwrite(tail, 1, sizeof(tail), f) != sizeof(tail)) {
            mbc_ram_enable(false);
            fclose(f);
            return ESP_LINK_CART_ERR_FILE;
        }
        s_st.done += sizeof(tail);
    }

    mbc_ram_enable(false);

    if (fclose(f) != 0) {
        return ESP_LINK_CART_ERR_FILE;
    }
    s_st.stage_flags |= ESP_LINK_CART_F_SAV_DONE;
    return 0;
}

/* Write a .sav back onto the cartridge and read it back to prove it took.
 * Verification is not optional here: this is the one operation in the whole
 * feature that can destroy something the user cannot get back. */
static int32_t restore_sav(const esp_link_cart_info_t *info, const char *name,
                           uint8_t *buf)
{
    char path[256];
    uint32_t bank_bytes, banks;

    sav_geometry(info, &bank_bytes, &banks);
    if (banks == 0 && !info->has_rtc) {
        return ESP_LINK_CART_ERR_NO_SAVE;
    }
    snprintf(path, sizeof(path),
             ESP_LINK_SD_MOUNT "/GBC/Saves/%s/save.sav", name);

    FILE *f = fopen(path, "rb");
    if (!f) {
        return ESP_LINK_CART_ERR_NO_SAVE;
    }
    s_st.stage_flags |= ESP_LINK_CART_F_FILE_OPEN;

    mbc_ram_enable(true);

    for (uint32_t b = 0; b < banks; ++b) {
        mbc_set_ram_bank((uint8_t)b);
        for (uint32_t off = 0; off < bank_bytes; ) {
            uint32_t n = bank_bytes - off;
            if (n > CART_JOB_BUF) {
                n = CART_JOB_BUF;
            }
            if (s_job_abort) {
                mbc_ram_enable(false);
                fclose(f);
                return ESP_LINK_CART_ERR_ABORTED;
            }
            size_t got = fread(buf, 1, n, f);
            if (got == 0) {
                goto done;             /* file shorter than the cart's RAM    */
            }
            for (uint32_t i = 0; i < got; ++i) {
                cart_write((uint16_t)(0xA000u + off + i), buf[i], true);
            }
            for (uint32_t i = 0; i < got; ++i) {
                if (cart_read((uint16_t)(0xA000u + off + i), true) != buf[i]) {
                    mbc_ram_enable(false);
                    fclose(f);
                    return ESP_LINK_CART_ERR_VERIFY;
                }
            }
            off += got;
            s_st.done += got;
            vTaskDelay(1);
            if (got < n) {
                goto done;
            }
        }
    }
done:
    /* The clock lives after the RAM, so seek rather than trusting where the
     * read loop stopped -- a .sav written by another tool may be short, and a
     * .sav with no tail at all is normal and must not be an error. */
    if (info->has_rtc) {
        uint8_t tail[ESP_LINK_CART_RTC_BYTES], r[5];
        const long ram_total = (long)(bank_bytes * banks);

        if (fseek(f, ram_total, SEEK_SET) == 0 &&
            fread(tail, 1, sizeof(tail), f) == sizeof(tail)) {
            rtc_tail_parse(tail, r);
            mbc3_rtc_write(r);
            s_st.done += sizeof(tail);
        }
    }
    mbc_ram_enable(false);
    fclose(f);
    s_st.stage_flags |= ESP_LINK_CART_F_SAV_DONE;
    return 0;
}

static void job_task(void *arg)
{
    (void)arg;
    esp_link_cart_info_t info;
    /* +4 leaves room for unique_name()'s "_N" suffix on a maximum-length name. */
    char name[ESP_LINK_CART_NAME_MAX + 4];
    uint8_t *buf = NULL;
    int32_t err;

    err = esp_link_cart_probe(&info);
    if (err) {
        job_fail(err);
        goto out;
    }
    if (info.mbc == ESP_LINK_CART_MBC_UNKNOWN) {
        job_fail(ESP_LINK_CART_ERR_UNSUP_MBC);
        goto out;
    }
    /* The console names the destination; title_to_name() is only the fallback
     * for a request that supplied none (a bring-up test, say). The console is
     * the right owner: it derives a ROM's save folder from the ROM's FILENAME,
     * so the side that knows that rule has to be the side that picks the name.
     * See esp_link_cart_dump_t.name. */
    if (s_job_name[0] != '\0') {
        snprintf(name, sizeof(name), "%s", s_job_name);
    } else {
        title_to_name(&info, name, sizeof(name));
    }

    /* Settle the name ONCE, here, so the ROM and its save folder cannot
     * disagree (see unique_name).  Only when a ROM is being written:
     *
     *  - A SAV-ONLY dump must land in the EXISTING folder for this title --
     *    that is the whole point of refreshing the save for a ROM already on
     *    the card.  Uniquifying would strand it in a folder no ROM points at.
     *  - A RESTORE reads an existing file; a suffix there would simply miss. */
    if (s_job_kind == JOB_DUMP && (s_job_what & ESP_LINK_CART_WHAT_ROM)) {
        unique_name(name, sizeof(name), cart_ext(&info));
    }

    buf = heap_caps_malloc(CART_JOB_BUF, MALLOC_CAP_8BIT);
    if (!buf) {
        job_fail(ESP_LINK_CART_ERR_FILE);
        goto out;
    }
    ensure_dirs();

    s_st.total = 0;
    if (s_job_kind == JOB_DUMP) {
        if (s_job_what & ESP_LINK_CART_WHAT_ROM) {
            s_st.total += info.rom_bytes;
        }
        if (s_job_what & ESP_LINK_CART_WHAT_SAV) {
            s_st.total += info.ram_bytes;
            if (info.has_rtc) {
                s_st.total += ESP_LINK_CART_RTC_BYTES;
            }
        }
        if (s_job_what & ESP_LINK_CART_WHAT_ROM) {
            err = dump_rom(&info, name, buf);
            if (err) { job_fail(err); goto out; }
        }
        if (s_job_what & ESP_LINK_CART_WHAT_SAV) {
            err = dump_sav(&info, name, buf);
            if (err) { job_fail(err); goto out; }
        }
    } else {
        s_st.total = info.ram_bytes +
                     (info.has_rtc ? ESP_LINK_CART_RTC_BYTES : 0u);
        err = restore_sav(&info, name, buf);
        if (err) { job_fail(err); goto out; }
    }
    s_st.state = ESP_LINK_CART_ST_DONE;

out:
    /* Belt and braces on the one rule that matters: whatever happened above,
     * the cartridge's SRAM is locked again before this task goes away. */
    if (s_sram_enabled) {
        mbc_ram_enable(false);
    }
    if (s_st.state == ESP_LINK_CART_ST_ERROR &&
        s_st.last_err == ESP_LINK_CART_ERR_ABORTED) {
        s_st.state = ESP_LINK_CART_ST_ABORTED;
    }
    free(buf);
    s_job = NULL;
    vTaskDelete(NULL);
}

static int32_t job_start(uint8_t kind, const esp_link_cart_dump_t *req)
{
    if (s_job) {
        return ESP_LINK_CART_ERR_BUSY;
    }
    if (s_power != ESP_LINK_CART_PWR_CART) {
        return ESP_LINK_CART_ERR_WRONG_MODE;
    }
    if (!esp_link_sd_fat_mounted()) {
        return ESP_LINK_CART_ERR_NO_SD;
    }
    if (!req || (req->what & (ESP_LINK_CART_WHAT_ROM |
                              ESP_LINK_CART_WHAT_SAV)) == 0) {
        return ESP_LINK_CART_ERR_WRONG_MODE;
    }

    s_job_kind  = kind;
    s_job_what  = req->what;
    s_job_unix  = req->unix_time;
    s_job_abort = false;
    /* Copy through a bounded snprintf, not memcpy: the field is a fixed-size
     * array in the wire struct and a peer that filled all 48 bytes would leave
     * it unterminated. */
    snprintf(s_job_name, sizeof(s_job_name), "%.*s",
             (int)sizeof(req->name), req->name);

    s_st.state    = ESP_LINK_CART_ST_RUNNING;
    s_st.what     = req->what;
    s_st.done     = 0;
    s_st.total    = 0;
    s_st.last_err = 0;
    s_st.checksum_calc = 0;
    s_st.crc32    = 0;
    s_st.stage_flags &= (uint8_t)(ESP_LINK_CART_F_POWERED |
                                  ESP_LINK_CART_F_PROBED);
    /* F_SRAM_OFF is an INVARIANT derived from s_sram_enabled, not a per-job
     * event, so the mask above must not be allowed to decide its value --
     * re-derive it. Without this, a job that never touches SRAM (any ROM-only
     * dump) starts with the bit cleared and nothing ever sets it again: the
     * power-off path only syncs from inside `if (s_sram_enabled)`, which is
     * false precisely because the job never unlocked anything. The session then
     * ends reporting SRAM_OFF=0 -- "the save may be write-enabled" -- while the
     * hardware is in fact locked.
     *
     * That is the same false alarm this flag was made an invariant to kill,
     * just at a different site, and it is the worst kind: it fires on the one
     * line a human reads before touching the slot, so it teaches them to
     * ignore the line that actually matters. Found on hardware 2026-09-18 by
     * the ESP_CART_DUMP_REPEAT path, whose second read is ROM-only. */
    sram_flag_sync();

    /* Core 1 alongside the SPI slave, leaving core 0's link task free to keep
     * answering CART_STATUS for the whole multi-minute job. */
    if (xTaskCreatePinnedToCore(job_task, "cart_job", CART_JOB_STACK, NULL,
                                4, &s_job, 1) != pdPASS) {
        s_job = NULL;
        s_st.state = ESP_LINK_CART_ST_ERROR;
        return ESP_LINK_CART_ERR_FILE;
    }
    return 0;
}

int32_t esp_link_cart_dump_start(const esp_link_cart_dump_t *req)
{
    return job_start(JOB_DUMP, req);
}

int32_t esp_link_cart_restore_start(const esp_link_cart_dump_t *req)
{
    return job_start(JOB_RESTORE, req);
}

int32_t esp_link_cart_abort(void)
{
    if (!s_job) {
        return 0;
    }
    s_job_abort = true;
    return 0;
}

void esp_link_cart_status(esp_link_cart_status_t *out)
{
    *out = s_st;
    out->power_mode = s_power;
}

/* ---------------------------------------------------------- peek / poke -- */

int32_t esp_link_cart_peek(const esp_link_cart_peek_t *req, uint8_t *out)
{
    if (s_power != ESP_LINK_CART_PWR_CART) {
        return ESP_LINK_CART_ERR_WRONG_MODE;
    }
    if (!req || req->len > ESP_LINK_CART_PEEK_MAX) {
        return ESP_LINK_CART_ERR_WRONG_MODE;
    }
    const bool sram = (req->flags & ESP_LINK_CART_ACC_SRAM) != 0;
    for (unsigned i = 0; i < req->len; ++i) {
        out[i] = cart_read((uint16_t)(req->addr + i), sram);
    }
    return 0;
}

int32_t esp_link_cart_poke(const esp_link_cart_poke_t *req, const uint8_t *data)
{
    if (s_power != ESP_LINK_CART_PWR_CART) {
        return ESP_LINK_CART_ERR_WRONG_MODE;
    }
    if (!req || req->len > ESP_LINK_CART_PEEK_MAX) {
        return ESP_LINK_CART_ERR_WRONG_MODE;
    }
    const bool sram = (req->flags & ESP_LINK_CART_ACC_SRAM) != 0;
    for (unsigned i = 0; i < req->len; ++i) {
        cart_write((uint16_t)(req->addr + i), data[i], sram);
    }
    /* A poke into 0x0000-0x1FFF is a RAM-enable write, and this driver would
     * otherwise never know the save had been unlocked -- which would let a
     * later power-down drop the rail on a live SRAM (§5.2).  Assume the worst
     * so the power path cleans up after the debugger. */
    if (req->addr < 0x2000u) {
        s_sram_enabled = true;
        sram_flag_sync();
    }
    return 0;
}

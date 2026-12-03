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
#include "freertos/queue.h"      /* dump_rom(): hand-over to the card writer  */
#include "freertos/task.h"

#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_rom_sys.h"
#include "esp_task.h"            /* ESP_TASK_MAIN_PRIO: the link task's level */
#include "esp_timer.h"           /* flash_wait(): completion polling deadline */
#include "hal/spi_ll.h"          /* bus_word(): the driver's own register ops */
#include "soc/gpio_reg.h"
#include "soc/spi_reg.h"         /* SPI_USR: bus_word()'s start/done bit      */
#include "esp_cpu.h"             /* bus_delay_us(): the cycle counter         */

#include "esp_link_cart.h"
#include "esp_link_sd_fat.h"

#define CART_SPI_HOST   SPI3_HOST      /* VSPI. SPI2 is the fat-pipe slave.  */

#define CART_RAIL_SETTLE_MS  10  /* TPS2116 soft start is ~1.3 ms; be lazy    */

/* OTG high -> 5 V on VBUS, before CART_EN may pass it to the slot. The BQ25616J
 * waits 30 ms from OTG high before it even starts the converter (SLUSDF7A
 * 9.3.4, condition 4), then soft-starts into whatever sits on VBUS. The ramp is
 * not in the datasheet, so this is the docs/usb-c-otg.md budget until VBUS has
 * been scoped -- paid once per session, not per byte. Too short shows up as a
 * logo-read failure ("no cartridge"), never as a bad dump: the rail is up or the
 * header does not read. */
#ifndef CART_BOOST_SETTLE_MS
#define CART_BOOST_SETTLE_MS 100
#endif

/* 1 (fw 1.45) = bus_word() without register reads, see there. 0 = the 1.43
 * sequence, if a re-dump ever fails its CRC and this is suspected. */
#ifndef CART_BUS_LEAN
#define CART_BUS_LEAN 1
#endif

/* 1 (fw 1.49) = force the late MISO sample at every clock, see
 * bus_word_prime(). 0 = whatever the driver picks for the clock. */
#ifndef CART_MISO_HALFCLK
#define CART_MISO_HALFCLK 1
#endif

/* 1 (fw 1.49) = walk the clock up at cart power-up, see bus_tune(). */
#ifndef CART_BUS_TUNE
#define CART_BUS_TUNE 1
#endif

#define CART_JOB_BUF        4096u   /* HEAP, never the stack                  */
#define CART_JOB_STACK      6144u   /* FatFs + VFS underneath us              */
#define CART_JOB_PRIO       4u      /* core 1, where nothing else needs to run */

/* --------------------------------------------------------------- state -- */

static bool     s_pins_ready;
static bool     s_bus_up;                 /* SPI3 claimed                     */
static uint8_t  s_power = ESP_LINK_CART_PWR_OFF;
static bool     s_acc_en;                 /* accessory enabled (acc_en_set)   */
static bool     s_pr1_inv;                /* board has the PR1 inverter       */
static bool     s_mode_sel_ready;         /* MODE_SEL is an output yet        */
static uint32_t s_nrd_bit;                /* 1u << nRD's pin; 0 until known   */
static bool     s_otg;                    /* board has the boost on GPIO4     */
#if CART_RAIL_SPLIT
static bool     s_rail_ready;             /* the rail-split pins driven       */
#endif
static bool     s_sram_enabled;           /* we wrote 0x0A to 0x0000          */
static uint8_t  s_mbc = ESP_LINK_CART_MBC_NONE;
static uint32_t s_clock_hz = CART_DEFAULT_CLOCK_HZ;

/* Paid once per byte, so these two ARE the dump time.  Runtime-settable from
 * the link (esp_link_cart_power_t) because walking them down is a bench job. */
static uint32_t s_settle_us = CART_DEFAULT_SETTLE_US;
static uint32_t s_access_us = CART_DEFAULT_ACCESS_US;

static spi_device_handle_t s_dev;
#if CART_SPLIT_MISO
/* False until the first transfer after bus_up() has gone through the driver
 * and so configured the peripheral -- see bus_word(). */
static bool s_bus_primed;
/* The bit length the peripheral is currently set to (0 = unknown), kept so the
 * per-byte path never has to rewrite it. See bus_word(). */
static unsigned s_bus_bits;
#endif
/* CPU cycles per microsecond, for bus_delay_us(). */
static uint32_t s_ticks_per_us;

static TaskHandle_t      s_job;
static volatile bool     s_job_abort;
static esp_link_cart_status_t s_st;

/* ---------------------------------------------------------------- pins -- *
 * Every pin in the hot loop is below 32, so the single-cycle set/clear
 * registers cover all of them.  gpio_set_level() is ~1 us of function call and
 * this loop runs a few million times per dump; REG_WRITE is ~40 ns. */
#define PIN_HI(p) REG_WRITE(GPIO_OUT_W1TS_REG, 1u << (p))
#define PIN_LO(p) REG_WRITE(GPIO_OUT_W1TC_REG, 1u << (p))

/* nRD's pin is a board constant that arrives with the first CART_POWER
 * (nrd_init), so it is a mask in RAM rather than a shift by a literal. One
 * extra load against a strobe paid in microseconds. Writing 0 to W1TS/W1TC
 * changes nothing, so before nrd_init these touch no pin at all. */
#define NRD_HI() REG_WRITE(GPIO_OUT_W1TS_REG, s_nrd_bit)
#define NRD_LO() REG_WRITE(GPIO_OUT_W1TC_REG, s_nrd_bit)

/* The write strobe. Before v6, nWR IS U6's OE. With CART_RAIL_SPLIT U6 has its
 * own DATA_OE pin (no U23 gate), so both bits go in ONE register write on both
 * edges: U6 drives exactly while nWR is low, as the hardwired OE did, and the
 * cart still owns the data bus at every other instant. Same bank, so no skew,
 * and the §4.4 hold on the release is unchanged. */
#if CART_RAIL_SPLIT
#define WR_MASK ((1u << CART_PIN_nWR) | (1u << CART_PIN_DATA_OE))
#else
#define WR_MASK (1u << CART_PIN_nWR)
#endif
#define WR_HI() REG_WRITE(GPIO_OUT_W1TS_REG, WR_MASK)
#define WR_LO() REG_WRITE(GPIO_OUT_W1TC_REG, WR_MASK)

/* esp_rom_delay_us()'s own wait -- the CPU cycle counter against ticks-per-us
 * -- inlined, because the per-byte path pays it twice a byte and the call is a
 * visible slice of a 1 us delay. Never shorter than asked. */
static inline __attribute__((always_inline)) void bus_delay_us(uint32_t us)
{
    if (!s_ticks_per_us) {
        esp_rom_delay_us(us);                /* before the first bus_up()    */
        return;
    }
    const uint32_t t0 = esp_cpu_get_cycle_count();
    const uint32_t n  = us * s_ticks_per_us;
    while (esp_cpu_get_cycle_count() - t0 < n) {
    }
}

#if CART_PIN_LATCH_IN >= 32 || CART_PIN_LATCH_ADD >= 32 || \
    CART_PIN_LATCH_OUT >= 32 || CART_PIN_nRD >= 32 || \
    CART_PIN_nRD_SWAPPED >= 32 || \
    CART_PIN_nWR >= 32 || CART_PIN_CS_SRAM >= 32
#error "hot-loop pins must be < 32 for the W1TS/W1TC fast path"
#endif
#if CART_RAIL_SPLIT && (CART_PIN_ADD_OE >= 32 || CART_PIN_DATA_OE >= 32)
#error "GBA bus pins must be < 32 for the W1TS/W1TC fast path"
#endif

/* The parked state, and the ONLY state the bus may be in when CART_VCC moves.
 * Strobes deasserted, latches low, so nothing is asserted into a rail that is
 * coming up or going down.  Note GPIO4 (nRD before the v6 swap) resets with an
 * internal PULL-DOWN, i.e. the ESP wakes with the read strobe asserted --
 * parking before the rail is not defensive, it is required.  nRD is a no-op
 * here until nrd_init has said which pin it is. */
static void bus_park(void)
{
    NRD_HI();
    WR_HI();                       /* also floats U6's outputs (its OE)       */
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
                          (1ULL << CART_PIN_nWR)       |
                          (1ULL << CART_PIN_CS_SRAM)   |
                          (1ULL << CART_PIN_CART_EN)
#if !CART_RAIL_SPLIT
                        | (1ULL << CART_PIN_ACC_EN)
#endif
                          ;
    /* NOT MODE_SEL: its OFF level depends on the board (mode_sel_init), and
     * this runs from CART_STATUS too, before the console has said which board
     * it is. Left as an input, the board's own pull holds the rail off on
     * either revision.
     * NOT nRD either, for the same reason with a worse failure: on a v6 board
     * GPIO4 is the boost's OTG enable, so "parking nRD high" there would turn
     * the 5 V boost on (nrd_init).
     * NOT the rail-split pins (RAIL_SEL, ADD_OE, nCS_SRAM2, DATA_OE) either:
     * on a board that is not the one this image was built for, GPIO27 is the
     * fat-pipe CS the IO expander drives. They wait for a CART_POWER that
     * confirms the board (rail_split_init).
     * CART_EN itself moves with the split (GPIO12 on v6, 32 before) and IS
     * driven here, low. On the wrong board that lands on the other image's
     * pin: v6's GPIO12 is unconnected on older boards, and older images'
     * GPIO32 is v6's nCS_SRAM2, which reaches the slot only through U4, on a
     * rail that CART_EN's pull-down is holding off.
     * With CART_RAIL_SPLIT, ACC_GPIO below IS LATCH_OUT, already in the mask,
     * and both want low; ACCESSORY mode turns it into an input (acc_gpio_*).
     * The v6 accessory enable is nCS_SRAM2's pin, so it waits for
     * rail_split_init with the others (acc_en_set). */

    /* Levels BEFORE direction: an output pin briefly driving its reset level is
     * a glitch on the cart connector, and CART_EN's glitch is "5 V for a few
     * microseconds".  Same ordering rule as the RP2350 side's LED bring-up. */
    gpio_set_level(CART_PIN_CART_EN,  0);   /* TPS2116 MODE low  = shutdown   */
#if CART_RAIL_SPLIT
    gpio_set_level(CART_PIN_ACC_GPIO, 0);   /* LATCH_OUT's idle level         */
#else
    gpio_set_level(CART_PIN_ACC_EN,   0);   /* active high: not enabled       */
#endif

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
#if CART_SPLIT_MISO
    /* A new device (possibly a new clock): its configuration reaches the
     * peripheral with the next driver transaction, so the next transfer must
     * be one. */
    s_bus_primed = false;
    s_bus_bits   = 0;
#endif
    s_ticks_per_us = esp_rom_get_cpu_ticks_per_us();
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

#if CART_SPLIT_MISO
/* One full-duplex transfer of up to 32 bits, done on the SPI3 registers.
 *
 * WHY NOT THE DRIVER. spi_device_polling_transmit() cost ~21 us per call on
 * hardware (bus lock, descriptor checks, buffer set-up -- at 160 MHz, -Os,
 * driver in flash) around a transfer of 2-3 us, and the bus makes one or two
 * calls per cartridge byte. That overhead WAS the 30 s a 1 MB dump took, and
 * most of the 3.5 s a 32 KB save restore took. docs/cart-dumping.md 4.5 had
 * this down as the first step once there was a real measurement.
 *
 * WHY THIS IS NOT A NEW WAY OF DRIVING THE BUS. The first transfer after
 * bus_up() still goes through spi_device_polling_transmit(), and that is what
 * loads the device configuration -- clock divider, mode 0, bit order, full
 * duplex, no command/address/dummy phase, the MISO sampling point -- into the
 * peripheral. Those registers then hold. Every later transfer rewrites only
 * what the driver itself rewrites per transaction, with the same spi_ll_*
 * calls it makes: both bit lengths, the data word, start, wait for
 * trans_done. So the waveform on the pins is the one the driver produced and
 * the hardware validated; what is gone is the ~20 us of dead time between
 * transfers.
 *
 * Safe because SPI3 is this file's alone (the SD lease and the fat pipe are
 * on SPI2) and it only ever runs POLLING transactions, which never enable the
 * driver's interrupt -- nothing else touches these registers in between.
 *
 * Word layout is spi_ll_write_buffer()'s and spi_ll_read_buffer()'s: byte 0
 * of the little-endian word goes out first (MSB first), and the first byte in
 * comes back in byte 0. */
/* The first transfer after bus_up(), through the driver. Out of line so that
 * bus_word() itself is small enough to inline into the per-byte loop. */
static __attribute__((noinline)) uint32_t bus_word_prime(uint32_t tx,
                                                         unsigned nbits)
{
    uint32_t rx = 0;
    spi_transaction_t t = { 0 };
    t.length    = nbits;
    t.rxlength  = nbits;
    t.tx_buffer = &tx;
    t.rx_buffer = &rx;
    if (spi_device_polling_transmit(s_dev, &t) == ESP_OK) {
        s_bus_primed = true;
#if CART_MISO_HALFCLK
        /* Sample MISO half a clock LATE, at every clock. The driver only does
         * this below ~13 MHz (spi_hal_cal_timing: it assumes the input path is
         * the GPIO matrix's ~25 ns and nothing else), and drops it above --
         * which is exactly where 13.33 MHz failed on hardware (2026-09-25).
         * The '165 read-back round trip measured > 75 ns: SCLK out through the
         * matrix, the '165's clk->QH, the mux, MISO back through the matrix.
         * Sampling half a clock late accepts a round trip of up to 1.5 bit
         * times. Mode 2 is the late edge for SPI mode 0 (spi_hal_setup_trans). */
        SPI_LL_GET_HW(CART_SPI_HOST)->ctrl2.miso_delay_mode = 2;
        SPI_LL_GET_HW(CART_SPI_HOST)->ctrl2.miso_delay_num  = 0;
#endif
    }
    return rx;
}

/* always_inline, with bus_delay_us() and cart_strobe_capture(): at -Os all
 * three were out-of-line calls on the windowed ABI, three per byte, deep enough
 * in job_task's call chain to spill register windows. */
static inline __attribute__((always_inline)) uint32_t bus_word(uint32_t tx,
                                                               unsigned nbits)
{
    spi_dev_t *const hw = SPI_LL_GET_HW(CART_SPI_HOST);

    if (!s_bus_primed) {
        return bus_word_prime(tx, nbits);
    }
#if CART_BUS_LEAN
    /* NO REGISTER READS BUT THE TWO THAT CARRY INFORMATION. Solved from 1.43's
     * measured dump (7.3 us/byte) and restore (~24 us/byte) together: a
     * transfer cost ~4.7 us against 2 us of clocks. The difference was the
     * spi_ll_* calls, every one a bitfield read-modify-write of an APB
     * register -- five reads per byte across a clock-domain crossing, before
     * the transfer even starts. So:
     *   - the bit lengths are only written when they CHANGE (a dump's block
     *     loop is 16 bits every time, so never);
     *   - start is a whole-register write of SPI_USR, not a set of the bit
     *     (nothing else in SPI_CMD is ever set on a user-mode master);
     *   - completion is SPI_USR clearing itself, which the TRM specifies for
     *     this bit (and which IDF's own flash LL polls the same way, straight
     *     after writing it), rather than trans_done -- which would need
     *     clearing first.
     *     trans_done is left set; its interrupt is allocated DISABLED by the
     *     driver and only enabled for queued transactions, which this bus
     *     never makes, and the driver clears it itself before any transfer
     *     of its own (the priming one included).
     * CART_BUS_LEAN 0 puts back the 1.43 sequence. */
    if (nbits != s_bus_bits) {
        spi_ll_set_mosi_bitlen(hw, nbits);
        spi_ll_set_miso_bitlen(hw, nbits);   /* full duplex: always == mosi */
        s_bus_bits = nbits;
    }
    hw->data_buf[0] = tx;
    hw->cmd.val = SPI_USR;
    while (hw->cmd.val & SPI_USR) {
    }
    return hw->data_buf[0];
#else
    spi_ll_set_mosi_bitlen(hw, nbits);
    spi_ll_set_miso_bitlen(hw, nbits);   /* full duplex: always == mosi len */
    spi_ll_clear_int_stat(hw);
    hw->data_buf[0] = tx;
    spi_ll_user_start(hw);
    while (!spi_ll_usr_is_done(hw)) {
    }
    return hw->data_buf[0];
#endif
}

static void bus_write(const uint8_t *tx, int nbits)
{
    uint32_t w = 0;
    memcpy(&w, tx, (size_t)(nbits + 7) / 8);
    (void)bus_word(w, (unsigned)nbits);
}

/* Full duplex: clock out zeros, keep what comes back. */
static void bus_read(uint8_t *rx, int nbits)
{
    const uint32_t w = bus_word(0, (unsigned)nbits);
    memcpy(rx, &w, (size_t)(nbits + 7) / 8);
}
#else
static void bus_write(const uint8_t *tx, int nbits)
{
    spi_transaction_t t = { 0 };
    t.length    = (size_t)nbits;
    t.tx_buffer = tx;
    spi_device_polling_transmit(s_dev, &t);
}

static void bus_read(uint8_t *rx, int nbits)
{
    spi_transaction_t t = { 0 };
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
    spi_device_polling_transmit(s_dev, &t);
}
#endif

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
static inline __attribute__((always_inline)) void cart_strobe_capture(bool sram)
{
    if (sram) {
        PIN_LO(CART_PIN_CS_SRAM);
    }
    bus_delay_us(s_settle_us);

    NRD_LO();
    bus_delay_us(s_access_us);

    /* Snapshot WHILE the read strobe is still asserted.  The bus is only valid
     * during the strobe; latching after nRD rises captures a floating bus. */
    PIN_LO(CART_PIN_LATCH_IN);
    PIN_HI(CART_PIN_LATCH_IN);

    NRD_HI();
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
 * With split MISO each byte is ONE full-duplex 16-bit transaction.  All four
 * registers share the clock, so the 8 clocks that bring in the byte U5
 * captured for the current address (QH, D7 first) are ALSO the first 8 clocks
 * of the NEXT address going into the '595 chain (A15 first).  After 16 clocks
 * the 16-stage chain holds exactly the 16 bits sent, and the second byte back
 * is whatever U5's DS pin shifted in -- junk, dropped.  One transaction and one
 * strobe per byte.
 *
 * This was 24 clocks with a junk byte sent first, after doc 4.2's "24 clocks
 * per byte, minimum" -- true of a read FOLLOWED by an address write, which is
 * what 4.2 describes, but here the two overlap.  8 fewer clocks is 1 us a byte
 * at 8 MHz.  CART_PIPE_BITS 24 puts the old framing back.
 *
 * (The read clocks still corrupt the address chain, which is why there is no
 * "increment the address" shortcut to be had here -- see doc 4.2.) */
#ifndef CART_PIPE_BITS
#define CART_PIPE_BITS 16
#endif
#if CART_PIPE_BITS != 16 && CART_PIPE_BITS != 24
#error "CART_PIPE_BITS must be 16 or 24"
#endif

/* 1 (fw 1.46) = ROM block reads run one address AHEAD with nRD held low, see
 * cart_read_rom_stream(). 0 = the 1.45 per-byte strobe, if a re-dump ever fails
 * its CRC and this is suspected. */
#ifndef CART_ROM_STREAM
#define CART_ROM_STREAM 1
#endif

#if CART_SPLIT_MISO && CART_PIPE_BITS == 16 && CART_ROM_STREAM
/* The ROM-side block read with the access time HIDDEN inside the transfer.
 *
 * 1.45 paid settle + access (2 us) AFTER each transfer, because the address a
 * byte is read from only reached the '595 outputs once the transfer carrying it
 * had finished. But the '595 storage register holds its outputs while the shift
 * stages fill behind it, so the transfer can carry the address AFTER next:
 *
 *     capture byte i -> latch addr i+1 -> transfer (out: byte i, in: addr i+2)
 *
 * and the cartridge gets the whole transfer (16 clocks, >= 1.6 us at any clock
 * this bus runs) to answer for addr i+1 before byte i+1 is captured. A mask ROM
 * or repro flash needs ~150-200 ns. So settle_us/access_us are NOT paid here;
 * the prime transfer below covers the first byte the same way.
 *
 * nRD stays LOW for the whole block, which is what a real DMG does for every
 * non-write cycle -- the address changes under an asserted read strobe and ROM
 * outputs simply follow it. Capture still happens WITH nRD low, as 4.3 requires.
 * ROM only: SRAM keeps the per-byte CS/nRD strobe in cart_read_block(), and
 * single reads (NOR status polling, which needs OE toggles) use cart_read().
 *
 * The last transfer shifts in an address that is never latched, so nothing
 * outside [base, base+n) is ever driven onto the cartridge. */
/* CPU cycles cart_read_rom_stream() spent inside bus_word(), summed across a
 * dump for the status profile (esp_link_cart_status_t.rd_xfer_ms). */
static uint64_t s_prof_xfer_cyc;

static void cart_read_rom_stream(uint16_t base, uint32_t n, uint8_t *dst)
{
    uint32_t xfer = 0;
#define ROM_STREAM_TX(a) ((uint32_t)((uint16_t)(a) >> 8) | \
                          ((uint32_t)((a) & 0xFFu) << 8))
    addr_set(base);                              /* addr 0 on the pins        */
    NRD_LO();
    (void)bus_word(ROM_STREAM_TX(base + 1u), 16); /* addr 1 in; addr 0's access */

    for (uint32_t i = 0; i < n; ++i) {
        PIN_LO(CART_PIN_LATCH_IN);               /* snapshot byte i into U5   */
        PIN_HI(CART_PIN_LATCH_IN);
        if (i + 1u < n) {
            PIN_HI(CART_PIN_LATCH_ADD);          /* addr i+1 on the pins      */
            PIN_LO(CART_PIN_LATCH_ADD);
        }
        const uint32_t c0 = esp_cpu_get_cycle_count();
        dst[i] = (uint8_t)bus_word(ROM_STREAM_TX(base + i + 2u), 16);
        xfer += esp_cpu_get_cycle_count() - c0;
    }

    NRD_HI();
    s_prof_xfer_cyc += xfer;
#undef ROM_STREAM_TX
}
#endif

static void cart_read_block(uint16_t base, uint32_t n, uint8_t *dst, bool sram)
{
#if CART_SPLIT_MISO && CART_PIPE_BITS == 16 && CART_ROM_STREAM
    if (!sram) {
        cart_read_rom_stream(base, n, dst);
        return;
    }
#endif
#if CART_SPLIT_MISO
    addr_set(base);
    cart_strobe_capture(sram);

    for (uint32_t i = 0; i < n; ++i) {
        const uint16_t next = (uint16_t)(base + i + 1u);
        /* Byte 0 on the wire = byte 0 of the word (see bus_word). */
#if CART_PIPE_BITS == 16
        const uint32_t tx = (uint32_t)(next >> 8) |
                            ((uint32_t)(next & 0xFFu) << 8);
#else
        const uint32_t tx = ((uint32_t)(next >> 8) << 8) |
                            ((uint32_t)(next & 0xFFu) << 16);
#endif
        dst[i] = (uint8_t)bus_word(tx, CART_PIPE_BITS);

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

#if CART_RAIL_SPLIT
/* ----------------------------------------------------------- GBA bus -- *
 * docs/cart-dumping.md 7.6. A GBA ROM read: the halfword address on AD0-AD15
 * (U7/U8) and A16-A23 (U6, pins 22-29), /CS (pin 5) falls and the ROM latches
 * it, AD0-AD15 are RELEASED (ADD_OE high), and each /RD pulse then returns the
 * next halfword on AD0-AD15, auto-incrementing on /RD's rising edge within a
 * 128 KB block.
 *
 * U6 is only on the bus for the burst: DATA_OE low for its length, high
 * otherwise. nCS_SRAM2 is not involved and stays at its pull's level (high =
 * pin 30 driven high through U4D, /CS2 deasserted), so an idle GBA slot
 * selects nothing.
 *
 * Read back through three chained '165s: U5 (pins 22-29, here just U6's own
 * A16-A23), then U25 (AD8-AD15), then U24 (AD0-AD7). ASSUMED, NOT YET SEEN ON
 * HARDWARE: each '165's H input carries its highest bit, as SHIFT_D7 does on
 * U5, so the 24-bit word arrives A23..A16, AD15..AD8, AD7..AD0. A swapped or
 * mirrored result in esp_link_cart_gba_probe()'s first_word is this. */

/* ADD_OE released -> first /RD. A GB cartridge in the slot sees AD15 as its
 * A15, and its ROM only stays off pins 22-29 (which U6 is driving) once the
 * board's pull-up has lifted A15 past VIH. 10-47k into ~40 pF of cart and
 * '595 output is <= ~2 us per time constant; this is 5 of the slowest. */
#define GBA_RELEASE_US 10u
#define GBA_HDR_BYTES  0xC0u

/* The data-out register's 8 bits, latched. On the GB bus they reach the cart
 * only under nWR; here they are A16-A23. */
static void data_out_set(uint8_t v)
{
    bus_write(&v, 8);
    PIN_HI(CART_PIN_LATCH_OUT);
    PIN_LO(CART_PIN_LATCH_OUT);
}

/* `n` halfwords from halfword address `hw` (byte address / 2). The caller keeps
 * the burst inside one 128 KB block: the cart's counter does not carry into
 * A16. */
static void gba_read_rom(uint32_t hw, uint32_t n, uint16_t *dst)
{
    data_out_set((uint8_t)(hw >> 16));       /* A16-A23 into U6's storage    */
    addr_set((uint16_t)hw);                  /* AD0-AD15 latched, still Hi-Z */
    PIN_LO(CART_PIN_DATA_OE);                /* U6 onto pins 22-29           */
    PIN_LO(CART_PIN_ADD_OE);                 /* AD0-AD15 onto pins 6-21      */
    bus_delay_us(s_settle_us);
    PIN_LO(CART_PIN_CS_SRAM);                /* pin 5 = ROM /CS: latches     */
    bus_delay_us(s_settle_us);
    PIN_HI(CART_PIN_ADD_OE);                 /* the cart owns AD0-AD15 now   */
    bus_delay_us(GBA_RELEASE_US);

    for (uint32_t i = 0; i < n; ++i) {
        NRD_LO();
        bus_delay_us(s_access_us);
        PIN_LO(CART_PIN_LATCH_IN);           /* snapshot all 24 bits         */
        PIN_HI(CART_PIN_LATCH_IN);
        NRD_HI();                            /* rising edge: next halfword   */
        /* Zeros out shift junk through the '595 chains; nothing is latched,
         * so the pins do not move. */
        const uint32_t w = bus_word(0, 24);
        dst[i] = (uint16_t)((((w >> 8) & 0xFFu) << 8) | ((w >> 16) & 0xFFu));
    }

    PIN_HI(CART_PIN_CS_SRAM);
    PIN_HI(CART_PIN_DATA_OE);                /* U6 off the bus again         */
}
#endif

static void cart_write(uint16_t addr, uint8_t val, bool sram)
{
    addr_set(addr);

    bus_write(&val, 8);
    PIN_HI(CART_PIN_LATCH_OUT);        /* byte now on U6's pins, still Hi-Z   */
    PIN_LO(CART_PIN_LATCH_OUT);

    if (sram) {
        PIN_LO(CART_PIN_CS_SRAM);
    }
    bus_delay_us(s_settle_us);

    /* nWR and U6's output enable move together (WR_LO), so this one edge both
     * presents the data and asks the cart to take it.  The buffer delay in
     * front of the cart is what buys the (thin, ~7 ns) hold time on the
     * release -- see §4.4. */
    WR_LO();
    bus_delay_us(s_access_us);
    WR_HI();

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
    case ESP_LINK_CART_MBC_MBC7:
        cart_write(0x2000, (uint8_t)(bank & 0x7Fu), false);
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
    /* MBC7 has a SECOND gate: its registers answer only with 0x40 written to
     * 0x4000-0x5FFF as well (Pan Docs, MBC7 "RAM Enable 2"). */
    if (s_mbc == ESP_LINK_CART_MBC_MBC7) {
        cart_write(0x4000, on ? 0x40u : 0x00u, false);
    }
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
 * it by accident.
 *
 * READ ONLY (fw 1.56). The MBC3's clock-domain crossing is clocked by PHI (MBC3
 * pin 29, cart pin 2), and this board does not drive cart pin 2. Without it a
 * latch is never taken within a session and writes land late, scrambled into
 * the wrong registers, or not at all -- fw 1.51-1.55 tried every timing and
 * ordering on a Crystal JP (MBC30) and one run left the clock HALTED. FlashGBX
 * refuses clock access on these carts without PHI for the same reason. What
 * does hold: the latched set is fresh at power-up, so the FIRST read in a
 * session is the real time, and a dump is exactly that. The console's clock is
 * the game's clock (cart_app.h, OUR RTC IS THE CLOCK); a restore leaves the
 * cartridge's clock alone. */
#define RTC_REG_BASE 0x08u   /* S, M, H, DL, DH at 0x08..0x0C                 */

/* Pan Docs, MBC3: "When accessing the RTC Registers, it is recommended to
 * execute a 4 us delay (4 Cycles in Normal Speed Mode) between the separate
 * accesses."  The driver's per-transfer overhead used to space these ~50 us
 * apart by accident; bus_word() packs bus cycles a few us apart, and closer
 * still if the settle/access knobs are walked down, so the gap is now said
 * out loud.  It is ~25 accesses per job, so it costs nothing. */
#define RTC_ACCESS_GAP_US 4u

static void rtc_wr(uint16_t addr, uint8_t val, bool sram)
{
    cart_write(addr, val, sram);
    esp_rom_delay_us(RTC_ACCESS_GAP_US);
}

static void mbc3_rtc_latch(void)
{
    rtc_wr(0x6000, 0x00, false);
    rtc_wr(0x6000, 0x01, false);
}

/* Caller must have SRAM enabled (mbc_ram_enable) -- the clock is behind the
 * same gate.  Restores the RAM bank selection afterwards is the CALLER's job. */
static void mbc3_rtc_read(uint8_t out[5])
{
    mbc3_rtc_latch();
    for (unsigned i = 0; i < 5; ++i) {
        rtc_wr(0x4000, (uint8_t)(RTC_REG_BASE + i), false);
        out[i] = cart_read(0xA000, true);
        esp_rom_delay_us(RTC_ACCESS_GAP_US);
    }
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

/* ----------------------------------------------------------- MBC7 EEPROM --
 *
 * MBC7 (Kirby Tilt 'n' Tumble, Command Master) keeps its save in a Microchip
 * 93LC56 serial EEPROM (Command Master: 93LC66), which the cartridge bus never
 * addresses. The MBC7 register at 0xAx8x mirrors four of its pins -- bit 7 CS,
 * bit 6 CLK, bit 1 DI, bit 0 DO -- and the save is bit-banged through it, MSB
 * first: a start bit, 2 opcode bits, 8 address bits, then 16 data bits (Pan
 * Docs, MBC7). One READ per word rather than a sequential read: it costs a
 * frame's worth of time on 128 words and assumes nothing about auto-increment.
 *
 * NO PHI NEEDED. That CLK is a register bit on the data bus, not cart pin 2;
 * only the accelerometer samples on PHI, and the console emulates tilt with
 * its own IMU. sanni's cartreader reads and writes this EEPROM the same way
 * with PHI held static (GB.ino, PR #808, tested on Korokoro Kirby).
 *
 * The .sav layout is the emulator's (walnut_cgb.h, __gb_mbc7_eeprom_clock):
 * word N big-endian, MSB at byte 2N. Other tools differ -- sanni's files are
 * little-endian words -- so a save from elsewhere may need its bytes swapped. */
#define EEP_REG        0xA080u
#define EEP_CS         0x80u
#define EEP_CLK        0x40u
#define EEP_DI         0x02u
#define EEP_DO         0x01u
#define EEP_OP_EXT     0x0u    /* sub-op in the top two address bits      */
#define EEP_OP_WRITE   0x1u
#define EEP_OP_READ    0x2u
#define EEP_EXT_EWEN   0xC0u   /* erase/write enable                      */
#define EEP_EXT_EWDS   0x00u   /* erase/write disable                     */
/* 93LC56 self-timed write: 6 ms max (Microchip DS21794). */
#define EEP_WRITE_TIMEOUT_US 20000

/* Through the same A000-window cycle a Game Boy makes, /CS included. */
static void eep_set(uint8_t v)
{
    cart_write(EEP_REG, v, true);
}

/* One bit into DI, taken on CLK's rising edge; CS stays high. */
static void eep_bit(unsigned b)
{
    const uint8_t di = b ? EEP_DI : 0u;
    eep_set((uint8_t)(EEP_CS | di));
    eep_set((uint8_t)(EEP_CS | EEP_CLK | di));
}

/* A fresh CS high, the start bit, the opcode and the address. The 93LC56
 * ignores the address MSB (128 words); the 93LC66 uses all 8. */
static void eep_cmd(uint8_t op, uint8_t addr)
{
    eep_set(0x00u);
    eep_set(EEP_CS);
    eep_bit(1u);
    eep_bit(op & 2u);
    eep_bit(op & 1u);
    for (int i = 7; i >= 0; --i) {
        eep_bit((addr >> i) & 1u);
    }
}

/* Clock once more and sample DO. */
static unsigned eep_clock_do(void)
{
    eep_set(EEP_CS);
    eep_set((uint8_t)(EEP_CS | EEP_CLK));
    return cart_read(EEP_REG, true) & EEP_DO;
}

static uint16_t eep_read_word(uint8_t addr)
{
    eep_cmd(EEP_OP_READ, addr);
    /* The last address bit leaves the dummy 0 on DO; each rising edge after it
     * presents the next data bit, D15 first. */
    uint16_t w = 0;
    for (unsigned i = 0; i < 16; ++i) {
        w = (uint16_t)((w << 1) | eep_clock_do());
    }
    eep_set(0x00u);
    return w;
}

/* CS low starts the self-timed write; with CS back high DO reads 0 while it
 * is busy and 1 once it is done. Clocked while polling, as sanni's is -- with
 * DI low those are only leading zeros, which the EEPROM ignores. */
static bool eep_wait_ready(void)
{
    eep_set(0x00u);
    eep_set(EEP_CS);
    const int64_t t0 = esp_timer_get_time();
    bool ready = false;
    while (!(ready = eep_clock_do()) &&
           esp_timer_get_time() - t0 < EEP_WRITE_TIMEOUT_US) {
    }
    eep_set(0x00u);
    return ready;
}

static void eep_ext(uint8_t sub)
{
    eep_cmd(EEP_OP_EXT, sub);
    eep_set(0x00u);
}

/* The whole EEPROM into `out` (2 * words bytes, emulator byte order). Read
 * twice and compared: unlike a ROM there is no checksum to catch a bad read,
 * and a save that dumped wrong is written back wrong later. Needs the gates
 * open (mbc_ram_enable). */
static int32_t eep_dump(uint8_t *out, uint8_t *scratch, uint32_t bytes)
{
    const uint32_t words = bytes / 2u;
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
        for (uint32_t w = 0; w < words; ++w) {
            const uint16_t v = eep_read_word((uint8_t)w);
            out[w * 2u]      = (uint8_t)(v >> 8);
            out[w * 2u + 1u] = (uint8_t)v;
        }
        for (uint32_t w = 0; w < words; ++w) {
            const uint16_t v = eep_read_word((uint8_t)w);
            scratch[w * 2u]      = (uint8_t)(v >> 8);
            scratch[w * 2u + 1u] = (uint8_t)v;
        }
        if (memcmp(out, scratch, words * 2u) == 0) {
            return 0;
        }
        vTaskDelay(1);
    }
    return ESP_LINK_CART_ERR_VERIFY;
}

/* Write `in` (2 * words bytes, emulator byte order) onto the EEPROM. Only the
 * words that differ are programmed -- a Play Cartridge write-back usually
 * changes a handful -- and every word is read back after. Write-disabled again
 * on every way out. Needs the gates open (mbc_ram_enable). */
static int32_t eep_restore(const uint8_t *in, uint32_t bytes)
{
    const uint32_t words = bytes / 2u;
    int32_t err = 0;

    eep_ext(EEP_EXT_EWEN);
    for (uint32_t w = 0; w < words && !err; ++w) {
        if (s_job_abort) {
            err = ESP_LINK_CART_ERR_ABORTED;
            break;
        }
        const uint16_t want = (uint16_t)((in[w * 2u] << 8) | in[w * 2u + 1u]);
        if (eep_read_word((uint8_t)w) != want) {
            eep_cmd(EEP_OP_WRITE, (uint8_t)w);
            for (int i = 15; i >= 0; --i) {
                eep_bit((want >> i) & 1u);
            }
            if (!eep_wait_ready() || eep_read_word((uint8_t)w) != want) {
                err = ESP_LINK_CART_ERR_VERIFY;
            }
        }
        s_st.done += 2u;
    }
    eep_ext(EEP_EXT_EWDS);
    return err;
}

/* Command Master is the one MBC7 game on a 93LC66 (512 bytes); FlashGBX and
 * sanni both single it out by its header. Everything else has the 93LC56. */
static uint32_t mbc7_eeprom_bytes(const esp_link_cart_info_t *info)
{
    if (memcmp(info->code, "KCEJ", 4) == 0 ||
        (info->title_len == 7 && memcmp(info->title, "CMASTER", 7) == 0)) {
        return 512u;
    }
    return 256u;
}

/* Defined with the flasher, down in the flash section, but called from the
 * PROBE: "did a NOR flash answer" is the genuine-vs-reproduction test the
 * confirm sheet colours its title with, and it has to be the same routine the
 * flasher uses or the two would disagree about the same cartridge. */
static bool flash_probe(void);
/* Its answer, read back through accessors rather than by hoisting the s_fl_*
 * statics up here: they belong with the flasher that maintains them, and a
 * second tentative definition of the same object is the sort of thing that
 * compiles today and stops compiling on the next toolchain. */
static uint8_t flash_id_mfr(void);
static uint8_t flash_id_dev(void);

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

#if CART_SPLIT_MISO && CART_BUS_TUNE
static void bus_tune(uint32_t max_hz);
#endif

/* The MODE_SELECT level that, with MODE (CART_EN) low, holds the TPS2116 in
 * SHUTDOWN. MODE low alone is NOT off: MODE low + PR1 low passes the HIGHER
 * input, i.e. 5 V (datasheet 7.6.1; measured 5.1 V on 2026-10-02). PR1 must be
 * high, and on a reworked board MODE_SELECT reaches PR1 through an inverter. */
static inline int mode_sel_off(void)
{
    return s_pr1_inv ? 0 : 1;
}

static void mode_sel_init(void)
{
    if (s_mode_sel_ready) {
        return;
    }
    gpio_set_level(CART_PIN_MODE_SEL, mode_sel_off());   /* level before dir */
    gpio_config_t oc = {
        .pin_bit_mask = 1ULL << CART_PIN_MODE_SEL,
        .mode         = GPIO_MODE_OUTPUT,
        .pull_up_en   = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    gpio_config(&oc);
    s_mode_sel_ready = true;
}

/* nRD's pin, from the board flag. Latched by the FIRST CART_POWER and never
 * moved after: it is a board constant, and un-driving a pin that has been
 * strobing the cart would leave it floating against whatever else is on it.
 * The pin that is NOT nRD is not touched at all -- on v6 that is GPIO4, the
 * boost's OTG enable, and its own pull-down keeps the boost off. */
static void nrd_init(bool swapped)
{
    if (s_nrd_bit) {
        return;
    }
    const int pin = swapped ? CART_PIN_nRD_SWAPPED : CART_PIN_nRD;
    gpio_set_level(pin, 1);                  /* deasserted: level before dir */
    gpio_config_t oc = {
        .pin_bit_mask = 1ULL << pin,
        .mode         = GPIO_MODE_OUTPUT,
        .pull_up_en   = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    gpio_config(&oc);
    s_nrd_bit = 1u << pin;
}

/* The BQ25616J boost's OTG pin, from the same board flag as nRD -- it is the
 * pin nRD vacated. Latched once like nrd_init. Without the flag GPIO4 is nRD and
 * is never touched here. Low before output, and never gpio_reset_pin(): that
 * enables the internal pull-UP, which against the board's 100k pull-down sits
 * OTG at ~2.3 V, i.e. half on (docs/usb-c-otg.md). */
static void otg_init(bool present)
{
    if (s_otg || !present) {
        return;
    }
    gpio_set_level(CART_PIN_OTG, 0);         /* boost off: level before dir  */
    gpio_config_t oc = {
        .pin_bit_mask = 1ULL << CART_PIN_OTG,
        .mode         = GPIO_MODE_OUTPUT,
        .pull_up_en   = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    gpio_config(&oc);
    s_otg = true;
}

#if CART_RAIL_SPLIT
/* The pins the rail split moved, taken over at the levels the board's own pulls
 * already hold them at, so the hand-over is glitch-free: RAIL_SEL low (OFF, PR1
 * pulled up behind Q4), ADD_OE high (the MTDO strap's pull-up: address bus
 * released), nCS_SRAM2 high (10k pull-up: U4D holds pin 30 deasserted),
 * DATA_OE high (10k pull-up: U6 off the bus). Only after a CART_POWER has
 * confirmed the board -- see pins_init(). Latched once. */
static void rail_split_init(void)
{
    if (s_rail_ready) {
        return;
    }
    gpio_set_level(CART_PIN_RAIL_SEL, 0);    /* levels before direction     */
    gpio_set_level(CART_PIN_ADD_OE,   1);
    gpio_set_level(CART_PIN_nCS_SRAM2, 1);
    gpio_set_level(CART_PIN_DATA_OE,   1);
    gpio_config_t oc = {
        .pin_bit_mask = (1ULL << CART_PIN_RAIL_SEL) |
                        (1ULL << CART_PIN_ADD_OE)   |
                        (1ULL << CART_PIN_nCS_SRAM2) |
                        (1ULL << CART_PIN_DATA_OE),
        .mode         = GPIO_MODE_OUTPUT,
        .pull_up_en   = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    gpio_config(&oc);
    s_rail_ready = true;
}
#endif

/* The accessory enable. Before v6 it is ACC_EN, cart pin 22 through the mux,
 * active high. On v6 it is nACC_EN, cart pin 30 through U4D, active LOW
 * (esp_link_cart.h), which frees pin 22 as ACC_GPIO. Either way "off" is the
 * pin's pull level, so a call before the pin is an output changes nothing. */
static void acc_en_set(bool on)
{
#if CART_RAIL_SPLIT
    gpio_set_level(CART_PIN_nACC_EN, on ? 0 : 1);
#else
    gpio_set_level(CART_PIN_ACC_EN, on ? 1 : 0);
#endif
    s_acc_en = on;
}

#if CART_RAIL_SPLIT
/* GPIO22 is ACC_GPIO (cart pin 22, bidirectional) in ACCESSORY mode and
 * LATCH_OUT everywhere else. Released to an input before CART_EN connects the
 * mux, so the console never drives pin 22 at an accessory it hasn't been told
 * to; claimed back, low, only once the rail and the mux are off again. */
static void acc_gpio_release(void)
{
    gpio_set_direction(CART_PIN_ACC_GPIO, GPIO_MODE_INPUT);
}

static void acc_gpio_claim(void)
{
    PIN_LO(CART_PIN_LATCH_OUT);              /* level before direction       */
    gpio_set_direction(CART_PIN_LATCH_OUT, GPIO_MODE_OUTPUT);
}
#endif

int32_t esp_link_cart_power(const esp_link_cart_power_t *req)
{
    if (!req || req->mode > ESP_LINK_CART_PWR_GBA) {
        return ESP_LINK_CART_ERR_WRONG_MODE;
    }
    /* The board check comes before ANY pin is touched: an image built for the
     * other board must not drive a single moved pin (esp_link_cart.h). */
    const bool split = (req->flags & ESP_LINK_CART_PWRF_RAIL_SPLIT) != 0;
    if (split != (CART_RAIL_SPLIT != 0)) {
        return ESP_LINK_CART_ERR_BOARD;
    }
#if CART_RAIL_SPLIT
    /* RAIL_SEL reaches PR1 through the inverter; without it, "OFF" is 5 V. */
    if (!(req->flags & ESP_LINK_CART_PWRF_PR1_INV)) {
        return ESP_LINK_CART_ERR_BOARD;
    }
#else
    /* 3.3 V with the shift registers on the slot needs the split. */
    if (req->mode == ESP_LINK_CART_PWR_GBA) {
        return ESP_LINK_CART_ERR_WRONG_MODE;
    }
#endif
    pins_init();
    s_pr1_inv = (req->flags & ESP_LINK_CART_PWRF_PR1_INV) != 0;
    mode_sel_init();
#if CART_RAIL_SPLIT
    rail_split_init();
#endif
    nrd_init((req->flags & ESP_LINK_CART_PWRF_OTG) != 0);
    otg_init((req->flags & ESP_LINK_CART_PWRF_OTG) != 0);

    const uint32_t want_hz = req->clock_hz ? req->clock_hz
                                          : CART_DEFAULT_CLOCK_HZ;
    /* The accessory is only ever enabled in ACCESSORY mode, and only when asked:
     * the accessory contract (docs/accessory-port.md 3.2) is "not enabled
     * until the console says so". */
    const bool want_acc_en = req->mode == ESP_LINK_CART_PWR_ACCESSORY &&
                             (req->flags & ESP_LINK_CART_PWRF_ACC_EN);
    if (req->mode == s_power && s_power != ESP_LINK_CART_PWR_OFF &&
        want_hz == s_clock_hz) {
        acc_en_set(want_acc_en);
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
        /* Disable the accessory BEFORE its rail goes, so it sees a clean
         * enable-then-power ordering in both directions. */
        acc_en_set(false);
        bus_park();
        /* MODE first, then PR1 high. From CART that order keeps 5 V on the
         * cart (MODE low + PR1 low = the higher input) until the shutdown
         * lands, instead of dipping it to 3.3 V through a switchover. From
         * ACCESSORY on an unreworked board it passes MODE low + PR1 low for
         * two register writes -- far inside the break-before-make delay. */
#if CART_RAIL_SPLIT
        PIN_HI(CART_PIN_ADD_OE);           /* address drivers off the slot    */
#endif
        gpio_set_level(CART_PIN_CART_EN, 0);
        gpio_set_level(CART_PIN_MODE_SEL, mode_sel_off());
#if CART_RAIL_SPLIT
        /* The same order with the rail on its own pin: MODE (CART_EN) low,
         * then PR1 high. MODE_SEL above is only the mux now. */
        gpio_set_level(CART_PIN_RAIL_SEL, 0);
#endif
        vTaskDelay(pdMS_TO_TICKS(CART_RAIL_SETTLE_MS));
#if CART_RAIL_SPLIT
        acc_gpio_claim();                  /* mux off: LATCH_OUT again        */
#endif
        /* The boost is upstream of the TPS2116, so it goes LAST: the slot is
         * already shut down, and the cart never sees VBUS sag under it. */
        if (s_otg) {
            gpio_set_level(CART_PIN_OTG, 0);
        }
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
    /* The boost FIRST, so CART_EN passes a settled 5 V rather than a ramp. It
     * is always low here (OFF drops it), so this is a fresh rising edge every
     * session -- and toggling OTG is what clears a latched boost fault
     * (SLUSDF7A 9.3.5), so a fault never outlives the session it happened in.
     * A charger already on VBUS keeps the boost from starting at all (9.3.4,
     * condition 2) and powers the slot itself, which is fine either way.
     * ACCESSORY is 3.3 V and never boosts. */
    if (s_otg && req->mode == ESP_LINK_CART_PWR_CART) {
        gpio_set_level(CART_PIN_OTG, 1);
        vTaskDelay(pdMS_TO_TICKS(CART_BOOST_SETTLE_MS));
    }
#if CART_RAIL_SPLIT
    /* RAIL_SEL picks the rail (high = 5 V) and MODE_SEL the mux (high = B side,
     * the shift registers) -- GBA is the combination the split exists for. U6
     * powers up with junk in it but DATA_OE is high (bus_park), so in every
     * mode it stays off pins 22-29, where an accessory may be listening. */
    if (req->mode == ESP_LINK_CART_PWR_ACCESSORY) {
        acc_gpio_release();                  /* before CART_EN opens the mux */
    }
    gpio_set_level(CART_PIN_RAIL_SEL,
                   req->mode == ESP_LINK_CART_PWR_CART ? 1 : 0);
    gpio_set_level(CART_PIN_MODE_SEL,
                   req->mode == ESP_LINK_CART_PWR_ACCESSORY ? 0 : 1);
#else
    /* PR1 high selects VIN1 (5 V, cart); low selects VIN2 (3.3 V, accessory).
     * The mux SEL rides along: high = B side = shift registers. */
    gpio_set_level(CART_PIN_MODE_SEL,
                   req->mode == ESP_LINK_CART_PWR_CART ? 1 : 0);
#endif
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
     * mean a defined level rather than a leftover one.
     * With CART_RAIL_SPLIT the drivers sat released (ADD_OE high) through the
     * rail coming up, so the zero is in their storage BEFORE they reach the
     * pins. GBA mode keeps them released: an access drives them. */
    addr_set(0x0000);
#if CART_RAIL_SPLIT
    if (req->mode == ESP_LINK_CART_PWR_GBA) {
        data_out_set(0x00);                  /* A16-A23 for the first burst  */
    } else {
        PIN_LO(CART_PIN_ADD_OE);
    }
#endif
#if CART_SPLIT_MISO && CART_BUS_TUNE
    if (req->mode == ESP_LINK_CART_PWR_CART) {
        bus_tune(s_clock_hz);
    }
#endif
    /* Last, once the rail has settled: enable after power. */
    if (want_acc_en) {
        acc_en_set(true);
    }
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
#if CART_RAIL_SPLIT
    /* The LATCH_OUT strobes below drive GPIO22, which in this mode reaches cart
     * pin 22 (ACC_GPIO). Only a DISABLED accessory promises to leave that pin
     * undriven (accessory-port.md 3.1), so an enabled one could be fighting
     * them: refuse rather than guess. */
    if (s_acc_en) {
        out->last_err = ESP_LINK_CART_ERR_WRONG_MODE;
        return ESP_LINK_CART_ERR_WRONG_MODE;
    }
    acc_gpio_claim();
#endif

    addr_set(0x2000);

    for (unsigned i = 0; i < sizeof(patterns); ++i) {
        uint8_t v = patterns[i];
        uint8_t got = 0;

        bus_write(&v, 8);
        PIN_HI(CART_PIN_LATCH_OUT);
        PIN_LO(CART_PIN_LATCH_OUT);

        /* The write strobe is what enables U6's outputs onto SHIFT_D0..D7 --
         * the selftest drives the data-out register the way a write does. */
        WR_LO();
        esp_rom_delay_us(s_access_us);
        PIN_LO(CART_PIN_LATCH_IN);
        PIN_HI(CART_PIN_LATCH_IN);
        WR_HI();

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
#if CART_RAIL_SPLIT
    acc_gpio_release();                /* ACC_GPIO again, for the session   */
#endif
    return out->mismatches ? ESP_LINK_CART_ERR_VERIFY : 0;
}

/* --------------------------------------------------------------- probe -- */

/* The Nintendo logo, the 48 bytes at 0x0104.  A cartridge that does not match
 * it is either absent, not seated, or not being read correctly -- and since
 * there is no detect pin, this IS the presence test.
 *
 * Matched by its CRC32 (crc32_update below, zlib's), never stored: the
 * firmware carries no Nintendo bytes (docs/gba-emerald-legal.md section 3).
 * A misread that still matches is a 1-in-2^32 chance, far under the bus
 * errors this check exists to catch. */
#define GB_LOGO_LEN    48u
#define GB_LOGO_CRC32  0x46195417u

static uint32_t crc32_update(uint32_t crc, const uint8_t *buf, uint32_t len);

static bool gb_logo_ok(const uint8_t *p)
{
    return ~crc32_update(0xFFFFFFFFu, p, GB_LOGO_LEN) == GB_LOGO_CRC32;
}

/* ------------------------------------------------------------ bus tune -- *
 *
 * The fastest shift-register clock is a property of THIS board -- bodge wire,
 * mux, the '165's supply, temperature -- so it is measured at every cart
 * power-up instead of being a number in a header. `max_hz` (CART_POWER's
 * clock_hz) becomes a ceiling. Starting at the HW-validated 10 MHz, each step
 * up the APB divider ladder (80 MHz / 8, 7, 6, 5, 4) reads the Nintendo logo
 * CART_TUNE_PASSES times; the walk stops at the first step that misreads.
 *
 * MARGIN: the clock kept is one step BELOW the fastest that passed. The step
 * that passed is proof the one below it has at least a ladder step of timing
 * slack -- a clock that merely passed 4 logo reads has proven nothing about
 * the millionth byte. At the bottom of the ladder, 10 MHz stays 10 MHz: it has
 * the hardware validation (Red repro, crc32 709214AE) instead.
 *
 * The logo read exercises the whole path -- address out through the '595s,
 * the strobe, the '165 back -- so a clock too fast for EITHER direction fails
 * it. Nothing passing (no cart, dirty contacts) keeps 10 MHz and says so; the
 * probe that follows then fails exactly as it always did. */
#if CART_SPLIT_MISO && CART_BUS_TUNE
#define CART_TUNE_PASSES   4u
#define CART_TUNE_DIV_SLOW 8u            /* 10 MHz: validated, the floor     */
#define CART_TUNE_DIV_FAST 4u            /* 20 MHz: the ladder's top         */

static uint32_t tune_div_hz(unsigned n)
{
    return (80000000u + n - 1u) / n;     /* round UP so the driver takes /n  */
}

static bool tune_logo_reads(void)
{
    uint8_t buf[GB_LOGO_LEN];
    for (unsigned pass = 0; pass < CART_TUNE_PASSES; ++pass) {
        cart_read_block(0x0104, sizeof(buf), buf, false);
        if (!gb_logo_ok(buf)) {
            return false;
        }
    }
    return true;
}

/* A new device at `hz`, primed and parked -- the same sequence power-up runs. */
static bool tune_bus_at(uint32_t hz)
{
    bus_down();
    if (bus_up(hz) != 0) {
        return false;
    }
    addr_set(0x0000);                    /* the driver transfer that primes  */
    return true;
}

static uint16_t tune_ns(uint32_t cyc, unsigned n)
{
    const uint32_t ns = s_ticks_per_us ? cyc * 1000u / s_ticks_per_us / n : 0u;
    return ns > 0xFFFFu ? 0xFFFFu : (uint16_t)ns;
}

/* One 8-bit transfer, one 32-bit transfer, one register read -- each averaged
 * over 64. Shifts junk into the address chain (storage untouched), so the
 * address is re-parked after. */
static void tune_measure(void)
{
    spi_dev_t *const hw = SPI_LL_GET_HW(CART_SPI_HOST);
    uint32_t c0 = esp_cpu_get_cycle_count();
    for (unsigned i = 0; i < 64; ++i) (void)bus_word(0, 8);
    s_st.xfer8_ns = tune_ns(esp_cpu_get_cycle_count() - c0, 64);
    c0 = esp_cpu_get_cycle_count();
    for (unsigned i = 0; i < 64; ++i) (void)bus_word(0, 32);
    s_st.xfer32_ns = tune_ns(esp_cpu_get_cycle_count() - c0, 64);
    volatile uint32_t sink = 0;
    c0 = esp_cpu_get_cycle_count();
    for (unsigned i = 0; i < 64; ++i) sink = hw->cmd.val;
    (void)sink;
    s_st.reg_ns = tune_ns(esp_cpu_get_cycle_count() - c0, 64);
    s_st.tune_flags |= (hw->user.cs_hold ? ESP_LINK_CART_TUNE_CS_HOLD : 0u) |
                       (hw->ctrl2.miso_delay_mode == 2 ? ESP_LINK_CART_TUNE_HALFCLK : 0u);
    addr_set(0x0000);
}

static void bus_tune(uint32_t max_hz)
{
    s_st.tune_pass  = 0;
    s_st.tune_flags = 0;
    unsigned n_top = (80000000u + max_hz - 1u) / max_hz;   /* fastest allowed */
    if (n_top < CART_TUNE_DIV_FAST) n_top = CART_TUNE_DIV_FAST;

    if (n_top < CART_TUNE_DIV_SLOW) {
        s_st.tune_flags |= ESP_LINK_CART_TUNE_RAN;
        unsigned best = 0;                         /* fastest divisor passing */
        for (unsigned n = CART_TUNE_DIV_SLOW; n >= n_top; --n) {
            if (!tune_bus_at(tune_div_hz(n)) || !tune_logo_reads()) {
                break;
            }
            s_st.tune_pass |= (uint8_t)(1u << (CART_TUNE_DIV_SLOW - n));
            best = n;
        }
        unsigned keep = CART_TUNE_DIV_SLOW;
        if (!best) {
            s_st.tune_flags |= ESP_LINK_CART_TUNE_NONE;
        } else if (best < CART_TUNE_DIV_SLOW) {
            keep = best + 1u;                      /* one step of margin      */
        }
        tune_bus_at(tune_div_hz(keep));
    }
    /* else: asked for 10 MHz or less -- the bus power-up set is the one used. */

    int khz = 0;
    if (s_dev && spi_device_get_actual_freq(s_dev, &khz) == ESP_OK) {
        s_st.clk_khz = (uint16_t)khz;
    }
    tune_measure();
}
#endif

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
    case 0x22:                                  return ESP_LINK_CART_MBC_MBC7;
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

    out->logo_ok = gb_logo_ok(&hdr[0x04]) ? 1 : 0;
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
    /* The 4 bytes the CGB title stops short of, raw -- the product code on a
     * CGB-era cart. Sent unjudged: the console checks it against its serial
     * table, which is the only thing that can tell a code from title text. */
    memcpy(out->code, &hdr[0x3F], sizeof(out->code));
    out->dest = (hdr[0x4A] == 0x00) ? ESP_LINK_CART_DEST_JAPAN
              : (hdr[0x4A] == 0x01) ? ESP_LINK_CART_DEST_OVERSEAS
                                    : ESP_LINK_CART_DEST_UNKNOWN;
    /* MBC7's header says "no RAM" (0x149 = 0) like MBC2's: its save is the
     * EEPROM, sized by which game this is -- which needs the title and code
     * read above. */
    if (out->mbc == ESP_LINK_CART_MBC_MBC7) {
        out->ram_bytes = mbc7_eeprom_bytes(out);
    }

    s_mbc = out->mbc;
    if (!out->logo_ok) {
        return ESP_LINK_CART_ERR_NO_CART;
    }

    /* Genuine cartridge or reproduction, answered here rather than after a
     * two-minute dump. A mask ROM physically cannot respond to the JEDEC
     * unlock sequence; a repro's NOR flash returns its ID. That is the whole
     * test, and it is the same flash_probe() the flasher runs -- a second
     * implementation is how the sheet and the flasher would start disagreeing
     * about what is in the slot.
     *
     * ONLY ONCE THE LOGO MATCHED, which is deliberate: flash_probe() WRITES to
     * the cartridge bus, and the one thing that must never see unsolicited
     * writes at 5 V is whatever is plugged in when there is no cartridge.
     *
     * It is safe on a real cart, and the unwinding is flash_probe()'s own: it
     * runs flash_reset() and rom_bank_window(1) after EVERY variant, before it
     * decides anything, so both outcomes leave the cartridge with its RAM gate
     * shut (reset ends on 0x0000 <- 0xF0) and a defined bank selected. Adding
     * a reset here would only write junk into the mapper on the no-flash path.
     *
     * s_mbc has to be set FIRST: flash_probe() reaches bank 1 through
     * rom_bank_window(), which switches on it. */
    out->is_flash = flash_probe() ? ESP_LINK_CART_FL_YES : ESP_LINK_CART_FL_NO;
    if (out->is_flash == ESP_LINK_CART_FL_YES) {
        out->flash_mfr = flash_id_mfr();
        out->flash_dev = flash_id_dev();
    }

    s_st.stage_flags |= ESP_LINK_CART_F_PROBED;
    return 0;
}

#if CART_RAIL_SPLIT
/* The first eight bytes of the logo at 0x04, matched by CRC32 as the GB logo
 * is (gb_logo_ok). The whole 156 would be a stronger match but adds nothing
 * the complement and the fixed byte do not already catch on a bus that is
 * reading at all. */
#define GBA_LOGO_HEAD_LEN    8u
#define GBA_LOGO_HEAD_CRC32  0xCABF248Au
#endif

int32_t esp_link_cart_gba_probe(esp_link_cart_gba_info_t *out)
{
    memset(out, 0, sizeof(*out));
#if CART_RAIL_SPLIT
    uint16_t hw[GBA_HDR_BYTES / 2];
#define GBA_B(i) ((uint8_t)(((i) & 1u) ? (hw[(i) >> 1] >> 8) : hw[(i) >> 1]))

    if (s_power != ESP_LINK_CART_PWR_GBA) {
        return ESP_LINK_CART_ERR_WRONG_MODE;
    }
    gba_read_rom(0, GBA_HDR_BYTES / 2, hw);

    out->first_word = (uint32_t)hw[0] | ((uint32_t)hw[1] << 16);
    out->fixed_96   = GBA_B(0xB2u);
    out->complement = GBA_B(0xBDu);
    out->version    = GBA_B(0xBCu);
    for (unsigned i = 0; i < sizeof(out->title); ++i) {
        out->title[i] = (char)GBA_B(0xA0u + i);
    }
    for (unsigned i = 0; i < sizeof(out->code); ++i) {
        out->code[i] = (char)GBA_B(0xACu + i);
    }
    out->maker[0] = (char)GBA_B(0xB0u);
    out->maker[1] = (char)GBA_B(0xB1u);

    /* GBATEK: chk = 0; chk -= [i] for 0xA0..0xBC; chk -= 0x19. */
    uint8_t chk = 0;
    for (unsigned i = 0xA0u; i <= 0xBCu; ++i) {
        chk = (uint8_t)(chk - GBA_B(i));
    }
    out->complement_calc = (uint8_t)(chk - 0x19u);

    uint8_t logo[GBA_LOGO_HEAD_LEN];
    for (unsigned i = 0; i < GBA_LOGO_HEAD_LEN; ++i) {
        logo[i] = GBA_B(0x04u + i);
    }
    out->logo_ok =
        ~crc32_update(0xFFFFFFFFu, logo, GBA_LOGO_HEAD_LEN) == GBA_LOGO_HEAD_CRC32;
#undef GBA_B
    out->hdr_ok = out->logo_ok && out->fixed_96 == 0x96u &&
                  out->complement == out->complement_calc;
    return out->hdr_ok ? 0 : ESP_LINK_CART_ERR_NO_CART;
#else
    return ESP_LINK_CART_ERR_WRONG_MODE;
#endif
}

/* ----------------------------------------------------------- SD naming -- *
 *
 * A dump has to land where the console already looks, so that finishing one
 * means "it is in your library", not "now go and file it".
 *
 *   ROM  -> /sd/GBC/<NAME>.gb|.gbc
 *   save -> /sd/GBC/Saves/<FOLDER>/save.sav
 *
 * TWO RULES, NOT ONE, and mixing them up is what put an underscore in the middle
 * of POKEMON_RED.gb.
 *
 *   <NAME>   is a filename. Only what FAT genuinely cannot store is replaced, so
 *            a cartridge labelled POKEMON RED dumps to "POKEMON RED.gb".
 *   <FOLDER> is name_to_folder(<NAME>): keep [A-Za-z0-9_-], everything else
 *            becomes '_'. This one MUST match the RP2350's sd_sanitise_name() in
 *            sd.h byte for byte, because the emulator derives a save folder from
 *            a ROM's filename with exactly that rule -- if the two sanitisers
 *            disagree, dumped saves land in a folder nothing ever opens.
 *
 * The console normally supplies <NAME> (esp_link_proto.h says why), so
 * title_to_name() is the fallback for a request that sent none; it follows the
 * filename rule so that the fallback and the console agree. */
static void title_to_name(const esp_link_cart_info_t *info, char *out, size_t n)
{
    size_t o = 0;
    for (unsigned i = 0; i < info->title_len && o + 1 < n; ++i) {
        const unsigned char c = (unsigned char)info->title[i];
        const bool illegal = (c < 0x20) || c == 0x7F ||
                             c == '"' || c == '*' || c == '/' || c == ':' ||
                             c == '<' || c == '>' || c == '?' || c == '\\' ||
                             c == '|' || c == '.';
        out[o++] = illegal ? '_' : (char)c;
    }
    /* FAT cannot store a name ending in a space or a dot, and a 16-byte header
     * title is padded with spaces. */
    while (o > 0 && (out[o - 1] == ' ' || out[o - 1] == '.')) {
        o--;
    }
    if (o == 0 && n > 4) {
        memcpy(out, "CART", 4);
        o = 4;
    }
    out[o] = '\0';
}

/* The save FOLDER for a ROM called `name`.  sd_sanitise_name() in sd.h, and it
 * has to stay that way -- see the block above.
 *
 * Byte-wise, like the console's copy: a filename is UTF-8 at both ends, so a
 * multi-byte character becomes that many underscores.  Ugly and deliberate; the
 * only property that matters is that both chips compute the same string. */
static void name_to_folder(const char *name, char *out, size_t n)
{
    size_t o = 0;
    while (name && *name && o + 1 < n) {
        const char c = *name++;
        const bool keep = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                          (c >= '0' && c <= '9') || c == '_' || c == '-';
        out[o++] = keep ? c : '_';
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

/* Find a name whose ROM FILE is free, and rewrite `name` in place.
 *
 * THE SAVE FOLDER IS NOT TESTED, and that changed for two reasons.
 *
 * The first is that it cannot be: the ROM filename is no longer the folder name.
 * A ROM is "POKEMON RED.gbc" and its folder is "Saves/POKEMON_RED", so statting
 * `Saves/<name>` asks about a directory that will never exist.
 *
 * The second is the bug it caused. A leftover save folder counted as a taken
 * name, so the console's "Replace" had to DELETE `Saves/<name>` -- the save, the
 * save states, the screenshots -- just to free the index for a re-dump of the
 * same cartridge. Re-dumping a game you are playing threw away your save.
 *
 * What the folder test was protecting still holds, by construction instead of by
 * checking. The pairing rule (`FOO_2.gbc` <-> `Saves/FOO_2`) is preserved
 * because the folder is derived FROM THE SETTLED NAME at the point of use, on
 * both chips -- dump_sav() and restore_sav() below call name_to_folder(), and
 * the console's build_save_path() sanitises the ROM's filename. The failure this
 * function was written for (a second dump landing at `FOO_2.gbc` with its save
 * going to `Saves/FOO`) is therefore impossible regardless of what folders exist.
 *
 * A save folder with no ROM beside it is now simply an orphan, and a re-dump
 * landing back on that name reunites the game with its save -- which is what
 * anyone re-dumping a cartridge wants. */
static void unique_name(char *name, size_t n, const char *ext)
{
    char rom[256];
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
        if (!path_exists(rom)) {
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

/* ------------------------------------------------- flash (repro carts) -- */
/*
 * Writing a ROM back onto a cartridge whose "ROM" is really a NOR flash.
 * Design and the hardware evidence behind it: docs/cart-flashing.md.
 *
 * WHY THIS LIVES ON THE ESP AND NOT BEHIND CART_PEEK/CART_POKE. The console
 * CAN drive a full program cycle through the debug window -- that is how the
 * bring-up steps 1/1b/1c were done -- but one byte costs five link round trips
 * (AA, 55, A0, data, poll) at about a millisecond each. 1 MB would take ~85
 * minutes. Run locally the same byte is ~16 us of chip time plus a few bus
 * cycles. The chip was never the bottleneck; the LINK was. So the loop has to
 * be here, reading the source ROM straight off the SD lease, exactly the way
 * dump_rom() streams in the other direction.
 *
 * THE ADDRESSING RULE THAT MAKES ANY OF THIS WORK. On a GB cartridge the flash
 * sits in the ROM window, which is read-only to the CPU -- writes there are how
 * you talk to the MBC. A repro wires the flash's /WE to the cartridge /WR, so a
 * write reaches BOTH. The JEDEC command addresses 0xAAA/0x555 land in the
 * FIXED bank-0 window, where the cartridge address IS the flash address
 * whatever bank is selected upstairs, and they fall in the MBC's RAM-enable
 * register rather than its bank register -- so the unlock cycles never disturb
 * banking. Only the final cycle of each command (the data byte, or the sector
 * address) goes through the switchable window and therefore needs a bank.
 */

#define FLASH_MAX_REGIONS 4u

static bool     s_fl_ok;                 /* a JEDEC ID answered               */
static uint16_t s_fl_un1, s_fl_un2;      /* where 0xAA and 0x55 go            */
static uint16_t s_fl_cmd;                /* where opcodes go                  */
static unsigned s_fl_stride;             /* 1 = x8 part, 2 = x16 in byte mode */
static uint8_t  s_fl_mfr, s_fl_dev;
static uint32_t s_fl_bytes;              /* device size, from CFI             */
static struct { uint32_t count, size; } s_fl_region[FLASH_MAX_REGIONS];
static unsigned s_fl_regions;

static uint8_t flash_id_mfr(void) { return s_fl_mfr; }
static uint8_t flash_id_dev(void) { return s_fl_dev; }

static void flash_reset(void)
{
    /* The full AA/55/F0 then a bare F0: a few parts want the unlocked form,
     * and an extra reset on one that does not is harmless. Leaving a part in
     * autoselect or CFI mode makes the WHOLE cartridge read as a couple of
     * repeating bytes, which the next thing along would report as a dead bus. */
    cart_write(s_fl_un1, 0xAA, false);
    cart_write(s_fl_un2, 0x55, false);
    cart_write(s_fl_cmd, 0xF0, false);
    cart_write(0x0000,   0xF0, false);
}

/* Map a flash byte address into the cartridge window, selecting the bank.
 * Returns the cartridge address to drive. */
static uint16_t flash_map(uint32_t addr)
{
    const uint32_t bank = addr / 0x4000u;
    const uint16_t base = rom_bank_window(bank);
    return (uint16_t)(base + (addr % 0x4000u));
}

/* Poll until the array reads `want`, or give up.
 *
 * This is Q7 data# polling: while an internal algorithm runs, reads of the
 * address return the COMPLEMENT of the data's Q7, and only afterwards the true
 * value. So waiting for the value IS the completion test, and it needs no
 * timing constant -- which is the point, because a fixed delay that is too
 * short leaves a half-programmed byte that reads as plausible garbage. */
static bool flash_wait(uint16_t cart_addr, uint8_t want, uint32_t timeout_ms)
{
    const int64_t deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
    int64_t next_yield = esp_timer_get_time() + 1000;   /* every ~1 ms */
    do {
        if (cart_read(cart_addr, false) == want) {
            return true;
        }
        /* YIELD WHILE POLLING. Two reasons, and the second is the one that
         * bites: this task is pinned to core 1 at priority 4, so a multi-second
         * tight loop never lets core 1's idle task run and the IDF task
         * watchdog starts complaining. It also paces the bus the same way the
         * console's own polling does -- one read every millisecond or so rather
         * than back-to-back address shifts and nRD strobes for ten seconds
         * straight, which is the ONE behavioural difference between this loop
         * and the console-driven erase that works. */
        const int64_t now = esp_timer_get_time();
        if (now >= next_yield) {
            next_yield = now + 1000;
            vTaskDelay(1);
        }
    } while (esp_timer_get_time() < deadline);
    return false;
}

/* Sample the status twice, for the diagnostics below. Q6 toggling between two
 * reads means an internal algorithm is still running; Q5 set at the same time
 * means it gave up. Neither is visible from a bare timeout. */
static uint16_t flash_status_pair(uint16_t cart_addr)
{
    const uint8_t s1 = cart_read(cart_addr, false);
    const uint8_t s2 = cart_read(cart_addr, false);
    return (uint16_t)((s1 << 8) | s2);
}

/* The step-1 ladder, on this side. Four variants because each lands in a
 * DIFFERENT mapper register, which is what separates "the flash is silent"
 * from "the mapper ate the write" -- see docs/cart-flashing.md §4 step 1. */
static bool flash_probe(void)
{
    static const struct { uint16_t un1, un2, cmd; } variants[] = {
        { 0x0AAA, 0x0555, 0x0AAA },   /* textbook AMD/Macronix, bank-0 window */
        { 0x0555, 0x02AA, 0x0555 },   /* alternate pair                       */
        { 0x4AAA, 0x4555, 0x4AAA },   /* same low 12 bits, upper window       */
        { 0x5555, 0x2AAA, 0x5555 },   /* SST/Atmel                            */
    };
    uint8_t ref[4], id[4];

    s_fl_ok = false;
    rom_bank_window(1);                 /* a defined bank under the variants  */
    cart_read_block(0x0000, 4, ref, false);

    for (unsigned v = 0; v < sizeof(variants) / sizeof(variants[0]); ++v) {
        s_fl_un1 = variants[v].un1;
        s_fl_un2 = variants[v].un2;
        s_fl_cmd = variants[v].cmd;

        cart_write(s_fl_un1, 0xAA, false);
        cart_write(s_fl_un2, 0x55, false);
        cart_write(s_fl_cmd, 0x90, false);
        cart_read_block(0x0000, 4, id, false);
        flash_reset();
        /* Undo whatever mapper register this variant disturbed. */
        rom_bank_window(1);

        if (memcmp(id, ref, 2) == 0) {
            continue;                   /* nothing moved: the write was eaten */
        }
        /* A x16 die in byte mode feeds cartridge A0 to its A-1 pin, so its own
         * A0 comes from cartridge A1 and every datasheet address DOUBLES. The
         * tell is free: autoselect ignores A-1, so the ID bytes come back
         * doubled (C2 C2 A8 A8) instead of consecutive. Reading id[1] as the
         * device on such a part yields the manufacturer byte twice, which looks
         * like a plausible ID and is not one. */
        const bool dbl = (id[0] == id[1]) && (id[2] == id[3]);
        s_fl_stride = dbl ? 2u : 1u;
        s_fl_mfr    = id[0];
        s_fl_dev    = dbl ? id[2] : id[1];
        s_fl_ok     = true;
        return true;
    }
    return false;
}

/* CFI gives the device size and the erase-block map straight from the silicon,
 * which is what the erase loop needs and what a bare device ID only gives you
 * via a datasheet. Falls back to a single uniform 64 KB region if the part has
 * no table, which is the common case for older x8 parts. */
static void flash_read_cfi(void)
{
    uint8_t t[128];
    const uint16_t q    = (uint16_t)((s_fl_cmd & 0xF000u) | (0x0055u * s_fl_stride));
    const uint16_t base = (uint16_t)(0x0010u * s_fl_stride);

    s_fl_regions = 0;
    s_fl_bytes   = 0;

    cart_write(q, 0x98, false);
    cart_read_block(base, sizeof(t), t, false);
    #define CFI_W(w) t[((unsigned)(w) - 0x10u) * s_fl_stride]

    if (CFI_W(0x10) == 'Q' && CFI_W(0x11) == 'R' && CFI_W(0x12) == 'Y') {
        s_fl_bytes = 1u << CFI_W(0x27);
        unsigned n = CFI_W(0x2C);
        if (n > FLASH_MAX_REGIONS) n = FLASH_MAX_REGIONS;
        for (unsigned r = 0; r < n; ++r) {
            const unsigned w = 0x2D + r * 4u;
            s_fl_region[r].count = (uint32_t)(CFI_W(w) | (CFI_W(w + 1) << 8)) + 1u;
            s_fl_region[r].size  = (uint32_t)(CFI_W(w + 2) |
                                              (CFI_W(w + 3) << 8)) * 256u;
        }
        s_fl_regions = n;
    }
    #undef CFI_W
    flash_reset();
    rom_bank_window(1);

    if (s_fl_regions == 0) {
        /* No CFI. 64 KB uniform is the safe assumption: guessing SMALLER would
         * issue an erase per 8 KB and wrongly believe untouched space was
         * cleared, while a too-large guess simply erases in bigger bites. */
        s_fl_region[0].count = s_fl_bytes ? s_fl_bytes / 0x10000u : 64u;
        s_fl_region[0].size  = 0x10000u;
        s_fl_regions = 1;
        if (!s_fl_bytes) s_fl_bytes = s_fl_region[0].count * 0x10000u;
    }
}

/* Size of the erase sector containing `addr`, and its base. Sectors are not
 * uniform on a boot-block part -- this chip has eight 8 KB sectors at the
 * bottom and 64 KB everywhere above -- so the erase loop must walk the map
 * rather than stride a constant. */
static uint32_t flash_sector_at(uint32_t addr, uint32_t *base_out)
{
    uint32_t at = 0;
    for (unsigned r = 0; r < s_fl_regions; ++r) {
        const uint32_t span = s_fl_region[r].count * s_fl_region[r].size;
        if (addr < at + span) {
            const uint32_t idx = (addr - at) / s_fl_region[r].size;
            *base_out = at + idx * s_fl_region[r].size;
            return s_fl_region[r].size;
        }
        at += span;
    }
    *base_out = addr;
    return 0;
}

static bool flash_erase_sector(uint32_t base, uint32_t *elapsed_ms)
{
    const uint16_t a = flash_map(base);

    cart_write(s_fl_un1, 0xAA, false);
    cart_write(s_fl_un2, 0x55, false);
    cart_write(s_fl_cmd, 0x80, false);
    cart_write(s_fl_un1, 0xAA, false);
    cart_write(s_fl_un2, 0x55, false);
    cart_write(a,        0x30, false);

    /* Clear the SECTOR ERASE TIME-OUT WINDOW before polling.
     *
     * The confirm cycle opens a ~50 us window in which further sector addresses
     * may be queued onto the same erase, and the embedded algorithm only starts
     * once it closes. This loop's first read lands inside that window -- a bus
     * cycle here is ~10-20 us -- whereas the console-driven erase that WORKS
     * polls over the link and so never gets near it. That is one of the very
     * few remaining behavioural differences between the two, and skipping past
     * the window costs 200 us. */
    esp_rom_delay_us(200);

    const int64_t t0 = esp_timer_get_time();
    const bool ok = flash_wait(a, 0xFFu, 60000u);
    if (elapsed_ms) {
        *elapsed_ms = (uint32_t)((esp_timer_get_time() - t0) / 1000);
    }

    /* 60 s, not the datasheet's 0.9 s typical / 3.6 s worst case.
     *
     * Deliberately far too generous, because the previous 10 s limit answered
     * the wrong question: it proved only "longer than 10 s", which is equally
     * consistent with a slow sector, a whole-chip erase queued by mistake (35 s
     * typical on this part), and a genuinely stuck one. The elapsed time is now
     * reported either way, so ONE run distinguishes them -- and a real failure
     * still terminates rather than hanging. */
    if (!ok) {
        /* CARRY THE EVIDENCE BACK. A bare ERR_ERASE cost two bench rounds of
         * guessing: "the erase timed out" is compatible with the chip being
         * busy, having refused, or never having left autoselect/CFI mode (in
         * which address 0 answers 0xC2 forever and can never become 0xFF).
         * Those want completely different fixes.
         *
         * Smuggled through two status fields that are unused during the erase
         * phase rather than by growing esp_link_cart_status_t, which would be a
         * protocol break for a diagnostic. The console decodes and prints them.
         */
        s_st.crc32         = base;
        s_st.checksum_calc = flash_status_pair(a);
        flash_reset();
        return false;
    }
    return true;
}

static bool flash_program_byte(uint16_t cart_addr, uint8_t val)
{
    /* 0xFF is what an erased cell already reads, and programming cannot set
     * bits anyway -- skipping it is free and saves a full command sequence on
     * every byte of padding, which on a 1 MB ROM is a large fraction. */
    if (val == 0xFFu) {
        return true;
    }
    cart_write(s_fl_un1, 0xAA, false);
    cart_write(s_fl_un2, 0x55, false);
    cart_write(s_fl_cmd, 0xA0, false);
    cart_write(cart_addr, val, false);

    /* 16 us typical, 512 us worst case. 50 ms is far past both. */
    if (!flash_wait(cart_addr, val, 50u)) {
        flash_reset();
        return false;
    }
    return true;
}

/* ----------------------------------------------------------- dump jobs -- */

#define JOB_DUMP    0
#define JOB_RESTORE 1
#define JOB_FLASH   2

static uint8_t  s_job_kind;
static uint8_t  s_job_what;
static uint32_t s_job_unix;   /* wall clock, supplied by the RP2350          */
static char     s_job_name[ESP_LINK_CART_NAME_MAX];  /* "" => derive it here */

static void job_fail(int32_t err)
{
    s_st.last_err = err;
    s_st.state    = ESP_LINK_CART_ST_ERROR;
}

/* ---------------------------------------------- overlapped card writes --
 *
 * A ROM dump used to alternate: read 4 KB off the cartridge, fwrite it, read
 * the next. The fwrite -- FatFs, then SD blocks at the lease's 8 MHz -- was
 * ~1.5-2 s of every MB, all of it with the cartridge bus standing idle. Now a
 * second task on core 0 does the fwrite while the job (core 1) reads the next
 * block into the other of two buffers, so a dump costs the slower of the two
 * instead of their sum -- and the cartridge side is the slower one by several
 * times, so the card's share disappears.
 *
 * Core 0 has the room: the link task there sleeps in uart_read_bytes between
 * CART_STATUS polls, and the SD master is a POLLING device on SPI2 that shares
 * nothing with the cartridge's SPI3. FatFs is still only ever in one task at a
 * time -- the job opens the file and closes it, the writer only writes, and
 * the two queues order them.
 *
 * The writer runs at the LINK TASK'S priority, not the job's, and that is the
 * load-bearing choice. The console fails a whole dump on ONE CART_STATUS poll
 * that goes unanswered for 500 ms, and an fwrite can run far longer than that
 * without ever blocking -- a free-cluster search reading its way across the FAT
 * polls the card and never sleeps. Above the link task it would starve it for
 * exactly that long; level with it, the two share core 0 a tick at a time.
 *
 * CART_OVERLAP_WRITES 0, or a writer that cannot be set up (no heap), is the
 * old inline fwrite exactly -- a dump never fails for want of the speed-up. */
#ifndef CART_OVERLAP_WRITES
#define CART_OVERLAP_WRITES 1
#endif

typedef struct wr wr_t;

typedef struct {
    FILE          *f;
    const uint8_t *buf;            /* NULL = stop                             */
    uint32_t       len;
    uint32_t       abs;            /* ROM offset of buf[0], for the digest    */
    wr_t          *w;              /* whose digest to fold the block into     */
} wr_msg_t;

struct wr {
    FILE     *f;
    uint8_t  *buf[2];
    bool      own1;                /* buf[1] was allocated here              */
    bool      async;               /* the writer task is running             */
    unsigned  next;                /* the buffer the next block goes into    */
    unsigned  in_flight;           /* handed over, result not yet collected  */
    int32_t   err;                 /* the first write failure                */
    /* The ROM's global checksum and CRC32, folded in block by block by
     * whichever side writes the block -- the writer task when overlapped. It
     * used to run on the READER's core between blocks: 191 ms/MB of the
     * cartridge's critical path (fw 1.47 profile), while the writer, which
     * waits on the card, had the time spare. Blocks are digested in order
     * because the writer takes them in order. */
    uint16_t  sum;
    uint32_t  crc;
    uint64_t  digest_cyc;          /* for the status profile (sum_ms)        */
};

/* Fold one block into the digest and publish it. `abs` is the block's offset in
 * the ROM: the global checksum is the sum of every byte EXCEPT the two that
 * store it. Getting this right is what turns "2 MB came out" into "2 MB came
 * out correctly", with no PC involved. */
static void wr_digest(wr_t *w, const uint8_t *b, uint32_t len, uint32_t abs)
{
    const uint32_t c0 = esp_cpu_get_cycle_count();
    uint16_t sum = w->sum;
    for (uint32_t i = 0; i < len; ++i) {
        const uint32_t at = abs + i;
        if (at != 0x014Eu && at != 0x014Fu) {
            sum = (uint16_t)(sum + b[i]);
        }
    }
    w->sum = sum;
    w->crc = crc32_update(w->crc, b, len);
    s_st.checksum_calc = w->sum;
    /* Published every block so a progress screen can show it settling, but
     * only MEANINGFUL once the state reaches DONE -- by which time wr_end()
     * has waited for the writer to digest the last block. */
    s_st.crc32 = ~w->crc;
    w->digest_cyc += esp_cpu_get_cycle_count() - c0;
}

/* Created once and kept. Deleting them per dump would race the writer's last
 * xQueueSend, and there is only ever one job to share them. */
static QueueHandle_t s_wr_todo;    /* job -> writer: a filled buffer          */
static QueueHandle_t s_wr_done;    /* writer -> job: each result, in order    */

static void wr_task(void *arg)
{
    (void)arg;
    for (;;) {
        wr_msg_t m;
        xQueueReceive(s_wr_todo, &m, portMAX_DELAY);
        int32_t err = 0;
        if (m.buf) {
            wr_digest(m.w, m.buf, m.len, m.abs);
        }
        if (m.buf && fwrite(m.buf, 1, m.len, m.f) != m.len) {
            err = ESP_LINK_CART_ERR_FILE;
        }
        /* For the stop message this is the "no longer touching the FILE" ack
         * the job waits on before it closes it. */
        xQueueSend(s_wr_done, &err, portMAX_DELAY);
        if (!m.buf) {
            break;
        }
    }
    vTaskDelete(NULL);
}

static void wr_begin(wr_t *w, FILE *f, uint8_t *buf)
{
    memset(w, 0, sizeof(*w));
    w->f      = f;
    w->buf[0] = buf;
    w->crc    = 0xFFFFFFFFu;
    if (!CART_OVERLAP_WRITES) {
        return;
    }
    if (!s_wr_todo) s_wr_todo = xQueueCreate(2, sizeof(wr_msg_t));
    if (!s_wr_done) s_wr_done = xQueueCreate(2, sizeof(int32_t));
    w->buf[1] = heap_caps_malloc(CART_JOB_BUF, MALLOC_CAP_8BIT);
    if (w->buf[1] && s_wr_todo && s_wr_done &&
        xTaskCreatePinnedToCore(wr_task, "cart_wr", CART_JOB_STACK, NULL,
                                ESP_TASK_MAIN_PRIO, NULL, 0) == pdPASS) {
        w->own1  = true;
        w->async = true;
        return;
    }
    free(w->buf[1]);
    w->buf[1] = NULL;
}

/* Collect the oldest outstanding write's result. */
static void wr_reap(wr_t *w)
{
    int32_t err = 0;
    xQueueReceive(s_wr_done, &err, portMAX_DELAY);
    w->in_flight--;
    if (err && !w->err) {
        w->err = err;
    }
}

/* The buffer to read the next block into. With both out, the one wanted back
 * is the OLDER of the two and the writer goes in order, so one reap frees it;
 * with one out, it is the other buffer and this one is already free. */
static uint8_t *wr_buffer(wr_t *w)
{
    if (!w->async) {
        return w->buf[0];
    }
    if (w->in_flight == 2) {
        wr_reap(w);
    }
    return w->buf[w->next];
}

/* Hand over the buffer wr_buffer() gave out, now holding `len` bytes of the
 * ROM from offset `abs`. False once any write has failed -- an overlapped one
 * is found out a block or two later than an inline one would have been, which
 * only costs a read. */
static bool wr_submit(wr_t *w, uint32_t len, uint32_t abs)
{
    if (!w->async) {
        wr_digest(w, w->buf[0], len, abs);
        if (fwrite(w->buf[0], 1, len, w->f) != len && !w->err) {
            w->err = ESP_LINK_CART_ERR_FILE;
        }
        return w->err == 0;
    }
    const wr_msg_t m = { w->f, w->buf[w->next], len, abs, w };
    xQueueSend(s_wr_todo, &m, portMAX_DELAY);
    w->in_flight++;
    w->next ^= 1u;
    return w->err == 0;
}

/* Land every write, stop the writer, give the second buffer back. Returns the
 * first write failure. Runs on every exit, and before the file is closed. */
static int32_t wr_end(wr_t *w)
{
    if (w->async) {
        while (w->in_flight) {
            wr_reap(w);
        }
        const wr_msg_t stop = { NULL, NULL, 0, 0, NULL };
        int32_t ack;
        xQueueSend(s_wr_todo, &stop, portMAX_DELAY);
        xQueueReceive(s_wr_done, &ack, portMAX_DELAY);
        w->async = false;
    }
    if (w->own1) {
        free(w->buf[1]);
        w->buf[1] = NULL;
        w->own1   = false;
    }
    return w->err;
}

/* Cycles -> ms, capped for a uint16_t status field. */
static uint16_t prof_ms(uint64_t cyc)
{
    const uint64_t ms = s_ticks_per_us ? cyc / s_ticks_per_us / 1000u : 0u;
    return ms > 0xFFFFu ? 0xFFFFu : (uint16_t)ms;
}

static void prof_publish(uint64_t rd_cyc, uint64_t sum_cyc, uint64_t yield_cyc)
{
#if CART_SPLIT_MISO && CART_PIPE_BITS == 16 && CART_ROM_STREAM
    const uint64_t xfer = s_prof_xfer_cyc < rd_cyc ? s_prof_xfer_cyc : rd_cyc;
#else
    const uint64_t xfer = 0;
#endif
    s_st.rd_xfer_ms  = prof_ms(xfer);
    s_st.rd_other_ms = prof_ms(rd_cyc - xfer);
    s_st.sum_ms      = prof_ms(sum_cyc);
    s_st.yield_ms    = prof_ms(yield_cyc);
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
    int32_t  err = 0;
    int64_t  stall_us = 0;         /* waiting on the writer, not the cart     */
    uint64_t rd_cyc = 0, yield_cyc = 0;                /* status profile     */
    wr_t     w;

#if CART_SPLIT_MISO && CART_PIPE_BITS == 16 && CART_ROM_STREAM
    s_prof_xfer_cyc = 0;
#endif

    wr_begin(&w, f, buf);
    for (uint32_t bank = 0; bank < banks && !err; ++bank) {
        const uint16_t base = rom_bank_window(bank);

        for (uint32_t off = 0; off < 0x4000u; off += CART_JOB_BUF) {
            if (s_job_abort) {
                err = ESP_LINK_CART_ERR_ABORTED;
                break;
            }
            /* wr_buffer() only blocks when both buffers are still being
             * written, so the time it takes IS the card holding the cart up. */
            const int64_t t_wait = esp_timer_get_time();
            uint8_t *b = wr_buffer(&w);
            stall_us += esp_timer_get_time() - t_wait;
            const uint32_t c_rd = esp_cpu_get_cycle_count();
            cart_read_block((uint16_t)(base + off), CART_JOB_BUF, b, false);
            rd_cyc += esp_cpu_get_cycle_count() - c_rd;

            /* Written -- and checksummed, see wr_digest() -- on core 0 while
             * the next block is read on this one. */
            if (!wr_submit(&w, CART_JOB_BUF, bank * 0x4000u + off)) {
                err = ESP_LINK_CART_ERR_FILE;
                break;
            }
            s_st.done += CART_JOB_BUF;
            s_st.wr_stall_ms = (stall_us / 1000 > 0xFFFF)
                                   ? 0xFFFFu : (uint16_t)(stall_us / 1000);
            prof_publish(rd_cyc, w.digest_cyc, yield_cyc);
        }
        /* Once per 16 KB bank, sleep for a tick.  Not for the link task -- that
         * runs on the other core -- but for THIS core's idle task, which has to
         * be scheduled or the task watchdog fires partway through a dump.  Per
         * bank rather than per block keeps the cost near 4%. */
        /* Timed on esp_timer, not the cycle counter: the core idles while
         * this task sleeps. */
        const int64_t t_y = esp_timer_get_time();
        vTaskDelay(1);
        yield_cyc += (uint64_t)(esp_timer_get_time() - t_y) * s_ticks_per_us;
    }
    /* Every write lands before the close, whatever ended the loop. */
    const int64_t t_end = esp_timer_get_time();
    const int32_t werr = wr_end(&w);
    prof_publish(rd_cyc, w.digest_cyc, yield_cyc);
    stall_us += esp_timer_get_time() - t_end;
    s_st.wr_stall_ms = (stall_us / 1000 > 0xFFFF)
                           ? 0xFFFFu : (uint16_t)(stall_us / 1000);
    if (!err) {
        err = werr;
    }
    if (fclose(f) != 0 && !err) {
        err = ESP_LINK_CART_ERR_FILE;
    }
    if (err) {
        return err;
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

    char folder[ESP_LINK_CART_NAME_MAX];
    name_to_folder(name, folder, sizeof(folder));
    snprintf(dir,  sizeof(dir),  ESP_LINK_SD_MOUNT "/GBC/Saves/%s", folder);
    mkdir(dir, 0777);
    snprintf(path, sizeof(path), "%s/save.sav", dir);

    FILE *f = fopen(path, "wb");
    if (!f) {
        return ESP_LINK_CART_ERR_FILE;
    }
    s_st.stage_flags |= ESP_LINK_CART_F_FILE_OPEN;

    mbc_ram_enable(true);

    if (info->mbc == ESP_LINK_CART_MBC_MBC7) {
        /* The save is the EEPROM, not RAM on the bus. buf is CART_JOB_BUF, so
         * the dump and its comparison copy sit side by side in it. */
        int32_t err = eep_dump(buf, buf + info->ram_bytes, info->ram_bytes);
        if (!err && fwrite(buf, 1, info->ram_bytes, f) != info->ram_bytes) {
            err = ESP_LINK_CART_ERR_FILE;
        }
        mbc_ram_enable(false);
        if (fclose(f) != 0 && !err) {
            err = ESP_LINK_CART_ERR_FILE;
        }
        if (err) {
            return err;
        }
        s_st.done += info->ram_bytes;
        s_st.stage_flags |= ESP_LINK_CART_F_SAV_DONE;
        return 0;
    }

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
    if (banks == 0) {
        return ESP_LINK_CART_ERR_NO_SAVE;   /* a clock-only cart: nothing to write */
    }
    char folder[ESP_LINK_CART_NAME_MAX];
    name_to_folder(name, folder, sizeof(folder));
    snprintf(path, sizeof(path),
             ESP_LINK_SD_MOUNT "/GBC/Saves/%s/save.sav", folder);

    FILE *f = fopen(path, "rb");
    if (!f) {
        return ESP_LINK_CART_ERR_NO_SAVE;
    }
    s_st.stage_flags |= ESP_LINK_CART_F_FILE_OPEN;

    mbc_ram_enable(true);

    if (info->mbc == ESP_LINK_CART_MBC_MBC7) {
        /* A short file programs what it has, as the RAM path below does. */
        const size_t got = fread(buf, 1, info->ram_bytes, f);
        const int32_t err = eep_restore(buf, (uint32_t)got);
        mbc_ram_enable(false);
        fclose(f);
        if (err) {
            return err;
        }
        s_st.stage_flags |= ESP_LINK_CART_F_SAV_DONE;
        return 0;
    }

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
    /* A clock block after the RAM is NOT written: the cartridge's clock is
     * read-only here (see the MBC3 clock section). */
    mbc_ram_enable(false);
    fclose(f);
    s_st.stage_flags |= ESP_LINK_CART_F_SAV_DONE;
    return 0;
}

/* Open the source ROM. The console names it without an extension because it
 * owns the naming rule, so try both -- the extension on the CARD follows
 * whatever the file was called, not this cartridge's CGB flag. */
static FILE *flash_open_src(const char *name, uint32_t *size_out)
{
    /* Four places to look, and none of them is optional.
     *
     * The EXTENSION varies because the name comes down without one -- the
     * console owns naming, and a file's extension on the card follows whatever
     * it was called, not this cartridge's CGB flag.
     *
     * The DIRECTORY varies because a source ROM is not a dump. Dumps land in
     * /GBC because that is where the emulator looks, but a ROM a human copied
     * onto the card to flash is wherever they put it, and the root is the
     * obvious place. Searching only /GBC turns "your file is one level up" into
     * a bare ERR_FILE. */
    static const char *dirs[] = { ESP_LINK_SD_MOUNT "/GBC/", ESP_LINK_SD_MOUNT "/" };
    static const char *exts[] = { "gb", "gbc" };
    char path[256];

    for (unsigned d = 0; d < 2; ++d) {
        for (unsigned i = 0; i < 2; ++i) {
            snprintf(path, sizeof(path), "%s%s.%s", dirs[d], name, exts[i]);
            FILE *f = fopen(path, "rb");
            if (!f) {
                continue;
            }
            if (fseek(f, 0, SEEK_END) != 0) { fclose(f); continue; }
            const long n = ftell(f);
            if (n <= 0 || fseek(f, 0, SEEK_SET) != 0) { fclose(f); continue; }
            *size_out = (uint32_t)n;
            return f;
        }
    }
    return NULL;
}

/* Write a ROM from the SD card onto the cartridge's flash.
 *
 * Order is erase-all-then-program-all rather than per-sector interleaving. The
 * interleaved version would leave a partly-old, partly-new ROM on any failure,
 * which boots and misbehaves; this way a failure leaves the cartridge blank,
 * which fails obviously and is retryable. Given the game is unrecoverable
 * either way once the first sector goes, obviously-broken beats subtly-broken.
 */
static int32_t flash_rom(const esp_link_cart_info_t *info, const char *name,
                         uint8_t *buf)
{
    uint32_t size = 0;
    FILE *f = flash_open_src(name, &size);
    if (!f) {
        return ESP_LINK_CART_ERR_FILE;
    }
    s_st.stage_flags |= ESP_LINK_CART_F_FILE_OPEN;

    if (size == 0 || (size % 0x4000u) != 0) {
        fclose(f);
        return ESP_LINK_CART_ERR_FILE;   /* not a whole number of 16 KB banks */
    }

    /* TAKE THE MAPPER FROM THE SOURCE ROM, NOT FROM THE CARTRIDGE.
     *
     * This is what makes a failed flash RE-RUNNABLE, and without it the claim
     * that a half-flashed cart can simply be flashed again is false: once bank 0
     * is erased the cartridge has no header and no Nintendo logo, so the probe
     * that job_task runs first rejects it as "no cartridge" and the only
     * recovery path is gone at exactly the moment it is needed.
     *
     * Reading it from the ROM about to be written is also just more correct: the
     * header being flashed describes what this cartridge is becoming, and the
     * banking used to program it should follow that rather than whatever the
     * outgoing game happened to be. */
    uint8_t hdr[0x150];
    if (fread(hdr, 1, sizeof(hdr), f) == sizeof(hdr)) {
        const uint8_t src_mbc = mbc_from_type(hdr[0x0147]);
        if (src_mbc != ESP_LINK_CART_MBC_UNKNOWN) {
            s_mbc = src_mbc;
        }
    }
    if (fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return ESP_LINK_CART_ERR_FILE;
    }

    if (!flash_probe()) {
        fclose(f);
        return ESP_LINK_CART_ERR_NO_FLASH;
    }
    flash_read_cfi();

    /* Two independent ceilings, and both matter. The flash may be bigger than
     * the mapper can address (this cart is a 4 MB die behind an MBC3 that tops
     * out at 2 MB), so a ROM that fits the chip can still be unreachable. */
    const uint32_t mbc_max =
        (s_mbc == ESP_LINK_CART_MBC_MBC5) ? (8u << 20) : (2u << 20);
    if (size > s_fl_bytes || size > mbc_max) {
        fclose(f);
        return ESP_LINK_CART_ERR_TOO_BIG;
    }

    /* PROGRESS IS THREE PASSES of 0..size -- erase, program, verify -- rather
     * than one monotonic count, and the stage flags say which pass is running.
     *
     * That is not cosmetic. The console's job poller treats "done has not moved
     * for ESP_CART_DUMP_STALL_S" as a dead job, and erasing 1 MB is ~23 sector
     * erases at ~0.9 s each: a phase that reported nothing would be declared
     * stalled at 20 s, every single time, on a job that was working perfectly.
     * Each pass resetting to 0 is also a change, so the poller stays fed across
     * the phase boundaries too. */
    s_st.total = size;
    s_st.done  = 0;

    /* ---- erase every sector the new ROM will occupy ---------------------
     *
     * Force read-array mode first. flash_probe() and flash_read_cfi() both put
     * the chip into a mode that answers with IDs or a query table instead of
     * the array, and both reset afterwards -- but if either reset failed to
     * take, the erase's completion poll would be reading autoselect output
     * (0xC2 at address 0) which can NEVER become 0xFF, and the erase would
     * "time out" while actually having worked. One extra command is cheap
     * insurance against a whole class of false failure. */
    flash_reset();

    for (uint32_t at = 0; at < size; ) {
        uint32_t base = 0;
        const uint32_t ssz = flash_sector_at(at, &base);
        if (ssz == 0) {
            fclose(f);
            return ESP_LINK_CART_ERR_ERASE;
        }
        if (s_job_abort) {
            fclose(f);
            return ESP_LINK_CART_ERR_ABORTED;
        }
        uint32_t took = 0;
        const bool erased = flash_erase_sector(base, &took);
        /* Publish the FIRST sector's duration whatever the outcome. It is the
         * number that separates "slow sector" from "this is a chip erase" from
         * "stuck", and on a success it is otherwise invisible -- the job just
         * takes however long it takes and nothing says why. checksum_calc is
         * unused until the verify pass, so this costs nothing.
         *
         * On a FAILURE the field already carries the Q7/Q6/Q5 status pair, which
         * is worth more than an elapsed time that is just the timeout, so only
         * a success writes here. */
        if (at == 0 && erased) {
            s_st.checksum_calc = (took > 0xFFFFu) ? 0xFFFFu : (uint16_t)took;
        }
        if (!erased) {
            fclose(f);
            return ESP_LINK_CART_ERR_ERASE;
        }
        at = base + ssz;
        s_st.done = (at < size) ? at : size;
        vTaskDelay(1);
    }
    s_st.stage_flags |= ESP_LINK_CART_F_ERASED;

    /* ---- program, bank by bank ------------------------------------------ */
    s_st.done = 0;
    for (uint32_t bank = 0; bank < size / 0x4000u; ++bank) {
        const uint16_t win = rom_bank_window(bank);

        for (uint32_t off = 0; off < 0x4000u; off += CART_JOB_BUF) {
            if (s_job_abort) {
                fclose(f);
                return ESP_LINK_CART_ERR_ABORTED;
            }
            if (fread(buf, 1, CART_JOB_BUF, f) != CART_JOB_BUF) {
                fclose(f);
                return ESP_LINK_CART_ERR_FILE;
            }
            for (uint32_t i = 0; i < CART_JOB_BUF; ++i) {
                if (!flash_program_byte((uint16_t)(win + off + i), buf[i])) {
                    fclose(f);
                    return ESP_LINK_CART_ERR_PROGRAM;
                }
            }
            s_st.done += CART_JOB_BUF;
        }
        /* Same reason as dump_rom: this core's idle task has to be scheduled
         * or the task watchdog fires partway through. */
        vTaskDelay(1);
    }
    s_st.stage_flags |= ESP_LINK_CART_F_ROM_DONE;

    /* ---- verify from the cartridge, not from what we think we wrote ------
     * The program loop already checked each byte as it settled, but that reads
     * back through the same command sequence that just ran. This re-reads the
     * array cleanly, from the top, and compares CRC32 against the file -- the
     * same number cart_name_db.h is keyed on, so a pass here means the cart now
     * holds a byte-identical copy of the canonical release. */
    if (fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return ESP_LINK_CART_ERR_FILE;
    }
    /* HEAP, not the stack: CART_JOB_BUF is 4 KB and CART_JOB_STACK is 6 KB, so
     * a local array of this size is a stack overflow, not a buffer. */
    uint8_t *vbuf = heap_caps_malloc(CART_JOB_BUF, MALLOC_CAP_8BIT);
    if (!vbuf) {
        fclose(f);
        return ESP_LINK_CART_ERR_FILE;
    }
    uint32_t crc_file = 0xFFFFFFFFu, crc_cart = 0xFFFFFFFFu;
    uint16_t sum = 0;
    int32_t  verr = 0;
    s_st.done = 0;

    for (uint32_t bank = 0; bank < size / 0x4000u && !verr; ++bank) {
        const uint16_t win = rom_bank_window(bank);

        for (uint32_t off = 0; off < 0x4000u; off += CART_JOB_BUF) {
            if (fread(buf, 1, CART_JOB_BUF, f) != CART_JOB_BUF) {
                verr = ESP_LINK_CART_ERR_FILE;
                break;
            }
            cart_read_block((uint16_t)(win + off), CART_JOB_BUF, vbuf, false);
            crc_file = crc32_update(crc_file, buf,  CART_JOB_BUF);
            crc_cart = crc32_update(crc_cart, vbuf, CART_JOB_BUF);
            for (uint32_t i = 0; i < CART_JOB_BUF; ++i) {
                const uint32_t abs = bank * 0x4000u + off + i;
                if (abs != 0x014Eu && abs != 0x014Fu) {
                    sum = (uint16_t)(sum + vbuf[i]);
                }
            }
            s_st.checksum_calc = sum;
            s_st.crc32 = ~crc_cart;
            s_st.done += CART_JOB_BUF;
        }
        vTaskDelay(1);
    }
    free(vbuf);
    fclose(f);

    if (verr) {
        return verr;
    }
    if (crc_file != crc_cart) {
        return ESP_LINK_CART_ERR_VERIFY;
    }
    s_st.stage_flags |= ESP_LINK_CART_F_VERIFIED;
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
    /* A FLASH job must survive a cartridge with no readable header. Every other
     * job needs the probe to succeed -- you cannot dump a cart you cannot
     * identify -- but a flash job that has already erased bank 0 is looking at
     * exactly that, and refusing it there would strand a half-written cartridge
     * with no way back. The source ROM's own header supplies what is needed
     * (see flash_rom), so the probe is advisory here. */
    if (err && s_job_kind != JOB_FLASH) {
        job_fail(err);
        goto out;
    }
    if (info.mbc == ESP_LINK_CART_MBC_UNKNOWN && s_job_kind != JOB_FLASH) {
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
    } else if (s_job_kind == JOB_FLASH) {
        /* total is set inside, once the source file's size is known -- it is a
         * property of the ROM being written, not of the cartridge being
         * overwritten, and those differ (that is the whole point). */
        err = flash_rom(&info, name, buf);
        if (err) { job_fail(err); goto out; }
    } else {
        s_st.total = info.ram_bytes;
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
    s_st.wr_stall_ms   = 0;
    s_st.rd_xfer_ms    = 0;
    s_st.rd_other_ms   = 0;
    s_st.sum_ms        = 0;
    s_st.yield_ms      = 0;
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
     * answering CART_STATUS for the whole multi-minute job. (A ROM dump's card
     * writer does run on core 0, at the link task's own priority so the two
     * time-slice -- see wr_task.) */
    if (xTaskCreatePinnedToCore(job_task, "cart_job", CART_JOB_STACK, NULL,
                                CART_JOB_PRIO, &s_job, 1) != pdPASS) {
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

int32_t esp_link_cart_flash_start(const esp_link_cart_dump_t *req)
{
    return job_start(JOB_FLASH, req);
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
    /* Sampled live, so a caller polling CART_STATUS sees ACC_nINT move. The
     * inputs only mean anything in ACCESSORY mode (the mux routes D1 to us
     * there), but they are reported regardless -- interpreting them is the
     * console's job. */
    /* pins_init() parks every cart output at its safe level and is a no-op
     * once done, so calling it here only means IN0/IN1 (cart pins 2/31, wired
     * straight to the pads, NOT through the mux) can be read with the rail
     * OFF -- before anything on the connector has been energised. */
    pins_init();
    out->acc_pins = 0;
    if (s_pins_ready) {
        out->acc_pins = ESP_LINK_CART_ACC_PIN_VALID |
            (s_acc_en                          ? ESP_LINK_CART_ACC_PIN_EN   : 0) |
            (gpio_get_level(CART_PIN_ACC_nINT) ? ESP_LINK_CART_ACC_PIN_nINT : 0) |
            (gpio_get_level(CART_PIN_ACC_IN0)  ? ESP_LINK_CART_ACC_PIN_IN0  : 0) |
            (gpio_get_level(CART_PIN_ACC_IN1)  ? ESP_LINK_CART_ACC_PIN_IN1  : 0)
#if CART_RAIL_SPLIT
          | ((s_power == ESP_LINK_CART_PWR_ACCESSORY &&
              gpio_get_level(CART_PIN_ACC_GPIO)) ? ESP_LINK_CART_ACC_PIN_GPIO : 0)
#endif
            ;
    }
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

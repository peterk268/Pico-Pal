/*
 * esp_link_cart.h - Game Boy cartridge dumper / accessory port, ESP32 side.
 *
 * Full design, electrical review and bring-up ladder: docs/cart-dumping.md.
 * Third-party accessory contract: docs/accessory-port.md.
 *
 * The ESP owns the cartridge bus outright. Sixteen address bits and eight data
 * bits are driven through four shift registers hanging off ONE SPI clock and
 * ONE data wire (SPI3/VSPI, separate from the SPI2 fat pipe to the RP2350), and
 * the dump is written to the SD card by this chip, inside the lease from
 * docs/esp-sd-handover.md. The RP2350 orchestrates and draws progress; it never
 * sees the ROM bytes.
 *
 * NOTHING HERE HAS RUN ON HARDWARE. The expansion board that bodges this onto
 * the current prototype has not arrived. Treat every timing constant as a first
 * guess and see docs/cart-dumping.md §9.2 for the order to bring it up in.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_link_proto.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ pins --
 *
 * GPIO32 and GPIO35 were the on-board IR emitter and TSOP receiver. That
 * hardware has been REMOVED from the board -- IR becomes an accessory instead
 * -- so both pads are free and the cart port takes them.
 *
 * esp_link_ir.c still hard-codes 32 and 35 and will happily route a UART to
 * GPIO32 if anything ever sends IR_ENABLE. Nothing does today, but that file
 * now describes hardware that does not exist; repoint or retire it before the
 * IR accessory lands. (docs/cart-dumping.md F1.)
 */
#define CART_PIN_SHF_CLK    18   /* SPI3 native IOMUX SCLK -> all 4 registers */
#define CART_PIN_SHF_MOSI   23   /* SPI3 native IOMUX MOSI -> the '595 SERs   */
#define CART_PIN_SHF_MISO   39   /* U5 '165 QH. Input-ONLY pad, which is the  */
                                 /* point: it can never drive, so this line   */
                                 /* cannot be contended by a firmware bug     */
#define CART_PIN_LATCH_IN   19   /* U5 '165 PL, active low (10k pull-up R3)   */
#define CART_PIN_LATCH_ADD  21   /* U7+U8 RCLK, rising edge latches           */
#define CART_PIN_LATCH_OUT  22   /* U6 RCLK, rising edge latches              */
#define CART_PIN_nRD         4   /* -> U4A -> cart pin 4 ...                  */
#define CART_PIN_nRD_SWAPPED 5   /* ... or here on v6: see below              */
#define CART_PIN_nWR         9   /* -> U4B -> cart pin 3, AND U6's OE         */
#define CART_PIN_CS_SRAM    10   /* -> U4C -> cart pin 5                      */
#define CART_PIN_MODE_SEL   33   /* TPS2116 PR1 (inverted on reworked boards, */
                                 /* ESP_LINK_CART_PWRF_PR1_INV) + mux SEL.    */
                                 /* With CART_RAIL_SPLIT: mux SEL ONLY        */

/* The real v6 board's GBA rail split (docs/cart-dumping.md 7.6). A BUILD
 * property of this image, not just a CART_POWER flag like PR1_INV and OTG: the
 * fat-pipe CS moves from GPIO27 to GPIO38 with it (esp_link_spi.h), and that
 * pin is claimed at boot, before the console has said anything. Set by the
 * component's CMakeLists.txt from board_rev.h BOARD_CART_RAIL_SPLIT, never by
 * hand. The console sends ESP_LINK_CART_PWRF_RAIL_SPLIT on every CART_POWER and
 * this image refuses any that disagrees (ERR_BOARD), so a mismatched image
 * never drives a moved pin. */
#ifndef CART_RAIL_SPLIT
#error "CART_RAIL_SPLIT comes from board_rev.h via esp_link_device's CMakeLists.txt; this file was compiled without it"
#endif

#if CART_RAIL_SPLIT
/* Cart pin 22 (CART_D0 on the mux A side) is ACC_GPIO, a BIDIRECTIONAL line to
 * the accessory. It shares GPIO22 with LATCH_OUT: the mux puts each one's
 * target out of reach in the other's mode (U6's RCLK only matters with the B
 * side selected). So GPIO22 is an INPUT for the whole ACCESSORY session --
 * LATCH_OUT's 10k pull-down holds it low until something drives it -- and an
 * output (LATCH_OUT, low) in every other mode (acc_gpio_release/claim). */
#define CART_PIN_ACC_GPIO   22   /* == CART_PIN_LATCH_OUT                     */
#define CART_PIN_RAIL_SEL   13   /* -> Q4 -> TPS2116 PR1. High = 5 V, low =   */
                                 /* 3.3 V; OFF = low (PR1 pulled up behind Q4) */
#define CART_PIN_ADD_OE     15   /* U7/U8 OE, ACTIVE LOW. Reset pull-UP (the  */
                                 /* MTDO strap) = address bus released        */
#define CART_PIN_CART_EN    12   /* TPS2116 MODE + (inverted) mux EN. GPIO12  */
                                 /* is the MTDI strap (high at reset = 1.8 V  */
                                 /* flash); this net carries only pull-DOWNS  */
                                 /* (MODE's 10k, Q1's R4), so the strap and   */
                                 /* "rail off" are the same level             */
#define CART_PIN_nCS_SRAM2  32   /* -> U4D -> cart pin 30 (GBA /CS2), ACTIVE  */
                                 /* LOW, 10k pull-up = deselected. Above 31:  */
                                 /* GPIO_OUT1, so not for the hot loop        */
/* The accessory enable is the same line: cart pin 30, ACTIVE LOW. Its resting
 * level (high) is GB /RES and GBA /CS2 deasserted, which is also "accessory
 * not enabled". U4D is outside the mux and runs from CART_VCC, so it reaches a
 * battery pack that is powering CART_VCC itself, with CART_EN low and the mux
 * off -- and GPIO32 is an RTC pad, so the level holds through deep sleep. */
#define CART_PIN_nACC_EN    CART_PIN_nCS_SRAM2
#define CART_PIN_DATA_OE    27   /* U6 OE, ACTIVE LOW, 10k pull-up = U6 off   */
                                 /* the bus. Replaces the U23 gate: firmware  */
                                 /* drives it low with nWR on every write and */
                                 /* for the GBA burst (A16-A23), else high    */
#else
#define CART_PIN_CART_EN    32   /* TPS2116 MODE + (inverted) mux EN          */
#define CART_PIN_ACC_EN     13   /* accessory mode only, via mux -> CART_D0.  */
                                 /* ACTIVE HIGH: low = accessory not enabled, */
                                 /* which is where the 100k pull-down parks   */
                                 /* it before firmware runs                   */
#endif
#define CART_PIN_ACC_nINT   34   /* accessory mode only, via mux <- CART_D1.  */
                                 /* ACTIVE LOW, 100k pull-up on the ESP side  */
#define CART_PIN_ACC_IN0    36   /* cart pin 2 (PHI), input-only pad          */
#define CART_PIN_ACC_IN1    35   /* cart pin 31 (VIN/audio), input-only pad   */

/* GPIO32 and 33 are RTC pads with no internal pull at reset, so CART_EN floats
 * until firmware runs (on v6 it is GPIO12, whose reset pull-down helps, but the
 * rule is the same). That is safe ONLY because the TPS2116's MODE pin carries
 * a 10k pull-down: without it a floating MODE is an undefined rail. Same for
 * PR1, which must sit HIGH: on the board as built that is a pull-up on
 * MODE_SELECT; after the inverter rework it is PR1's own pull-up to VBAT, with
 * MODE_SELECT pulled DOWN (the inverter's off state). Neither is optional --
 * MODE low + PR1 low is 5 V on the slot. MODE_SEL itself is left undriven until
 * the first CART_POWER says which board this is (mode_sel_init). */

/* nRD moves with the board, too. v6 swaps GPIO4 and GPIO5 so each pin's reset
 * pull is its signal's safe level: nRD goes to GPIO5 (pull-up = strobe idle),
 * and GPIO4 (pull-down = boost off) becomes the BQ25616J's OTG enable for the
 * 5 V boost (docs/usb-c-otg.md). The console says which with
 * ESP_LINK_CART_PWRF_OTG on every CART_POWER, and nRD is left undriven
 * until it does (nrd_init) -- on a v6 board, "nRD high" on GPIO4 is the boost
 * switched on. Its 10k pull-up holds it deasserted meanwhile on either board.
 *
 * CART_PIN_OTG is driven ONLY with that same flag (otg_init), and only by
 * esp_link_cart_power(): high before CART_EN for CART mode, low after CART_EN
 * on the way back to OFF. On a board without the swap GPIO4 IS nRD, so without
 * the flag it is never touched as OTG. */
#define CART_PIN_OTG         4   /* v6: BQ25616J OTG, ACTIVE HIGH (boost on)  */

/* Data-line topology. See docs/cart-dumping.md F2.
 *
 *   1 (default) = U5's QH runs to CART_PIN_SHF_MISO on its own wire. Ordinary
 *       full duplex, no contention, and it unlocks the PIPELINED read: one
 *       24-bit transaction per byte carries the next address out on the same
 *       clocks that bring the current byte in. Halves the transaction count.
 *
 *   0 = the first-draft topology, U5's QH sharing the MOSI net. A '165 has no
 *       output enable -- CE/pin 15 inhibits the CLOCK, not the output -- so it
 *       drives that wire continuously and fights the ESP on every address
 *       write, at roughly 45 mA. Three-wire SPI does not help: it only controls
 *       when the ESP releases the pad, and the contention happens while the ESP
 *       is legitimately driving. This path exists for bring-up on an unmodified
 *       board and REQUIRES a 330-470R series resistor at U5 pin 9. */
#ifndef CART_SPLIT_MISO
#define CART_SPLIT_MISO 1
#endif

/* The GBA read path is three '165s chained into one MISO wire; there is no
 * shared-wire version of it. */
#if CART_RAIL_SPLIT && !CART_SPLIT_MISO
#error "CART_RAIL_SPLIT needs CART_SPLIT_MISO=1"
#endif

/* Default shift-register clock. Deliberately slow: the first life of this bus
 * is bodge wires. Overridable per session by esp_link_cart_power()'s clock_hz
 * so the ceiling can be found without a lockstep firmware bump on both chips. */
#define CART_DEFAULT_CLOCK_HZ (8u * 1000u * 1000u)

/* Default bus cycle shaping, microseconds. These are paid once per byte and so
 * ARE the dump time: at 1+1 a 2 MB ROM spends ~4 s in delays, at 4+4 it spends
 * ~17 s. A mask ROM's address-to-data is a few hundred ns and the '595s settle
 * in tens of ns, so 1 us each is already ~3x margin -- but it is margin over a
 * DATASHEET, not over a bodge-wired board, so start here and walk them down
 * with the global checksum as the pass/fail. */
#define CART_DEFAULT_SETTLE_US 2u
#define CART_DEFAULT_ACCESS_US 2u

/* --------------------------------------------------------------- session --*/

/* Set the rail + mux state. mode is ESP_LINK_CART_PWR_*.
 *
 * This is the ONLY way the rail moves, and it always transits through OFF:
 * MODE_SELECT drives the TPS2116's PR1, and changing PR1 while the rail is live
 * does a break-before-make switchover that browns out whatever is plugged in.
 * Going to OFF also disables cartridge SRAM first if this driver ever enabled
 * it -- a rail collapsing under a write-enabled SRAM is how real save files die
 * (docs/cart-dumping.md §5.2).
 *
 * Returns 0 on success, else esp_err_t or ESP_LINK_CART_ERR_*. */
int32_t esp_link_cart_power(const esp_link_cart_power_t *req);

/* Loopback the data path with NO CARTRIDGE and nothing reaching the connector:
 * drive patterns out through U6, read them back through U5. Must be run in
 * ACCESSORY mode, where the mux routes the cart's data pins to the RP2350 side
 * so U6's outputs never leave the board. Proves SPI, the shared clock, both
 * latch strobes and both data registers in one command. */
int32_t esp_link_cart_selftest(esp_link_cart_selftest_t *out);

/* Read + decode the cartridge header. Requires CART mode. Fills `out`
 * regardless of outcome (so a failure still reports what was seen); returns 0
 * only if the Nintendo logo matched. */
int32_t esp_link_cart_probe(esp_link_cart_info_t *out);

/* Read + check a GBA cartridge's header with the GBA protocol. Requires GBA
 * mode, which only a CART_RAIL_SPLIT image on a rail-split board reaches. Fills
 * `out` regardless; returns 0 only if hdr_ok. Read-only: no write cycle ever
 * reaches the cartridge, because whatever is in the slot has not been
 * identified yet. */
int32_t esp_link_cart_gba_probe(esp_link_cart_gba_info_t *out);

/* Start a background dump to the SD card. Requires CART mode AND a mounted SD
 * lease. Returns immediately; poll esp_link_cart_status(). */
int32_t esp_link_cart_dump_start(const esp_link_cart_dump_t *req);

/* Write a .sav from the SD card back onto the cartridge, then verify it by
 * reading it back. Same async contract as dump_start. */
int32_t esp_link_cart_restore_start(const esp_link_cart_dump_t *req);

/* Write a ROM from the SD card ONTO the cartridge's flash: erase every sector
 * the new ROM covers, program it, then re-read the array and compare CRC32
 * against the source file. Same async contract as dump_start.
 *
 * THE MOST DESTRUCTIVE CALL IN THIS HEADER. It overwrites the game, and once
 * the first sector is erased the cartridge's old contents are gone — on a repro
 * that is the only copy that ever existed. `req->name` is the SOURCE ROM's base
 * name on the card (no directory, no extension; .gb and .gbc are both tried).
 *
 * Erases everything first and only then programs, deliberately: interleaving
 * per sector would leave a half-old/half-new ROM that boots and misbehaves,
 * where this leaves a blank cartridge that fails obviously and can be retried.
 *
 * Progress via ESP_LINK_CART_F_ERASED / _ROM_DONE / _VERIFIED. */
int32_t esp_link_cart_flash_start(const esp_link_cart_dump_t *req);

/* Ask a running job to stop at its next block boundary. */
int32_t esp_link_cart_abort(void);

void esp_link_cart_status(esp_link_cart_status_t *out);

/* Debug window: read/write up to ESP_LINK_CART_PEEK_MAX bytes at an arbitrary
 * address. The only way to interrogate an MBC by hand on a chip with no
 * console. `poke` is not a flasher and must never become one. */
int32_t esp_link_cart_peek(const esp_link_cart_peek_t *req, uint8_t *out);
int32_t esp_link_cart_poke(const esp_link_cart_poke_t *req, const uint8_t *data);

#ifdef __cplusplus
}
#endif

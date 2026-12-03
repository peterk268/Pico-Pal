/*
 * esp_link_ir.h - ESP32 side of the infrared TRANSMIT path.
 *
 * Transmit only, on purpose. The board's IR receiver is a TSOP77438 (38 kHz
 * demodulating remote-control part) which physically cannot decode IrDA SIR or
 * any unmodulated signal, so there is no receive path to implement yet. See
 * docs/ir-and-pokewalker.md §0.
 *
 * The ESP is a dumb SIR modem here: it owns the 3/16 pulse encoding (done in
 * UART hardware) and nothing above it. Packet framing, the 0xAA whitening and
 * the Pokéwalker checksum all live on the RP2350.
 */

#pragma once

#include <stdint.h>

/* RETIRED, kept for the accessory that replaces it.
 *
 * The on-board IR emitter and TSOP receiver have been REMOVED from the board;
 * IR comes back as a cartridge-slot accessory. Their pads (GPIO32/35) now
 * belong to the cart port -- GPIO32 is CART_EN, so a stray IrDA transmit would
 * cut cartridge power mid-dump. Default 0 compiles this to stubs that touch no
 * pins; the implementation stays in the tree because the protocol, the SIR
 * polarity lesson and the parked-low invariant are all still correct and will
 * be wanted again.
 *
 * Turning it back on requires repointing IR_TX_GPIO/IR_RX_GPIO first: the build
 * fails on purpose if they still collide with a cart pin.
 *
 * NOTE for the accessory version: the port's three buffered outputs are plain
 * ESP GPIOs behind a '125, so a UART CAN still be routed to one through the
 * GPIO matrix. The hardware SIR encoder is not lost with the on-board LED --
 * see docs/accessory-port.md. */
#ifndef ESP_LINK_IR_ENABLE
#define ESP_LINK_IR_ENABLE 0
#endif
#include "esp_link_proto.h"   /* esp_link_ir_stats_t */

#ifdef __cplusplus
extern "C" {
#endif

/* Configure (on != 0) or release (on == 0) the SIR encoder.
 *
 * While configured but idle the LED pin is PARKED LOW by routing the pad away
 * from the UART -- see the comment in esp_link_ir.c for why that matters.
 * Returns an esp_err_t (0 == ESP_OK). */
int32_t esp_link_ir_configure(uint8_t on, uint8_t invert, uint32_t baud);

/* Emit `len` bytes as IrDA SIR and block until the last pulse has left the pin.
 * Returns an esp_err_t (0 == ESP_OK); ESP_ERR_INVALID_STATE if not configured. */
int32_t esp_link_ir_tx(const uint8_t *data, uint32_t len);

/* Counters + the currently-active config, for the RP2350 to print. */
void esp_link_ir_get_stats(esp_link_ir_stats_t *out);

#ifdef __cplusplus
}
#endif

/*
 * esp_link_spi.h - ESP32 (slave) side of the high-speed RP2350 SPI link.
 *
 * Second link to the RP2350, alongside the UART control channel
 * (esp_link_device.h). The RP2350 is SPI master; the ESP32 is the slave on the
 * shared SPI0 bus at ~10 MHz. Framing is the shared esp_link_spi_proto.h.
 *
 * Shell scope: a background task that arms fixed-length slave transactions and
 * ECHOes any ECHO request back to the master (loopback bring-up test). Real
 * data handlers (audio -> BT, IR, cart dump) hang off the same task later.
 *
 * ===========================================================================
 *  ESP-side pin map (confirmed against the board 2026-07-21)
 * ===========================================================================
 * These are the ACTUAL ESP32 GPIOs wired to the RP2350's SPI0 bus
 * (RP2350 SCK=GPIO2, MOSI=GPIO3, MISO=GPIO4) and the ESP CS (IOX_ESP_nCS).
 * SCK=14 is on SPI2/HSPI; MOSI/MISO/CS are routed via the GPIO matrix.
 * Override from the build if a rev changes wiring:
 *   idf.py -DESP_SPI_SLAVE_SCK_GPIO=14 build
 */

#pragma once

#include <stdint.h>
#include <stdbool.h>

#include "esp_link_proto.h"   /* esp_link_spi_stats_payload_t */

#ifdef __cplusplus
extern "C" {
#endif

/* Fill *out with the SPI slave's debug counters (for the UART GET_SPI_STATS
 * command). Safe to call from the UART task while the slave task runs. */
void esp_link_spi_get_stats(esp_link_spi_stats_payload_t *out);

#ifndef ESP_SPI_SLAVE_HOST
#define ESP_SPI_SLAVE_HOST  SPI2_HOST   /* HSPI on classic ESP32 */
#endif

#ifndef ESP_SPI_SLAVE_SCK_GPIO
#define ESP_SPI_SLAVE_SCK_GPIO  14      /* RP2350 GPIO2 (SCK)  */
#endif
#ifndef ESP_SPI_SLAVE_MOSI_GPIO
#define ESP_SPI_SLAVE_MOSI_GPIO 25      /* RP2350 GPIO3 (MOSI) */
#endif
#ifndef ESP_SPI_SLAVE_MISO_GPIO
#define ESP_SPI_SLAVE_MISO_GPIO 26      /* RP2350 GPIO4 (MISO) */
#endif
/* The real v6 board (CART_RAIL_SPLIT=1, from board_rev.h; esp_link_cart.h)
 * gives GPIO27 to the cart's DATA_OE (U6) and moves this CS to GPIO38, an
 * input-only pad -- which a slave's CS only ever needs to be. Above 31, so its
 * level is in GPIO_IN1. */
#ifndef CART_RAIL_SPLIT
#error "CART_RAIL_SPLIT comes from board_rev.h via esp_link_device's CMakeLists.txt; this file was compiled without it"
#endif
#ifndef ESP_SPI_SLAVE_CS_GPIO
#if CART_RAIL_SPLIT
#define ESP_SPI_SLAVE_CS_GPIO   38      /* RP2350 IOX_ESP_nCS  */
#else
#define ESP_SPI_SLAVE_CS_GPIO   27      /* RP2350 IOX_ESP_nCS  */
#endif
#endif

/* Which core to pin the SPI slave task to. UART link loop runs on core 0
 * (app_main), so the fat pipe gets core 1 to itself. */
#ifndef ESP_SPI_SLAVE_TASK_CORE
#define ESP_SPI_SLAVE_TASK_CORE 1
#endif

/* Bring up the SPI slave and start the background service task. Non-blocking;
 * returns after the task is created. Call once from app_main BEFORE entering
 * the UART link loop. */
void esp_link_spi_start(void);

/* ---- Bus lease hooks (SD handover; see esp_link_sd.h) ---------------------
 * PARK releases the SPI2 peripheral so it can be re-initialised as a MASTER,
 * and RESUME puts the slave back exactly as esp_link_spi_start() left it.
 *
 * Neither deletes the slave task nor removes the CS interrupt handler: the
 * task is left blocked on its notify and the handler is only disabled, because
 * re-creating them is how the CS-woken arming and the MISO signal-reroute
 * gating (the two fixes that made the shared bus work at all) would get
 * regressed. Park only touches what must be released.
 *
 * Safe because the RP2350 leaves IOX_ESP_nCS DEASSERTED for the whole lease --
 * the CS ISR never fires, so the slave task cannot wake and race the master.
 * Both return an esp_err_t (0 == OK) and are idempotent.
 *
 * RESUME is NOT called from the give path. It is driven by its own UART
 * command (ESP_LINK_CMD_SPI_RESUME), which the RP2350 sends only after it has
 * deasserted the card and taken its own pads back -- resuming any earlier puts
 * this chip's MISO driver against the card's, on the same net. See the comment
 * on the resume itself. */
int32_t esp_link_spi_park(void);
int32_t esp_link_spi_resume(void);

/* True while the peripheral is released to the SD master. Used by the command
 * dispatcher as a backstop: if the RP2350 dies between the give and the resume,
 * the next link command of any kind brings the fat pipe back. */
bool esp_link_spi_is_parked(void);

#ifdef __cplusplus
}
#endif

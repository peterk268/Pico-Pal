/* spi.h
Copyright 2021 Carl John Kugler III

Licensed under the Apache License, Version 2.0 (the License); you may not use
this file except in compliance with the License. You may obtain a copy of the
License at

   http://www.apache.org/licenses/LICENSE-2.0
Unless required by applicable law or agreed to in writing, software distributed
under the License is distributed on an AS IS BASIS, WITHOUT WARRANTIES OR
CONDITIONS OF ANY KIND, either express or implied. See the License for the
specific language governing permissions and limitations under the License.
*/

#pragma once

#include <stdbool.h>
//
// Pico includes
#include "hardware/dma.h"
#include "hardware/gpio.h"
#include "hardware/irq.h"
#include "hardware/spi.h"
#include "pico/mutex.h"
#include "pico/sem.h"
#include "pico/types.h"

#define SPI_FILL_CHAR (0xFF)

// "Class" representing SPIs
typedef struct {
    // SPI HW
    spi_inst_t *hw_inst;
    uint miso_gpio;  // SPI MISO GPIO number (not pin number)
    uint mosi_gpio;
    uint sck_gpio;
    uint baud_rate;

    // Drive strength levels for GPIO outputs.
    // enum gpio_drive_strength { GPIO_DRIVE_STRENGTH_2MA = 0, GPIO_DRIVE_STRENGTH_4MA = 1, GPIO_DRIVE_STRENGTH_8MA = 2,
    // GPIO_DRIVE_STRENGTH_12MA = 3 }
    bool set_drive_strength;
    enum gpio_drive_strength mosi_gpio_drive_strength;
    enum gpio_drive_strength sck_gpio_drive_strength;

    // State variables:
    uint tx_dma;
    uint rx_dma;
    dma_channel_config tx_dma_cfg;
    dma_channel_config rx_dma_cfg;
    irq_handler_t dma_isr;
    bool dma_use_irq;
    // LOCAL CHANGE RP2350-GBC: the clock rate the SD driver believes the bus is
    // at -- 400kHz during card init, baud_rate after. spi0 is SHARED (SD/LCD/ESP,
    // see gpio.h), and a foreign user that reprograms the divider does not put it
    // back, so sd_spi_acquire() re-applies this on every transaction rather than
    // trusting whatever the last bus user left behind. Set by
    // sd_spi_go_{low,high}_frequency(); seeded by my_spi_init().
    uint claimed_baud;
    bool initialized;
    semaphore_t sem;
    mutex_t mutex;    
} spi_t;

// LOCAL CHANGE RP2350-GBC: per-phase profiling of the block-read path.
//
// A 2MB ROM load runs at ~1700 KB/s where the SPI clock alone allows ~2930, i.e.
// ~120us per 512-byte sector is spent NOT clocking. Two guesses at that gap
// (DMA-setup cost, XIP fetch) were implemented and measured as noise, so this
// exists to stop guessing: it attributes the time to token-wait / DMA / CRC /
// staging-copy so the next change is aimed at something real.
//
// Cost when enabled: 4 time_us_32() reads per sector (~1-2ms across a 2MB load),
// so it does not meaningfully perturb what it measures.
//
// RESULT (2026-08-06, 2MB ROM, 4098 blocks, 1205ms, 294us/block):
//   token=6.6  dma=209.5  crc=19.2  copy=55.9  other=2.9
// Read that as: the CARD IS NOT THE BOTTLENECK (token is ~nil, it streams CMD18
// blocks back-to-back) and neither is FatFs (other ~nil). dma=209.5 against a
// theoretical 170.7us for 512B @24MHz is close to the floor -- the PL022 inserts
// an idle gap between frames. crc=19.2 is high only because crc16() runs on the
// caller's PSRAM buffer, so it re-reads all 512 bytes over QMI.
// The one reclaimable item is copy=55.9 (19% of the load): the spi_rx_bounce ->
// PSRAM memcpy. It could be hidden almost entirely by doing it with a
// mem-to-mem DMA into a second alternating bounce buffer, so block N's copy
// overlaps block N+1's SPI -- worth ~1205ms -> ~975ms (1700 -> ~2100 KB/s).
// DELIBERATELY NOT DONE: another DMA channel + completion ordering in this
// driver is real risk, and even perfect would only reach ~2100 KB/s against a
// ~2400 KB/s ceiling. Not worth destabilizing a path that took a long debugging
// session to get right. Flip this to 1 to re-measure if that ever changes.
#ifndef SD_PROFILE
#define SD_PROFILE 0
#endif

#if SD_PROFILE
// Microseconds accumulated since the last sd_prof_reset(), plus a sector count.
// Not atomic and doesn't need to be: the SD path is core0-only under the bus
// mutex (see the ESP link doc's bus-arbitration section).
extern uint32_t sd_prof_token_us;   // sd_wait_token(): waiting for the card's 0xFE
extern uint32_t sd_prof_dma_us;     // the 512-byte DMA transfer itself
extern uint32_t sd_prof_crc_us;     // crc16() over each block
extern uint32_t sd_prof_copy_us;    // spi_rx_bounce -> caller's PSRAM buffer
extern uint32_t sd_prof_blocks;     // 512-byte blocks read
void sd_prof_reset(void);
// Prints the breakdown plus "other" (elapsed minus the sum), which is where any
// unattributed time hides. `elapsed_ms` is the caller's own wall-clock span.
void sd_prof_report(const char *what, uint32_t elapsed_ms);
#endif

#ifdef __cplusplus
extern "C" {
#endif

// SPI DMA interrupts
void __not_in_flash_func(spi_irq_handler)(spi_t *pSPI);
  
bool __not_in_flash_func(spi_transfer)(spi_t *pSPI, const uint8_t *tx, uint8_t *rx, size_t length);  
void spi_lock(spi_t *pSPI);
void spi_unlock(spi_t *pSPI);
bool my_spi_init(spi_t *pSPI);
void set_spi_dma_irq_channel(bool useChannel1, bool shared);

#ifdef __cplusplus
}
#endif

#ifndef NO_PICO_LED
#  define USE_LED 0
#endif

#if USE_LED
#  define LED_PIN 25
#  define LED_INIT()                     \
    {                                    \
        gpio_init(LED_PIN);              \
        gpio_set_dir(LED_PIN, GPIO_OUT); \
    }
#  define LED_ON() gpio_put(LED_PIN, 1)
#  define LED_OFF() gpio_put(LED_PIN, 0)
#else
#  define LED_ON()
#  define LED_OFF()
#  define LED_INIT()
#endif

/* [] END OF FILE */

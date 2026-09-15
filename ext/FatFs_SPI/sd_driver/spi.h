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
// RESULTS. 2MB Pokemon Prism, 4097 blocks. All four numbers are per-block us.
//
//   2026-08-06  1205ms 1700 KB/s  294us  token=6.6 dma=209.5 crc=19.2 copy=55.9 other=2.9
//   2026-09-15  1213ms 1688 KB/s  296us  token=8.8 dma=210.9 crc=19.6 copy=55.3 other=1.6
//     ^ re-measured after the RX-DMA priority fix: unchanged, so the split was stable.
//   + 16-bit frames           1146ms 1787 KB/s  280us  dma 210.9 -> 195.6
//   + direct-to-PSRAM rx       924ms 2216 KB/s  226us  copy 55.5 -> 0.0
//   + DMA CRC-16 sniffer       847ms 2418 KB/s  207us  crc 19.6 -> 0.3
//
//   NET: 1688 -> 2418 KB/s (+43%), load time -30%. See the LOCAL CHANGE comments in
//   spi.c for each mechanism, and the declarations at the bottom of this header.
//
// What was learned, so nobody re-derives it:
//  * The CARD is not the bottleneck (token ~nil; CMD18 blocks stream back-to-back) and
//    neither is FatFs (other ~nil). Both were wrong guesses in earlier sessions.
//  * dma is now 95% of the block and is AT THE FLOOR. The PL022 inserts an idle gap
//    PER FRAME, so 8-bit framing wasted ~2 cycles in every 10 (80.5% efficiency,
//    measured). 16-bit framing halves the gap count: ceiling 16/18 = 88.9%, and we
//    measure 86.0%. Only ~3% remains there; it is not worth chasing.
//  * crc was NEVER about memory. The old note here claimed it was high "because crc16()
//    runs on the caller's PSRAM buffer" -- that was DISPROVEN by measurement: pointing it
//    at the SRAM staging copy moved it only 19.6 -> 18.6us, because the block is
//    cache-warm from the memcpy that just wrote it. The cost was 512 table lookups, i.e.
//    pure CPU, which is why only moving it into hardware (the DMA sniffer) removed it.
//  * The copy was removed, NOT hidden. An earlier plan here was a mem-to-mem DMA into a
//    second alternating bounce; that was dropped in favour of simply letting the RX DMA
//    write PSRAM directly during the ROM load, which is bounded by shutdown_lcd() having
//    already parked core1 and stopped scanvideo. Fewer moving parts, and it fails LOUDLY
//    (ror=1 + retried CRC errors) rather than silently corrupting a half-copied buffer.
//
// Cost when enabled: 4 time_us_32() reads per sector (~1-2ms across a 2MB load), so it
// does not meaningfully perturb what it measures. Flip to 1 to re-measure.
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
/* LOCAL CHANGE RP2350-GBC: if the last staged read filled exactly (dest,len), return the
 * SRAM staging buffer holding the same bytes, else NULL. Lets sd_read_block() checksum
 * SRAM instead of dragging a PSRAM block back over the QMI (~19.6us -> a few us per
 * block). The returned pointer is valid only until the next staged transfer. */
const uint8_t *spi_staged_copy_of(const void *dest, size_t len);
/* LOCAL CHANGE RP2350-GBC: when enabled, a PSRAM rx destination is written DIRECTLY by
 * the RX DMA instead of being staged through spi_rx_bounce + memcpy (saves ~55.5us per
 * 512-byte block). ONLY safe while the scanvideo DMA is off -- see the long comment on
 * spi_direct_psram_rx in spi.c. Enable it around a bounded read and ALWAYS clear it
 * again; load_cart_rom_file() is the only caller. */
void spi_set_direct_psram_rx(bool enable);
/* LOCAL CHANGE RP2350-GBC: if the last successful block read into (dest,len) had its
 * CRC-16-CCITT computed by the DMA sniffer during the transfer, return it in *out and
 * true; else false and the caller must run software crc16(). Saves ~19.6us per block. */
bool spi_sniffed_crc16(const void *dest, size_t len, uint16_t *out);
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

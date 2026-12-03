/* spi.c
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

#include <stdbool.h>
#include <string.h>   // memcpy (LOCAL CHANGE RP2350-GBC: SRAM rx staging)
//
#include "pico/stdlib.h"
#include "pico/mutex.h"
#include "pico/sem.h"
//
#include "my_debug.h"
//
#include "spi.h"

static bool irqChannel1 = false;
static bool irqShared = true;

static inline void clear_dma_irq_request(spi_t *pSPI) {
    if (irqChannel1) {
        dma_hw->ints1 = 1u << pSPI->rx_dma;
    } else {
        dma_hw->ints0 = 1u << pSPI->rx_dma;
    }
}

void spi_irq_handler(spi_t *pSPI) {
    if (irqChannel1) {
        if (dma_hw->ints1 & 1u << pSPI->rx_dma) {  // Ours?
            dma_hw->ints1 = 1u << pSPI->rx_dma;    // clear it
            myASSERT(!dma_channel_is_busy(pSPI->rx_dma));
            sem_release(&pSPI->sem);
        }
    } else {
        if (dma_hw->ints0 & 1u << pSPI->rx_dma) {  // Ours?
            dma_hw->ints0 = 1u << pSPI->rx_dma;    // clear it
            myASSERT(!dma_channel_is_busy(pSPI->rx_dma));
            sem_release(&pSPI->sem);
        }
    }
}

void set_spi_dma_irq_channel(bool useChannel1, bool shared) {
    irqChannel1 = useChannel1;
    irqShared = shared;
}

// LOCAL CHANGE RP2350-GBC -- put the bus back in a usable state after a DMA
// timeout. Re-apply on any re-vendor of no-OS-FatFS-SD-SPI-RPi-Pico.
//
// Upstream just `return false`d on timeout and left everything as it was, which
// made a single transient permanent: the channels stay ARMED, so the next
// spi_transfer() reconfigures a BUSY channel (undefined) and its
// dma_start_channel_mask() is a no-op on a channel that is already running.
// Every subsequent transfer then times out too, and the third one lands in
// sd_spi_write()'s failure path. That is the two-timeouts-then-death signature
// seen on hardware 2026-07-31 (boot loop while the launcher decoded
// homescreen/bg.png).
static void __not_in_flash_func(spi_recover_after_timeout)(spi_t *pSPI) {
    // 1) Kill both channels so the next transfer starts from a known-idle state.
    dma_channel_abort(pSPI->tx_dma);
    dma_channel_abort(pSPI->rx_dma);

    // 2) An aborted channel can still have a completion IRQ in flight. Drop it
    //    and zero the semaphore, otherwise a late sem_release() hands the NEXT
    //    transfer an instant bogus acquire and we return before the data moved.
    clear_dma_irq_request(pSPI);
    sem_reset(&pSPI->sem, 0);

    // 3) Drain whatever the SPI block latched mid-transaction. A stale byte left
    //    in the RX FIFO shifts every following response by one, which surfaces
    //    much later as "card corruption" rather than as a bus error.
    spi_hw_t *hw = spi_get_hw(pSPI->hw_inst);
    while (hw->sr & SPI_SSPSR_RNE_BITS) (void)hw->dr;

    // 4) Clear the sticky overrun latch now that the FIFO is drained. The caller
    //    has already printed it (ror= in the timeout dump), and leaving it set
    //    would make the NEXT timeout report an overrun it didn't cause.
    hw->icr = SPI_SSPICR_RORIC_BITS;
}

// LOCAL CHANGE RP2350-GBC: SRAM staging buffer for PSRAM read destinations.
//
// ROOT CAUSE of the "DMA completion wait timed out ... rx_left=1 ... ror=1"
// failures (HW-confirmed 2026-08-06): when the caller's rx buffer lives in
// PSRAM, the RX DMA writes over the QMI bus -- the SAME bus that serves XIP code
// fetch from flash. While QMI is busy filling a cache line, the DMA's write side
// stalls. The PL022's RX FIFO is only 8 bytes and at 24.3MHz a byte lands every
// ~329ns, so ~2.6us of stall overruns the FIFO and loses a byte permanently.
// That byte desyncs the card mid-multi-block-read and the session cascades into
// CMD12/CRC/ECC failures.
//
// Staging through SRAM makes the destination immune: SRAM is on the main
// crossbar, not QMI, so no amount of flash traffic can stall the write. The
// PSRAM store becomes a memcpy issued AFTER the transfer completes, when the bus
// is idle -- a stall there costs microseconds instead of data.
//
// Done HERE rather than at each call site because every SD read in the firmware
// funnels through sd_read_block() -> sd_spi_transfer(pSD, NULL, buf, 512), so
// one buffer covers ROM loads, save states, cart RAM, background images, ID3
// tags -- and anything added later. Only reads need this: a TX underrun just
// idles the SPI clock, it cannot lose data.
//
// Not re-entrant, and doesn't need to be: every SPI0 user runs on core0 and the
// SD path holds pSPI->mutex across a transaction (spi_lock/sd_spi_acquire).
#if SD_PROFILE
uint32_t sd_prof_token_us, sd_prof_dma_us, sd_prof_crc_us, sd_prof_copy_us;
uint32_t sd_prof_blocks;

void sd_prof_reset(void) {
    sd_prof_token_us = sd_prof_dma_us = sd_prof_crc_us = sd_prof_copy_us = 0;
    sd_prof_blocks = 0;
}

void sd_prof_report(const char *what, uint32_t elapsed_ms) {
    const uint32_t n   = sd_prof_blocks ? sd_prof_blocks : 1;
    const uint32_t sum = sd_prof_token_us + sd_prof_dma_us +
                         sd_prof_crc_us + sd_prof_copy_us;
    // Everything the four buckets didn't catch: FatFs, the per-block command
    // overhead, our own loop. Signed so a mis-measurement shows up as negative
    // instead of wrapping into a huge positive number.
    const int32_t other_us = (int32_t)(elapsed_ms * 1000u) - (int32_t)sum;
    printf("[SDPROF] %s: %lu blocks in %lu ms | per-block us: token=%.1f "
           "dma=%.1f crc=%.1f copy=%.1f other=%.1f\n",
           what, (unsigned long)sd_prof_blocks, (unsigned long)elapsed_ms,
           (double)sd_prof_token_us / n, (double)sd_prof_dma_us / n,
           (double)sd_prof_crc_us  / n, (double)sd_prof_copy_us / n,
           (double)other_us / n);
}
#endif

#define SPI_RX_BOUNCE_BYTES 512   /* == BLOCK_SIZE_HC, the largest transfer */
static uint8_t spi_rx_bounce[SPI_RX_BOUNCE_BYTES] __attribute__((aligned(4)));

/* LOCAL CHANGE RP2350-GBC: which caller buffer spi_rx_bounce currently mirrors, so a
 * caller can CRC the SRAM staging copy instead of re-reading its PSRAM destination
 * over the QMI. See spi_staged_copy_of(). */
static const void *spi_staged_dest = NULL;
static size_t      spi_staged_len  = 0;

const uint8_t *spi_staged_copy_of(const void *dest, size_t len) {
    if (dest && dest == spi_staged_dest && len == spi_staged_len)
        return spi_rx_bounce;
    return NULL;
}

/* LOCAL CHANGE RP2350-GBC: opt OUT of SRAM staging, letting the RX DMA write straight to
 * a PSRAM destination and skipping the per-block memcpy (measured 55.5us of a 280us
 * block -- 20%).
 *
 * WHY THIS IS NOT JUST UNDOING THE 2026-08-06 STAGING FIX: staging was added against
 * `ror=1` RX FIFO overruns, but the 2026-09-03 root-cause work showed staging did NOT
 * actually fix them (they recurred with rxb=1, i.e. while staging into SRAM). The real
 * cause was DMA ARBITRATION -- the SD RX channel was low-priority against scanvideo's
 * HIGH_PRIORITY ch0-4, and on RP2350 a low-priority channel is not serviced AT ALL while
 * a high-priority one is requesting. That was fixed by promoting the RX channel.
 *
 * So this is only safe where the aggressor is absent, which is why it is a FLAG and not a
 * default. `load_cart_rom_file()` is exactly that case: it opens with `shutdown_lcd()`,
 * which parks core1 AND calls `scanvideo_timing_enable(false)`, so the scanline DMA is
 * off for the whole read. Every other staged path (launcher bg, save states, ID3 scratch)
 * runs with scanvideo LIVE and MUST keep staging.
 *
 * Failure mode if this is ever wrong is LOUD, not silent: `ror=1` in the existing
 * spi_transfer diagnostic plus block CRC errors, which sd_read_blocks already retries. */
static bool spi_direct_psram_rx = false;

void spi_set_direct_psram_rx(bool enable) { spi_direct_psram_rx = enable; }

/* LOCAL CHANGE RP2350-GBC: hardware CRC-16-CCITT via the DMA sniffer.
 *
 * sd_read_block()'s software crc16() costs a measured 19.6us per 512-byte block -- 8.7%
 * of the block once the staging memcpy was removed -- and it is pure COMPUTE (512 table
 * lookups). Proven, not assumed: moving its source from PSRAM to SRAM changed it by only
 * 1us, and pinning crc16 in RAM was previously measured as noise. So the only way to
 * remove it is to not run it.
 *
 * The DMA sniffer computes CRC-16-CCITT (poly 0x1021, seed 0, MSB-first, no final XOR --
 * exactly SD's block CRC) on data as it passes through a channel, for free, during the
 * transfer that was happening anyway.
 *
 * BYTE ORDER vs the 16-bit frame path: the RP2350 datasheet states the sniff hardware is
 * "downstream of the DMA channel byteswap performed in the read master", so the sniffer
 * observes precisely the bytes that land in memory -- the same bytes software crc16 would
 * have read. SNIFF_CTRL_BSWAP therefore stays OFF; enabling it would cancel the channel
 * BSWAP and checksum the wrong order.
 *
 * FAILURE MODE IS SAFE: a wrong computation mismatches the card's transmitted CRC, so a
 * block gets REJECTED and retried (loudly, via the existing diagnostics). It cannot
 * silently accept corrupt data -- that would require colliding with the card's own CRC. */
static uint16_t    spi_sniff_crc   = 0;
static const void *spi_sniff_dest  = NULL;
static size_t      spi_sniff_len   = 0;

bool spi_sniffed_crc16(const void *dest, size_t len, uint16_t *out) {
    if (dest && dest == spi_sniff_dest && len == spi_sniff_len) {
        *out = spi_sniff_crc;
        return true;
    }
    return false;
}

// RP2350 SRAM is 0x20xxxxxx; PSRAM (the QMI XIP window) is 0x11xxxxxx. Same test
// the heap tracer uses to spot spills (sfe_pico_alloc.c).
static inline bool spi_addr_is_sram(const void *p) {
    return ((uintptr_t)p & 0xFF000000u) == 0x20000000u;
}

// SPI Transfer: Read & Write (simultaneously) on SPI bus
//   If the data that will be received is not important, pass NULL as rx.
//   If the data that will be transmitted is not important,
//     pass NULL as tx and then the SPI_FILL_CHAR is sent out as each data
//     element.
bool spi_transfer(spi_t *pSPI, const uint8_t *tx, uint8_t *rx, size_t length) {
    // myASSERT(512 == length || 1 == length);
    myASSERT(tx || rx);
    // myASSERT(!(tx && rx));

    // Redirect a PSRAM-bound read into the SRAM staging buffer; the real
    // destination is filled by memcpy once the transfer has completed. Must run
    // before the rx==NULL substitution below (that dummy is already in SRAM).
    // A transfer larger than the buffer can't be staged, but none exists today:
    // block reads are exactly _block_size (512) and command reads are 1 byte.
    uint8_t *rx_dest = NULL;
    if (rx && length <= SPI_RX_BOUNCE_BYTES && !spi_addr_is_sram(rx) &&
        !spi_direct_psram_rx) {
        rx_dest = rx;
        rx      = spi_rx_bounce;
    }

    // LOCAL CHANGE RP2350-GBC: remember whether these are REAL buffers or the fixed
    // dummies, so the 16-bit path below can swap in 16-bit-wide dummies. A non-
    // incrementing channel still reads/writes one element per frame, so an 8-bit dummy
    // under a 16-bit frame would source/sink the wrong width.
    const bool tx_is_real = (tx != NULL);
    const bool rx_is_real = (rx != NULL);

    // tx write increment is already false
    if (tx) {
        channel_config_set_read_increment(&pSPI->tx_dma_cfg, true);
    } else {
        static const uint8_t dummy = SPI_FILL_CHAR;
        tx = &dummy;
        channel_config_set_read_increment(&pSPI->tx_dma_cfg, false);
    }

    // rx read increment is already false
    if (rx) {
        channel_config_set_write_increment(&pSPI->rx_dma_cfg, true);
    } else {
        static uint8_t dummy = 0xA5;
        rx = &dummy;
        channel_config_set_write_increment(&pSPI->rx_dma_cfg, false);
    }
#if SD_PROFILE
    // Spans configure + start + completion wait: the whole cost of moving these
    // bytes, which for a 512-byte block should be ~171us of actual SPI clocking.
    const uint32_t prof_dma_t0 = time_us_32();
    if (512 == length) sd_prof_blocks++;
#endif

    // LOCAL CHANGE RP2350-GBC: 16-BIT FRAME FAST PATH.
    //
    // The PL022 inserts an idle gap between frames, and the gap is PER FRAME, so it is
    // pure overhead proportional to the frame COUNT. Measured on HW at 8 bits/frame:
    // a 512-byte block's DMA took 210.9us against 168.6us of actual bit time = 80.5%
    // efficiency, i.e. ~2 wasted SCK cycles per frame (8/(8+2) = 80%). Switching to
    // 16-bit frames halves the number of gaps: 16/(16+2) = 88.9%, which should take the
    // same block to ~190us. Nothing else changes -- same SCK, same DREQ, same card
    // protocol; SD block data is just a byte stream and does not care how we clock it.
    //
    // BYTE ORDER: SPI is MSB-first, so a 16-bit frame carries byte0 in bits 15:8. A
    // plain halfword store would land byte0 at offset 1 on this little-endian core, so
    // both channels set BSWAP, which swaps the two bytes of each halfword. RX: DR
    // (byte0<<8 | byte1) -> memory byte0,byte1. TX: memory byte0,byte1 -> DR
    // (byte0<<8 | byte1). Verified by the block CRC16, which would fail loudly on any
    // ordering mistake -- that is exactly why this is safe to land alongside the CRC
    // change below.
    //
    // GATED conservatively: only even lengths of at least 64 bytes (in practice the
    // 512-byte block transfers -- the 1-byte command/token/CRC reads stay 8-bit), and
    // only when BOTH DMA pointers are halfword-aligned. spi_rx_bounce is aligned(4);
    // a caller buffer might not be, so it is checked rather than assumed.
    const bool use16 = (length >= 64) && ((length & 1u) == 0) &&
                       (((uintptr_t)tx & 1u) == 0) && (((uintptr_t)rx & 1u) == 0);

    static const uint16_t dummy16 = ((uint16_t)SPI_FILL_CHAR << 8) | SPI_FILL_CHAR;
    static uint16_t rx_dummy16;

    if (use16) {
        // If we substituted an 8-bit dummy above, swap in the 16-bit one.
        if (!tx_is_real) tx = (const uint8_t *)&dummy16;
        if (!rx_is_real) rx = (uint8_t *)&rx_dummy16;
        spi_set_format(pSPI->hw_inst, 16, SPI_CPOL_0, SPI_CPHA_0, SPI_MSB_FIRST);
        channel_config_set_transfer_data_size(&pSPI->tx_dma_cfg, DMA_SIZE_16);
        channel_config_set_transfer_data_size(&pSPI->rx_dma_cfg, DMA_SIZE_16);
        channel_config_set_bswap(&pSPI->tx_dma_cfg, true);
        channel_config_set_bswap(&pSPI->rx_dma_cfg, true);
    }
    const size_t xfer_count = use16 ? (length / 2u) : length;

    // Clear any stale interrupt request.
    clear_dma_irq_request(pSPI);

    dma_channel_configure(pSPI->tx_dma, &pSPI->tx_dma_cfg,
                          &spi_get_hw(pSPI->hw_inst)->dr,  // write address
                          tx,                              // read address
                          xfer_count,  // element count (each element is of
                                       // size transfer_data_size)
                          false);  // start
    dma_channel_configure(pSPI->rx_dma, &pSPI->rx_dma_cfg,
                          rx,                              // write address
                          &spi_get_hw(pSPI->hw_inst)->dr,  // read address
                          xfer_count,  // element count (each element is of
                                       // size transfer_data_size)
                          false);  // start

    // LOCAL CHANGE RP2350-GBC: arm the CRC-16 sniffer on the RX channel for block-sized
    // reads, so the block checksum is computed in hardware during this transfer instead
    // of costing 19.6us of table lookups afterwards. Must come AFTER
    // dma_channel_configure() (which rewrites CTRL from rx_dma_cfg and would clear
    // SNIFF_EN) and BEFORE the start below. dma_sniffer_enable() pokes al1_ctrl, the
    // NON-triggering alias, so it cannot start the channel early.
    //
    // LOCAL CHANGE RP2350-GBC: and on the TX channel for block-sized WRITES (tx real,
    // rx dummy), so sd_write_block() gets its outgoing CRC for free too. BYTE ORDER is
    // the mirror image of RX: the sniffer sits after the channel byteswap, so on TX it
    // sees the SWAPPED halfword heading for DR rather than memory order. Turning
    // SNIFF_CTRL_BSWAP on under a BSWAPped (16-bit) channel cancels that -- the
    // datasheet's "their effects cancel" -- so it checksums the same memory-order bytes
    // the RX path does. A mistake here is loud: the card rejects the block's CRC.
    const bool sniff_rx = rx_is_real && (length >= 64);
    const bool sniff_tx = !sniff_rx && tx_is_real && (length >= 64);
    const bool sniff = sniff_rx || sniff_tx;
    if (length >= 64) {
        // Any block-sized transfer retires the last published CRC, so a stale one can
        // never be matched against a buffer this transfer did not checksum.
        spi_sniff_dest = NULL;
        spi_sniff_len  = 0;
    }
    if (sniff) {
        dma_sniffer_set_data_accumulator(0);   // SD block CRC16 seed is 0x0000
        dma_sniffer_set_byte_swap_enabled(sniff_tx && use16);
        dma_sniffer_enable(sniff_rx ? pSPI->rx_dma : pSPI->tx_dma,
                           DMA_SNIFF_CTRL_CALC_VALUE_CRC16, true);
    }

    // start them exactly simultaneously to avoid races (in extreme cases
    // the FIFO could overflow)
    dma_start_channel_mask((1u << pSPI->tx_dma) | (1u << pSPI->rx_dma));

    // LOCAL CHANGE RP2350-GBC: was 1000ms. A 512-byte block takes ~170us at
    // 24MHz (~10ms at the 400kHz init clock); if DMA hasn't finished in 100ms
    // the bus is wedged. Failing fast keeps a stuck transfer + retries under
    // the 2s system watchdog.
    uint32_t timeOut = 100;
    bool rc = true;
    if (pSPI->dma_use_irq) {
        // Wait for notification from DMA ISR.
        rc = sem_acquire_timeout_ms(&pSPI->sem, timeOut);
    } else {
        // Fallback path when DMA IRQ line is already owned elsewhere.
        absolute_time_t timeout_time = make_timeout_time_ms(timeOut);
        while (dma_channel_is_busy(pSPI->tx_dma) ||
               dma_channel_is_busy(pSPI->rx_dma)) {
            if (!(0 < absolute_time_diff_us(get_absolute_time(), timeout_time))) {
                rc = false;
                break;
            }
            tight_loop_contents();
        }
    }

    // LOCAL CHANGE RP2350-GBC: hand the bus back in the 8-bit state everyone else
    // expects, BEFORE the error check -- the timeout path below returns early, and
    // leaving spi0 in 16-bit mode would corrupt the next SD command AND whatever the
    // other owners of this shared bus (LCD, ESP) do next. They re-claim format on
    // their own next transfer (esp_spi_claim_format), but not before it.
    if (use16) {
        spi_set_format(pSPI->hw_inst, 8, SPI_CPOL_0, SPI_CPHA_0, SPI_MSB_FIRST);
        channel_config_set_transfer_data_size(&pSPI->tx_dma_cfg, DMA_SIZE_8);
        channel_config_set_transfer_data_size(&pSPI->rx_dma_cfg, DMA_SIZE_8);
        channel_config_set_bswap(&pSPI->tx_dma_cfg, false);
        channel_config_set_bswap(&pSPI->rx_dma_cfg, false);
    }

    // Harvest the hardware CRC and release the sniffer. Published ONLY on success: after
    // a timeout the accumulator covers a short transfer, and a stale key could then be
    // matched by a later read of the same buffer. Invalidate on the error path instead.
    if (sniff) {
        if (rc) {
            spi_sniff_crc  = (uint16_t)dma_sniffer_get_data_accumulator();
            spi_sniff_dest = sniff_tx ? (const void *)tx
                           : rx_dest  ? (const void *)rx_dest : (const void *)rx;
            spi_sniff_len  = length;
        } else {
            spi_sniff_dest = NULL;
            spi_sniff_len  = 0;
        }
        dma_sniffer_disable();
        dma_sniffer_set_byte_swap_enabled(false);   // the RX path relies on OFF
    }

    if (!rc) {
        // LOCAL CHANGE RP2350-GBC: dump enough state to tell the failure modes
        // apart. A timeout here is NEVER a slow or busy card -- we generate SCK,
        // so a 1-byte transfer's DMA completes in microseconds regardless of what
        // the card is doing. It means the SPI block produced no DREQs, or the
        // channels never ran. Read the line as:
        //   tx_left == len, sr TFE(0x01) set -> TX channel never ran (stolen,
        //                                       aborted, or not triggered)
        //   cr1 SSE bit (0x02) clear         -> somebody disabled spi0 on us --
        //                                       note spi0 is SHARED with the LCD
        //                                       (SD_SPI == LCD_SPI in gpio.h)
        //   tx_left == 0, rx_left > 0        -> shifted out, RX never advanced.
        //                                       Settle it with ris (below): the
        //                                       byte was either DROPPED or stolen.
        //   irq=1 with both channels idle    -> the completion IRQ was lost
        //
        // ris/mis are SSPRIS/SSPMIS -- the raw + masked interrupt status. The
        // overrun flag lives ONLY there (it is not in SSPSR), which is why the
        // "rx_left > 0" case was previously undiagnosable:
        //   ris RORRIS(0x01) set -> RX FIFO OVERRUN: a byte arrived while the
        //                           FIFO was full, i.e. the RX DMA's write side
        //                           stalled (PSRAM/QMI contention on a read into
        //                           a PSRAM buffer). The byte is genuinely gone.
        //   ris RORRIS clear     -> NOT an overrun: something else consumed the
        //                           byte out of the RX FIFO (a foreign read of
        //                           spi0's DR), or the DREQ never landed.
        // This reading is trustworthy because ROR is sticky but freshly cleared:
        // sd_spi_select() runs spi_write_blocking() immediately before every
        // transfer, and the SDK's implementation ends with an SSPICR RORIC write.
        // So a set ROR here was raised by THIS transfer, not an inherited one.
        spi_hw_t *hw = spi_get_hw(pSPI->hw_inst);
        DBG_PRINTF("DMA completion wait timed out in %s: len=%u txb=%d rxb=%d "
                   "tx_left=%u rx_left=%u sr=0x%02x cr1=0x%02x ris=0x%02x "
                   "mis=0x%02x ror=%d irq=%d\n",
                   __FUNCTION__, (unsigned)length,
                   (int)dma_channel_is_busy(pSPI->tx_dma),
                   (int)dma_channel_is_busy(pSPI->rx_dma),
                   (unsigned)dma_channel_hw_addr(pSPI->tx_dma)->transfer_count,
                   (unsigned)dma_channel_hw_addr(pSPI->rx_dma)->transfer_count,
                   (unsigned)hw->sr, (unsigned)hw->cr1,
                   (unsigned)hw->ris, (unsigned)hw->mis,
                   (int)!!(hw->ris & SPI_SSPRIS_RORRIS_BITS),
                   (int)pSPI->dma_use_irq);
        spi_recover_after_timeout(pSPI);
        return false;
    }
    // Shouldn't be necessary:
    dma_channel_wait_for_finish_blocking(pSPI->tx_dma);
    dma_channel_wait_for_finish_blocking(pSPI->rx_dma);

    myASSERT(!dma_channel_is_busy(pSPI->tx_dma));
    myASSERT(!dma_channel_is_busy(pSPI->rx_dma));

#if SD_PROFILE
    sd_prof_dma_us += time_us_32() - prof_dma_t0;
#endif

    // Staged read: hand the bytes to the caller's PSRAM buffer now that the SPI
    // transaction is over. A QMI stall during this copy is harmless -- nothing is
    // arriving on the bus to be dropped. Only on success: after a timeout the
    // staging buffer holds a short/garbage transfer the caller must not see.
    if (rx_dest) {
        // LOCAL CHANGE RP2350-GBC: publish the SRAM copy so sd_read_block() can CRC it
        // instead of the PSRAM destination. Measured: crc16 over PSRAM costs ~19.6us per
        // block because it drags all 512 bytes back over the QMI; over SRAM it is a few
        // us. Recorded as (dest,len) rather than a bare flag because sd_read_block does
        // two 1-byte sd_spi_write() calls (to read the card's CRC bytes) between the
        // block transfer and the crc16 -- those have a stack rx, so they do NOT stage and
        // must not be able to invalidate this. Only ever set on a SUCCESSFUL staged read.
        spi_staged_dest = rx_dest;
        spi_staged_len  = length;
#if SD_PROFILE
        const uint32_t prof_copy_t0 = time_us_32();
#endif
        memcpy(rx_dest, spi_rx_bounce, length);
#if SD_PROFILE
        sd_prof_copy_us += time_us_32() - prof_copy_t0;
#endif
    }

    return true;
}

void spi_lock(spi_t *pSPI) {
    myASSERT(mutex_is_initialized(&pSPI->mutex));
    mutex_enter_blocking(&pSPI->mutex);
}
void spi_unlock(spi_t *pSPI) {
    myASSERT(mutex_is_initialized(&pSPI->mutex));
    mutex_exit(&pSPI->mutex);
}

bool my_spi_init(spi_t *pSPI) {
    auto_init_mutex(my_spi_init_mutex);
    mutex_enter_blocking(&my_spi_init_mutex);
    if (!pSPI->initialized) {
        //// The SPI may be shared (using multiple SSs); protect it
        //pSPI->mutex = xSemaphoreCreateRecursiveMutex();
        //xSemaphoreTakeRecursive(pSPI->mutex, portMAX_DELAY);
        if (!mutex_is_initialized(&pSPI->mutex)) mutex_init(&pSPI->mutex);
        spi_lock(pSPI);

        // For the IRQ notification:
        sem_init(&pSPI->sem, 0, 1);

        /* Configure component */
        // Enable SPI at 100 kHz and connect to GPIOs
        spi_init(pSPI->hw_inst, 100 * 1000);
        spi_set_format(pSPI->hw_inst, 8, SPI_CPOL_0, SPI_CPHA_0, SPI_MSB_FIRST);
        // LOCAL CHANGE RP2350-GBC: seed the rate sd_spi_acquire() re-claims, so
        // any transaction issued before sd_init()'s go_low/go_high_frequency
        // re-takes what was actually programmed here rather than 0.
        pSPI->claimed_baud = 100 * 1000;

        gpio_set_function(pSPI->miso_gpio, GPIO_FUNC_SPI);
        gpio_set_function(pSPI->mosi_gpio, GPIO_FUNC_SPI);
        gpio_set_function(pSPI->sck_gpio, GPIO_FUNC_SPI);
        // ss_gpio is initialized in sd_init_driver()

        // Slew rate limiting levels for GPIO outputs.
        // enum gpio_slew_rate { GPIO_SLEW_RATE_SLOW = 0, GPIO_SLEW_RATE_FAST = 1 }
        // void gpio_set_slew_rate (uint gpio,enum gpio_slew_rate slew)
        // Default appears to be GPIO_SLEW_RATE_SLOW.

        // Drive strength levels for GPIO outputs.
        // enum gpio_drive_strength { GPIO_DRIVE_STRENGTH_2MA = 0, GPIO_DRIVE_STRENGTH_4MA = 1, GPIO_DRIVE_STRENGTH_8MA = 2,
        // GPIO_DRIVE_STRENGTH_12MA = 3 }
        // enum gpio_drive_strength gpio_get_drive_strength (uint gpio)
        if (pSPI->set_drive_strength) {
            gpio_set_drive_strength(pSPI->mosi_gpio, pSPI->mosi_gpio_drive_strength);
            gpio_set_drive_strength(pSPI->sck_gpio, pSPI->sck_gpio_drive_strength);
            // LOCAL CHANGE RP2350-GBC: default slew is SLOW, too soft at 24MHz
            gpio_set_slew_rate(pSPI->mosi_gpio, GPIO_SLEW_RATE_FAST);
            gpio_set_slew_rate(pSPI->sck_gpio, GPIO_SLEW_RATE_FAST);
        }

        // SD cards' DO MUST be pulled up.
        gpio_pull_up(pSPI->miso_gpio);

        // Grab some unused dma channels
        pSPI->tx_dma = dma_claim_unused_channel(true);
        pSPI->rx_dma = dma_claim_unused_channel(true);

        pSPI->tx_dma_cfg = dma_channel_get_default_config(pSPI->tx_dma);
        pSPI->rx_dma_cfg = dma_channel_get_default_config(pSPI->rx_dma);
        channel_config_set_transfer_data_size(&pSPI->tx_dma_cfg, DMA_SIZE_8);
        channel_config_set_transfer_data_size(&pSPI->rx_dma_cfg, DMA_SIZE_8);

        // We set the outbound DMA to transfer from a memory buffer to the SPI
        // transmit FIFO paced by the SPI TX FIFO DREQ The default is for the
        // read address to increment every element (in this case 1 byte -
        // DMA_SIZE_8) and for the write address to remain unchanged.
        channel_config_set_dreq(&pSPI->tx_dma_cfg, spi_get_index(pSPI->hw_inst)
                                                       ? DREQ_SPI1_TX
                                                       : DREQ_SPI0_TX);
        channel_config_set_write_increment(&pSPI->tx_dma_cfg, false);

        // We set the inbound DMA to transfer from the SPI receive FIFO to a
        // memory buffer paced by the SPI RX FIFO DREQ We coinfigure the read
        // address to remain unchanged for each element, but the write address
        // to increment (so data is written throughout the buffer)
        channel_config_set_dreq(&pSPI->rx_dma_cfg, spi_get_index(pSPI->hw_inst)
                                                       ? DREQ_SPI1_RX
                                                       : DREQ_SPI0_RX);
        channel_config_set_read_increment(&pSPI->rx_dma_cfg, false);

        // LOCAL CHANGE RP2350-GBC: the RX channel MUST be HIGH_PRIORITY.
        // Root cause of the recurring "ror=1" RX FIFO overrun (see the
        // spi_transfer() timeout dump): on RP2350 a low-priority channel is only
        // serviced when NO high-priority channel is requesting, and setup_dpi()
        // marks the scanline feed channels (0..4) high priority. The PL022's RX
        // FIFO is 8 bytes deep, so at 24.3MHz we have just ~2.6us of slack --
        // one scanline burst holding the DMA past that drops a byte outright,
        // and the byte is gone (an overrun is OUR side losing data, never a slow
        // card). That is why SRAM staging (spi_rx_bounce) did NOT fix it: the
        // stall is bus arbitration, not the QMI write side, so a read into SRAM
        // overruns exactly the same. Long multi-block CMD18 streams (e.g. the
        // 63-block wallpaper cache read) are the most exposed.
        // Cost to video is negligible: this moves ONE BYTE per SPI frame out of
        // an APB register into SRAM (~3M slots/s, only while a read is in
        // flight), versus the long PSRAM/QMI reads the white-line fix was
        // actually written to beat -- equal priority just round-robins.
        // TX is deliberately left LOW: a TX-side stall is self-limiting (the
        // PL022 simply stops clocking SCK, so the RX FIFO cannot overrun), so
        // promoting it would add bus load for no benefit.
        channel_config_set_high_priority(&pSPI->rx_dma_cfg, true);

        /* Theory: we only need an interrupt on rx complete,
        since if rx is complete, tx must also be complete. */

        // Configure the processor to run dma_handler() when DMA IRQ 0/1 is
        // asserted:
        int irq = irqChannel1 ? DMA_IRQ_1 : DMA_IRQ_0;
        irq_handler_t existing_exclusive = irq_get_exclusive_handler(irq);
        pSPI->dma_use_irq = true;

        if (irqShared) {
            if (existing_exclusive && existing_exclusive != pSPI->dma_isr) {
                DBG_PRINTF("SPI DMA: IRQ%d has exclusive handler, using polling wait\n",
                           irqChannel1 ? 1 : 0);
                pSPI->dma_use_irq = false;
            } else if (!(existing_exclusive == pSPI->dma_isr)) {
                irq_add_shared_handler(
                    irq, pSPI->dma_isr,
                    PICO_SHARED_IRQ_HANDLER_DEFAULT_ORDER_PRIORITY);
            }
        } else {
            if (irq_has_shared_handler(irq) ||
                (existing_exclusive && existing_exclusive != pSPI->dma_isr)) {
                DBG_PRINTF("SPI DMA: IRQ%d busy, using polling wait\n",
                           irqChannel1 ? 1 : 0);
                pSPI->dma_use_irq = false;
            } else if (!(existing_exclusive == pSPI->dma_isr)) {
                irq_set_exclusive_handler(irq, pSPI->dma_isr);
            }
        }

        if (pSPI->dma_use_irq) {
            // Tell DMA to raise IRQ line 0/1 when RX channel finishes a block.
            if (irqChannel1) {
                dma_channel_set_irq1_enabled(pSPI->rx_dma, true);
            } else {
                dma_channel_set_irq0_enabled(pSPI->rx_dma, true);
            }
            irq_set_enabled(irq, true);
        }
        LED_INIT();
        pSPI->initialized = true;
        spi_unlock(pSPI);
    }
    mutex_exit(&my_spi_init_mutex);
    return true;
}

/* [] END OF FILE */

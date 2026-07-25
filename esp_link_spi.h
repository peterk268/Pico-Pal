/*
 * esp_link_spi.h - RP2350 (master) side of the high-speed ESP32 SPI link.
 *
 * The SECOND link to the ESP32 co-processor, alongside the low-speed UART
 * control channel (esp_link.h). This is the bulk data pipe -- audio out to
 * Bluetooth, IR blobs, cart dumps -- at ~10 MHz over the SHARED SPI0 bus
 * (SD + LCD + ESP all live on spi0; CS is IOX_ESP_nCS over the I2C expander).
 *
 * Shell scope (step 1 of the SPI bring-up): claim the bus, run a framed
 * loopback ECHO against the ESP slave, verify the round-trip. Streaming APIs
 * (audio, etc.) build on esp_link_spi_xfer() later.
 *
 * BUS SHARING: spi0 is shared. Every ESP transaction reconfigures spi0's
 * baud/format and toggles IOX_ESP_nCS, exactly like the SD driver does per-op.
 * No bus mutex is needed: SD, LCD commands and ESP transactions all run on
 * core0 (core1 only drives the parallel DPI bus), so they serialize naturally --
 * an SD-read and the following ESP audio send never overlap on the wire. See
 * docs/esp-spi-link.md "Bus arbitration".
 */

#ifndef ESP_LINK_SPI_H
#define ESP_LINK_SPI_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "esp_link_spi_proto.h"

#ifdef __cplusplus
extern "C" {
#endif

/* One-time master-side setup. spi0 itself is already inited by the SD driver;
 * this just records config and makes sure IOX_ESP_nCS idles high (deasserted).
 * Safe to call after the ESP is powered/enabled (esp_link_init()). */
void esp_link_spi_init(void);

/* Full-duplex fixed-length transaction: assert CS, clock exactly
 * ESP_SPI_XFER_LEN bytes (tx out / rx in), deassert CS. Either buffer may be
 * NULL (NULL tx clocks zeros; NULL rx discards). Reconfigures spi0 to the ESP
 * baud/mode for the duration. */
void esp_link_spi_xfer(const uint8_t *tx, uint8_t *rx);

/* Send one framed request, wait the turnaround, then read back one framed
 * response (the two-transaction dance, see esp_link_spi_proto.h). Returns true
 * and fills the caller's response buffer only if the readback frame is valid
 * (good sync + CRC) and its command == expect_resp. `resp` must be at least
 * ESP_SPI_XFER_LEN bytes; on success *resp_len is the response payload length. */
bool esp_link_spi_request(uint8_t cmd, const uint8_t *payload, uint8_t len,
                          uint8_t expect_resp, uint8_t *resp, uint8_t *resp_len);

/* Guarded loopback ECHO self-test: sends a known pattern, verifies the ESP
 * echoed it back byte-for-byte. Logs PASS/FAIL. Returns true on pass.
 * (Gated by ESP_SPI_BRINGUP_TEST in settings_esp_link.h.) */
bool esp_link_spi_bringup_test(void);

/* Phase 2/3: stream one burst of PCM to the ESP's BT audio ring over the fat
 * pipe. Holds CS low for each transaction (amortising the slow I2C CS cost) and
 * clocks back-to-back AUDIO chunks. Reads the ring's free-space off MISO and
 * stops early if it's nearly full (intentional drop = slow-drift/overflow guard).
 * Returns the number of frames actually sent. Programmed-I/O (no DMA), so it adds
 * no bus read-master vs. the scanline DMA.
 *
 * `gain_q8` is a Q8 amplitude scale (256 == unity, 0 == silence) applied on the
 * RP side: over BT the DAC that normally handles volume is powered off, so the
 * volume pot is folded into the PCM here instead.
 *
 *   esp_link_spi_audio_stream     - int16 stereo, interleaved L,R  (GBC).
 *   esp_link_spi_audio_stream_s32 - int32 (int16<<16), `channels`-packed; mono
 *                                   (channels==1) is duplicated to L,R  (Music). */
size_t esp_link_spi_audio_stream(const int16_t *pcm, size_t nframes,
                                 uint16_t gain_q8);
size_t esp_link_spi_audio_stream_s32(const int32_t *pcm, size_t nframes,
                                     uint8_t channels, uint16_t gain_q8);

/* Mono downmix for the streams above: both output channels get (L+R)/2. The DAC
 * normally does this in hardware (reg 0x3F data path), but it's powered off
 * while BT owns the audio, so the same choice is folded in here instead. Set by
 * audio.h's set_mono_mix(). */
void esp_link_spi_audio_set_mono(bool mono);

#ifdef __cplusplus
}
#endif

#endif /* ESP_LINK_SPI_H */

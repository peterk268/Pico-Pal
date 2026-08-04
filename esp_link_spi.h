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
 *   esp_link_spi_audio_stream     - int16 stereo, interleaved L,R.
 *   esp_link_spi_audio_stream_s32 - int32 (int16<<16), `channels`-packed; mono
 *                                   (channels==1) is duplicated to L,R.
 *
 * FIRE-AND-FORGET: these push the whole buffer and hand back no ring level and no
 * BT state, so the caller learns neither how far ahead it is running nor that the
 * link dropped. Both apps outgrew them -- use the demand-chunk pair below for
 * anything that streams continuously. Kept for one-shot / diagnostic sends. */
size_t esp_link_spi_audio_stream(const int16_t *pcm, size_t nframes,
                                 uint16_t gain_q8);
size_t esp_link_spi_audio_stream_s32(const int32_t *pcm, size_t nframes,
                                     uint8_t channels, uint16_t gain_q8);

/* Mono downmix for the streams above: both output channels get (L+R)/2. The DAC
 * normally does this in hardware (reg 0x3F data path), but it's powered off
 * while BT owns the audio, so the same choice is folded in here instead. Set by
 * audio.h's apply_channel_mode(). */
void esp_link_spi_audio_set_mono(bool mono);

/* Demand refill: send ONE small chunk (proven blocking path) so the caller's loop
 * stays responsive, reading ring-free + BT state back off MISO to pace itself (no
 * RP-side timer) and to spot disconnects. nframes==0 = header-only peek, which
 * still refreshes free/state -- use it to keep watching the link while there is
 * nothing to send. *free_out/*state_out are 0xFFFF/0xFF if the ESP presented no
 * valid status this call.
 *
 *   _s32 - Music: int32 (int16<<16), `channels`-packed source.
 *   _s16 - GBC:   int16 stereo interleaved source. */
size_t esp_link_spi_audio_send_chunk_s32(const int32_t *pcm, size_t nframes,
                                         uint8_t channels, uint16_t gain_q8,
                                         uint16_t *free_out, uint8_t *state_out);
size_t esp_link_spi_audio_send_chunk_s16(const int16_t *pcm, size_t nframes,
                                         uint16_t gain_q8,
                                         uint16_t *free_out, uint8_t *state_out);

/* Frames per refill chunk. Deliberately == ESP_SPI_AUDIO_MAX_FRAMES so ONE chunk
 * is exactly ONE CS burst (~3.3 ms at 10 MHz, well under a 16.7 ms UI frame):
 * the tee then never splits a chunk, so "how much did the ESP take" is answered
 * by a single MISO status and the flow control below stays exact. */
#ifndef ESP_SPI_AUDIO_CHUNK_FRAMES
#define ESP_SPI_AUDIO_CHUNK_FRAMES ESP_SPI_AUDIO_MAX_FRAMES
#endif

/* Ring capacity on the ESP -- mirrors BT_RING_FRAMES in esp_link_bt.c so the RP
 * can reason about ring FILL (audio in hand) and not just free space. Keep in
 * sync; it is only ever used for the priority decisions below. */
#ifndef ESP_SPI_AUDIO_RING_FRAMES
#define ESP_SPI_AUDIO_RING_FRAMES 12288u        /* ~278 ms at 44.1k */
#endif

/* Ring-fill watermarks for the "audio beats UI" guard -- the job the I2S DMA
 * deadline did for the DAC path. HYSTERESIS, deliberately: a single threshold
 * chattered on its own boundary (ring fill sat pinned right at it, gating often
 * enough to stutter the UI but never long enough to actually recover). So the
 * guard engages below URGENT and stays engaged until fill is all the way back up
 * to RESUME -- one urgent episode does a FULL recovery instead of oscillating.
 *
 * URGENT is one buffer's worth: dropping below that means the producer (decode +
 * rotate) is losing to the UI. RESUME is ~75% of the ring, so we come out of an
 * episode with real margin. Raising RESUME buys robustness at the cost of audio
 * latency after pause/skip (buffered audio still plays out), so it's the knob to
 * turn if scrolling still drops. */
#ifndef ESP_SPI_AUDIO_URGENT_FRAMES
#define ESP_SPI_AUDIO_URGENT_FRAMES 6144u       /* ~139 ms at 44.1k: engage */
#endif
#ifndef ESP_SPI_AUDIO_RESUME_FRAMES
#define ESP_SPI_AUDIO_RESUME_FRAMES 9216u       /* ~209 ms at 44.1k: release */
#endif

/* ---- GBC-over-BT pacing (gb_bt_audio_push() in audio.h) -------------------
 * Music decodes ahead and refills on demand, so it only needs a watermark. The
 * emulator instead produces exactly one buffer per emulated frame, so the ring
 * level is the ONLY thing that can tell the loop how fast to run: we hold the
 * fill at this target and sleep off the excess. That makes the ESP's A2DP drain
 * the metronome (same role the I2S DREQ plays for the DAC).
 *
 * TARGET_FILL is the audio latency you accept in exchange for jitter margin --
 * it is the depth of buffered game audio, on top of whatever the sink's own
 * jitter buffer adds. Too low and one slow frame (SD save, LCD work) underruns
 * the ring into a silence pad; too high and sound lags the picture. ~139 ms
 * matches the music path's URGENT band, and is well under the ~278 ms the ring
 * sat at when the old fixed-period metronome stuffed it full. */
#ifndef ESP_SPI_AUDIO_GB_TARGET_FILL
#define ESP_SPI_AUDIO_GB_TARGET_FILL 6144u      /* ~139 ms at 44.1k */
#endif

/* Hard ceiling on the pacing sleep for ONE frame. A stale/glitched ring reading
 * must never be able to stall the emulator (frozen picture + dead buttons), so
 * the wait is clamped to ~2 frame periods; if we really are that far ahead the
 * next frame's measurement just asks for the wait again. */
#ifndef ESP_SPI_AUDIO_GB_MAX_WAIT_US
#define ESP_SPI_AUDIO_GB_MAX_WAIT_US 34000u     /* ~2 GB frames */
#endif

/* While BT streams, the ESP reports its state on MISO with every audio
 * transaction -- that is how a disconnect is caught. When the game stops pushing
 * audio (battery-save mode, a paused/menu frame) nothing reads MISO, so poke a
 * header-only peek at least this often to keep watching the link. */
#ifndef ESP_SPI_AUDIO_GB_PEEK_GAP_US
#define ESP_SPI_AUDIO_GB_PEEK_GAP_US 300000u    /* 300 ms */
#endif

/* Even while the guard is engaged, force a controls pass at least this often so
 * buttons stay alive: a decoder that simply cannot keep up must not be able to
 * lock the UI out indefinitely. Bounds worst-case input latency while still
 * cutting the vast majority of UI work during an episode. */
#ifndef ESP_SPI_AUDIO_GATE_MAX_UI_GAP_US
#define ESP_SPI_AUDIO_GATE_MAX_UI_GAP_US 200000u
#endif

/* Chunks a single refill pass may send while the ring is urgent. One chunk per
 * pass keeps each blocking burst ~3.3 ms so the UI stays smooth, but it also caps
 * delivery at CHUNK * passes/sec -- and a UI-bound loop (LVGL redraw + SD) can
 * fall to ~28 passes/sec, i.e. ~28k frames/s against the 44.1k we owe, which
 * starves the ring. When we're behind, audio wins and we keep sending within the
 * pass. 8 chunks is ~185 ms of audio for ~26 ms of blocking SPI, worst case. */
#ifndef ESP_SPI_AUDIO_MAX_CHUNKS_PER_PASS
#define ESP_SPI_AUDIO_MAX_CHUNKS_PER_PASS 8u
#endif

/* ---------------------------------------------------------------------------
 * How audio-over-BT is paced (and why there is no RP-side timer)
 *
 * Applies to BOTH apps: Music (mp3.h) and the emulator (gb_bt_audio_push() in
 * audio.h). GBC used to be the exception -- it blind-sent every frame and ran the
 * loop off a fixed-period RP timer -- which is exactly the drift this note exists
 * to rule out; it now paces off the same reported ring level.
 *
 * The metronome lives on the ESP and always did: Bluedroid's A2DP source runs a
 * media task every BTC_MEDIA_TIME_TICK_MS (30 ms) which works out from its OWN
 * microsecond clock how much real time has elapsed, converts that to a byte count
 * at the stream rate (carrying the remainder, so it cannot drift), and pulls
 * exactly that much PCM out of the ESP's 12288-frame ring via our data callback.
 * That is precisely the role the I2S DREQ played for the DAC -- a real consumer
 * draining at real rate. A2DP is not isochronous and the sink has its own jitter
 * buffer, so nothing downstream asks us to hit a deadline; the only failure modes
 * are ring underrun (silence) and ring overrun (dropped audio).
 *
 * So the RP generates NO audio timing. It keeps the ring topped up and is paced
 * by the free-space the ESP reports on MISO with every AUDIO transaction -- the
 * same shape as i2s_dma_write_direct_non_blocking() returning false when the DMA
 * is busy. That one number carries both the real-time drain AND link congestion
 * (a backed-up TxAaQ makes the media task pull fewer frames per tick).
 *
 * Three rules this imposes on callers:
 *   1. NEVER send more frames than the last reported free space. The ESP silently
 *      DROPS the tail it cannot fit (esp_link_bt_audio_push) -- an over-long chunk
 *      is lost audio that nothing reports.
 *   2. Advance your read cursor by the RETURN VALUE, never by what you offered.
 *   3. The number is ONE TRANSACTION OLD -- the slave prepares it after servicing
 *      a transaction and we clock it out on the next. Music sends its chunks
 *      back-to-back, so nothing drains in between and simply discounting what it
 *      just sent is enough. A caller whose transactions are far apart (the
 *      emulator: one per frame) must also add back the drain across that gap, or
 *      every correction lands a frame late -- a unit-delay feedback loop at gain
 *      1, which rings instead of settling.
 *
 * Also note what the ring level does NOT tell you: it is free SPACE, so it says
 * how much you may send, not how much latency you are carrying. Sending whenever
 * there is room walks the fill up to the brim (~278 ms of audio behind the
 * picture, at the edge where overflow starts dropping tails). A caller that cares
 * about latency picks a target fill and paces to hold it there.
 *
 * The doorbell is only ever a hint that it is worth looking sooner. It must never
 * be required: esp_link_event_signal() TOGGLES the shared event line and
 * esp_event_poll() edge-detects it, so any EVEN number of doorbells between two
 * polls cancels out and is lost -- routine now that the ESP rings one per ~23 ms
 * of drain while a decode-bound music loop can go ~68 ms between polls.
 * ------------------------------------------------------------------------- */

#ifdef __cplusplus
}
#endif

#endif /* ESP_LINK_SPI_H */

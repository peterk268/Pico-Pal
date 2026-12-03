#include "i2s.h"
#include "pico/platform.h"  // __not_in_flash_func
#include <stdio.h>          // printf (i2s_debug_print_clocks)

// ---------------------------------------------------------------------------
// 32-bit-audio feed tuning (gated behind USE_I2S_32BIT).
//
// Under 32-bit audio the PCM buffers live in PSRAM. RP2350 flash (XIP) and
// PSRAM share ONE QMI/QSPI bus, so the realtime feed writers are placed in SRAM
// (I2S_FEED_SECTION) and copy with word loops (not the flash-resident libc
// memcpy/memset) so the only QMI traffic during a feed is the PSRAM data
// itself. (The actual crackle fix is the zero-copy *_direct path below, which
// skips the copy entirely; this placement is kept as cheap insurance.)
//
// Under 16-bit the PCM buffers are SRAM and there is no QMI involvement, so we
// leave the original behaviour untouched: writers in flash, libc memcpy/memset.
// ---------------------------------------------------------------------------
#if USE_I2S_32BIT
#define I2S_FEED_SECTION(name) __no_inline_not_in_flash_func(name)
static inline void i2s_copy_words(uint32_t *dst, const uint32_t *src, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) dst[i] = src[i];
}
static inline void i2s_zero_words(uint32_t *dst, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) dst[i] = 0u;
}
#define I2S_COPY(dst, src, words) i2s_copy_words((uint32_t *)(dst), (const uint32_t *)(src), (words))
#define I2S_ZERO(dst, words)      i2s_zero_words((uint32_t *)(dst), (words))
#else
#define I2S_FEED_SECTION(name) name
#define I2S_COPY(dst, src, words) memcpy((dst), (src), (words) * sizeof(uint32_t))
#define I2S_ZERO(dst, words)      memset((dst), 0, (words) * sizeof(uint32_t))
#endif

// ---------------------------------------------------------------------------
// Silence source.
//
// Normally silence zeroes and streams the malloc'd dma_buf (used by the gameplay
// APU + alarm copy-path feeders in every mode, and by 16-bit music).
//
// 32-bit MUSIC releases dma_buf via i2s_release_dma_buf() to reclaim ~48KB SRAM
// for the PCM double-buffer (music feeds directly from those PCM buffers, never
// via dma_buf). Once released, dma_buf points at the static i2s_silence_word and
// silence streams that SINGLE word with read-increment DISABLED (the DMA re-reads
// one address dma_trans_count times). Because that clears INCR_READ, every direct
// DATA feed re-asserts it (see i2s_dma_set_incr_read). The branch is at runtime on
// dma_buf, so game/alarm (real dma_buf) and music (released) coexist correctly.
// ---------------------------------------------------------------------------
#if USE_I2S_32BIT
static uint32_t i2s_silence_word = 0;

static inline void i2s_dma_set_incr_read(i2s_config_t *cfg, bool incr) {
    if (incr)
        hw_set_bits(&dma_hw->ch[cfg->dma_channel].al1_ctrl, DMA_CH0_CTRL_TRIG_INCR_READ_BITS);
    else
        hw_clear_bits(&dma_hw->ch[cfg->dma_channel].al1_ctrl, DMA_CH0_CTRL_TRIG_INCR_READ_BITS);
}
#define I2S_START_SILENCE(cfg) do {                                              \
    if ((cfg)->dma_buf == &i2s_silence_word) {                                  \
        /* music released dma_buf: 1 zero word, no read-increment */            \
        i2s_dma_set_incr_read((cfg), false);                                    \
        dma_channel_transfer_from_buffer_now((cfg)->dma_channel,                \
                                             &i2s_silence_word,                 \
                                             (cfg)->dma_trans_count);           \
    } else {                                                                    \
        I2S_ZERO((cfg)->dma_buf, (cfg)->dma_trans_count);                       \
        dma_channel_transfer_from_buffer_now((cfg)->dma_channel,                \
                                             (cfg)->dma_buf,                     \
                                             (cfg)->dma_trans_count);           \
    }                                                                           \
} while (0)
#else
#define I2S_START_SILENCE(cfg) do {                                              \
    I2S_ZERO((cfg)->dma_buf, (cfg)->dma_trans_count);                           \
    dma_channel_transfer_from_buffer_now((cfg)->dma_channel,                    \
                                         (cfg)->dma_buf,                        \
                                         (cfg)->dma_trans_count);               \
} while (0)
#endif

// I2S
#define I2S_PIO              pio1
#define I2S_PIO_GPIO         GPIO_FUNC_PIO1

#define GPIO_I2S_MCLK        20
#define GPIO_I2S_BCLK        21
#define GPIO_I2S_LRCLK       22
#define GPIO_I2S_DIN         23

// I2S_SM_CYCLES_PER_FRAME is defined in i2s.h based on USE_I2S_32BIT (64 for 16-bit, 128 for 32-bit)
#define MCLK_SM_CYCLES_PER_CLOCK 2u
// NEED INTEGER LOCKED CLOCKS OR ELSE HELLA JITTER WILL COME FROM FRACTIONAL DIV
// Fractional DIV - "It acts as a sigma-delta modulator, switching between two integer divisors to achieve a desired, non-integer average frequency"
// Won't be super accurate but it is best to not have the jitter and get artefacts in audio. Integer-locked clocks will at least be stable, even if they are not the exact target frequency.
//
// Integer-locked accuracy. mclk_mult comes from DAC_MCLK_FS_RATIO: 384 with full DSP audio
// (PRB 25 / ENABLE_DRC — the shipping config), 256 only with VANILLA_AUDIO. The MCLK SM runs
// 2×mclk_mult×Fs, so with 384×Fs it needs 33.8688MHz (44.1k) / 36.864MHz (48k).
// (sys_clock must stay an integer multiple of DPI_PCLK=20MHz):
//
//   MCLK=384×Fs | 44.1kHz div | 44.1k error | 48kHz div | 48k error
//   300 MHz     |      9      |   -1.58%    |     8     |   +1.73%   <- 48k per-track clock
//   320 MHz     |      9      |   +4.98%    |     9     |   -3.55%   (48k HW-confirmed 2026-07-10)
//   340 MHz     |     10      |   +0.39%    |     9     |   +2.48%   <- normal clock, 44.1k
//   360 MHz     |     11      |   -3.37%    |    10     |   -2.34%
//   400 MHz     |     12      |   -1.58%    |    11     |   -1.36%
//
//   (Historical MCLK=256×Fs numbers: 340MHz → 44.1k +0.39% div 15 / 48k -1.18% div 14;
//    320MHz → 48k +0.16% div 13. Only valid for VANILLA_AUDIO.)
//
// 340MHz is used normally (17x20MHz, DPI-compatible); the music app per-track switches to
// 300MHz for 48kHz content (switch_to_48khz_clock): +0.39% @44.1k / +1.73% @48k is the best
// this integer-locked scheme can do at practical clocks with the 384×Fs MCLK.
//
// NOTE: integer-locking MUST round to nearest integer, not floor. See integer-locked code path.
//
// FRACTIONAL EXPERIMENT: setting this to 0 (via CMakeLists compile definition) uses the Q8
// fractional divider instead: at 340MHz that lands ±0.005% at BOTH 44.1k and 48k — true perfect
// pitch, no per-track clock switch needed (ALLOW_48KHz_PERFECT_PITCH gates itself off in global.h).
// The open question is whether the sigma-delta divider jitter (±1 sys cycle, ~3ns, on every MCLK
// edge feeding the DAC's NDAC/MDAC modulator clocks) audibly raises the noise floor — listen for
// hiss/idle tones. If it does, the TLV320DAC3101's PLL (MCLK→PLL, P=1 R=1 J=5 → CODEC_CLKIN=1920Fs,
// NDAC=5 MDAC=3 DOSR=128, keeps RC12 for PRB 25) could be added as a jitter filter.
#ifndef I2S_INTEGER_LOCKED_CLOCKS
#define I2S_INTEGER_LOCKED_CLOCKS 1
#endif

static inline uint32_t i2s_get_divider_x256_for_hz(uint32_t target_sm_hz) {
    if (target_sm_hz == 0) return 256u;

    uint32_t system_clock_hz = clock_get_hz(clk_sys);

    // PIO divider is INT.FRAC with 8 fractional bits.
    uint64_t divider_x256 = (((uint64_t)system_clock_hz) << 8) + (target_sm_hz / 2u);
    divider_x256 /= target_sm_hz;
    if (divider_x256 < 256u) divider_x256 = 256u; // minimum divider = 1.0
    if (divider_x256 > 0xFFFFFFu) divider_x256 = 0xFFFFFFu; // maximum divider = 65535.996

    return (uint32_t)divider_x256;
}

static inline void i2s_set_sm_divider_x256(PIO pio, uint sm, uint32_t divider_x256) {
    pio_sm_set_clkdiv_int_frac(pio, sm,
                               (uint16_t)(divider_x256 >> 8),
                               (uint8_t)(divider_x256 & 0xFFu));
}

static inline void i2s_configure_clocks(i2s_config_t *i2s_config, uint32_t sample_freq) {
    if (i2s_config->mclk_enabled && i2s_config->mclk_mult != 0) {
        uint32_t mclk_sm_hz = i2s_config->mclk_mult * sample_freq * MCLK_SM_CYCLES_PER_CLOCK;

#if I2S_INTEGER_LOCKED_CLOCKS
        // Compute integer divisor directly with round-to-nearest, then shift to Q8 format.
        // This avoids the root cause: i2s_get_divider_x256_for_hz() returns a rounded Q8 value,
        // but masking with & 0xFFFF00 then truncates (floors) the fraction — undoing the rounding
        // when frac >= 0.5. Computing the integer divisor in one step avoids that entirely.
        uint32_t sys_hz = clock_get_hz(clk_sys);
        uint32_t int_div = (sys_hz + mclk_sm_hz / 2u) / mclk_sm_hz; // round(sys_hz / mclk_sm_hz)
        if (int_div < 1u) int_div = 1u;
        if (int_div > 0xFFFFu) int_div = 0xFFFFu;
        uint32_t mclk_div_x256 = int_div << 8;
#else
        uint32_t mclk_div_x256 = i2s_get_divider_x256_for_hz(mclk_sm_hz);
#endif
        i2s_set_sm_divider_x256(i2s_config->pio, i2s_config->sm_mclk, mclk_div_x256);

        // Keep BCLK/LRCLK divider ratio locked to MCLK divider to avoid relative drift.
        uint64_t i2s_div_x256 = (uint64_t)mclk_div_x256 * i2s_config->mclk_mult * MCLK_SM_CYCLES_PER_CLOCK;
        i2s_div_x256 = (i2s_div_x256 + (I2S_SM_CYCLES_PER_FRAME / 2u)) / I2S_SM_CYCLES_PER_FRAME;
        if (i2s_div_x256 < 256u) i2s_div_x256 = 256u;
        if (i2s_div_x256 > 0xFFFFFFu) i2s_div_x256 = 0xFFFFFFu;
        i2s_set_sm_divider_x256(i2s_config->pio, i2s_config->sm, (uint32_t)i2s_div_x256);
    } else {
        uint32_t i2s_sm_hz = sample_freq * I2S_SM_CYCLES_PER_FRAME;
        i2s_set_sm_divider_x256(i2s_config->pio, i2s_config->sm, i2s_get_divider_x256_for_hz(i2s_sm_hz));
    }
}

// #warning "lr needs to be righ tafter btclk"
/**
 * return the default i2s context used to store information about the setup
 */
i2s_config_t i2s_get_default_config(void) {
    i2s_config_t i2s_config = {
		.sample_freq = 44100, 
		.channel_count = 2,
		.data_pin = GPIO_I2S_DIN, 
		.clock_pin_base = GPIO_I2S_BCLK,
        .mclk_pin = GPIO_I2S_MCLK,
		.pio = I2S_PIO,
		.sm = 0,
        .sm_mclk = 1,
        .dma_channel = 0,
        .dma_buf = NULL,
        .dma_trans_count = 0,
        .volume = 0,
        .mclk_enabled = true, // MCLK generation is enabled by default
        .mclk_mult = 256 // Default MCLK multiplier
	};

    return i2s_config;
}

/**
 * Initialize the I2S driver. Must be called before calling i2s_write or i2s_dma_write
 * i2s_config: I2S context obtained by i2s_get_default_config()
 */
void i2s_init(i2s_config_t *i2s_config) {
    gpio_set_function(i2s_config->data_pin, I2S_PIO_GPIO);
    gpio_set_function(i2s_config->clock_pin_base, I2S_PIO_GPIO);
    gpio_set_function(i2s_config->clock_pin_base+1, I2S_PIO_GPIO);
    
    i2s_config->sm = pio_claim_unused_sm(i2s_config->pio, true);

    if(i2s_config->mclk_enabled) {
        gpio_set_function(i2s_config->mclk_pin, I2S_PIO_GPIO);
        i2s_config->sm_mclk = pio_claim_unused_sm(i2s_config->pio, true);
        uint offset_mclk = pio_add_program(i2s_config->pio, &pio_i2s_mclk_program);
        pio_i2s_MCLK_program_init(i2s_config->pio, i2s_config->sm_mclk, offset_mclk, i2s_config->mclk_pin);
    }

    
#if USE_I2S_32BIT
    uint offset = pio_add_program(i2s_config->pio, &audio_i2s_32_program);
    audio_i2s_32_program_init(i2s_config->pio, i2s_config->sm, offset, i2s_config->data_pin, i2s_config->clock_pin_base);
#else
    uint offset = pio_add_program(i2s_config->pio, &audio_i2s_program);
    audio_i2s_program_init(i2s_config->pio, i2s_config->sm, offset, i2s_config->data_pin, i2s_config->clock_pin_base);
#endif
    
    i2s_configure_clocks(i2s_config, i2s_config->sample_freq);

    pio_sm_set_enabled(i2s_config->pio, i2s_config->sm, false);

    /* Allocate memory for the DMA buffer. Needed by the copy-path feeders
     * (gameplay APU + alarm, i2s_dma_write*) in every mode. The MUSIC app, which
     * feeds directly from its PCM buffers (i2s_dma_write_direct*), releases this
     * ~48KB later via i2s_release_dma_buf() to reclaim the SRAM. */
    i2s_config->dma_buf=malloc(i2s_config->dma_trans_count*sizeof(uint32_t));

    /* Direct Memory Access setup */
    i2s_config->dma_channel = dma_claim_unused_channel(true);
    
    dma_channel_config dma_config = dma_channel_get_default_config(i2s_config->dma_channel);
    channel_config_set_read_increment(&dma_config, true);
    channel_config_set_write_increment(&dma_config, false);
    channel_config_set_dreq(&dma_config, pio_get_dreq(i2s_config->pio, i2s_config->sm, true));
    channel_config_set_transfer_data_size(&dma_config, DMA_SIZE_32);
    // Keep the audio feed at LOW bus priority: under USE_I2S_32BIT it reads
    // directly from PSRAM (QMI) and must lose arbitration ties to the latency-
    // critical scanline DMA (set HIGH_PRIORITY in setup_dpi) so a slow PSRAM read
    // can't stall the video FIFO -> white scanline. DREQ-paced audio has ~45us of
    // FIFO slack per word, so losing ties never underruns the I2S FIFO. (Default
    // is already low; set explicitly to document the dependency.)
    channel_config_set_high_priority(&dma_config, false);
    dma_channel_configure(i2s_config->dma_channel,
                          &dma_config,
                          &(i2s_config->pio->txf[i2s_config->sm]),    // Destination pointer
                          i2s_config->dma_buf,                        // Source pointer
                          i2s_config->dma_trans_count,                // Number of 32 bits words to transfer
                          false                                       // Start immediately
    );

    if (i2s_config->mclk_enabled && i2s_config->mclk_mult != 0) {
        uint32_t sm_mask = (1u << i2s_config->sm) | (1u << i2s_config->sm_mclk);
        pio_enable_sm_mask_in_sync(i2s_config->pio, sm_mask);
    } else {
        pio_sm_set_enabled(i2s_config->pio, i2s_config->sm, true);
    }
}

void i2s_resize_dma(i2s_config_t *i2s_config, uint32_t dma_trans_count) {
    if (!i2s_config || dma_trans_count == 0) return;
#if USE_I2S_32BIT
    // If music already released dma_buf (points at the static zero word), don't
    // free/realloc it — just track the new length; the source addr is per-transfer.
    if (i2s_config->dma_buf == &i2s_silence_word) {
        i2s_config->dma_trans_count = dma_trans_count;
        dma_channel_set_trans_count(i2s_config->dma_channel, dma_trans_count, false);
        return;
    }
#endif
    if (i2s_config->dma_buf && i2s_config->dma_trans_count == dma_trans_count) return;

    if (i2s_config->dma_buf) free(i2s_config->dma_buf);
    i2s_config->dma_trans_count = dma_trans_count;
    i2s_config->dma_buf = malloc(dma_trans_count * sizeof(uint32_t));
    if (!i2s_config->dma_buf) return;
    memset(i2s_config->dma_buf, 0, dma_trans_count * sizeof(uint32_t));

    dma_channel_set_read_addr(i2s_config->dma_channel, i2s_config->dma_buf, false);
    dma_channel_set_trans_count(i2s_config->dma_channel, dma_trans_count, false);
}

/**
 * Write samples to I2S directly and wait for completion (blocking)
 * i2s_config: I2S context obtained by i2s_get_default_config()
 *     sample: pointer to an array of len x 32 bits samples
 *             Each 32 bits sample contains 2x16 bits samples, 
 *             one for the left channel and one for the right channel
 *        len: length of sample in 32 bits words
 */
void i2s_write(const i2s_config_t *i2s_config, const i2s_sample_t *samples, const size_t len) {
    for(size_t i=0;i<len;i++) {
            pio_sm_put_blocking(i2s_config->pio, i2s_config->sm, (uint32_t)samples[i]);
    }
}

/**
 * Write samples to DMA buffer and initiate DMA transfer (non blocking)
 * i2s_config: I2S context obtained by i2s_get_default_config()
 *     sample: pointer to an array of dma_trans_count x 32 bits samples
 */
void I2S_FEED_SECTION(i2s_dma_write)(i2s_config_t *i2s_config, const i2s_sample_t *samples) {
    if (!i2s_config || !samples || !i2s_config->dma_buf) return;

    // Wait for previous DMA transfer to finish
    dma_channel_wait_for_finish_blocking(i2s_config->dma_channel);

    I2S_COPY(i2s_config->dma_buf, samples, i2s_config->dma_trans_count);
    dma_channel_transfer_from_buffer_now(i2s_config->dma_channel,
                                        i2s_config->dma_buf,
                                        i2s_config->dma_trans_count);
}

/**
 * Write silence (zeros) to DMA buffer and initiate DMA transfer (blocking).
 * Avoids needing a separate silence buffer allocation.
 */
void I2S_FEED_SECTION(i2s_dma_write_silence)(i2s_config_t *i2s_config) {
    if (!i2s_config || !i2s_config->dma_buf) return;
    dma_channel_wait_for_finish_blocking(i2s_config->dma_channel);
    I2S_START_SILENCE(i2s_config);
}

/**
 * Non-blocking silence write. Returns true if DMA accepted, false if still busy.
 */
bool I2S_FEED_SECTION(i2s_dma_write_silence_non_blocking)(i2s_config_t *i2s_config) {
    if (!i2s_config || !i2s_config->dma_buf)
        return true;
    if (dma_channel_is_busy(i2s_config->dma_channel))
        return false;
    I2S_START_SILENCE(i2s_config);
    return true;
}

/**
 * Non-blocking I2S DMA write.
 *
 * Returns:
 *   true  → DMA transfer started (previous transfer finished)
 *   false → DMA is still busy; call again later
 *
 * Notes:
 *   - Does NOT wait for DMA to finish.
 *   - Caller should retry until true is returned.
 *   - `samples` must contain dma_trans_count 32-bit I2S words.
 */
bool I2S_FEED_SECTION(i2s_dma_write_non_blocking)(i2s_config_t *i2s_config, const i2s_sample_t *samples) {
    if (!i2s_config || !samples || !i2s_config->dma_buf)
        return true; // treat invalid state as "ready" to avoid locking

    // If DMA is still transferring the previous buffer, don't block.
    if (dma_channel_is_busy(i2s_config->dma_channel)) {
        return false;
    }

    // DMA is free → copy new data and start next transfer.
    I2S_COPY(i2s_config->dma_buf, samples, i2s_config->dma_trans_count);
    dma_channel_transfer_from_buffer_now(i2s_config->dma_channel,
                                        i2s_config->dma_buf,
                                        i2s_config->dma_trans_count);
    return true;
}

/**
 * ZERO-COPY non-blocking feed. The DMA reads directly from `samples` — which may
 * live in PSRAM — so there is NO per-buffer copy into dma_buf.
 *
 * Why this exists: the copy-based writers above read the whole PCM buffer into
 * the SRAM dma_buf *after* the previous DMA drains, with only the PIO FIFO
 * (~4 frames ≈ 90us) of slack. At 16-bit (24KB, SRAM source) that copy is ~18us
 * and fits. At 32-bit the source is a 49KB PSRAM buffer; the burst read is
 * ~0.9ms — far past the FIFO slack — so the I2S FIFO underruns every buffer =
 * crackle. Pointing the DMA straight at the PSRAM buffer drops the per-buffer
 * cost to a couple register writes (~1us); the DMA then streams PSRAM at only
 * the audio rate (~353KB/s), which the FIFO absorbs with huge margin.
 *
 * CONTRACT: `samples` MUST stay stable until the NEXT accepted feed (the caller's
 * double-buffer guarantees this — DMA reads buf_play while the decoder fills the
 * other buffer). dma_buf is not used here and may be a small silence buffer.
 */
#if USE_I2S_32BIT
bool __no_inline_not_in_flash_func(i2s_dma_write_direct_non_blocking)(i2s_config_t *i2s_config, const i2s_sample_t *samples) {
    if (!i2s_config || !samples)
        return true; // treat invalid state as "ready" to avoid locking
    if (dma_channel_is_busy(i2s_config->dma_channel))
        return false;
    i2s_dma_set_incr_read(i2s_config, true); // silence may have cleared INCR_READ
    dma_channel_transfer_from_buffer_now(i2s_config->dma_channel,
                                        samples,
                                        i2s_config->dma_trans_count);
    return true;
}

/**
 * Blocking zero-copy prime (used once to start playback). Waits for any in-flight
 * transfer, then points the DMA at `samples` directly. See the non-blocking
 * variant above for the rationale.
 */
void __no_inline_not_in_flash_func(i2s_dma_write_direct)(i2s_config_t *i2s_config, const i2s_sample_t *samples) {
    if (!i2s_config || !samples) return;
    dma_channel_wait_for_finish_blocking(i2s_config->dma_channel);
    i2s_dma_set_incr_read(i2s_config, true); // silence may have cleared INCR_READ
    dma_channel_transfer_from_buffer_now(i2s_config->dma_channel,
                                        samples,
                                        i2s_config->dma_trans_count);
}

/**
 * MUSIC-ONLY: release the large SRAM dma_buf and switch the channel to zero-word
 * silence. Music feeds directly from its PCM buffers (i2s_dma_write_direct*) and
 * never uses dma_buf for data, so freeing it reclaims ~48KB SRAM for the PCM
 * double-buffer. Do NOT call this from gameplay/alarm — they feed via the copy
 * path (i2s_dma_write*) and need dma_buf. Idempotent.
 */
void i2s_release_dma_buf(i2s_config_t *i2s_config) {
    if (!i2s_config) return;
    if (i2s_config->dma_buf == &i2s_silence_word) return; // already released
    dma_channel_wait_for_finish_blocking(i2s_config->dma_channel);
    if (i2s_config->dma_buf) free(i2s_config->dma_buf);
    i2s_config->dma_buf = &i2s_silence_word;
    dma_channel_set_read_addr(i2s_config->dma_channel, &i2s_silence_word, false);
}
#endif // USE_I2S_32BIT


/**
 * Adjust the output volume
 * i2s_config: I2S context obtained by i2s_get_default_config()
 *     volume: desired volume between 0 (highest. volume) and 16 (lowest volume)
 */
void i2s_volume(i2s_config_t *i2s_config, float volume) {
    if (volume > 1) volume = 1;
    if (volume < 0) volume = 0;
    i2s_config->volume = volume;
}

void i2s_set_sample_freq(i2s_config_t *i2s_config, uint32_t sample_freq, bool frameskip) {
    if (frameskip) {
        sample_freq *= 2; // Double the sample frequency for faster processing
    }

    i2s_configure_clocks(i2s_config, sample_freq);

    i2s_config->sample_freq = sample_freq;
}

// Stop I2S: abort DMA, disable PIO state machines, clear TX FIFO.
// Call before changing sys clock to prevent BCLK/LRCLK/MCLK glitching.
void i2s_stop(i2s_config_t *i2s_config) {
    dma_channel_abort(i2s_config->dma_channel);
    pio_sm_set_enabled(i2s_config->pio, i2s_config->sm, false);
    if (i2s_config->mclk_enabled)
        pio_sm_set_enabled(i2s_config->pio, i2s_config->sm_mclk, false);
    pio_sm_clear_fifos(i2s_config->pio, i2s_config->sm);
}

// Restart I2S after a clock change. Assumes i2s_set_sample_freq() has already been
// called to update the PIO clock dividers for the new sys clock. Re-enables both SMs
// in sync so MCLK and BCLK/LRCLK start phase-aligned.
//
// UNUSED TODAY (nothing calls i2s_stop/i2s_restart) and NOT frame-safe as written:
// pio_sm_restart() clears the OSR/shift counters but NOT the PC or X, so the SM
// resumes wherever i2s_stop() froze it -- possibly mid-frame in the RIGHT half.
// Under USE_I2S_32BIT (one FIFO word per channel) the next word then lands in the
// wrong slot and L/R stay SWAPPED for the rest of the session. Before using this,
// exec a jmp to the program's entry point (keep the add_program offset from
// i2s_init) after pio_sm_restart(), and feed only whole frames (even word counts).
void i2s_restart(i2s_config_t *i2s_config) {
    pio_sm_clear_fifos(i2s_config->pio, i2s_config->sm);
    pio_sm_restart(i2s_config->pio, i2s_config->sm);
    if (i2s_config->mclk_enabled) {
        pio_sm_clear_fifos(i2s_config->pio, i2s_config->sm_mclk);
        pio_sm_restart(i2s_config->pio, i2s_config->sm_mclk);
        uint32_t sm_mask = (1u << i2s_config->sm) | (1u << i2s_config->sm_mclk);
        pio_enable_sm_mask_in_sync(i2s_config->pio, sm_mask);
    } else {
        pio_sm_set_enabled(i2s_config->pio, i2s_config->sm, true);
    }
}

void i2s_debug_print_clocks(i2s_config_t *i2s_config) {
    uint32_t sys_hz = clock_get_hz(clk_sys);

    // PIO SM CLKDIV register layout: bits 31:16 = INT, bits 15:8 = FRAC (÷256), 7:0 reserved.
    if (i2s_config->mclk_enabled && i2s_config->mclk_mult != 0) {
        uint32_t reg  = i2s_config->pio->sm[i2s_config->sm_mclk].clkdiv;
        uint32_t iprt = (reg >> 16) & 0xFFFFu;
        uint32_t frac = (reg >> 8)  & 0xFFu;
        // Fs = (sys / div) / (mclk_mult * MCLK_SM_CYCLES_PER_CLOCK). The DAC slaves Fs to MCLK,
        // so this achieved-MCLK number IS the played-back pitch.
        double div = (double)iprt + (double)frac / 256.0;
        double fs  = ((double)sys_hz / div) / ((double)i2s_config->mclk_mult * (double)MCLK_SM_CYCLES_PER_CLOCK);
        double err = (fs - (double)i2s_config->sample_freq) / (double)i2s_config->sample_freq * 100.0;
        printf("[I2S] sys=%lu Hz | MCLK div=%lu+%lu/256 (%s) | Fs actual=%.3f Hz target=%lu err=%+.4f%% | mult=%lu\n",
               (unsigned long)sys_hz,
               (unsigned long)iprt, (unsigned long)frac,
               frac ? "FRACTIONAL" : "integer",
               fs, (unsigned long)i2s_config->sample_freq, err,
               (unsigned long)i2s_config->mclk_mult);
    } else {
        uint32_t reg  = i2s_config->pio->sm[i2s_config->sm].clkdiv;
        uint32_t iprt = (reg >> 16) & 0xFFFFu;
        uint32_t frac = (reg >> 8)  & 0xFFu;
        double div = (double)iprt + (double)frac / 256.0;
        double fs  = ((double)sys_hz / div) / (double)I2S_SM_CYCLES_PER_FRAME;
        double err = (fs - (double)i2s_config->sample_freq) / (double)i2s_config->sample_freq * 100.0;
        printf("[I2S] sys=%lu Hz | BCLK div=%lu+%lu/256 (%s, no MCLK) | Fs actual=%.3f Hz target=%lu err=%+.4f%%\n",
               (unsigned long)sys_hz,
               (unsigned long)iprt, (unsigned long)frac,
               frac ? "FRACTIONAL" : "integer",
               fs, (unsigned long)i2s_config->sample_freq, err);
    }
}


// /**
//  * Increases the output volume
//  */
// void i2s_increase_volume(i2s_config_t *i2s_config) {
//     if(i2s_config->volume>0) {
//         i2s_config->volume--;
//     }
// }

// /**
//  * Decreases the output volume
//  */
// void i2s_decrease_volume(i2s_config_t *i2s_config) {
//     if(i2s_config->volume<16) {
//         i2s_config->volume++;
//     }
// }

#pragma once

#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <hardware/pio.h>
#include <hardware/clocks.h>
#include <hardware/dma.h>
// USE_I2S_32BIT is defined in settings.h and propagated as a compile definition
// from CMakeLists.txt so this file (and i2s.c) can see it without pulling in the
// rest of settings.h, which contains function definitions.
#ifndef USE_I2S_32BIT
#error "USE_I2S_32BIT must be set as a compile definition (see CMakeLists.txt)"
#endif

#include "audio_i2s.pio.h"

#if USE_I2S_32BIT
typedef int32_t i2s_sample_t;
#define I2S_SM_CYCLES_PER_FRAME 128u
#define I2S_DMA_WORDS_PER_FRAME 2u
#else
typedef int16_t i2s_sample_t;
#define I2S_SM_CYCLES_PER_FRAME 64u
#define I2S_DMA_WORDS_PER_FRAME 1u
#endif

typedef struct i2s_config
{
    uint32_t sample_freq;
    uint16_t channel_count;
    uint8_t  data_pin;
    uint8_t  clock_pin_base;
    uint mclk_pin;
    PIO	     pio;
    uint8_t  sm;
    uint8_t  sm_mclk;          // added: MCLK SM
    uint8_t  dma_channel;
    uint16_t dma_trans_count;  // count of 32-bit FIFO words per transfer
    uint32_t *dma_buf;
    float volume;
    bool     mclk_enabled;     // added: enable/disable MCLK generation
    uint32_t mclk_mult;        // added: MCLK multiplier (e.g. 256)
} i2s_config_t;


i2s_config_t i2s_get_default_config(void);
void i2s_init(i2s_config_t *i2s_config);
// Resize the DMA buffer/transfer count after init without re-claiming the PIO
// SM or DMA channel. Safe only while no transfer is in flight (e.g. at boot
// before audio starts). Used to switch the buffer to the MP3 size when Music
// is chosen from the launcher (the boot-time size was for GBC).
void i2s_resize_dma(i2s_config_t *i2s_config, uint32_t dma_trans_count);
void i2s_write(const i2s_config_t *i2s_config, const i2s_sample_t *samples, size_t len);
void i2s_dma_write(i2s_config_t *i2s_config, const i2s_sample_t *samples);
bool i2s_dma_write_non_blocking(i2s_config_t *i2s_config, const i2s_sample_t *samples);
#if USE_I2S_32BIT
// Zero-copy feed (32-bit audio only): DMA reads directly from `samples` (PSRAM).
// Caller must keep `samples` stable until the next accepted call (double-buffering).
bool i2s_dma_write_direct_non_blocking(i2s_config_t *i2s_config, const i2s_sample_t *samples);
void i2s_dma_write_direct(i2s_config_t *i2s_config, const i2s_sample_t *samples);
// Music-only: free the ~48KB dma_buf (music feeds direct from PCM buffers) to
// reclaim SRAM. Game/alarm keep dma_buf (copy path). See i2s.c for details.
void i2s_release_dma_buf(i2s_config_t *i2s_config);
#endif
void i2s_dma_write_silence(i2s_config_t *i2s_config);
bool i2s_dma_write_silence_non_blocking(i2s_config_t *i2s_config);
void i2s_volume(i2s_config_t *i2s_config, float volume);
void i2s_increase_volume(i2s_config_t *i2s_config);
void i2s_decrease_volume(i2s_config_t *i2s_config);
void i2s_set_sample_freq(i2s_config_t *i2s_config, uint32_t sample_freq, bool frameskip);
void i2s_stop(i2s_config_t *i2s_config);
void i2s_restart(i2s_config_t *i2s_config);
// Debug: read back the LIVE PIO clock-divider registers from hardware and printf the
// achieved sample rate + whether the divider is fractional. Truthful readback (reads the
// registers, not what we meant to write), so it proves whether I2S_INTEGER_LOCKED_CLOCKS=0
// actually took effect and what pitch it yields.
void i2s_debug_print_clocks(i2s_config_t *i2s_config);
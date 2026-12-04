// ===================================================================
// aac_shim.h — minimal C API over the FAAD2 AAC-LC decoder
// ===================================================================
// Implemented in ext/faad2/aac_shim_faad.c. Keeps FAAD2's headers and build
// settings (ext/faad2/config.h) out of the large mp3.h translation unit.
// inc/m4a.h drives it for AAC-in-MP4 access units.
//
// AAC-LC ONLY (no SBR/HE-AAC): patent-clean, see ext/faad2/config.h.
#ifndef AAC_SHIM_H
#define AAC_SHIM_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct aac_ctx aac_ctx;

// Create an AAC-LC decoder for the RAW MP4 access units of a track (which carry
// no ADTS header) using the sample rate / channel count parsed from `esds`.
// Returns NULL on failure.
aac_ctx *aac_create(uint32_t sample_rate, uint32_t channels);
void     aac_destroy(aac_ctx *c);

uint32_t aac_sample_rate(const aac_ctx *c);
uint32_t aac_channels(const aac_ctx *c);
uint32_t aac_max_frames_per_packet(const aac_ctx *c);  // 1024 for AAC

// Decode one access unit into interleaved int16 PCM (out_s16 must hold
// max_frames_per_packet * channels samples). Returns frames decoded, 0 on error.
uint32_t aac_decode(aac_ctx *c, const uint8_t *pkt, uint32_t pkt_bytes, int16_t *out_s16);

#ifdef __cplusplus
}
#endif

#endif // AAC_SHIM_H

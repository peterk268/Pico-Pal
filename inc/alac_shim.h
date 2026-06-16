// ===================================================================
// alac_shim.h — minimal C API over Apple's C++ ALAC decoder
// ===================================================================
// The reference ALAC decoder (ext/alac/ALACDecoder.cpp) is C++. mp3.h /
// inc/m4a.h are plain C, so this shim exposes an extern "C" surface that
// wraps a single ALACDecoder instance: create from the MP4 magic cookie,
// decode one ALAC packet to interleaved *native* PCM, and tear down.
//
// ALAC packets are self-contained (no inter-packet prediction), so seeking
// is just "jump to a packet boundary and keep decoding" — no decoder reset
// is needed, hence there is no reset entry point here.
#ifndef ALAC_SHIM_H
#define ALAC_SHIM_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct alac_ctx alac_ctx;

// Build a decoder from the ALAC magic cookie (an ALACSpecificConfig, possibly
// wrapped in frma/alac atoms — ALACDecoder::Init handles both). Returns NULL on
// allocation failure or a malformed cookie.
alac_ctx *alac_create(const uint8_t *magic_cookie, uint32_t cookie_len);
void      alac_destroy(alac_ctx *ctx);

// Stream properties, valid after a successful alac_create().
uint32_t alac_sample_rate(const alac_ctx *ctx);
uint32_t alac_channels(const alac_ctx *ctx);
uint32_t alac_bit_depth(const alac_ctx *ctx);          // 16 / 20 / 24 / 32
uint32_t alac_frames_per_packet(const alac_ctx *ctx);  // max frames per packet

// Decode one ALAC packet into interleaved native-endian PCM. The codec writes
// the stream's native bit depth (int16 for 16-bit, 3 packed bytes for 20/24-bit,
// int32 for 32-bit). out_native must hold frames_per_packet * channels samples
// at up to 4 bytes each. Returns the number of PCM frames decoded, 0 on error.
uint32_t alac_decode_packet(alac_ctx *ctx, const uint8_t *pkt, uint32_t pkt_bytes,
                            void *out_native);

#ifdef __cplusplus
}
#endif

#endif // ALAC_SHIM_H

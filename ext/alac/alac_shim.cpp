// ===================================================================
// alac_shim.cpp — C-callable wrapper around Apple's ALACDecoder (C++)
// ===================================================================
// See inc/alac_shim.h for the rationale. This file is the only C++ glue in
// the audio path; everything above it (inc/m4a.h, mp3.h) stays plain C.
#include <stdlib.h>

#include "ALACDecoder.h"
#include "ALACBitUtilities.h"
#include "../../inc/alac_shim.h"

struct alac_ctx {
    ALACDecoder *dec;
    uint32_t     channels;
    uint32_t     sample_rate;
    uint32_t     bit_depth;
    uint32_t     frames_per_packet;
};

extern "C" alac_ctx *alac_create(const uint8_t *magic_cookie, uint32_t cookie_len)
{
    if (!magic_cookie || cookie_len == 0) return NULL;

    alac_ctx *c = (alac_ctx *)calloc(1, sizeof(*c));
    if (!c) return NULL;

    c->dec = new ALACDecoder();
    if (!c->dec) { free(c); return NULL; }

    // Init parses the (big-endian) magic cookie and allocates the decoder's
    // internal mix/predictor buffers (~3 * frameLength * 4 bytes).
    if (c->dec->Init((void *)magic_cookie, cookie_len) != ALAC_noErr) {
        delete c->dec;
        free(c);
        return NULL;
    }

    c->channels          = c->dec->mConfig.numChannels;
    c->sample_rate       = c->dec->mConfig.sampleRate;
    c->bit_depth         = c->dec->mConfig.bitDepth;
    c->frames_per_packet = c->dec->mConfig.frameLength;
    return c;
}

extern "C" void alac_destroy(alac_ctx *c)
{
    if (!c) return;
    delete c->dec;   // ALACDecoder dtor frees its mix/predictor buffers
    free(c);
}

extern "C" uint32_t alac_sample_rate(const alac_ctx *c)       { return c ? c->sample_rate : 0; }
extern "C" uint32_t alac_channels(const alac_ctx *c)          { return c ? c->channels : 0; }
extern "C" uint32_t alac_bit_depth(const alac_ctx *c)         { return c ? c->bit_depth : 0; }
extern "C" uint32_t alac_frames_per_packet(const alac_ctx *c) { return c ? c->frames_per_packet : 0; }

extern "C" uint32_t alac_decode_packet(alac_ctx *c, const uint8_t *pkt,
                                       uint32_t pkt_bytes, void *out_native)
{
    if (!c || !c->dec || !pkt || !out_native) return 0;

    BitBuffer bits;
    BitBufferInit(&bits, (uint8_t *)pkt, pkt_bytes);

    uint32_t out_frames = 0;
    int32_t status = c->dec->Decode(&bits, (uint8_t *)out_native,
                                    c->frames_per_packet, c->channels, &out_frames);
    if (status != ALAC_noErr) return 0;
    return out_frames;
}

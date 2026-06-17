// ===================================================================
// aac_shim.c — C wrapper around the Helix AAC-LC decoder
// ===================================================================
// See inc/aac_shim.h. Isolates Helix's aacdec.h (platform macros, table
// sizes) from the rest of the firmware. AAC-LC only — SBR is not compiled in.
#include <stdlib.h>
#include <string.h>

#include "aacdec.h"
#include "../../inc/aac_shim.h"

struct aac_ctx {
    HAACDecoder dec;
    uint32_t    channels;
    uint32_t    sample_rate;
};

aac_ctx *aac_create(uint32_t sample_rate, uint32_t channels)
{
    if (sample_rate == 0 || channels == 0 || channels > AAC_MAX_NCHANS) return NULL;

    aac_ctx *c = (aac_ctx *)calloc(1, sizeof(*c));
    if (!c) return NULL;

    c->dec = AACInitDecoder();
    if (!c->dec) { free(c); return NULL; }

    // MP4 access units are raw AAC blocks (no ADTS header), so prime the decoder
    // with the stream params parsed from the esds AudioSpecificConfig. LC only.
    AACFrameInfo fi;
    memset(&fi, 0, sizeof(fi));
    fi.nChans       = (int)channels;
    fi.sampRateCore = (int)sample_rate;
    fi.profile      = AAC_PROFILE_LC;
    if (AACSetRawBlockParams(c->dec, 0, &fi) != ERR_AAC_NONE) {
        AACFreeDecoder(c->dec);
        free(c);
        return NULL;
    }

    c->channels    = channels;
    c->sample_rate = sample_rate;
    return c;
}

void aac_destroy(aac_ctx *c)
{
    if (!c) return;
    if (c->dec) AACFreeDecoder(c->dec);
    free(c);
}

uint32_t aac_sample_rate(const aac_ctx *c)           { return c ? c->sample_rate : 0; }
uint32_t aac_channels(const aac_ctx *c)              { return c ? c->channels : 0; }
uint32_t aac_max_frames_per_packet(const aac_ctx *c) { (void)c; return AAC_MAX_NSAMPS; }

uint32_t aac_decode(aac_ctx *c, const uint8_t *pkt, uint32_t pkt_bytes, int16_t *out_s16)
{
    if (!c || !c->dec || !pkt || !out_s16) return 0;

    unsigned char *inptr = (unsigned char *)pkt;
    int bytes_left = (int)pkt_bytes;
    int err = AACDecode(c->dec, &inptr, &bytes_left, (short *)out_s16);
    if (err != ERR_AAC_NONE) return 0;

    AACFrameInfo fi;
    AACGetLastFrameInfo(c->dec, &fi);
    int ch = fi.nChans ? fi.nChans : (int)c->channels;
    if (ch <= 0) return 0;
    return (uint32_t)(fi.outputSamps / ch);
}

// ===================================================================
// aac_shim_faad.c — inc/aac_shim.h over the FAAD2 AAC-LC decoder
// ===================================================================
// inc/m4a.h drives it. AAC-LC only (ext/faad2/config.h): no SBR/PS.
//
// The shim smooths over two FAAD2 behaviours:
//  - FAAD2 outputs nothing for the first access unit after it is opened (the
//    MDCT overlap delay). aac_decode() returns 1024 frames of silence for it
//    instead (that frame is encoder priming, near silent anyway), so PCM frame
//    N is packet N / 1024: track lengths, seeks and saved resume positions
//    line up with m4a.h's packet * 1024 math. It is also exactly the timeline
//    of the Helix decoder this replaced (2026-12-04), so positions saved
//    before then still resume in the same place.
//  - A mono stream decodes to one channel; if m4a.h opened the track as
//    stereo (esds channel config 0 = PCE, which m4a.h reads as 2), the mono
//    output is spread to both channels here.
#include <stdlib.h>
#include <string.h>

#include "include/neaacdec.h"
#include "../../inc/aac_shim.h"

#define AAC_FRAME_LEN 1024u

struct aac_ctx {
    NeAACDecHandle dec;
    uint32_t       channels;
    uint32_t       sample_rate;
    int            decoded_any;     // first access unit seen (see the delay note above)
};

// MPEG-4 AudioSpecificConfig sampling-frequency-index table (same as m4a.h).
static const uint32_t k_rates[13] = {
    96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050,
    16000, 12000, 11025,  8000,  7350
};

// Build a minimal AudioSpecificConfig: AOT 2 (AAC-LC), rate, channel config.
// An HE-AAC track is decoded as its LC core: m4a.h passes the core rate.
static unsigned long make_asc(uint32_t rate, uint32_t channels, unsigned char asc[5])
{
    uint32_t idx = 15;
    for (uint32_t i = 0; i < 13; i++)
        if (k_rates[i] == rate) { idx = i; break; }
    if (idx < 15) {                                   // 5 + 4 + 4 bits (+3 pad)
        asc[0] = (unsigned char)((2u << 3) | (idx >> 1));
        asc[1] = (unsigned char)(((idx & 1u) << 7) | (channels << 3));
        return 2;
    }
    // escape: index 15 + explicit 24-bit rate
    asc[0] = (unsigned char)((2u << 3) | (15u >> 1));
    asc[1] = (unsigned char)(((15u & 1u) << 7) | ((rate >> 17) & 0x7Fu));
    asc[2] = (unsigned char)(rate >> 9);
    asc[3] = (unsigned char)(rate >> 1);
    asc[4] = (unsigned char)(((rate & 1u) << 7) | (channels << 3));
    return 5;
}

aac_ctx *aac_create(uint32_t sample_rate, uint32_t channels)
{
    if (sample_rate == 0 || sample_rate > 96000 || channels == 0 || channels > 2) return NULL;

    aac_ctx *c = (aac_ctx *)calloc(1, sizeof(*c));
    if (!c) return NULL;

    c->dec = NeAACDecOpen();
    if (!c->dec) { free(c); return NULL; }

    NeAACDecConfigurationPtr cfg = NeAACDecGetCurrentConfiguration(c->dec);
    cfg->defObjectType           = LC;
    cfg->defSampleRate           = sample_rate;
    cfg->outputFormat            = FAAD_FMT_16BIT;
    cfg->downMatrix              = 0;
    cfg->useOldADTSFormat        = 0;
    cfg->dontUpSampleImplicitSBR = 1;
    NeAACDecSetConfiguration(c->dec, cfg);

    unsigned char asc[5];
    unsigned long asc_len = make_asc(sample_rate, channels, asc);
    unsigned long out_rate = 0;
    unsigned char out_ch = 0;
    if (NeAACDecInit2(c->dec, asc, asc_len, &out_rate, &out_ch) < 0) {  // also: out of memory
        NeAACDecClose(c->dec);
        free(c);
        return NULL;
    }

    c->channels    = channels;
    c->sample_rate = out_rate ? (uint32_t)out_rate : sample_rate;
    return c;
}

void aac_destroy(aac_ctx *c)
{
    if (!c) return;
    if (c->dec) NeAACDecClose(c->dec);
    free(c);
}

uint32_t aac_sample_rate(const aac_ctx *c)           { return c ? c->sample_rate : 0; }
uint32_t aac_channels(const aac_ctx *c)              { return c ? c->channels : 0; }
uint32_t aac_max_frames_per_packet(const aac_ctx *c) { (void)c; return AAC_FRAME_LEN; }

uint32_t aac_decode(aac_ctx *c, const uint8_t *pkt, uint32_t pkt_bytes, int16_t *out_s16)
{
    if (!c || !c->dec || !pkt || !out_s16 || pkt_bytes == 0) return 0;

    NeAACDecFrameInfo fi;
    void *out = out_s16;
    NeAACDecDecode2(c->dec, &fi, (unsigned char *)pkt, (unsigned long)pkt_bytes,
                    &out, (unsigned long)(AAC_FRAME_LEN * c->channels * sizeof(int16_t)));
    if (fi.error) return 0;
    if (!c->decoded_any) {
        c->decoded_any = 1;
        if (fi.samples == 0) {          // FAAD2's withheld first frame -> silence
            memset(out_s16, 0, AAC_FRAME_LEN * c->channels * sizeof(int16_t));
            return AAC_FRAME_LEN;
        }
    }
    if (fi.channels == 0 || fi.samples == 0) return 0;

    uint32_t frames = (uint32_t)(fi.samples / fi.channels);
    if (frames > AAC_FRAME_LEN) return 0;
    if (fi.channels == c->channels) return frames;

    if (fi.channels == 1 && c->channels == 2) {        // mono -> both channels, in place
        for (uint32_t i = frames; i-- > 0; ) {
            int16_t s = out_s16[i];
            out_s16[2 * i] = s;
            out_s16[2 * i + 1] = s;
        }
        return frames;
    }
    return 0;   // any other layout change mid-stream: drop the packet
}

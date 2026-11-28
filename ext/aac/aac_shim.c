// ===================================================================
// aac_shim.c — C wrapper around the Helix AAC-LC decoder
// ===================================================================
// See inc/aac_shim.h. Isolates Helix's aacdec.h (platform macros, table
// sizes) from the rest of the firmware. AAC-LC only — SBR is not compiled in.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hardware/regs/addressmap.h"
#include "aacdec.h"
#include "../../inc/aac_shim.h"

struct aac_ctx {
    HAACDecoder dec;
    uint32_t    channels;
    uint32_t    sample_rate;
};

// The decoder's four big trig tables (12.7 KB) live in flash and are copied
// into one SRAM block while any decoder is open, so they read as fast as when
// they were .time_critical.data, but only Music pays for them (trigtabs.c).
// No SRAM block: the decoder reads them from flash (slower, still correct).
static void *s_trig;
static int   s_trig_users;

static void trig_acquire(void)
{
    if (s_trig_users++ > 0) return;
    void *p = malloc((size_t)AACTrigTabsBytes());
    if (p && ((uintptr_t)p < SRAM_BASE || (uintptr_t)p >= SRAM_END)) {   // PSRAM: flash's cache is no slower
        free(p);
        p = NULL;
    }
    if (!p) printf("[AAC] no %d B SRAM block: trig tables read from flash\n", AACTrigTabsBytes());
    AACTrigTabsUse(p);
    s_trig = p;
}

static void trig_release(void)
{
    if (s_trig_users == 0 || --s_trig_users > 0) return;
    AACTrigTabsUse(NULL);
    free(s_trig);
    s_trig = NULL;
}

aac_ctx *aac_create(uint32_t sample_rate, uint32_t channels)
{
    if (sample_rate == 0 || channels == 0 || channels > AAC_MAX_NCHANS) return NULL;

    aac_ctx *c = (aac_ctx *)calloc(1, sizeof(*c));
    if (!c) return NULL;

    c->dec = AACInitDecoder();
    if (!c->dec) { free(c); return NULL; }
    trig_acquire();   // (after the decoder's own state: it is the bigger, hotter block)

    // MP4 access units are raw AAC blocks (no ADTS header), so prime the decoder
    // with the stream params parsed from the esds AudioSpecificConfig. LC only.
    AACFrameInfo fi;
    memset(&fi, 0, sizeof(fi));
    fi.nChans       = (int)channels;
    fi.sampRateCore = (int)sample_rate;
    fi.profile      = AAC_PROFILE_LC;
    if (AACSetRawBlockParams(c->dec, 0, &fi) != ERR_AAC_NONE) {
        trig_release();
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
    if (c->dec) {
        trig_release();
        AACFreeDecoder(c->dec);
    }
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

// ===================================================================
// m4a.h — minimal read-only MP4/M4A demuxer for ALAC + AAC-LC audio
// ===================================================================
// ALAC (lossless) and AAC-LC (lossy) are both *codecs* carried inside an MP4
// container (.m4a) — neither is a self-contained format like FLAC. This header
// is a focused MP4 box parser that drives whichever codec the file uses:
//   - ALAC -> Apple's decoder via inc/alac_shim.h
//   - AAC  -> the FAAD2 AAC-LC decoder via inc/aac_shim.h (no SBR/HE-AAC)
// and exposes a dr_flac-shaped pull API so mp3.h treats it like any format:
//
//   m4a_open() / m4a_read_pcm_frames_s16() / m4a_read_pcm_frames_s32()
//   m4a_seek_to_pcm_frame() / m4a_close()
//
// FatFs I/O mirrors the flac_fatfs_* callbacks in mp3.h (operates on a FIL*).
// Packets/access-units are independent for both codecs, so seeking is just
// "jump to a packet boundary" — no decoder reset needed.
//
// Memory: instead of a per-sample byte-offset table (heavy for AAC, which has
// ~4x more packets than ALAC), offsets are computed from the compact chunk map
// (stco + stsc) via a running cursor. The stsz and stco tables stay on disk and
// are read through fixed-size sliding windows, so RAM use is independent of
// track length no matter how long the file is.
//
// Non-audio / unsupported .m4a (e.g. HE-AAC-only or other codecs) fail cleanly
// so the caller can skip the track.
#ifndef M4A_H
#define M4A_H

#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#include "ff.h"          // FatFs — FIL, f_read, f_lseek, f_size
#include "hardware/watchdog.h"   // watchdog_update() in the O(sample_count) walks
#include "alac_shim.h"
#include "aac_shim.h"

#define M4A_FOURCC(a, b, c, d) \
    (((uint32_t)(uint8_t)(a) << 24) | ((uint32_t)(uint8_t)(b) << 16) | \
     ((uint32_t)(uint8_t)(c) << 8)  |  (uint32_t)(uint8_t)(d))

#define M4A_MAX_COOKIE   48          // ALACSpecificConfig (24B) + channel layout
#define M4A_TAG_LEN      96          // matches mp3_tags_t field width in mp3.h

// Sample geometry is STREAMED from disk so RAM use is independent of track
// length (no per-sample arrays) — there is no file-size limit. Tunables:
#ifndef M4A_STSZ_CACHE
#define M4A_STSZ_CACHE   512         // sliding window of stsz sizes held in RAM (×4B)
#endif
#ifndef M4A_STCO_CACHE
#define M4A_STCO_CACHE   128         // sliding window of stco chunk offsets (×4B)
#endif
#ifndef M4A_READAHEAD_BYTES
#define M4A_READAHEAD_BYTES  16384   // packet read-ahead window (AAC only, see m4a_fetch_packet)
#endif
#ifndef M4A_ANCHOR_STEP
#define M4A_ANCHOR_STEP  512         // record a seek anchor every N packets
#endif

// Packet reads go through fatfs_read_retry() (sd.h, included before this
// header in main.c) so a transient SPI error doesn't end the track early.
// M4A_READ lets the includer wrap it (mp3.h's MP3_IO_PROFILE does).
#ifndef M4A_READ
#define M4A_READ(f, d, l) fatfs_read_retry((f), (d), (l))
#endif

typedef enum { M4A_CODEC_ALAC = 0, M4A_CODEC_AAC = 1 } m4a_codec_t;

typedef struct {
    FIL        *file;                // borrowed, owned by the caller
    m4a_codec_t codec;

    alac_ctx   *alac;                // codec == ALAC
    aac_ctx    *aac;                 // codec == AAC

    uint32_t  sample_rate;
    uint32_t  channels;
    uint32_t  bit_depth;             // 16 (AAC) / 16-32 (ALAC)
    uint32_t  frames_per_packet;     // 4096 ALAC, 1024 AAC

    // ---- streamed sample/chunk geometry (NOTHING grows with track length) ----
    uint32_t  sample_count;
    uint64_t  stsz_pos;              // file offset of the stsz size entries
    uint32_t  stsz_uniform;          // constant packet size, or 0 if a table follows
    uint64_t  stco_pos;              // file offset of the stco/co64 chunk offsets
    bool      stco_is64;             // co64 (8-byte) vs stco (4-byte)
    uint32_t  chunk_count;
    uint32_t  stsc_n;                // sample-to-chunk run count (tiny)
    uint32_t *stsc_first;            // first_chunk (1-based) per run
    uint32_t *stsc_spc;              // samples_per_chunk per run

    // stsz sliding-window cache (sizes read on demand; ~1 refill / M4A_STSZ_CACHE pkts).
    uint32_t  sz_cache[M4A_STSZ_CACHE];
    uint32_t  sz_cache_base;         // first sample index held
    uint32_t  sz_cache_n;            // entries held (0 = empty)

    // stco sliding-window cache. Without it m4a_chunk_off() did one f_lseek +
    // 4-byte read PER CHUNK, and because the geometry walk alternates stsz <->
    // stco those seeks jump backwards, so FatFs re-walks the cluster chain from
    // the file start every time. On a long track (or any file with moov after a
    // large mdat) that is thousands of chain walks and the watchdog bites -- the
    // same failure mode as the FLAC no-seektable resume. One refill per
    // M4A_STCO_CACHE chunks instead. Chunks are far rarer than samples (tens of
    // samples per chunk), so 128 entries covers thousands of packets.
    uint32_t  co_cache[M4A_STCO_CACHE];
    uint32_t  co_cache_base;         // first 0-based chunk index held
    uint32_t  co_cache_n;            // entries held (0 = empty)

    // Sparse seek index: file offset of every M4A_ANCHOR_STEP-th packet. ~few KB
    // for hours of audio; NULL if allocation failed (seek then walks from start).
    uint32_t *anchors;
    uint32_t  anchor_count;

    uint64_t  total_frames;          // sum of decoded frames (stts) — duration

    // ---- playback cursor (current packet's file offset, computed on the fly) ----
    uint32_t  cur_sample;
    uint32_t  cur_offset;            // file offset of packet `cur_sample`
    uint32_t  cur_chunk;             // 1-based chunk holding `cur_sample`
    uint32_t  rem_in_chunk;          // samples left in current chunk

    // ---- one-packet decode scratch (also the inter-call leftover buffer) ----
    uint8_t  *scratch;               // frames_per_packet * channels * 4 bytes
    uint32_t  scratch_frames;
    uint32_t  scratch_pos;

    uint8_t  *pkt_buf;               // max packet bytes
    uint32_t  pkt_cap;

    // Packet read-ahead window (NULL = direct per-packet reads, e.g. ALAC).
    uint8_t  *ra_buf;                // M4A_READAHEAD_BYTES
    uint32_t  ra_off;                // file offset of ra_buf[0] (sector-aligned)
    uint32_t  ra_len;                // valid bytes (0 = empty)

    // ---- native-format conversion params (derived from bit_depth) ----
    uint8_t   native_bytes;          // 2 (16b) / 3 (20/24b) / 4 (32b)
    uint8_t   shift_up;              // native -> left-justified s32  (<<)
    uint8_t   shift_down;            // native -> s16                 (>>)

    char title[M4A_TAG_LEN];
    char artist[M4A_TAG_LEN];
    char album[M4A_TAG_LEN];
} m4a_t;

// ---- low-level big-endian readers at the current file position --------------
static uint32_t m4a_rd_u32(FIL *f) {
    uint8_t b[4]; UINT br = 0;
    if (f_read(f, b, 4, &br) != FR_OK || br < 4) return 0;
    return ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) |
           ((uint32_t)b[2] << 8)  |  (uint32_t)b[3];
}
static uint64_t m4a_rd_u64(FIL *f) {
    uint64_t hi = m4a_rd_u32(f);
    uint64_t lo = m4a_rd_u32(f);
    return (hi << 32) | lo;
}

// Read the box at *pos within [.., end); return its type and content range
// [cstart, cend), and advance *pos to the next sibling. false at end/malformed.
static bool m4a_next_box(FIL *f, uint64_t *pos, uint64_t end,
                         uint32_t *type, uint64_t *cstart, uint64_t *cend) {
    if (*pos + 8 > end) return false;
    if (f_lseek(f, (FSIZE_t)*pos) != FR_OK) return false;
    uint32_t size = m4a_rd_u32(f);
    *type = m4a_rd_u32(f);
    uint64_t hdr = 8, boxsize = size;
    if (size == 1) { boxsize = m4a_rd_u64(f); hdr = 16; }
    else if (size == 0) { boxsize = end - *pos; }
    if (boxsize < hdr || *pos + boxsize > end) {
        if (size != 0) return false;          // malformed
        boxsize = end - *pos;
    }
    *cstart = *pos + hdr;
    *cend   = *pos + boxsize;
    if (*cend > end) *cend = end;
    *pos += boxsize;
    return true;
}

// Find the first child box of `want` within [start, end). Returns its content range.
static bool m4a_find_box(FIL *f, uint64_t start, uint64_t end, uint32_t want,
                         uint64_t *cstart, uint64_t *cend) {
    uint64_t pos = start, t_cs, t_ce; uint32_t type;
    while (m4a_next_box(f, &pos, end, &type, &t_cs, &t_ce)) {
        if (type == want) { *cstart = t_cs; *cend = t_ce; return true; }
    }
    return false;
}

// Descend a fixed chain of single-child container boxes (e.g. mdia>minf>stbl).
static bool m4a_descend(FIL *f, uint64_t *start, uint64_t *end,
                        const uint32_t *chain, int n) {
    for (int i = 0; i < n; i++) {
        uint64_t cs, ce;
        if (!m4a_find_box(f, *start, *end, chain[i], &cs, &ce)) return false;
        *start = cs; *end = ce;
    }
    return true;
}

static void m4a_close(m4a_t *m) {
    if (!m) return;
    if (m->alac) alac_destroy(m->alac);
    if (m->aac)  aac_destroy(m->aac);
    free(m->stsc_first);
    free(m->stsc_spc);
    free(m->anchors);
    free(m->scratch);
    free(m->pkt_buf);
    free(m->ra_buf);
    memset(m, 0, sizeof(*m));
}

// Copy a UTF-8 ilst text value (the payload of a 'data' box) into dst.
static void m4a_copy_tag(FIL *f, uint64_t data_cs, uint64_t data_ce,
                         char *dst, size_t dst_max) {
    // 'data' box content: [4 type/version][4 locale] then UTF-8 text.
    if (data_ce < data_cs + 8) return;
    uint64_t text_start = data_cs + 8;
    uint64_t len = data_ce - text_start;
    if (len >= dst_max) len = dst_max - 1;
    if (f_lseek(f, (FSIZE_t)text_start) != FR_OK) return;
    UINT br = 0;
    f_read(f, dst, (UINT)len, &br);
    dst[br] = '\0';
}

// Parse moov>udta>meta>ilst tags (best effort; absence is not an error).
static void m4a_parse_tags(m4a_t *m, uint64_t moov_cs, uint64_t moov_ce) {
    FIL *f = m->file;
    uint64_t cs = moov_cs, ce = moov_ce;
    if (!m4a_find_box(f, cs, ce, M4A_FOURCC('u','d','t','a'), &cs, &ce)) return;

    uint64_t meta_cs, meta_ce;
    if (!m4a_find_box(f, cs, ce, M4A_FOURCC('m','e','t','a'), &meta_cs, &meta_ce)) return;
    meta_cs += 4;  // 'meta' is a FullBox: skip version/flags before children

    uint64_t ilst_cs, ilst_ce;
    if (!m4a_find_box(f, meta_cs, meta_ce, M4A_FOURCC('i','l','s','t'), &ilst_cs, &ilst_ce))
        return;

    const uint32_t nam = M4A_FOURCC(0xA9,'n','a','m');
    const uint32_t art = M4A_FOURCC(0xA9,'A','R','T');
    const uint32_t alb = M4A_FOURCC(0xA9,'a','l','b');
    const uint32_t data = M4A_FOURCC('d','a','t','a');

    uint64_t pos = ilst_cs, item_cs, item_ce; uint32_t type;
    while (m4a_next_box(f, &pos, ilst_ce, &type, &item_cs, &item_ce)) {
        char *dst = NULL;
        if      (type == nam) dst = m->title;
        else if (type == art) dst = m->artist;
        else if (type == alb) dst = m->album;
        if (!dst) continue;
        uint64_t dcs, dce;
        if (m4a_find_box(f, item_cs, item_ce, data, &dcs, &dce))
            m4a_copy_tag(f, dcs, dce, dst, M4A_TAG_LEN);
    }
}

// MPEG-4 AudioSpecificConfig sampling-frequency-index table.
static const uint32_t m4a_aac_rate_tab[16] = {
    96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050,
    16000, 12000, 11025,  8000,  7350,     0,     0,     0
};

// Read an MP4 descriptor expandable-length (7 bits/byte, MSB = continue).
static uint32_t m4a_desc_len(FIL *f) {
    uint32_t len = 0; uint8_t b; UINT br;
    for (int i = 0; i < 4; i++) {
        if (f_read(f, &b, 1, &br) != FR_OK || br < 1) break;
        len = (len << 7) | (b & 0x7F);
        if (!(b & 0x80)) break;
    }
    return len;
}

// Parse the 'esds' box of an mp4a sample entry → AAC sample rate + channels.
// Returns false if it isn't MPEG-4 AAC. SBR/PS (HE-AAC) is decoded as its LC
// base layer (LC-only build); the core rate/channels are taken from the ASC.
static bool m4a_parse_esds(FIL *f, uint64_t esds_cs, uint64_t esds_ce,
                           uint32_t *out_rate, uint32_t *out_chans) {
    uint8_t tag; UINT br;
    if (f_lseek(f, (FSIZE_t)(esds_cs + 4)) != FR_OK) return false;  // skip ver/flags

    // ES_Descriptor (0x03): ES_ID(2) + flags(1) [+ optional dependency fields]
    if (f_read(f, &tag, 1, &br) != FR_OK || br < 1 || tag != 0x03) return false;
    (void)m4a_desc_len(f);
    uint8_t esflags = 0; uint8_t tmp2[2];
    if (f_read(f, tmp2, 2, &br) != FR_OK) return false;            // ES_ID
    if (f_read(f, &esflags, 1, &br) != FR_OK) return false;        // flags
    if (esflags & 0x80) { f_read(f, tmp2, 2, &br); }               // streamDependence
    if (esflags & 0x40) { uint8_t ul; f_read(f, &ul, 1, &br); f_lseek(f, f_tell(f) + ul); } // URL
    if (esflags & 0x20) { f_read(f, tmp2, 2, &br); }               // OCR

    // DecoderConfigDescriptor (0x04): objectTypeIndication + 12 bytes
    if (f_read(f, &tag, 1, &br) != FR_OK || br < 1 || tag != 0x04) return false;
    (void)m4a_desc_len(f);
    uint8_t oti = 0;
    if (f_read(f, &oti, 1, &br) != FR_OK || br < 1) return false;
    if (oti != 0x40) return false;                                 // not MPEG-4 Audio
    f_lseek(f, f_tell(f) + 12);                                    // streamType+bufSize+bitrates

    // DecoderSpecificInfo (0x05): AudioSpecificConfig
    if (f_read(f, &tag, 1, &br) != FR_OK || br < 1 || tag != 0x05) return false;
    uint32_t asc_len = m4a_desc_len(f);
    if (asc_len < 2) return false;
    uint8_t asc[2];
    if (f_read(f, asc, 2, &br) != FR_OK || br < 2) return false;

    uint32_t aot      = (uint32_t)(asc[0] >> 3);              // audioObjectType (5b)
    uint32_t freq_idx = (uint32_t)(((asc[0] & 0x07) << 1) | (asc[1] >> 7));
    uint32_t chan_cfg = (uint32_t)((asc[1] >> 3) & 0x0F);
    (void)aot;  // LC=2, SBR=5, PS=29 — we decode the LC core regardless

    uint32_t rate  = (freq_idx < 13) ? m4a_aac_rate_tab[freq_idx] : 0;
    uint32_t chans = (chan_cfg >= 1 && chan_cfg <= 2) ? chan_cfg : 2;  // LC build: mono/stereo
    (void)esds_ce;
    if (rate == 0) return false;

    *out_rate = rate;
    *out_chans = chans;
    return true;
}

// Inspect the first stsd sample entry. Sets m->codec and, for ALAC, copies the
// magic cookie out; for AAC, fills rate/channels. Returns false for unsupported.
static bool m4a_parse_stsd(m4a_t *m, uint64_t stsd_cs, uint64_t stsd_ce,
                           uint8_t *cookie, uint32_t *cookie_len,
                           uint32_t *aac_rate, uint32_t *aac_chans) {
    FIL *f = m->file;
    // stsd content: [4 ver/flags][4 entry_count][ sample entries... ]
    uint64_t pos = stsd_cs + 8;
    uint64_t se_cs, se_ce; uint32_t se_type;
    if (!m4a_next_box(f, &pos, stsd_ce, &se_type, &se_cs, &se_ce)) return false;

    // Audio sample entry: 28 bytes of fixed fields precede the child boxes.
    uint64_t child = se_cs + 28;

    if (se_type == M4A_FOURCC('a','l','a','c')) {
        uint64_t a_cs, a_ce;
        if (!m4a_find_box(f, child, se_ce, M4A_FOURCC('a','l','a','c'), &a_cs, &a_ce))
            return false;
        // Inner 'alac' box content: [4 ver/flags][ ALACSpecificConfig (+layout) ].
        if (a_ce < a_cs + 4 + 24) return false;
        uint64_t cfg_start = a_cs + 4;
        uint64_t len = a_ce - cfg_start;
        if (len > M4A_MAX_COOKIE) len = M4A_MAX_COOKIE;
        if (f_lseek(f, (FSIZE_t)cfg_start) != FR_OK) return false;
        UINT br = 0;
        if (f_read(f, cookie, (UINT)len, &br) != FR_OK || br < 24) return false;
        *cookie_len = br;
        m->codec = M4A_CODEC_ALAC;
        return true;
    }

    if (se_type == M4A_FOURCC('m','p','4','a')) {
        uint64_t e_cs, e_ce;
        if (!m4a_find_box(f, child, se_ce, M4A_FOURCC('e','s','d','s'), &e_cs, &e_ce))
            return false;
        if (!m4a_parse_esds(f, e_cs, e_ce, aac_rate, aac_chans)) return false;
        m->codec = M4A_CODEC_AAC;
        return true;
    }

    return false;  // unsupported codec in stsd
}

// Parse the stbl geometry boxes WITHOUT loading any length-proportional table:
// record stsz/stco file positions, load the (tiny) stsc runs, sum stts duration.
static bool m4a_parse_geometry(m4a_t *m, uint64_t stbl_cs, uint64_t stbl_ce) {
    FIL *f = m->file;
    uint64_t cs, ce;

    // ---- stsz: remember where the size entries live (stream them later) ----
    if (!m4a_find_box(f, stbl_cs, stbl_ce, M4A_FOURCC('s','t','s','z'), &cs, &ce))
        return false;
    f_lseek(f, (FSIZE_t)(cs + 4));            // skip version/flags
    m->stsz_uniform = m4a_rd_u32(f);          // constant size, or 0 if a table follows
    m->sample_count = m4a_rd_u32(f);
    m->stsz_pos     = cs + 12;                // first size entry (when not uniform)
    if (m->sample_count == 0) return false;

    // ---- stco / co64: remember where the chunk offsets live ----
    if (!m4a_find_box(f, stbl_cs, stbl_ce, M4A_FOURCC('s','t','c','o'), &cs, &ce)) {
        if (!m4a_find_box(f, stbl_cs, stbl_ce, M4A_FOURCC('c','o','6','4'), &cs, &ce))
            return false;
        m->stco_is64 = true;
    }
    f_lseek(f, (FSIZE_t)(cs + 4));
    m->chunk_count = m4a_rd_u32(f);
    m->stco_pos    = cs + 8;                  // first chunk offset entry
    if (m->chunk_count == 0) return false;

    // ---- stsc: sample-to-chunk runs (small; kept in RAM) ----
    if (!m4a_find_box(f, stbl_cs, stbl_ce, M4A_FOURCC('s','t','s','c'), &cs, &ce))
        return false;
    f_lseek(f, (FSIZE_t)(cs + 4));
    m->stsc_n = m4a_rd_u32(f);
    if (m->stsc_n == 0) return false;
    m->stsc_first = (uint32_t *)malloc((size_t)m->stsc_n * sizeof(uint32_t));
    m->stsc_spc   = (uint32_t *)malloc((size_t)m->stsc_n * sizeof(uint32_t));
    if (!m->stsc_first || !m->stsc_spc) return false;
    for (uint32_t i = 0; i < m->stsc_n; i++) {
        m->stsc_first[i] = m4a_rd_u32(f);     // first_chunk (1-based)
        m->stsc_spc[i]   = m4a_rd_u32(f);     // samples_per_chunk
        (void)m4a_rd_u32(f);                  // sample_description_index (unused)
        if (m->stsc_first[i] < 1 || m->stsc_spc[i] == 0) return false;
    }

    // ---- stts: total frame count (for duration) ----
    m->total_frames = 0;
    if (m4a_find_box(f, stbl_cs, stbl_ce, M4A_FOURCC('s','t','t','s'), &cs, &ce)) {
        f_lseek(f, (FSIZE_t)(cs + 4));
        uint32_t stts_n = m4a_rd_u32(f);
        for (uint32_t i = 0; i < stts_n; i++) {
            uint32_t sc = m4a_rd_u32(f);
            uint32_t dt = m4a_rd_u32(f);
            m->total_frames += (uint64_t)sc * dt;
        }
    }
    return true;
}

// Fill `n` big-endian u32 table entries at the current file position into `dst`.
// One bulk f_read instead of n 4-byte ones: the entries are unpacked in place
// (each is self-contained, so ascending order is safe). Returns entries filled.
static uint32_t m4a_fill_be32(FIL *f, uint32_t *dst, uint32_t n) {
    UINT br = M4A_READ(f, dst, (UINT)n * 4);
    n = (uint32_t)(br / 4);
    const uint8_t *b = (const uint8_t *)dst;
    for (uint32_t i = 0; i < n; i++)
        dst[i] = ((uint32_t)b[i*4] << 24) | ((uint32_t)b[i*4+1] << 16) |
                 ((uint32_t)b[i*4+2] << 8) |  (uint32_t)b[i*4+3];
    return n;
}

// Size (bytes) of packet `s`, streamed from stsz via the sliding-window cache.
static uint32_t m4a_size_of(m4a_t *m, uint32_t s) {
    if (m->stsz_uniform) return m->stsz_uniform;
    if (s < m->sz_cache_base || s >= m->sz_cache_base + m->sz_cache_n) {
        uint32_t want = M4A_STSZ_CACHE;
        if ((uint64_t)s + want > m->sample_count) want = m->sample_count - s;
        if (f_lseek(m->file, (FSIZE_t)(m->stsz_pos + (uint64_t)s * 4)) != FR_OK) return 0;
        m->sz_cache_n    = m4a_fill_be32(m->file, m->sz_cache, want);
        m->sz_cache_base = s;
        if (m->sz_cache_n == 0) return 0;
    }
    return m->sz_cache[s - m->sz_cache_base];
}

// File offset of 1-based chunk `chunk1`, served from the stco sliding window.
static uint32_t m4a_chunk_off(m4a_t *m, uint32_t chunk1) {
    if (chunk1 < 1 || chunk1 > m->chunk_count) return 0;
    uint32_t c = chunk1 - 1;                       // 0-based table index

    if (c < m->co_cache_base || c >= m->co_cache_base + m->co_cache_n) {
        uint32_t esz  = m->stco_is64 ? 8u : 4u;
        uint32_t want = M4A_STCO_CACHE;
        if ((uint64_t)c + want > m->chunk_count) want = m->chunk_count - c;
        if (f_lseek(m->file, (FSIZE_t)(m->stco_pos + (uint64_t)c * esz)) != FR_OK) return 0;
        if (m->stco_is64) {
            // co64 entries are 8 bytes, so they can't be unpacked in place into a
            // u32 window. Read them sequentially (no seek per entry) and keep the
            // low 32 bits, which is what this player has always used.
            uint32_t i = 0;
            for (; i < want; i++) m->co_cache[i] = (uint32_t)m4a_rd_u64(m->file);
            m->co_cache_n = i;
        } else {
            m->co_cache_n = m4a_fill_be32(m->file, m->co_cache, want);
        }
        m->co_cache_base = c;
        if (m->co_cache_n == 0) return 0;
    }
    return m->co_cache[c - m->co_cache_base];
}

// Map packet `p` -> its 1-based chunk and remaining samples in that chunk, in
// O(stsc_n) using the run geometry (no per-chunk walk).
static void m4a_chunk_of_sample(const m4a_t *m, uint32_t p,
                                uint32_t *chunk_out, uint32_t *rem_out) {
    uint32_t cum = 0;
    for (uint32_t i = 0; i < m->stsc_n; i++) {
        uint32_t first = m->stsc_first[i];
        uint32_t spc   = m->stsc_spc[i];
        uint32_t last  = (i + 1 < m->stsc_n) ? m->stsc_first[i + 1] - 1 : m->chunk_count;
        if (last < first) { continue; }
        uint32_t run_samples = (last - first + 1) * spc;
        if (p < cum + run_samples) {
            uint32_t into = p - cum;
            *chunk_out = first + into / spc;
            *rem_out   = spc - (into % spc);
            return;
        }
        cum += run_samples;
    }
    *chunk_out = m->chunk_count;
    *rem_out   = 0;
}

// samples_per_chunk for a given 1-based chunk number (from the stsc runs).
static uint32_t m4a_spc_for_chunk(const m4a_t *m, uint32_t chunk1) {
    uint32_t spc = m->stsc_spc[0];
    for (uint32_t i = 0; i < m->stsc_n; i++) {
        if (chunk1 >= m->stsc_first[i]) spc = m->stsc_spc[i];
        else break;
    }
    return spc;
}

// Advance the cursor past a just-consumed packet of `sz` bytes.
static void m4a_cursor_advance(m4a_t *m, uint32_t sz) {
    m->cur_sample++;
    if (m->rem_in_chunk) m->rem_in_chunk--;
    if (m->rem_in_chunk == 0) {
        m->cur_chunk++;
        if (m->cur_chunk - 1 < m->chunk_count) {
            m->cur_offset   = m4a_chunk_off(m, m->cur_chunk);          // next chunk start
            m->rem_in_chunk = m4a_spc_for_chunk(m, m->cur_chunk);      // reset run length
        }
    } else {
        m->cur_offset += sz;                      // samples are contiguous in a chunk
    }
}

// Position the playback cursor at packet `p`. With the sparse anchor index this
// is O(stsc_n) + at most one M4A_ANCHOR_STEP forward walk; without anchors it
// walks from the start. Either way memory use is independent of track length.
static void m4a_cursor_set(m4a_t *m, uint32_t p) {
    if (p >= m->sample_count) { m->cur_sample = m->sample_count; m->rem_in_chunk = 0; return; }

    uint32_t start;
    if (m->anchors) {
        uint32_t a = p / M4A_ANCHOR_STEP;
        start = a * M4A_ANCHOR_STEP;
        m->cur_sample = start;
        m->cur_offset = m->anchors[a];
        m4a_chunk_of_sample(m, start, &m->cur_chunk, &m->rem_in_chunk);
    } else {
        start = 0;
        m->cur_sample = 0;
        m->cur_chunk  = 1;
        m->cur_offset = m4a_chunk_off(m, 1);
        m4a_chunk_of_sample(m, 0, &m->cur_chunk, &m->rem_in_chunk);
    }
    while (m->cur_sample < p) {
        m4a_cursor_advance(m, m4a_size_of(m, m->cur_sample));
        // Bounded by M4A_ANCHOR_STEP when the anchor array exists, but a failed
        // anchor malloc makes this walk from sample 0 — pet the dog either way.
        if ((m->cur_sample & 0x3FF) == 0) watchdog_update();
    }
}

// One sequential pass over the geometry at open: build the sparse seek anchors
// and find the largest packet (for pkt_buf). Reads stsz sequentially via the
// cache; no length-proportional allocation except the tiny anchor array.
static void m4a_build_index(m4a_t *m) {
    m->anchor_count = m->sample_count / M4A_ANCHOR_STEP + 1;
    m->anchors = (uint32_t *)malloc((size_t)m->anchor_count * sizeof(uint32_t));
    // anchors == NULL is OK: seeking falls back to walking from the start.

    m->cur_sample   = 0;
    m->cur_chunk    = 1;
    m->cur_offset   = m4a_chunk_off(m, 1);
    m4a_chunk_of_sample(m, 0, &m->cur_chunk, &m->rem_in_chunk);

    uint32_t maxsz = 0;
    for (uint32_t s = 0; s < m->sample_count; s++) {
        if (m->anchors && (s % M4A_ANCHOR_STEP) == 0)
            m->anchors[s / M4A_ANCHOR_STEP] = m->cur_offset;
        uint32_t sz = m4a_size_of(m, s);
        if (sz > maxsz) maxsz = sz;
        m4a_cursor_advance(m, sz);
        // This walk is O(sample_count) -- ~150k iterations for an hour of AAC,
        // with an SD refill every M4A_STSZ_CACHE/M4A_STCO_CACHE entries. Cheap
        // insurance so a long track can't trip the dog before playback starts.
        if ((s & 0x3FF) == 0) watchdog_update();
    }
    m->pkt_cap = maxsz;

    m4a_cursor_set(m, 0);   // rewind for playback
}

// Load packet [off, off+sz) into m->pkt_buf. AAC packets are ~1 KB and a read
// each cost ~2 ms of SD command overhead: 6 per audio buffer, ~15 ms of a ~25 ms
// decode (MP3_IO_PROFILE, 2026-11-02). Packets within a chunk are contiguous,
// so serve them from a sector-aligned window refilled with ONE f_read.
static bool m4a_fetch_packet(m4a_t *m, uint32_t off, uint32_t sz) {
    if (m->ra_buf && sz <= M4A_READAHEAD_BYTES / 2) {
        if (off < m->ra_off || off + sz > m->ra_off + m->ra_len) {
            m->ra_len = 0;
            m->ra_off = off & ~511u;
            if (f_lseek(m->file, (FSIZE_t)m->ra_off) != FR_OK) return false;
            m->ra_len = M4A_READ(m->file, m->ra_buf, M4A_READAHEAD_BYTES);
            if (off + sz > m->ra_off + m->ra_len) return false;   // short read / EOF
        }
        memcpy(m->pkt_buf, m->ra_buf + (off - m->ra_off), sz);
        return true;
    }
    if (f_lseek(m->file, (FSIZE_t)off) != FR_OK) return false;
    return M4A_READ(m->file, m->pkt_buf, sz) >= sz;
}

// Decode one packet/access-unit (already in m->pkt_buf) into m->scratch.
static uint32_t m4a_decode_one(m4a_t *m, const uint8_t *pkt, uint32_t sz) {
    if (m->codec == M4A_CODEC_AAC)
        return aac_decode(m->aac, pkt, sz, (int16_t *)m->scratch);
    return alac_decode_packet(m->alac, pkt, sz, m->scratch);
}

// Open an MP4/M4A file (already f_open'd by the caller). Returns false (and
// tears down) for unsupported codecs or malformed files.
static bool m4a_open(m4a_t *m, FIL *file) {
    memset(m, 0, sizeof(*m));
    m->file = file;

    uint64_t fsize = (uint64_t)f_size(file);

    uint64_t moov_cs, moov_ce;
    if (!m4a_find_box(file, 0, fsize, M4A_FOURCC('m','o','o','v'), &moov_cs, &moov_ce))
        return false;

    // Walk each trak until one yields a supported audio stbl.
    uint64_t pos = moov_cs, trak_cs, trak_ce; uint32_t type;
    bool found = false;
    uint8_t  cookie[M4A_MAX_COOKIE]; uint32_t cookie_len = 0;
    uint32_t aac_rate = 0, aac_chans = 0;
    uint64_t stbl_cs = 0, stbl_ce = 0;

    while (!found && m4a_next_box(file, &pos, moov_ce, &type, &trak_cs, &trak_ce)) {
        if (type != M4A_FOURCC('t','r','a','k')) continue;
        uint64_t s = trak_cs, e = trak_ce;
        static const uint32_t chain[] = {
            M4A_FOURCC('m','d','i','a'), M4A_FOURCC('m','i','n','f'),
            M4A_FOURCC('s','t','b','l')
        };
        if (!m4a_descend(file, &s, &e, chain, 3)) continue;
        uint64_t stsd_cs, stsd_ce;
        if (!m4a_find_box(file, s, e, M4A_FOURCC('s','t','s','d'), &stsd_cs, &stsd_ce))
            continue;
        if (!m4a_parse_stsd(m, stsd_cs, stsd_ce, cookie, &cookie_len, &aac_rate, &aac_chans))
            continue;          // unsupported codec — try next trak
        stbl_cs = s; stbl_ce = e;
        found = true;
    }
    if (!found) return false;

    // Bring up the decoder for the detected codec.
    if (m->codec == M4A_CODEC_ALAC) {
        m->alac = alac_create(cookie, cookie_len);
        if (!m->alac) { m4a_close(m); return false; }
        m->sample_rate       = alac_sample_rate(m->alac);
        m->channels          = alac_channels(m->alac);
        m->bit_depth         = alac_bit_depth(m->alac);
        m->frames_per_packet = alac_frames_per_packet(m->alac);
    } else { // AAC
        m->aac = aac_create(aac_rate, aac_chans);
        if (!m->aac) { m4a_close(m); return false; }
        m->sample_rate       = aac_sample_rate(m->aac);
        m->channels          = aac_channels(m->aac);
        m->bit_depth         = 16;                       // aac_shim outputs int16
        m->frames_per_packet = aac_max_frames_per_packet(m->aac);  // 1024
    }
    if (m->channels == 0 || m->sample_rate == 0 || m->frames_per_packet == 0) {
        m4a_close(m); return false;
    }

    if (!m4a_parse_geometry(m, stbl_cs, stbl_ce)) { m4a_close(m); return false; }

    // One sequential pass: build sparse seek anchors + find the largest packet
    // (sets m->pkt_cap). Memory stays bounded regardless of track length.
    m4a_build_index(m);
    m->pkt_buf = (uint8_t *)malloc(m->pkt_cap ? m->pkt_cap : 1);

    // Native -> output conversion params.
    m->native_bytes = (m->bit_depth <= 16) ? 2 : (m->bit_depth <= 24) ? 3 : 4;
    m->shift_up     = (uint8_t)(32 - m->bit_depth);
    m->shift_down   = (uint8_t)(m->bit_depth - 16);

    // One-packet native scratch (also the inter-call leftover buffer).
    m->scratch = (uint8_t *)malloc((size_t)m->frames_per_packet * m->channels * 4);
    if (!m->pkt_buf || !m->scratch) { m4a_close(m); return false; }

    // Read-ahead only when ANY packet fits half a window (so a refill always
    // holds the whole packet); ALAC's ~12 KB packets skip it. A failed malloc
    // just leaves the direct reads.
    if (m->pkt_cap && m->pkt_cap <= M4A_READAHEAD_BYTES / 2)
        m->ra_buf = (uint8_t *)malloc(M4A_READAHEAD_BYTES);
    m->ra_len = 0;

    m->scratch_frames = 0;
    m->scratch_pos    = 0;

    m4a_parse_tags(m, moov_cs, moov_ce);  // best effort; caller falls back to filename
    return true;
}

// Read one signed-24 sample (little-endian, sign-extended) from a 3-byte slot.
static inline int32_t m4a_read24(const uint8_t *p) {
    int32_t v = (int32_t)p[0] | ((int32_t)p[1] << 8) | ((int32_t)p[2] << 16);
    if (v & 0x00800000) v |= (int32_t)0xFF000000;
    return v;
}

// Pull up to `req` PCM frames into dst. out_s32 selects 32-bit (left-justified,
// matching drflac s32) vs 16-bit output. Returns frames produced (0 at EOF).
static uint64_t m4a_read_internal(m4a_t *m, uint32_t req, void *dst, bool out_s32) {
    uint32_t ch = m->channels;
    uint32_t written = 0;
    while (written < req) {
        if (m->scratch_pos >= m->scratch_frames) {
            if (m->cur_sample >= m->sample_count) break;     // EOF
            uint32_t sz  = m4a_size_of(m, m->cur_sample);
            uint32_t off = m->cur_offset;
            if (sz == 0 || sz > m->pkt_cap) { m4a_cursor_advance(m, sz); continue; }
            if (!m4a_fetch_packet(m, off, sz)) break;
            uint32_t frames = m4a_decode_one(m, m->pkt_buf, sz);
            m4a_cursor_advance(m, sz);
            if (frames == 0) continue;
            m->scratch_frames = frames;
            m->scratch_pos    = 0;
        }
        uint32_t avail = m->scratch_frames - m->scratch_pos;
        uint32_t take  = req - written;
        if (take > avail) take = avail;
        uint32_t n  = take * ch;
        uint32_t si = m->scratch_pos * ch;

        if (m->native_bytes == 2) {
            const int16_t *s = (const int16_t *)m->scratch + si;
            if (out_s32) {
                int32_t *d = (int32_t *)dst + (size_t)written * ch;
                for (uint32_t i = 0; i < n; i++) d[i] = (int32_t)s[i] << 16;
            } else {
                int16_t *d = (int16_t *)dst + (size_t)written * ch;
                for (uint32_t i = 0; i < n; i++) d[i] = s[i];
            }
        } else if (m->native_bytes == 4) {
            const int32_t *s = (const int32_t *)m->scratch + si;
            if (out_s32) {
                int32_t *d = (int32_t *)dst + (size_t)written * ch;
                for (uint32_t i = 0; i < n; i++) d[i] = s[i];
            } else {
                int16_t *d = (int16_t *)dst + (size_t)written * ch;
                for (uint32_t i = 0; i < n; i++) d[i] = (int16_t)(s[i] >> 16);
            }
        } else { // 3-byte (20/24-bit)
            const uint8_t *s = m->scratch + (size_t)si * 3;
            if (out_s32) {
                int32_t *d = (int32_t *)dst + (size_t)written * ch;
                for (uint32_t i = 0; i < n; i++) d[i] = m4a_read24(s + i*3) << m->shift_up;
            } else {
                int16_t *d = (int16_t *)dst + (size_t)written * ch;
                for (uint32_t i = 0; i < n; i++) d[i] = (int16_t)(m4a_read24(s + i*3) >> m->shift_down);
            }
        }

        m->scratch_pos += take;
        written        += take;
    }
    return written;
}

static uint64_t m4a_read_pcm_frames_s16(m4a_t *m, uint32_t req, int16_t *dst) {
    return m4a_read_internal(m, req, dst, false);
}
static uint64_t m4a_read_pcm_frames_s32(m4a_t *m, uint32_t req, int32_t *dst) {
    return m4a_read_internal(m, req, dst, true);
}

// Seek to a PCM frame: map to the packet that contains it (via the chunk map)
// and discard the sub-packet remainder so the next pull starts mid-packet.
// Packets are independent for both codecs, so no decoder state needs resetting.
static bool m4a_seek_to_pcm_frame(m4a_t *m, uint64_t frame) {
    if (m->frames_per_packet == 0) return false;
    uint32_t pkt = (uint32_t)(frame / m->frames_per_packet);
    if (pkt >= m->sample_count) pkt = m->sample_count ? m->sample_count - 1 : 0;
    uint32_t into = (uint32_t)(frame - (uint64_t)pkt * m->frames_per_packet);

    m4a_cursor_set(m, pkt);
    m->scratch_frames = 0;
    m->scratch_pos    = 0;
    if (into == 0) return true;

    // Decode the target packet and drop `into` frames so the cursor lands exactly.
    uint32_t sz  = m4a_size_of(m, pkt);
    uint32_t off = m->cur_offset;
    if (sz == 0 || sz > m->pkt_cap) return true;
    if (!m4a_fetch_packet(m, off, sz)) return false;
    uint32_t frames = m4a_decode_one(m, m->pkt_buf, sz);
    m4a_cursor_advance(m, sz);
    m->scratch_frames = frames;
    m->scratch_pos    = (into < frames) ? into : frames;
    return true;
}

#endif // M4A_H

// ===================================================================
// m4a.h — minimal read-only MP4/M4A demuxer for ALAC audio
// ===================================================================
// Apple Lossless (ALAC) is a codec, not a self-contained file format like
// FLAC — it lives inside an MP4 container (.m4a). There is no dr_libs-style
// single-header decoder, so this header pairs a focused MP4 box parser with
// Apple's ALAC decoder (via inc/alac_shim.h) and exposes a dr_flac-shaped
// pull API so mp3.h can treat it just like the other formats:
//
//   m4a_open() / m4a_read_pcm_frames_s16() / m4a_read_pcm_frames_s32()
//   m4a_seek_to_pcm_frame() / m4a_close()
//
// FatFs I/O mirrors the flac_fatfs_* callbacks in mp3.h (operates on a FIL*).
// Sample (= ALAC packet) tables are loaded into RAM at open; for typical
// music tracks they are a few tens of KB. ALAC packets are independent, so
// seeking is just "jump to a packet boundary" — no decoder reset needed.
//
// Only the audio decode path is implemented (no editing/writing). Files that
// turn out to be AAC-in-MP4 (codec != 'alac') are rejected so the caller can
// skip them gracefully rather than feeding garbage to the ALAC decoder.
#ifndef M4A_H
#define M4A_H

#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#include "ff.h"          // FatFs — FIL, f_read, f_lseek, f_size
#include "alac_shim.h"

#define M4A_FOURCC(a, b, c, d) \
    (((uint32_t)(uint8_t)(a) << 24) | ((uint32_t)(uint8_t)(b) << 16) | \
     ((uint32_t)(uint8_t)(c) << 8)  |  (uint32_t)(uint8_t)(d))

#define M4A_MAX_COOKIE   48          // ALACSpecificConfig (24B) + channel layout
#define M4A_TAG_LEN      96          // matches mp3_tags_t field width in mp3.h

typedef struct {
    FIL      *file;                  // borrowed, owned by the caller

    alac_ctx *alac;
    uint32_t  sample_rate;
    uint32_t  channels;
    uint32_t  bit_depth;             // 16 / 20 / 24 / 32
    uint32_t  frames_per_packet;

    // Per-sample (per-packet) tables, indexed [0 .. sample_count).
    uint32_t  sample_count;
    uint32_t *sample_offsets;        // absolute byte offset of each packet in file
    uint32_t *sample_sizes;          // packet size in bytes

    uint64_t  total_frames;          // sum of decoded frames (from stts) — duration

    // Playback cursor + one-packet decode scratch (doubles as the leftover
    // buffer between pull calls). Holds native interleaved PCM.
    uint32_t  cur_sample;
    uint8_t  *scratch;               // frames_per_packet * channels * 4 bytes
    uint32_t  scratch_frames;
    uint32_t  scratch_pos;

    uint8_t  *pkt_buf;               // max packet bytes
    uint32_t  pkt_cap;

    // Native-format conversion params (derived from bit_depth).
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
        // size==0 already clamped to end; anything else past end is malformed
        if (size != 0) return false;
        boxsize = end - *pos;
    }
    *cstart = *pos + hdr;
    *cend   = *pos + boxsize;
    if (*cend > end) *cend = end;
    *pos += boxsize;
    return true;
}

// Find the first child box of `want` within [start, end). Returns its content
// range. Does not descend into containers.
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
    free(m->sample_offsets);
    free(m->sample_sizes);
    free(m->scratch);
    free(m->pkt_buf);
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
    const uint32_t udta = M4A_FOURCC('u','d','t','a');
    if (!m4a_find_box(f, cs, ce, udta, &cs, &ce)) return;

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

// Locate the inner 'alac' magic-cookie box inside the stsd 'alac' sample entry
// and copy the ALACSpecificConfig into m->... cookie out-params. Returns false
// if the first sample entry is not ALAC (e.g. AAC) or is malformed.
static bool m4a_read_cookie(FIL *f, uint64_t stsd_cs, uint64_t stsd_ce,
                            uint8_t *cookie, uint32_t *cookie_len) {
    // stsd content: [4 ver/flags][4 entry_count][ sample entries... ]
    uint64_t pos = stsd_cs + 8;
    uint64_t se_cs, se_ce; uint32_t se_type;
    if (!m4a_next_box(f, &pos, stsd_ce, &se_type, &se_cs, &se_ce)) return false;
    if (se_type != M4A_FOURCC('a','l','a','c')) return false;   // not ALAC

    // Audio sample entry: 28 bytes of fixed fields precede the child boxes.
    uint64_t child = se_cs + 28;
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
    return true;
}

// Build the per-sample offset/size tables from stsc + stco/co64 + stsz.
static bool m4a_build_tables(m4a_t *m, uint64_t stbl_cs, uint64_t stbl_ce) {
    FIL *f = m->file;
    uint64_t cs, ce;

    // ---- stsz: sample sizes ----
    if (!m4a_find_box(f, stbl_cs, stbl_ce, M4A_FOURCC('s','t','s','z'), &cs, &ce))
        return false;
    f_lseek(f, (FSIZE_t)(cs + 4));            // skip version/flags
    uint32_t uniform = m4a_rd_u32(f);
    uint32_t count   = m4a_rd_u32(f);
    if (count == 0) return false;
    m->sample_count   = count;
    m->sample_sizes   = (uint32_t *)malloc((size_t)count * sizeof(uint32_t));
    m->sample_offsets = (uint32_t *)malloc((size_t)count * sizeof(uint32_t));
    if (!m->sample_sizes || !m->sample_offsets) return false;
    if (uniform != 0) {
        for (uint32_t i = 0; i < count; i++) m->sample_sizes[i] = uniform;
    } else {
        // sizes table follows immediately (still positioned after count)
        for (uint32_t i = 0; i < count; i++) m->sample_sizes[i] = m4a_rd_u32(f);
    }

    // ---- stco / co64: chunk offsets (transient) ----
    bool is64 = false;
    if (!m4a_find_box(f, stbl_cs, stbl_ce, M4A_FOURCC('s','t','c','o'), &cs, &ce)) {
        if (!m4a_find_box(f, stbl_cs, stbl_ce, M4A_FOURCC('c','o','6','4'), &cs, &ce))
            return false;
        is64 = true;
    }
    f_lseek(f, (FSIZE_t)(cs + 4));
    uint32_t chunk_count = m4a_rd_u32(f);
    if (chunk_count == 0) return false;
    uint32_t *chunk_off = (uint32_t *)malloc((size_t)chunk_count * sizeof(uint32_t));
    if (!chunk_off) return false;
    for (uint32_t i = 0; i < chunk_count; i++)
        chunk_off[i] = is64 ? (uint32_t)m4a_rd_u64(f) : m4a_rd_u32(f);

    // ---- stsc: sample-to-chunk runs ----
    if (!m4a_find_box(f, stbl_cs, stbl_ce, M4A_FOURCC('s','t','s','c'), &cs, &ce)) {
        free(chunk_off); return false;
    }
    f_lseek(f, (FSIZE_t)(cs + 4));
    uint32_t stsc_n = m4a_rd_u32(f);
    if (stsc_n == 0) { free(chunk_off); return false; }
    // Read stsc entries into a small temp array (entry = first_chunk, spc, sdi).
    uint32_t *stsc = (uint32_t *)malloc((size_t)stsc_n * 3 * sizeof(uint32_t));
    if (!stsc) { free(chunk_off); return false; }
    for (uint32_t i = 0; i < stsc_n; i++) {
        stsc[i*3+0] = m4a_rd_u32(f);          // first_chunk (1-based)
        stsc[i*3+1] = m4a_rd_u32(f);          // samples_per_chunk
        stsc[i*3+2] = m4a_rd_u32(f);          // sample_description_index
    }

    // ---- expand into per-sample absolute offsets ----
    uint32_t sample = 0;
    bool ok = true;
    for (uint32_t i = 0; i < stsc_n && sample < count; i++) {
        uint32_t first_chunk = stsc[i*3+0];
        uint32_t spc         = stsc[i*3+1];
        uint32_t last_chunk  = (i + 1 < stsc_n) ? stsc[(i+1)*3+0] - 1 : chunk_count;
        if (first_chunk < 1 || spc == 0) { ok = false; break; }
        for (uint32_t ch = first_chunk; ch <= last_chunk && sample < count; ch++) {
            if (ch - 1 >= chunk_count) { ok = false; break; }
            uint32_t off = chunk_off[ch - 1];
            for (uint32_t s = 0; s < spc && sample < count; s++) {
                m->sample_offsets[sample] = off;
                off += m->sample_sizes[sample];
                sample++;
            }
        }
        if (!ok) break;
    }
    free(stsc);
    free(chunk_off);
    if (!ok || sample < count) return false;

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

// Open an MP4/M4A file (already f_open'd by the caller) and prepare ALAC
// playback. Returns false (and tears down) for non-ALAC or malformed files.
static bool m4a_open(m4a_t *m, FIL *file) {
    memset(m, 0, sizeof(*m));
    m->file = file;

    uint64_t fsize = (uint64_t)f_size(file);
    uint64_t start = 0, end = fsize;

    // moov
    uint64_t moov_cs, moov_ce;
    if (!m4a_find_box(file, start, end, M4A_FOURCC('m','o','o','v'), &moov_cs, &moov_ce))
        return false;

    // Walk each trak until one yields an ALAC stbl.
    uint64_t pos = moov_cs, trak_cs, trak_ce; uint32_t type;
    bool found = false;
    uint8_t  cookie[M4A_MAX_COOKIE]; uint32_t cookie_len = 0;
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
        if (!m4a_read_cookie(file, stsd_cs, stsd_ce, cookie, &cookie_len))
            continue;          // not ALAC — try next trak
        stbl_cs = s; stbl_ce = e;
        found = true;
    }
    if (!found) return false;

    // Decoder from the magic cookie.
    m->alac = alac_create(cookie, cookie_len);
    if (!m->alac) return false;
    m->sample_rate       = alac_sample_rate(m->alac);
    m->channels          = alac_channels(m->alac);
    m->bit_depth         = alac_bit_depth(m->alac);
    m->frames_per_packet = alac_frames_per_packet(m->alac);
    if (m->channels == 0 || m->sample_rate == 0 || m->frames_per_packet == 0) {
        m4a_close(m); return false;
    }

    if (!m4a_build_tables(m, stbl_cs, stbl_ce)) { m4a_close(m); return false; }

    // Largest packet -> read buffer size.
    uint32_t maxsz = 0;
    for (uint32_t i = 0; i < m->sample_count; i++)
        if (m->sample_sizes[i] > maxsz) maxsz = m->sample_sizes[i];
    m->pkt_cap = maxsz;
    m->pkt_buf = (uint8_t *)malloc(maxsz ? maxsz : 1);

    // Native -> output conversion params.
    m->native_bytes = (m->bit_depth <= 16) ? 2 : (m->bit_depth <= 24) ? 3 : 4;
    m->shift_up     = (uint8_t)(32 - m->bit_depth);
    m->shift_down   = (uint8_t)(m->bit_depth - 16);

    // One-packet native scratch (also the inter-call leftover buffer).
    m->scratch = (uint8_t *)malloc((size_t)m->frames_per_packet * m->channels * 4);
    if (!m->pkt_buf || !m->scratch) { m4a_close(m); return false; }

    m->cur_sample    = 0;
    m->scratch_frames = 0;
    m->scratch_pos    = 0;

    // Fall back to filename handling happens in the caller; tags may be empty.
    m4a_parse_tags(m, moov_cs, moov_ce);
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
            uint32_t sz = m->sample_sizes[m->cur_sample];
            uint32_t off = m->sample_offsets[m->cur_sample];
            m->cur_sample++;
            if (sz == 0 || sz > m->pkt_cap) continue;
            if (f_lseek(m->file, (FSIZE_t)off) != FR_OK) break;
            UINT br = 0;
            if (f_read(m->file, m->pkt_buf, sz, &br) != FR_OK || br < sz) break;
            uint32_t frames = alac_decode_packet(m->alac, m->pkt_buf, sz, m->scratch);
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

// Seek to a PCM frame: map to the packet that contains it and discard the
// sub-packet remainder so the next pull starts mid-packet. ALAC packets are
// independent, so no decoder state needs resetting.
static bool m4a_seek_to_pcm_frame(m4a_t *m, uint64_t frame) {
    if (m->frames_per_packet == 0) return false;
    uint32_t pkt = (uint32_t)(frame / m->frames_per_packet);
    if (pkt >= m->sample_count) pkt = m->sample_count ? m->sample_count - 1 : 0;
    uint32_t into = (uint32_t)(frame - (uint64_t)pkt * m->frames_per_packet);

    m->cur_sample     = pkt;
    m->scratch_frames = 0;
    m->scratch_pos    = 0;
    if (into == 0) return true;

    // Decode the target packet and drop `into` frames so the cursor lands exactly.
    uint32_t sz  = m->sample_sizes[pkt];
    uint32_t off = m->sample_offsets[pkt];
    if (sz == 0 || sz > m->pkt_cap) return true;
    if (f_lseek(m->file, (FSIZE_t)off) != FR_OK) return false;
    UINT br = 0;
    if (f_read(m->file, m->pkt_buf, sz, &br) != FR_OK || br < sz) return false;
    uint32_t frames = alac_decode_packet(m->alac, m->pkt_buf, sz, m->scratch);
    m->cur_sample     = pkt + 1;
    m->scratch_frames = frames;
    m->scratch_pos    = (into < frames) ? into : frames;
    return true;
}

#endif // M4A_H

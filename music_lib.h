// music_lib.h — Album / Artist metadata library for the music browse layer.
//
// Phase 1 of docs/music-navigation.md. Owns everything that answers "which
// artist/album does this track belong to", and nothing about the UI:
//   * per-format tag readers (MP3 / FLAC / M4A), header-only, no decoder opened
//   * an "Artist - Title" filename parser that supplements missing tags
//   * interned artist/album group tables + pre-sorted membership rows
//   * the music_db.bin cache so the expensive scan happens once, ever
//
// Included from mp3.h (NOT main.c) after the playlist globals, because it needs
// g_playlist / g_track_crt / parse_id3v2 / mp3_name_cmp / basename_from_path.
//
// MEMORY: every allocation here goes through psram_malloc(), never malloc().
// The wrapped malloc is SRAM-first and only spills BIG blocks to PSRAM, so a
// 32 KB array WOULD be served from SRAM -- where ALAC runs with ~28 KB free and
// a 9 KB largest hole. See docs/music-navigation.md §8 finding A.
#pragma once

// Self-test hook: when 1, play_mp3_stream() builds the library once at launch
// and dumps it to UART. This is the phase-1 verification path and it BLOCKS for
// the length of a full scan (20-60 s on a big card), so it must stay 0 in any
// build you actually listen to music on. Phase 4 replaces it with the real
// lazy/on-demand build behind the Navigation menu row.
#define MUSIC_LIB_SELFTEST 0

// Companion to the above: ignore any existing music_db.bin and rebuild from
// scratch on every boot. This is how you exercise the SCAN + SAVE path
// repeatedly without pulling the card to delete the cache -- the bug that
// parked the video engine only reproduced on a boot that actually wrote the
// file, so "it worked the second time" is not evidence of anything.
// The file is not deleted, only bypassed: a failed scan still leaves the old
// cache intact on the card.
#define MUSIC_LIB_SELFTEST_FORCE_RESCAN 0

// ===================================================================
// Limits and layout
// ===================================================================
// Sized for MP3_MAX_TRACKS = 20000: a library that big runs ~1500-2000 albums
// and about as many artists (compilations add more), at ~20 B per pooled name.
// All of it is explicit-heap PSRAM (~170 KB of tables + pool); see the budget
// at SFE_PSRAM_EXPLICIT_BYTES. Raising these needs no cache-format change --
// music_db.bin only has to be <= the caps to load.
#define LIB_MAX_GROUPS      4096            // artists (and separately albums)
#define LIB_POOL_BYTES      (192u * 1024u)  // shared name string pool
#define LIB_NAME_MAX        64              // bytes per stored name, incl NUL
#define LIB_MAP_SLOTS       8192            // intern hash map (power of two, >= 2x groups)
#define LIB_SCRATCH_BYTES   (16u * 1024u)   // tag-parse scratch, reused per file
#define LIB_INVALID         0xFFFFu         // "unresolved" group id
#define LIB_POOL_INVALID    0xFFFFFFFFu

#define LIB_DB_FILE         "music_db.bin"
#define LIB_DB_TMP          "music_db.tmp"
#define LIB_DB_MAGIC        0x3142444Du     // 'MDB1'
#define LIB_DB_VERSION      2u          // v2 (phase 4.5): + mod stamp, + GC watermark
#define LIB_DB_CHUNK        (8u * 1024u)    // f_write chunk (watchdog pet per chunk)

// --- group/pool pressure: when to garbage-collect the tables (design §4.5.2) --
// Deleted albums keep their slot in g_lib_tab and their name in the pool
// forever: lib_build_groups() only HIDES count-0 groups, and group ids have to
// stay stable because the cache records point at them, so nothing incremental
// can compact them. Past the caps, lib_intern() returns LIB_INVALID and every
// new album silently becomes "Unknown", permanently. The exit is a full rebuild
// -- the phase 4 machinery, triggered by pressure instead of by the menu row.
#define LIB_GC_GROUP_HI     ((LIB_MAX_GROUPS * 3) / 4)      // 3072 of 4096
#define LIB_GC_POOL_HI      ((LIB_POOL_BYTES * 3u) / 4u)    // 144 KB of 192 KB
// ...but only once usage has GROWN this much since the last known-clean state.
// Without this a genuinely large library -- 800 real albums, no garbage at all
// -- would sit permanently over the high-water mark and rebuild itself from
// scratch on every single music launch, turning a 60-second scan into a
// permanent startup cost. The watermark below is written by every full rebuild,
// so right after one the delta is 0 and the trigger is armed but silent; it only
// fires again once this much NEW naming has accumulated on top, which is the
// only situation where a rebuild can plausibly reclaim anything.
#define LIB_GC_GROUP_DELTA  (LIB_MAX_GROUPS / 8)            // 512 groups
#define LIB_GC_POOL_DELTA   (LIB_POOL_BYTES / 8u)           // 24 KB of names

// Which group table a call refers to. Phase 2's mp3_nav_t maps onto this.
typedef enum { LIB_KIND_ALBUM = 0, LIB_KIND_ARTIST = 1, LIB_KIND_COUNT } lib_kind_t;

// Per-track resolution, parallel to g_playlist. 8 B x 20000 = 160 KB.
// path_hash/crt are NOT here on purpose: they are match keys that live in the
// cache file and in a temporary map that is freed once resolution finishes.
typedef struct {
    uint16_t artist_id;      // index into g_lib_artists, LIB_INVALID = unresolved
    uint16_t album_id;       // index into g_lib_albums,  LIB_INVALID = unresolved
    uint16_t track_no;       // (disc << 8) | track, 0 = untagged (sorts last)
    uint16_t _pad;
} lib_entry_t;

// A group (one artist or one album). count/first describe its slice of the
// membership row array and are recomputed on every build, never trusted from
// the cache file.
typedef struct {
    uint32_t name_off;       // offset into the string pool
    uint16_t count;
    uint16_t first;
} lib_group_t;

// On-disk record, one per track. Deliberately 4-byte-aligned throughout (the
// 64-bit hash is split in halves) so sizeof() is exactly 24 with no implicit
// padding to reason about across compilers.
//
// crt AND mod are both match keys (v2, design §4.5.1). Creation alone misses a
// tag edited in place; modification alone would miss nothing in practice but
// costs nothing to pair, and together they mean "this is the same bytes we read
// last time" for every way a file can change on a computer.
typedef struct {
    uint32_t hash_lo, hash_hi;   // FNV-1a 64 over the full path
    uint32_t crt;                // FAT creation stamp     (g_track_crt)
    uint32_t mod;                // FAT modification stamp (g_track_mod)
    uint16_t artist_id, album_id, track_no, _pad;
} lib_rec_t;

typedef struct {
    uint32_t magic, version;
    uint32_t track_count;
    uint32_t pool_bytes;
    uint16_t artist_count, album_count;
    uint16_t _pad[2];
    // v2: table/pool usage as of the last FULL rebuild -- the "known clean"
    // watermark the §4.5.2 pressure check measures growth against.
    uint32_t gc_pool;
    uint16_t gc_artists, gc_albums;
} lib_db_hdr_t;

// ===================================================================
// State
// ===================================================================
static lib_entry_t *g_lib_entries = NULL;    // [MP3_MAX_TRACKS]
static lib_group_t *g_lib_tab[LIB_KIND_COUNT]  = { NULL, NULL };
static uint16_t     g_lib_tab_n[LIB_KIND_COUNT] = { 0, 0 };
static uint16_t    *g_lib_map[LIB_KIND_COUNT]  = { NULL, NULL };  // name hash -> id+1
static uint16_t    *g_lib_rows[LIB_KIND_COUNT] = { NULL, NULL };  // grouped track indices
static uint16_t    *g_lib_order[LIB_KIND_COUNT]= { NULL, NULL };  // display order -> id
static uint16_t     g_lib_order_n[LIB_KIND_COUNT] = { 0, 0 };     // non-empty groups
static uint16_t     g_lib_unknown[LIB_KIND_COUNT] = { LIB_INVALID, LIB_INVALID };

static char     *g_lib_pool     = NULL;
static uint32_t  g_lib_pool_use = 0;
static uint8_t  *g_lib_scratch  = NULL;

// §4.5.2 compaction watermark: table/pool usage the last time the library was
// built from scratch, i.e. the last point at which we know there was no dead
// weight in the tables. Carried through the cache file across boots; refreshed
// by lib_cache_save() whenever the build that preceded it was a full one.
static uint32_t s_lib_gc_pool    = 0;
static uint16_t s_lib_gc_artists = 0;
static uint16_t s_lib_gc_albums  = 0;
static bool     s_lib_full_build = true;   // no cache loaded yet == built from scratch

static bool g_lib_ready   = false;   // structures allocated
static bool g_lib_built   = false;   // groups + rows valid (safe to browse)
static int  g_lib_pending = 0;       // tracks still needing an SD read
static int  s_lib_scan_cursor = 0;   // forward-only scan position; reset on resolve

// ===================================================================
// Small helpers
// ===================================================================
static inline uint32_t lib_rd_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  |  (uint32_t)p[3];
}
static inline uint32_t lib_rd_le32(const uint8_t *p) {
    return ((uint32_t)p[3] << 24) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[1] << 8)  |  (uint32_t)p[0];
}
static inline uint16_t lib_rd_be16(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

// FNV-1a 64 over the exact path bytes. 64-bit because a 32-bit hash across
// 4096 tracks has a ~0.2% chance of a collision somewhere, and a collision
// shows one song under another song's artist.
static uint64_t lib_hash_path(const char *s) {
    uint64_t h = 1469598103934665603ULL;
    while (*s) { h ^= (uint8_t)*s++; h *= 1099511628211ULL; }
    return h;
}

// Case-insensitive FNV-1a 32 for name dedupe ("drake" == "Drake").
static uint32_t lib_hash_name(const char *s) {
    uint32_t h = 2166136261u;
    while (*s) {
        char c = *s++;
        if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
        h ^= (uint8_t)c; h *= 16777619u;
    }
    return h;
}

static int lib_casecmp(const char *a, const char *b) {
    for (;;) {
        char ca = *a++, cb = *b++;
        if (ca >= 'A' && ca <= 'Z') ca = (char)(ca + 32);
        if (cb >= 'A' && cb <= 'Z') cb = (char)(cb + 32);
        if (ca != cb) return (int)(unsigned char)ca - (int)(unsigned char)cb;
        if (!ca) return 0;
    }
}

// Trim leading/trailing ASCII whitespace in place.
static void lib_trim(char *s) {
    if (!s) return;
    char *p = s;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (p != s) memmove(s, p, strlen(p) + 1);
    size_t n = strlen(s);
    while (n > 0) {
        char c = s[n - 1];
        if (c != ' ' && c != '\t' && c != '\r' && c != '\n') break;
        s[--n] = '\0';
    }
}

static void lib_copy_name(char *dst, const char *src) {
    if (!dst) return;
    dst[0] = '\0';
    if (!src) return;
    size_t n = strlen(src);
    if (n >= LIB_NAME_MAX) n = LIB_NAME_MAX - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
    lib_trim(dst);
}

static const char *lib_str(uint32_t off) {
    if (!g_lib_pool || off == LIB_POOL_INVALID || off >= g_lib_pool_use) return "";
    return g_lib_pool + off;
}

// Parse a leading decimal ("12", "3/15") -> 12. 0 when there is no number.
static uint16_t lib_parse_num(const char *s) {
    if (!s) return 0;
    while (*s == ' ') s++;
    uint32_t v = 0;
    bool any = false;
    while (*s >= '0' && *s <= '9') { v = v * 10 + (uint32_t)(*s++ - '0'); any = true; if (v > 9999) break; }
    return any ? (uint16_t)(v > 0xFFFF ? 0xFFFF : v) : 0;
}

// Pack disc/track into the sort key. Track 0 stays 0 = "untagged, sorts last";
// a missing disc counts as 1 so single-disc albums share a high byte with
// albums that do label disc 1.
static uint16_t lib_pack_trackno(uint16_t disc, uint16_t track) {
    if (track == 0) return 0;
    if (track > 255) track = 255;
    if (disc == 0)   disc = 1;
    if (disc > 255)  disc = 255;
    return (uint16_t)((disc << 8) | track);
}

// ===================================================================
// String pool + group interning
// ===================================================================
static uint32_t lib_pool_put(const char *s) {
    if (!g_lib_pool || !s) return LIB_POOL_INVALID;
    size_t n = strlen(s);
    if (n >= LIB_NAME_MAX) n = LIB_NAME_MAX - 1;
    if (g_lib_pool_use + n + 1 > LIB_POOL_BYTES) return LIB_POOL_INVALID;
    uint32_t off = g_lib_pool_use;
    memcpy(g_lib_pool + off, s, n);
    g_lib_pool[off + n] = '\0';
    g_lib_pool_use += (uint32_t)(n + 1);
    return off;
}

// Find-or-create a group by name. Case-insensitive match, first-seen spelling
// kept for display. Returns LIB_INVALID if the table or pool is full.
static uint16_t lib_intern(lib_kind_t kind, const char *name) {
    if (!g_lib_tab[kind] || !g_lib_map[kind] || !name || !name[0]) return LIB_INVALID;

    // Normalize FIRST. The hash, the comparison and the stored spelling must all
    // see the same bytes, or "Drake" and "Drake " become two artists in the list
    // -- ID3 pads text frames with spaces often enough for that to be routine.
    char key[LIB_NAME_MAX];
    lib_copy_name(key, name);
    if (!key[0]) return LIB_INVALID;
    name = key;

    uint32_t h = lib_hash_name(name);
    uint32_t slot = h & (LIB_MAP_SLOTS - 1);
    for (uint32_t probe = 0; probe < LIB_MAP_SLOTS; probe++) {
        uint16_t v = g_lib_map[kind][slot];
        if (v == 0) {
            // Empty slot -> new group.
            if (g_lib_tab_n[kind] >= LIB_MAX_GROUPS) return LIB_INVALID;
            uint32_t off = lib_pool_put(name);
            if (off == LIB_POOL_INVALID) return LIB_INVALID;
            uint16_t id = g_lib_tab_n[kind]++;
            g_lib_tab[kind][id].name_off = off;
            g_lib_tab[kind][id].count    = 0;
            g_lib_tab[kind][id].first    = 0;
            g_lib_map[kind][slot] = (uint16_t)(id + 1);
            return id;
        }
        uint16_t id = (uint16_t)(v - 1);
        if (lib_casecmp(lib_str(g_lib_tab[kind][id].name_off), name) == 0)
            return id;
        slot = (slot + 1) & (LIB_MAP_SLOTS - 1);
    }
    return LIB_INVALID;
}

// Rebuild the intern maps from the group tables. Used after loading the cache,
// so newly scanned files dedupe against names that came off the card.
static void lib_reindex_maps(void) {
    for (int k = 0; k < LIB_KIND_COUNT; k++) {
        if (!g_lib_map[k] || !g_lib_tab[k]) continue;
        memset(g_lib_map[k], 0, LIB_MAP_SLOTS * sizeof(uint16_t));
        for (uint16_t id = 0; id < g_lib_tab_n[k]; id++) {
            const char *nm = lib_str(g_lib_tab[k][id].name_off);
            if (!nm[0]) continue;
            uint32_t slot = lib_hash_name(nm) & (LIB_MAP_SLOTS - 1);
            for (uint32_t probe = 0; probe < LIB_MAP_SLOTS; probe++) {
                if (g_lib_map[k][slot] == 0) { g_lib_map[k][slot] = (uint16_t)(id + 1); break; }
                slot = (slot + 1) & (LIB_MAP_SLOTS - 1);
            }
        }
    }
}

static const char *lib_unknown_name(lib_kind_t kind) {
    return (kind == LIB_KIND_ARTIST) ? "Unknown Artist" : "Unknown Album";
}

static uint16_t lib_unknown_id(lib_kind_t kind) {
    if (g_lib_unknown[kind] == LIB_INVALID)
        g_lib_unknown[kind] = lib_intern(kind, lib_unknown_name(kind));
    return g_lib_unknown[kind];
}

// ===================================================================
// Filename parsing — the "Drake - Song.mp3" case
// ===================================================================

// Length of a leading track-number prefix ("01 - ", "03. ", "7) ", "12_"),
// or 0 when there isn't one. Requires a real separator after the digits, so
// "50 Cent - In Da Club" and "2Pac - Changes" are left alone.
static size_t lib_tracknum_prefix(const char *s, uint16_t *num_out) {
    size_t i = 0;
    uint32_t v = 0;
    while (i < 3 && s[i] >= '0' && s[i] <= '9') { v = v * 10 + (uint32_t)(s[i] - '0'); i++; }
    if (i == 0) return 0;
    size_t j = i;
    while (s[j] == ' ') j++;
    if (s[j] != '-' && s[j] != '.' && s[j] != '_' && s[j] != ')') return 0;
    j++;
    while (s[j] == ' ') j++;
    if (!s[j]) return 0;                 // nothing left after the prefix
    if (num_out) *num_out = (uint16_t)v;
    return j;
}

// Find the artist/title separator: " - ", " <en dash> ", " <em dash> ", "_-_".
// Returns the offset of the separator and its length, or 0 length if none.
static size_t lib_find_separator(const char *s, size_t *sep_len) {
    for (size_t i = 0; s[i]; i++) {
        if (s[i] == ' ' && s[i + 1] == '-' && s[i + 2] == ' ') { *sep_len = 3; return i; }
        if (s[i] == '_' && s[i + 1] == '-' && s[i + 2] == '_') { *sep_len = 3; return i; }
        // UTF-8 en dash E2 80 93 / em dash E2 80 94, space-padded
        if (s[i] == ' ' && (uint8_t)s[i + 1] == 0xE2 && (uint8_t)s[i + 2] == 0x80 &&
            ((uint8_t)s[i + 3] == 0x93 || (uint8_t)s[i + 3] == 0x94) && s[i + 4] == ' ') {
            *sep_len = 5; return i;
        }
    }
    *sep_len = 0;
    return 0;
}

// Derive artist/title/track from the filename. Only ever used to fill in what
// the tags didn't provide -- tags always win.
static void lib_parse_filename(const char *path,
                               char *artist, char *title, uint16_t *track_no)
{
    if (artist) artist[0] = '\0';
    if (title)  title[0]  = '\0';

    char base[LIB_NAME_MAX * 2];
    const char *bn = basename_from_path(path);
    size_t n = strlen(bn);
    // Drop the extension (last dot, if it isn't the first character).
    const char *dot = strrchr(bn, '.');
    if (dot && dot != bn) n = (size_t)(dot - bn);
    if (n >= sizeof(base)) n = sizeof(base) - 1;
    memcpy(base, bn, n);
    base[n] = '\0';

    // Leading track number: consume it, and adopt it if the tags had none.
    uint16_t fn_track = 0;
    size_t skip = lib_tracknum_prefix(base, &fn_track);
    const char *body = base + skip;
    if (track_no && *track_no == 0 && fn_track > 0)
        *track_no = lib_pack_trackno(1, fn_track);

    size_t sep_len = 0;
    size_t sep = lib_find_separator(body, &sep_len);
    if (sep_len == 0 || sep == 0) {
        // No separator (or nothing to the left of it): title only, no artist.
        lib_copy_name(title, body);
        return;
    }

    char left[LIB_NAME_MAX];
    size_t ln = sep;
    if (ln >= sizeof(left)) ln = sizeof(left) - 1;
    memcpy(left, body, ln);
    left[ln] = '\0';
    lib_trim(left);

    if (left[0] == '\0') { lib_copy_name(title, body); return; }

    lib_copy_name(artist, left);
    lib_copy_name(title, body + sep + sep_len);
}

// ===================================================================
// Per-format tag readers. Header-only: no decoder is ever opened.
// The 16 KB scratch is PSRAM (see the file header) because these run with a
// decoder live, where the largest SRAM hole can be ~9 KB.
// ===================================================================

// --- MP3: ID3v2 text frames, ID3v1 fallback -------------------------
static void lib_tags_mp3(FIL *f, char *artist, char *album, uint16_t *track_no) {
    uint8_t hdr[10];
    UINT br = 0;

    if (f_lseek(f, 0) == FR_OK && f_read(f, hdr, 10, &br) == FR_OK && br == 10 &&
        hdr[0] == 'I' && hdr[1] == 'D' && hdr[2] == '3') {

        uint32_t tag_sz = ((uint32_t)(hdr[6] & 0x7F) << 21) |
                          ((uint32_t)(hdr[7] & 0x7F) << 14) |
                          ((uint32_t)(hdr[8] & 0x7F) <<  7) |
                           (uint32_t)(hdr[9] & 0x7F);
        uint32_t want = 10 + tag_sz;
        if (want > LIB_SCRATCH_BYTES) want = LIB_SCRATCH_BYTES;

        if (g_lib_scratch && f_lseek(f, 0) == FR_OK &&
            f_read(f, g_lib_scratch, want, &br) == FR_OK && br >= 10) {

            mp3_tags_t t;
            memset(&t, 0, sizeof(t));
            parse_id3v2(g_lib_scratch, br, &t);
            lib_copy_name(artist, t.artist);
            lib_copy_name(album,  t.album);
            if (t.track[0]) {
                uint16_t disc = t.disc[0] ? lib_parse_num(t.disc) : 1;
                *track_no = lib_pack_trackno(disc, lib_parse_num(t.track));
            }
        }
    }

    if (artist[0] && album[0]) return;

    // ID3v1: last 128 bytes. Track number is byte 126 when byte 125 is 0.
    FSIZE_t sz = f_size(f);
    if (sz < 128) return;
    uint8_t v1[128];
    if (f_lseek(f, sz - 128) != FR_OK) return;
    if (f_read(f, v1, 128, &br) != FR_OK || br != 128) return;
    if (memcmp(v1, "TAG", 3) != 0) return;

    mp3_tags_t t;
    memset(&t, 0, sizeof(t));
    parse_id3v1(v1, 128, &t);
    if (!artist[0]) lib_copy_name(artist, t.artist);
    if (!album[0])  lib_copy_name(album,  t.album);
    if (*track_no == 0 && v1[125] == 0 && v1[126] != 0)
        *track_no = lib_pack_trackno(1, v1[126]);
}

// --- FLAC: walk metadata blocks to VORBIS_COMMENT -------------------
// PICTURE/PADDING blocks are skipped by length so album art is never read.
static void lib_tags_flac(FIL *f, char *artist, char *album, uint16_t *track_no) {
    uint8_t hdr[4];
    UINT br = 0;
    if (f_lseek(f, 0) != FR_OK) return;
    if (f_read(f, hdr, 4, &br) != FR_OK || br != 4) return;
    if (memcmp(hdr, "fLaC", 4) != 0) return;

    for (int guard = 0; guard < 64; guard++) {
        uint8_t bh[4];
        if (f_read(f, bh, 4, &br) != FR_OK || br != 4) return;
        bool     last = (bh[0] & 0x80) != 0;
        uint8_t  type = bh[0] & 0x7F;
        uint32_t blen = ((uint32_t)bh[1] << 16) | ((uint32_t)bh[2] << 8) | bh[3];

        if (type == 4 && g_lib_scratch) {           // VORBIS_COMMENT
            uint32_t want = (blen > LIB_SCRATCH_BYTES) ? LIB_SCRATCH_BYTES : blen;
            if (f_read(f, g_lib_scratch, want, &br) != FR_OK || br < 8) return;

            const uint8_t *p   = g_lib_scratch;
            const uint8_t *end = g_lib_scratch + br;
            uint32_t vlen = lib_rd_le32(p); p += 4;
            if (vlen > (uint32_t)(end - p)) return;
            p += vlen;                               // skip vendor string
            if (end - p < 4) return;
            uint32_t count = lib_rd_le32(p); p += 4;

            uint16_t disc = 0, trk = 0;
            char val[LIB_NAME_MAX];
            for (uint32_t i = 0; i < count && (size_t)(end - p) >= 4; i++) {
                uint32_t clen = lib_rd_le32(p); p += 4;
                if (clen > (uint32_t)(end - p)) return;
                const char *c = (const char *)p;
                if (!artist[0]) flac_vorbis_copy_tag(c, clen, "artist", artist, LIB_NAME_MAX);
                if (!album[0])  flac_vorbis_copy_tag(c, clen, "album",  album,  LIB_NAME_MAX);
                val[0] = '\0';
                flac_vorbis_copy_tag(c, clen, "tracknumber", val, sizeof(val));
                if (val[0]) trk = lib_parse_num(val);
                val[0] = '\0';
                flac_vorbis_copy_tag(c, clen, "discnumber", val, sizeof(val));
                if (val[0]) disc = lib_parse_num(val);
                p += clen;
            }
            lib_trim(artist);
            lib_trim(album);
            if (*track_no == 0 && trk > 0) *track_no = lib_pack_trackno(disc, trk);
            return;
        }

        if (last) return;
        if (f_lseek(f, f_tell(f) + blen) != FR_OK) return;
    }
}

// --- M4A: minimal moov/udta/meta/ilst atom walk ---------------------
// Deliberately NOT m4a_open(): that allocates packet buffers, stsc tables and a
// seek-anchor index we have no use for here.
//
// Returns true and sets *body_off/*body_end when `want` is found among the
// atoms spanning [off, end).
static bool lib_m4a_find(FIL *f, uint32_t off, uint32_t end, const char *want,
                         uint32_t *body_off, uint32_t *body_end)
{
    uint8_t ah[8];
    UINT br = 0;
    while (off + 8 <= end) {
        if (f_lseek(f, off) != FR_OK) return false;
        if (f_read(f, ah, 8, &br) != FR_OK || br != 8) return false;

        uint64_t sz   = lib_rd_be32(ah);
        uint32_t hlen = 8;
        if (sz == 1) {                       // 64-bit largesize follows the type
            uint8_t big[8];
            if (f_read(f, big, 8, &br) != FR_OK || br != 8) return false;
            sz = ((uint64_t)lib_rd_be32(big) << 32) | lib_rd_be32(big + 4);
            hlen = 16;
        } else if (sz == 0) {                // extends to the end of the parent
            sz = end - off;
        }
        if (sz < hlen || off + sz > (uint64_t)end) return false;

        if (memcmp(ah + 4, want, 4) == 0) {
            *body_off = off + hlen;
            *body_end = off + (uint32_t)sz;
            return true;
        }
        off += (uint32_t)sz;
    }
    return false;
}

static void lib_tags_m4a(FIL *f, char *artist, char *album, uint16_t *track_no) {
    uint32_t fsz = (uint32_t)f_size(f);
    uint32_t moov_o, moov_e, udta_o, udta_e, meta_o, meta_e, ilst_o, ilst_e;

    if (!lib_m4a_find(f, 0, fsz, "moov", &moov_o, &moov_e)) return;
    if (!lib_m4a_find(f, moov_o, moov_e, "udta", &udta_o, &udta_e)) return;
    if (!lib_m4a_find(f, udta_o, udta_e, "meta", &meta_o, &meta_e)) return;
    // 'meta' is a FullBox: 4 bytes of version/flags before its children.
    if (meta_o + 4 > meta_e) return;
    if (!lib_m4a_find(f, meta_o + 4, meta_e, "ilst", &ilst_o, &ilst_e)) return;

    uint32_t want = ilst_e - ilst_o;
    if (want > LIB_SCRATCH_BYTES) want = LIB_SCRATCH_BYTES;
    if (!g_lib_scratch || f_lseek(f, ilst_o) != FR_OK) return;
    UINT br = 0;
    if (f_read(f, g_lib_scratch, want, &br) != FR_OK || br < 8) return;

    const uint8_t *p = g_lib_scratch, *end = g_lib_scratch + br;
    uint16_t disc = 0, trk = 0;

    while ((size_t)(end - p) >= 8) {
        uint32_t isz = lib_rd_be32(p);
        if (isz < 8 || isz > (uint32_t)(end - p)) break;
        const uint8_t *itype = p + 4;
        const uint8_t *d = p + 8, *iend = p + isz;

        // Each item wraps its value in a 'data' atom:
        // [size][data][4 version/flags][4 reserved][payload]
        while ((size_t)(iend - d) >= 8) {
            uint32_t dsz = lib_rd_be32(d);
            if (dsz < 8 || dsz > (uint32_t)(iend - d)) break;
            if (memcmp(d + 4, "data", 4) == 0 && dsz >= 16) {
                const uint8_t *val = d + 16;
                uint32_t vlen = dsz - 16;

                if (memcmp(itype, "trkn", 4) == 0) {
                    if (vlen >= 4) trk = lib_rd_be16(val + 2);
                } else if (memcmp(itype, "disk", 4) == 0) {
                    if (vlen >= 4) disc = lib_rd_be16(val + 2);
                } else {
                    char tmp[LIB_NAME_MAX];
                    uint32_t n = (vlen >= LIB_NAME_MAX) ? (LIB_NAME_MAX - 1) : vlen;
                    memcpy(tmp, val, n);
                    tmp[n] = '\0';
                    // "\xA9ART" / "\xA9alb" -- the 0xA9 copyright-sign prefix.
                    if (itype[0] == 0xA9 && memcmp(itype + 1, "ART", 3) == 0) {
                        if (!artist[0]) lib_copy_name(artist, tmp);
                    } else if (memcmp(itype, "aART", 4) == 0) {
                        if (!artist[0]) lib_copy_name(artist, tmp);   // album artist
                    } else if (itype[0] == 0xA9 && memcmp(itype + 1, "alb", 3) == 0) {
                        if (!album[0]) lib_copy_name(album, tmp);
                    }
                }
                break;
            }
            d += dsz;
        }
        p += isz;
    }

    if (*track_no == 0 && trk > 0) *track_no = lib_pack_trackno(disc, trk);
}

// Resolve one track's artist/album/track from tags, then filename, then
// "Unknown". Opens and closes the file itself; SD must already be mounted.
static void lib_read_meta(const char *path,
                          char *artist, char *album, uint16_t *track_no)
{
    artist[0] = '\0';
    album[0]  = '\0';
    *track_no = 0;

    FIL f;
    if (f_open(&f, path, FA_READ) == FR_OK) {
        if      (has_mp3_extension(path))  lib_tags_mp3(&f, artist, album, track_no);
        else if (has_flac_extension(path)) lib_tags_flac(&f, artist, album, track_no);
        else if (has_m4a_extension(path))  lib_tags_m4a(&f, artist, album, track_no);
        // WAV carries no usable tags in practice -> filename only, which is
        // also what playback shows for it.
        f_close(&f);
    }

    if (!artist[0]) {
        char fn_artist[LIB_NAME_MAX], fn_title[LIB_NAME_MAX];
        lib_parse_filename(path, fn_artist, fn_title, track_no);
        if (fn_artist[0]) lib_copy_name(artist, fn_artist);
    } else if (*track_no == 0) {
        // Tagged artist but no track number: the filename may still carry one.
        char fn_artist[LIB_NAME_MAX], fn_title[LIB_NAME_MAX];
        lib_parse_filename(path, fn_artist, fn_title, track_no);
    }
}

// ===================================================================
// Allocation / teardown
// ===================================================================
static void lib_free(void) {
    if (g_lib_entries) { psram_free(g_lib_entries); g_lib_entries = NULL; }
    if (g_lib_pool)    { psram_free(g_lib_pool);    g_lib_pool    = NULL; }
    if (g_lib_scratch) { psram_free(g_lib_scratch); g_lib_scratch = NULL; }
    for (int k = 0; k < LIB_KIND_COUNT; k++) {
        if (g_lib_tab[k])   { psram_free(g_lib_tab[k]);   g_lib_tab[k]   = NULL; }
        if (g_lib_map[k])   { psram_free(g_lib_map[k]);   g_lib_map[k]   = NULL; }
        if (g_lib_rows[k])  { psram_free(g_lib_rows[k]);  g_lib_rows[k]  = NULL; }
        if (g_lib_order[k]) { psram_free(g_lib_order[k]); g_lib_order[k] = NULL; }
        g_lib_tab_n[k]   = 0;
        g_lib_unknown[k] = LIB_INVALID;
    }
    g_lib_pool_use = 0;
    g_lib_ready = g_lib_built = false;
    g_lib_pending = 0;
}

static bool lib_init(void) {
    if (g_lib_ready) return true;

    // Finding A: refuse to run rather than silently allocate out of SRAM.
    // psram_malloc() falls back to the SRAM-first wrapped malloc when no
    // explicit heap was carved (USE_I2S_32BIT not seen in sfe_pico_alloc.c),
    // which is exactly the failure this check exists to make loud.
    size_t pool_sz = psram_explicit_size();
    if (pool_sz == 0) {
        printf("[LIB] no explicit PSRAM heap (USE_I2S_32BIT off or carve missing) "
               "- Albums/Artists unavailable\n");
        return false;
    }
    printf("[LIB] PSRAM pool %u/%u bytes used before init\n",
           (unsigned)psram_explicit_used(), (unsigned)pool_sz);

    g_lib_entries = (lib_entry_t *)psram_malloc(sizeof(lib_entry_t) * MP3_MAX_TRACKS);
    g_lib_pool    = (char *)psram_malloc(LIB_POOL_BYTES);
    g_lib_scratch = (uint8_t *)psram_malloc(LIB_SCRATCH_BYTES);
    bool ok = (g_lib_entries && g_lib_pool && g_lib_scratch);

    for (int k = 0; k < LIB_KIND_COUNT && ok; k++) {
        g_lib_tab[k]   = (lib_group_t *)psram_malloc(sizeof(lib_group_t) * LIB_MAX_GROUPS);
        g_lib_map[k]   = (uint16_t *)psram_malloc(sizeof(uint16_t) * LIB_MAP_SLOTS);
        g_lib_rows[k]  = (uint16_t *)psram_malloc(sizeof(uint16_t) * MP3_MAX_TRACKS);
        g_lib_order[k] = (uint16_t *)psram_malloc(sizeof(uint16_t) * LIB_MAX_GROUPS);
        ok = ok && g_lib_tab[k] && g_lib_map[k] && g_lib_rows[k] && g_lib_order[k];
        if (ok) memset(g_lib_map[k], 0, sizeof(uint16_t) * LIB_MAP_SLOTS);
    }

    if (!ok) {
        printf("[LIB] PSRAM alloc failed - Albums/Artists unavailable\n");
        lib_free();
        return false;
    }

    memset(g_lib_entries, 0xFF, sizeof(lib_entry_t) * MP3_MAX_TRACKS);  // all unresolved
    g_lib_pool_use = 0;
    g_lib_ready    = true;
    g_lib_built    = false;
    printf("[LIB] init ok (%u KB PSRAM)\n",
           (unsigned)((sizeof(lib_entry_t) * MP3_MAX_TRACKS + LIB_POOL_BYTES +
                       LIB_SCRATCH_BYTES +
                       LIB_KIND_COUNT * (sizeof(lib_group_t) * LIB_MAX_GROUPS +
                                         sizeof(uint16_t) * LIB_MAP_SLOTS +
                                         sizeof(uint16_t) * MP3_MAX_TRACKS +
                                         sizeof(uint16_t) * LIB_MAX_GROUPS)) / 1024));
    return true;
}

// ===================================================================
// Group membership build (counts -> slices -> fill -> sort)
// ===================================================================
static lib_kind_t s_lib_sort_kind;      // qsort context (single-threaded)

static int lib_row_cmp(const void *a, const void *b) {
    uint16_t ia = *(const uint16_t *)a, ib = *(const uint16_t *)b;
    const lib_entry_t *ea = &g_lib_entries[ia], *eb = &g_lib_entries[ib];

    // Inside an artist, group by album first so an artist's records stay whole.
    if (s_lib_sort_kind == LIB_KIND_ARTIST && ea->album_id != eb->album_id) {
        const char *na = (ea->album_id < g_lib_tab_n[LIB_KIND_ALBUM])
                       ? lib_str(g_lib_tab[LIB_KIND_ALBUM][ea->album_id].name_off) : "";
        const char *nb = (eb->album_id < g_lib_tab_n[LIB_KIND_ALBUM])
                       ? lib_str(g_lib_tab[LIB_KIND_ALBUM][eb->album_id].name_off) : "";
        int c = lib_casecmp(na, nb);
        if (c) return c;
    }

    // Untagged (0) sorts after every numbered track.
    uint32_t ta = ea->track_no ? ea->track_no : 0xFFFFu;
    uint32_t tb = eb->track_no ? eb->track_no : 0xFFFFu;
    if (ta != tb) return (ta < tb) ? -1 : 1;

    return mp3_name_cmp(g_playlist[ia], g_playlist[ib]);
}

static int lib_order_cmp(const void *a, const void *b) {
    uint16_t ia = *(const uint16_t *)a, ib = *(const uint16_t *)b;
    // "Unknown ..." is pinned to the bottom of the list.
    bool ua = (ia == g_lib_unknown[s_lib_sort_kind]);
    bool ub = (ib == g_lib_unknown[s_lib_sort_kind]);
    if (ua != ub) return ua ? 1 : -1;
    return lib_casecmp(lib_str(g_lib_tab[s_lib_sort_kind][ia].name_off),
                       lib_str(g_lib_tab[s_lib_sort_kind][ib].name_off));
}

static void lib_build_groups(void) {
    if (!g_lib_ready) return;

    for (int k = 0; k < LIB_KIND_COUNT; k++) {
        lib_kind_t kind = (lib_kind_t)k;

        for (uint16_t g = 0; g < g_lib_tab_n[k]; g++) {
            g_lib_tab[k][g].count = 0;
            g_lib_tab[k][g].first = 0;
        }

        // Pass 1: count.
        for (int i = 0; i < g_track_count; i++) {
            uint16_t id = (kind == LIB_KIND_ARTIST) ? g_lib_entries[i].artist_id
                                                    : g_lib_entries[i].album_id;
            if (id < g_lib_tab_n[k] && g_lib_tab[k][id].count < 0xFFFF)
                g_lib_tab[k][id].count++;
        }

        // Pass 2: prefix sums -> slice starts.
        uint32_t run = 0;
        for (uint16_t g = 0; g < g_lib_tab_n[k]; g++) {
            g_lib_tab[k][g].first = (uint16_t)run;
            run += g_lib_tab[k][g].count;
        }

        // Pass 3: fill. `count` is reset to 0 and reused as the per-slice fill
        // cursor; by the end of the pass it has counted back up to exactly the
        // same value, so `first`/`count` describe the slice correctly.
        for (uint16_t g = 0; g < g_lib_tab_n[k]; g++)
            g_lib_tab[k][g].count = 0;
        for (int i = 0; i < g_track_count; i++) {
            uint16_t id = (kind == LIB_KIND_ARTIST) ? g_lib_entries[i].artist_id
                                                    : g_lib_entries[i].album_id;
            if (id >= g_lib_tab_n[k]) continue;
            uint32_t at = (uint32_t)g_lib_tab[k][id].first + g_lib_tab[k][id].count;
            if (at < (uint32_t)MP3_MAX_TRACKS) {
                g_lib_rows[k][at] = (uint16_t)i;
                g_lib_tab[k][id].count++;
            }
        }

        // Pass 4: sort inside each slice.
        s_lib_sort_kind = kind;
        for (uint16_t g = 0; g < g_lib_tab_n[k]; g++) {
            if (g_lib_tab[k][g].count > 1)
                qsort(&g_lib_rows[k][g_lib_tab[k][g].first],
                      g_lib_tab[k][g].count, sizeof(uint16_t), lib_row_cmp);
            watchdog_update();
        }

        // Display order: name A->Z, "Unknown ..." last. Ids stay stable (the
        // cache file references them); only this order array is derived.
        uint16_t n_disp = 0;
        for (uint16_t g = 0; g < g_lib_tab_n[k]; g++)
            if (g_lib_tab[k][g].count > 0) g_lib_order[k][n_disp++] = g;
        if (n_disp > 1)
            qsort(g_lib_order[k], n_disp, sizeof(uint16_t), lib_order_cmp);
        g_lib_order_n[k] = n_disp;
    }

    g_lib_built = true;
}

// ===================================================================
// Cache file (music_db.bin)
//
// Records are keyed by PATH HASH, never by playlist index: indices shift
// whenever the Sort pref flips or a file is added, so an index-keyed cache
// would force a full rescan on every Sort toggle. See §1.3 of the design doc.
// ===================================================================

// Temporary match structures, alive only for the duration of a cache load.
static lib_rec_t *s_lib_recs     = NULL;
static uint16_t  *s_lib_rec_map  = NULL;   // open-addressed: slot -> rec index+1
static uint32_t   s_lib_rec_n    = 0;
static uint32_t   s_lib_rec_slots = 0;

static void lib_match_free(void) {
    if (s_lib_recs)    { psram_free(s_lib_recs);    s_lib_recs = NULL; }
    if (s_lib_rec_map) { psram_free(s_lib_rec_map); s_lib_rec_map = NULL; }
    s_lib_rec_n = s_lib_rec_slots = 0;
}

static uint32_t lib_next_pow2(uint32_t v) {
    uint32_t p = 16;
    while (p < v) p <<= 1;
    return p;
}

// Read music_db.bin into the live group tables + a temporary record map.
// Returns false when there is no usable cache (every track then needs a scan).
static bool lib_cache_load(void) {
    if (!g_lib_ready) return false;

    FIL f;
    UINT br = 0;
    if (f_open(&f, LIB_DB_FILE, FA_READ) != FR_OK) {
        s_lib_full_build = true;       // no cache at all: everything is scanned
        return false;
    }

    lib_db_hdr_t hdr;
    bool ok = (f_read(&f, &hdr, sizeof(hdr), &br) == FR_OK && br == sizeof(hdr) &&
               hdr.magic == LIB_DB_MAGIC && hdr.version == LIB_DB_VERSION &&
               hdr.artist_count <= LIB_MAX_GROUPS && hdr.album_count <= LIB_MAX_GROUPS &&
               hdr.pool_bytes <= LIB_POOL_BYTES &&
               hdr.track_count <= (uint32_t)MP3_MAX_TRACKS);

    if (ok) {
        ok = (f_read(&f, g_lib_tab[LIB_KIND_ARTIST],
                     sizeof(lib_group_t) * hdr.artist_count, &br) == FR_OK &&
              br == sizeof(lib_group_t) * hdr.artist_count);
    }
    if (ok) {
        ok = (f_read(&f, g_lib_tab[LIB_KIND_ALBUM],
                     sizeof(lib_group_t) * hdr.album_count, &br) == FR_OK &&
              br == sizeof(lib_group_t) * hdr.album_count);
    }
    if (ok && hdr.pool_bytes) {
        ok = (f_read(&f, g_lib_pool, hdr.pool_bytes, &br) == FR_OK &&
              br == hdr.pool_bytes);
    }

    if (ok && hdr.track_count) {
        s_lib_recs = (lib_rec_t *)psram_malloc(sizeof(lib_rec_t) * hdr.track_count);
        ok = (s_lib_recs != NULL);
        if (ok) {
            // Chunked so a big library still pets the watchdog while loading.
            uint32_t done = 0;
            uint8_t *dst = (uint8_t *)s_lib_recs;
            uint32_t total = (uint32_t)sizeof(lib_rec_t) * hdr.track_count;
            while (done < total && ok) {
                uint32_t want = total - done;
                if (want > LIB_DB_CHUNK) want = LIB_DB_CHUNK;
                ok = (f_read(&f, dst + done, want, &br) == FR_OK && br == want);
                done += br;
                watchdog_update();
            }
        }
    }
    f_close(&f);

    if (!ok) {
        printf("[LIB] cache unreadable/stale - full rebuild\n");
        lib_match_free();
        g_lib_tab_n[LIB_KIND_ARTIST] = g_lib_tab_n[LIB_KIND_ALBUM] = 0;
        g_lib_pool_use = 0;
        s_lib_full_build = true;       // nothing carried over: this IS a full build
        return false;
    }

    g_lib_tab_n[LIB_KIND_ARTIST] = hdr.artist_count;
    g_lib_tab_n[LIB_KIND_ALBUM]  = hdr.album_count;
    g_lib_pool_use               = hdr.pool_bytes;
    s_lib_rec_n                  = hdr.track_count;

    // Inherit the watermark this cache was written with. Clamped to what is
    // actually in the tables so a truncated/older file can't park it above the
    // live usage and disarm the pressure check for good.
    s_lib_gc_pool    = (hdr.gc_pool    <= hdr.pool_bytes)   ? hdr.gc_pool    : hdr.pool_bytes;
    s_lib_gc_artists = (hdr.gc_artists <= hdr.artist_count) ? hdr.gc_artists : hdr.artist_count;
    s_lib_gc_albums  = (hdr.gc_albums  <= hdr.album_count)  ? hdr.gc_albums  : hdr.album_count;
    s_lib_full_build = false;          // this build starts from cached tables

    // Names from the cache must be interned so newly scanned files dedupe
    // against them instead of creating duplicate groups.
    lib_reindex_maps();
    g_lib_unknown[LIB_KIND_ARTIST] = LIB_INVALID;
    g_lib_unknown[LIB_KIND_ALBUM]  = LIB_INVALID;

    // Index the records by path hash for O(1) lookup during resolution.
    s_lib_rec_slots = lib_next_pow2(s_lib_rec_n * 2);
    s_lib_rec_map = (uint16_t *)psram_malloc(sizeof(uint16_t) * s_lib_rec_slots);
    if (!s_lib_rec_map) { lib_match_free(); return false; }
    memset(s_lib_rec_map, 0, sizeof(uint16_t) * s_lib_rec_slots);

    for (uint32_t i = 0; i < s_lib_rec_n; i++) {
        uint32_t slot = s_lib_recs[i].hash_lo & (s_lib_rec_slots - 1);
        for (uint32_t probe = 0; probe < s_lib_rec_slots; probe++) {
            if (s_lib_rec_map[slot] == 0) { s_lib_rec_map[slot] = (uint16_t)(i + 1); break; }
            slot = (slot + 1) & (s_lib_rec_slots - 1);
        }
    }

    printf("[LIB] cache: %u records, %u artists, %u albums, %u pool bytes\n",
           (unsigned)hdr.track_count, hdr.artist_count, hdr.album_count,
           (unsigned)hdr.pool_bytes);
    return true;
}

// Resolve every playlist track against the loaded cache. Sets g_lib_pending to
// the number that still need an SD read. Frees the match structures.
static int lib_resolve_from_cache(void) {
    g_lib_pending = 0;
    if (!g_lib_ready) return 0;

    for (int i = 0; i < g_track_count; i++) {
        g_lib_entries[i].artist_id = LIB_INVALID;
        g_lib_entries[i].album_id  = LIB_INVALID;
        g_lib_entries[i].track_no  = 0;

        bool hit = false;
        if (s_lib_recs && s_lib_rec_map) {
            uint64_t h  = lib_hash_path(g_playlist[i]);
            uint32_t lo = (uint32_t)h, hi = (uint32_t)(h >> 32);
            uint32_t slot = lo & (s_lib_rec_slots - 1);
            for (uint32_t probe = 0; probe < s_lib_rec_slots; probe++) {
                uint16_t v = s_lib_rec_map[slot];
                if (v == 0) break;                       // empty slot -> not present
                const lib_rec_t *r = &s_lib_recs[v - 1];
                if (r->hash_lo == lo && r->hash_hi == hi) {
                    // Same path: only trust it if the file hasn't been replaced
                    // (creation stamp) OR rewritten in place (modification
                    // stamp -- the tag-edit case, design §4.5.1). A missing
                    // stamp array degrades to "matches", i.e. today's behaviour.
                    uint32_t crt = g_track_crt ? g_track_crt[i] : r->crt;
                    uint32_t mod = g_track_mod ? g_track_mod[i] : r->mod;
                    if (r->crt == crt && r->mod == mod &&
                        r->artist_id < g_lib_tab_n[LIB_KIND_ARTIST] &&
                        r->album_id  < g_lib_tab_n[LIB_KIND_ALBUM]) {
                        g_lib_entries[i].artist_id = r->artist_id;
                        g_lib_entries[i].album_id  = r->album_id;
                        g_lib_entries[i].track_no  = r->track_no;
                        hit = true;
                    }
                    break;
                }
                slot = (slot + 1) & (s_lib_rec_slots - 1);
            }
        }
        if (!hit) g_lib_pending++;
        if ((i & 0xFF) == 0) watchdog_update();
    }

    s_lib_scan_cursor = 0;
    lib_match_free();
    printf("[LIB] resolved from cache: %d hit, %d need scanning\n",
           g_track_count - g_lib_pending, g_lib_pending);
    return g_lib_pending;
}

// Is the library carrying enough dead weight to be worth rebuilding? (§4.5.2)
//
// Call AFTER lib_cache_load(), which is what fills the tables being measured.
// Two conditions, both required, per axis:
//
//   1. usage is past the high-water mark -- there is a cliff worth avoiding at
//      all (past the caps, lib_intern() fails and new albums become "Unknown"
//      forever), and
//   2. usage has grown by a meaningful amount SINCE THE LAST FULL BUILD -- so a
//      rebuild has something plausible to reclaim.
//
// (2) is the one that keeps this from being a footgun. A card with 800 genuinely
// live albums is permanently over (1); without the growth test it would rebuild
// from scratch on every launch and never get under the mark, because there is
// nothing dead to remove. With it, the rebuild refreshes the watermark to the
// live usage and goes quiet until real growth resumes -- so the worst case is
// one full scan per LIB_GC_*_DELTA of new naming, which by then is the correct
// response anyway.
static bool lib_needs_compaction(void) {
    if (!g_lib_ready) return false;

    if (g_lib_pool_use >= LIB_GC_POOL_HI &&
        g_lib_pool_use >= s_lib_gc_pool &&
        (g_lib_pool_use - s_lib_gc_pool) >= LIB_GC_POOL_DELTA) {
        printf("[LIB] pool pressure: %u/%u bytes (%u at last full build)\n",
               (unsigned)g_lib_pool_use, (unsigned)LIB_POOL_BYTES,
               (unsigned)s_lib_gc_pool);
        return true;
    }

    const uint16_t marks[LIB_KIND_COUNT] = { s_lib_gc_albums, s_lib_gc_artists };
    for (int k = 0; k < LIB_KIND_COUNT; k++) {
        if (g_lib_tab_n[k] >= LIB_GC_GROUP_HI &&
            g_lib_tab_n[k] >= marks[k] &&
            (uint16_t)(g_lib_tab_n[k] - marks[k]) >= LIB_GC_GROUP_DELTA) {
            printf("[LIB] group pressure: %s %u/%u (%u at last full build)\n",
                   (k == LIB_KIND_ARTIST) ? "artists" : "albums",
                   (unsigned)g_lib_tab_n[k], (unsigned)LIB_MAX_GROUPS,
                   (unsigned)marks[k]);
            return true;
        }
    }
    return false;
}

// Forced full rebuild -- the "Rescan Library" menu row (phase 4).
//
// This is the counterpart to lib_resolve_from_cache(): instead of matching the
// playlist against the cache and reporting what is left, it declares EVERYTHING
// unresolved so the driver reads every file's tags again.
//
// It also throws away the interned group tables and the name pool, not just the
// per-track entries. Keeping them would leave a renamed or deleted album/artist
// behind as a group that nothing points at any more -- and the whole reason to
// press Rescan is that the tags on the card changed.
//
// The cache FILE is deliberately untouched: lib_cache_save() only overwrites it
// once the new scan has finished, so a rescan interrupted by a power-off leaves
// the last good music_db.bin in place rather than nothing at all.
static void lib_mark_all_unresolved(void) {
    if (!g_lib_ready) return;

    lib_match_free();                 // any cache match structures still held
    memset(g_lib_entries, 0xFF, sizeof(lib_entry_t) * MP3_MAX_TRACKS);

    for (int k = 0; k < LIB_KIND_COUNT; k++) {
        g_lib_tab_n[k]   = 0;
        g_lib_order_n[k] = 0;
        g_lib_unknown[k] = LIB_INVALID;
        memset(g_lib_map[k], 0, sizeof(uint16_t) * LIB_MAP_SLOTS);
    }

    g_lib_pool_use    = 0;
    g_lib_built       = false;        // lib_ready() false: the view degrades to Songs
    s_lib_scan_cursor = 0;
    g_lib_pending     = g_track_count;
    s_lib_full_build  = true;         // tables rebuilt from nothing: reset the watermark
}

// Write the cache. Goes to a temp file and is renamed into place, so an
// interrupted write can never leave a half-valid music_db.bin.
//
// NO shutdown_lcd()/start_lcd() wrap, deliberately. The teardown other SD
// writes use is cosmetic -- it suppresses the core1 render XIP-thrash glitch --
// and every teardown call site in this codebase passes hold_sd_busy=true
// because it is on a power-off path that never restarts the LCD. This function
// runs MID-SESSION, so it would have to restart the video engine itself, and
// that shutdown/start pair mid-session is exactly what display_freeze() does
// and is known to be unstable. A brief glitch during a small write is the
// better trade; by phase 4 this runs under the scan's progress screen anyway.
static bool lib_cache_save(void) {
    if (!g_lib_ready || g_track_count <= 0) return false;

    lib_rec_t *recs = (lib_rec_t *)psram_malloc(sizeof(lib_rec_t) * g_track_count);
    if (!recs) return false;

    for (int i = 0; i < g_track_count; i++) {
        uint64_t h = lib_hash_path(g_playlist[i]);
        recs[i].hash_lo   = (uint32_t)h;
        recs[i].hash_hi   = (uint32_t)(h >> 32);
        recs[i].crt       = g_track_crt ? g_track_crt[i] : 0;
        recs[i].mod       = g_track_mod ? g_track_mod[i] : 0;
        recs[i].artist_id = g_lib_entries[i].artist_id;
        recs[i].album_id  = g_lib_entries[i].album_id;
        recs[i].track_no  = g_lib_entries[i].track_no;
        recs[i]._pad      = 0;
    }

    lib_db_hdr_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.magic        = LIB_DB_MAGIC;
    hdr.version      = LIB_DB_VERSION;
    hdr.track_count  = (uint32_t)g_track_count;
    hdr.pool_bytes   = g_lib_pool_use;
    hdr.artist_count = g_lib_tab_n[LIB_KIND_ARTIST];
    hdr.album_count  = g_lib_tab_n[LIB_KIND_ALBUM];

    // A save that follows a full rebuild redefines "clean": whatever is in the
    // tables now is all live. An incremental save carries the old watermark
    // through untouched, so growth keeps accumulating against it.
    if (s_lib_full_build) {
        s_lib_gc_pool    = g_lib_pool_use;
        s_lib_gc_artists = g_lib_tab_n[LIB_KIND_ARTIST];
        s_lib_gc_albums  = g_lib_tab_n[LIB_KIND_ALBUM];
    }
    hdr.gc_pool    = s_lib_gc_pool;
    hdr.gc_artists = s_lib_gc_artists;
    hdr.gc_albums  = s_lib_gc_albums;

    FIL f;
    UINT bw = 0;
    bool opened = (f_open(&f, LIB_DB_TMP, FA_WRITE | FA_CREATE_ALWAYS) == FR_OK);
    bool ok = opened;

    if (ok) ok = (f_write(&f, &hdr, sizeof(hdr), &bw) == FR_OK && bw == sizeof(hdr));
    if (ok) {
        UINT n = sizeof(lib_group_t) * hdr.artist_count;
        ok = (f_write(&f, g_lib_tab[LIB_KIND_ARTIST], n, &bw) == FR_OK && bw == n);
    }
    if (ok) {
        UINT n = sizeof(lib_group_t) * hdr.album_count;
        ok = (f_write(&f, g_lib_tab[LIB_KIND_ALBUM], n, &bw) == FR_OK && bw == n);
    }
    if (ok && hdr.pool_bytes)
        ok = (f_write(&f, g_lib_pool, hdr.pool_bytes, &bw) == FR_OK && bw == hdr.pool_bytes);

    // Records in chunks, petting the dog between them.
    if (ok) {
        uint32_t total = (uint32_t)sizeof(lib_rec_t) * (uint32_t)g_track_count;
        uint32_t done  = 0;
        const uint8_t *src = (const uint8_t *)recs;
        while (done < total && ok) {
            UINT want = (UINT)((total - done > LIB_DB_CHUNK) ? LIB_DB_CHUNK : (total - done));
            ok = (f_write(&f, src + done, want, &bw) == FR_OK && bw == want);
            done += bw;
            watchdog_update();
        }
    }

    if (opened) f_close(&f);
    psram_free(recs);

    if (ok) {
        f_unlink(LIB_DB_FILE);                       // rename won't clobber
        ok = (f_rename(LIB_DB_TMP, LIB_DB_FILE) == FR_OK);
    }
    if (!ok) f_unlink(LIB_DB_TMP);

    // The watermark above is on the card now, so later saves in this session are
    // incremental relative to it. On failure the flag stays set on purpose: the
    // card still holds the OLD watermark, and the next save has to write the new
    // one rather than carry a value that was never persisted.
    if (ok) s_lib_full_build = false;

    printf("[LIB] cache save %s\n", ok ? "ok" : "FAILED");
    return ok;
}

// ===================================================================
// Scanning
// ===================================================================

// Scan one track off the SD and intern its groups.
static void lib_scan_track(int i) {
    if (!g_lib_ready || i < 0 || i >= g_track_count) return;

    char artist[LIB_NAME_MAX], album[LIB_NAME_MAX];
    uint16_t track_no = 0;

    lib_read_meta(g_playlist[i], artist, album, &track_no);

    uint16_t aid = artist[0] ? lib_intern(LIB_KIND_ARTIST, artist) : LIB_INVALID;
    uint16_t bid = album[0]  ? lib_intern(LIB_KIND_ALBUM,  album)  : LIB_INVALID;
    if (aid == LIB_INVALID) aid = lib_unknown_id(LIB_KIND_ARTIST);
    if (bid == LIB_INVALID) bid = lib_unknown_id(LIB_KIND_ALBUM);

    g_lib_entries[i].artist_id = aid;
    g_lib_entries[i].album_id  = bid;
    g_lib_entries[i].track_no  = track_no;
}

// Scan up to `budget` tracks that still need one. Returns how many remain.
// The caller owns pacing, the power-switch poll and any progress UI -- see
// finding F in the design doc: a blocking scan never reaches the playback
// loop's GPIO_SW_OUT check, so the driver must do it.
static int lib_scan_step(int budget) {
    if (!g_lib_ready) return 0;
    int done = 0;
    while (s_lib_scan_cursor < g_track_count && done < budget) {
        int i = s_lib_scan_cursor++;
        if (g_lib_entries[i].artist_id != LIB_INVALID) continue;
        lib_scan_track(i);
        watchdog_update();
        done++;
        if (g_lib_pending > 0) g_lib_pending--;
    }
    // Cursor exhausted but the counter disagrees (shouldn't happen): trust the
    // cursor so callers can't spin forever.
    if (s_lib_scan_cursor >= g_track_count) g_lib_pending = 0;
    return g_lib_pending;
}

// ===================================================================
// Sort-pref remap (called from mp3_toggle_sort after mp3_sort_playlist)
//
// The entry array is parallel to g_playlist, so it permutes with it. The row
// arrays hold playlist indices and are remapped IN PLACE without re-sorting:
// within-group order is by album/track/filename, which does not depend on the
// playlist's sort order, so remapping preserves it.
// ===================================================================
static void lib_remap(const int *newpos, int n) {
    if (!g_lib_ready || !newpos || n <= 0) return;

    lib_entry_t *tmp = (lib_entry_t *)psram_malloc(sizeof(lib_entry_t) * n);
    if (tmp) {
        memcpy(tmp, g_lib_entries, sizeof(lib_entry_t) * n);
        for (int i = 0; i < n; i++) {
            int np = newpos[i];
            if (np >= 0 && np < n) g_lib_entries[np] = tmp[i];
        }
        psram_free(tmp);
    } else {
        // Can't permute safely -> drop to unbuilt rather than show wrong data.
        g_lib_built = false;
        return;
    }

    for (int k = 0; k < LIB_KIND_COUNT; k++) {
        if (!g_lib_rows[k]) continue;
        for (int r = 0; r < n; r++) {
            uint16_t v = g_lib_rows[k][r];
            if (v < (uint16_t)n) g_lib_rows[k][r] = (uint16_t)newpos[v];
        }
    }
}

// ===================================================================
// Accessors for the browse layer (phase 2)
// ===================================================================
static inline bool lib_ready(void) { return g_lib_ready && g_lib_built; }

static inline int lib_group_count(lib_kind_t kind) {
    return lib_ready() ? (int)g_lib_order_n[kind] : 0;
}

// pos is a DISPLAY position (0 = first row on screen), not a group id.
static const char *lib_group_name(lib_kind_t kind, int pos) {
    if (!lib_ready() || pos < 0 || pos >= (int)g_lib_order_n[kind]) return "";
    return lib_str(g_lib_tab[kind][g_lib_order[kind][pos]].name_off);
}

static int lib_group_track_count(lib_kind_t kind, int pos) {
    if (!lib_ready() || pos < 0 || pos >= (int)g_lib_order_n[kind]) return 0;
    return (int)g_lib_tab[kind][g_lib_order[kind][pos]].count;
}

// k-th track of a group, as a playlist index. -1 when out of range.
static int lib_group_track(lib_kind_t kind, int pos, int k) {
    if (!lib_ready() || pos < 0 || pos >= (int)g_lib_order_n[kind]) return -1;
    const lib_group_t *g = &g_lib_tab[kind][g_lib_order[kind][pos]];
    if (k < 0 || k >= (int)g->count) return -1;
    return (int)g_lib_rows[kind][g->first + k];
}

// Name hash, for persisting "which album was I in" across a rescan that
// renumbers ids (phase 5).
static uint32_t lib_group_hash(lib_kind_t kind, int pos) {
    if (!lib_ready() || pos < 0 || pos >= (int)g_lib_order_n[kind]) return 0;
    return lib_hash_name(lib_group_name(kind, pos));
}

static int lib_group_pos_by_hash(lib_kind_t kind, uint32_t hash) {
    if (!lib_ready() || hash == 0) return -1;
    for (int p = 0; p < (int)g_lib_order_n[kind]; p++)
        if (lib_hash_name(lib_group_name(kind, p)) == hash) return p;
    return -1;
}

// Display position of the group a given track belongs to (for "jump to the
// album of the playing song").
static int lib_group_pos_of_track(lib_kind_t kind, int track_index) {
    if (!lib_ready() || track_index < 0 || track_index >= g_track_count) return -1;
    uint16_t id = (kind == LIB_KIND_ARTIST) ? g_lib_entries[track_index].artist_id
                                            : g_lib_entries[track_index].album_id;
    if (id >= g_lib_tab_n[kind]) return -1;
    for (int p = 0; p < (int)g_lib_order_n[kind]; p++)
        if (g_lib_order[kind][p] == id) return p;
    return -1;
}

// The interned artist/album name of one TRACK -- by playlist index, not by the
// display position the other accessors take. Same string the Artists/Albums
// screens print for that track, filename-derived fallback and all, which is the
// point: it is what lets Now Playing agree with the browse screens on a file
// whose tags are empty. Returns "" when the library can't answer.
static const char *lib_track_group_name(lib_kind_t kind, int track_index) {
    if (!lib_ready() || track_index < 0 || track_index >= g_track_count) return "";
    const uint16_t id = (kind == LIB_KIND_ARTIST) ? g_lib_entries[track_index].artist_id
                                                  : g_lib_entries[track_index].album_id;
    if (id >= g_lib_tab_n[kind]) return "";
    return lib_str(g_lib_tab[kind][id].name_off);
}

// ===================================================================
// Debug dump — the phase-1 verification path
// ===================================================================
static void lib_debug_dump(int max_groups, int max_tracks_per_group) {
    if (!lib_ready()) { printf("[LIB] not built\n"); return; }

    for (int k = 0; k < LIB_KIND_COUNT; k++) {
        lib_kind_t kind = (lib_kind_t)k;
        printf("\n[LIB] === %s (%d) ===\n",
               kind == LIB_KIND_ARTIST ? "ARTISTS" : "ALBUMS",
               lib_group_count(kind));

        int shown = (max_groups > 0 && max_groups < lib_group_count(kind))
                  ? max_groups : lib_group_count(kind);
        for (int p = 0; p < shown; p++) {
            printf("[LIB] %-32s  %d track(s)\n",
                   lib_group_name(kind, p), lib_group_track_count(kind, p));
            int tn = lib_group_track_count(kind, p);
            if (max_tracks_per_group > 0 && tn > max_tracks_per_group)
                tn = max_tracks_per_group;
            for (int t = 0; t < tn; t++) {
                int idx = lib_group_track(kind, p, t);
                if (idx < 0) continue;
                printf("[LIB]     %3u.%-3u %s\n",
                       (unsigned)(g_lib_entries[idx].track_no >> 8),
                       (unsigned)(g_lib_entries[idx].track_no & 0xFF),
                       basename_from_path(g_playlist[idx]));
            }
            watchdog_update();
        }
    }
    printf("\n[LIB] pool %u/%u bytes, PSRAM pool %u/%u\n\n",
           (unsigned)g_lib_pool_use, (unsigned)LIB_POOL_BYTES,
           (unsigned)psram_explicit_used(), (unsigned)psram_explicit_size());
}

#if MUSIC_LIB_SELFTEST
// Phase-1 verification: build the whole library at music launch and dump it.
// BLOCKS for the length of a full scan -- see the MUSIC_LIB_SELFTEST comment.
static void lib_selftest(void) {
    printf("\n[LIB] ===== selftest: building library for %d tracks =====\n", g_track_count);
    uint64_t t0 = time_us_64();

    if (!lib_init()) return;

#if MUSIC_LIB_SELFTEST_FORCE_RESCAN
    printf("[LIB] FORCE_RESCAN: bypassing music_db.bin\n");
#else
    lib_cache_load();
#endif
    int pending = lib_resolve_from_cache();

    uint64_t t_cache = time_us_64();
    printf("[LIB] cache pass: %llu ms\n", (unsigned long long)((t_cache - t0) / 1000ULL));

    int scanned = 0;
    while (pending > 0) {
        int before = pending;
        pending = lib_scan_step(16);
        scanned += (before - pending);
        if (before == pending) break;          // no progress: stop rather than spin
        if ((scanned % 64) == 0)
            printf("[LIB] scanning... %d/%d\n", scanned, scanned + pending);
        // NOTE: no GPIO_SW_OUT poll here. The selftest is a bench tool; the real
        // driver in phase 4 owns the switch-off path (design doc finding F).
    }

    uint64_t t_scan = time_us_64();
    printf("[LIB] scanned %d file(s) in %llu ms\n",
           scanned, (unsigned long long)((t_scan - t_cache) / 1000ULL));

    lib_build_groups();
    if (scanned > 0) lib_cache_save();

    printf("[LIB] total %llu ms\n", (unsigned long long)((time_us_64() - t0) / 1000ULL));
    lib_debug_dump(24, 6);
}
#endif  // MUSIC_LIB_SELFTEST

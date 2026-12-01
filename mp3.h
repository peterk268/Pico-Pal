// ===============================================================
// Pico Pal MP3 Streaming Player (PLAYLIST + DOUBLE PCM BUFFER)
// - Scans "/music" for .mp3; if none, falls back to root
// - PCM_FRAME_COUNT = 6144; dr_mp3 streams straight from SD (no ring buffer)
// - Double PCM buffers (buf_play + buf_decoding)
// - Non-blocking I2S DMA (i2s_dma_write_non_blocking must be implemented)
// - Controls:
//      A       -> Play the selected track / toggle Now Playing
//      B       -> Play / Pause
//      SELECT  -> Tap: music menu, Hold: jump to the playing track
//                 (MP3_SELECT_OPENS_MENU=0 reverts this to: tap cycles repeat)
//      LEFT    -> Tap: previous track, Hold: seek backwards
//      RIGHT   -> Tap: next track,     Hold: seek forwards
//      UP/DOWN -> Move the list selection
//      START   -> SELECT+START: unlock the buttons (and, when
//                 MP3_SELECT_OPENS_MENU=0, open the music menu)
// ===============================================================

#include "dr_mp3.h"
#include "dr_wav.h"
#include "dr_flac.h"
#include "ff.h"
#if MP3_IO_PROFILE
// m4a.h is included before the profiler below; route its reads through it too.
static inline UINT prof_fatfs_read(FIL *f, void *dst, UINT len);
#define M4A_READ(f, d, l) prof_fatfs_read((f), (d), (l))
#endif
#include "m4a.h"          // ALAC (.m4a) demuxer + decoder (see inc/m4a.h)
#include <string.h>
#include <stdlib.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stddef.h>      // offsetof() for the tolerant settings read
#include <math.h>        // sinf()/cosf() for the rotating-CD label dot
#include "pico/time.h"   // time_us_64()

#ifndef PCM_FRAME_COUNT
#ifndef PCM_FRAME_COUNT
#define PCM_FRAME_COUNT 6144 // 16384 takes too long to load next
#endif
#endif

// FLAC dynamic seek cache (built while playing for files without an embedded seektable)
#define FLAC_SEEK_CACHE_ENTRIES    512           // 512 * 10s = ~85 min coverage at 44100 Hz
#define FLAC_SEEK_INTERVAL_FRAMES  441000ULL     // one seekpoint every ~10 seconds
#define FLAC_READ_AHEAD_BYTES      4096          // dr_flac internal buffer size; subtract from f_tell

// Directory used for music; fallback is root ("")
#define MUSIC_DIR                 "music"

// Adaptive seek curve (seconds)
#define SEEK_STEP_1S          1
#define SEEK_STEP_2S          3
#define SEEK_STEP_3S          6
#define SEEK_STEP_5S         10
#define SEEK_STEP_10S        30

// Hold thresholds
#define SEEK_STAGE_1_MS     1500
#define SEEK_STAGE_2_MS     3000
#define SEEK_STAGE_3_MS     5000
#define SEEK_STAGE_4_MS     10000

// Base repeat interval
#define SEEK_REPEAT_INTERVAL_MS  200
#define SEEK_HOLD_TIME_MS        350
// How long to hold A on a track in the list to queue it as "play next"
#define A_HOLD_PLAYNEXT_MS       450
// Keep holding A past this to clear the entire play-next queue
#define A_HOLD_CLEAR_QUEUE_MS    1500
// After a hold fires, A must stay released this long before a new press counts,
// so switch bounce on letting go can't register as a tap and play the track.
#define A_HOLD_RELEASE_DEBOUNCE_MS 150
// SELECT on its own: tap opens the music menu, hold past this jumps the list
// straight back to the playing track (the same thing the menu's "Now Playing /
// Jump" row does). 450ms matches the A-hold tier so both holds feel the same.
// Only consulted when MP3_SELECT_OPENS_MENU (settings.h) is 1.
#define SELECT_HOLD_JUMP_MS      450

// How long you need to hold before the list starts auto-scrolling
#define NAV_PAGE_HOLD_TIME_MS       200   // tweak to taste

// Auto-repeat pacing for a held UP/DOWN in the track list.
//
// This repeat used to fire once per loop pass, which made the scroll speed
// whatever the loop's cadence happened to be -- and that cadence is anything
// but steady: the controls block is gated by the I2S deadline reserve (a
// ~50ms blackout at the tail of every ~128ms buffer period), by the decode
// that runs inside the remaining window, and by the 1-in-16 48KB SD refill
// that lands in it. The list therefore moved in bursts and stalls.
//
// Pacing the repeat on its own clock at an interval LONGER than that jitter
// means every scheduled step finds some open window, so the rate is constant
// regardless of what the decoder is doing. Keep the fast end above the ~50ms
// reserve for that reason -- below it the pacing stops being the limit and
// the burst/stall behaviour comes straight back.
//
// The optional ramp eases from START down to FAST over RAMP_MS. It is OFF
// here: full speed from the first repeat. Re-enable it by raising START above
// FAST and giving RAMP_MS a non-zero duration; setting either back to the
// no-ramp values compiles the interpolation out again.
#define NAV_REPEAT_START_INTERVAL_MS  55   // == FAST: no ramp, full speed at once
#define NAV_REPEAT_FAST_INTERVAL_MS   55   // steady-state scroll rate (~18 rows/s)
#define NAV_REPEAT_RAMP_MS             0   // 0 = no ramp

// Third stage of the same hold: keep UP/DOWN down this long (from the press)
// and the row scroll turns into a jump to the previous/next LETTER, one every
// NAV_LETTER_REPEAT_MS. Same letter rule as Settings > Archive. Only where the
// list is in name order (mp3_view_is_alphabetical) -- elsewhere the hold just
// keeps scrolling rows. NAV_LETTER_JUMP 0 compiles the stage out.
#define NAV_LETTER_JUMP                1
#define NAV_LETTER_HOLD_MS          2000
// Long enough to see the letter and let go before the next one lands: at 250
// the reaction time alone overshot by a letter (J on screen -> release on K).
#define NAV_LETTER_REPEAT_MS         500
// The iPod-style letter box shown over the list while letters are jumping: the
// letter in the 28px UI font on a translucent music accent, no border (a solid
// frame over a see-through fill read as text being cut off).
// For a white box instead: BG 0xFFFFFF, FG ACCENT_COLOR.
// It stays up LINGER after the button is let go, then goes.
#define MP3_LETTER_BOX_SIZE           60
#define MP3_LETTER_BOX_BG             ACCENT_COLOR
#define MP3_LETTER_BOX_OPA            LV_OPA_80   // fill only; the letter stays solid
#define MP3_LETTER_BOX_FG             0xFFFFFF
#define MP3_LETTER_BOX_LINGER_MS     500

// Maximum playlist size and path length.
//
// 20000 = an 80 GB iPod's worth. The fixed 256 B path rows cost ~5 MB of the
// main PSRAM pool at this cap, so the playlist is allocated at the cap only
// while it is being SCANNED and is trimmed to the real track count afterwards
// (mp3_playlist_trim) -- a 300-song card holds ~75 KB, not 5 MB. The per-track
// side arrays (crt/mod stamps, shuffle order, music_lib) live in the explicit
// psram_malloc() heap, which is sized for this cap (SFE_PSRAM_EXPLICIT_BYTES).
//
// HARD CEILING 65534: music_lib stores track indices as uint16_t (group rows,
// group first/count, LIB_INVALID = 0xFFFF). Going past that is a type change,
// not a define change.
#define MP3_MAX_TRACKS            20000
#define MP3_MAX_PATH_LEN          256

#define MP3_INACTIVE_TIMEOUT_US    (9000000ULL)   // 9 seconds
#define MP3_NOW_PLAYING_TIMEOUT_US (7000000ULL)   // 2 seconds on now playing

// Restore WHICH SCREEN was up at power-off (resume v4's screen_now_playing), so
// powering off while looking at a track list comes back to that track list.
//
// OFF by default, on purpose. It works, but launching into a track list is a
// dull first frame next to the Now Playing screen with its art -- and Now
// Playing is what you want to see when you switch the thing on. The 7 s
// auto-swap means a restored list would have become Now Playing seconds later
// anyway, so this only ever bought a duller launch.
//
// This gates the READ only: screen_now_playing is still written to the resume
// file either way, so flipping this to 1 needs no format change and no rescan.
//
// It does NOT affect the browsed POSITION, which is restored unconditionally --
// that is a separate flag by design (design 4.3). With this off you always land
// on Now Playing, and DOWN still puts you exactly where you were browsing.
#ifndef MP3_RESTORE_LAUNCH_SCREEN
#define MP3_RESTORE_LAUNCH_SCREEN 0
#endif

#define MP3_PROGRESS_BAR_RANGE     (DISP_HOR_RES - 26)  // 1 step per pixel — matches the bar's actual pixel width

#define BLUE_COLA
// #define GREEN
// #define GOLD
#ifdef BLUE_COLA
// Blue Cola
#define ACCENT_COLOR  0x0094E1
#define ACCENT_COLOR2 0x0076B4
#elifdef GREEN
// Green 
#define ACCENT_COLOR  0x33CC66
#define ACCENT_COLOR2 0x00A000
#elifdef GOLD
// Gold
#define ACCENT_COLOR  0xFAB71F
#define ACCENT_COLOR2 0xC89219
#endif

// === MP3 UI Global Objects ===
static lv_obj_t *mp3_list_obj         = NULL;
static lv_obj_t *mp3_hint_left_obj    = NULL;
static lv_obj_t *mp3_hint_right_obj   = NULL;
static lv_obj_t *mp3_status_label_obj = NULL;
static lv_obj_t *mp3_top_bar          = NULL;
static lv_obj_t *mp3_bottom_bar       = NULL;

// === Now-Playing progress widgets (updated each playback loop) ===
static lv_obj_t *g_now_playing_time_label  = NULL;
static lv_obj_t *g_now_playing_bar         = NULL;

// === Now-Playing animated background ========================================
// Both looks are photoreal images in flash (no runtime rotation math, so the
// decode/DMA timing margin stays safe) and freeze when paused:
//   CD       — pre-rotated disc frames swapped per tick (cd_disc_img.h,
//              tools/gen_cd_image.py).
//   CASSETTE — a static transparent shell (accent-tinted at runtime) with two
//              live reels: a dark wound-tape pack per reel whose radius tracks
//              playback progress (tape winds across the song) + a spinning hub
//              cog (pre-rotated frames). (cassette_img.h, tools/gen_cassette_image.py)
//   VINYL    — a blue colored-vinyl record (pre-rotated frames swapped per tick,
//              like the CD) with a white center label + a static tonearm overlay
//              entering from the right. (vinyl_disc_img.h, tools/gen_vinyl_image.py)
// AUTO picks per current file at runtime: MP3 -> cassette, WAV -> vinyl, FLAC -> CD.
#define MP3_NP_BG_NONE      0               // plain Now Playing (no background art)
#define MP3_NP_BG_CD        1               // always the spinning CD
#define MP3_NP_BG_CASSETTE  2               // always the cassette
#define MP3_NP_BG_AUTO      3               // per-file: MP3->cassette, WAV->vinyl, FLAC->CD
#define MP3_NP_BG_VINYL     4               // always the vinyl

#ifndef MP3_NOW_PLAYING_BG
#define MP3_NOW_PLAYING_BG  MP3_NP_BG_AUTO  // NONE / CD / CASSETTE / AUTO
#endif

// Which art systems get compiled in (AUTO needs both). Forcing a single look
// keeps the other's image arrays out of flash.
#if MP3_NOW_PLAYING_BG == MP3_NP_BG_CD || MP3_NOW_PLAYING_BG == MP3_NP_BG_AUTO
#define MP3_HAVE_CD 1
#endif
#if MP3_NOW_PLAYING_BG == MP3_NP_BG_CASSETTE || MP3_NOW_PLAYING_BG == MP3_NP_BG_AUTO
#define MP3_HAVE_CASSETTE 1
#endif
#if MP3_NOW_PLAYING_BG == MP3_NP_BG_VINYL || MP3_NOW_PLAYING_BG == MP3_NP_BG_AUTO
#define MP3_HAVE_VINYL 1
#endif
#if MP3_NOW_PLAYING_BG != MP3_NP_BG_NONE
#define MP3_HAVE_NP_BG 1                    // any animated background compiled in
#endif

// --- Per-filetype Now Playing background selection (runtime + persisted) ---
// In the default AUTO build (all three looks compiled in) the user picks the
// Now Playing look per source filetype from Music Settings -> Background. Each
// filetype maps to one of these choices; RANDOM picks a fresh look per track,
// NONE shows the plain screen.
enum {
    MP3_BG_CHOICE_CD = 0,
    MP3_BG_CHOICE_TAPE,
    MP3_BG_CHOICE_VINYL,
    MP3_BG_CHOICE_RANDOM,
    MP3_BG_CHOICE_NONE,
    MP3_BG_CHOICE_COUNT
};

// RANDOM picks one of CD/Tape/Vinyl. It's resolved ONCE per track and cached
// (g_np_bg_resolved_index), because draw_now_playing() runs more than once per
// track (placeholder then real metadata on boot, plus list<->now-playing
// toggles) and a per-call reroll made the look flicker between two backgrounds.
// Undefine MP3_BG_ALLOW_RANDOM to drop the choice from the menu (the load path
// then rewrites any persisted Random to the filetype default).
#define MP3_BG_ALLOW_RANDOM 1

// Source filetypes the look can be chosen for (index into g_np_bg_pref).
enum {
    MP3_FT_MP3 = 0,
    MP3_FT_AAC,
    MP3_FT_ALAC,
    MP3_FT_WAV,
    MP3_FT_FLAC,
    MP3_BG_FT_COUNT
};

// Per-filetype look choice. Defaults reproduce the original AUTO routing:
// MP3/AAC -> cassette, ALAC/FLAC -> CD, WAV -> vinyl.
static const uint8_t g_np_bg_pref_defaults[MP3_BG_FT_COUNT] = {
    MP3_BG_CHOICE_TAPE,    // MP3_FT_MP3
    MP3_BG_CHOICE_TAPE,    // MP3_FT_AAC
    MP3_BG_CHOICE_CD,      // MP3_FT_ALAC
    MP3_BG_CHOICE_VINYL,   // MP3_FT_WAV
    MP3_BG_CHOICE_CD       // MP3_FT_FLAC
};
static uint8_t g_np_bg_pref[MP3_BG_FT_COUNT] = {
    MP3_BG_CHOICE_TAPE,    // MP3_FT_MP3
    MP3_BG_CHOICE_TAPE,    // MP3_FT_AAC
    MP3_BG_CHOICE_CD,      // MP3_FT_ALAC
    MP3_BG_CHOICE_VINYL,   // MP3_FT_WAV
    MP3_BG_CHOICE_CD       // MP3_FT_FLAC
};
// Set when a Background pref is edited so the now-playing loop rebuilds the
// current track's look on return from the menu (see open_mp3_menu caller).
static bool g_np_bg_pref_dirty = false;

// Runtime per-filetype selection (and the Background settings screen) make sense
// only when every look is compiled in — i.e. the default AUTO build.
#if defined(MP3_HAVE_CD) && defined(MP3_HAVE_CASSETTE) && defined(MP3_HAVE_VINYL)
#define MP3_BG_RUNTIME_SELECT 1
#endif

// Shared motion config
#define NP_BG_FRAME_MS      66              // redraw cadence (~15 fps) — keep modest
#define NP_BG_DEG_PER_SEC   120             // CD spin speed (deg/s)

// --- CD geometry ---
#define CD_DIAMETER        100              // disc size (px) — matches the generated
                                            // frames; fits the 104px gap between the
                                            // 20px bars without going under them
#define CD_Y_OFFSET        0                // vertical nudge from TRUE screen center

// --- Vinyl geometry (must match the generated frames; tonearm placement +
//     VINYL_ARM_* come from vinyl_disc_img.h) ---
#define VINYL_DIAMETER     100              // disc size (px) — matches generated frames
#define VINYL_Y_OFFSET     0                // vertical nudge from TRUE screen center

// --- Cassette motion (geometry comes from cassette_img.h) ---
#define CASS_COG_DEG_PER_SEC 46             // hub-cog spin speed (deg/s) — subtle
#define CASS_TINT_OPA        LV_OPA_TRANSP  // no accent tint — plain CD silver
#define CASS_PACK_HEX        0xb3b6ba       // wound-tape pack (medium silver; lighter
                                            // than the metadata text so it stays readable)
#define CASS_Y_OFFSET        0              // centered: the (now taller) shell spans
                                            // the full inter-bar height — top edge at
                                            // the title row, bottom symmetric to it

// CD handles
static lv_obj_t *g_cd_img   = NULL;         // disc image (source swapped to spin)
static int       g_cd_frame = -1;           // current frame index (-1 = force set)
// Cassette handles
static lv_obj_t *g_cass_root  = NULL;       // full-screen container (holds all parts)
static lv_obj_t *g_cass_packL = NULL;       // left  reel wound-tape pack (supply)
static lv_obj_t *g_cass_packR = NULL;       // right reel wound-tape pack (takeup)
static lv_obj_t *g_cass_cogL  = NULL;       // left  hub cog (spins)
static lv_obj_t *g_cass_cogR  = NULL;       // right hub cog (spins)
static int       g_cass_cog_frame = -1;     // current cog frame index
static float     g_cass_progress  = 0.0f;   // 0..1 playback progress (drives winding)
static bool      g_cass_built = false;
// Vinyl handles
static lv_obj_t *g_vinyl_root  = NULL;      // container (disc + tonearm)
static lv_obj_t *g_vinyl_img   = NULL;      // disc image (source swapped to spin)
static int       g_vinyl_frame = -1;        // current disc frame index (-1 = force set)
static lv_obj_t *g_vinyl_arm   = NULL;      // tonearm (source swapped by progress)
static int       g_vinyl_arm_frame = -1;    // current tonearm frame index
static float     g_vinyl_progress  = 0.0f;  // 0..1 playback progress (advances the arm)

#ifdef MP3_HAVE_NP_BG
static float     g_np_bg_angle = 0.0f;      // shared rotation (degrees)
// Which look the CURRENT track uses (set in draw_now_playing from the filename).
static uint8_t      g_np_bg_mode  = MP3_NP_BG_NONE;
// Track index g_np_bg_mode was resolved for, so the look (esp. a RANDOM roll) is
// computed ONCE per track and reused across the multiple redraws of the same
// track. -1 forces a re-resolve (track change auto-bumps current_index; a pref
// edit resets this explicitly).
static int          g_np_bg_resolved_index = -1;
#endif

// Codec of the currently-open .m4a track (set in m4a_open's caller). Lets the
// Now Playing background distinguish lossless ALAC (CD) from lossy AAC (cassette),
// which a filename alone can't tell apart. Defaults false (ALAC/CD).
static bool g_m4a_is_aac = false;
static void mp3_np_bg_spin_tick(void);          // defined below; called from the playback loop
static void mp3_np_bg_set_progress(float p);    // 0..1; drives the cassette tape winding
static uint32_t  g_total_duration_ms       = 0;
static uint32_t  g_mp3_audio_start         = 0;  // byte offset of first audio frame (past ID3)
// Seek-correction for played_frames-based current time tracking.
// After a seek: base = played_frames at seek time, offset = new logical ms.
static uint64_t  g_time_display_base_frames = 0;
static int64_t   g_time_display_offset_ms   = 0;
// ===================================================================
// Audio output mode (auto detect / speaker + headphones)
// ===================================================================
// audio_output_mode_t enum defined in audio.h (included before mp3.h in main.c)
audio_output_mode_t audio_mode = AUDIO_AUTO;

void hp_on()  { dac_i2c_write(1, 0x1F, 0b11010100); }
void hp_off() { dac_i2c_write(1, 0x1F, 0x00); }

void spk_on()  { dac_i2c_write(1, 0x20, 0b11000110); }
void spk_off() { dac_i2c_write(1, 0x20, 0x00); }

void apply_audio_mode(void) {
    // headphone amps should always be on due to their low quescient power and long start up time, 
    // so we don't touch them here and just let setup_dac() turn them on from the main.
    switch (audio_mode) {
        case AUDIO_AUTO:
            // Auto-detect: enable HP if present, otherwise enable Spk
            if (headphones_present) {
                spk_off();
            } else {
                spk_on();
            }
            break;
        case AUDIO_SPK_HP:
            // Both speaker and headphones enabled
            spk_on();
            break;
    }
    // The speaker may have just come up (SPK+HP with the jack occupied is the
    // case read_volume()'s jack-edge handler never sees), so re-resolve the
    // speaker-only DSP against the live jack state -- otherwise the class-D amp
    // can run with the DRC limiter and 3D frozen at whatever boot decided.
    apply_speaker_dsp();
}


// ===================================================================
// Repeat / shuffle modes (global so they persist across tracks)
// ===================================================================
typedef enum {
    REPEAT_OFF = 0,
    REPEAT_ONE,        // play once more then stop (single extra loop)
    REPEAT_INFINITE    // loop forever
} repeat_mode_t;

static repeat_mode_t g_repeat_mode       = REPEAT_OFF;
static bool          g_shuffle_enabled   = false;
static bool          g_mp3_inactive      = false;
static bool          paused              = false;
static bool          show_now_playing    = true;
// This flag means "shuffle state changed while a track was playing;
// rebuild the shuffle order once the track returns to the playlist layer".
static bool          g_shuffle_needs_rebuild = false;
static int current_index = 0;

static uint32_t g_byte_offset = 0;
// Manually selected track to play as a "next" (-1 = none)
// Declared here early so mp3_save_resume can use it
static int g_manual_track_override = -1;

// Playlist index of the track currently playing. Used to draw a "now playing"
// play indicator on that row in the track list. (-1 = nothing playing yet)
static int g_now_playing_index = -1;

// Multi-song "play next" queue. A FIFO of up to 9 playlist indices the user
// builds by holding A on rows in the track list. The front of the queue plays
// as soon as the current track ends (or on the next skip); the whole queue is
// persisted to SD in the resume file. In the track list's left margin the front
// entry shows a ">" marker and the rest show their 1-based position digit (2..9)
// — so 9 is the hard cap (no room for a two-char "10" in that margin).
#define MP3_QUEUE_MAX 9
// Entries are full `int` playlist indices to match g_track_count/current_index/
// etc. — no ceiling below INT_MAX (well past the 4096+ tracks the player supports).
static int     g_queue[MP3_QUEUE_MAX];   // playlist indices; only [0..g_queue_len) valid
static uint8_t g_queue_len = 0;          // entries currently in the queue

// The screen each entry was queued FROM, kept in lockstep with g_queue.
// With shuffle OFF a queued track takes you where it came from: playing it
// moves the playback context there, so "next" continues in that album after the
// track you queued rather than teleporting back to whatever you were browsing
// from. (Shuffle ON deliberately does NOT do this -- there the whole point of a
// queue entry is a detour that leaves your shuffle order and place intact.)
// Values are MP3_NAV_* / a group name hash; the enum is defined much further
// down, but MP3_NAV_SONGS is 0, so zeroed entries already mean "from Songs".
typedef struct {
    uint8_t  nav;
    uint32_t group_hash;
} mp3_queue_ctx_t;
static mp3_queue_ctx_t g_queue_ctx[MP3_QUEUE_MAX];

// Transient "Queue full (9)" notice shown in the left hint bar when a hold-A add
// is rejected because the queue is already at MP3_QUEUE_MAX. Non-zero = flashing
// until this us deadline, then the hint reverts to the now-playing track name.
#define MP3_QUEUE_FULL_FLASH_MS 1200
static uint64_t g_queue_full_flash_until = 0;

// Set by the menu's "Clear Queue" action; the mp3 loop rebuilds the track list
// once the menu overlay is gone so the position markers refresh.
static bool g_queue_dirty = false;

// The digit shown in the margin per queue slot: slot 0 is "up next" (">"),
// the rest show their position number.
static const char *const MP3_QUEUE_MARK_STR[MP3_QUEUE_MAX] = {
    ">", "2", "3", "4", "5", "6", "7", "8", "9"
};

// Position of a track in the queue (0-based), or -1 if it isn't queued.
static int8_t mp3_queue_pos(int idx) {
    for (uint8_t i = 0; i < g_queue_len; i++)
        if (g_queue[i] == idx) return (int8_t)i;
    return -1;
}

// Hold-A on a row: add it to the back of the queue if it isn't queued, else
// remove it (and shift the rest down so positions renumber). nav/hash are the
// screen it was queued from -- the caller reads them off the view, which is the
// only place that knows.
static void mp3_queue_toggle(int idx, uint8_t nav, uint32_t group_hash) {
    int8_t pos = mp3_queue_pos(idx);
    if (pos >= 0) {
        for (uint8_t i = (uint8_t)pos; i + 1 < g_queue_len; i++) {
            g_queue[i]     = g_queue[i + 1];
            g_queue_ctx[i] = g_queue_ctx[i + 1];
        }
        g_queue_len--;
    } else if (g_queue_len < MP3_QUEUE_MAX) {
        g_queue_ctx[g_queue_len].nav        = nav;
        g_queue_ctx[g_queue_len].group_hash = group_hash;
        g_queue[g_queue_len++] = idx;
    }
}

static void mp3_queue_clear(void) {
    g_queue_len = 0;
}

// Take the next queued track (front of the FIFO), or -1 if the queue is empty.
// nav_out/hash_out receive the screen it was queued from (both optional).
static int mp3_queue_pop(uint8_t *nav_out, uint32_t *hash_out) {
    if (g_queue_len == 0) return -1;
    int v = g_queue[0];
    if (nav_out)  *nav_out  = g_queue_ctx[0].nav;
    if (hash_out) *hash_out = g_queue_ctx[0].group_hash;
    for (uint8_t i = 0; i + 1 < g_queue_len; i++) {
        g_queue[i]     = g_queue[i + 1];
        g_queue_ctx[i] = g_queue_ctx[i + 1];
    }
    g_queue_len--;
    return v;
}

// --- Track-list status markers (now-playing play glyph / play-next ">") ------
// Drawn as a small overlay layer rather than as part of each row, so they sit
// in the list's existing left margin without changing any row styling/indent.
// (A row would otherwise have to draw outside its own bounds to reach that
// margin.) They are children of the list's parent container and re-created on
// every list redraw.
// At most one marker per visible row (now-playing glyph OR a queue-position
// digit), so cap at the number of rows on screen.
#define MP3_MAX_TRACK_MARKERS VISIBLE_ITEMS
#define MP3_TRACK_MARK_NUDGE  (-1)  // x offset of the marker's right edge vs the row's left edge
// Glyph for the currently-playing row.
#define MP3_NOW_PLAYING_GLYPH  LV_SYMBOL_PLAY
// Vertical trim for the font glyph vs the row text (+down / -up). Only used when
// MP3_NOW_PLAYING_CUSTOM_GLYPH is off — see the note there for why no value of
// this can look right.
#define MP3_NOW_PLAYING_Y_NUDGE 0

// --- Why the now-playing mark is not the font's play glyph -------------------
// In Montserrat 10 (line box 11px, baseline on row 9) LV_SYMBOL_PLAY has a 9x11
// box at ofs_y -2, so it inks rows 0..10 — the ENTIRE line box, 2px above the
// capitals and 2px below the baseline, with its centre on row 5.0. The text it
// sits beside centres on 5.0 for capitals but 6.0 for x-height, so mixed-case
// track names read as centred on ~5.5. A whole-pixel offset can only put the
// glyph at 5.0 (reads high) or 6.0 (reads low) — the value we actually want is
// half a pixel, which the font cannot express.
// So the mark is drawn instead as a 7x8 triangle: an EVEN height straddles the
// half pixel, landing it on rows 2..9, centre 5.5 — top on the cap line, bottom
// a pixel under the baseline. Set this to 0 to go back to the font glyph (and
// pick your poison with MP3_NOW_PLAYING_Y_NUDGE).
// Resizing: keep the height EVEN and MP3_PLAY_MARK_Y = (11 - height) / 2, or the
// half-pixel problem comes straight back.
#ifndef MP3_NOW_PLAYING_CUSTOM_GLYPH
#define MP3_NOW_PLAYING_CUSTOM_GLYPH 1
#endif
// Top of the triangle measured from the top of the row's 11px line box.
#define MP3_PLAY_MARK_Y 2

// 8-bit alpha coverage, antialiased. Alpha-only images take their colour from
// the style's img_recolor at draw time, so this one copy serves both the
// white-on-accent (selected row) and accent-on-white cases.
//
// The corners are rounded, not mitred: the shape is every point within 1.1px of
// a triangle inset by the same 1.1 (a Minkowski sum with a disc), which blunts
// the apex and both left corners while leaving the solid core and the 7x8
// bounding box untouched. Going much past ~1.2 starts hollowing out the top and
// bottom rows and the mark reads a size smaller; the inset degenerates entirely
// at the triangle's 2.32px inradius.
static const uint8_t mp3_play_mark_map[] = {
    0x12, 0x1B, 0x00, 0x00, 0x00, 0x00, 0x00,
    0xDF, 0xFB, 0x91, 0x12, 0x00, 0x00, 0x00,
    0xFF, 0xFF, 0xFF, 0xED, 0x6E, 0x04, 0x00,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xB4, 0x00,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xB4, 0x00,
    0xFF, 0xFF, 0xFF, 0xED, 0x6E, 0x04, 0x00,
    0xDF, 0xFB, 0x91, 0x12, 0x00, 0x00, 0x00,
    0x12, 0x1B, 0x00, 0x00, 0x00, 0x00, 0x00,
};
static const lv_img_dsc_t mp3_play_mark_img = {
    .header.cf          = LV_IMG_CF_ALPHA_8BIT,
    .header.always_zero = 0,
    .header.reserved    = 0,
    .header.w           = 7,
    .header.h           = 8,
    .data_size          = sizeof(mp3_play_mark_map),
    .data               = mp3_play_mark_map,
};

static lv_obj_t   *g_track_marker_objs[MP3_MAX_TRACK_MARKERS] = {0};
static lv_obj_t   *g_track_mark_rows[MP3_MAX_TRACK_MARKERS]   = {0};
static const char *g_track_mark_glyph[MP3_MAX_TRACK_MARKERS]  = {0};
static lv_color_t  g_track_mark_color[MP3_MAX_TRACK_MARKERS];
static lv_coord_t  g_track_mark_yofs[MP3_MAX_TRACK_MARKERS]   = {0};
static bool        g_track_mark_play[MP3_MAX_TRACK_MARKERS]   = {0};  // now-playing mark (vs a queue digit)
static uint8_t     g_track_mark_pending = 0;

// Delete the overlay markers currently on screen (call when leaving / rebuilding
// the track list).
static void mp3_clear_track_markers(void) {
    for (int i = 0; i < MP3_MAX_TRACK_MARKERS; i++) {
        if (g_track_marker_objs[i]) {
            lv_obj_del(g_track_marker_objs[i]);
            g_track_marker_objs[i] = NULL;
        }
    }
    g_track_mark_pending = 0;
}

// Remember that a row needs a marker; placed after the list is laid out.
// is_play marks the now-playing row, which is drawn as the triangle image
// rather than a text glyph (see MP3_NOW_PLAYING_CUSTOM_GLYPH).
static void mp3_mark_remember(lv_obj_t *row, const char *glyph, lv_color_t color,
                              lv_coord_t y_ofs, bool is_play) {
    if (g_track_mark_pending >= MP3_MAX_TRACK_MARKERS) return;
    g_track_mark_rows[g_track_mark_pending]  = row;
    g_track_mark_glyph[g_track_mark_pending] = glyph;
    g_track_mark_color[g_track_mark_pending] = color;
    g_track_mark_yofs[g_track_mark_pending]  = y_ofs;
    g_track_mark_play[g_track_mark_pending]  = is_play;
    g_track_mark_pending++;
}

// Drop the remembered markers into the list's left margin. Runs after all rows
// exist so their geometry is valid.
static void mp3_place_track_markers(lv_obj_t *list) {
    if (g_track_mark_pending <= 0) return;
    lv_obj_t *cont = lv_obj_get_parent(list);
    if (!cont) { g_track_mark_pending = 0; return; }

    lv_obj_update_layout(list);   // row coords must be valid before align_to

    for (int i = 0; i < g_track_mark_pending; i++) {
        lv_obj_t *row = g_track_mark_rows[i];
        if (!row) continue;
        lv_obj_t *mk;
#if MP3_NOW_PLAYING_CUSTOM_GLYPH
        if (g_track_mark_play[i]) {
            mk = lv_img_create(cont);
            lv_img_set_src(mk, &mp3_play_mark_img);
            lv_obj_set_style_img_recolor(mk, g_track_mark_color[i], 0);
            lv_obj_set_style_img_recolor_opa(mk, LV_OPA_COVER, 0);
            // Placed off the row's TOP, not its middle: centring a 6px mark in
            // an 11px row would round down to rows 2..7 and read high again.
            lv_obj_align_to(mk, row, LV_ALIGN_OUT_LEFT_TOP,
                            MP3_TRACK_MARK_NUDGE, MP3_PLAY_MARK_Y);
            g_track_marker_objs[i] = mk;
            continue;
        }
#endif
        mk = lv_label_create(cont);
        lv_label_set_text(mk, g_track_mark_glyph[i]);
        lv_obj_set_style_text_font(mk, LV_FONT_DEFAULT, 0);
        lv_obj_set_style_pad_all(mk, 0, 0);
        lv_obj_set_style_bg_opa(mk, LV_OPA_TRANSP, 0);
        lv_obj_set_style_text_color(mk, g_track_mark_color[i], 0);
        // Just left of the row's text edge, in the row's left margin.
        lv_obj_align_to(mk, row, LV_ALIGN_OUT_LEFT_MID, MP3_TRACK_MARK_NUDGE, g_track_mark_yofs[i]);
        g_track_marker_objs[i] = mk;
    }
    g_track_mark_pending = 0;
}

static bool g_buttons_locked   = false;   // START+SELECT toggle
static bool select_was_combo   = false;   // tracks if SELECT was used in a combo

// ===================================================================
// Always-On Display: dim-on-idle (keep the panel + LVGL alive)
// -------------------------------------------------------------------
// When g_mp3_always_on is set, the idle timeout does NOT tear the panel
// down (no shutdown_lcd / core1 park / LVGL freeze). Instead we keep Now
// Playing animating and just fade the button LEDs off + dim the backlight
// to a level between L2 and L3. A button press fades both back up. This is a
// separate, lighter state from g_mp3_inactive (which still drives lock +
// non-always-on sleep).
// The fade borrows the night-mode ramp style (1 duty unit / NIGHT_RAMP step).
// ===================================================================
#define MP3_DIM_LCD_DUTY 13  // backlight target while dimmed: between L2 and L3 (16-bit scale)

static bool     g_mp3_dimmed       = false;  // true while in the always-on dim-idle state
static uint16_t mp3_dim_saved_lcd  = 0;      // pre-dim backlight, restored on wake
static bool     mp3_dim_touched_lcd = false; // false when we left the backlight alone (already <= dim target)

static repeating_timer_t g_mp3_dim_timer;
static volatile bool      g_mp3_dim_ramp_running = false;
static volatile uint16_t  g_mp3_dim_lcd_target   = 0;
static volatile uint16_t  g_mp3_dim_btn_target   = 0;

// One ramp tick: nudge the LCD backlight and the button LEDs 1 duty unit toward
// their targets. Stops itself once everything has arrived. The PWR LED is left
// alone on purpose — it stays at the display-set level through the dim.
static bool mp3_dim_ramp_cb(repeating_timer_t *rt) {
    (void)rt;
    bool done = true;

    // Step by LED_SCALE/tick (clamped to the remaining gap so we land exactly on the
    // target even when it isn't a multiple of LED_SCALE) — keeps the old fade speed
    // on the 25x-wider duty scale.
    if (lcd_led_duty_cycle != g_mp3_dim_lcd_target) {
        bool up = lcd_led_duty_cycle < g_mp3_dim_lcd_target;
        uint16_t gap = up ? g_mp3_dim_lcd_target - lcd_led_duty_cycle
                          : lcd_led_duty_cycle - g_mp3_dim_lcd_target;
        adjust_brightness(GPIO_LCD_LED, &lcd_led_duty_cycle,
                          gap < LED_SCALE ? gap : LED_SCALE, up, false);
        if (lcd_led_duty_cycle != g_mp3_dim_lcd_target) done = false;
    }
    if (button_led_duty_cycle != g_mp3_dim_btn_target) {
        bool up = button_led_duty_cycle < g_mp3_dim_btn_target;
        uint16_t gap = up ? g_mp3_dim_btn_target - button_led_duty_cycle
                          : button_led_duty_cycle - g_mp3_dim_btn_target;
        adjust_brightness(GPIO_BUTTON_LED, &button_led_duty_cycle,
                          gap < LED_SCALE ? gap : LED_SCALE, up, false);
        if (button_led_duty_cycle != g_mp3_dim_btn_target) done = false;
    }

    if (done) { g_mp3_dim_ramp_running = false; return false; }
    return true;
}

static void mp3_dim_start_ramp(uint16_t lcd_target, uint16_t btn_target) {
    if (g_mp3_dim_ramp_running) {
        cancel_repeating_timer(&g_mp3_dim_timer);
        g_mp3_dim_ramp_running = false;
    }
    g_mp3_dim_lcd_target = lcd_target;
    g_mp3_dim_btn_target = btn_target;
    g_mp3_dim_ramp_running = true;
    if (!add_repeating_timer_ms(NIGHT_RAMP_INTERVAL_MS, mp3_dim_ramp_cb, NULL, &g_mp3_dim_timer)) {
        // Timer alloc failed: apply instantly so we never get stuck mid-fade.
        g_mp3_dim_ramp_running = false;
        lcd_led_duty_cycle    = lcd_target;
        button_led_duty_cycle = btn_target;
        pwm_set_chan_level(pwm_gpio_to_slice_num(GPIO_LCD_LED),
                           pwm_gpio_to_channel(GPIO_LCD_LED), lcd_target);
        pwm_set_chan_level(pwm_gpio_to_slice_num(GPIO_BUTTON_LED),
                           pwm_gpio_to_channel(GPIO_BUTTON_LED), btn_target);
        // PWR LED intentionally untouched — stays at the display-set level.
    }
}

// Enter dim-idle: stash the live brightness, fade buttons off, and fade the
// backlight to L3 only if it's currently brighter (leave dim users alone).
static void mp3_enter_dim(void) {
    g_mp3_dimmed       = true;
    saved_button_brightness = button_led_duty_cycle;  // restored on wake (shared w/ shutdown_lcd path)
    mp3_dim_saved_lcd  = lcd_led_duty_cycle;

    uint16_t lcd_target = lcd_led_duty_cycle;
    if (lcd_led_duty_cycle > MP3_DIM_LCD_DUTY) {
        lcd_target         = MP3_DIM_LCD_DUTY;
        mp3_dim_touched_lcd = true;
    } else {
        mp3_dim_touched_lcd = false;  // already at/below L3 — only the buttons drop
    }
    mp3_dim_start_ramp(lcd_target, 0);
    printf("MP3 -> dim idle (always-on)\n");
}

// Leave dim-idle: fade the backlight back to what it was (if we dimmed it) and
// fade the button LEDs back up to their saved level.
static void mp3_exit_dim(void) {
    g_mp3_dimmed = false;
    uint16_t lcd_target = mp3_dim_touched_lcd ? mp3_dim_saved_lcd : lcd_led_duty_cycle;
    mp3_dim_start_ramp(lcd_target, saved_button_brightness);
}

// Called when the Music app returns to the launcher: kill any in-flight fade and
// snap the LEDs back to their pre-dim levels so the launcher never inherits a
// dim backlight / dark buttons or an orphaned ramp timer.
static void mp3_dim_cleanup_on_exit(void) {
    if (g_mp3_dim_ramp_running) {
        cancel_repeating_timer(&g_mp3_dim_timer);
        g_mp3_dim_ramp_running = false;
    }
    if (g_mp3_dimmed) {
        if (mp3_dim_touched_lcd) {
            lcd_led_duty_cycle = mp3_dim_saved_lcd;
            pwm_set_chan_level(pwm_gpio_to_slice_num(GPIO_LCD_LED),
                               pwm_gpio_to_channel(GPIO_LCD_LED), mp3_dim_saved_lcd);
        }
        button_led_duty_cycle = saved_button_brightness;
        pwm_set_chan_level(pwm_gpio_to_slice_num(GPIO_BUTTON_LED),
                           pwm_gpio_to_channel(GPIO_BUTTON_LED), saved_button_brightness);
        g_mp3_dimmed = false;
    }
}

// Collapse the dim-idle state WITHOUT ramping the LEDs back up. Used when going
// straight from Always-On dim to a full panel-off (pocket detection): restoring
// the pre-dim brightness via PWM (as mp3_dim_cleanup_on_exit does) briefly flashes
// the backlight + button LEDs up right before shutdown_lcd turns them off. Here we
// only fix the duty-cycle VARIABLES (no PWM write), so the upcoming shutdown_lcd
// captures the real pre-dim levels for the wake-restore while the hardware stays
// dark — dim fades straight to off with no flash.
static void mp3_dim_drop_silent(void) {
    if (g_mp3_dim_ramp_running) {
        cancel_repeating_timer(&g_mp3_dim_timer);
        g_mp3_dim_ramp_running = false;
    }
    if (g_mp3_dimmed) {
        if (mp3_dim_touched_lcd) lcd_led_duty_cycle = mp3_dim_saved_lcd;
        button_led_duty_cycle = saved_button_brightness;
        g_mp3_dimmed = false;
    }
}

// Level the PWR LED goes back to when the low-battery flash ends (TIE_PWR_LED_TO_LCD).
// It mirrors the backlight the user CHOSE, not the live lcd_led_duty_cycle, which is
// held down temporarily in two places:
//   - panel off (shutdown_lcd / any SD op): set_sd_busy() zeroes it and keeps the
//     real value in sd_prev_lcd_led_duty_cycle;
//   - Music Always-On dim: faded to MP3_DIM_LCD_DUTY (13/6400), real value in
//     mp3_dim_saved_lcd.
// Restoring from the live value latched the PWR LED off whenever the battery climbed
// back over LOW_POWER_THRESHOLD during either, and nothing re-ties it afterwards.
// Dim is checked first: a panel-off taken from dim captured the dim level.
uint16_t pwr_led_tied_level(void) {
    if (g_mp3_dimmed && mp3_dim_touched_lcd) return mp3_dim_saved_lcd;
    if (g_mp3_dim_ramp_running && !g_mp3_dimmed) return g_mp3_dim_lcd_target; // fading back up
    if (__atomic_load_n(&sd_busy, __ATOMIC_ACQUIRE) && !lcd_keep_alive)
        return sd_prev_lcd_led_duty_cycle;
    return lcd_led_duty_cycle;
}

// ===================================================================
// Idle check-in: "Still listening?"
// -------------------------------------------------------------------
// When a track has been looping on repeat with no button input for
// MUSIC_CHECKIN_TIMEOUT_US, a full-screen overlay asks whether you're still
// there. Any button dismisses it; if it's ignored for MP3_CHECKIN_DISMISS_US it
// just goes idle the usual way (screen off / dim) while playback continues, and
// re-arms for another window. Opt-in via g_idle_checkin (Music/Game Settings).
// ===================================================================
static bool       g_mp3_checkin_active = false;  // overlay currently shown
static uint64_t   g_mp3_checkin_shown_us = 0;    // when the overlay went up
static lv_obj_t  *g_mp3_checkin_overlay = NULL;  // full-screen modal (NULL when hidden)

// Build the opaque full-screen "Still listening?" overlay over the live UI.
static void mp3_checkin_show_overlay(void) {
    if (g_mp3_checkin_overlay) return;
    lv_obj_t *ov = lv_obj_create(lv_scr_act());
    lv_obj_set_size(ov, DISP_HOR_RES, DISP_VER_RES);
    lv_obj_set_pos(ov, 0, 0);
    lv_obj_set_style_radius(ov, 0, 0);
    lv_obj_set_style_border_width(ov, 0, 0);
    lv_obj_set_style_pad_all(ov, 0, 0);
    lv_obj_set_style_bg_color(ov, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(ov, LV_OPA_COVER, 0);
    lv_obj_set_scrollbar_mode(ov, LV_SCROLLBAR_MODE_OFF);
    lv_obj_clear_flag(ov, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *title = lv_label_create(ov);
    lv_label_set_text(title, "Still listening?");
    lv_obj_set_style_text_color(title, lv_color_white(), 0);
    lv_obj_set_style_text_font(title, UI_FONT_10, 0);
    lv_obj_align(title, LV_ALIGN_CENTER, 0, -8);

    lv_obj_t *hint = lv_label_create(ov);
    lv_label_set_text(hint, "Press any button");
    lv_obj_set_style_text_color(hint, lv_color_hex(0xAAAAAA), 0);
    lv_obj_set_style_text_font(hint, UI_FONT_10, 0);
    lv_obj_align(hint, LV_ALIGN_CENTER, 0, 10);

    g_mp3_checkin_overlay = ov;
}

// Tear the overlay down; the live UI underneath redraws on the next handler pass.
static void mp3_checkin_hide_overlay(void) {
    if (g_mp3_checkin_overlay) {
        lv_obj_del(g_mp3_checkin_overlay);
        g_mp3_checkin_overlay = NULL;
    }
}

// ===================================================================
// Saving MP3 State and settings
// ===================================================================
typedef struct {
    uint32_t magic;           // for corruption check
    int      track_index;     // playlist index (the true queue position track)
    uint32_t position_ms;     // timestamp inside track
    bool     shuffle;
    uint8_t  repeat_mode;
    uint32_t byte_offset;     // resume point in file
    int      manual_override; // -1 if none, otherwise manually selected track to play next
    // --- v2 fields appended here so a shorter v1 file still loads: the play-next
    //     queue (front = up next). queue_len==0 for files written before this. ---
    int      queue[MP3_QUEUE_MAX];
    uint8_t  queue_len;
    // --- v3 fields appended here (design 4.1): the browsed VIEW, the playback
    //     CONTEXT and the queue's per-entry contexts. Group identity is always
    //     the NAME hash, never the group id or display position -- ids are
    //     assigned in DB-build order and every rescan reshuffles them, so a
    //     stored id would silently point at a different album. uint32/int come
    //     before the uint8s so the raw-struct dump has no ambiguous padding
    //     (finding H). ---
    uint32_t view_group_hash;            // in a group: the group you are INSIDE.
                                         // on a group LIST: the group ROW you were on.
                                         // 0 = none / Songs.
    int      view_sel_track;             // playlist index of the selected row, -1 = Back/group row
    uint32_t ctx_group_hash;             // 0 = Songs
    int      ctx_pos;                    // linear position within the context
    uint32_t queue_hash[MP3_QUEUE_MAX];  // per-entry group hash, 0 = queued from Songs
    uint8_t  view_nav;                   // MP3_NAV_*
    uint8_t  view_in_group;
    uint8_t  ctx_nav;                    // MP3_NAV_*
    uint8_t  queue_nav[MP3_QUEUE_MAX];   // per-entry MP3_NAV_*
    // --- v4: which SCREEN was up at power-off. 1 = Now Playing, 0 = a list.
    //     Restoring this is what makes a power cycle feel like a sleep/wake
    //     rather than a relaunch -- see 4.3. ---
    uint8_t  screen_now_playing;
    // --- v5: the BASENAME hash of every track the fields above name by playlist
    //     INDEX. An index only means something against the exact playlist it was
    //     saved with, and that list changes whenever a file is added, archived or
    //     the Sort pref flips -- every later index shifts by one and resume opens
    //     a different song at the old one's byte offset. The hashes let the load
    //     find each track again (mp3_resume_remap_by_name). 0 = no track. ---
    uint32_t track_hash;                         // g_playlist[track_index]
    uint32_t override_hash;                      // g_playlist[manual_override]
    uint32_t view_sel_hash;                      // g_playlist[view_sel_track]
    uint32_t queue_track_hash[MP3_QUEUE_MAX];    // g_playlist[queue[i]]
} mp3_resume_t;

#define RESUME_MAGIC 0x504D3352   // "PM3R"
#define RESUME_FILE  "mp3_resume.bin"
// A read at least this long is accepted; the appended queue fields keep their
// zeroed defaults (empty queue) for older files. Mirrors the audio-settings v1 pattern.
#define RESUME_V1_BYTES  ((UINT)offsetof(mp3_resume_t, queue))
// Bytes a v2 (queue, no view/context) file holds. Such a file still loads and
// simply restores into Songs, which is what every pre-phase-5 card carries.
#define RESUME_V2_BYTES  ((UINT)offsetof(mp3_resume_t, view_group_hash))
// Bytes a v3 (view/context, no screen) file holds. Such a file restores the view
// and the context but lands on Now Playing, which is what it always did.
#define RESUME_V3_BYTES  ((UINT)offsetof(mp3_resume_t, screen_now_playing))
// ...and a full v4 file: the end of the LAST FIELD, not sizeof. sizeof would
// include 3 bytes of TRAILING PADDING (132 vs 129), and the trailing constant is
// what the version gate compares a file's length against -- so appending a v5
// field of <= 3 bytes (another uint8_t flag, exactly what v4 was) would leave
// sizeof at 132 and every existing file would falsely test as carrying it. Use
// RESUME_END_OF() for every future trailing constant and the gate keeps working.
#define RESUME_END_OF(f) \
    ((UINT)(offsetof(mp3_resume_t, f) + sizeof(((mp3_resume_t *)0)->f)))
#define RESUME_V4_BYTES  RESUME_END_OF(screen_now_playing)
#define RESUME_V5_BYTES  RESUME_END_OF(queue_track_hash)
// The CURRENT full data length: what the writer emits, and always the newest
// version's trailing constant. Re-point it when a v6 block is appended.
#define RESUME_BYTES     RESUME_V5_BYTES

// Cards written before that fix carry 132 bytes -- sizeof, padding and all --
// for 129 bytes of data. The writer now emits exactly RESUME_BYTES, so a file
// of exactly this length is unambiguously one of those and its length is fixed
// up on read. That holds only while NO version's real length is 132: v1-v4 all
// end at or before 129, and v5 (whose uint32s start at 132, past the padding)
// ends well after it. A future version must keep clear of 132 the same way.
#define RESUME_LEGACY_PADDED_BYTES  ((UINT)132)
#define RESUME_LEGACY_DATA_BYTES    ((UINT)129)
_Static_assert(RESUME_V5_BYTES > RESUME_LEGACY_PADDED_BYTES,
               "the v5 block ends at the legacy padded length -- a real v5 file "
               "would be fixed up as a v4 one and lose its name hashes");
_Static_assert(RESUME_V4_BYTES == RESUME_LEGACY_DATA_BYTES,
               "RESUME_LEGACY_DATA_BYTES must be the v4 data length; if the v4 "
               "layout moved, every card written before that move is misread");

static mp3_resume_t g_resume = {0};
// True when the file on the card actually carried the v3 block. A v1/v2 file
// leaves the fields zeroed, which reads as "Songs" -- correct, but that is also
// what a genuine Songs session writes, so the restore needs to know which it is
// before it goes looking for a library at boot (finding D).
static bool g_resume_has_view = false;
// ...and whether it carried the v4 screen byte. A v3 file has no opinion about
// which screen was up, and the answer that reproduces its old behaviour is
// "Now Playing".
static bool g_resume_has_screen = false;
// ...and whether it carried the v5 name hashes. Without them the saved indices
// can't be checked against the playlist and are taken as they are, as before.
static bool g_resume_has_names = false;

// Fill the v3 view/context block from the live view + context state. Defined
// down with the view layer (~2000 lines below); forward-declared here because
// mp3_save_resume() is the one writer and sits well above it.
static void mp3_resume_fill_view(mp3_resume_t *r);
// Same, for the v5 name hashes. Must run AFTER every index field is written.
static void mp3_resume_fill_names(mp3_resume_t *r);

static void mp3_save_resume(int track_index, uint32_t position_ms, bool hold_sd_busy, uint32_t byte_offset) {
    shutdown_lcd(false, false);

    FIL wf;
    UINT bw;

    g_resume.magic           = RESUME_MAGIC;
    g_resume.track_index     = track_index;
    g_resume.position_ms     = position_ms;
    g_resume.shuffle         = g_shuffle_enabled;
    g_resume.repeat_mode     = (uint8_t)g_repeat_mode;
    g_resume.byte_offset     = byte_offset;
    g_resume.manual_override = g_manual_track_override;
    g_resume.queue_len       = g_queue_len;
    for (uint8_t i = 0; i < MP3_QUEUE_MAX; i++)
        g_resume.queue[i] = (i < g_queue_len) ? g_queue[i] : -1;
    mp3_resume_fill_view(&g_resume);
    mp3_resume_fill_names(&g_resume);

    if (f_open(&wf, RESUME_FILE, FA_WRITE | FA_CREATE_ALWAYS) == FR_OK) {
        // The EXACT data length, never sizeof -- see RESUME_END_OF above.
        f_write(&wf, &g_resume, RESUME_BYTES, &bw);
        f_close(&wf);
        printf("Resume saved: track=%d pos=%ums manual_override=%d\n",
               track_index, position_ms, g_manual_track_override);
    }

    if (!hold_sd_busy)
        start_lcd(false, false);
}

// Track list ordering: 0 = alphabetical by filename (default, legacy behaviour),
// 1 = "newest added" (by FAT creation date, oldest first / newest at the bottom).
// Persisted in mp3.bin; togglable from the now-playing menu.
static uint8_t g_music_sort_newest = 0;

// ===================================================================
// MP3 audio settings persistence (gain, 3D, EQ, output mode, speaker gain)
// ===================================================================
#define MP3_AUDIO_MAGIC 0x4D503353  // 'MP3S'

typedef struct {
    uint32_t magic;
    uint8_t  analog_gain;
    uint8_t  spk_gain;       // SPK_GAIN_6DB..SPK_GAIN_24DB
    uint8_t  eq_preset;
    bool     three_d_enabled;
    uint8_t  audio_output_mode;             // offset 8 — end of the v1 layout
    uint8_t  sort_newest;                   // offset 9 (was _reserved[0]): 0=name, 1=newest-added
    uint8_t  channel_mode;                  // offset 10 (was _reserved[1]): 0=stereo, 1=mono, 2=auto (spk mono / HP stereo)
    uint8_t  _reserved[1];                  // pad to the original 12-byte size
    // --- v2 fields begin at offset 12 (= old struct size), so a shorter v1
    //     file loads cleanly and these keep their defaults. ---
    uint8_t  np_bg_pref[MP3_BG_FT_COUNT];   // per-filetype background look
} mp3_audio_settings_t;

// Bytes a v1 (pre-background) file holds; a read at least this long is accepted
// and the appended fields keep their in-memory defaults (mirrors sd.h's pattern).
#define MP3_AUDIO_SETTINGS_V1_BYTES  ((UINT)offsetof(mp3_audio_settings_t, np_bg_pref))

static mp3_audio_settings_t g_mp3_saved_settings = {0};  // Track last saved state

static void mp3_init_saved_settings(void) {
    g_mp3_saved_settings.magic = MP3_AUDIO_MAGIC;
    g_mp3_saved_settings.analog_gain = g_analog_gain;
    g_mp3_saved_settings.spk_gain = (uint8_t)g_spk_gain;
    g_mp3_saved_settings.eq_preset = (uint8_t)g_eq_preset;
    g_mp3_saved_settings.three_d_enabled = g_3d_enabled;
    g_mp3_saved_settings.audio_output_mode = (uint8_t)audio_mode;
    g_mp3_saved_settings.sort_newest = g_music_sort_newest;
    g_mp3_saved_settings.channel_mode = (uint8_t)g_channel_mode;
    memcpy(g_mp3_saved_settings.np_bg_pref, g_np_bg_pref, sizeof(g_np_bg_pref));
}

void save_mp3_audio_settings(bool hold_sd_busy) {
    mp3_audio_settings_t s = {
        .magic             = MP3_AUDIO_MAGIC,
        .analog_gain       = g_analog_gain,
        .spk_gain          = (uint8_t)g_spk_gain,
        .eq_preset         = (uint8_t)g_eq_preset,
        .three_d_enabled   = g_3d_enabled,
        .audio_output_mode = (uint8_t)audio_mode,
        .sort_newest       = g_music_sort_newest,
        .channel_mode      = (uint8_t)g_channel_mode
    };
    memcpy(s.np_bg_pref, g_np_bg_pref, sizeof(s.np_bg_pref));

    // Only save if settings changed
    if (memcmp(&s, &g_mp3_saved_settings, sizeof(s)) == 0) {
        return;  // No changes, skip save
    }

    if (!hold_sd_busy) shutdown_lcd(false, false);

    sd_card_t *pSD = sd_get_by_num(0);
    FRESULT fr = f_mount(&pSD->fatfs, pSD->pcName, 1);
    if (fr != FR_OK) {
        if (!hold_sd_busy) start_lcd(false, false);
        return;
    }

    ensure_settings_dir();
    FIL fil;
    if (f_open(&fil, MP3_SETTINGS_PATH, FA_CREATE_ALWAYS | FA_WRITE) == FR_OK) {
        UINT bw;
        f_write(&fil, &s, sizeof(s), &bw);
        f_close(&fil);
        printf("I Saved mp3 audio settings (%u bytes)\n", bw);
        g_mp3_saved_settings = s;  // Update saved state
    }

    f_unmount(pSD->pcName);

    if (!hold_sd_busy) start_lcd(false, false);
}

bool load_mp3_audio_settings(bool sd_mounted) {
    sd_card_t *pSD = sd_get_by_num(0);
    FRESULT fr = FR_OK;

    if (!sd_mounted) {
        fr = f_mount(&pSD->fatfs, pSD->pcName, 1);
        if (fr != FR_OK) return false;
    }

    FIL fil;
    fr = f_open(&fil, MP3_SETTINGS_PATH, FA_READ);
    if (fr != FR_OK) {
        if (!sd_mounted) f_unmount(pSD->pcName);
        return false;
    }

    mp3_audio_settings_t s = {0};
    // Seed the appended v2 fields with the current defaults so a shorter v1 file
    // (no background prefs) leaves them untouched after the read.
    memcpy(s.np_bg_pref, g_np_bg_pref, sizeof(s.np_bg_pref));
    UINT br;
    fr = f_read(&fil, &s, sizeof(s), &br);
    f_close(&fil);

    if (!sd_mounted) {
        f_unmount(pSD->pcName);
    }

    if (fr != FR_OK || br < MP3_AUDIO_SETTINGS_V1_BYTES || s.magic != MP3_AUDIO_MAGIC) {
        return false;
    }

    // Load values into globals (do NOT call apply_eq_preset here — I2S may not be running)
    g_analog_gain = s.analog_gain;
    g_spk_gain    = (spk_gain_t)s.spk_gain;
    g_eq_preset   = (eq_preset_t)s.eq_preset;
    g_3d_enabled  = s.three_d_enabled;
    audio_mode    = (audio_output_mode_t)s.audio_output_mode;
    g_music_sort_newest = s.sort_newest ? 1 : 0;
    // v1 files have 0 here -> stereo; anything out of range falls back to stereo too
    g_channel_mode = (s.channel_mode < CH_MODE_COUNT) ? (channel_mode_t)s.channel_mode : CH_STEREO;
    memcpy(g_np_bg_pref, s.np_bg_pref, sizeof(g_np_bg_pref));
#ifndef MP3_BG_ALLOW_RANDOM
    // When Random is disabled at compile time, rewrite any persisted Random back
    // to that filetype's default so a stale pref can't select a hidden look.
    for (int i = 0; i < MP3_BG_FT_COUNT; i++)
        if (g_np_bg_pref[i] == MP3_BG_CHOICE_RANDOM)
            g_np_bg_pref[i] = g_np_bg_pref_defaults[i];
#endif

    // Apply non-EQ settings immediately — but only when music is the running app
    // (codec is initialised). The Settings app loads these values offline just to
    // seed/persist them, with is_mp3_app == false, so it must not poke the codec.
    if (is_mp3_app) {
        set_gain(g_analog_gain);
        set_spk_driver_gain(g_spk_gain);
        // 3D is resolved by apply_speaker_dsp() at the tail of apply_audio_mode()
        // -- writing it here would enable it on an occupied jack.
        apply_channel_mode();
        apply_audio_mode();
    }

    // Remember this as the loaded state (for change detection on next save)
    g_mp3_saved_settings = s;

    printf("I Loaded mp3 audio settings: gain=%d spk=%d eq=%d 3d=%d mode=%d chan=%d (mono=%d)\n",
           g_analog_gain, g_spk_gain, g_eq_preset, g_3d_enabled, audio_mode,
           (int)g_channel_mode, (int)g_mono_audio);
    return true;
}

typedef struct {
    uint32_t magic;       // "SHU3"
    int32_t  count;       // tracks in the CONTEXT this order was built over
    int32_t  pos;         // last g_true_shuffle_pos (the true queue position)
    uint32_t seed;        // PRNG seed for this permutation
    uint8_t  nav;         // context nav (MP3_NAV_*) -- 0/Songs for a whole-playlist order
    uint8_t  _pad[3];
    uint32_t group_hash;  // context group NAME hash, 0 for Songs
} mp3_shuffle_hdr_t;

// Bumped to SHU3 with the context fields: an ALBUM's saved order must never be
// applied to All Songs just because the track counts happen to match. Old files
// are ignored by the magic check and rebuilt.
#define SHUFFLE_MAGIC 0x53485533   // 'SHU3'
#define SHUFFLE_FILE  "mp3_shuffle.bin"

void toggle_speakers_if_paused() {
    audio_pause_active = paused;

    if (audio_pause_active) {
        mute_dac();
    } else if (!is_muted) {
        unmute_dac();
    }
    if (!headphones_present) audio_pause_active ? spk_off() : spk_on();
}

#define MP3_TL_SEPARATOR "-------------------------------------"

// ── Track-list row recycling ────────────────────────────────────────────────
// draw_track_list() used to lv_obj_clean() and rebuild every visible row on
// EVERY scroll step: 9 object destroys + 9 creates + ~40 style setters + two
// forced lv_obj_update_layout() passes, all churning LVGL's 16 KB lv_mem pool.
// Measured with MP3_UI_PASS_PROFILE at ~20 ms per keypress inside the controls
// block -- the single largest component of the music UI's worst-case pass, and
// on top of that it dirtied the whole list area for the following redraw.
//
// Two properties make recycling safe here:
//   1. The row COUNT is constant for a given track count. The loop emits
//      `to_show` items plus exactly one wrap separator, and to_show is
//      base_slots minus that separator -- so the total is always base_slots.
//   2. The SELECTED row is always slot 0. The window starts at
//      `start = selected % num_file`, so i==0 is the selected track and the
//      separator can never land there (raw = start < num_file at i==0).
// Together: a scroll changes nine label texts and nothing else. Selection
// styling, widths, long-modes and the ui_list_row_edges() pill all stay put.
//
// Row POINTERS are cached rather than fetched by child index, because
// ui_list_row_edges() adds its own `win` overlay child to the list, so child
// index != row index. Validity is checked against the list pointer, the child
// count at build time, and identity of slot 0 -- any external lv_obj_clean()
// or a rebuilt list zeroes the child count and forces a full rebuild.
static lv_obj_t *s_tl_rows[VISIBLE_ITEMS];
static lv_obj_t *s_tl_list      = NULL;
static uint16_t  s_tl_rows_n    = 0;
static uint16_t  s_tl_num_file  = 0;
static uint32_t  s_tl_child_cnt = 0;
static int       s_tl_sel_slot  = -1;   // slot carrying the selection styling

// Browse-view generation counter. The recycle test above compares row count and
// selected slot, both of which a VIEW SWITCH can leave unchanged -- stepping from
// Albums row 3 into a group whose track list happens to be the same length would
// otherwise retext nothing and leave the old album names on screen. Every view
// change bumps the stamp, and a stamp mismatch forces a full rebuild.
static uint32_t  s_tl_view_stamp = 0;   // bumped on every view change
static uint32_t  s_tl_stamp_seen = 0;   // stamp the cached rows were built for

static inline void mp3_view_stamp_bump(void) { s_tl_view_stamp++; }

static void mp3_tl_cache_drop(void)
{
    s_tl_list = NULL; s_tl_rows_n = 0; s_tl_num_file = 0; s_tl_child_cnt = 0;
    s_tl_sel_slot = -1;
}

// The marquee's pause, speed and animation template now live in sd.h as
// UI_MARQUEE_* / ui_label_marquee(), because every list since this one has
// copied these numbers by hand. They were settled here; sd.h is just where
// they are kept so a new screen inherits them instead of re-picking them.

// Style a freshly created row. Separator rows and unselected track rows are
// styled IDENTICALLY (that is what lets a slot switch between the two on a
// recycle without touching anything but its text).
static void mp3_tl_style_row(lv_obj_t *item, bool selected_row)
{
    lv_obj_set_style_text_font(item, LV_FONT_DEFAULT, 0);
    lv_obj_set_style_text_color(item, lv_color_black(), 0);
    lv_obj_set_style_bg_color(item, lv_color_hex(0xFFFFFF), 0);

    if (selected_row) {
        lv_obj_set_style_bg_color(item, lv_color_hex(ACCENT_COLOR), LV_PART_MAIN);
        lv_obj_set_style_text_color(item, lv_color_hex(0xFFFFFF), 0);
        ui_label_marquee(item, true, LV_LABEL_LONG_CLIP);
        // Track list highlights the selection as a rounded pill: all four
        // corners curved wherever the row sits, not just at the ends of the
        // list. Passing first+last takes the both-ends branch, which keeps
        // the bar inside the row so neither end gets clipped square.
        ui_list_row_edges(item, true, true, lv_color_hex(ACCENT_COLOR));
    } else {
        lv_obj_set_width(item, DISP_HOR_RES - 30);
        ui_label_marquee(item, false, LV_LABEL_LONG_CLIP);
    }
}

// The generic row list. This is the original draw_track_list() body with the
// playlist dereferences replaced by two callbacks, so Songs, the Albums/Artists
// group lists and a group's track list all render through the same hard-won
// code (wrap separator, row recycling, marquee re-seed, marker overlay).
//
//   text_cb(row)  -> what the row says
//   track_cb(row) -> the PLAYLIST index behind the row, or -1 for rows that
//                    aren't tracks (a "< Back" row, an album/artist row). A
//                    negative return simply means "no now-playing/queue marker".
//
// `num_rows` is rows on the current screen and `selected` is a ROW, not a
// playlist index -- see design finding J: g_selected_file stays the playlist
// index, g_view.sel is the row.
static void draw_row_list(lv_obj_t *list,
                          uint16_t num_rows,
                          uint16_t selected,
                          const char *(*text_cb)(int row),
                          int (*track_cb)(int row))
{
    mp3_clear_track_markers();   // drop the previous overlay markers

    const uint16_t num_file = num_rows;

    if (num_file == 0) {
        lv_obj_clean(list);
        mp3_tl_cache_drop();
        return;
    }

    // Start from the selected track (your "page start")
    uint16_t start = selected % num_file;

    // Base number of slots we want on screen, and whether this window crosses
    // the end of the list (which is what earns a wrap separator).
    //
    // Three cases, and the short one is the subtle one:
    //
    //  - SHORTER than the screen: take num_file + 1 slots -- every row plus a
    //    slot for the separator. The naive `base_slots = num_file` made
    //    `start + base_slots > num_file` true for ANY selected > 0, so the
    //    separator was carved out of the only num_file slots there were and
    //    silently dropped a row that would have fit. In a group that dropped
    //    row was "< Back". With the extra slot the separator costs nothing.
    //  - EXACTLY fills the screen: there is no room for both, so keep the rows
    //    and drop the separator. Losing a row is worse than losing a marker.
    //  - LONGER: unchanged. base_slots is the screen, and the separator marks
    //    a real wrap.
    bool short_list = (num_file < VISIBLE_ITEMS);

    uint16_t base_slots = short_list ? (uint16_t)(num_file + 1) : VISIBLE_ITEMS;

    bool will_wrap = short_list
                   ? true
                   : ((num_file > VISIBLE_ITEMS) && ((start + base_slots) > num_file));

    // If we wrap, reserve one slot for the separator
    uint16_t to_show = base_slots;
    if (will_wrap && to_show > 0) {
        to_show -= 1;
    }

    // Plan the slots first: -1 = wrap separator, else the playlist index. This
    // is the original emit order, just recorded instead of drawn, so the same
    // pass can either create rows or retext existing ones.
    int      slot[VISIBLE_ITEMS];
    uint16_t n = 0;
    bool     inserted_separator = false;

    for (uint16_t i = 0; i < to_show && n < base_slots; i++) {
        uint16_t raw = start + i;
        // If we wrap in the middle of the visible window, drop the separator HERE
        if (will_wrap && !inserted_separator && raw >= num_file) {
            slot[n++] = -1;
            inserted_separator = true;
            if (n >= base_slots) break;
        }
        slot[n++] = (int)(raw % num_file);
    }
    // Edge case: we *know* the window wraps, but the wrap point landed just
    // after the last visible item in the loop. Use the reserved slot now and
    // put the separator at the bottom.
    if (will_wrap && !inserted_separator && n < base_slots) {
        slot[n++] = -1;
    }

    // Which slot carries the selection styling. In practice this is always 0
    // (the window starts at `selected`), but it is derived rather than assumed:
    // a caller passing selected >= num_file highlights nothing, exactly as the
    // pre-recycling code did, and if it ever DOES move we rebuild rather than
    // silently leave the pill on the wrong row.
    int sel_slot = -1;
    for (uint16_t k = 0; k < n; k++) {
        if (slot[k] >= 0 && slot[k] == (int)selected) { sel_slot = (int)k; break; }
    }

    // Can the existing rows be retexted instead of rebuilt? Only `list` is
    // dereferenced here -- the cached pointers are compared, never followed, so
    // a destroyed-and-reallocated list can't turn this into a use-after-free.
    //
    // The identity probe is the LAST child, not the first: ui_list_row_edges()
    // ends with lv_obj_move_background(win) (sd.h), which parks the selection
    // pill at child index 0. Probing child 0 therefore always compared against
    // `win` and never matched a row, so this whole cache silently never
    // engaged -- measured as an unchanged ~20ms ctrl. Rows are appended and
    // nothing moves them, so the last child is always the last row (and still
    // is when the pill is skipped entirely, e.g. zero list radius).
    uint32_t child_cnt = lv_obj_get_child_cnt(list);
    bool can_recycle = (s_tl_list == list &&
                        s_tl_rows_n == n &&
                        s_tl_num_file == num_file &&
                        s_tl_sel_slot == sel_slot &&
                        s_tl_stamp_seen == s_tl_view_stamp &&
                        n > 0 &&
                        child_cnt == s_tl_child_cnt &&
                        child_cnt > 0 &&
                        lv_obj_get_child(list, (int32_t)child_cnt - 1) == s_tl_rows[n - 1]);

    if (!can_recycle) {
        lv_obj_clean(list);
        mp3_tl_cache_drop();
        for (uint16_t k = 0; k < n; k++) {
            const char *txt = (slot[k] < 0) ? MP3_TL_SEPARATOR
                                            : text_cb(slot[k]);
            lv_obj_t *item = lv_list_add_text(list, txt);
            mp3_tl_style_row(item, (int)k == sel_slot);
            s_tl_rows[k] = item;
        }
        s_tl_list      = list;
        s_tl_rows_n    = n;
        s_tl_num_file  = num_file;
        s_tl_sel_slot  = sel_slot;
        s_tl_stamp_seen = s_tl_view_stamp;
        s_tl_child_cnt = lv_obj_get_child_cnt(list);   // rows + the edge overlay
    } else {
        for (uint16_t k = 0; k < n; k++) {
            const char *txt = (slot[k] < 0) ? MP3_TL_SEPARATOR
                                            : text_cb(slot[k]);
            // Skip rows whose text is unchanged. A redraw triggered by something
            // other than movement (queue toggle, now-playing change) then costs
            // nothing but the marker pass, and the selected row's marquee is not
            // needlessly restarted.
            const char *cur = lv_label_get_text(s_tl_rows[k]);
            if (cur && strcmp(cur, txt) == 0) continue;

            // Nothing else needed for the selected row's marquee: the anim
            // template applied in mp3_tl_style_row() makes lv_label_refr_text()
            // re-seed act_time from the template on every text change, which
            // both restarts the scroll from the left and re-applies the pause.
            // (Earlier attempts here -- lv_anim_del(), then a redundant
            // lv_label_set_long_mode() -- are what the template replaces.)
            lv_label_set_text(s_tl_rows[k], txt);
        }
    }

    // Remember rows that need a status marker; drawn as a separate overlay
    // after layout so we don't touch row styling/indent. On the selected
    // row the marker goes white to read against the accent highlight,
    // otherwise accent on the white margin.
    for (uint16_t k = 0; k < n; k++) {
        if (slot[k] < 0) continue;
        // Rows that aren't tracks (a "< Back" row, an album/artist row) return
        // -1 and simply carry no marker.
        int track = track_cb(slot[k]);
        if (track < 0) continue;
        uint16_t idx  = (uint16_t)track;
        int8_t   qpos = mp3_queue_pos(idx);
        if (idx == g_now_playing_index || qpos >= 0) {
            bool now_playing = (idx == g_now_playing_index);
            // "Is this the selected row" -- compared as a ROW, because the row
            // and the playlist index are only the same number in Songs view.
            lv_color_t mark_color = ((int)k == sel_slot)
                ? lv_color_hex(0xFFFFFF)
                : lv_color_hex(ACCENT_COLOR);
            // Now-playing glyph wins if this row is both playing and queued.
            mp3_mark_remember(s_tl_rows[k],
                now_playing ? MP3_NOW_PLAYING_GLYPH : MP3_QUEUE_MARK_STR[qpos],
                mark_color,
                now_playing ? MP3_NOW_PLAYING_Y_NUDGE : 0,
                now_playing);
        }
    }

    // Overlay the now-playing / play-next markers in the left margin now that
    // every row exists and is laid out.
    mp3_place_track_markers(list);
}

// ── draw_track_list: the raw-playlist provider ──────────────────────────────
// Kept for the callers that draw a plain char[][] that is NOT the browse view:
// the "loading" skeleton at music start. Everything inside the running player
// draws through mp3_draw_view() instead, so it follows Songs/Albums/Artists.
static char    (*s_tl_files)[MP3_MAX_PATH_LEN] = NULL;

static const char *mp3_files_row_text(int row) {
    return basename_from_path(s_tl_files[row]);
}
static int mp3_files_row_track(int row) { return row; }

void draw_track_list(lv_obj_t *list,
                     char filenames[][MP3_MAX_PATH_LEN],
                     uint16_t num_file,
                     uint16_t selected,
                     uint16_t page_start)
{
    (void)page_start;   // never read: the window always starts at `selected`
    if (s_tl_files != filenames) {
        s_tl_files = filenames;
        mp3_view_stamp_bump();   // different backing array => never recycle across it
    }
    draw_row_list(list, num_file, selected, mp3_files_row_text, mp3_files_row_track);
}

typedef struct {
    char title[96];
    char artist[96];
    char album[96];
    // Appended for the Albums/Artists library (music_lib.h): raw TRCK/TPOS text
    // ("3", "3/12"). Playback ignores these; only the library parses them.
    char track[8];
    char disc[8];
} mp3_tags_t;

mp3_tags_t *g_mp3_tags = NULL;
static bool mp3_tags_ensure_alloc(void) {
    if (g_mp3_tags) return true;
    g_mp3_tags = (mp3_tags_t *)calloc(1, sizeof(mp3_tags_t));
    return (g_mp3_tags != NULL);
}

typedef struct {
    FIL file;
    bool eof;

    mp3_tags_t tags;
} mp3_stream_t;

static uint32_t id3_syncsafe_u32(const uint8_t b[4]) {
    return ((uint32_t)(b[0] & 0x7F) << 21) |
           ((uint32_t)(b[1] & 0x7F) << 14) |
           ((uint32_t)(b[2] & 0x7F) << 7)  |
           ((uint32_t)(b[3] & 0x7F) << 0);
}

static uint32_t be32_u32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  | ((uint32_t)p[3] << 0);
}

static void trim_trailing_spaces(char *s) {
    size_t n = strlen(s);
    while (n > 0 && (s[n-1] == ' ' || s[n-1] == '\0')) {
        s[n-1] = '\0';
        n--;
    }
}

// Convert an ISO-8859-1 (Latin-1) byte string to UTF-8 so accented characters
// (é, à, ñ, ü, ç, …) render correctly under LVGL, which expects UTF-8.
// Bytes 0x00-0x7F copy through unchanged; 0x80-0xFF expand to a 2-byte sequence.
// Stops at the first NUL or after src_len bytes; always NUL-terminates dst.
static void latin1_to_utf8(char *dst, size_t dstsz, const uint8_t *src, size_t src_len) {
    if (!dst || dstsz == 0) return;
    size_t n = 0;
    for (size_t i = 0; i < src_len && src[i] != '\0'; i++) {
        uint8_t c = src[i];
        if (c < 0x80) {
            if (n + 1 >= dstsz) break;          // room for byte + NUL
            dst[n++] = (char)c;
        } else {
            if (n + 2 >= dstsz) break;          // room for 2 bytes + NUL
            dst[n++] = (char)(0xC0 | (c >> 6));
            dst[n++] = (char)(0x80 | (c & 0x3F));
        }
    }
    dst[n] = '\0';
}

static void copy_text_frame(char *dst, size_t dstsz, const uint8_t *payload, size_t payload_sz) {
    if (!dst || dstsz == 0) return;
    dst[0] = '\0';
    if (!payload || payload_sz < 1) return;

    uint8_t enc = payload[0];
    const uint8_t *txt = payload + 1;
    size_t txt_sz = payload_sz - 1;

    // enc: 0=ISO-8859-1, 1=UTF-16 w/BOM, 2=UTF-16BE, 3=UTF-8
    if (enc == 3) {
        // UTF-8: already what LVGL wants; copy bytes, stop at first '\0'
        size_t n = 0;
        while (n + 1 < dstsz && n < txt_sz && txt[n] != '\0') {
            dst[n] = (char)txt[n];
            n++;
        }
        dst[n] = '\0';
        trim_trailing_spaces(dst);
        return;
    }

    if (enc == 0) {
        // ISO-8859-1: transcode to UTF-8 so accented letters render under LVGL
        latin1_to_utf8(dst, dstsz, txt, txt_sz);
        trim_trailing_spaces(dst);
        return;
    }

    // UTF-16 (enc 1 = w/BOM, enc 2 = big-endian, no BOM).
    bool le = (enc != 2);   // default LE unless explicitly UTF-16BE
    if (txt_sz >= 2) {
        if (txt[0] == 0xFF && txt[1] == 0xFE) { le = true;  txt += 2; txt_sz -= 2; }
        else if (txt[0] == 0xFE && txt[1] == 0xFF) { le = false; txt += 2; txt_sz -= 2; }
    }

    // Encode each BMP code unit as UTF-8 (surrogate pairs are rare in tags; left as-is).
    size_t n = 0;
    for (size_t i = 0; i + 1 < txt_sz; i += 2) {
        uint8_t lo = le ? txt[i] : txt[i+1];
        uint8_t hi = le ? txt[i+1] : txt[i];
        uint32_t cp = (uint32_t)lo | ((uint32_t)hi << 8);

        if (cp == 0) break;

        if (cp < 0x80) {
            if (n + 1 >= dstsz) break;
            dst[n++] = (char)cp;
        } else if (cp < 0x800) {
            if (n + 2 >= dstsz) break;
            dst[n++] = (char)(0xC0 | (cp >> 6));
            dst[n++] = (char)(0x80 | (cp & 0x3F));
        } else {
            if (n + 3 >= dstsz) break;
            dst[n++] = (char)(0xE0 | (cp >> 12));
            dst[n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            dst[n++] = (char)(0x80 | (cp & 0x3F));
        }
    }
    dst[n] = '\0';
    trim_trailing_spaces(dst);
}

static void parse_id3v1(const uint8_t *tag128, size_t sz, mp3_tags_t *out) {
    if (!tag128 || sz < 128 || !out) return;
    if (memcmp(tag128, "TAG", 3) != 0) return;

    // ID3v1 fields are ISO-8859-1, 30 bytes each, space/NUL padded.
    // Transcode to UTF-8 so accented characters render under LVGL.
    latin1_to_utf8(out->title,  sizeof(out->title),  tag128 + 3,  30);
    latin1_to_utf8(out->artist, sizeof(out->artist), tag128 + 33, 30);
    latin1_to_utf8(out->album,  sizeof(out->album),  tag128 + 63, 30);

    trim_trailing_spaces(out->title);
    trim_trailing_spaces(out->artist);
    trim_trailing_spaces(out->album);
}

static void parse_id3v2(const uint8_t *raw, size_t raw_sz, mp3_tags_t *out) {
    if (!raw || raw_sz < 10 || !out) return;
    if (memcmp(raw, "ID3", 3) != 0) return;

    uint8_t ver = raw[3];          // 3 = ID3v2.3, 4 = ID3v2.4
    uint8_t flags = raw[5];
    uint32_t tag_size = id3_syncsafe_u32(raw + 6); // size excludes 10-byte header
    size_t total = 10 + (size_t)tag_size;
    if (total > raw_sz) total = raw_sz;

    size_t off = 10;

    // Skip extended header if present (best-effort; differs between v2.3 and v2.4)
    if (flags & 0x40) {
        if (off + 4 <= total) {
            uint32_t extsz = (ver == 4) ? id3_syncsafe_u32(raw + off) : be32_u32(raw + off);
            off += 4;
            if (extsz <= (total - off)) off += extsz;
            if (off > total) return;
        }
    }

    while (off + 10 <= total) {
        const uint8_t *fh = raw + off;

        // Padding/end
        if (fh[0] == 0 && fh[1] == 0 && fh[2] == 0 && fh[3] == 0) break;

        char id[5] = { (char)fh[0], (char)fh[1], (char)fh[2], (char)fh[3], 0 };
        uint32_t fsz = (ver == 4) ? id3_syncsafe_u32(fh + 4) : be32_u32(fh + 4);
        // uint16_t fflags = ((uint16_t)fh[8] << 8) | fh[9];

        off += 10;
        if (fsz == 0) continue;
        if (off + fsz > total) break;

        const uint8_t *payload = raw + off;

        if (strcmp(id, "TIT2") == 0) {
            if (out->title[0] == '\0') copy_text_frame(out->title, sizeof(out->title), payload, fsz);
        } else if (strcmp(id, "TPE1") == 0) {
            if (out->artist[0] == '\0') copy_text_frame(out->artist, sizeof(out->artist), payload, fsz);
        } else if (strcmp(id, "TALB") == 0) {
            if (out->album[0] == '\0') copy_text_frame(out->album, sizeof(out->album), payload, fsz);
        } else if (strcmp(id, "TRCK") == 0) {
            if (out->track[0] == '\0') copy_text_frame(out->track, sizeof(out->track), payload, fsz);
        } else if (strcmp(id, "TPOS") == 0) {
            if (out->disc[0] == '\0') copy_text_frame(out->disc, sizeof(out->disc), payload, fsz);
        }

        off += fsz;

        // Early exit if we got everything. track/disc are in the test so a file
        // that lists TRCK after TALB still yields one; the cost of missing the
        // early exit is a few more iterations over an in-RAM buffer (the loop
        // steps frame by frame, not byte by byte), not another SD read.
        if (out->title[0] && out->artist[0] && out->album[0] &&
            out->track[0] && out->disc[0]) break;
    }
}

/* dr_mp3 metadata callback.
   NOTE: for drmp3_init(), pUserData passed to onMeta is the same pUserData you pass to init,
   so we keep tags inside mp3_stream_t. */
static void drmp3_on_meta(void *pUserData, const drmp3_metadata *m) {
    mp3_stream_t *s = (mp3_stream_t *)pUserData;
    if (!s || !m || !m->pRawData || m->rawDataSize == 0) return;

    if (m->type == DRMP3_METADATA_TYPE_ID3V2) {
        parse_id3v2((const uint8_t *)m->pRawData, m->rawDataSize, &s->tags);
    } else if (m->type == DRMP3_METADATA_TYPE_ID3V1) {
        parse_id3v1((const uint8_t *)m->pRawData, m->rawDataSize, &s->tags);
    }
}

// ===================================================================
// TEMPORARY DIAGNOSTIC (MP3_IO_PROFILE, settings.h) — splits the per-buffer
// decode time into SD I/O vs decoder CPU, for the MP3 UI-hitch investigation.
// The existing max-only counter can't distinguish "MP3 sits at 44ms and spikes
// to 68 on read buffers" from "MP3 sits near 68 constantly", and those need
// different fixes. Wraps the read callbacks of MP3/WAV/FLAC (the three that
// share fatfs_read_retry here) so the comparison is apples-to-apples.
// DELETE once the investigation is closed.
// ===================================================================
#if MP3_IO_PROFILE
static uint32_t g_prof_io_us;      // us inside f_read since last reset
static uint32_t g_prof_io_bytes;
static uint16_t g_prof_io_count;
static inline UINT prof_fatfs_read(FIL *f, void *dst, UINT len) {
    uint64_t t0 = time_us_64();
    UINT br = fatfs_read_retry(f, dst, len);
    g_prof_io_us    += (uint32_t)(time_us_64() - t0);
    g_prof_io_bytes += br;
    g_prof_io_count++;
    return br;
}
#define PROF_READ(f, d, l) prof_fatfs_read((f), (d), (l))
#else
#define PROF_READ(f, d, l) fatfs_read_retry((f), (d), (l))
#endif

// ===================================================================
// TEMPORARY DIAGNOSTIC (MP3_UI_PASS_PROFILE, settings.h) — how long one
// controls+LVGL pass takes, i.e. how long the playback loop goes without
// servicing the I2S DMA. That is what MP3_UI_RESERVE_US must cover, and it is
// NOT decode (decode runs earlier in the iteration and cannot be delayed by a
// late UI pass). DELETE once the reserve is sized.
// ===================================================================
#if MP3_UI_PASS_PROFILE
static uint64_t g_ui_pass_start = 0;   // us, 0 = no pass currently open
static uint32_t g_ui_lvgl_us   = 0;    // lv_timer_handler() cost inside this pass
static uint32_t g_ui_spin_us   = 0;    // mp3_np_bg_spin_tick() cost inside this pass
static uint32_t g_ui_ctrl_us   = 0;    // gate -> start of the LVGL block
static uint32_t g_uip_n, g_uip_sum, g_uip_max;
static uint32_t g_uip_lvgl_sum, g_uip_lvgl_max;
static uint32_t g_uip_spin_sum, g_uip_spin_max;
static uint32_t g_uip_ctrl_sum, g_uip_ctrl_max;
#endif

// ===================================================================
// MP3 direct FatFS read callback (no ring buffer — dr_mp3 buffers
// internally in DRMP3_DATA_CHUNK_SIZE (32 KB) chunks, same shape as the
// WAV/FLAC/M4A paths).
// Reads go through fatfs_read_retry() (sd.h) so a transient SPI
// error doesn't masquerade as EOF.
// pUserData is the mp3_stream_t* so drmp3_on_meta receives it too.
//
// onSeek/onTell are intentionally NOT provided (passed NULL at init).
// We pre-skip the ID3v2 tag ourselves (mp3_skip_id3v2) and resume by
// re-opening at a byte offset, so dr_mp3 only ever streams forward. A
// working onSeek would make drmp3_init() rewind to absolute byte 0 when
// it doesn't see "ID3" at the current position (our pre-skipped audio
// frames) and re-read the whole tag — including artwork — through the
// shared persistent allocator (and a tag larger than the 64 KB buffer
// would force it to realloc-grow). Forward-only avoids that.
//
// READ CLAMP (MP3_READ_CLAMP_BYTES, settings.h): dr_mp3 always asks for the
// whole free tail of pData (up to ~48 KB), which is one ~24 ms blocking SD read
// on the core0 playback loop — visible as a UI hitch. WAV/FLAC read 4 KB at a
// time (dr_wav's conv buf / dr_flac's cacheL2) at 10-30x the rate and never
// hitch, so per-read SIZE is the axis that matters, not frequency. Clamping
// here gives MP3 the same profile. Safe because only a ZERO return means EOF
// (drmp3__on_read_clamped, dr_mp3.h): a short non-zero read just leaves dataSize
// below MIN and dr_mp3 refills again on the next frame.
// ===================================================================
static size_t mp3_fatfs_read(void *pUserData, void *pBufferOut, size_t bytesToRead) {
    mp3_stream_t *s = (mp3_stream_t *)pUserData;
#if MP3_READ_CLAMP_BYTES
    if (bytesToRead > (size_t)MP3_READ_CLAMP_BYTES) bytesToRead = (size_t)MP3_READ_CLAMP_BYTES;
#endif
    return (size_t)PROF_READ(&s->file, pBufferOut, (UINT)bytesToRead);
}

// ===================================================================
// WAV direct FatFS I/O callbacks (no ring buffer needed for WAV)
// ===================================================================
static size_t wav_fatfs_read(void *pUserData, void *pBufferOut, size_t bytesToRead) {
    FIL *f = (FIL *)pUserData;
    return (size_t)PROF_READ(f, pBufferOut, (UINT)bytesToRead);
}

static drwav_bool32 wav_fatfs_seek(void *pUserData, int offset, drwav_seek_origin origin) {
    FIL *f = (FIL *)pUserData;
    FSIZE_t new_pos;
    if (origin == DRWAV_SEEK_SET) {
        new_pos = (FSIZE_t)offset;
    } else if (origin == DRWAV_SEEK_END) {
        new_pos = f_size(f) + (FSIZE_t)offset;  // offset is typically 0 when dr_wav measures file size
    } else {
        new_pos = f_tell(f) + (FSIZE_t)offset;  // SEEK_CUR; unsigned wrap handles negative offsets
    }
    return (f_lseek(f, new_pos) == FR_OK) ? DRWAV_TRUE : DRWAV_FALSE;
}

static drwav_bool32 wav_fatfs_tell(void *pUserData, drwav_int64 *pCursor) {
    FIL *f = (FIL *)pUserData;
    *pCursor = (drwav_int64)f_tell(f);
    return DRWAV_TRUE;
}

static void wav_estimate_track_duration(drwav *wav) {
    g_total_duration_ms = 0;
    if (!wav || wav->sampleRate == 0 || wav->totalPCMFrameCount == 0) return;
    g_total_duration_ms = (uint32_t)((uint64_t)wav->totalPCMFrameCount * 1000 / wav->sampleRate);
    printf("WAV duration: %u ms (%llu frames @ %u Hz)\n",
           g_total_duration_ms, (unsigned long long)wav->totalPCMFrameCount, wav->sampleRate);
}

// ===================================================================
// FLAC direct FatFS I/O callbacks
// ===================================================================
// Set for the duration of any dr_flac seek so the read callback below pets the
// watchdog. A seek is bounded (a seektable interval, or our own byte resync) but
// on a file with sparse seekpoints dr_flac can still fall back to decoding a
// whole seekpoint gap -- thousands of f_reads, seconds of SD time, and the 4 s
// dog fires mid-seek. Petting here costs nothing and only ever runs inside a
// seek we already know terminates.
static volatile bool g_flac_seek_active = false;

static size_t flac_fatfs_read(void *pUserData, void *pBufferOut, size_t bytesToRead) {
    FIL *f = (FIL *)pUserData;
    if (g_flac_seek_active) watchdog_update();
    return (size_t)PROF_READ(f, pBufferOut, (UINT)bytesToRead);
}

static drflac_bool32 flac_fatfs_seek(void *pUserData, int offset, drflac_seek_origin origin) {
    FIL *f = (FIL *)pUserData;
    FSIZE_t new_pos = (origin == DRFLAC_SEEK_SET) ? (FSIZE_t)offset : f_tell(f) + (FSIZE_t)offset;
    return (f_lseek(f, new_pos) == FR_OK) ? DRFLAC_TRUE : DRFLAC_FALSE;
}

static drflac_bool32 flac_fatfs_tell(void *pUserData, drflac_int64 *pCursor) {
    FIL *f = (FIL *)pUserData;
    *pCursor = (drflac_int64)f_tell(f);
    return DRFLAC_TRUE;
}

// ===================================================================
// Music-only FLAC read-ahead (the alarm keeps flac_fatfs_* above).
//
// dr_flac refills its 4 KB cacheL2 with one onRead each, so a 16-bit track
// does ~4.6 reads per audio buffer, each paying SD command overhead: 13 ms of
// I/O for 18.7 KB vs ~9 ms at the card's rate (MP3_IO_PROFILE, 2026-11-02).
// These callbacks batch the PHYSICAL reads into ~16 KB refills while dr_flac
// sees exactly the same byte stream and positions as before: tell() returns
// the logical cursor, so FLAC_READ_AHEAD_BYTES (dr_flac's own 4 KB), the seek
// cache and the resume offset (flac_ra_tell) keep their meaning.
//
// Only straight-line playback uses the window. The first read after any seek,
// and every read during a seek/resync (g_flac_seek_active), go direct, exactly
// like flac_fatfs_read -- so seek I/O is unchanged. A refill only ever starts
// where the previous read ended (physical cursor already there: no f_lseek, no
// cluster-chain walk) and is sized to END on a sector boundary, so steady-state
// refills are whole-sector multi-block reads.
//
// Single instance: attached before drflac_open, buffer allocated AFTER it
// (above the persistent dr_flac state, so freeing it can't strand a hole
// beneath it), detached at close.
// ===================================================================
#define FLAC_RA_BYTES  16384

static FIL     *s_flac_ra_fil;        // file this state belongs to (NULL = none)
static uint8_t *s_flac_ra_buf;        // NULL = direct reads only
static FSIZE_t  s_flac_ra_off;        // file offset of s_flac_ra_buf[0]
static uint32_t s_flac_ra_len;        // valid bytes in the window (0 = empty)
static FSIZE_t  s_flac_pos;           // dr_flac's logical cursor (what f_tell used to be)
static bool     s_flac_seq_ok;        // false right after a seek: next read goes direct

static void flac_ra_attach(FIL *f) {
    s_flac_ra_fil = f;
    s_flac_ra_buf = NULL;
    s_flac_ra_len = 0;
    s_flac_pos    = f_tell(f);
    s_flac_seq_ok = false;
}

static void flac_ra_detach(void) {
    free(s_flac_ra_buf);
    s_flac_ra_buf = NULL;
    s_flac_ra_fil = NULL;
    s_flac_ra_len = 0;
}

// Logical read position: the attached FLAC's cursor, else the plain f_tell.
static FSIZE_t flac_ra_tell(FIL *f) {
    return (f == s_flac_ra_fil) ? s_flac_pos : f_tell(f);
}

static size_t flac_ra_read(void *pUserData, void *pBufferOut, size_t bytesToRead) {
    FIL *f = (FIL *)pUserData;
    uint8_t *out = (uint8_t *)pBufferOut;
    size_t done = 0;
    if (g_flac_seek_active) watchdog_update();
    while (done < bytesToRead) {
        if (s_flac_ra_len && s_flac_pos >= s_flac_ra_off &&
            s_flac_pos < s_flac_ra_off + s_flac_ra_len) {
            size_t n = (size_t)(s_flac_ra_off + s_flac_ra_len - s_flac_pos);
            if (n > bytesToRead - done) n = bytesToRead - done;
            memcpy(out + done, s_flac_ra_buf + (s_flac_pos - s_flac_ra_off), n);
            done += n;
            s_flac_pos += n;
            continue;
        }
        // Refill only where the physical cursor already is (also true mid-call,
        // when the window ran out partway through this request).
        s_flac_ra_len = 0;
        if (s_flac_ra_buf && !g_flac_seek_active && s_flac_seq_ok &&
            f_tell(f) == s_flac_pos) {
            s_flac_ra_off = s_flac_pos;
            s_flac_ra_len = PROF_READ(f, s_flac_ra_buf,
                                      (UINT)(FLAC_RA_BYTES - (uint32_t)(s_flac_pos % 512u)));
            if (s_flac_ra_len == 0) break;   // EOF / read error, same as a 0 read
            continue;
        }
        // Direct: exactly what flac_fatfs_read does.
        if (f_tell(f) != s_flac_pos && f_lseek(f, s_flac_pos) != FR_OK) break;
        UINT br = PROF_READ(f, out + done, (UINT)(bytesToRead - done));
        done += br;
        s_flac_pos += br;
        break;
    }
    s_flac_seq_ok = true;
    return done;
}

static drflac_bool32 flac_ra_seek(void *pUserData, int offset, drflac_seek_origin origin) {
    FIL *f = (FIL *)pUserData;
    FSIZE_t new_pos = (origin == DRFLAC_SEEK_SET) ? (FSIZE_t)offset : s_flac_pos + (FSIZE_t)offset;
    s_flac_ra_len = 0;
    s_flac_seq_ok = false;
    FRESULT fr = f_lseek(f, new_pos);
    s_flac_pos = f_tell(f);          // FatFs clamps past-EOF seeks in read mode; mirror it
    return (fr == FR_OK) ? DRFLAC_TRUE : DRFLAC_FALSE;
}

static drflac_bool32 flac_ra_tell_cb(void *pUserData, drflac_int64 *pCursor) {
    (void)pUserData;
    *pCursor = (drflac_int64)s_flac_pos;
    return DRFLAC_TRUE;
}

// Copy at most (dst_max-1) chars from a non-null-terminated vorbis comment value.
// Finds "KEY=value" format; key comparison is case-insensitive.
static void flac_vorbis_copy_tag(const char *comment, drflac_uint32 len,
                                 const char *key, char *dst, size_t dst_max) {
    size_t klen = strlen(key);
    if (len <= klen || comment[klen] != '=') return;
    // Case-insensitive key match
    for (size_t i = 0; i < klen; i++) {
        if ((comment[i] | 0x20) != (key[i] | 0x20)) return;
    }
    const char *val = comment + klen + 1;
    drflac_uint32 vlen = len - (drflac_uint32)(klen + 1);
    if (vlen >= (drflac_uint32)dst_max) vlen = (drflac_uint32)dst_max - 1;
    memcpy(dst, val, vlen);
    dst[vlen] = '\0';
}

static void flac_meta_callback(void *pUserData, drflac_metadata *pMetadata) {
    (void)pUserData;
    if (pMetadata->type != DRFLAC_METADATA_BLOCK_TYPE_VORBIS_COMMENT) return;
    if (!g_mp3_tags) return;

    drflac_vorbis_comment_iterator it;
    drflac_init_vorbis_comment_iterator(&it,
        pMetadata->data.vorbis_comment.commentCount,
        pMetadata->data.vorbis_comment.pComments);

    drflac_uint32 clen;
    const char *comment;
    while ((comment = drflac_next_vorbis_comment(&it, &clen)) != NULL) {
        flac_vorbis_copy_tag(comment, clen, "title",  g_mp3_tags->title,  sizeof(g_mp3_tags->title));
        flac_vorbis_copy_tag(comment, clen, "artist", g_mp3_tags->artist, sizeof(g_mp3_tags->artist));
        flac_vorbis_copy_tag(comment, clen, "album",  g_mp3_tags->album,  sizeof(g_mp3_tags->album));
    }
}

static void flac_estimate_track_duration(drflac *flac) {
    g_total_duration_ms = 0;
    if (!flac || flac->sampleRate == 0 || flac->totalPCMFrameCount == 0) return;
    g_total_duration_ms = (uint32_t)((uint64_t)flac->totalPCMFrameCount * 1000 / flac->sampleRate);
    printf("FLAC duration: %u ms (%llu frames @ %u Hz)\n",
           g_total_duration_ms, (unsigned long long)flac->totalPCMFrameCount, flac->sampleRate);
}

static inline void mp3_zero_pcm_tail(i2s_sample_t *pcm,
                                     drmp3_uint64 frames_decoded,
                                     uint32_t frame_capacity,
                                     uint8_t channels) {
    if (!pcm || frames_decoded >= frame_capacity) return;

    size_t start = (size_t)frames_decoded * channels;
    size_t total = (size_t)frame_capacity * channels;
    memset(pcm + start, 0, (total - start) * sizeof(i2s_sample_t));
}

// PCM buffers are ALWAYS interleaved stereo past this point: the I2S feed clocks
// PCM_FRAME_COUNT * 2 samples per buffer no matter what the file is. Decoders
// write the file's NATIVE layout, so a mono track filled only the first half --
// the DMA then played consecutive mono samples as L,R pairs (2x speed, each ear
// every other sample) followed by a half-buffer of stale audio. Expand in place
// right after the decode: back-to-front, since sample i lands at 2i/2i+1 >= i, a
// write never clobbers a not-yet-read sample. >2 channels is rejected at open
// (it would overrun the stereo-sized buffer during the decode itself).
static inline uint64_t mp3_pcm_mono_to_stereo(i2s_sample_t *pcm, uint64_t frames,
                                              uint32_t src_channels) {
    if (src_channels == 1 && pcm) {
        for (size_t i = (size_t)frames; i-- > 0; )
            pcm[2u * i] = pcm[2u * i + 1u] = pcm[i];
    }
    return frames;
}

#if ENABLE_ESP && USE_I2S_32BIT
// ---------------------------------------------------------------------------
// 48k -> 44.1k resample for the Bluetooth path.
//
// WHY THIS EXISTS: Bluedroid's A2DP source hardcodes its PCM feeding rate to
// 44100 (btc_a2dp_source_setup_codec(), "for now hardcode 44.1 khz"), and there
// is no public API or Kconfig to change it. Its encoder CAN run at 48k, but the
// only reconfigure path (btc_a2dp_source_pcm2sbc_init) just re-inits the local
// SBC encoder -- it never renegotiates AVDTP with the sink, so switching mid
// stream would emit 48k frames inside a stream the sink negotiated at 44.1k.
// Doing it natively means patching IDF itself, which we can't reach from our
// component. So we meet the ESP where it is: hand it 44.1k always. A 48k track
// otherwise plays ~8.8% slow and ~1.4 semitones flat over BT.
//
// IN PLACE IS SAFE, and only for DOWN-sampling: output frame i reads source
// position i*src_rate/44100, and src_rate > 44100 makes that >= i, so the read
// cursor is always at or ahead of the write cursor and we never clobber input we
// still need. Up-sampling would clobber (and overrun), hence the guard below --
// sub-44.1k tracks are left alone rather than corrupted.
//
// `phase_q16` carries the fractional read position across buffers so the rate is
// exact long-term (resetting it each buffer would drift and tick every 139 ms).
// Linear interpolation is plenty here: the result is SBC-encoded (lossy) straight
// afterwards, and this costs ~0.3 ms against a ~120 ms decode.
//
// Returns the number of output frames now valid in `pcm`.
static inline uint32_t mp3_resample_to_44100_inplace(i2s_sample_t *pcm,
                                                     uint32_t in_frames,
                                                     uint32_t src_rate,
                                                     uint8_t channels,
                                                     uint32_t *phase_q16)
{
    if (!pcm || !in_frames || !channels || src_rate <= 44100u) {
        if (phase_q16) *phase_q16 = 0;
        return in_frames;                    // nothing to do (or unsafe to do)
    }

    const uint32_t step = (uint32_t)(((uint64_t)src_rate << 16) + 22050u) / 44100u;
    uint32_t pos = phase_q16 ? *phase_q16 : 0;
    uint32_t out = 0;

    while ((pos >> 16) < in_frames) {
        const uint32_t i0   = pos >> 16;
        const uint32_t frac = pos & 0xFFFFu;
        // Clamp the tail: the very last frame has no successor to interpolate
        // toward. Worst case is a sub-sample error once per buffer -- inaudible,
        // and far simpler than carrying a frame across the rotation.
        const uint32_t i1 = (i0 + 1u < in_frames) ? (i0 + 1u) : i0;

        for (uint8_t c = 0; c < channels; ++c) {
            // Samples are int16<<16; interpolate on the int16 values so the
            // difference can't overflow, then re-widen.
            const int32_t a = (int32_t)(pcm[(size_t)i0 * channels + c] >> 16);
            const int32_t b = (int32_t)(pcm[(size_t)i1 * channels + c] >> 16);
            const int32_t v = a + (int32_t)((((int64_t)(b - a)) * (int32_t)frac) >> 16);
            pcm[(size_t)out * channels + c] = (i2s_sample_t)(v << 16);
        }
        pos += step;
        ++out;
    }

    // Leftover fractional position carries into the next buffer.
    if (phase_q16) *phase_q16 = pos - (in_frames << 16);
    return out;
}
#endif  // ENABLE_ESP && USE_I2S_32BIT

#if USE_I2S_32BIT

// dr_mp3 is fixed-point — s16 is its NATIVE output. Decode straight into the s32
// destination as s16 (fills the low half), then widen each sample <<16 in place,
// back-to-front so a write never clobbers a not-yet-read sample. No scratch buffer,
// no chunking. (Must NOT use drmp3_read_pcm_frames_f32(): it puts a 16KB
// `float pTempF32[4096]` on the stack, overflowing the 8KB core stack.) Same <<16
// widening the GB path uses, and matches how drflac writes s32 straight into this buffer.
static inline drmp3_uint64 mp3_read_pcm_frames_s32(drmp3 *mp3, drmp3_uint64 frames_to_read, int32_t *out_s32) {
    drmp3_uint64 got = drmp3_read_pcm_frames_s16(mp3, frames_to_read, (int16_t *)out_s32);
    uint32_t channels = mp3->channels ? mp3->channels : 2;
    const int16_t *src = (const int16_t *)out_s32;
    for (size_t i = (size_t)got * channels; i-- > 0; )
        out_s32[i] = (int32_t)src[i] << 16;
    return got;
}

// Same trick for 16-bit PCM WAV. dr_wav's own s32 path stages through its 4KB
// g_drwav_conv_buf, i.e. SIX separate f_reads per 6144-frame buffer (~30 ms of
// blocking SD I/O every 128 ms at 48 kHz, all of it taken out of the UI window).
// Reading the raw little-endian samples in ONE f_read lets FatFs do a single
// multi-sector transfer. Anything else (24/32-bit, float, big-endian, ADPCM)
// keeps dr_wav's path.
static inline drwav_uint64 wav_read_pcm_frames_s32(drwav *wav, drwav_uint64 frames_to_read, int32_t *out_s32) {
    bool le_container = wav->container == drwav_container_riff ||
                        wav->container == drwav_container_rf64 ||
                        wav->container == drwav_container_w64;
    if (wav->translatedFormatTag != DR_WAVE_FORMAT_PCM || wav->bitsPerSample != 16 || !le_container)
        return drwav_read_pcm_frames_s32(wav, frames_to_read, (drwav_int32 *)out_s32);
    drwav_uint64 got = drwav_read_pcm_frames_le(wav, frames_to_read, out_s32);
    const int16_t *src = (const int16_t *)out_s32;
    for (size_t i = (size_t)got * wav->channels; i-- > 0; )
        out_s32[i] = (int32_t)src[i] << 16;
    return got;
}
#endif


// ===================================================================
// Playlist storage (HEAP-BASED, in PSRAM via malloc)
// ===================================================================

// Pointer to N×MP3_MAX_PATH_LEN block
static char (*g_playlist)[MP3_MAX_PATH_LEN] = NULL;
static int   g_track_count  = 0;
static int   g_playlist_cap = 0;
// True once a complete, sorted playlist is sitting in g_playlist and is safe to
// play without re-scanning. play_mp3_stream() checks this to skip its own scan.
// Set by the home-screen prefetch (below).
static bool  g_playlist_prefetched = false;
// True once mp3_playlist_trim() has shrunk g_playlist to its track count: the
// list is finished and has no room left to scan into.
static bool  g_playlist_trimmed = false;

// Parallel to g_playlist: a per-track "date added to the SD card" key, taken from
// the FAT *creation* timestamp (not the modified time, which is usually the file's
// original encode date). Packed (fcrdate<<16 | fcrtime) so a plain unsigned
// compare is chronological. Kept in lockstep with g_playlist through every sort.
//
// psram_malloc(), like g_track_mod below: at MP3_MAX_TRACKS this is 80 KB, and
// the SRAM-first malloc() would happily park it in an SRAM hole on the home
// screen (where the prefetch allocates it) and carry it into Music, where ALAC
// has ~28 KB free.
static uint32_t *g_track_crt = NULL;

// Parallel to g_playlist as well: the FAT *modification* stamp, packed the same
// way. This one is not a sort key -- it is the second half of the music library
// cache key (design §4.5.1). Creation date alone can't see a tag rewritten in
// place (a tagger that fits the new tag in the existing padding never touches
// the file's creation stamp), so such a file stayed a cache HIT forever and the
// stale grouping stuck until the user pressed Rescan Library. Modification does
// change, so keying on both makes an in-place tag edit behave exactly like a
// replaced file: one automatic re-read at the next library load.
//
// PSRAM, not malloc(): sfe_mem_malloc() is SRAM-FIRST and this array fits, so a
// second 16 KB next to g_track_crt would take more than half of what ALAC has
// free (~28 KB). NULL is survivable -- every use is guarded and the library
// falls back to today's creation-only behaviour.
static uint32_t *g_track_mod = NULL;

// ===================================================================
// Playlist shuffle order (shuffled over the PLAYBACK CONTEXT)
// ===================================================================
// The order still holds PLAYLIST indices, exactly as it always did -- what
// changed in phase 3 is WHICH indices go into it: the tracks of the current
// playback context (an album, an artist, or all songs). Songs is the identity
// context, so an all-songs shuffle is bit-for-bit what it was before. The
// context accessors live with the view layer further down this file, so the
// four this block needs are forward-declared here. (design §3.2)
static int      ctx_count(void);
static int      ctx_track_at(int pos);
static uint8_t  ctx_nav_id(void);
static uint32_t ctx_group_hash(void);

// A permutation of the current context's playlist indices. Always allocated for
// the WHOLE playlist, so switching to a larger context never needs a realloc.
static int *g_shuffle_order = NULL;
// Valid entries in g_shuffle_order -- ctx_count() as of the last build. Every
// wrap and every scan below is bounded by this, NOT by g_track_count.
static int  g_shuffle_n     = 0;
// Index into g_shuffle_order for the *current* track when shuffle is ON
static int  g_shuffle_pos   = 0;
// The "true" position in the shuffle queue (unaffected by manual selections)
static int  g_true_shuffle_pos = 0;

static int g_selected_file = 0;

// Shuffle state
static uint32_t g_shuffle_seed = 0;

// Simple local PRNG so we don't depend on global rand()
static uint32_t shuffle_prng_next(uint32_t *state) {
    // LCG: X_{n+1} = aX_n + c  (Numerical Recipes constants)
    *state = (*state * 1664525u) + 1013904223u;
    return *state;
}

static uint32_t shuffle_generate_seed(void) {
    uint32_t seed = (uint32_t)time_us_64();

    struct tm now_tm;
    if (mcp7940n_get_tm(RTC_I2C_PORT, &now_tm)) {
        time_t epoch = mktime(&now_tm);
        if (epoch != (time_t)-1) {
            seed ^= (uint32_t)epoch;
        }
    }

    if (seed == 0) seed = 1;  // avoid zero state
    return seed;
}

// Position of a playlist index in the shuffle order, or -1 when it isn't in the
// order at all. "Not found" is NORMAL now: a queued track can come from outside
// the context entirely. Every caller must leave its cursor alone on -1 rather
// than fall through to 0, which would silently jump the queue position.
static int shuffle_pos_of(int track_index) {
    if (!g_shuffle_order || track_index < 0)
        return -1;
    for (int i = 0; i < g_shuffle_n; i++) {
        if (g_shuffle_order[i] == track_index)
            return i;
    }
    return -1;
}

static void build_shuffle_order_from_seed(uint32_t seed) {
    if (g_track_count <= 0)
        return;

    if (!g_shuffle_order) {
        // Explicit PSRAM heap: 80 KB at 20k tracks, and malloc() is SRAM-first
        // -- this runs at Music start, before the decoders take their SRAM.
        g_shuffle_order = (int *)psram_malloc(sizeof(int) * g_track_count);
        if (!g_shuffle_order) {
            printf("shuffle malloc fail\n");
            g_shuffle_n = 0;
            return;
        }
    }

    // Fill from the CONTEXT rather than 0..N-1. A row that doesn't resolve to a
    // track is skipped rather than written as 0 -- writing 0 would duplicate
    // track 0 into the order and drop another track out of it.
    int n = ctx_count();
    if (n > g_track_count) n = g_track_count;
    int fill = 0;
    for (int i = 0; i < n; i++) {
        int t = ctx_track_at(i);
        if (t >= 0 && t < g_track_count)
            g_shuffle_order[fill++] = t;
    }
    g_shuffle_n = fill;
    if (fill <= 0)
        return;

    uint32_t state = (seed == 0) ? 1u : seed;

    // Fisher–Yates using our local PRNG
    for (int i = fill - 1; i > 0; --i) {
        uint32_t r = shuffle_prng_next(&state);
        int j = (int)(r % (uint32_t)(i + 1));

        int tmp              = g_shuffle_order[i];
        g_shuffle_order[i]   = g_shuffle_order[j];
        g_shuffle_order[j]   = tmp;
    }
}

// Build shuffle order using Fisher–Yates, and ensure current_track is first
static void build_shuffle_order(int current_track_index) {
    if (g_track_count <= 0)
        return;

    // Fresh seed for a new shuffle permutation
    g_shuffle_seed = shuffle_generate_seed();

    // Build permutation from that seed
    build_shuffle_order_from_seed(g_shuffle_seed);

    // Default to start at index 0
    g_shuffle_pos = 0;
    g_true_shuffle_pos = 0;
    g_manual_track_override = -1;

    // Anchor on the current track if it is IN this context. Building an album's
    // order while a song from elsewhere plays is normal (that song is a one-off
    // on top), and then the anchor simply stays at 0.
    int p = shuffle_pos_of(current_track_index);
    if (p >= 0) {
        g_shuffle_pos      = p;
        g_true_shuffle_pos = p;
    }
}

static void shuffle_save_state(bool hold_sd_busy) {
    if (!g_shuffle_order || g_shuffle_n <= 0 || g_shuffle_seed == 0)
        return;

    shutdown_lcd(false, false);

    FIL f;
    UINT bw;

    mp3_shuffle_hdr_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.magic      = SHUFFLE_MAGIC;
    hdr.count      = g_shuffle_n;    // the CONTEXT's size, which is what was shuffled
    hdr.pos        = g_true_shuffle_pos;  // Save the true queue position, not current
    hdr.seed       = g_shuffle_seed;
    hdr.nav        = ctx_nav_id();
    hdr.group_hash = ctx_group_hash();

    if (f_open(&f, SHUFFLE_FILE, FA_WRITE | FA_CREATE_ALWAYS) == FR_OK) {
        f_write(&f, &hdr, sizeof(hdr), &bw);
        f_close(&f);
    }

    if (!hold_sd_busy)
        start_lcd(false, false);
}

static bool shuffle_load_state(void) {
    FIL f;
    UINT br;
    mp3_shuffle_hdr_t hdr;

    if (f_open(&f, SHUFFLE_FILE, FA_READ) != FR_OK)
        return false;

    if (f_read(&f, &hdr, sizeof(hdr), &br) != FR_OK ||
        br != sizeof(hdr) ||
        hdr.magic != SHUFFLE_MAGIC) {

        f_close(&f);
        return false;
    }

    // A saved order belongs to ONE context. Applying an album's permutation to
    // All Songs would be a silently wrong queue, so the identity is checked
    // before the size. Phase 5 restores the context BEFORE this runs, so a
    // power-off inside a shuffled album now comes back to that same order; a
    // context that failed to restore has degraded to Songs, and the identity
    // check is exactly what stops the album's order being applied to it.
    if (hdr.nav != ctx_nav_id() || hdr.group_hash != ctx_group_hash()) {
        f_close(&f);
        return false;
    }

    // Track count mismatch → discard old shuffle state
    if (hdr.count <= 0 || hdr.count != ctx_count()) {
        f_close(&f);
        return false;
    }

    if (hdr.pos < 0 || hdr.pos >= hdr.count) {
        f_close(&f);
        return false;
    }

    if (hdr.seed == 0) {
        f_close(&f);
        return false;
    }

    f_close(&f);

    // Restore seed and rebuild permutation
    g_shuffle_seed = hdr.seed;
    build_shuffle_order_from_seed(g_shuffle_seed);

    // The permutation must have come back the same size, or the saved position
    // means something else.
    if (g_shuffle_n != hdr.count)
        return false;

    // Restore the true queue position (resume code will handle current_index separately)
    g_true_shuffle_pos = hdr.pos;
    g_shuffle_pos = hdr.pos;  // Initialize current position to the true position

    return true;
}

// Lowercase helper
static char tolower_ascii(char c) {
    if (c >= 'A' && c <= 'Z') return (char)(c + 32);
    return c;
}

// Check if name ends with ".mp3" (case-insensitive)
static bool has_mp3_extension(const char *name) {
    size_t len = strlen(name);
    if (len < 4) return false;
    const char *ext = name + len - 4;
    return (tolower_ascii(ext[0]) == '.' &&
            tolower_ascii(ext[1]) == 'm' &&
            tolower_ascii(ext[2]) == 'p' &&
            tolower_ascii(ext[3]) == '3');
}

// Check if name ends with ".wav" (case-insensitive)
static bool has_wav_extension(const char *name) {
    size_t len = strlen(name);
    if (len < 4) return false;
    const char *ext = name + len - 4;
    return (tolower_ascii(ext[0]) == '.' &&
            tolower_ascii(ext[1]) == 'w' &&
            tolower_ascii(ext[2]) == 'a' &&
            tolower_ascii(ext[3]) == 'v');
}

// Check if name ends with ".flac" (case-insensitive)
static bool has_flac_extension(const char *name) {
    size_t len = strlen(name);
    if (len < 5) return false;
    const char *e = name + len - 5;
    return (e[0]=='.' &&
            (e[1]=='f'||e[1]=='F') && (e[2]=='l'||e[2]=='L') &&
            (e[3]=='a'||e[3]=='A') && (e[4]=='c'||e[4]=='C'));
}

// Check if name ends with ".m4a" or ".alac" (case-insensitive). Both carry
// ALAC audio inside an MP4 container; ".alac" is rare but some tools emit it.
static bool has_m4a_extension(const char *name) {
    size_t len = strlen(name);
    if (len >= 4) {
        const char *e = name + len - 4;
        if (e[0]=='.' && (e[1]=='m'||e[1]=='M') && e[2]=='4' && (e[3]=='a'||e[3]=='A'))
            return true;
    }
    if (len >= 5) {
        const char *e = name + len - 5;
        if (e[0]=='.' &&
            (e[1]=='a'||e[1]=='A') && (e[2]=='l'||e[2]=='L') &&
            (e[3]=='a'||e[3]=='A') && (e[4]=='c'||e[4]=='C'))
            return true;
    }
    return false;
}

static bool has_audio_extension(const char *name) {
    return has_mp3_extension(name) || has_wav_extension(name) ||
           has_flac_extension(name) || has_m4a_extension(name);
}

// Get basename from path ("music/rock.mp3" -> "rock.mp3")
static const char* basename_from_path(const char *path) {
    const char *slash = strrchr(path, '/');
    return slash ? (slash + 1) : path;
}

static void mp3_playlist_free(void) {
    if (g_playlist)  { free(g_playlist);        g_playlist  = NULL; }
    if (g_track_crt) { psram_free(g_track_crt); g_track_crt = NULL; }
    if (g_track_mod) { psram_free(g_track_mod); g_track_mod = NULL; }
    g_playlist_cap = 0;
    g_track_count  = 0;
    g_playlist_trimmed = false;
}

// Allocate playlist array in PSRAM
static bool mp3_playlist_init(void) {
    if (g_playlist) {
        // Untrimmed block: reuse it. A TRIMMED block (mp3_playlist_trim) is a
        // finished list with no room left to scan into, so it is only reusable
        // when it is the prefetched list this session is about to play.
        // Anything else -- e.g. a prefetch that found nothing -- is reallocated
        // at full size, which the "loading" skeleton rows also rely on.
        if (!g_playlist_trimmed || g_playlist_prefetched)
            return true;
        mp3_playlist_free();
    }

    // The rows are only this big while the scan runs; mp3_playlist_trim()
    // hands everything past the real track count back afterwards. If the pool
    // can't give us one ~5 MB block, take what it can (halving) rather than no
    // music at all -- the scan simply stops at the smaller cap. Never below
    // 2048 rows (512 KB): malloc() is SRAM-first, and a block small enough to
    // fit an SRAM hole on the home screen would ride into Music and starve the
    // decoders. Below that floor, failing outright is the better outcome.
    int cap = MP3_MAX_TRACKS;
    while (cap >= 2048) {
        g_playlist = (char (*)[MP3_MAX_PATH_LEN])malloc((size_t)cap * MP3_MAX_PATH_LEN);
        if (g_playlist) break;
        cap /= 2;
    }
    if (!g_playlist) {
        printf("playlist malloc fail\n");
        g_playlist_cap = 0;
        return false;
    }
    if (cap < MP3_MAX_TRACKS)
        printf("[PL] playlist capped at %d tracks (no %u KB block)\n",
               cap, (unsigned)((MP3_MAX_TRACKS * MP3_MAX_PATH_LEN) / 1024));

    // Parallel creation-date keys for the "newest added" sort. If this
    // allocation fails we can still run alphabetically, so don't fail the whole
    // init — the sort code guards on g_track_crt being non-NULL.
    g_track_crt = (uint32_t *)psram_malloc(MP3_MAX_TRACKS * sizeof(uint32_t));
    if (g_track_crt)
        memset(g_track_crt, 0, MP3_MAX_TRACKS * sizeof(uint32_t));

    // Modification stamps for the library cache key. Explicit PSRAM pool (see
    // the declaration): this must not come out of the SRAM the decoders need.
    // Also optional -- on NULL the cache degrades to matching on creation only.
    g_track_mod = (uint32_t *)psram_malloc(MP3_MAX_TRACKS * sizeof(uint32_t));
    if (g_track_mod)
        memset(g_track_mod, 0, MP3_MAX_TRACKS * sizeof(uint32_t));
    else
        printf("[LIB] track mod-stamp alloc failed - cache keys on creation only\n");

    // No memset of the rows: at the cap that is ~5 MB of PSRAM writes in a
    // single un-sliced prefetch step (a visible launcher hitch), and nothing
    // needs it -- every row is snprintf'd before it is read, nothing reads past
    // g_track_count, and the trim discards the unused rows anyway.
    g_playlist_cap = cap;
    return true;
}

// Shrink the scanned + sorted playlist to its real track count. In-place: TLSF
// trims the tail of the block, so nothing is copied and the freed ~5 MB goes
// back to the pool as one piece. Only g_playlist is trimmed -- the parallel
// stamp arrays live in the fixed-size explicit heap, where shrinking them would
// free space nobody else can use. Keeps at least one row so the block survives
// an empty card (mp3_playlist_init() then reallocates it at full size).
static void mp3_playlist_trim(void) {
    if (!g_playlist || g_playlist_trimmed) return;
    g_playlist_trimmed = true;        // finished either way: no more scanning into it
    int keep = (g_track_count > 0) ? g_track_count : 1;
    if (keep >= g_playlist_cap) return;
    char (*p)[MP3_MAX_PATH_LEN] =
        (char (*)[MP3_MAX_PATH_LEN])realloc(g_playlist, (size_t)keep * MP3_MAX_PATH_LEN);
    if (!p) return;                   // keep the big block; still correct
    g_playlist     = p;
    g_playlist_cap = keep;
}

// Scan a directory ("music" or "") and append .mp3 files to playlist
static int mp3_scan_dir(const char *dir) {
    DIR dir_obj;
    FILINFO fno;
    int added = 0;

    if (!g_playlist || g_playlist_cap == 0) {
        return 0;
    }

    const char *open_path = (dir && dir[0] != '\0') ? dir : "";

    FRESULT fr = f_opendir(&dir_obj, open_path);
    if (fr != FR_OK) {
        printf("f_opendir('%s') failed: %d\n", open_path, fr);
        return 0;
    }

    for (;;) {
        fr = f_readdir(&dir_obj, &fno);
        if (fr != FR_OK || fno.fname[0] == '\0')
            break;
        // Unlike the incremental prefetch below, this is the SYNCHRONOUS fallback
        // and runs the whole card in one go — pet the dog like every other
        // readdir walk in the project does.
        watchdog_update();

        // Skip directories
        if (fno.fattrib & AM_DIR)
            continue;

        const char *name = fno.fname;

        // Skip hidden/metadata files (like ._whatever)
        if (name[0] == '.')
            continue;

        if (!has_audio_extension(name))
            continue;

        if (g_track_count >= g_playlist_cap)
            break;

        // Build path
        if (dir && dir[0] != '\0')
            snprintf(g_playlist[g_track_count], MP3_MAX_PATH_LEN, "%s/%s", dir, name);
        else
            snprintf(g_playlist[g_track_count], MP3_MAX_PATH_LEN, "%s", name);

        // Record the "date added to card" (FAT creation timestamp) for this track.
        if (g_track_crt)
            g_track_crt[g_track_count] = ((uint32_t)fno.fcrdate << 16) | fno.fcrtime;
        if (g_track_mod)
            g_track_mod[g_track_count] = ((uint32_t)fno.fdate << 16) | fno.ftime;

#ifdef MP3_PLAYLIST_DEBUG_LOG
        printf("Found track: %s\n", g_playlist[g_track_count]);
#endif
        g_track_count++;
        added++;
    }

    f_closedir(&dir_obj);
    return added;
}

// Case-insensitive ASCII compare on filename only (ignores directory prefix).
// Used for the alphabetical playlist order across the combined music/ + root list.
static int mp3_name_cmp(const char *pa, const char *pb) {
    pa = basename_from_path(pa);
    pb = basename_from_path(pb);
    while (*pa && *pb) {
        unsigned char ca = (unsigned char)*pa;
        unsigned char cb = (unsigned char)*pb;
        if (ca >= 'A' && ca <= 'Z') ca += 32;
        if (cb >= 'A' && cb <= 'Z') cb += 32;
        if (ca != cb) return (int)ca - (int)cb;
        pa++; pb++;
    }
    return (int)(unsigned char)*pa - (int)(unsigned char)*pb;
}

// qsort adaptor over whole g_playlist records (used only as an OOM fallback).
static int mp3_playlist_cmp(const void *a, const void *b) {
    return mp3_name_cmp((const char *)a, (const char *)b);
}

// qsort adaptor over an int index array: compares two tracks by the current sort
// mode. "Newest added" orders by FAT creation date descending (newest-added at the
// top, oldest last) and tie-breaks by name; alphabetical orders by name.
static int mp3_sort_idx_cmp(const void *a, const void *b) {
    int ia = *(const int *)a;
    int ib = *(const int *)b;
    if (g_music_sort_newest && g_track_crt) {
        uint32_t ka = g_track_crt[ia], kb = g_track_crt[ib];
        if (ka != kb) return (ka > kb) ? -1 : 1;   // newest first (top)
    }
    int c = mp3_name_cmp(g_playlist[ia], g_playlist[ib]);
    if (c != 0) return c;
    return ia - ib;   // stable tie-break: keep scan order for equal keys
}

// Reorder g_playlist (and its parallel g_track_crt / g_track_mod) per the
// current sort mode.
// If newpos != NULL it is filled with the old->new position map (length
// g_track_count) so a live re-sort can re-anchor playback/queue state.
static void mp3_sort_playlist(int *newpos) {
    int n = g_track_count;
    if (n <= 1 || !g_playlist) {
        if (newpos) for (int i = 0; i < n; i++) newpos[i] = i;
        return;
    }

    // Sort an index array so the comparator sees the original (still-parallel)
    // arrays; then apply that permutation to the real data in place.
    int *order = (int *)malloc((size_t)n * sizeof(int));
    if (!order) {
        // No room for the index array. When a caller wants the remap (newpos), we
        // must NOT reorder — an identity map with unchanged data stays coherent.
        // At build time (newpos == NULL) fall back to the plain name qsort so the
        // list is at least alphabetical rather than unsorted.
        if (newpos) { for (int i = 0; i < n; i++) newpos[i] = i; return; }
        qsort(g_playlist, n, MP3_MAX_PATH_LEN, mp3_playlist_cmp);
        return;
    }
    for (int i = 0; i < n; i++) order[i] = i;
    qsort(order, n, sizeof(int), mp3_sort_idx_cmp);   // order[k] = old index at new slot k

    int done_words = (n + 31) / 32;
    uint32_t *done = (uint32_t *)calloc((size_t)done_words, sizeof(uint32_t));
    if (!done) {
        // Can't permute — leave data in scan order and report identity so the
        // caller's stored indices remain valid (no reorder happened).
        if (newpos) for (int i = 0; i < n; i++) newpos[i] = i;
        free(order);
        return;
    }

    if (newpos) for (int k = 0; k < n; k++) newpos[order[k]] = k;   // inverse: old->new

    // Apply new[k] = old[order[k]] one cycle at a time with a single record temp,
    // moving g_playlist, g_track_crt and g_track_mod together so all three stay
    // in lockstep (the library cache matches paths against BOTH stamps).
    char tmp_path[MP3_MAX_PATH_LEN];
    for (int start = 0; start < n; start++) {
        if (done[start >> 5] & (1u << (start & 31))) continue;
        memcpy(tmp_path, g_playlist[start], MP3_MAX_PATH_LEN);
        uint32_t tmp_crt = g_track_crt ? g_track_crt[start] : 0;
        uint32_t tmp_mod = g_track_mod ? g_track_mod[start] : 0;
        int cur = start;
        for (;;) {
            int src = order[cur];
            done[cur >> 5] |= (1u << (cur & 31));
            if (src == start) {
                memcpy(g_playlist[cur], tmp_path, MP3_MAX_PATH_LEN);
                if (g_track_crt) g_track_crt[cur] = tmp_crt;
                if (g_track_mod) g_track_mod[cur] = tmp_mod;
                break;
            }
            memcpy(g_playlist[cur], g_playlist[src], MP3_MAX_PATH_LEN);
            if (g_track_crt) g_track_crt[cur] = g_track_crt[src];
            if (g_track_mod) g_track_mod[cur] = g_track_mod[src];
            cur = src;
        }
    }

    free(done);
    free(order);
}

// Build playlist: scan MUSIC_DIR and root, combining all results
static void mp3_build_playlist(void) {
    if (!mp3_playlist_init()) {
        printf("Playlist init failed\n");
        g_track_count = 0;
        return;
    }

    g_track_count = 0;

    int from_music = mp3_scan_dir(MUSIC_DIR);
    int from_root  = mp3_scan_dir("");
    printf("Playlist: %d from '%s', %d from root, %d total\n",
           from_music, MUSIC_DIR, from_root, g_track_count);

    // Order the combined list per the user's sort preference (name or newest-added).
    uint64_t t_sort_start = time_us_64();
    mp3_sort_playlist(NULL);
    uint64_t t_sort_us = time_us_64() - t_sort_start;
    printf("Playlist sort (%s): %llu us (%llu ms) for %d tracks\n",
           g_music_sort_newest ? "newest" : "name",
           (unsigned long long)t_sort_us,
           (unsigned long long)(t_sort_us / 1000ULL),
           g_track_count);
    mp3_playlist_trim();
}

// The Albums/Artists metadata library. Included HERE, not from main.c: it needs
// g_playlist / g_track_crt / parse_id3v2 / mp3_name_cmp / basename_from_path,
// all of which are defined above this point in this file.
#include "music_lib.h"

// ===================================================================
// Browse views: Songs / Albums / Artists              (design doc §2)
// ===================================================================
// Every screen is "a list of rows" behind three providers, which is what lets
// draw_row_list() render all of them. Songs is the IDENTITY provider over
// g_playlist, so that view is byte-for-byte the behaviour this app had before
// the browse layer existed -- the regression floor for the whole feature.

typedef enum {
    MP3_NAV_SONGS = 0,
    MP3_NAV_ALBUMS,
    MP3_NAV_ARTISTS,
    MP3_NAV_COUNT            // MP3_NAV_PLAYLISTS slots in here later
} mp3_nav_t;

typedef struct {
    uint8_t  nav;        // MP3_NAV_*
    bool     in_group;   // false = the album/artist LIST, true = that group's tracks
    uint16_t group;      // group DISPLAY position, valid when in_group
    int      sel;        // selected row on the current screen
} mp3_view_t;

static mp3_view_t g_view = { MP3_NAV_SONGS, false, 0, 0 };

// Navigation is picked in the START+SELECT menu, but applied by the player loop
// AFTER open_mp3_menu() returns -- mp3_list_obj is shared between the track list
// and Now Playing and must never be redrawn under the overlay. Same deferred
// pattern as g_queue_dirty.
static uint8_t g_nav_pending     = MP3_NAV_SONGS;
static bool    g_nav_dirty       = false;
// "Rescan Library" is staged the same way and for the same reasons -- it runs a
// blocking scan behind a full-screen overlay, which cannot happen under the menu.
static bool    g_rescan_dirty    = false;
// "Jump to Now Playing", staged for the plainest version of the same reason: it
// moves the track list's selection, and the list is the widget the menu overlay
// is sitting on.
static bool    g_jump_np_dirty   = false;
// Set when lib_init() fails (PSRAM pool exhausted). The Navigation row then
// offers Songs only and says so, and music is otherwise unaffected -- finding I.
static bool    g_lib_unavailable = false;

static const char *mp3_nav_name(int nav) {
    switch (nav) {
        case MP3_NAV_ALBUMS:  return "Albums";
        case MP3_NAV_ARTISTS: return "Artists";
        default:              return "Songs";
    }
}

// Row 0 of a group's track list pops back out to the group list.
#define MP3_BACK_ROW_TEXT  "<  Back"

static inline lib_kind_t mp3_nav_kind(void) {
    return (g_view.nav == MP3_NAV_ALBUMS) ? LIB_KIND_ALBUM : LIB_KIND_ARTIST;
}

// True when the current screen is a group's track list, whose row 0 is Back.
static inline bool mp3_view_has_back_row(void) {
    return (g_view.nav != MP3_NAV_SONGS) && g_view.in_group;
}

static int mp3_rows_count(void)
{
    if (g_view.nav == MP3_NAV_SONGS) return g_track_count;
    if (!lib_ready()) return g_track_count;          // degraded: fall back to Songs
    if (!g_view.in_group) return lib_group_count(mp3_nav_kind());
    return 1 + lib_group_track_count(mp3_nav_kind(), g_view.group);   // +1 = Back
}

static const char *mp3_row_text(int row)
{
    if (g_view.nav == MP3_NAV_SONGS || !lib_ready())
        return basename_from_path(g_playlist[row]);
    if (!g_view.in_group)
        return lib_group_name(mp3_nav_kind(), row);
    if (row == 0) return MP3_BACK_ROW_TEXT;
    int t = lib_group_track(mp3_nav_kind(), g_view.group, row - 1);
    return (t >= 0) ? basename_from_path(g_playlist[t]) : "";
}

// Row -> playlist index, or -1 for a row that is not a track (finding J: this
// is what keeps g_selected_file a playlist index everywhere else in the file).
static int mp3_row_track(int row)
{
    if (g_view.nav == MP3_NAV_SONGS || !lib_ready())
        return (row >= 0 && row < g_track_count) ? row : -1;
    if (!g_view.in_group) return -1;                 // an album/artist row
    if (row <= 0) return -1;                         // the Back row
    return lib_group_track(mp3_nav_kind(), g_view.group, row - 1);
}

// Re-derive g_selected_file from the current row. -1 on Back/group rows, which
// the A-tap and hold-A guards both test before touching the player.
static inline void mp3_view_sync_selected(void) {
    g_selected_file = mp3_row_track(g_view.sel);
}

// Clamp the selection into range after anything that can change the row count
// (a rescan, a group emptying, a sort toggle) and re-derive g_selected_file.
static void mp3_view_clamp(void)
{
    int n = mp3_rows_count();
    if (n <= 0)                { g_view.sel = 0; g_selected_file = -1; return; }
    if (g_view.sel >= n)        g_view.sel = n - 1;
    if (g_view.sel < 0)         g_view.sel = 0;
    mp3_view_sync_selected();
}

// The one call every in-player redraw goes through.
static void mp3_draw_view(lv_obj_t *list)
{
    draw_row_list(list, (uint16_t)mp3_rows_count(), (uint16_t)g_view.sel,
                  mp3_row_text, mp3_row_track);
}

// Point the view at a playlist index in SONGS terms. Used at music start and
// wherever the old code did `g_selected_file = current_index`.
static void mp3_view_select_track_in_songs(int track_index)
{
    if (g_view.nav != MP3_NAV_SONGS || g_view.in_group) mp3_view_stamp_bump();
    g_view.nav      = MP3_NAV_SONGS;
    // The menu's Navigation row renders the STAGED value, so every site that
    // moves g_view.nav has to move this too or the row lies. Done HERE rather
    // than at each call site: three of the four already set it themselves right
    // before calling, and the fourth (music start) is consistent by default --
    // making it structural is what stops the next new caller from forgetting.
    g_nav_pending   = MP3_NAV_SONGS;
    g_view.in_group = false;
    g_view.sel      = track_index;
    mp3_view_sync_selected();
}

// ===================================================================
// Playback context — what plays next                 (design §3)
// ===================================================================
// A context is (nav, group) — never a copied list, so it survives a rescan by
// re-resolving the group by NAME hash. Songs is the IDENTITY context, which is
// why every accessor below collapses to exactly the old whole-playlist
// behaviour when nav == MP3_NAV_SONGS: that is the regression floor.
//
// It is deliberately NOT g_view. Browsing an album while a song from somewhere
// else plays must not change what comes next; only an A-tap adopts the browsed
// view as the context (§3.3).

typedef struct {
    uint8_t  nav;         // MP3_NAV_*
    uint16_t group;       // display position, valid when nav != SONGS
    uint32_t group_hash;  // that group's name hash — the identity that survives a rescan
} mp3_ctx_t;

static mp3_ctx_t g_ctx = { MP3_NAV_SONGS, 0, 0 };

// Linear position within the context when shuffle is OFF — the mirror of
// g_true_shuffle_pos. current_index can't do this job any more: it may be a
// queued track from outside the context entirely, and "next" then has to mean
// "the track after where the CONTEXT was", not current_index + 1.
static int  g_ctx_pos      = 0;

// A library that failed or never built degrades every context to Songs, so no
// caller has to special-case it (finding I).
static inline bool ctx_is_songs(void) {
    return (g_ctx.nav == MP3_NAV_SONGS) || !lib_ready();
}
static inline lib_kind_t ctx_kind(void) {
    return (g_ctx.nav == MP3_NAV_ALBUMS) ? LIB_KIND_ALBUM : LIB_KIND_ARTIST;
}
// The same, for a nav value that isn't the live context's (a queue entry's).
static inline lib_kind_t mp3_nav_kind_of(uint8_t nav) {
    return (nav == MP3_NAV_ALBUMS) ? LIB_KIND_ALBUM : LIB_KIND_ARTIST;
}

static uint8_t  ctx_nav_id(void)     { return ctx_is_songs() ? (uint8_t)MP3_NAV_SONGS : g_ctx.nav; }
static uint32_t ctx_group_hash(void) { return ctx_is_songs() ? 0u : g_ctx.group_hash; }

static int ctx_count(void)
{
    if (ctx_is_songs()) return g_track_count;
    return lib_group_track_count(ctx_kind(), g_ctx.group);
}

// Context position → playlist index.
static int ctx_track_at(int pos)
{
    if (ctx_is_songs()) return (pos >= 0 && pos < g_track_count) ? pos : -1;
    return lib_group_track(ctx_kind(), g_ctx.group, pos);
}

// Playlist index → context position, or -1 when the track is outside the
// context (a queued one-off). Callers must treat -1 as "leave the cursor".
static int ctx_pos_of(int track_index)
{
    if (track_index < 0) return -1;
    if (ctx_is_songs()) return (track_index < g_track_count) ? track_index : -1;
    int n = lib_group_track_count(ctx_kind(), g_ctx.group);
    for (int i = 0; i < n; i++) {
        if (lib_group_track(ctx_kind(), g_ctx.group, i) == track_index) return i;
    }
    return -1;
}

// ── Shuffle-state MRU (§3.4) ────────────────────────────────────────────────
// Leaving a context saves {seed, true_pos}; coming back restores them instead
// of reshuffling, so "go play one album, come back to my all-songs shuffle"
// continues where it left off instead of starting a new permutation. The order
// is DERIVED from the seed, so a slot is 20 bytes and restoring copies nothing.
// Session-only, in RAM.
//
// ── MP3_SHUF_MRU_GROUPS: does an ALBUM/ARTIST get one too? ──────────────────
//
//   0 (default, what is running now) -- SONGS ONLY. A group you switch INTO is
//     always RESHUFFLED, anchored on the track you tapped. Remembering a
//     group's order stopped buying anything once the tap took over its position
//     (§3.3): you would hear that album's SAME running order again, from
//     wherever you tapped, and the remembered place -- the half worth restoring
//     -- is overwritten by the tap on arrival. Switching albums sounds like a
//     new shuffle, because that is what it is.
//
//   1 -- ALBUMS AND ARTISTS REMEMBER TOO, the original 4-slot design. Kept live
//     for one real case: a big artist context. Reshuffling 80 tracks on return
//     can replay a lot of what you already heard, and there the remembered
//     order is worth more than the freshness -- the same argument that keeps
//     Songs' slot. The cost is the one you already know: you can revisit a
//     track you played earlier in that group.
//
// Flipping this to 1 restores the ORDER, not the old bug. The tap still takes
// the position on arrival (§3.3) -- restoring the remembered place and letting
// the tap ride as a one-off on top is what made NEXT replay the tapped track on
// hardware, because a one-off never CONSUMES it: on a 7-track album it comes
// back round within a couple of songs, and instantly whenever it sat at
// true_pos + 1. That combination is not coming back.
#ifndef MP3_SHUF_MRU_GROUPS
#define MP3_SHUF_MRU_GROUPS 0
#endif

#if MP3_SHUF_MRU_GROUPS
// Slot 0 is RESERVED for Songs — the order you would most miss can never be
// aged out behind a run of album browsing. Slots 1..3 are a true MRU over
// groups, slot 3 being the oldest.
#define MP3_SHUF_MRU_SLOTS 4
#else
#define MP3_SHUF_MRU_SLOTS 1   // slot 0, Songs, and nothing else
#endif

typedef struct {
    bool     used;
    uint8_t  nav;
    uint32_t group_hash;
    uint32_t seed;
    int32_t  pos;       // g_true_shuffle_pos when the context was left
    int32_t  count;     // ctx_count() then; a mismatch now means it went stale
} mp3_shuf_mru_t;

static mp3_shuf_mru_t g_shuf_mru[MP3_SHUF_MRU_SLOTS];

static int mp3_shuf_mru_find(uint8_t nav, uint32_t hash)
{
    for (int i = 0; i < MP3_SHUF_MRU_SLOTS; i++) {
        if (g_shuf_mru[i].used && g_shuf_mru[i].nav == nav &&
            g_shuf_mru[i].group_hash == hash)
            return i;
    }
    return -1;
}

// Remember the CURRENT context's shuffle state. Call it BEFORE g_ctx changes —
// what it saves is the state of the context being left.
static void mp3_shuf_mru_save(void)
{
    if (!g_shuffle_enabled || g_shuffle_seed == 0 || g_shuffle_n <= 0) return;
#if !MP3_SHUF_MRU_GROUPS
    if (!ctx_is_songs()) return;    // nothing reads a group's order back
#endif

    mp3_shuf_mru_t e;
    e.used       = true;
    e.nav        = ctx_nav_id();
    e.group_hash = ctx_group_hash();
    e.seed       = g_shuffle_seed;
    e.pos        = (int32_t)g_true_shuffle_pos;
    e.count      = (int32_t)g_shuffle_n;

    if (e.nav == MP3_NAV_SONGS) { g_shuf_mru[0] = e; return; }   // reserved slot

#if MP3_SHUF_MRU_GROUPS
    int slot = mp3_shuf_mru_find(e.nav, e.group_hash);
    if (slot < 1) slot = MP3_SHUF_MRU_SLOTS - 1;   // not held: the oldest is evicted
    for (int i = slot; i > 1; i--) g_shuf_mru[i] = g_shuf_mru[i - 1];
    g_shuf_mru[1] = e;
#endif
}

// Rebuild the CURRENT context's remembered order, if we still hold one and it
// still fits. False means "build a fresh one" — which, with MP3_SHUF_MRU_GROUPS
// at 0, is always the answer for a group.
static bool mp3_shuf_mru_restore(void)
{
#if !MP3_SHUF_MRU_GROUPS
    if (!ctx_is_songs()) return false;
#endif
    int slot = mp3_shuf_mru_find(ctx_nav_id(), ctx_group_hash());
    if (slot < 0) return false;

    const mp3_shuf_mru_t *e = &g_shuf_mru[slot];
    if (e->seed == 0 || e->count != ctx_count()) return false;   // the group changed size

    g_shuffle_seed = e->seed;
    build_shuffle_order_from_seed(g_shuffle_seed);
    if (g_shuffle_n != e->count) return false;   // came back a different size: don't trust pos

    g_true_shuffle_pos = (e->pos >= 0 && e->pos < g_shuffle_n) ? e->pos : 0;
    g_shuffle_pos      = g_true_shuffle_pos;
    return true;
}

// A sort toggle rebuilds the playlist's index space with a fresh seed, so the
// saved Songs permutation no longer maps to the same songs (finding E). Group
// slots survive: within-group order doesn't depend on the playlist's sort.
static void mp3_shuf_mru_drop_songs(void)
{
    g_shuf_mru[0].used = false;
}

// ── Context transitions ─────────────────────────────────────────────────────

// Adopt the browsed view as the playback context. Returns true when the context
// actually CHANGED — that return is the whole switch in §3.3: a tap inside the
// context you are already playing from is a one-off insert that leaves your
// order and your place in it alone, which is what the app did before phase 3.
// The context the browsed view represents, and whether it represents one at
// all. Songs and a group's track list are POOLS -- a list of tracks you could
// play. The album/artist LIST screen is not: it shows names, not tracks, and A
// there descends rather than playing. Returning false for it keeps actions that
// "act on what you're looking at" from silently meaning Songs there.
//
// Read by the A-tap (adopt now), the hold-A queue add (remember it for when
// that entry pops) and the Shuffle toggle.
static bool mp3_view_ctx(uint8_t *nav, uint16_t *grp, uint32_t *hash)
{
    *nav = MP3_NAV_SONGS; *grp = 0; *hash = 0;
    if (g_view.nav == MP3_NAV_SONGS) return true;
    if (!lib_ready())                return true;   // degraded: everything is Songs
    if (!g_view.in_group)            return false;  // the group LIST: not a pool
    *nav  = g_view.nav;
    *grp  = g_view.group;
    *hash = lib_group_hash(mp3_nav_kind(), g_view.group);
    return true;
}

static bool mp3_ctx_adopt_view(void)
{
    uint8_t  nav;
    uint16_t grp;
    uint32_t hash;
    if (!mp3_view_ctx(&nav, &grp, &hash)) return false;   // not a pool: nothing to adopt

    if (nav == ctx_nav_id() && hash == ctx_group_hash()) {
        // Same context. The group's DISPLAY position can still have moved under
        // us (a rescan reorders rows, not identities), so re-pin it.
        if (nav != MP3_NAV_SONGS) g_ctx.group = grp;
        return false;
    }

    mp3_shuf_mru_save();          // remember the order we are leaving
    g_ctx.nav        = nav;
    g_ctx.group      = grp;
    g_ctx.group_hash = hash;
    return true;
}

// Re-derive the linear cursor after current_index moved for a non-linear reason
// (an A-tap, a resume, a sort remap). A track outside the context leaves it
// alone: that is a queued one-off, and the cursor must stay where the context
// was.
static void mp3_ctx_sync_pos(int track_index)
{
    int p = ctx_pos_of(track_index);
    if (p >= 0) g_ctx_pos = p;
}

// Shuffle OFF: a queued track TAKES YOU THERE. Playing it moves the context to
// the screen it was queued from and puts the cursor ON that track, so NEXT
// continues in that album with the track after it -- queueing a song from an
// album while a Songs track plays is how you say "carry on in this album when
// the current one is done", without cutting the current one short.
//
// Shuffle ON is deliberately NOT this: there a queue entry is a detour, and
// g_manual_track_override keeps your order and your place in it (§3.3).
static void mp3_ctx_adopt_queued(uint8_t nav, uint32_t hash, int track_index)
{
    if (nav != ctx_nav_id() || hash != ctx_group_hash()) {
        if (nav == MP3_NAV_SONGS || !lib_ready()) {
            mp3_shuf_mru_save();
            g_ctx.nav        = MP3_NAV_SONGS;
            g_ctx.group      = 0;
            g_ctx.group_hash = 0;
        } else {
            // Resolve by name hash, not the stored display position: a rescan
            // between the queue add and the pop can renumber the rows.
            int gp = lib_group_pos_by_hash(mp3_nav_kind_of(nav), hash);
            if (gp >= 0) {
                mp3_shuf_mru_save();
                g_ctx.nav        = nav;
                g_ctx.group      = (uint16_t)gp;
                g_ctx.group_hash = hash;
            }
            // Group gone (deleted by a rescan): stay in the context we have and
            // just play the track. Better than dropping to Songs mid-queue.
        }
    }
    // Cursor onto the queued track itself, so NEXT is the one after it.
    mp3_ctx_sync_pos(track_index);
}

// The Shuffle toggle acts on the SCREEN YOU ARE LOOKING AT. Without this the
// context is sticky: shuffle an album, walk back to All Songs, re-roll, and you
// would get another roll of that album -- with no way out that doesn't cut the
// playing song short. Pressing Shuffle is an explicit statement about what pool
// you want, so the view is the right evidence of intent, exactly as it is for
// an A-tap. (Browsing alone still changes nothing, and the hold-A queue is
// still a detour with shuffle ON -- grabbing one quick song never moves you.)
//
// Only the CONTEXT moves here. The ORDER is still rebuilt on the next track
// change, which the outer loop does before it advances, so the new order is
// built over the new context.
//
// Call this BEFORE flipping g_shuffle_enabled: turning shuffle OFF still has to
// bank the order it is leaving in the MRU, and mp3_shuf_mru_save() is guarded
// on that flag.
static void mp3_shuffle_adopt_view(void)
{
    if (!is_mp3_app) return;              // editing the pref from the Settings app
    if (!mp3_ctx_adopt_view()) return;    // unchanged, or a screen that isn't a pool
    // The playing track need not be in the context we just adopted. -1 makes the
    // first linear next land on that pool's FIRST track rather than at a stale
    // position inside it.
    g_ctx_pos = ctx_pos_of(current_index);
}

// A rescan can renumber group display positions, or delete the group we are
// playing from. Re-resolve by name hash; fall back to Songs on the playing
// track when it no longer exists (finding I).
static void mp3_ctx_revalidate(int cur_idx)
{
    if (g_ctx.nav != MP3_NAV_SONGS) {
        int p = lib_ready() ? lib_group_pos_by_hash(ctx_kind(), g_ctx.group_hash) : -1;
        if (p >= 0) {
            g_ctx.group = (uint16_t)p;
        } else {
            g_ctx.nav = MP3_NAV_SONGS;
            g_ctx.group = 0;
            g_ctx.group_hash = 0;
        }
    }
    mp3_ctx_sync_pos(cur_idx);
}

// Music start / re-entry: the baseline every session starts from. A saved view
// and context are layered back on top by mp3_restore_view_ctx() (phase 5); the
// session's shuffle history is deliberately NOT persisted, so the MRU always
// starts empty.
static void mp3_ctx_reset(void)
{
    g_ctx.nav        = MP3_NAV_SONGS;
    g_ctx.group      = 0;
    g_ctx.group_hash = 0;
    g_ctx_pos        = 0;
    memset(g_shuf_mru, 0, sizeof(g_shuf_mru));
}

// ── Resume v3: the view/context block (design 4.1) ──────────────────────────

// Fill the appended v3 fields from live state. Forward-declared up beside
// mp3_save_resume(), which is the only caller.
//
// Everything stored is a NAME hash, never a group id or a display position:
// group ids are assigned in DB-build order, so the next rescan can hand the same
// id to a different album. lib_group_hash() returns 0 for anything that doesn't
// resolve, and 0 is exactly what the restore treats as "no group".
static void mp3_resume_fill_view(mp3_resume_t *r)
{
    r->view_nav      = (uint8_t)g_view.nav;
    r->view_in_group = (g_view.nav != MP3_NAV_SONGS && g_view.in_group) ? 1 : 0;
    // One field, two meanings, both "the group this screen is about": inside a
    // group it is the group you are in (g_view.group); on the group LIST it is
    // the row you were sitting on (g_view.sel), which is otherwise unrecoverable
    // -- a group row has no playlist index, so view_sel_track is -1 there.
    // Both are DISPLAY positions, which is what lib_group_hash() takes.
    const int view_gpos = g_view.in_group ? (int)g_view.group : g_view.sel;
    r->view_group_hash = (g_view.nav != MP3_NAV_SONGS && lib_ready())
                         ? lib_group_hash(mp3_nav_kind(), view_gpos) : 0u;
    // A playlist index, not a row -- finding J. The row it lives on depends on
    // the group's membership, which a rescan can change; the index doesn't.
    r->view_sel_track  = g_selected_file;
    // Read back on EVERY path by mp3_restore_browse_pos() -- the browsed place is
    // restored whichever screen was up, and screen_now_playing decides only which
    // screen is in front of it. See 4.3.

    // Which screen was up. The 7 s auto-swap means a list can only be on screen
    // if the user touched UP/DOWN/A within the last 7 seconds, which is what
    // makes this a trustworthy signal of live intent rather than a stale row.
    r->screen_now_playing = show_now_playing ? 1u : 0u;

    r->ctx_nav        = ctx_nav_id();
    r->ctx_group_hash = ctx_group_hash();
    r->ctx_pos        = g_ctx_pos;

    // The queue's per-entry contexts, in lockstep with r->queue. Slots past
    // queue_len are zeroed rather than left stale so the file never carries a
    // hash that nothing points at.
    for (uint8_t i = 0; i < MP3_QUEUE_MAX; i++) {
        bool live = (i < g_queue_len);
        r->queue_nav[i]  = live ? g_queue_ctx[i].nav        : 0u;
        r->queue_hash[i] = live ? g_queue_ctx[i].group_hash : 0u;
    }
}

// ── Resume v5: track identity by name ──────────────────────────────────────

// FNV-1a 32 over the track's BASENAME, exact bytes. The basename, not the path,
// so a song restored from music/Archive into music/ (or tidied out of the card
// root) is still the same song. 0 is reserved for "no track".
static uint32_t mp3_track_name_hash(int idx)
{
    if (!g_playlist || idx < 0 || idx >= g_track_count) return 0u;
    uint32_t h = 2166136261u;
    for (const char *s = basename_from_path(g_playlist[idx]); *s; s++) {
        h ^= (uint8_t)*s; h *= 16777619u;
    }
    return h ? h : 1u;
}

static void mp3_resume_fill_names(mp3_resume_t *r)
{
    r->track_hash    = mp3_track_name_hash(r->track_index);
    r->override_hash = mp3_track_name_hash(r->manual_override);
    r->view_sel_hash = mp3_track_name_hash(r->view_sel_track);
    for (uint8_t i = 0; i < MP3_QUEUE_MAX; i++)
        r->queue_track_hash[i] = (i < r->queue_len) ? mp3_track_name_hash(r->queue[i]) : 0u;
}

// Re-point every saved index at the track its hash names, against the playlist
// as it is NOW. Runs once the playlist is built and sorted, before anything
// reads an index out of g_resume. The common case -- nothing changed -- costs
// one hash per field. Otherwise one pass over the playlist resolves them all.
//
// A track that is gone (archived, deleted) comes back as -1: the queue drops
// it, the view falls back to what is playing, and the playing track itself
// starts the list over from the top at 0:00 -- shuffle, repeat and the queue
// survive, a byte offset into some other file does not.
static void mp3_resume_remap_by_name(void)
{
    if (!g_resume_has_names || g_resume.magic != RESUME_MAGIC) return;

    enum { N_FIXED = 3, N_REFS = N_FIXED + MP3_QUEUE_MAX };
    int      *idx[N_REFS];
    uint32_t  want[N_REFS];
    int n = 0;
    idx[n] = &g_resume.track_index;     want[n++] = g_resume.track_hash;
    idx[n] = &g_resume.manual_override; want[n++] = g_resume.override_hash;
    idx[n] = &g_resume.view_sel_track;  want[n++] = g_resume.view_sel_hash;
    for (uint8_t k = 0; k < g_resume.queue_len && k < MP3_QUEUE_MAX; k++) {
        idx[n] = &g_resume.queue[k]; want[n++] = g_resume.queue_track_hash[k];
    }

    // Which refs don't hold up as saved. A 0 hash names no track (-1 saved),
    // so there is nothing to find.
    bool lost[N_REFS];
    int n_lost = 0;
    for (int r = 0; r < n; r++) {
        lost[r] = (want[r] != 0u && mp3_track_name_hash(*idx[r]) != want[r]);
        if (lost[r]) n_lost++;
    }
    if (n_lost == 0) return;

    int moved = 0;
    for (int i = 0; i < g_track_count && moved < n_lost; i++) {
        uint32_t h = mp3_track_name_hash(i);
        for (int r = 0; r < n; r++) {
            if (lost[r] && want[r] == h) { *idx[r] = i; lost[r] = false; moved++; }
        }
        if ((i & 1023) == 0) watchdog_update();
    }
    for (int r = 0; r < n; r++) if (lost[r]) *idx[r] = -1;

    if (g_resume.track_index < 0) {
        g_resume.track_index = 0;
        g_resume.position_ms = 0;
        g_resume.byte_offset = 0;
    }
    printf("Resume remap: %d of %d saved tracks moved, %d gone\n",
           moved, n_lost, n_lost - moved);
}

// Point the view at WHAT IS PLAYING: the track itself in Songs, or the group it
// belongs to (on that track) in an Albums/Artists nav.
//
// At music start this is the FALLBACK, not the rule -- the saved browsed place
// wins whenever it can be reconstructed (design 4.3). It runs when there is no
// saved place at all: a pre-v3 resume file, a cache too stale to resolve the
// album, or a playlist that shrank past the saved row.
//
// Called once current_index is final, which is why mp3_restore_view_ctx() cannot
// do it: that has to run before the resume block so shuffle_load_state() sees
// the live context.
//
// Also the home of the "hold SELECT = take me back to the playing track" jump
// (via mp3_view_jump_now_playing below), which is the deliberate action that
// replaces the boot path ever guessing at this.
static void mp3_view_show_now_playing(int track_index)
{
    if (g_view.nav == MP3_NAV_SONGS || !lib_ready()) {
        mp3_view_select_track_in_songs(track_index);
        return;
    }

    const lib_kind_t kind = mp3_nav_kind();

    int gp = lib_group_pos_of_track(kind, track_index);
    if (gp >= 0) {
        // The playing track's own group. Every track resolves to one -- an
        // untagged file lands in "Unknown ..." rather than nowhere -- so this is
        // the live path and the two below are defensive.
        g_view.in_group = true;
        g_view.group    = (uint16_t)gp;
        g_view.sel      = 0;                    // < Back, if the search below misses
        int n = lib_group_track_count(kind, gp);
        for (int i = 0; i < n; i++) {
            if (lib_group_track(kind, gp, i) == track_index) {
                g_view.sel = i + 1;             // +1 = past the Back row
                break;
            }
        }
    } else if (!ctx_is_songs() && g_ctx.nav == g_view.nav) {
        // No group for the track: show the playback context's group instead. It
        // is at least the pool NEXT comes from; the cursor sits on Back because
        // the playing track genuinely isn't in it.
        g_view.in_group = true;
        g_view.group    = g_ctx.group;
        g_view.sel      = 0;
    } else {
        g_view.in_group = false;                // neither: the group list, at the top
        g_view.group    = 0;
        g_view.sel      = 0;
    }

    mp3_view_stamp_bump();
    mp3_view_clamp();
}

// Where "Now Playing" actually IS, for the Jump row.
//
// ONE rule: go to whatever the Now Playing COUNTER is counting. If the screen
// says 1/7, that 7 is the playback context (3.5), so the jump shows that album
// and its seven tracks. It follows the CONTEXT, not the screen you happen to be
// browsing -- landing on the same song in All Songs while "1/7" is on the
// display answers a question nobody asked, and hides what comes next.
//
// The test is deliberately the SAME one the counter uses, which is what keeps
// the two from ever disagreeing: a track with a position in its context gets
// context numbers and gets the group. A queued one-off from outside the context
// has neither -- the counter falls back to playlist numbers, and so does this.
//
// !ctx_is_songs() already implies lib_ready() (a failed library degrades every
// context to Songs), so the group path needs no extra guard.
static void mp3_view_jump_now_playing(int track_index)
{
    if (!ctx_is_songs() && ctx_pos_of(track_index) >= 0) {
        g_view.nav      = g_ctx.nav;
        g_nav_pending   = g_view.nav;      // the menu row renders the STAGED value
        g_view.in_group = true;
        g_view.group    = g_ctx.group;
        g_view.sel      = 0;               // < Back, if the search below misses
        const lib_kind_t kind = mp3_nav_kind();
        const int n = lib_group_track_count(kind, g_view.group);
        for (int i = 0; i < n; i++) {
            if (lib_group_track(kind, g_view.group, i) == track_index) {
                g_view.sel = i + 1;        // +1 = past the Back row
                break;
            }
        }
        mp3_view_stamp_bump();
        mp3_view_clamp();
        return;
    }
    // Playing from All Songs, or a one-off outside its context: the counter is
    // showing playlist numbers, so show the playlist.
    mp3_view_select_track_in_songs(track_index);
    mp3_view_clamp();
}

// Is "Jump to Now Playing" worth offering? Only when it would actually move you.
static inline bool mp3_jump_np_available(void)
{
    if (g_now_playing_index < 0 || g_now_playing_index >= g_track_count) return false;
    // Browsed away from the playing track. A group/Back row reads as -1 here and
    // counts as browsing, correctly: you are looking at names, not at your song.
    if (g_selected_file != g_now_playing_index) return true;
    // Sitting ON the track but not inside the pool it is playing from -- e.g. on
    // it in All Songs while it plays as 3/12 of an album. The jump still has
    // somewhere to take you.
    if (!ctx_is_songs() && ctx_pos_of(g_now_playing_index) >= 0)
        return !(g_view.nav == g_ctx.nav && g_view.in_group &&
                 g_view.group == g_ctx.group);
    return false;
}

// ===================================================================
// Background playlist prefetch (home-screen preload)
//
// The launcher builds the playlist while the user idles on the home screen
// so picking Music gives instant playback with no "loading" screen. The scan
// is incremental — mp3_prefetch_step() processes a bounded number of directory
// entries per call so the launcher carousel stays smooth. It owns its own SD
// mount, held only for the (short) duration of the active scan and dropped the
// moment the sort finishes, matching the mount-per-operation style used
// everywhere else in the SD code.
//
// On exit the launcher either keeps the result (Music -> instant) via
// mp3_prefetch_finalize_for_music(), or frees the playlist (~5 MB while
// scanning, trimmed to 256 B/track once sorted) via mp3_prefetch_discard()
// (any other app, or low-power shutdown).
// ===================================================================
typedef enum {
    MP3_PF_IDLE = 0,    // nothing started / nothing allocated
    MP3_PF_SCAN_MUSIC,  // reading entries from MUSIC_DIR
    MP3_PF_SCAN_ROOT,   // reading entries from the card root
    MP3_PF_SORT,        // alphabetical sort (single step)
    MP3_PF_DONE,        // ready; g_playlist_prefetched set if any tracks found
    MP3_PF_FAILED,      // mount/alloc/opendir failed — fall back to full build
} mp3_prefetch_phase_t;

static mp3_prefetch_phase_t g_pf_phase  = MP3_PF_IDLE;
static DIR  g_pf_dir;
static bool g_pf_dir_open = false;
static bool g_pf_mounted  = false;

// Release the SD resources the prefetch is holding (open dir + our mount).
// Safe to call when nothing is held.
static void mp3_prefetch_release_sd(void) {
    if (g_pf_dir_open) { f_closedir(&g_pf_dir); g_pf_dir_open = false; }
    if (g_pf_mounted) {
        sd_card_t *pSD = sd_get_by_num(0);
        f_unmount(pSD->pcName);
        g_pf_mounted = false;
    }
}

// Consider one directory entry and append it to the playlist if it's playable.
static inline void mp3_prefetch_consider(const char *dir, const FILINFO *fno) {
    if (fno->fattrib & AM_DIR)        return;   // skip directories
    if (fno->fname[0] == '.')         return;   // skip hidden / ._ metadata
    if (!has_audio_extension(fno->fname)) return;
    if (g_track_count >= g_playlist_cap)  return;
    if (dir && dir[0] != '\0')
        snprintf(g_playlist[g_track_count], MP3_MAX_PATH_LEN, "%s/%s", dir, fno->fname);
    else
        snprintf(g_playlist[g_track_count], MP3_MAX_PATH_LEN, "%s", fno->fname);
    if (g_track_crt)
        g_track_crt[g_track_count] = ((uint32_t)fno->fcrdate << 16) | fno->fcrtime;
    if (g_track_mod)
        g_track_mod[g_track_count] = ((uint32_t)fno->fdate << 16) | fno->ftime;
    g_track_count++;
}

// Advance the background scan by up to `budget` directory entries AND/OR until
// `deadline_us` (0 = no deadline), whichever comes first. Cheap no-op once the
// scan has finished or failed.
//
// The deadline is the interesting one: an entry count is a proxy for time and a
// bad one, because what a single f_readdir costs swings by an order of magnitude
// (cached sector vs. a real 512B read vs. one that has to walk the cluster
// chain). A fixed 32-entry budget therefore hands the launcher frames that vary
// from ~free to tens of milliseconds, which is exactly the burst/stall pattern
// the track-list scroll had before it was paced on its own clock. Slicing on
// wall time instead makes the cost per call flat regardless of what the card
// does, which is what the caller actually needs to keep an animation smooth.
//
// One entry always runs before the deadline is consulted, so a slice can never
// be so small that the scan stops making progress. The one-shot phases (mount +
// alloc, opendir, sort) are not divisible: they run whole and return, so at
// worst a call overruns its slice by one of those -- the sort being the big one
// (see the caller's animation guard, which is what keeps it off a glide frame).
static void mp3_prefetch_run(int budget, uint64_t deadline_us) {
    switch (g_pf_phase) {
    case MP3_PF_DONE:
    case MP3_PF_FAILED:
        return;

    case MP3_PF_IDLE: {
        // First call: mount, allocate the playlist, open the first directory.
        sd_card_t *pSD = sd_get_by_num(0);
        if (f_mount(&pSD->fatfs, pSD->pcName, 1) != FR_OK) {
            g_pf_phase = MP3_PF_FAILED;
            return;
        }
        g_pf_mounted = true;
        if (!mp3_playlist_init()) {
            mp3_prefetch_release_sd();
            g_pf_phase = MP3_PF_FAILED;
            return;
        }
        g_track_count = 0;
        if (f_opendir(&g_pf_dir, MUSIC_DIR) == FR_OK) {
            g_pf_dir_open = true; g_pf_phase = MP3_PF_SCAN_MUSIC;
        } else if (f_opendir(&g_pf_dir, "") == FR_OK) {
            g_pf_dir_open = true; g_pf_phase = MP3_PF_SCAN_ROOT;
        } else {
            g_pf_phase = MP3_PF_SORT;   // no readable dirs -> sort 0 entries
        }
        return;
    }

    case MP3_PF_SCAN_MUSIC:
    case MP3_PF_SCAN_ROOT: {
        const char *dir = (g_pf_phase == MP3_PF_SCAN_MUSIC) ? MUSIC_DIR : "";
        FILINFO fno;
        for (int i = 0; i < budget; i++) {
            // End of this directory (read error or empty name) or list full.
            if (f_readdir(&g_pf_dir, &fno) != FR_OK || fno.fname[0] == '\0' ||
                g_track_count >= g_playlist_cap) {
                f_closedir(&g_pf_dir); g_pf_dir_open = false;
                if (g_pf_phase == MP3_PF_SCAN_MUSIC &&
                    g_track_count < g_playlist_cap &&
                    f_opendir(&g_pf_dir, "") == FR_OK) {
                    g_pf_dir_open = true; g_pf_phase = MP3_PF_SCAN_ROOT;
                } else {
                    g_pf_phase = MP3_PF_SORT;
                }
                return;
            }
            mp3_prefetch_consider(dir, &fno);
            // Checked AFTER the entry, so every call retires at least one.
            if (deadline_us && time_us_64() >= deadline_us) return;
        }
        return;     // budget spent; resume next call
    }

    case MP3_PF_SORT:
        mp3_sort_playlist(NULL);
        mp3_playlist_trim();        // hand the unused rows back before ROM prefetch runs
        mp3_prefetch_release_sd();
        g_playlist_prefetched = (g_track_count > 0);
        g_pf_phase = MP3_PF_DONE;
        printf("Playlist prefetch done: %d tracks\n", g_track_count);
        return;
    }
}

// Entry-count form. Used by the synchronous finalize path, where the whole
// point is to burn through whatever is left as fast as possible.
void mp3_prefetch_step(int budget) {
    mp3_prefetch_run(budget, 0);
}

// Time-sliced form: work for at most `slice_us` of wall clock. This is what the
// launcher calls per frame -- see the pacing block in run_launcher (sd.h).
void mp3_prefetch_step_us(uint32_t slice_us) {
    mp3_prefetch_run(INT32_MAX, time_us_64() + (uint64_t)slice_us);
}

// True once the background scan has finished (or failed) and no longer owns the
// SD card. The launcher uses this to scope its power-hold + watchdog protection
// to exactly the window where a scan has the card mounted.
bool mp3_prefetch_done(void) {
    return g_pf_phase == MP3_PF_DONE || g_pf_phase == MP3_PF_FAILED;
}

// Free any prefetched/partial playlist and reset state (user picked a non-music
// app, low-power shutdown, or we need a clean rebuild). play_mp3_stream() will
// rebuild from scratch if Music is somehow reached afterwards.
void mp3_prefetch_discard(void) {
    mp3_prefetch_release_sd();
    mp3_playlist_free();
    g_playlist_prefetched = false;
    g_pf_phase = MP3_PF_IDLE;
}

// Called when leaving the launcher for Music. Finishes any in-progress scan
// synchronously (SD already mounted, most work already done) so playback is
// instant, and leaves the SD unmounted for play_mp3_stream() to re-mount.
void mp3_prefetch_finalize_for_music(void) {
    int guard = 0;
    while (g_pf_phase != MP3_PF_DONE && g_pf_phase != MP3_PF_FAILED && guard++ < 100000) {
        mp3_prefetch_step(256);
        watchdog_update();   // pet in case the launcher armed the dog for a long sync finish
    }
    if (g_pf_phase == MP3_PF_FAILED) {
        // Couldn't prefetch (mount/alloc error) — clear so play_mp3_stream()
        // does its own build (and shows its own error if the card is truly bad).
        mp3_prefetch_discard();
    }
    mp3_prefetch_release_sd();   // defensive: ensure the card is unmounted
}


// ===================================================================
// MEMORY STRATEGY — READ BEFORE CHANGING
//
// RP2350 total SRAM: 520 KB (0x20000000–0x20082000)
// RP2350 PSRAM:      8 MB  (0x11000000)
//
// The SparkFun TLSF allocator manages SRAM + PSRAM as one pool,
// filling SRAM first. PSRAM reads are ~5x slower than SRAM.
// Game ROM is explicitly malloc'd into PSRAM and is never in SRAM.
//
// 32-bit audio only: a SECOND TLSF heap is carved off the top of PSRAM
// (sfe_pico_alloc.c, ~1.75 MB) and served by psram_malloc()/psram_free().
// The PCM decode double-buffers go there via the PCM_ALLOC macro so the
// doubled 32-bit buffers stay off scarce SRAM. The realtime I2S dma_buf
// stays in SRAM (never DMA from PSRAM). With 16-bit audio nothing is
// carved and PCM_ALLOC == malloc (SRAM), i.e. the legacy layout below.
//
// ── ACTUAL SRAM LAYOUT (from linker_custom.ld + build map) ──────
//
//   Region        Address                  Size   Notes
//   .data (RAM)   0x20000110–0x2000D01F    52 KB  RAM-resident code + data
//     of which:
//       peanut_gb time_critical            38 KB  __gb_read/write/step/draw etc.
//       other time_critical + .data        14 KB  gb_rom_read, SPI, scanvideo, etc.
//   .bss          0x2000D020–0x20028409   109 KB  static globals
//     of which:
//       struct gb_s (global.h)            ~49 KB  WRAM(32)+VRAM(16)+OAM+HRAM+misc
//       other statics                     ~60 KB  pixels_buf, palette cache, etc.
//   Heap          0x20028410–0x2007BFFF   334 KB  TLSF-managed (SRAM fills first)
//   Core1 stack   0x2007C000–0x2007DFFF    8 KB   grows down (separate from heap)
//   Core0 stack   0x2007E000–0x2007FFFF    8 KB   grows down (separate from heap)
//   SCRATCH_X     0x20080000–0x20080FFF    4 KB   pico_hdmi DMA ISR code
//   SCRATCH_Y     0x20081000–0x20081FFF    4 KB   scratch data
//   Total                                520 KB
//
// ── HEAP BUDGET (334 KB total) ──────────────────────────────────
//
// Emulator mode (persistent while game runs):
//   fb0 + fb1 + fb2  (gpu.h)   135 KB  — 3× framebuffer_t [144×160×2 + 4]
//   lvgl_fb          (gpu.h)    45 KB  — [160×144×2] UI display buffer
//   lv_buf1          (gpu.h)    45 KB  — [160×144×2] LVGL partial draw buf
//   I2S DMA buffer   (main.c)    3 KB  — AUDIO_SAMPLES(738) × 4 bytes
//   audio stream buf (main.c)    3 KB  — AUDIO_SAMPLES × 4 bytes
//   cart_ram                    ≤32 KB  — cartridge SRAM (game-dependent)
//   Subtotal                   ~263 KB → ~71 KB heap free
//
// Music mode SRAM budget (16-bit shown; 32-bit notes inline):
//   s_drmp3_pdata  (mp3.h)      64 KB  — drmp3 read buffer; MP3 TRACKS ONLY now.
//                                        (size = DRMP3_DATA_CHUNK_SIZE, settings.h).
//                                        Freed up front for WAV/FLAC/M4A tracks
//                                        (they never use it) → +64 KB SRAM for them.
//   s_pcmA + s_pcmB (mp3.h)     48 KB  — PCM double-buffers (24 KB each @16-bit).
//                                        @32-bit these are 96 KB and live in PSRAM
//                                        (PCM_ALLOC), NOT SRAM.
//   I2S DMA buffer (main.c)     24 KB  — PCM_FRAME_COUNT(6144) × 4 B (@32-bit: 48 KB,
//                                        stays in SRAM).
//   Subtotal (16-bit MP3)      ~136 KB → ~198 KB heap free between tracks
//   @32-bit non-MP3 (e.g. ALAC): only the 48 KB SRAM dma_buf is audio-resident in
//                                SRAM; PCM(96 KB) in PSRAM, drmp3 buffer freed.
//
// Persistent SRAM allocations:
//   drmp3 pData                 64 KB  — static via drmp3_sram_malloc; persists
//                                        across MP3 tracks but FREED up front when
//                                        a WAV/FLAC/M4A track starts (MP3-only buffer)
//   drflac state                64 KB  — persistent static via drflac_sram_malloc
//                                        (only when DRFLAC_PERSISTENT_SRAM=1;
//                                         when 0, drflac uses normal malloc/free per track)
//   Subtotal persistent      64–128 KB — allocated on first playback
//
// Per-track (freed at track end):
//   flac_seekcache              ~6 KB  — 512-entry dynamic seek cache
//   drwav / mp3_stream_t       <1 KB
//   Subtotal per-track         ~7 KB
//
// ── SRAM SAFETY ─────────────────────────────────────────────────
// drmp3 decoder state is allocated as a persistent static via custom
// allocators on first play. This ensures it lands in SRAM before the
// heap fragments, and eliminates the PSRAM spill that previously
// caused MP3 crackling.
//
// drflac state is controlled by DRFLAC_PERSISTENT_SRAM (settings.h):
//   1 = persistent SRAM pinning (same approach as drmp3)
//   0 = normal malloc/free per track (frees ~64KB between tracks)
// ===================================================================

// Persistent buffer for drmp3's internal pData.
// drmp3 uses onRealloc(NULL, DRMP3_DATA_CHUNK_SIZE) for its first allocation (equivalent
// to malloc). Our custom callbacks intercept this and return s_drmp3_pdata
// instead of calling system malloc, keeping pData in SRAM (always SRAM — hot,
// random-access — never PSRAM). The onFree callback is a no-op, so it survives
// across MP3 tracks; it is instead freed EXPLICITLY at the top of
// mp3_play_single_track when a non-MP3 (WAV/FLAC/M4A) track starts, since only
// the MP3 decoder uses it (reclaims DRMP3_DATA_CHUNK_SIZE for those formats).
static uint8_t *s_drmp3_pdata = NULL;
static size_t   s_drmp3_pdata_cap = 0;
#define DRMP3_PDATA_INIT_SIZE (DRMP3_DATA_CHUNK_SIZE)  // 32KB (settings.h)

// ── The four big persistent music buffers ────────────────────────────────────
// File scope (they were function-scope statics in mp3_play_single_track) so
// mp3_reserve_big_buffers() can claim them at app entry. See that function for
// why the timing matters.
//
//   s_pcmA / s_pcmB   48KB each, EVERY codec, whole session. Under 32-bit audio
//                     the I2S DMA reads these DIRECTLY, so a PSRAM landing puts
//                     the DMA back on the QMI bus -> white scanlines.
//   s_drmp3_pdata     64KB, MP3 ONLY, freed when a non-MP3 track starts.
//   s_mp3_state       ~32KB (sizeof(drmp3)), MP3 ONLY, same. Holds drmp3dec,
//                     whose mdct_overlap/qmf_state the synthesis filterbank
//                     reads AND writes every granule -- in PSRAM that is a QMI
//                     round trip per frame, on the same bus as the XIP code
//                     fetch. It is file-scope for the release path, NOT because
//                     it gets reserved early; see mp3_reserve_big_buffers().
static drmp3        *s_mp3_state = NULL;
static i2s_sample_t *s_pcmA = NULL;
static i2s_sample_t *s_pcmB = NULL;
static const uint32_t PCM_BUF_MAX = PCM_FRAME_COUNT * 2; // stereo max

// Release the two MP3-only buffers. Called when a WAV/FLAC/M4A track starts so
// their decoders get that ~96KB back -- ALAC in particular has no headroom to
// spare. They were reserved adjacently, so freeing both leaves ONE coalesced
// ~96KB hole that the next MP3 track drops straight back into.
static void mp3_release_mp3_only_buffers(void) {
    if (s_drmp3_pdata) {
        free(s_drmp3_pdata);
        s_drmp3_pdata = NULL;
        s_drmp3_pdata_cap = 0;
    }
    if (s_mp3_state) {
        free(s_mp3_state);
        s_mp3_state = NULL;
    }
}

// ── Claim the big buffers while the heap is still one contiguous run ─────────
// Called from play_mp3_stream() BEFORE any LVGL/track-list/playlist allocation.
//
// Why here and not lazily per-track: TLSF never relocates a live block (callers
// hold raw pointers), so there is no defrag -- the ONLY lever on placement is
// allocation ORDER. Apps never return (each switch reboots, main.c), so Music
// starts with a virgin heap and its layout is decided entirely by what it asks
// for first. Left lazy, ~93KB of UI churn goes first and the giants have to fit
// in whatever run survives: measured on hardware, pData(64KB) took the front of
// a 135KB hole and pcmB(48KB) then had nowhere to go and spilled to PSRAM, and
// s_mp3_state(32KB) spilled even with 87KB reported free. Claimed here they come
// out of one clean run and the UI fragments only the space above them.
//
// Order is deliberate: the two DMA-visible PCM buffers first (they must never
// spill), then the MP3-only pair adjacent to each other so releasing them leaves
// one coalesced hole rather than two stranded ones.
//
// Failure is NOT fatal -- each site below still allocates on demand, and the
// allocator's own PSRAM fallback keeps playback working. SFE_ALLOC_TRACE will
// say so loudly if that happens.
// ONLY the PCM pair is reserved -- deliberately NOT the MP3-only buffers.
//
// The two classes of buffer have different lifetimes and want opposite
// treatment. s_pcmA/s_pcmB are shared by every codec and live for the entire
// session, so pinning them at the bottom of a virgin heap costs nothing (they
// get allocated regardless) and takes them permanently out of the fragmentation
// picture. Per-track codec state is the opposite: MP3's pData+drmp3, drflac's
// state, the m4a/ALAC buffers -- each is claimed when its codec comes on and
// released before the next one allocates (mp3_release_mp3_only_buffers runs at
// the TOP of mp3_play_single_track). That is symmetric alloc/free, so those
// blocks coalesce back into one run every time a track changes and the region
// above the PCM buffers stays defragmented on its own.
//
// Reserving the MP3-only pair here too would fight that: it would pin 96KB of
// MP3-specific state at the bottom, only for a FLAC/ALAC first track to
// immediately hand it back, punching a permanent hole UNDER the long-lived UI
// allocations where nothing can coalesce it away.
static void mp3_reserve_big_buffers(void) {
#if PRINT_MEM_STATS
    printf("[MEM] before music reserve: SRAM free %u KB, largest hole %u KB\n",
           (unsigned)((sfe_mem_sram_size() - sfe_mem_sram_used()) / 1024),
           (unsigned)(sfe_mem_sram_max_free_size() / 1024));
#endif
    if (!s_pcmA) s_pcmA = (i2s_sample_t *)malloc(PCM_BUF_MAX * sizeof(i2s_sample_t));
    if (!s_pcmB) s_pcmB = (i2s_sample_t *)malloc(PCM_BUF_MAX * sizeof(i2s_sample_t));

#define MP3_POOL(p) ((p) == NULL ? "FAILED" \
                     : ((((uintptr_t)(p)) & 0xFF000000u) == 0x20000000u ? "SRAM" : "PSRAM"))
    printf("[MEM] music reserve: pcmA=%p (%s) pcmB=%p (%s)\n",
           (void *)s_pcmA, MP3_POOL(s_pcmA), (void *)s_pcmB, MP3_POOL(s_pcmB));
#undef MP3_POOL
}

static void *drmp3_sram_malloc(size_t sz, void *pUserData) {
    (void)pUserData;
    if (!s_drmp3_pdata) {
        size_t alloc_sz = (sz > DRMP3_PDATA_INIT_SIZE) ? sz : DRMP3_PDATA_INIT_SIZE;
        s_drmp3_pdata = (uint8_t *)malloc(alloc_sz);
        s_drmp3_pdata_cap = s_drmp3_pdata ? alloc_sz : 0;
    }
    if (sz <= s_drmp3_pdata_cap) return s_drmp3_pdata;
    uint8_t *p = (uint8_t *)realloc(s_drmp3_pdata, sz);
    if (p) { s_drmp3_pdata = p; s_drmp3_pdata_cap = sz; }
    return p;
}

static void *drmp3_sram_realloc(void *p, size_t sz, void *pUserData) {
    (void)pUserData;
    // NULL realloc = first allocation. Route through persistent buffer so we
    // don't leak a new pData block on every drmp3_init (our free is a no-op).
    if (p == NULL || p == s_drmp3_pdata) {
        if (sz <= s_drmp3_pdata_cap) return s_drmp3_pdata;
        uint8_t *np = (uint8_t *)realloc(s_drmp3_pdata, sz);
        if (np) { s_drmp3_pdata = np; s_drmp3_pdata_cap = sz; }
        return np;
    }
    return realloc(p, sz);
}

static void drmp3_sram_free(void *p, void *pUserData) {
    (void)pUserData; (void)p;
}

static const drmp3_allocation_callbacks s_drmp3_alloc = {
    .pUserData = NULL,
    .onMalloc  = drmp3_sram_malloc,
    .onRealloc = drmp3_sram_realloc,
    .onFree    = drmp3_sram_free,
};

#if DRFLAC_PERSISTENT_SRAM
// Persistent buffer for drflac's internal decoder state (~49 KB).
// This is a persistent static allocation (not per-track) to ensure the
// decoder lands in SRAM before heap fragmentation, preventing PSRAM spills
// that cause UI lag during playback.
static uint8_t *s_drflac_pdata = NULL;
static size_t   s_drflac_pdata_cap = 0;
#define DRFLAC_PDATA_INIT_SIZE (64 * 1024)  // 64KB initial allocation

static void *drflac_sram_malloc(size_t sz, void *pUserData) {
    (void)pUserData;
    if (!s_drflac_pdata) {
        size_t alloc_sz = (sz > DRFLAC_PDATA_INIT_SIZE) ? sz : DRFLAC_PDATA_INIT_SIZE;
        s_drflac_pdata = (uint8_t *)malloc(alloc_sz);
        s_drflac_pdata_cap = s_drflac_pdata ? alloc_sz : 0;
    }
    if (sz <= s_drflac_pdata_cap) return s_drflac_pdata;
    uint8_t *p = (uint8_t *)realloc(s_drflac_pdata, sz);
    if (p) { s_drflac_pdata = p; s_drflac_pdata_cap = sz; }
    return p;
}

static void *drflac_sram_realloc(void *p, size_t sz, void *pUserData) {
    (void)pUserData;
    if (p == NULL || p == s_drflac_pdata) {
        if (sz <= s_drflac_pdata_cap) return s_drflac_pdata;
        uint8_t *np = (uint8_t *)realloc(s_drflac_pdata, sz);
        if (np) { s_drflac_pdata = np; s_drflac_pdata_cap = sz; }
        return np;
    }
    return realloc(p, sz);
}

static void drflac_sram_free(void *p, void *pUserData) {
    (void)pUserData; (void)p;
}

static const drflac_allocation_callbacks s_drflac_alloc = {
    .pUserData = NULL,
    .onMalloc  = drflac_sram_malloc,
    .onRealloc = drflac_sram_realloc,
    .onFree    = drflac_sram_free,
};
#endif // DRFLAC_PERSISTENT_SRAM

// ===================================================================
// FLAC seeking for a NO-SEEKTABLE file — byte-oriented, like the MP3 path.
//
// Why not drflac_seek_to_pcm_frame(): with no seektable it runs a byte-range
// binary search = 10-40 RANDOM f_lseek()s. On a PC each is free; on the device
// every FatFS f_lseek walks the file's cluster chain on the SD card, so a seek
// far into the track runs long enough to trip the 4 s watchdog (boot loop). It's
// worst right after a resume-jump: rewinding into the un-played 0..resume gap
// makes the search scan that whole byte range. Measured on the real file: plain
// PCM seek = 11-47 reads / 3-39 seeks; the resync below = 1-6 reads, 1 seek.
//
// Instead we seek to a byte offset (known exactly for resume, estimated from the
// dynamic cache + ratio for FF/RW) and resync forward to the next CRC-valid
// frame. drflac__seek_to_approximate_flac_frame_to_byte is a dr_flac internal —
// safe to call because mp3.h only ever compiles inside main.c's translation
// unit, after dr_flac.h's implementation.
// ===================================================================

// Core: ONE f_lseek to target_byte + a short forward resync. Returns the PCM
// frame landed on, or UINT64_MAX if no valid frame could be found.
//
// rangeLo/rangeHi are both pinned to target_byte on purpose. Those are only
// dr_flac's halving bounds for a FAILED attempt, and with the full file passed
// in it "recovers" by jumping to the MIDDLE of the file -- landing minutes from
// where the user asked (observed: a rewind to 188.9 s landing at 111.9 s) after
// an unbounded rescan. Pinning them makes dr_flac give up after exactly one
// attempt, and we do the recovery ourselves: step back a chunk and retry, so
// every attempt stays local and the whole call is bounded by FLAC_RESYNC_TRIES.
#define FLAC_RESYNC_TRIES       4
#define FLAC_RESYNC_BACKOFF     65536u   // step back per retry (>> max frame size)

static uint64_t flac_resync_at_byte(drflac *flac, uint64_t target_byte, uint64_t file_size) {
    uint64_t first = flac->firstFLACFramePosInBytes;
    g_flac_seek_active = true;
    uint64_t landed = UINT64_MAX;

    for (int attempt = 0; attempt < FLAC_RESYNC_TRIES; attempt++) {
        uint64_t tb = target_byte;
        if (tb < first)       tb = first;
        if (tb > file_size)   tb = file_size;
        watchdog_update();
        uint64_t last = 0;
        if (drflac__seek_to_approximate_flac_frame_to_byte(flac, tb, tb, tb, &last)) {
            landed = flac->currentPCMFrame;
            break;
        }
        // Failed here (truncated frame, or we clamped past the last full frame).
        // Back off toward the start -- never forward, or we'd skip audio.
        if (tb <= first) break;
        target_byte = (tb > first + FLAC_RESYNC_BACKOFF) ? tb - FLAC_RESYNC_BACKOFF : first;
    }

    watchdog_update();
    g_flac_seek_active = false;
    return landed;
}

// Resume: seek to the exact persisted byte offset. Backs off the read-ahead so
// the resync lands at/before the resume frame (persisted offset is a FatFS
// f_tell, up to FLAC_READ_AHEAD_BYTES past the true decode byte). Records where
// it lands as seekpoint[1] so later in-track seeks near here stay cheap. Returns
// the landed frame, or 0 (start over) if the data is too corrupt to resync.
static uint64_t flac_resume_seek(drflac *flac, uint64_t byte_offset, uint64_t file_size,
                                 drflac_seekpoint *seekcache, uint32_t *seekcache_count) {
    uint64_t first = flac->firstFLACFramePosInBytes;
    uint64_t off = (byte_offset > first + FLAC_READ_AHEAD_BYTES)
                 ? byte_offset - first - FLAC_READ_AHEAD_BYTES : 0;

    uint64_t landed = flac_resync_at_byte(flac, first + off, file_size);
    if (landed == UINT64_MAX) {                 // corrupt/truncated — resume from the top
        drflac_seek_to_pcm_frame(flac, 0);
        return 0;
    }
    if (seekcache && *seekcache_count >= 1 && *seekcache_count < FLAC_SEEK_CACHE_ENTRIES) {
        seekcache[1].firstPCMFrame   = landed;
        seekcache[1].flacFrameOffset = off;
        seekcache[1].pcmFrameCount   = flac->maxBlockSizeInPCMFrames ? flac->maxBlockSizeInPCMFrames : 4096;
        if (*seekcache_count < 2) *seekcache_count = 2;
        flac->seekpointCount = *seekcache_count;
    }
    return landed;
}

// FF/RW: estimate the target byte by interpolating the two dynamic-cache
// seekpoints that bracket target_frame (the cache is a "cursored seektable" that
// fills in as you play), whole-file ratio in the gaps. Returns the frame landed
// on, which drives the displayed time, so the readout is truthful even when the
// estimate is loose on VBR.
static uint64_t flac_seek_to_frame_by_byte(drflac *flac, uint64_t target_frame, uint64_t file_size,
                                           drflac_seekpoint *seekcache, uint32_t seekcache_count) {
    uint64_t first = flac->firstFLACFramePosInBytes;
    uint64_t total = flac->totalPCMFrameCount ? flac->totalPCMFrameCount : (target_frame + 1);
    if (target_frame >= total) target_frame = total - 1;

    // Bracket target_frame with the nearest cache points below/above; default to
    // the whole span [frame 0 .. total] mapped to [first .. file_size].
    uint64_t lo_f = 0,     lo_b = first;
    uint64_t hi_f = total, hi_b = file_size;
    if (seekcache) {
        for (uint32_t i = 0; i < seekcache_count; i++) {
            uint64_t f = seekcache[i].firstPCMFrame;
            uint64_t b = first + seekcache[i].flacFrameOffset;
            if (f <= target_frame && f >= lo_f) { lo_f = f; lo_b = b; }
            if (f >  target_frame && f <  hi_f) { hi_f = f; hi_b = b; }
        }
    }
    // Linear byte estimate within the bracket (product fits in u64: <=~1e7 * ~2e7).
    uint64_t est = (hi_f > lo_f && hi_b > lo_b)
                 ? lo_b + (target_frame - lo_f) * (hi_b - lo_b) / (hi_f - lo_f)
                 : lo_b;
    uint64_t target_byte = (est > first + FLAC_READ_AHEAD_BYTES) ? est - FLAC_READ_AHEAD_BYTES : first;
    // Never aim at the last frame: there's no whole frame left to resync onto, so
    // the attempt always fails and we burn the retries. Holding FF into the end of
    // the track just decodes out the tail and ends it normally.
    if (target_byte + FLAC_RESYNC_BACKOFF > file_size) {
        target_byte = (file_size > first + FLAC_RESYNC_BACKOFF) ? file_size - FLAC_RESYNC_BACKOFF : first;
    }

    // UINT64_MAX on failure: the caller holds its current position rather than
    // taking a plain drflac_seek_to_pcm_frame, whose no-seektable binary search
    // is the unbounded 10-40 random f_lseek path this whole file exists to avoid.
    return flac_resync_at_byte(flac, target_byte, file_size);
}

// ===================================================================
// Seek helper: approximate seek by jumping compressed bytes
// ===================================================================
static bool seek_relative_seconds(
    mp3_stream_t *stream,
    drmp3 *mp3,
    int seconds,
    int sample_rate,
    bool *fill_ready,
    uint32_t *seeked_byte_pos,   // out: byte position seeked to (before drmp3_init)
    uint64_t played_frames_ref   // current played_frames for time calculation
){
    if (!stream) return false;

    DWORD fsize = f_size(&stream->file);

    // Compute target byte from known current display time + seek delta.
    // Using f_tell as a base is wrong because drmp3's internal buffer keeps
    // f_tell far ahead of actual playback; g_time_display_* tracks real position.
    int64_t new_pos;
    if (g_total_duration_ms > 0 && fsize > 0) {
        int64_t cur_ms = (int64_t)((played_frames_ref - g_time_display_base_frames) * 1000 / sample_rate)
                         + g_time_display_offset_ms;
        int64_t target_ms = cur_ms + (int64_t)seconds * 1000;
        if (target_ms < 0) target_ms = 0;
        if (target_ms > (int64_t)g_total_duration_ms) target_ms = (int64_t)g_total_duration_ms;
        // Map target_ms into the audio region only (skip the ID3 header)
        int64_t audio_start = (int64_t)g_mp3_audio_start;
        int64_t audio_bytes = (int64_t)fsize - audio_start;
        if (audio_bytes < 0) audio_bytes = 0;
        new_pos = audio_start + (audio_bytes > 0
                  ? audio_bytes * target_ms / (int64_t)g_total_duration_ms
                  : 0);
    } else {
        // Fallback: use f_tell when duration unknown; clamp to audio start
        new_pos = (int64_t)f_tell(&stream->file) + (int64_t)16000 * seconds;
        if (new_pos < (int64_t)g_mp3_audio_start) new_pos = (int64_t)g_mp3_audio_start;
    }
    if (new_pos < 0) new_pos = 0;
    if (new_pos > (int64_t)fsize) new_pos = (int64_t)fsize;

    f_lseek(&stream->file, (DWORD)new_pos);
    if (seeked_byte_pos) *seeked_byte_pos = (uint32_t)new_pos;

    stream->eof = false;

    // Mark fill_ready false now so the main loop won't use stale buf_decoding
    // even if the reinit below fails.
    *fill_ready = false;

    // Re-init decoder. memset first: drmp3_uninit with our no-op free leaves
    // pData/dataSize/dataCapacity non-zero, which confuses drmp3_init_internal.
    drmp3_uninit(mp3);
    memset(mp3, 0, sizeof(drmp3));
    if (!drmp3_init(mp3,
                    mp3_fatfs_read,
                    NULL,
                    NULL,
                    drmp3_on_meta,
                    stream,
                    &s_drmp3_alloc)) {
        printf("E drmp3_init after seek\n");
        return false;
    }

    return true;
}


static inline int adaptive_seek_step_ms(uint64_t held_ms) {
    if (held_ms < SEEK_STAGE_1_MS)
        return SEEK_STEP_1S;
    if (held_ms < SEEK_STAGE_2_MS)
        return SEEK_STEP_2S;
    if (held_ms < SEEK_STAGE_3_MS)
        return SEEK_STEP_3S;
    if (held_ms < SEEK_STAGE_4_MS)
        return SEEK_STEP_5S;
    return SEEK_STEP_10S;
}

// Interval between auto-repeat steps for a held UP/DOWN, ramping from
// NAV_REPEAT_START_INTERVAL_MS down to NAV_REPEAT_FAST_INTERVAL_MS over
// NAV_REPEAT_RAMP_MS once the hold threshold has been crossed. held_ms is
// measured from the PRESS, so the ramp is offset by NAV_PAGE_HOLD_TIME_MS.
//
// The ramp is #if'd rather than left to a runtime early-out because a
// NAV_REPEAT_RAMP_MS of 0 would otherwise leave a literal `/ 0` in the source:
// unreachable at runtime (the t >= RAMP test returns first), but GCC's
// -Wdiv-by-zero fires on the expression regardless of what guards it.
static inline uint32_t nav_repeat_interval_ms(uint64_t held_ms)
{
#if NAV_REPEAT_RAMP_MS > 0 && NAV_REPEAT_START_INTERVAL_MS > NAV_REPEAT_FAST_INTERVAL_MS
    if (held_ms <= NAV_PAGE_HOLD_TIME_MS)
        return NAV_REPEAT_START_INTERVAL_MS;

    uint64_t t = held_ms - NAV_PAGE_HOLD_TIME_MS;
    if (t >= NAV_REPEAT_RAMP_MS)
        return NAV_REPEAT_FAST_INTERVAL_MS;

    return NAV_REPEAT_START_INTERVAL_MS -
           (uint32_t)(((NAV_REPEAT_START_INTERVAL_MS - NAV_REPEAT_FAST_INTERVAL_MS) * t)
                      / NAV_REPEAT_RAMP_MS);
#else
    (void)held_ms;
    return NAV_REPEAT_FAST_INTERVAL_MS;
#endif
}

// Stamp the next auto-repeat deadline after a step. Advances by exactly one
// interval instead of parking at now_us: a step that fires late (the controls
// pass it was due on lost its window to the DMA reserve or an SD refill) then
// still owes the following step immediately, so a blocked window costs phase
// rather than a whole row -- which is what keeps the AVERAGE rate at the
// interval even though individual passes are ragged. Clamped to one interval
// of debt so a long blackout can't bank a burst of catch-up steps.
static inline void nav_repeat_advance(uint64_t *last_us, uint32_t iv_ms, uint64_t now_us)
{
    uint64_t iv_us = (uint64_t)iv_ms * 1000;
    *last_us += iv_us;
    if (now_us - *last_us > iv_us) *last_us = now_us;
}

// Move the selection by `delta` ROWS on whatever screen is up, wrapping, and
// re-derive g_selected_file from the new row. In Songs the row and the playlist
// index are the same number, so this is exactly what it always did.
static inline void mp3_select_relative(int delta, lv_obj_t *mp3_list_obj)
{
    int n = mp3_rows_count();
    if (n <= 0) return;

    int new_row = g_view.sel + delta;

    // Wrap around nicely
    if (new_row < 0) {
        new_row = (new_row % n + n) % n;
    } else if (new_row >= n) {
        new_row = new_row % n;
    }

    g_view.sel = new_row;
    mp3_view_sync_selected();

    mp3_draw_view(mp3_list_obj);
}

// ── Letter jump (the third stage of a held UP/DOWN) ─────────────────────────

// The lowercased first letter of a row, or one shared key for anything else --
// the same rule as arc_key() in archive.h, so both lists group alike.
// Non-letters sort on both sides of the letters, which only means a few
// separate '#' runs.
static char mp3_row_key(int row)
{
    unsigned char c = (unsigned char)mp3_row_text(row)[0];
    if (c >= 'A' && c <= 'Z') c += 32;
    return (c >= 'a' && c <= 'z') ? (char)c : '#';
}

// Letters only mean something where the rows are in name order: Songs sorted by
// Name (row text = basename, the mp3_name_cmp key) and the Albums/Artists lists
// (lib_order_cmp; "Unknown ..." pinned last just forms its own run). Not inside
// a group (track-number order) and not under the Newest sort.
static bool mp3_view_is_alphabetical(void)
{
    if (g_view.nav == MP3_NAV_SONGS || !lib_ready()) return !g_music_sort_newest;
    return !g_view.in_group;
}

static int mp3_row_run_start(int row)
{
    char k = mp3_row_key(row);
    while (row > 0 && mp3_row_key(row - 1) == k) row--;
    return row;
}

// The letter box. A child of the SCREEN, not the list: every list redraw cleans
// the list's children. The delete hook NULLs the handles, so a screen teardown
// that takes the box with it can't leave them dangling.
static lv_obj_t *g_mp3_letter_box     = NULL;
static lv_obj_t *g_mp3_letter_lbl     = NULL;
static uint64_t  g_mp3_letter_hide_us = 0;   // 0 = still held, stay up

static void mp3_letter_box_deleted_cb(lv_event_t *e)
{
    (void)e;
    g_mp3_letter_box = NULL;
    g_mp3_letter_lbl = NULL;
}

static void mp3_letter_box_show(char key)
{
    if (!g_mp3_letter_box) {
        lv_obj_t *box = lv_obj_create(lv_scr_act());
        lv_obj_remove_style_all(box);
        lv_obj_set_size(box, MP3_LETTER_BOX_SIZE, MP3_LETTER_BOX_SIZE);
        lv_obj_center(box);
        lv_obj_set_style_radius(box, 10, 0);
        lv_obj_set_style_bg_color(box, lv_color_hex(MP3_LETTER_BOX_BG), 0);
        lv_obj_set_style_bg_opa(box, MP3_LETTER_BOX_OPA, 0);
        lv_obj_clear_flag(box, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(box, mp3_letter_box_deleted_cb, LV_EVENT_DELETE, NULL);

        lv_obj_t *lbl = lv_label_create(box);
        lv_obj_set_style_text_font(lbl, UI_FONT_28, 0);
        lv_obj_set_style_text_color(lbl, lv_color_hex(MP3_LETTER_BOX_FG), 0);
        lv_obj_center(lbl);

        g_mp3_letter_box = box;
        g_mp3_letter_lbl = lbl;
    }
    char txt[2] = { (key >= 'a' && key <= 'z') ? (char)(key - 32) : '#', '\0' };
    lv_label_set_text(g_mp3_letter_lbl, txt);
    g_mp3_letter_hide_us = 0;
}

// The button came up: start the linger. Called every pass while released, so
// only the first call after a show sets the deadline.
static void mp3_letter_box_release(uint64_t now_us)
{
    if (g_mp3_letter_box && g_mp3_letter_hide_us == 0)
        g_mp3_letter_hide_us = now_us + (uint64_t)MP3_LETTER_BOX_LINGER_MS * 1000;
}

static void mp3_letter_box_tick(uint64_t now_us)
{
    if (g_mp3_letter_box && g_mp3_letter_hide_us && now_us >= g_mp3_letter_hide_us)
        lv_obj_del(g_mp3_letter_box);   // the delete hook clears the handles
}

// Forward: the first row of the next letter (wrapping to the top). Back: the
// top of this letter, or of the previous one when already there (wrapping to
// the last letter).
static void mp3_select_letter(int dir, lv_obj_t *mp3_list_obj)
{
    const int n = mp3_rows_count();
    if (n <= 0) return;
    const int sel = (g_view.sel >= 0 && g_view.sel < n) ? g_view.sel : 0;
    int to = 0;
    if (dir > 0) {
        char k = mp3_row_key(sel);
        for (int i = sel + 1; i < n; i++)
            if (mp3_row_key(i) != k) { to = i; break; }
    } else {
        int s = mp3_row_run_start(sel);
        to = (s < sel) ? s : mp3_row_run_start(s > 0 ? s - 1 : n - 1);
    }
    g_view.sel = to;
    mp3_view_sync_selected();
    mp3_draw_view(mp3_list_obj);
    mp3_letter_box_show(mp3_row_key(to));
}

#define MP3_RESUME_SEEKBACK_BYTES (56u * 1024u)

// Byte offset of the current decode position, used as the resume point.
// f_tell is the absolute FatFS read cursor; dr_mp3 keeps up to a 64 KB cache
// of bytes it has read but not yet decoded, so the true playback byte is
// f_tell - mp3->dataSize. (mp3 is NULL for WAV/FLAC/M4A — they map the raw
// f_tell to a frame by file-size ratio on resume, so return f_tell as-is.)
static uint32_t mp3_get_resume_offset(const mp3_stream_t *s, const drmp3 *mp3) {
    uint32_t tell = (uint32_t)flac_ra_tell((FIL *)&s->file);   // FLAC: logical, not read-ahead
    if (mp3) {
        uint32_t buffered = (uint32_t)mp3->dataSize;
        return (tell >= buffered) ? (tell - buffered) : 0;
    }
    return tell;
}

// Max ID3v2 bytes scanned for text frames. Title/artist/album sit near the
// front; embedded artwork (APIC) is typically last, so this captures the text
// we need without pulling a large tag into RAM.
#define MP3_ID3_SCAN_MAX (16u * 1024u)

// Seek past ID3v2 tag so drmp3_init starts at audio frames immediately.
// Also parses text metadata into stream->tags using a bounded temporary
// scratch buffer. Returns audio start byte offset.
static uint32_t mp3_skip_id3v2(FIL *f, mp3_stream_t *stream) {
    uint8_t hdr[10];
    UINT br;
    if (f_lseek(f, 0) != FR_OK) return 0;
    if (f_read(f, hdr, 10, &br) != FR_OK || br < 10) { f_lseek(f, 0); return 0; }
    if (hdr[0] != 'I' || hdr[1] != 'D' || hdr[2] != '3') { f_lseek(f, 0); return 0; }

    uint32_t tag_sz = ((uint32_t)(hdr[6] & 0x7F) << 21)
                    | ((uint32_t)(hdr[7] & 0x7F) << 14)
                    | ((uint32_t)(hdr[8] & 0x7F) <<  7)
                    |  (uint32_t)(hdr[9] & 0x7F);
    uint32_t skip_to = 10 + tag_sz;
    if (hdr[5] & 0x10) skip_to += 10; // ID3v2 footer

    // Parse text frames (title/artist/album) from the first chunk of the tag
    // using a small temporary buffer freed immediately — no persistent alloc.
    if (stream && tag_sz > 0) {
        uint32_t read_sz = (10 + tag_sz <= MP3_ID3_SCAN_MAX)
                         ? (10 + tag_sz) : MP3_ID3_SCAN_MAX;
        uint8_t *scratch = (uint8_t *)malloc(read_sz);
        memset(&stream->tags, 0, sizeof(stream->tags));
        if (scratch) {
            UINT tag_br = 0;
            if (f_lseek(f, 0) == FR_OK)
                f_read(f, scratch, read_sz, &tag_br);
            if (tag_br >= 10)
                parse_id3v2(scratch, tag_br, &stream->tags);
            free(scratch);
        }
    }

    f_lseek(f, skip_to);
    printf("ID3v2 skip: %lu bytes, title='%s'\n", (unsigned long)skip_to,
           (stream && stream->tags.title[0]) ? stream->tags.title : "(none)");
    return skip_to;
}

bool mp3_resume_open(mp3_stream_t *s, uint32_t byte_offset) {
    if (!s) return false;

    uint32_t start = (byte_offset > MP3_RESUME_SEEKBACK_BYTES)
                   ? (byte_offset - MP3_RESUME_SEEKBACK_BYTES)
                   : 0;

    if (f_lseek(&s->file, start) != FR_OK) return false;

    s->eof = false;
    return true;
}

void mp3_save_shutdown(int current_track_index, uint64_t played_frames, drmp3_uint32 sampleRate, const mp3_stream_t *s, const drmp3 *mp3) {
    // The DISPLAYED position (same formula as the Now Playing clock), not raw
    // played_frames: a repeat restart keeps played_frames counting past the end
    // (it rebases the display instead), and MP3 restarts it at 0 on resume. The
    // WAV/FLAC/M4A resume seeks by this value.
    int64_t pos_ms = (sampleRate > 0)
        ? (int64_t)((played_frames - g_time_display_base_frames) * 1000ULL / sampleRate)
          + g_time_display_offset_ms
        : 0;
    if (pos_ms < 0) pos_ms = 0;
    if (g_total_duration_ms > 0 && pos_ms > (int64_t)g_total_duration_ms) pos_ms = g_total_duration_ms;
    uint32_t final_position_ms = (uint32_t)pos_ms;

    // While dimmed (always-on idle) the live LEDs hold the faded-down values, so
    // save the pre-dim brightness instead — otherwise a power-off while dimmed
    // would persist L3 backlight / 0 button LEDs.
    uint16_t temp_lcd_led = g_mp3_inactive ? sd_prev_lcd_led_duty_cycle
                          : (g_mp3_dimmed && mp3_dim_touched_lcd) ? mp3_dim_saved_lcd
                          : lcd_led_duty_cycle;
    uint16_t temp_button_led = (g_mp3_inactive || g_mp3_dimmed) ? saved_button_brightness
                                                                : button_led_duty_cycle;

    // Button LEDs off first, as gameplay's switch-off does it (main.c) -- the
    // brightness to persist was captured just above. They used to stay lit
    // through the whole save and vanish with everything else at the cut. The
    // backlight goes dark with the first save below (mp3_save_resume's
    // shutdown_lcd, held by hold_sd_busy), and the power LED stays lit as the
    // "still saving" light until release_power() drops the rail.
    decrease_button_brightness(MAX_BRIGHTNESS);

    // Save resume info
    mp3_save_resume(current_track_index, final_position_ms, true, mp3_get_resume_offset(s, mp3));

    // Toggling Shuffle ON only raises g_shuffle_needs_rebuild; the reshuffle
    // happens at the next track change. Power off before that change and the
    // flag (never persisted) was dropped, so the next boot came up on the OLD
    // permutation and it looked like the toggle did nothing.
    //
    // A new SEED is the whole reshuffle: only {count,pos,seed} is persisted, and
    // shuffle_load_state() regenerates the permutation from the seed at boot.
    // Building it here would be O(n) work (up to 4096 entries) on an array that
    // release_power() discards on the next line.
    if (g_shuffle_enabled && g_shuffle_needs_rebuild) {
        g_shuffle_seed = shuffle_generate_seed();
        g_shuffle_needs_rebuild = false;
    }

    // Save shuffle order
    shuffle_save_state(true);

#if TIE_PWR_LED_TO_LCD
    pwr_led_duty_cycle = temp_lcd_led;
#endif
    save_system_settings_if_changed(temp_lcd_led, temp_button_led, low_power ? prev_pwr_led_duty_cycle : pwr_led_duty_cycle, manual_palette_selected, wash_out_level, last_filename_raw, auto_load_state, crt_mode, battery_resume_pending, last_used_app, true);

    // Save MP3 audio settings (gain, speaker gain, EQ, 3D, output mode) to SD
    save_mp3_audio_settings(true);  // hold_sd_busy=true (power-off sequence)

    // Final pedometer read + persist so today's step total is exact at power-off
    // (covers both the switch-off and battery-die routes into this function).
    step_counter_sample();
    step_counter_save();
#if ENABLE_ESP
    bt_devices_save_if_dirty();   // pairings/auto-connect edited this session
#endif

#if ENABLE_SDCARD
    // Last write is done — let the card finish committing before Vcc drops.
    // Lives here (not at the call sites) because this function only ever runs
    // as the final save of a power-off sequence.
    sd_settle_for_power_off();
#endif
}

// ===================================================================
// Library build driver                        (design doc §5 + finding F)
// ===================================================================
// Music runs with power latched (hold_power()) and a 4 s watchdog armed, and the
// GPIO_SW_OUT poll lives in mp3_play_single_track's UI loop -- which a blocking
// scanner never reaches. So this loop carries BOTH itself: a watchdog_update()
// and a switch-off check on every batch. Without them, flipping the power switch
// off mid-scan would do NOTHING and the watchdog would reboot us partway through
// a several-minute operation.
//
// The full build blocks rather than interleaving. Each tag read is an open +
// seek + up to a 16 KB read landing on top of a decode loop whose margin is
// already set by the 1-in-16 slow SD read, and this is a once-ever operation --
// so playback is paused for the duration instead. (§5's interleaved path for
// small incremental updates is not implemented yet; small updates take the same
// paused path, just without the progress screen.)

// Files per lib_scan_step() batch. Small enough that the switch-off poll below
// stays responsive (~43 ms/file measured, so a batch is ~350 ms).
#define MP3_LIB_SCAN_BATCH     8
// Below this many files to read, scan silently: it is under a second and a
// progress screen would just flash. Above it, show one.
#define MP3_LIB_PROGRESS_MIN   16

static lv_obj_t *s_lib_prog_obj  = NULL;   // overlay container, NULL when down
static lv_obj_t *s_lib_prog_text = NULL;   // the "123 / 456" counter label

// Why the library is being scanned. Only the wording differs -- but the wording
// is the whole point: a scan the user asked for, a scan that just happens on the
// first Albums open, and a scan the firmware decided to run to reclaim dead
// groups are three different events, and the last one especially must not claim
// the user pressed something. (design §4.5.2)
typedef enum {
    MP3_LIB_PROG_FIRST = 0,   // automatic first build / new files picked up
    MP3_LIB_PROG_RESCAN,      // the "Rescan Library" menu row
    MP3_LIB_PROG_RECLAIM,     // group/pool pressure garbage collection
} mp3_lib_prog_kind_t;

// A progress overlay drawn ON TOP of the player, NOT mp3_show_fullscreen_message:
// that one lv_obj_clean()s the screen, which would destroy mp3_list_obj and the
// hint bars that the rest of this file holds cached pointers to.
// `kind` only swaps the wording: "this happens once" is true of the automatic
// first build and a lie on the row the user just pressed for the second time.
static void mp3_lib_progress_open(mp3_lib_prog_kind_t kind)
{
    if (s_lib_prog_obj) return;

    lv_obj_t *box = lv_obj_create(lv_scr_act());
    lv_obj_set_size(box, DISP_HOR_RES, DISP_VER_RES);
    lv_obj_center(box);
    lv_obj_set_style_bg_color(box, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(box, 0, 0);
    lv_obj_set_style_radius(box, 0, 0);
    lv_obj_set_scrollbar_mode(box, LV_SCROLLBAR_MODE_OFF);

    lv_obj_t *t = lv_label_create(box);
    lv_obj_set_style_text_font(t, UI_FONT_10, 0);
    lv_obj_set_style_text_color(t, lv_color_hex(0xFFD24A), 0);
    lv_obj_align(t, LV_ALIGN_CENTER, 0, -16);
    lv_label_set_text(t, (kind == MP3_LIB_PROG_RESCAN)  ? "Rescanning Library"  :
                         (kind == MP3_LIB_PROG_RECLAIM) ? "Tidying Music Library"
                                                        : "Building Music Library");

    lv_obj_t *sub = lv_label_create(box);
    lv_obj_set_style_text_font(sub, UI_FONT_10, 0);
    lv_obj_set_style_text_color(sub, lv_color_white(), 0);
    lv_obj_align(sub, LV_ALIGN_CENTER, 0, 2);
    lv_label_set_text(sub, "");

    lv_obj_t *note = lv_label_create(box);
    lv_obj_set_style_text_font(note, UI_FONT_10, 0);
    lv_obj_set_style_text_color(note, lv_color_hex(0x808080), 0);
    lv_label_set_long_mode(note, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(note, DISP_HOR_RES - 24);
    lv_obj_set_style_text_align(note, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(note, LV_ALIGN_CENTER, 0, 24);
    lv_label_set_text(note,
        (kind == MP3_LIB_PROG_RESCAN)  ? "Re-reading every tag on the card." :
        (kind == MP3_LIB_PROG_RECLAIM) ? "Clearing out albums that are no longer on the card."
                                       : "Reading tags. This happens once.");

    s_lib_prog_obj  = box;
    s_lib_prog_text = sub;

    __atomic_store_n(&show_gui, true, __ATOMIC_RELEASE);
    lv_refr_now(NULL);
}

static void mp3_lib_progress_update(int done, int total)
{
    if (!s_lib_prog_text) return;
    char buf[32];
    snprintf(buf, sizeof(buf), "%d / %d", done, total);
    lv_label_set_text(s_lib_prog_text, buf);
    lv_refr_now(NULL);
}

static void mp3_lib_progress_close(void)
{
    if (!s_lib_prog_obj) return;
    lv_obj_del(s_lib_prog_obj);
    s_lib_prog_obj = s_lib_prog_text = NULL;
    // The overlay covered the list, and deleting it does not restore the cached
    // row pointers' contents -- force a full rebuild on the next draw.
    mp3_tl_cache_drop();
    mp3_view_stamp_bump();
}

// Build the Albums/Artists library. Returns true when it is ready to browse.
//
// force == false (mp3_library_ensure): the lazy path. A ready library returns
// immediately, a failed one is remembered so we never retry the alloc, and the
// cache covers every unchanged file so only new/replaced ones are read.
//
// force == true (mp3_library_rescan): the "Rescan Library" row. The cache is
// ignored, every group table is thrown away and every file's tags are read
// again -- the only way to pick up tags you edited on a file the card still
// reports as unchanged.
static bool mp3_library_build(bool force, int cur_idx, uint64_t played_frames,
                              drmp3_uint32 rate, const mp3_stream_t *stream,
                              const drmp3 *mp3)
{
    if (!force) {
        if (lib_ready())        return true;
        if (g_lib_unavailable)  return false;
    } else {
        // An explicit rescan is also the retry. A library that failed to build
        // once -- a transient card error, or a PSRAM pool that was full at the
        // time -- must not stay unavailable for the rest of the session when the
        // user is standing there asking for it again.
        g_lib_unavailable = false;
    }

    if (!lib_init()) {
        // Out of explicit PSRAM. Music carries on; Navigation offers Songs only.
        printf("[LIB] init failed -- Albums/Artists unavailable\n");
        g_lib_unavailable = true;
        return false;
    }

    // A full re-read of every tag, from either direction: the user pressed the
    // row (`force`), or the group tables have accumulated enough dead weight
    // that they need collecting (`reclaim`, design §4.5.2). Kept separate from
    // `force` because they differ in exactly one way that matters -- what the
    // progress screen is allowed to say happened.
    bool reclaim = false;
    int pending;
    if (force) {
        lib_mark_all_unresolved();       // no cache lookup: every file gets read
        pending = g_lib_pending;
    } else {
        lib_cache_load();
        if (lib_needs_compaction()) {
            // Deleted albums keep their table slot and their pooled name across
            // boots and nothing incremental can reclaim them (group ids have to
            // stay stable for the cache records). Take the phase 4 path instead
            // of the cache -- same machinery, nobody pressed anything.
            printf("[LIB] compacting: full rebuild to reclaim dead groups\n");
            reclaim = true;
            lib_mark_all_unresolved();
            pending = g_lib_pending;
        } else {
            pending = lib_resolve_from_cache();
        }
    }

    if (pending > 0) {
        const int total = pending;
        // A forced rescan ALWAYS shows the progress screen, however few files it
        // has to read: that screen is the only acknowledgement the menu row
        // gets, and an explicit action with no visible effect reads as broken.
        // The threshold exists to keep the AUTOMATIC path from flashing up an
        // overlay the user never asked for, which doesn't apply here.
        // A compaction rebuild reads every file too, so it gets the overlay for
        // the same reason a rescan does -- a minute of a frozen-looking player
        // needs an explanation -- but it says so in its own words.
        const bool show_progress = force || reclaim || (total >= MP3_LIB_PROGRESS_MIN);
        const mp3_lib_prog_kind_t prog_kind = force   ? MP3_LIB_PROG_RESCAN  :
                                              reclaim ? MP3_LIB_PROG_RECLAIM :
                                                        MP3_LIB_PROG_FIRST;

        // Hold playback for the scan.
        //
        // `paused` alone is NOT enough here. The pump's silence feed
        // (`if (paused) i2s_dma_write_silence()`) lives inside mp3_audio_pump(),
        // and this scan blocks WITHOUT ever calling it -- so nothing re-arms the
        // DMA. Each feed is one-shot (dma_channel_transfer_from_buffer_now), so
        // the channel just finishes the last buffer of real audio and stops,
        // leaving the DAC holding that final sample as DC for the whole scan.
        // Push one silence buffer explicitly so the last thing it sees is zeros.
        const bool was_paused = paused;
        paused = true;
        toggle_speakers_if_paused();
        i2s_dma_write_silence(&i2s_config);

        if (show_progress) {
            mp3_lib_progress_open(prog_kind);
            mp3_lib_progress_update(0, total);
        }
        printf("[LIB] scanning %d file(s)...\n", total);

        int done = 0;
        while (pending > 0) {
            // --- finding F: this loop owns the watchdog and the power switch ---
            watchdog_update();
            if (!gpio_read(GPIO_SW_OUT)) {
                mp3_save_shutdown(cur_idx, played_frames, rate, stream, mp3);
                release_power();
                sleep_ms(100);
                watchdog_reboot(0, 0, 0);
            }

            int before = pending;
            pending = lib_scan_step(MP3_LIB_SCAN_BATCH);
            if (pending == before) break;      // no progress: stop rather than spin
            done += (before - pending);

            if (show_progress) mp3_lib_progress_update(done, total);
        }
        printf("[LIB] scanned %d file(s)\n", done);

        lib_build_groups();
        if (done > 0) lib_cache_save();        // no LCD teardown here -- finding G

        if (show_progress) mp3_lib_progress_close();

        paused = was_paused;
        toggle_speakers_if_paused();
    } else {
        // Cache covered every track: zero file reads.
        lib_build_groups();
    }

    if (!lib_ready()) {
        printf("[LIB] build produced no groups -- Albums/Artists unavailable\n");
        g_lib_unavailable = true;
        return false;
    }
    return true;
}

// The lazy path: first Albums/Artists open, and every call after that is free.
static inline bool mp3_library_ensure(int cur_idx, uint64_t played_frames,
                                      drmp3_uint32 rate, const mp3_stream_t *stream,
                                      const drmp3 *mp3)
{
    return mp3_library_build(false, cur_idx, played_frames, rate, stream, mp3);
}

// The BOOT path: build the library from music_db.bin and nothing else — no
// per-file reads, ever (finding D).
//
// Restoring you into `Artists > Drake` needs the group tables at music start,
// but a card whose cache is missing or out of date would otherwise turn that
// into a multi-minute scan during startup, on a screen that hasn't drawn yet.
// So this is strictly all-or-nothing: if even ONE track fails to resolve from
// the cache, the whole load is discarded and the restore falls back silently to
// Songs. A full scan stays what it has always been -- something only an explicit
// user action (opening Albums/Artists, or Rescan Library) can start.
//
// Discarding a partial load rather than browsing it is the point. Keeping it
// would leave the newly added files in no album at all AND make lib_ready()
// true, so the later mp3_library_ensure() would return immediately and never
// scan them -- a library quietly missing songs for the rest of the session.
// After the discard, that same ensure() re-reads the cache and scans the few
// pending files behind the normal progress screen, which is ~30 ms of duplicated
// file read on a path the user just asked to wait on anyway.
static bool mp3_library_load_cached(void)
{
    if (lib_ready())       return true;
    if (g_lib_unavailable) return false;

    if (!lib_init()) {
        printf("[LIB] init failed -- restoring into Songs\n");
        g_lib_unavailable = true;
        return false;
    }

    if (!lib_cache_load()) {
        printf("[LIB] no cache at boot -- restoring into Songs\n");
        lib_mark_all_unresolved();     // leave the tables clean for a later scan
        return false;
    }

    int pending = lib_resolve_from_cache();
    if (pending > 0) {
        printf("[LIB] cache stale at boot (%d unresolved) -- restoring into Songs\n",
               pending);
        lib_mark_all_unresolved();
        return false;
    }

    lib_build_groups();
    if (!lib_ready()) {
        printf("[LIB] cache built no groups -- restoring into Songs\n");
        return false;
    }
    return true;
}

// Layer the saved view + playback context back on top of mp3_ctx_reset()'s
// baseline (design 4.3). Called at music start, BEFORE the resume block, because
// shuffle_load_state() validates the saved order against the live context — that
// ordering is what lets an album's shuffle survive a power cycle.
//
// Every step degrades to Songs on its own rather than failing: no v3 block, no
// cache, a stale cache, a deleted album. current_index is not known yet and is
// deliberately not needed -- the cursor is refined by mp3_ctx_sync_pos() once
// the resumed track is chosen.
// Put the view back exactly where the saved LIST screen was. Only ever called
// when a list -- not Now Playing -- was up at power-off. Returns false when the
// saved place can't be reconstructed at all, in which case the caller lands on
// Now Playing instead of guessing.
static bool mp3_restore_browse_pos(void)
{
    if (g_view.nav == MP3_NAV_SONGS) {
        // In Songs the row IS the playlist index, so this is the whole job.
        if (g_resume.view_sel_track < 0 || g_resume.view_sel_track >= g_track_count)
            return false;
        g_view.in_group = false;
        g_view.sel      = g_resume.view_sel_track;
        mp3_view_clamp();
        return true;
    }

    if (!lib_ready()) return false;

    const int gp = lib_group_pos_by_hash(mp3_nav_kind(), g_resume.view_group_hash);

    if (!g_resume.view_in_group) {
        // The group LIST, back on the row you were highlighting. A row whose
        // album has since vanished just lands at the top -- the LIST itself is
        // still the screen you were on, so there is no reason to bounce away.
        g_view.in_group = false;
        g_view.sel      = (gp >= 0) ? gp : 0;
        mp3_view_clamp();
        return true;
    }

    if (gp < 0) {
        // The album you were INSIDE is gone. Pop out to the list rather than to
        // Now Playing: you were browsing, and the browser still exists.
        g_view.in_group = false;
        g_view.sel      = 0;
        mp3_view_clamp();
        return true;
    }

    g_view.in_group = true;
    g_view.group    = (uint16_t)gp;
    // Onto the row holding the saved TRACK, not the saved row number: the
    // group's membership can have changed under us.
    g_view.sel      = 0;                                 // < Back, the fallback
    if (g_resume.view_sel_track >= 0) {
        const int n = lib_group_track_count(mp3_nav_kind(), g_view.group);
        for (int i = 0; i < n; i++) {
            if (lib_group_track(mp3_nav_kind(), g_view.group, i) ==
                g_resume.view_sel_track) {
                g_view.sel = i + 1;                      // +1 = past the Back row
                break;
            }
        }
    }
    mp3_view_clamp();
    return true;
}

// Two INDEPENDENT restores, deliberately kept apart (design 4.3):
//   g_resume_view_pos_ok  -- the browsed place was reconstructed. Always
//                            attempted; it is what the list holds.
//   g_resume_land_on_list -- a list, not Now Playing, was the screen up at
//                            power-off. It decides only which of the two is in
//                            FRONT at launch.
static bool g_resume_view_pos_ok  = false;
static bool g_resume_land_on_list = false;

static void mp3_restore_view_ctx(void)
{
    g_resume_view_pos_ok  = false;
    g_resume_land_on_list = false;

    // Load the library from music_db.bin on EVERY launch, not only when the
    // saved view/context needs it. Cache-only, so it never scans (finding D).
    // Done here because audio hasn't started yet: left to the first
    // Albums/Artists switch, the same load runs mid-playback inside
    // mp3_apply_nav_change() with nothing feeding the I2S DMA -- an audible gap
    // every session even though the cache was perfectly good. Now that switch
    // finds lib_ready() and returns at once. A stale cache is still discarded
    // here (all-or-nothing), so new files still get scanned on that first
    // switch -- that pause is the real "library changed" case.
    //
    // This also covers the persisted queue contexts: queue_nav[k] can be ALBUMS
    // while both the view and the context are SONGS, and without a loaded
    // library mp3_ctx_adopt_queued() degrades the entry to Songs when it pops.
    const uint64_t t_lib = time_us_64();
    const bool have_lib = mp3_library_load_cached();
    printf("[LIB] boot cache load: %s in %llu ms\n", have_lib ? "ready" : "not ready",
           (unsigned long long)((time_us_64() - t_lib) / 1000ULL));

    if (!g_resume_has_view) return;

    // Was a LIST on screen at power-off, or Now Playing? A v3 file has no
    // opinion, and Now Playing is what it always did. This picks the LANDING
    // SCREEN only -- the browsed place below is restored either way.
#if MP3_RESTORE_LAUNCH_SCREEN
    g_resume_land_on_list = g_resume_has_screen && !g_resume.screen_now_playing;
#else
    g_resume_land_on_list = false;      // always launch on Now Playing
#endif

    // ── the nav: a PREFERENCE, restored whichever screen was up ──
    if (have_lib &&
        (g_resume.view_nav == MP3_NAV_ALBUMS || g_resume.view_nav == MP3_NAV_ARTISTS)) {
        g_view.nav      = g_resume.view_nav;
        // The menu's Navigation row renders g_nav_pending, NOT g_view.nav -- it
        // is the staged value the row cycles, applied on menu close. Every other
        // site that moves g_view.nav syncs it (the sort fallback, the failed
        // rescan, mp3_apply_nav_change), and so must this one, or the row reads
        // "<Songs>" while you are standing in Albums and cycling it once appears
        // to do nothing.
        g_nav_pending   = g_view.nav;
        g_view.in_group = false;
        g_view.group    = 0;
        g_view.sel      = 0;
        mp3_view_stamp_bump();
    }

    // ── the position: ALWAYS, whichever screen was in front of it ──
    //
    // Not conditional on the screen, and this is the part that took three goes
    // to get right. WITHIN a session the 7 s auto-swap to Now Playing does not
    // touch g_view: browse to an album, let it swap, press DOWN, and you are
    // back where you were browsing. If a power cycle threw that away, the switch
    // would behave differently from the timer that had just fired seconds
    // earlier -- which is precisely what reads as a bug. Remembering it makes
    // powering off a no-op, which is the whole goal.
    //
    // "Take me back to what's playing" is a deliberate action (planned: hold
    // SELECT), not something the boot path should guess at.
    g_resume_view_pos_ok = mp3_restore_browse_pos();

    // ── the playback context, restored INDEPENDENTLY of the view (4.3) ──
    if (g_resume.ctx_nav == MP3_NAV_ALBUMS || g_resume.ctx_nav == MP3_NAV_ARTISTS) {
        int gp = lib_group_pos_by_hash(mp3_nav_kind_of(g_resume.ctx_nav),
                                       g_resume.ctx_group_hash);
        if (gp >= 0) {
            g_ctx.nav        = g_resume.ctx_nav;
            g_ctx.group      = (uint16_t)gp;
            g_ctx.group_hash = g_resume.ctx_group_hash;
            int n = ctx_count();
            g_ctx_pos = (g_resume.ctx_pos >= 0 && g_resume.ctx_pos < n)
                        ? g_resume.ctx_pos : 0;
        }
    }

    printf("[LIB] restored nav=%s pos=%s screen=%s ctx=%s cpos=%d\n",
           mp3_nav_name(g_view.nav),
           g_resume_view_pos_ok ? "kept" : "from-playing",
           g_resume_land_on_list ? "list" : "now-playing",
           mp3_nav_name(g_ctx.nav), g_ctx_pos);
}

// Apply a Navigation change picked in the menu. Called by the player loop AFTER
// open_mp3_menu() returns, never under the overlay.
static void mp3_apply_nav_change(bool *show_now_playing, int cur_idx,
                                 uint64_t played_frames, drmp3_uint32 rate,
                                 const mp3_stream_t *stream, const drmp3 *mp3)
{
    uint8_t want = g_nav_pending;
    const bool was_now_playing = *show_now_playing;

    if (want != MP3_NAV_SONGS &&
        !mp3_library_ensure(cur_idx, played_frames, rate, stream, mp3)) {
        want = MP3_NAV_SONGS;               // degraded: finding I
        g_nav_pending = MP3_NAV_SONGS;
    }

    // Cycling the row all the way back round to the screen you were already on
    // must not throw away where you were on it.
    if (want == g_view.nav) { *show_now_playing = false; return; }

    g_view.nav      = want;
    g_view.in_group = false;
    g_view.group    = 0;

    if (want == MP3_NAV_SONGS) {
        // Land on the playing track, which is where Songs was before we left.
        g_view.sel = (g_now_playing_index >= 0 && g_now_playing_index < g_track_count)
                   ? g_now_playing_index : 0;
    } else {
        // Land on the group the playing track belongs to, so switching to
        // Albums while a song plays opens on that song's album.
        int p = lib_group_pos_of_track(mp3_nav_kind(), g_now_playing_index);
        g_view.sel = (p >= 0) ? p : 0;
    }

    mp3_view_stamp_bump();
    mp3_view_clamp();

    // Land on the screen just picked rather than bouncing to Now Playing.
    *show_now_playing = false;

    // Who draws: coming FROM Now Playing, the caller's now-playing transition
    // block sees the false edge and redraws (with the theme swap). Already on
    // the list, that block sees no edge at all and would leave the previous
    // screen's rows sitting there -- so draw here instead.
    if (!was_now_playing) mp3_draw_view(mp3_list_obj);
}

// "Jump to Now Playing": put the track list back on the song that is playing and
// show it. Deferred out of the menu for the same reason as everything above --
// it redraws mp3_list_obj, which the overlay owns.
//
// This is the explicit way back from browsing. Nothing else resets the browse
// position any more: it survives scrolling away, the 7 s auto-swap and a power
// cycle (design 4.3), so there has to be an obvious action that says "take me
// back to my song". Two reach it: this menu row, which is the discoverable one,
// and a SELECT hold in the player loop, which is the fast one.
//
// It goes to the CONTEXT, not to the screen you were browsing: see
// mp3_view_jump_now_playing() for why that is the rule, and why it is the same
// test the Now Playing counter uses.
static void mp3_apply_jump_now_playing(bool *show_now_playing, int cur_idx)
{
    const bool was_now_playing = *show_now_playing;

    // Prefer the actual now-playing index; cur_idx is the fallback for the
    // window before it is first stamped.
    const int idx = (g_now_playing_index >= 0 && g_now_playing_index < g_track_count)
                    ? g_now_playing_index : cur_idx;
    mp3_view_jump_now_playing(idx);

    // Show the LIST, not the Now Playing screen: the point is to see where you
    // landed. (The row's own name is about the TRACK it jumps to.)
    *show_now_playing = false;
    if (!was_now_playing) mp3_draw_view(mp3_list_obj);
}

// Apply a "Rescan Library" pick, on the same deferred path as Navigation and for
// the same reason: it blocks for as long as the card takes and it owns the whole
// screen while it does.
//
// Everything downstream of the rebuild is finding I -- what happens to the
// screen you were on and the pool you were playing from when the groups
// underneath them are rebuilt from scratch.
//
// Note what this does NOT do: it re-reads the tags of the tracks already in
// g_playlist, it does not re-enumerate the card. Files added since music started
// aren't in the playlist, and picking them up means relaunching music.
static void mp3_apply_rescan(bool showing_now_playing, int cur_idx,
                             uint64_t played_frames, drmp3_uint32 rate,
                             const mp3_stream_t *stream, const drmp3 *mp3)
{
    // Remember the group being BROWSED by name, not by row: the rebuild
    // renumbers display positions, so the row we came in on can belong to a
    // different album afterwards. On the group LIST screen the SELECTION is a
    // group too, so it gets the same treatment -- otherwise a rescan silently
    // slides the cursor onto whatever sorted into that row. (The playback
    // CONTEXT already stores its own hash; mp3_ctx_revalidate re-resolves it.)
    const bool was_browsing_lib = (g_view.nav != MP3_NAV_SONGS) && lib_ready();
    const bool was_in_group     = was_browsing_lib && g_view.in_group;
    const uint32_t view_hash =
        !was_browsing_lib ? 0u
                          : lib_group_hash(mp3_nav_kind(),
                                           was_in_group ? g_view.group : g_view.sel);
    // Inside a group the selected TRACK is the identity -- a playlist index,
    // which the rescan never moves. -1 on the Back row.
    const int sel_track = g_selected_file;

    const bool ok = mp3_library_build(true, cur_idx, played_frames, rate, stream, mp3);

    if (!ok) {
        // The rebuild produced nothing browsable (every file unreadable, or the
        // PSRAM pool went away). Don't leave the view pointed at groups that no
        // longer exist -- finding I.
        g_nav_pending = MP3_NAV_SONGS;
        mp3_view_select_track_in_songs(
            (g_now_playing_index >= 0 && g_now_playing_index < g_track_count)
                ? g_now_playing_index : cur_idx);
    } else if (was_browsing_lib) {
        int p = lib_group_pos_by_hash(mp3_nav_kind(), view_hash);
        if (was_in_group) {
            if (p >= 0) {
                g_view.group = (uint16_t)p;     // same album, new row number
                // Re-read tags can reorder the album's tracks (that is what
                // editing a track number DOES), so the row alone may now name a
                // different song. Follow the track; Back stays on Back, and a
                // track retagged out of the album leaves the row to the clamp.
                if (sel_track >= 0) {
                    const int n = lib_group_track_count(mp3_nav_kind(), p);
                    for (int i = 0; i < n; i++) {
                        if (lib_group_track(mp3_nav_kind(), p, i) == sel_track) {
                            g_view.sel = i + 1;     // +1 = past the Back row
                            break;
                        }
                    }
                }
            } else {
                // The group is gone: its files were retagged into other groups,
                // or its name changed. Pop out to the group list rather than sit
                // on a screen that is now some other album's tracks (finding I).
                g_view.in_group = false;
                g_view.group    = 0;
                g_view.sel      = 0;
            }
        } else if (p >= 0) {
            g_view.sel = p;                     // cursor follows the same name
        }
        // Group list, name gone: leave the row where it is and let the clamp
        // below pull it into range. There is nothing better to point at.
    }

    // The context is an identity, so it survives -- but its group's display
    // position moves and its track list may have changed size, so both the
    // pinned position and the linear cursor have to be re-derived. Falls back to
    // Songs on the playing track if the group is gone.
    mp3_ctx_revalidate(cur_idx);

    // Shuffle ON over a GROUP: g_shuffle_order was filled from that group's
    // membership, which the rescan can have changed. Songs is untouched -- the
    // rescan reads tags, it never reorders g_playlist -- so only group contexts
    // need the rebuild, and it happens at the next track change, the existing
    // path for "the pool moved under the order".
    if (g_shuffle_enabled && !ctx_is_songs()) g_shuffle_needs_rebuild = true;

    // Every row on screen can have changed identity, and the group's track count
    // can have shrunk under the selection.
    mp3_view_stamp_bump();
    mp3_view_clamp();

    // Now Playing is unaffected by any of this and stays up; deleting the
    // progress overlay invalidates the area it covered, so LVGL repaints it.
    if (!showing_now_playing) mp3_draw_view(mp3_list_obj);
}

// ===================================================================
// Now-playing progress helpers (must precede mp3_play_single_track)
// ===================================================================
static void format_time_ms(char *buf, size_t bufsz, uint32_t ms) {
    uint32_t s = ms / 1000;
    uint32_t m = s / 60;
    s %= 60;
    snprintf(buf, bufsz, "%u:%02u", m, s);
}

static void mp3_update_progress(uint32_t current_ms, uint32_t total_ms) {
    if (!show_now_playing) return;
    if (g_now_playing_time_label) {
        char cur[8], tot[8], combined[18];
        format_time_ms(cur, sizeof(cur), current_ms);
        format_time_ms(tot, sizeof(tot), total_ms);
        snprintf(combined, sizeof(combined), "%s / %s", cur, tot);
        lv_label_set_text(g_now_playing_time_label, combined);
    }
    if (g_now_playing_bar && total_ms > 0) {
        int32_t pct = (int32_t)((uint64_t)current_ms * MP3_PROGRESS_BAR_RANGE / total_ms);
        if (pct > MP3_PROGRESS_BAR_RANGE) pct = MP3_PROGRESS_BAR_RANGE;
        lv_bar_set_value(g_now_playing_bar, pct, LV_ANIM_OFF);
    }
    // Wind the cassette tape from the same source as the progress bar. Frozen
    // on pause because playback (and thus this call) stops.
    if (total_ms > 0) mp3_np_bg_set_progress((float)current_ms / (float)total_ms);
}

// ===================================================================
// Track duration estimator (Xing/VBRI/CBR fallback)
// Sets g_total_duration_ms. Call after drmp3_init.
// ===================================================================
static void mp3_estimate_track_duration(mp3_stream_t *stream, drmp3 *mp3, DWORD file_sz) {
    g_total_duration_ms = 0;
    if (!stream || !mp3 || file_sz == 0 || mp3->sampleRate == 0) return;

    static const uint16_t br_mpeg1d[16] = {0,32,40,48,56,64,80,96,112,128,160,192,224,256,320,0};
    static const uint16_t br_mpeg2d[16] = {0, 8,16,24,32,40,48,56, 64, 80, 96,112,128,144,160,0};

    // audio_start: skip ID3v2 header if present
    uint32_t audio_start = 0;
    {
        uint8_t id3h[10];
        UINT id3_br = 0;
        FSIZE_t sp = f_tell(&stream->file);
        if (f_lseek(&stream->file, 0) == FR_OK) {
            f_read(&stream->file, id3h, sizeof(id3h), &id3_br);
            f_lseek(&stream->file, sp);
        }
        if (id3_br >= 10 && id3h[0]=='I' && id3h[1]=='D' && id3h[2]=='3') {
            uint32_t id3_size = ((uint32_t)(id3h[6] & 0x7F) << 21)
                              | ((uint32_t)(id3h[7] & 0x7F) << 14)
                              | ((uint32_t)(id3h[8] & 0x7F) <<  7)
                              |  (uint32_t)(id3h[9] & 0x7F);
            audio_start = 10 + id3_size;
            if (id3h[5] & 0x10) audio_start += 10;
        }
    }
    g_mp3_audio_start = audio_start;

    uint8_t hdr[512];
    UINT hdr_br = 0;
    {
        FSIZE_t sp = f_tell(&stream->file);
        if (f_lseek(&stream->file, audio_start) == FR_OK) {
            f_read(&stream->file, hdr, sizeof(hdr), &hdr_br);
            f_lseek(&stream->file, sp);
        }
    }

    for (uint32_t i = 0; i + 3 < hdr_br; i++) {
        if (hdr[i] != 0xFF || (hdr[i+1] & 0xE0) != 0xE0) continue;
        int mpeg_ver = (hdr[i+1] >> 3) & 3;
        int layer    = (hdr[i+1] >> 1) & 3;
        int br_idx   = (hdr[i+2] >> 4) & 0xF;
        int ch_mode  = (hdr[i+3] >> 6) & 3;
        if (layer != 1 || br_idx == 0 || br_idx == 15) continue;
        int br_kbps = (mpeg_ver == 3) ? br_mpeg1d[br_idx] : br_mpeg2d[br_idx];
        if (br_kbps <= 0) continue;

        uint32_t side_sz = (mpeg_ver == 3) ? ((ch_mode == 3) ? 17u : 32u)
                                           : ((ch_mode == 3) ?  9u : 17u);
        uint32_t xoff = i + 4 + side_sz;

        if (xoff + 11 < hdr_br) {
            bool is_xing = (hdr[xoff]=='X' && hdr[xoff+1]=='i' && hdr[xoff+2]=='n' && hdr[xoff+3]=='g') ||
                           (hdr[xoff]=='I' && hdr[xoff+1]=='n' && hdr[xoff+2]=='f' && hdr[xoff+3]=='o');
            bool is_vbri = (hdr[xoff]=='V' && hdr[xoff+1]=='B' && hdr[xoff+2]=='R' && hdr[xoff+3]=='I');
            if (is_xing && (hdr[xoff+7] & 0x01)) {
                uint32_t tf = ((uint32_t)hdr[xoff+8]  << 24) | ((uint32_t)hdr[xoff+9]  << 16)
                            | ((uint32_t)hdr[xoff+10] <<  8) |  hdr[xoff+11];
                uint32_t spf = (mpeg_ver == 3) ? 1152u : 576u;
                if (tf > 0) {
                    g_total_duration_ms = (uint32_t)((uint64_t)tf * spf * 1000u / mp3->sampleRate);
                    printf("MP3 duration (Xing %u frames): %u ms\n", tf, g_total_duration_ms);
                }
            } else if (is_vbri && xoff + 17 < hdr_br) {
                uint32_t tf = ((uint32_t)hdr[xoff+14] << 24) | ((uint32_t)hdr[xoff+15] << 16)
                            | ((uint32_t)hdr[xoff+16] <<  8) |  hdr[xoff+17];
                uint32_t spf = (mpeg_ver == 3) ? 1152u : 576u;
                if (tf > 0) {
                    g_total_duration_ms = (uint32_t)((uint64_t)tf * spf * 1000u / mp3->sampleRate);
                    printf("MP3 duration (VBRI %u frames): %u ms\n", tf, g_total_duration_ms);
                }
            }
        }

        if (g_total_duration_ms == 0) {
            uint32_t audio_bytes = (file_sz > audio_start) ? (file_sz - audio_start) : file_sz;
            g_total_duration_ms = (uint32_t)((uint64_t)audio_bytes * 8u / (uint32_t)br_kbps);
            printf("MP3 duration (CBR %d kbps): %u ms\n", br_kbps, g_total_duration_ms);
        }
        break;
    }
}

// ===================================================================
// Single-track player: returns what the playlist should do next
// ===================================================================
typedef enum {
    PLAY_RESULT_STOP = 0,
    PLAY_RESULT_NEXT,
    PLAY_RESULT_PREV,
    PLAY_RESULT_SELECTED
} play_result_t;

// ===================================================================
// AUDIO PUMP  --  the MP3 app's audio service, callable from a modal UI
// ===================================================================
// This is the BT ring refill + I2S DMA feed/rotate + decode section that used
// to live inline in mp3_play_single_track()'s main loop, lifted out VERBATIM so
// a blocking UI loop (the MP3 menu overlay) can keep the player fed instead of
// having to pause the track for as long as it is up. Nothing about the audio
// path changed in the move: same order, same guards, same statics.
//
// The state it mutates still lives as ordinary locals of mp3_play_single_track;
// the context below holds POINTERS to them, so the other ~1500 lines of that
// function (seek, save/shutdown, time display, controls) are untouched and keep
// reading and writing the exact same variables they always did.
//
// Callers must honour the return value the way the inline code's control flow
// did -- MP3_PUMP_YIELD was a `continue`, MP3_PUMP_END was a `goto END_PLAYBACK`
// with ->result already set.
typedef enum {
    MP3_PUMP_OK = 0,   // nothing special: carry on to controls / UI
    MP3_PUMP_YIELD,    // was `continue`: skip UI this pass, let decode catch up
    MP3_PUMP_END       // was `goto END_PLAYBACK`: track over, ->result is set
} mp3_pump_result_t;

typedef struct {
    // ---- fixed for the whole track (never reassigned inside the loop) ----
    mp3_stream_t *stream;
    drwav        *wav;
    drflac       *flac;
    m4a_t        *m4a;
    drmp3        *mp3;
    bool          is_wav;
    bool          is_flac;
    bool          is_m4a;
    uint32_t      track_sample_rate;
    uint8_t       channels;
    drflac_seekpoint *flac_seekcache;

    // ---- live loop state: pointers to mp3_play_single_track()'s locals ----
    i2s_sample_t **buf_play;
    i2s_sample_t **buf_decoding;
    bool          *fill_ready;
    uint64_t      *played_frames;
    uint32_t      *replayed_chunk_count;
    uint32_t      *flac_seekcache_count;
    bool          *next_track_requested;
    play_result_t *result;

#if ENABLE_ESP && USE_I2S_32BIT
    uint32_t *bt_send_off;
    uint32_t *bt_next_ask_us;
    uint16_t *bt_free_est;
    bool     *bt_free_known;
    uint8_t  *bt_bad_state;
    uint32_t *bt_rs_phase;
    uint32_t *bt_play_frames;
    uint32_t *bt_decoded_frames;
#endif
} mp3_audio_ctx_t;

// Was `static uint64_t last_i2s` inside the playback loop -- same single
// instance, same zero-init, same persistence across tracks; it just has to be
// reachable from both the pump and the UI-budget guard that reads it.
static uint64_t g_mp3_last_i2s = 0;

// Set for as long as a track is open (see mp3_play_single_track); NULL means
// nothing is playing and the pump must not be called.
static mp3_audio_ctx_t *g_mp3_audio_ctx = NULL;

static mp3_pump_result_t mp3_audio_pump(mp3_audio_ctx_t *ctx) {
    // Aliases, so the body below is a byte-for-byte copy of what used to be
    // inline. The read-only ones are real locals (the compiler keeps them in
    // registers exactly as before); the mutable ones are macros onto the
    // caller's variables so every write lands where it always did.
    mp3_stream_t *const stream            = ctx->stream;
    drwav        *const wav               = ctx->wav;
    drflac       *const flac              = ctx->flac;
    m4a_t        *const m4a               = ctx->m4a;
    drmp3        *const mp3               = ctx->mp3;
    const bool          is_wav            = ctx->is_wav;
    const bool          is_flac           = ctx->is_flac;
    const bool          is_m4a            = ctx->is_m4a;
    const uint32_t      track_sample_rate = ctx->track_sample_rate;
    const uint8_t       channels          = ctx->channels;
    drflac_seekpoint *const flac_seekcache = ctx->flac_seekcache;
    (void)stream; (void)wav; (void)flac; (void)m4a; (void)mp3;
    (void)track_sample_rate; (void)channels; (void)flac_seekcache;

    #define last_i2s              g_mp3_last_i2s
    #define buf_play              (*ctx->buf_play)
    #define buf_decoding          (*ctx->buf_decoding)
    #define fill_ready            (*ctx->fill_ready)
    #define played_frames         (*ctx->played_frames)
    #define replayed_chunk_count  (*ctx->replayed_chunk_count)
    #define flac_seekcache_count  (*ctx->flac_seekcache_count)
    #define next_track_requested  (*ctx->next_track_requested)
    #define result                (*ctx->result)
#if ENABLE_ESP && USE_I2S_32BIT
    #define bt_send_off           (*ctx->bt_send_off)
    #define bt_next_ask_us        (*ctx->bt_next_ask_us)
    #define bt_free_est           (*ctx->bt_free_est)
    #define bt_free_known         (*ctx->bt_free_known)
    #define bt_bad_state          (*ctx->bt_bad_state)
    #define bt_rs_phase           (*ctx->bt_rs_phase)
    #define bt_play_frames        (*ctx->bt_play_frames)
    #define bt_decoded_frames     (*ctx->bt_decoded_frames)
#endif

    // Same dispatch the playback loop uses; redefined here because that one is
    // declared further down the file, inside mp3_play_single_track.
#if USE_I2S_32BIT
#define DECODE_FRAMES(dst) mp3_pcm_mono_to_stereo((dst), \
    (is_wav  ? (uint64_t)wav_read_pcm_frames_s32(wav,    PCM_FRAME_COUNT, (int32_t *)(dst)) \
     : is_flac ? (uint64_t)drflac_read_pcm_frames_s32(flac, PCM_FRAME_COUNT, (drflac_int32 *)(dst)) \
     : is_m4a  ? (uint64_t)m4a_read_pcm_frames_s32(m4a,  PCM_FRAME_COUNT, (int32_t *)(dst)) \
               : (uint64_t)mp3_read_pcm_frames_s32(mp3,  PCM_FRAME_COUNT, (int32_t *)(dst))), \
    DECODE_SRC_CHANNELS)
#else
#define DECODE_FRAMES(dst) mp3_pcm_mono_to_stereo((dst), \
    (is_wav  ? (uint64_t)drwav_read_pcm_frames_s16(wav,   PCM_FRAME_COUNT, (dst)) \
     : is_flac ? (uint64_t)drflac_read_pcm_frames_s16(flac, PCM_FRAME_COUNT, (drflac_int16 *)(dst)) \
     : is_m4a  ? (uint64_t)m4a_read_pcm_frames_s16(m4a,  PCM_FRAME_COUNT, (int16_t *)(dst)) \
               : (uint64_t)drmp3_read_pcm_frames_s16(mp3,  PCM_FRAME_COUNT, (dst))), \
    DECODE_SRC_CHANNELS)
#endif
// The file's native channel count (1 or 2), read off whichever decoder is open.
// Not `channels`: that is the BUFFER layout, which is stereo after the upmix.
#define DECODE_SRC_CHANNELS \
    (is_wav ? (uint32_t)wav->channels : is_flac ? (uint32_t)flac->channels \
     : is_m4a ? (uint32_t)m4a->channels : (uint32_t)mp3->channels)

    // ---- BEGIN verbatim body (was mp3_play_single_track's loop) ----
#if ENABLE_ESP
            // Event-driven (ESP doorbell): on a connect edge take audio over to BT
            // (DAC off); while streaming, a doorbell is the ESP asking for a ring
            // refill -> it just sets g_bt_refill_wanted (no UART). Serviced by
            // esp_event_poll() in the controls block. See [[project_bt_audio_plan]].
            //
            // On the DAC path this must respect the I2S deadline, exactly like the
            // controls pass further down. Off BT, the doorbell also steps the
            // auto-connect sweep and post-sleep reconnect (bt_link_service /
            // bt_auto_service), and those make BLOCKING UART round trips: status
            // polls, connect, the sweep-end disconnect -- 300-500ms timeouts each.
            // The I2S DMA has no queued second buffer (the next one can only start
            // once the current one ends, ~90us of FIFO slack), so any of those
            // that straddles the end of a buffer is a gap in the music of the same
            // length -- heard as lag on every device a boot sweep tried. So: only
            // in the same safe window the controls pass gets, and with every
            // round trip clamped to land MP3_BT_SERVICE_MARGIN_US short of the
            // hand-off. An ESP that answers late just reads as a missed poll,
            // which the wake/sweep state machine already retries.
            // Paused (silence) and streaming (the DMA is idle) need neither.
            if (g_bt_streaming || paused) {
                bt_music_doorbell();
            } else {
                uint32_t rate       = track_sample_rate ? track_sample_rate : 44100u;
                uint64_t period_us  = (uint64_t)PCM_FRAME_COUNT * 1000000ULL / rate;
                uint64_t elapsed_us = time_us_64() - last_i2s;
                if (period_us > MP3_UI_RESERVE_US &&
                    elapsed_us <= period_us - MP3_UI_RESERVE_US) {
                    esp_link_cap_begin_us((uint32_t)(period_us - elapsed_us
                                                     - MP3_BT_SERVICE_MARGIN_US));
                    bt_music_doorbell();
                    esp_link_cap_end();
                }
            }
#endif
#if ENABLE_ESP && USE_I2S_32BIT
            // Demand refill: when the ESP asked (doorbell) and we're streaming,
            // send ONE chunk (proven blocking path, ~6.6 ms) of the current buffer
            // to the ESP ring, reading ring-free + BT state back off MISO to pace
            // the top-up (no timer) and to catch a disconnect. Self-limits: sends
            // until MISO shows the ring topped up (free <= TARGET) then clears the
            // flag; the next doorbell re-arms it. Gaps to silence while paused.
            // Refill paced ONLY by the ESP's ring level -- no RP-side timer. The
            // ESP's A2DP media task is the metronome (it drains the ring at true
            // real time off its own clock, exactly as the I2S DREQ did for the
            // DAC); we just keep the ring fed and let the free-space it reports on
            // MISO push back, the same shape as i2s_dma_write_direct_non_blocking()
            // returning false when the DMA is busy. See esp_link_spi.h.
            if (g_bt_streaming && !paused) {
                // Doorbell = "worth looking now" hint ONLY. Never required: its
                // toggle-edge is lossy, and everything below re-derives its own
                // schedule from measured free space.
                if (g_bt_refill_wanted) {
                    g_bt_refill_wanted = false;
                    bt_next_ask_us     = time_us_32();
                }
                // Normally ONE chunk per pass, so each blocking burst is ~3.3ms and
                // the UI stays smooth. But that caps delivery at chunk*passes/sec,
                // and a UI-bound loop (LVGL redraw + SD reads while scrolling the
                // track list) drops to ~28 passes/sec = ~28k frames/s against the
                // 44.1k we owe -- the ring drains to empty and the ESP pads silence.
                // So when the ring is behind, audio wins: keep sending inside this
                // pass until it's comfortable again.
                for (uint32_t chunk = 0; chunk < ESP_SPI_AUDIO_MAX_CHUNKS_PER_PASS; ++chunk) {
                    uint32_t rem = (bt_send_off < bt_play_frames)
                                 ? (bt_play_frames - bt_send_off) : 0;
                    if (!rem) break;                       // buffer done; rotate below
                    if ((int32_t)(time_us_32() - bt_next_ask_us) < 0) break;  // no room yet

                    uint32_t nf = rem > ESP_SPI_AUDIO_CHUNK_FRAMES
                                ? ESP_SPI_AUDIO_CHUNK_FRAMES : rem;
                    // Never offer more than the ring said it can hold: the ESP
                    // DROPS the tail it can't fit and reports nothing, so anything
                    // past `free` is silently lost audio. nf==0 still clocks a tiny
                    // header-only peek, which refreshes free/state for us.
                    if (bt_free_known && nf > bt_free_est) nf = bt_free_est;

                    uint16_t bt_free = 0xFFFFu; uint8_t bt_st = 0xFFu;
                    size_t sent = esp_link_spi_audio_send_chunk_s32(
                        (const int32_t *)buf_play + (size_t)bt_send_off * channels,
                        nf, channels, g_bt_gain_q8, &bt_free, &bt_st);
                    bt_send_off += sent;      // ONLY what actually went out

                    if (bt_free != 0xFFFFu) {
                        // Reported level lags one transaction, so discount what we
                        // just added to approximate the level right now.
                        uint32_t f = (bt_free > sent) ? (bt_free - (uint32_t)sent) : 0;
                        bt_free_est   = (uint16_t)f;
                        bt_free_known = true;
                        if (f >= ESP_SPI_AUDIO_CHUNK_FRAMES) {
                            bt_next_ask_us = time_us_32();     // room now: keep going
                        } else {
                            // Not enough room for a full chunk, so don't spend an
                            // SPI transaction until it has drained enough. Derived
                            // from the measured level and re-derived on EVERY
                            // transaction, so error cannot accumulate: this predicts
                            // when to next READ the ring, it does not generate audio
                            // timing (that's what made the old metronome drift).
                            uint32_t need = ESP_SPI_AUDIO_CHUNK_FRAMES - f;
                            uint32_t rate = track_sample_rate ? track_sample_rate : 44100;
                            bt_next_ask_us = time_us_32()
                                           + (uint32_t)((uint64_t)need * 1000000ull / rate);
                        }
                    } else {
                        bt_next_ask_us = time_us_32() + 2000;  // no status; retry soon
                    }

                    // Disconnect: one glitched or stale status byte must not tear
                    // down the whole BT path, so require two consecutive readings.
                    if (bt_st != 0xFFu && bt_st != ESP_LINK_BT_STREAMING) {
                        if (++bt_bad_state >= 2) {
                            bt_stream_dropped();   // audio back to the speaker
                            bt_on_stream_lost();   // ...and decide the radio's fate
                        }
                    } else if (bt_st != 0xFFu) {
                        bt_bad_state = 0;
                    }
#if MP3_BT_REFILL_DEBUG
                    {
                        static uint32_t d_last = 0, d_sent = 0, d_txn = 0;
                        static int32_t  d_peak = 0;
                        d_sent += (uint32_t)sent; d_txn++;
                        // Peak |sample| of what we just shipped, taken from the
                        // SOURCE (pre-gain) so it separates "the buffer is silent"
                        // from "the gain zeroed it" from "the data was fine and the
                        // problem is downstream on the ESP/BT side".
                        {
                            const int32_t *sp = (const int32_t *)buf_play
                                              + (size_t)(bt_send_off - sent) * channels;
                            for (size_t i = 0; i < (size_t)sent * channels; ++i) {
                                int32_t v = sp[i] >> 16;
                                if (v < 0) v = -v;
                                if (v > d_peak) d_peak = v;
                            }
                        }
                        uint32_t d_now = time_us_32();
                        if (d_now - d_last > 1000000u) {
                            // Healthy == f/s tracking the sample rate, gain near 256,
                            // peak in the thousands (int16 full scale is 32767).
                            printf("[bt] %lu f/s over %lu txn, free=%u st=%u off=%lu "
                                   "gain=%u peak=%ld mono=%d\n",
                                   (unsigned long)d_sent, (unsigned long)d_txn,
                                   (unsigned)bt_free, (unsigned)bt_st,
                                   (unsigned long)bt_send_off,
                                   (unsigned)g_bt_gain_q8, (long)d_peak,
                                   (int)g_mono_audio);
                            d_last = d_now; d_sent = 0; d_txn = 0; d_peak = 0;
                        }
                    }
#endif
                    // Keep burst-filling until the ring is back up to the RESUME
                    // watermark (not merely out of the urgent band) so one episode
                    // fully recovers; then hand the loop back to the UI and return
                    // to one chunk per pass.
                    if (!bt_free_known || bt_free_est <=
                        (ESP_SPI_AUDIO_RING_FRAMES - ESP_SPI_AUDIO_RESUME_FRAMES))
                        break;
                }
            }
#endif

            uint64_t i2s_now = time_us_64();

            bool rotate_audio_buffers = false;
            bool replay_previous_chunk = false;
            bool dma_accepted;

#if ENABLE_ESP && USE_I2S_32BIT
            if (g_bt_streaming) {
                // BT owns the audio: DAC off, I2S DMA idle, NO timer. The ESP's
                // refill doorbell paces everything; sending happens in the demand
                // refill block at the loop top. Here we only "consume" -- rotate to
                // the next decoded buffer once the current one has been fully
                // streamed to the ESP (bt_send_off) AND the next is decoded. The
                // shared swap block below then resets bt_send_off. Demand-driven
                // decode => no drift. See [[project_bt_audio_plan]].
                dma_accepted = (!paused && bt_send_off >= bt_play_frames && fill_ready);
                if (dma_accepted) {
                    rotate_audio_buffers = true;
                }
            } else
#endif
            {
                if (paused) {
                    dma_accepted = i2s_dma_write_silence_non_blocking(&i2s_config);
                } else {
                    const i2s_sample_t *dma_src;
                    if (fill_ready) {
                        dma_src = buf_decoding;
                        rotate_audio_buffers = true;
                    } else {
                        // Decoder fell behind: replay last known-good audio.
                        dma_src = buf_play;
                        replay_previous_chunk = true;
                    }
#if USE_I2S_32BIT
                    dma_accepted = i2s_dma_write_direct_non_blocking(&i2s_config, dma_src); // zero-copy from PSRAM
#else
                    dma_accepted = i2s_dma_write_non_blocking(&i2s_config, dma_src);
#endif
                }
            }

            if (dma_accepted) {
                if (rotate_audio_buffers) {
                    // DMA accepted buf_decoding; swap so old buf_play becomes new decode target.
                    i2s_sample_t *old = buf_play;
                    buf_play     = buf_decoding;
                    buf_decoding = old;

                    fill_ready = false;  // decode again on next loop
#if ENABLE_ESP && USE_I2S_32BIT
                    bt_send_off    = 0;  // new buffer -> stream it from the start
                    bt_play_frames = bt_decoded_frames;   // ride along with the swap
#endif
                }
                last_i2s = i2s_now;

                if (replay_previous_chunk) {
                    replayed_chunk_count++;
                    // Skip UI work this iteration so the next decode catches up.
                    return MP3_PUMP_YIELD;
                }
            }

            // Decode into buf_decoding only when we actually need another chunk.
            if (!fill_ready && !paused) {
#if MP3_IO_PROFILE
                g_prof_io_us = 0; g_prof_io_bytes = 0; g_prof_io_count = 0;
#endif
                uint64_t decode_start = time_us_64();
                uint64_t frames = DECODE_FRAMES(buf_decoding);
                uint64_t decode_us = time_us_64() - decode_start;
                // Track max decode time per format for diagnostics (one slot each,
                // so an MP3's peak can't hide the next WAV's).
                static uint64_t max_decode_us[4] = { 0 };
                const int fmt_i = is_flac ? 0 : is_wav ? 1 : is_m4a ? 2 : 3;
                if (decode_us > max_decode_us[fmt_i]) {
                    max_decode_us[fmt_i] = decode_us;
                    const char *fmt = is_flac ? "FLAC" : is_wav ? "WAV" : is_m4a ? "M4A" : "MP3";
                    printf("  [%s max decode: %llu us (budget: 70ms)]\n", fmt, decode_us);
                }
#if MP3_IO_PROFILE
                // Windowed decode/IO split. decode_us INCLUDES g_prof_io_us (the
                // reads happen inside DECODE_FRAMES), so cpu = decode - io.
                {
                    static uint32_t w_n, w_reads;
                    static uint32_t w_dec_sum, w_dec_max, w_io_sum, w_io_max, w_bytes;
                    static uint32_t w_dec_min = 0xFFFFFFFFu, w_cpu_max;
                    uint32_t d  = (uint32_t)decode_us;
                    uint32_t io = g_prof_io_us;
                    uint32_t cpu = (d > io) ? (d - io) : 0;
                    w_n++; w_reads += g_prof_io_count; w_bytes += g_prof_io_bytes;
                    w_dec_sum += d; w_io_sum += io;
                    if (d   > w_dec_max) w_dec_max = d;
                    if (d   < w_dec_min) w_dec_min = d;
                    if (io  > w_io_max)  w_io_max  = io;
                    if (cpu > w_cpu_max) w_cpu_max = cpu;
                    if (w_n >= MP3_IO_PROFILE_WINDOW) {
                        const char *fmt = is_flac ? "FLAC" : is_wav ? "WAV" : is_m4a ? "M4A" : "MP3";
                        printf("[PROF %s] n=%lu dec avg/min/max=%lu/%lu/%lu us | io avg/max=%lu/%lu us"
                               " | cpu max=%lu us | reads=%lu (%lu B)\n",
                               fmt, (unsigned long)w_n,
                               (unsigned long)(w_dec_sum / w_n), (unsigned long)w_dec_min,
                               (unsigned long)w_dec_max,
                               (unsigned long)(w_io_sum / w_n), (unsigned long)w_io_max,
                               (unsigned long)w_cpu_max,
                               (unsigned long)w_reads, (unsigned long)w_bytes);
                        w_n = w_reads = w_dec_sum = w_dec_max = w_io_sum = w_io_max = 0;
                        w_bytes = w_cpu_max = 0; w_dec_min = 0xFFFFFFFFu;
                    }
                }
#endif

                if (frames > 0) {
                    played_frames += frames;
                    mp3_zero_pcm_tail(buf_decoding, frames, PCM_FRAME_COUNT, channels);
#if ENABLE_ESP && USE_I2S_32BIT
                    // Resample this buffer down to 44.1k for the BT tee (the ESP's
                    // A2DP source is fixed at 44100 -- see the helper). AFTER the
                    // played_frames accounting above, which must stay in the
                    // track's own rate so the time display / seek stay correct.
                    // Only the BT tee consumes a resampled buffer: while streaming
                    // the DAC is powered down and the I2S path is skipped entirely.
                    bt_decoded_frames = (g_bt_streaming && track_sample_rate > 44100u)
                        ? mp3_resample_to_44100_inplace(buf_decoding, PCM_FRAME_COUNT,
                              track_sample_rate, channels, &bt_rs_phase)
                        : PCM_FRAME_COUNT;
#endif

                    // Record a seekpoint every ~10 seconds for FLAC files without a seektable.
                    // f_tell is up to FLAC_READ_AHEAD_BYTES ahead of the actual decode position;
                    // we subtract that to ensure the stored offset is before the true frame boundary
                    // so the binary search can always find the frame by scanning forward.
                    if (is_flac && flac_seekcache && flac_seekcache_count < FLAC_SEEK_CACHE_ENTRIES) {
                        drflac_uint64 next_sp = flac_seekcache[flac_seekcache_count - 1].firstPCMFrame
                                                + FLAC_SEEK_INTERVAL_FRAMES;
                        if (played_frames >= next_sp) {
                            uint64_t fp = (uint64_t)flac_ra_tell(&stream->file);
                            drflac_uint64 off = (fp > flac->firstFLACFramePosInBytes + FLAC_READ_AHEAD_BYTES)
                                                ? (drflac_uint64)(fp - flac->firstFLACFramePosInBytes - FLAC_READ_AHEAD_BYTES)
                                                : 0;
                            flac_seekcache[flac_seekcache_count].firstPCMFrame  = played_frames;
                            flac_seekcache[flac_seekcache_count].flacFrameOffset = off;
                            flac_seekcache[flac_seekcache_count].pcmFrameCount  =
                                flac->maxBlockSizeInPCMFrames ? flac->maxBlockSizeInPCMFrames : 4096;
                            flac_seekcache_count++;
                            flac->seekpointCount = flac_seekcache_count;
                        }
                    }
                }

                // With direct blocking SD reads, a 0-frame decode means true EOF
                // for every format (no transient ring-empty underrun anymore).
                bool at_eof = (frames == 0);

                if (frames == 0) {
                    if (at_eof) {
                        // Handle repeat logic
                        if (g_repeat_mode == REPEAT_OFF) {
                            printf("EOF reached (no repeat) -> next track\n");
                            next_track_requested = true;
                            result = PLAY_RESULT_NEXT;
                            return MP3_PUMP_END;
                        }

                        // Restart same track
                        printf("EOF reached -> restarting track (repeat)\n");
                        if (is_wav) {
                            drwav_seek_to_pcm_frame(wav, 0);
                        } else if (is_flac) {
                            drflac_seek_to_pcm_frame(flac, 0);
                        } else if (is_m4a) {
                            m4a_seek_to_pcm_frame(m4a, 0);
                        } else {
                            // Skip the ID3v2 tag like the initial open so drmp3_init
                            // starts on audio frames (and doesn't re-read the whole
                            // tag, artwork included, through the shared allocator).
                            mp3_skip_id3v2(&stream->file, stream);
                            stream->eof = false;
                            drmp3_uninit(mp3);
                            memset(mp3, 0, sizeof(drmp3));
                            if (!drmp3_init(mp3, mp3_fatfs_read,
                                            NULL, NULL, drmp3_on_meta, stream, &s_drmp3_alloc)) {
                                printf("E drmp3_init after repeat\n");
                                result = PLAY_RESULT_NEXT;
                                return MP3_PUMP_END;
                            }
                        }

                        // REPEAT_ONE: do only one extra loop, then OFF
                        if (g_repeat_mode == REPEAT_ONE) {
                            g_repeat_mode = REPEAT_OFF;
                            update_mp3_bottom_bar_shuffle_repeat(mp3_hint_right_obj, g_repeat_mode, g_shuffle_enabled, paused);
                            printf("Repeat ONE complete -> Repeat OFF\n");
                        }

                        fill_ready = false;
                        // Reset seek correction: time restarts from 0
                        g_time_display_base_frames = played_frames;
                        g_time_display_offset_ms   = 0;
                        return MP3_PUMP_YIELD;
                    }
                    // Not EOF but no frames – try again next cycle
                } else {
                    fill_ready = true;
                }
            }
    // ---- END verbatim body ----

#undef DECODE_FRAMES
#undef DECODE_SRC_CHANNELS
#undef last_i2s
#undef buf_play
#undef buf_decoding
#undef fill_ready
#undef played_frames
#undef replayed_chunk_count
#undef flac_seekcache_count
#undef next_track_requested
#undef result
#if ENABLE_ESP && USE_I2S_32BIT
#undef bt_send_off
#undef bt_next_ask_us
#undef bt_free_est
#undef bt_free_known
#undef bt_bad_state
#undef bt_rs_phase
#undef bt_play_frames
#undef bt_decoded_frames
#endif
    return MP3_PUMP_OK;
}

// ===================================================================
// Modal-UI audio service  (used by the MP3 menu overlay)
// ===================================================================
// A blocking UI loop can call these to keep the player fed instead of having to
// pause the track for as long as it is up. Both are no-ops / permissive when
// nothing is playing, so they are safe to call from screens that the in-game
// menu also uses.

// Set by the pump-driven UI when the track ENDED while a modal screen was up:
// the screen closes itself and mp3_play_single_track advances the playlist
// (the pump has already set `result` / `next_track_requested`).
static bool g_mp3_ui_track_ended = false;

// One audio pass. Handle the return exactly like the playback loop does:
// MP3_PUMP_YIELD -> skip this pass's UI work, MP3_PUMP_END -> close the screen.
static inline mp3_pump_result_t mp3_ui_audio_service(void) {
    if (!g_mp3_audio_ctx) return MP3_PUMP_OK;
    return mp3_audio_pump(g_mp3_audio_ctx);
}

// Never leave a modal screen visually frozen. The wired guard below is a hard
// deadline, and a slow codec can legitimately hold it shut pass after pass:
// FLAC's worst case is ~112 ms of a ~139 ms buffer, which leaves no ungated
// window at all. That is fine for the playback loop and useless for a menu you
// are trying to read, so a pass is forced through if none has happened in this
// long. It costs at worst one replayed chunk, which the pump already handles.
#ifndef MP3_MENU_UI_MAX_GAP_US
#define MP3_MENU_UI_MAX_GAP_US (250 * 1000)
#endif

// True while the UI may spend time on LVGL without threatening the next refill.
// Deliberately a SEPARATE copy of the playback loop's controls guard rather than
// a shared helper: the two never run at the same time, and keeping them apart
// means adding the menu could not perturb the guard the audio loop depends on.
//
// Pass `ui_work_pending` = "there is something to draw". The escape hatch above
// only spends audio budget when that is true, so a menu sitting idle under a
// heavy codec costs the decoder nothing at all.
static inline bool mp3_ui_budget_ok(bool ui_work_pending) {
    const mp3_audio_ctx_t *c = g_mp3_audio_ctx;
    if (!c) return true;                    // nothing playing: no deadline to protect

    static uint64_t last_ui_us  = 0;
    uint32_t        max_gap_us  = MP3_MENU_UI_MAX_GAP_US;
    bool            gated       = false;

#if ENABLE_ESP && USE_I2S_32BIT
    if (g_bt_streaming) {
        // Over BT the deadline isn't a time, it's how much audio the ESP still
        // has in hand. Latched with hysteresis, same watermarks as the loop:
        // engage below URGENT, release only once fill is back to RESUME.
        static bool ui_gated = false;
        max_gap_us = ESP_SPI_AUDIO_GATE_MAX_UI_GAP_US;   // the loop's tuned value
        if (*c->bt_free_known) {
            uint32_t fill = (*c->bt_free_est < ESP_SPI_AUDIO_RING_FRAMES)
                          ? (ESP_SPI_AUDIO_RING_FRAMES - *c->bt_free_est) : 0;
            if (!ui_gated) {
                if (fill < ESP_SPI_AUDIO_URGENT_FRAMES) ui_gated = true;
            } else if (fill >= ESP_SPI_AUDIO_RESUME_FRAMES) {
                ui_gated = false;
            }
            gated = ui_gated;
        } else {
            ui_gated = false;
        }
    } else
#endif
    {
        // Wired: protect the I2S refill deadline. Identical window to the one
        // the playback loop gives its own controls pass. (The rate guard keeps
        // the subtraction from wrapping on a buffer period shorter than the
        // reserve, which -- like the loop's unsigned wrap -- means "never gate".)
        uint32_t rate = c->track_sample_rate ? c->track_sample_rate : 44100u;
        uint64_t period_us = (uint64_t)PCM_FRAME_COUNT * 1000000ULL / rate;
        if (period_us > MP3_UI_RESERVE_US)
            gated = (time_us_64() - g_mp3_last_i2s) > (period_us - MP3_UI_RESERVE_US);
    }

    uint64_t now = time_us_64();
    if (gated && ui_work_pending && (now - last_ui_us) > max_gap_us)
        gated = false;                       // escape hatch: don't freeze the screen
    if (!gated) last_ui_us = now;
    return !gated;
}


// ===================================================================
// Everything the player loop owes the screen once the MP3 menu overlay comes
// down. Several things open that menu -- a SELECT tap, the twist-flick gesture,
// and SELECT+START when MP3_SELECT_OPENS_MENU is 0 -- and they all owe the
// identical aftermath, so it lives here once instead of at every site.
//
// Call it immediately after MP3_RESYNC_BUTTONS_AFTER_MENU(): that macro writes
// the loop's btn_* locals, so it has to stay inline at the call site, and it
// must run FIRST on every return from the menu, before any early exit.
//
// Returns true when the track ran out with the menu open. The pump has already
// set result / next_track_requested by then, so the caller leaves exactly the
// way the inline EOF path did: goto END_PLAYBACK.
// ===================================================================
static bool mp3_menu_apply_aftermath(int cur_idx, uint64_t played_frames,
                                     drmp3_uint32 rate,
                                     const mp3_stream_t *stream, const drmp3 *mp3,
                                     uint64_t *last_interaction_us,
                                     uint64_t *last_nav_us)
{
    if (g_mp3_ui_track_ended) {
        g_mp3_ui_track_ended = false;
        return true;
    }
#ifdef MP3_BG_RUNTIME_SELECT
    // A Background change made in the menu must re-skin the now-playing screen
    // the overlay just uncovered.
    if (g_np_bg_pref_dirty) {
        g_np_bg_pref_dirty = false;
        g_np_bg_resolved_index = -1;   // re-resolve with the edited pref
        if (show_now_playing) draw_now_playing(mp3_list_obj);
    }
#endif
    // A "Clear Queue" from the menu must refresh the track list the overlay just
    // uncovered (drop the stale markers). Only when the list is the visible
    // view -- Now Playing has none.
    if (g_queue_dirty) {
        g_queue_dirty = false;
        if (!show_now_playing)
            mp3_draw_view(mp3_list_obj);
    }
    // Rescan Library, deferred here for the same reasons as Navigation below --
    // and BEFORE it, so that rescanning and switching screen in one menu visit
    // lands on the freshly built groups rather than the old ones.
    if (g_rescan_dirty) {
        g_rescan_dirty = false;
        mp3_apply_rescan(show_now_playing, cur_idx, played_frames, rate, stream, mp3);
    }
    // A Navigation pick in the menu. Deferred to here because it can run a
    // blocking library scan and always redraws mp3_list_obj -- neither is safe
    // under the overlay.
    if (g_nav_dirty) {
        g_nav_dirty = false;
        mp3_apply_nav_change(&show_now_playing, cur_idx, played_frames, rate, stream, mp3);
    }
    // AFTER Navigation on purpose: change screen and jump in one menu visit and
    // the jump lands in the new nav's group, not the old one's.
    if (g_jump_np_dirty) {
        g_jump_np_dirty = false;
        mp3_apply_jump_now_playing(&show_now_playing, cur_idx);
    }
    update_mp3_bottom_bar_shuffle_repeat(mp3_hint_right_obj,
                                         g_repeat_mode,
                                         g_shuffle_enabled,
                                         paused);
    // Menu time counts as activity, stamped FRESH rather than from the loop's
    // now_us: the menu is no longer a few-second visit now that music plays
    // under it, and a pre-menu timestamp would let a long stay trip the dim
    // timer -- and the 20-minute idle check-in -- the instant it closed.
    *last_interaction_us = time_us_64();
    // Same reasoning for the now-playing auto-swap: its 7 s runs off
    // last_nav_us, which was last stamped before the menu opened. Leaving it
    // stale meant the screen you just picked (a new Navigation view, say)
    // flashed up and was immediately replaced by Now Playing. Menu time isn't
    // idle time.
    *last_nav_us = *last_interaction_us;
    return false;
}
// Non-blocking MP3 playback for a single file
static play_result_t mp3_play_single_track(const char *filepath,
                                           uint32_t resume_position_ms,
                                           int current_track_index) {

#if MP3_UI_PASS_PROFILE
    // Discard any pass left open when the previous track's loop exited. Without
    // this the first loop-top of THIS track closes that stale pass and bills it
    // the whole track transition (~250-310 ms of file open + seek + metadata),
    // which is real cost but is NOT a UI pass -- it wrecks the window stats.
    g_ui_pass_start = 0;
    g_ui_lvgl_us = g_ui_spin_us = g_ui_ctrl_us = 0;
#endif
    // s_mp3_state / s_pcmA / s_pcmB / PCM_BUF_MAX are now FILE-scope (declared
    // above s_drmp3_pdata) so mp3_reserve_big_buffers() can claim them at app
    // entry, before UI allocation fragments the heap. The on-demand allocations
    // further down still stand as a fallback if the reservation was skipped.


    uint64_t played_frames = 0;
    g_total_duration_ms = 0;
    g_mp3_audio_start   = 0;
    g_time_display_base_frames = 0;
    g_time_display_offset_ms   = 0;

    FRESULT fr;
    play_result_t result = PLAY_RESULT_STOP;
    bool is_wav  = has_wav_extension(filepath);
    bool is_flac = has_flac_extension(filepath);
    bool is_m4a  = has_m4a_extension(filepath);
    bool is_mp3  = !is_wav && !is_flac && !is_m4a;

    // The 64KB drmp3 read buffer (s_drmp3_pdata) and the ~32KB decoder state
    // (s_mp3_state) are used ONLY by the MP3 decoder. Release both for
    // WAV/FLAC/M4A tracks so they reclaim that ~96KB — freed here, up front
    // (before their decoders allocate) so there's no transient double-allocation
    // peak. ALAC is the reason this matters: it has under 30KB of headroom, so
    // holding MP3-only state through an ALAC track would sink it. An MP3 track
    // re-creates both below / via the drmp3 alloc callback, dropping back into
    // the coalesced hole these leave. Always SRAM (hot, random-access).
    if (!is_mp3) mp3_release_mp3_only_buffers();

    mp3_stream_t *stream = (mp3_stream_t *)calloc(1, sizeof(mp3_stream_t));
    if (!stream) {
        printf("mp3_stream_t malloc fail\n");
        return PLAY_RESULT_NEXT;
    }

    fr = f_open(&stream->file, filepath, FA_READ);
    if (fr != FR_OK) {
        printf("Open fail %d for '%s'\n", fr, filepath);
        result = PLAY_RESULT_NEXT;
        goto CLEANUP_STREAM_ONLY;
    }

    DWORD file_size = f_size(&stream->file);

    // ---- WAV decoder ----
    drwav  *wav  = NULL;
    // ---- FLAC decoder + dynamic seek cache ----
    drflac          *flac            = NULL;
    drflac_seekpoint *flac_seekcache = NULL;
    uint32_t         flac_seekcache_count = 0;
    // ---- ALAC (.m4a) demuxer + decoder ----
    m4a_t  *m4a  = NULL;
    // ---- MP3 decoder ----
    drmp3  *mp3  = NULL;

    uint32_t track_sample_rate = 0;
    uint8_t  track_channels    = 0;

    if (is_wav) {
        printf("Streaming WAV file (%lu bytes)...\n", (unsigned long)file_size);

        wav = (drwav *)calloc(1, sizeof(drwav));
        if (!wav) { result = PLAY_RESULT_NEXT; goto CLEANUP_FILE; }

        if (!drwav_init(wav, wav_fatfs_read, wav_fatfs_seek, wav_fatfs_tell, &stream->file, NULL)) {
            printf("E drwav_init failed for '%s'\n", filepath);
            free(wav); wav = NULL;
            result = PLAY_RESULT_NEXT;
            goto CLEANUP_FILE;
        }

        track_sample_rate = wav->sampleRate;
        track_channels    = (uint8_t)wav->channels;

        // Populate tags from filename (WAV rarely carries metadata)
        if (mp3_tags_ensure_alloc()) {
            memset(g_mp3_tags, 0, sizeof(*g_mp3_tags));
            const char *base = basename_from_path(filepath);
            size_t blen = strlen(base);
            // Strip ".wav" extension for display
            size_t copy_len = (blen > 4) ? (blen - 4) : blen;
            if (copy_len >= sizeof(g_mp3_tags->title)) copy_len = sizeof(g_mp3_tags->title) - 1;
            memcpy(g_mp3_tags->title, base, copy_len);
            g_mp3_tags->title[copy_len] = '\0';
        }

        wav_estimate_track_duration(wav);

        // Resume: seek to the saved position_ms (exact; the byte ratio counts
        // header chunks -- LIST/id3/JUNK -- as audio, like the FLAC/M4A overshoot).
        // The ratio stays as the fallback for resume files without position_ms.
        if (g_byte_offset > 0 && track_sample_rate > 0 && g_total_duration_ms > 0) {
            uint64_t target_frame = (resume_position_ms > 0)
                ? ((uint64_t)resume_position_ms * track_sample_rate / 1000u)
                : ((uint64_t)wav->totalPCMFrameCount * g_byte_offset / file_size);
            if (target_frame >= wav->totalPCMFrameCount && wav->totalPCMFrameCount > 0)
                target_frame = wav->totalPCMFrameCount - 1;
            if (drwav_seek_to_pcm_frame(wav, target_frame)) {
                played_frames = target_frame;
                g_time_display_base_frames = played_frames;
                g_time_display_offset_ms   = (int64_t)(target_frame * 1000 / track_sample_rate);
            }
        }

    } else if (is_flac) {
        printf("Streaming FLAC file (%lu bytes)...\n", (unsigned long)file_size);

        // Alloc + clear tags before open so flac_meta_callback can write into them
        if (mp3_tags_ensure_alloc()) {
            memset(g_mp3_tags, 0, sizeof(*g_mp3_tags));
        }

        flac_ra_attach(&stream->file);
        flac = drflac_open_with_metadata(flac_ra_read, flac_ra_seek, flac_ra_tell_cb,
                                         flac_meta_callback, &stream->file,
#if DRFLAC_PERSISTENT_SRAM
                                         &s_drflac_alloc
#else
                                         NULL  // use default malloc/realloc/free
#endif
                                         );
        if (!flac) {
            printf("E drflac_open failed for '%s'\n", filepath);
            flac_ra_detach();
            result = PLAY_RESULT_NEXT;
            goto CLEANUP_FILE;
        }
        // After open, so it sits above the persistent dr_flac state. NULL just
        // leaves the direct reads.
        s_flac_ra_buf = (uint8_t *)malloc(FLAC_RA_BYTES);

        track_sample_rate = flac->sampleRate;
        track_channels    = (uint8_t)flac->channels;

        // Log FLAC properties to diagnose decode performance
        printf("FLAC: %u Hz, %u ch, %u-bit, maxBlockSize=%u frames, bitDepth=%u\n",
               flac->sampleRate, flac->channels,
               (flac->bitsPerSample ? flac->bitsPerSample : 16),
               flac->maxBlockSizeInPCMFrames,
               (flac->bitsPerSample ? flac->bitsPerSample : 16));

        // Fallback: use filename if vorbis TITLE tag was absent
        if (g_mp3_tags && g_mp3_tags->title[0] == '\0') {
            const char *base = basename_from_path(filepath);
            size_t blen = strlen(base);
            size_t copy_len = (blen > 5) ? (blen - 5) : blen;
            if (copy_len >= sizeof(g_mp3_tags->title)) copy_len = sizeof(g_mp3_tags->title) - 1;
            memcpy(g_mp3_tags->title, base, copy_len);
            g_mp3_tags->title[copy_len] = '\0';
        }

        flac_estimate_track_duration(flac);

        // Build a dynamic seek cache for files without an embedded seektable.
        // dr_flac's pSeekpoints/seekpointCount are NOT separately freed by drflac_close
        // (they live inside the pFlac allocation when present, or NULL). We can safely inject
        // our own buffer and restore NULL before close.
        if (flac->pSeekpoints == NULL || flac->seekpointCount == 0) {
            flac_seekcache = (drflac_seekpoint *)calloc(FLAC_SEEK_CACHE_ENTRIES, sizeof(drflac_seekpoint));
            if (flac_seekcache) {
                // Anchor at frame 0 = start of audio data
                flac_seekcache[0].firstPCMFrame  = 0;
                flac_seekcache[0].flacFrameOffset = 0;
                flac_seekcache[0].pcmFrameCount   = flac->maxBlockSizeInPCMFrames ? flac->maxBlockSizeInPCMFrames : 4096;
                flac_seekcache_count = 1;
                flac->pSeekpoints   = flac_seekcache;
                flac->seekpointCount = flac_seekcache_count;
                printf("FLAC: no seektable, building dynamic seek cache\n");
            }
        }

        // Resume: seek to the saved position.
        if (g_byte_offset > 0 && track_sample_rate > 0 && g_total_duration_ms > 0 && flac->totalPCMFrameCount > 0) {
            uint64_t target_frame = (uint64_t)flac->totalPCMFrameCount * g_byte_offset / file_size;
            uint64_t reached;

            bool have_real_seektable = (flac_seekcache == NULL &&
                                        flac->pSeekpoints != NULL &&
                                        flac->seekpointCount > 0);
            if (have_real_seektable) {
                // Seek by the saved position_ms, not the byte ratio: same overshoot
                // as M4A -- metadata (tags, cover art) counts as audio in
                // byte/file_size, so the ratio lands (header/file_size) of the
                // remaining track too far forward. played_frames is an absolute
                // PCM counter, so position_ms is exact. The no-seektable path below
                // resyncs at the real byte offset and reads the frame number from
                // the frame header, so it has no ratio error.
                if (resume_position_ms > 0) {
                    target_frame = (uint64_t)resume_position_ms * track_sample_rate / 1000u;
                    if (target_frame >= flac->totalPCMFrameCount)
                        target_frame = flac->totalPCMFrameCount - 1;
                }
                printf("FLAC resume: seeking to frame %llu (%u ms) via seektable\n",
                       (unsigned long long)target_frame,
                       (unsigned)(target_frame * 1000 / track_sample_rate));
                // Embedded seektable: dr_flac's own seek is bounded by the seekpoint
                // interval -- but only once its byte offsets are right (see the ID3
                // base fix in dr_flac.h), and a sparse table still means decoding a
                // whole gap, so keep the dog fed across it.
                g_flac_seek_active = true;
                reached = drflac_seek_to_pcm_frame(flac, target_frame) ? flac->currentPCMFrame : 0;
                g_flac_seek_active = false;
            } else {
                // No seektable: seed a seekpoint AT the saved byte offset so the
                // seek starts right at the resume point instead of scanning /
                // decoding from frame 0 (see flac_resume_seek).
                printf("FLAC resume: seeking to ~frame %llu via saved byte offset %lu...\n",
                       (unsigned long long)target_frame, (unsigned long)g_byte_offset);
                reached = flac_resume_seek(flac, g_byte_offset, (uint64_t)file_size,
                                           flac_seekcache, &flac_seekcache_count);
                printf("FLAC resume: landed at frame %llu\n", (unsigned long long)reached);
            }

            if (reached > 0) {
                played_frames = reached;
                g_time_display_base_frames = played_frames;
                g_time_display_offset_ms   = (int64_t)(reached * 1000 / track_sample_rate);
            }
        }

    } else if (is_m4a) {
        printf("Streaming M4A file (%lu bytes)...\n", (unsigned long)file_size);

        m4a = (m4a_t *)calloc(1, sizeof(m4a_t));
        if (!m4a) { result = PLAY_RESULT_NEXT; goto CLEANUP_FILE; }

        // Parses the MP4 boxes + brings up the ALAC or AAC-LC decoder. Returns
        // false for unsupported codecs (e.g. HE-AAC-only) or malformed files so
        // we skip the track gracefully.
        if (!m4a_open(m4a, &stream->file)) {
            printf("E m4a_open failed (unsupported codec or bad file) for '%s'\n", filepath);
            free(m4a); m4a = NULL;
            result = PLAY_RESULT_NEXT;
            goto CLEANUP_FILE;
        }

        // Remember the codec so the Now Playing background can pick the right
        // art (lossless ALAC -> CD, lossy AAC -> cassette).
        g_m4a_is_aac = (m4a->codec == M4A_CODEC_AAC);
        const char *codec_name = g_m4a_is_aac ? "AAC" : "ALAC";

        track_sample_rate = m4a->sample_rate;
        track_channels    = (uint8_t)m4a->channels;

        printf("%s: %u Hz, %u ch, %u-bit, %u frames/packet, %u packets\n",
               codec_name, m4a->sample_rate, m4a->channels, m4a->bit_depth,
               m4a->frames_per_packet, m4a->sample_count);

        // Copy parsed ilst tags; fall back to filename if no title tag.
        if (mp3_tags_ensure_alloc()) {
            memset(g_mp3_tags, 0, sizeof(*g_mp3_tags));
            if (m4a->title[0])  memcpy(g_mp3_tags->title,  m4a->title,  sizeof(g_mp3_tags->title)  - 1);
            if (m4a->artist[0]) memcpy(g_mp3_tags->artist, m4a->artist, sizeof(g_mp3_tags->artist) - 1);
            if (m4a->album[0])  memcpy(g_mp3_tags->album,  m4a->album,  sizeof(g_mp3_tags->album)  - 1);
            if (g_mp3_tags->title[0] == '\0') {
                const char *base = basename_from_path(filepath);
                size_t blen = strlen(base);
                // Strip the extension (".m4a" = 4, ".alac" = 5) for display.
                size_t ext = has_m4a_extension(base) && blen > 4 &&
                             base[blen-5]=='.' ? 5 : 4;
                size_t copy_len = (blen > ext) ? (blen - ext) : blen;
                if (copy_len >= sizeof(g_mp3_tags->title)) copy_len = sizeof(g_mp3_tags->title) - 1;
                memcpy(g_mp3_tags->title, base, copy_len);
                g_mp3_tags->title[copy_len] = '\0';
            }
        }

        // Duration from the stts frame total.
        g_total_duration_ms = 0;
        if (m4a->sample_rate && m4a->total_frames)
            g_total_duration_ms = (uint32_t)(m4a->total_frames * 1000 / m4a->sample_rate);
        printf("%s duration: %u ms (%llu frames @ %u Hz)\n", codec_name,
               g_total_duration_ms, (unsigned long long)m4a->total_frames, m4a->sample_rate);

        // Resume: seek to the saved position.
        //
        // M4A must NOT use the byte-offset ratio the other formats use. An MP4
        // file is header + mdat, and the header (moov/ilst, cover art) is not
        // audio, so frame = total_frames * byte / file_size overshoots by
        // (header/file_size) * (frames remaining) -- a fixed-percentage jump
        // FORWARD that compounds on every relaunch (tens of seconds per launch
        // on an art-heavy file). played_frames is an absolute PCM frame counter
        // for M4A, so the saved position_ms is exact: use it and let
        // m4a_seek_to_pcm_frame() land on the packet via the sample tables.
        // The byte ratio stays only as the fallback for pre-existing resume
        // files written before position_ms was plumbed through.
        if (g_byte_offset > 0 && track_sample_rate > 0 && g_total_duration_ms > 0 && m4a->total_frames > 0) {
            uint64_t target_frame = (resume_position_ms > 0)
                ? ((uint64_t)resume_position_ms * track_sample_rate / 1000u)
                : (m4a->total_frames * g_byte_offset / file_size);
            if (target_frame >= m4a->total_frames)
                target_frame = m4a->total_frames - 1;
            printf("%s resume: seeking to frame %llu (%u ms)\n", codec_name,
                   (unsigned long long)target_frame,
                   (unsigned)(target_frame * 1000 / track_sample_rate));
            if (m4a_seek_to_pcm_frame(m4a, target_frame)) {
                played_frames = target_frame;
                g_time_display_base_frames = played_frames;
                g_time_display_offset_ms   = (int64_t)(target_frame * 1000 / track_sample_rate);
            }
        }

    } else {
        printf("Streaming MP3 file (%lu bytes)...\n", (unsigned long)file_size);

        // Container sniff: some files carry a .mp3 extension but are actually MP4/AAC
        // (e.g. "....ftypdash" / m4a) or Ogg. dr_mp3 has no demuxer and will scan
        // megabytes of binary hunting for a frame sync, eventually hitting a false
        // sync that corrupts the decode loop and hangs/crashes the device. Detect the
        // common container magics up front and skip the track gracefully.
        {
            uint8_t hdr12[12]; UINT hdr_br = 0;
            if (f_read(&stream->file, hdr12, sizeof(hdr12), &hdr_br) == FR_OK && hdr_br >= 12) {
                bool is_mp4 = (hdr12[4]=='f' && hdr12[5]=='t' && hdr12[6]=='y' && hdr12[7]=='p');
                bool is_ogg = (hdr12[0]=='O' && hdr12[1]=='g' && hdr12[2]=='g' && hdr12[3]=='S');
                if (is_mp4 || is_ogg) {
                    printf("E not an MP3: %s container (skipping)\n", is_mp4 ? "MP4/AAC" : "Ogg");
                    result = PLAY_RESULT_NEXT;
                    goto CLEANUP_FILE;
                }
            }
            f_lseek(&stream->file, 0);
        }

        // Seek from power down state; otherwise skip past ID3 tag for fast init
        if (g_byte_offset > 0) {
            // Resume decodes from mid-file, so the decoder never sees the ID3v2
            // frame and drmp3_on_meta never fires — parse the tags here first
            // (from offset 0) so Now Playing isn't stuck on "Unknown". The seek
            // mp3_skip_id3v2() leaves behind is immediately overridden by
            // mp3_resume_open(), so it doesn't disturb the resume position.
            mp3_skip_id3v2(&stream->file, stream);
            if (!mp3_resume_open(stream, g_byte_offset)) {
                f_lseek(&stream->file, 0);
                stream->eof = false;
            }
        } else {
            mp3_skip_id3v2(&stream->file, stream); // parses tags + seeks past ID3
        }

        // Allocate drmp3 state once; reuse on subsequent tracks to keep it in SRAM.
        if (!s_mp3_state) {
            s_mp3_state = (drmp3 *)malloc(sizeof(drmp3));
            if (!s_mp3_state) { result = PLAY_RESULT_NEXT; goto CLEANUP_FILE; }
        }
        mp3 = s_mp3_state;
        memset(mp3, 0, sizeof(drmp3));

        if (!drmp3_init(mp3,
                        mp3_fatfs_read,
                        NULL,
                        NULL,
                        drmp3_on_meta,
                        stream,
                        &s_drmp3_alloc)) {
            printf("E drmp3_init failed\n");
            result = PLAY_RESULT_NEXT;
            goto CLEANUP_FILE;
        }

        track_sample_rate = mp3->sampleRate;
        track_channels    = (uint8_t)mp3->channels;

        if (mp3_tags_ensure_alloc()) {
            *g_mp3_tags = stream->tags;
        }

        mp3_estimate_track_duration(stream, mp3, file_size);

        // Seed display time from byte offset on resume
        if (g_byte_offset > 0 && g_total_duration_ms > 0 && file_size > 0) {
            uint32_t audio_start = 0;
            {
                uint8_t id3h[10]; UINT id3_br = 0;
                FSIZE_t sp = f_tell(&stream->file);
                if (f_lseek(&stream->file, 0) == FR_OK) {
                    f_read(&stream->file, id3h, sizeof(id3h), &id3_br);
                    f_lseek(&stream->file, sp);
                }
                if (id3_br >= 10 && id3h[0]=='I' && id3h[1]=='D' && id3h[2]=='3') {
                    uint32_t id3_size = ((uint32_t)(id3h[6]&0x7F)<<21)|((uint32_t)(id3h[7]&0x7F)<<14)
                                      | ((uint32_t)(id3h[8]&0x7F)<< 7)| (uint32_t)(id3h[9]&0x7F);
                    audio_start = 10 + id3_size;
                    if (id3h[5] & 0x10) audio_start += 10;
                }
            }
            if (file_size > audio_start) {
                // mp3_resume_open() decodes from byte_offset - SEEKBACK (it rewinds
                // to resync the decoder), so that earlier byte is where audio truly
                // resumes. Seed the display clock from the same byte, otherwise the
                // shown time runs ahead by the seekback duration for the rest of the
                // track (bar/"2:00 / 2:00" complete while seconds of audio remain).
                const uint32_t decode_start = (g_byte_offset > MP3_RESUME_SEEKBACK_BYTES)
                                            ? (g_byte_offset - MP3_RESUME_SEEKBACK_BYTES) : 0;
                uint32_t audio_bytes     = file_size - audio_start;
                uint32_t offset_in_audio = (decode_start > audio_start) ? (decode_start - audio_start) : 0;
                uint32_t resume_ms = (uint32_t)((uint64_t)offset_in_audio * g_total_duration_ms / audio_bytes);
                g_time_display_base_frames = played_frames;
                g_time_display_offset_ms   = (int64_t)resume_ms;
            }
        }
    }

    // The PCM buffers hold PCM_FRAME_COUNT STEREO frames and the decode writes the
    // native layout straight into them, so a 3+ channel file would overrun the
    // buffer during the decode itself. Mono is fine (upmixed after each decode).
    if (track_channels == 0 || track_channels > 2) {
        printf("E %u-channel audio unsupported, skipping\n", (unsigned)track_channels);
        result = PLAY_RESULT_NEXT;
        goto CLEANUP_MP3;
    }

    if (show_now_playing) {
        draw_now_playing(mp3_list_obj);
    }

    printf("%s: %u Hz, %u ch\n", is_wav ? "WAV" : is_flac ? "FLAC" : is_m4a ? "M4A" : "MP3", track_sample_rate, track_channels);
#if ALLOW_48KHz_PERFECT_PITCH
    // Switch sys clock for optimal integer I2S divider: 300MHz for 48kHz, 340MHz for everything else.
    // No-ops if already at the right clock. Handles DAC mute + I2S re-divide internally
    // (it never stops the PIO SM, so I2S frame alignment survives the switch).
    switch_to_48khz_clock(track_sample_rate == 48000, track_sample_rate, is_muted);
#endif
    i2s_set_sample_freq(&i2s_config, track_sample_rate, false);
#if I2S_PRINT_CLOCK_ON_PLAY
    i2s_debug_print_clocks(&i2s_config); // achieved Fs + sys clock per song (settings.h toggle)
#endif
#if ENABLE_EQ
    apply_eq_preset(g_eq_preset);
#endif

    // Buffer layout, not the file's: DECODE_FRAMES upmixes mono, so every buffer
    // past the decode (zero tail, BT tee, BT resampler, I2S) is interleaved stereo.
    uint8_t channels = 2;
    // Persistent decode buffers — allocated once at max (stereo) size, reused across tracks.
    // Under 32-bit audio the I2S DMA reads these buffers DIRECTLY (i2s_dma_write_direct*),
    // so their placement matters: SRAM means the DMA never touches the QMI, which removes
    // the read-master contention that starves the scanline DMA -> white scanlines. So
    // prefer SRAM (the reclaimed dma_buf makes room), and fall back to PSRAM only if this
    // codec's decoder leaves too little SRAM for 2x48KB. The direct feed works identically
    // from either pool; PSRAM just reintroduces the (priority-mitigated) subtle glitch.
    // Buffers persist for the whole music session and are cleared by the reboot that exits
    // the app (apps never return — main.c), so there's no alloc churn or fragmentation, and
    // this SRAM is never held into the game app.
#if USE_I2S_32BIT
    // PCM_FORCE_PSRAM=0 (default): plain malloc(), NOT PCM_ALLOC/psram_malloc.
    // The wrapped allocator (sfe_pico_alloc) serves from SRAM first and only
    // spills to the main PSRAM pool if SRAM can't satisfy the request, so a plain
    // malloc already gives us "SRAM if it fits, PSRAM otherwise" — no explicit
    // fallback needed. Since these persistent buffers are allocated on the FIRST
    // track (SRAM at its emptiest), 96KB comfortably fits SRAM in practice. The
    // I2S DMA then reads SRAM -> no QMI contention -> no white-line glitch. We
    // report the landing pool by address so a silent PSRAM spill is visible.
    // PCM_FORCE_PSRAM=1: force PSRAM (frees ~96KB SRAM, glitch returns).
    bool pcm_first_alloc = (!s_pcmA || !s_pcmB);
    if (pcm_first_alloc) {
        // Decisive fragmentation datapoint: the largest contiguous SRAM hole at
        // the moment Music allocates its big buffers. If this is < the request
        // (pData 64 KB, PCM buf 48 KB) the alloc spills to slow PSRAM -> long
        // decode -> BT crumple. pData already allocated (drmp3_init) by now, so
        // this reflects what's left after it.
#if PRINT_MEM_STATS
        printf("[MEM] at MP3 alloc: largest SRAM hole = %u KB (SRAM free %u KB)\n",
               (unsigned)(sfe_mem_sram_max_free_size() / 1024),
               (unsigned)((sfe_mem_sram_size() - sfe_mem_sram_used()) / 1024));
#endif
    }
#if PCM_FORCE_PSRAM
    if (!s_pcmA) s_pcmA = (i2s_sample_t *)psram_malloc(PCM_BUF_MAX * sizeof(i2s_sample_t));
    if (!s_pcmB) s_pcmB = (i2s_sample_t *)psram_malloc(PCM_BUF_MAX * sizeof(i2s_sample_t));
#else
    if (!s_pcmA) s_pcmA = (i2s_sample_t *)malloc(PCM_BUF_MAX * sizeof(i2s_sample_t));
    if (!s_pcmB) s_pcmB = (i2s_sample_t *)malloc(PCM_BUF_MAX * sizeof(i2s_sample_t));
#endif
    if (pcm_first_alloc && s_pcmA && s_pcmB) {
        // RP2350 SRAM heap is 0x20xxxxxx; PSRAM (QMI XIP) is 0x11xxxxxx.
        // Report the two buffers SEPARATELY. The old single OR'd verdict printed
        // "PSRAM" whenever EITHER buffer spilled, which hid the case that
        // actually happens: pData(64KB) + pcmA(48KB) fit and pcmB(48KB) doesn't,
        // so playback alternates SRAM and PSRAM every buffer. That split is the
        // worst outcome (half the decodes pay the QMI cost, and the I2S DMA is
        // back on the QMI bus every other period) and it looked identical to
        // "both in PSRAM" in the log.
#define PCM_POOL(p) ((((uintptr_t)(p)) & 0xFF000000u) == 0x20000000u ? "SRAM" : "PSRAM")
        printf("[MP3] PCM double-buffer: pcmA=%p (%s) pcmB=%p (%s)\n",
               (void *)s_pcmA, PCM_POOL(s_pcmA), (void *)s_pcmB, PCM_POOL(s_pcmB));
        if (PCM_POOL(s_pcmA) != PCM_POOL(s_pcmB))
            printf("W [MP3] PCM buffers SPLIT across pools -- decode cost will alternate\n");
#undef PCM_POOL
    }
#else
    if (!s_pcmA) s_pcmA = (i2s_sample_t *)PCM_ALLOC(PCM_BUF_MAX * sizeof(i2s_sample_t));
    if (!s_pcmB) s_pcmB = (i2s_sample_t *)PCM_ALLOC(PCM_BUF_MAX * sizeof(i2s_sample_t));
#endif
    // Pre-allocate drmp3 pData buffer to guarantee SRAM placement — MP3 only.
    // WAV/FLAC/M4A freed it above and never touch it.
    if (is_mp3 && !s_drmp3_pdata) {
        s_drmp3_pdata = (uint8_t *)malloc(DRMP3_PDATA_INIT_SIZE);
        s_drmp3_pdata_cap = s_drmp3_pdata ? DRMP3_PDATA_INIT_SIZE : 0;
    }

    // Zero decode buffers so new track starts silent (no stale audio).
    if (s_pcmA) memset(s_pcmA, 0, PCM_BUF_MAX * sizeof(i2s_sample_t));
    if (s_pcmB) memset(s_pcmB, 0, PCM_BUF_MAX * sizeof(i2s_sample_t));

    i2s_sample_t *pcmA = s_pcmA;
    i2s_sample_t *pcmB = s_pcmB;

    if (!pcmA || !pcmB) {
        printf("pcm malloc fail\n");
        result = PLAY_RESULT_NEXT;
        goto CLEANUP_MP3;
    }

    i2s_sample_t *buf_play     = pcmA;
    i2s_sample_t *buf_decoding = pcmB;

#if USE_I2S_32BIT
#define DECODE_FRAMES(dst) mp3_pcm_mono_to_stereo((dst), \
    (is_wav  ? (uint64_t)wav_read_pcm_frames_s32(wav,    PCM_FRAME_COUNT, (int32_t *)(dst)) \
     : is_flac ? (uint64_t)drflac_read_pcm_frames_s32(flac, PCM_FRAME_COUNT, (drflac_int32 *)(dst)) \
     : is_m4a  ? (uint64_t)m4a_read_pcm_frames_s32(m4a,  PCM_FRAME_COUNT, (int32_t *)(dst)) \
               : (uint64_t)mp3_read_pcm_frames_s32(mp3,  PCM_FRAME_COUNT, (int32_t *)(dst))), \
    DECODE_SRC_CHANNELS)
#else
#define DECODE_FRAMES(dst) mp3_pcm_mono_to_stereo((dst), \
    (is_wav  ? (uint64_t)drwav_read_pcm_frames_s16(wav,   PCM_FRAME_COUNT, (dst)) \
     : is_flac ? (uint64_t)drflac_read_pcm_frames_s16(flac, PCM_FRAME_COUNT, (drflac_int16 *)(dst)) \
     : is_m4a  ? (uint64_t)m4a_read_pcm_frames_s16(m4a,  PCM_FRAME_COUNT, (int16_t *)(dst)) \
               : (uint64_t)drmp3_read_pcm_frames_s16(mp3,  PCM_FRAME_COUNT, (dst))), \
    DECODE_SRC_CHANNELS)
#endif
// The file's native channel count (1 or 2), read off whichever decoder is open.
// Not `channels`: that is the BUFFER layout, which is stereo after the upmix.
#define DECODE_SRC_CHANNELS \
    (is_wav ? (uint32_t)wav->channels : is_flac ? (uint32_t)flac->channels \
     : is_m4a ? (uint32_t)m4a->channels : (uint32_t)mp3->channels)

    printf("Starting %s stream...\n", is_wav ? "WAV" : is_flac ? "FLAC" : is_m4a ? "M4A" : "MP3");
    if (is_flac && flac)
        printf("\tflac state:%p (SRAM<0x20082000 PSRAM=0x11xxxxxx)\n", (void *)flac);
    if (!is_wav && !is_flac && !is_m4a)
        printf("\tpData:%p pcmA:%p pcmB:%p (SRAM<0x20082000 PSRAM=0x11xxxxxx)\n",
               (void *)s_drmp3_pdata, (void *)s_pcmA, (void *)s_pcmB);
#if MP3_IO_PROFILE
    // With the decoder open: what's left for a bigger FLAC/M4A read buffer.
    printf("[PROF MEM] decoder open: SRAM free %u KB, largest hole %u KB\n",
           (unsigned)((sfe_mem_sram_size() - sfe_mem_sram_used()) / 1024),
           (unsigned)(sfe_mem_sram_max_free_size() / 1024));
#endif

    uint64_t frames_play = DECODE_FRAMES(buf_play);
    if (frames_play > 0) played_frames += frames_play;
    mp3_zero_pcm_tail(buf_play, frames_play, PCM_FRAME_COUNT, channels);
    // Last chance to get routing/volume right before audio actually starts: the
    // playback loop's read_volume() lives behind the controls gate, so it runs
    // only AFTER this first buffer is already on its way out. Everything in here
    // is self-paced (100ms poll gates), so on the per-track path this is a couple
    // of I2C reads at worst and a no-op when nothing moved.
    read_volume();
    if (paused) i2s_dma_write_silence(&i2s_config);
#if USE_I2S_32BIT
    else        i2s_dma_write_direct(&i2s_config, buf_play); // zero-copy: DMA reads PSRAM buf directly
#else
    else        i2s_dma_write(&i2s_config, buf_play);
#endif

    uint64_t frames_decoding = DECODE_FRAMES(buf_decoding);
    if (frames_decoding > 0) played_frames += frames_decoding;
    mp3_zero_pcm_tail(buf_decoding, frames_decoding, PCM_FRAME_COUNT, channels);

    bool fill_ready = (frames_decoding > 0);
    uint32_t replayed_chunk_count = 0;
#if ENABLE_ESP && USE_I2S_32BIT
    // Frames of the current buf_play already streamed to the ESP BT ring (demand
    // refill). Reset to 0 on every buffer rotate; when it reaches PCM_FRAME_COUNT
    // the buffer is fully sent and the loop rotates to the next decoded one.
    uint32_t bt_send_off = 0;
    // Earliest time another SPI transaction is worth spending (CS is an IOX pin, so
    // probing costs an I2C write each way). Re-derived from measured ring level on
    // every transaction, so it can't drift -- see the refill block below.
    uint32_t bt_next_ask_us = time_us_32();
    uint16_t bt_free_est    = 0;      // last ring free-space the ESP reported
    bool     bt_free_known  = false;  // ...whether we've had a valid reading yet
    uint8_t  bt_bad_state   = 0;      // consecutive non-STREAMING status reads
    // Latched "audio beats UI" state (hysteresis; see the controls guard below).
    bool     bt_ui_gated    = false;
    // Frames the BT tee may stream out of buf_play / buf_decoding. Equal to
    // PCM_FRAME_COUNT unless the buffer was resampled down to 44.1k, which yields
    // fewer -- so these ride along with the buffers through the rotate below and
    // the tee must use bt_play_frames, NOT PCM_FRAME_COUNT.
    uint32_t bt_rs_phase       = 0;   // fractional read position, carried across buffers
    uint32_t bt_play_frames    = PCM_FRAME_COUNT;
    uint32_t bt_decoded_frames = PCM_FRAME_COUNT;
    if (g_bt_streaming && track_sample_rate > 44100u) {
        bt_play_frames    = mp3_resample_to_44100_inplace(buf_play, PCM_FRAME_COUNT,
                                track_sample_rate, channels, &bt_rs_phase);
        bt_decoded_frames = mp3_resample_to_44100_inplace(buf_decoding, PCM_FRAME_COUNT,
                                track_sample_rate, channels, &bt_rs_phase);
    }
#endif

    bool next_track_requested = false;
    bool prev_track_requested = false;

    bool prev_btn_a       = false;
    bool prev_btn_b       = false;
    bool prev_btn_select  = false;
    bool prev_btn_up      = false;
    bool prev_btn_down    = false;
    bool prev_btn_left    = false;
    bool prev_btn_right   = false;
    bool prev_btn_start   = false;

    // START+SELECT unlock latch: swallow the combo until both buttons have
    // been released for a debounce window. IOX reads run undebounced while
    // nINT is asserted, so switch bounce can re-fire the combo edge right
    // after unlocking and pop the menu open.
    bool     unlock_hold       = false;
    uint64_t unlock_release_us = 0;

    // A button: tap vs hold. Two hold tiers while browsing the list:
    //   ~450ms  -> toggle the selected track in the play-next queue
    //   ~1500ms -> keep holding to clear the whole queue
    // Both latches start LATCHED, not clear. The tiers below are level-driven
    // (`btn_a && !a_hold_fired && now_us - a_press_us >= threshold`) rather than
    // nested under a prev_btn_a guard the way UP/DOWN and LEFT/RIGHT are, so a
    // fresh track that inherits a stale-true btn_a would see `now_us - 0` -- the
    // whole uptime -- clear BOTH the 450 ms and 1500 ms thresholds on its very
    // first controls pass and silently wipe the play-next queue. Reachable with
    // no menu at all: hold A to queue a track and let that track end while still
    // holding. Starting latched means nothing fires until the press edge above
    // clears them, which is the only place a real press is observed.
    uint64_t a_press_us    = 0;
    bool     a_hold_fired  = true;   // tier-1 (queue toggle) armed only by a press edge
    bool     a_clear_fired = true;   // tier-2 (clear queue) armed only by a press edge
    bool     a_press_wake  = false;  // this press only woke the screen
    // Hold-release latch: set when a hold tier fires, released only after A
    // has been up continuously for A_HOLD_RELEASE_DEBOUNCE_MS. IOX reads run
    // undebounced while nINT is asserted, so letting go of a queue hold can
    // bounce release->press->release -- and that fresh press edge re-armed
    // a_hold_fired, so the bounce's release played the track just queued.
    bool     a_hold_latch      = false;
    uint64_t a_hold_release_us = 0;

#if MP3_SELECT_OPENS_MENU
    // SELECT button: tap (menu) vs hold (jump to the playing track), split the
    // same way A's two tiers are -- the HOLD fires the moment it crosses the
    // threshold, so you feel it land and let go, and only the TAP waits for the
    // release edge (there is nothing else it could be until you let go).
    //
    // This is only safe because SELECT is no longer a combo modifier: with the
    // SELECT+X hotkeys compiled out, a held SELECT means the jump and nothing
    // else. The one thing that can still steal it is SELECT+START (unlock), and
    // select_was_combo -- set below by START and by any other button held with
    // SELECT -- vetoes the jump for exactly that case.
    //
    // select_press_us == 0 means "no press edge recorded", which is what makes
    // the stale-static trap harmless: a track that ends with SELECT down starts
    // the next one with btn_select true against a fresh prev_btn_select, and
    // without this the level-driven test below would measure `now_us - 0` -- the
    // whole uptime -- and fire a jump nobody asked for on the first controls
    // pass. select_hold_fired starts LATCHED for the same reason, exactly like
    // a_hold_fired: only a real press edge arms it.
    uint64_t select_press_us   = 0;
    bool     select_hold_fired = true;   // jump armed only by a press edge
    bool     select_press_wake = false;  // this press only woke the screen
#endif

    // For LEFT/RIGHT hold detection
    uint64_t left_press_us      = 0;
    uint64_t right_press_us     = 0;
    uint64_t left_last_seek_us  = 0;
    uint64_t right_last_seek_us = 0;
    bool left_held_seek  = false;
    bool right_held_seek = false;

    // UP/DOWN hold state
    static uint64_t up_press_us        = 0;
    static uint64_t up_last_page_us    = 0;
    static bool     up_held_paging     = false;
    static uint64_t up_letter_us       = 0;      // last letter jump, 0 = none yet

    static uint64_t down_press_us      = 0;
    static uint64_t down_last_page_us  = 0;
    static bool     down_held_paging   = false;
    static uint64_t down_letter_us     = 0;

    // Inactivity tracking
    uint64_t last_interaction_us = time_us_64();
    uint64_t last_nav_us         = last_interaction_us; // UP/DOWN/A (for now-playing auto)

    bool prev_inactive = g_mp3_inactive;

    // Idle check-in starts disarmed each track (overlay objects belong to this
    // play session's LVGL screen).
    g_mp3_checkin_active  = false;
    g_mp3_checkin_overlay = NULL;
    // After a prompt is dismissed by a button, swallow that button until it (and
    // every other) is released so neither its press nor its release edge leaks
    // into a GUI action (play/pause, repeat cycle, now-playing toggle).
    bool checkin_swallow  = false;

    // ================================================================
    // Audio-pump context. Pointers to the locals above, NOT copies -- the
    // pump mutates the very same variables the rest of this function reads,
    // exactly as when its body was inline. Published as g_mp3_audio_ctx so a
    // modal UI loop (the MP3 menu overlay) can service audio too; cleared at
    // END_PLAYBACK, which every exit from the loop below passes through.
    // ================================================================
    mp3_audio_ctx_t audio_ctx = {
        .stream               = stream,
        .wav                  = wav,
        .flac                 = flac,
        .m4a                  = m4a,
        .mp3                  = mp3,
        .is_wav               = is_wav,
        .is_flac              = is_flac,
        .is_m4a               = is_m4a,
        .track_sample_rate    = track_sample_rate,
        .channels             = channels,
        .flac_seekcache       = flac_seekcache,
        .buf_play             = &buf_play,
        .buf_decoding         = &buf_decoding,
        .fill_ready           = &fill_ready,
        .played_frames        = &played_frames,
        .replayed_chunk_count = &replayed_chunk_count,
        .flac_seekcache_count = &flac_seekcache_count,
        .next_track_requested = &next_track_requested,
        .result               = &result,
#if ENABLE_ESP && USE_I2S_32BIT
        .bt_send_off          = &bt_send_off,
        .bt_next_ask_us       = &bt_next_ask_us,
        .bt_free_est          = &bt_free_est,
        .bt_free_known        = &bt_free_known,
        .bt_bad_state         = &bt_bad_state,
        .bt_rs_phase          = &bt_rs_phase,
        .bt_play_frames       = &bt_play_frames,
        .bt_decoded_frames    = &bt_decoded_frames,
#endif
    };
    g_mp3_audio_ctx = &audio_ctx;

    // ================================================================
    // MAIN PLAYBACK LOOP
    // ================================================================
    while (1) {
            watchdog_update();
#if MP3_UI_PASS_PROFILE
            // Close out a controls+LVGL pass opened last iteration. Done HERE, at
            // the loop top, because every iteration reaches it no matter how the
            // previous one ended -- the controls block is full of continue/goto
            // paths, so timing "to the end of the LVGL block" would silently miss
            // exactly the long passes we care about.
            if (g_ui_pass_start) {
                uint32_t dur = (uint32_t)(time_us_64() - g_ui_pass_start);
                g_ui_pass_start = 0;
                g_uip_n++;
                g_uip_sum += dur;
                if (dur > g_uip_max) g_uip_max = dur;
                g_uip_lvgl_sum += g_ui_lvgl_us;
                if (g_ui_lvgl_us > g_uip_lvgl_max) g_uip_lvgl_max = g_ui_lvgl_us;
                g_uip_spin_sum += g_ui_spin_us;
                if (g_ui_spin_us > g_uip_spin_max) g_uip_spin_max = g_ui_spin_us;
                g_uip_ctrl_sum += g_ui_ctrl_us;
                if (g_ui_ctrl_us > g_uip_ctrl_max) g_uip_ctrl_max = g_ui_ctrl_us;
                g_ui_lvgl_us = g_ui_spin_us = g_ui_ctrl_us = 0;
                if (g_uip_n >= MP3_UI_PASS_PROFILE_WINDOW) {
                    // "other" = pass - (ctrl + spin + lvgl): the tail after LVGL
                    // plus anything the three timers don't cover. If it is large,
                    // the cost is somewhere none of these look.
                    uint32_t acc_avg = (g_uip_ctrl_sum + g_uip_spin_sum + g_uip_lvgl_sum) / g_uip_n;
                    uint32_t pass_avg = g_uip_sum / g_uip_n;
                    printf("[UIPASS] n=%lu pass avg/max=%lu/%lu | ctrl avg/max=%lu/%lu"
                           " | spin avg/max=%lu/%lu | lvgl avg/max=%lu/%lu"
                           " | other avg=%ld us | reserve=%lu us\n",
                           (unsigned long)g_uip_n,
                           (unsigned long)pass_avg, (unsigned long)g_uip_max,
                           (unsigned long)(g_uip_ctrl_sum / g_uip_n), (unsigned long)g_uip_ctrl_max,
                           (unsigned long)(g_uip_spin_sum / g_uip_n), (unsigned long)g_uip_spin_max,
                           (unsigned long)(g_uip_lvgl_sum / g_uip_n), (unsigned long)g_uip_lvgl_max,
                           (long)pass_avg - (long)acc_avg,
                           (unsigned long)MP3_UI_RESERVE_US);
                    g_uip_n = g_uip_sum = g_uip_max = 0;
                    g_uip_lvgl_sum = g_uip_lvgl_max = 0;
                    g_uip_spin_sum = g_uip_spin_max = 0;
                    g_uip_ctrl_sum = g_uip_ctrl_max = 0;
                }
            }
#endif

#if ENABLE_HEADSET_BUTTONS
            // Serviced HERE, at the top of the loop, NOT down in the controls
            // block — the controls gate below blacks out for ~70ms of every buffer
            // window, and the DAC's press flag is a single sticky BIT: two clicks
            // landing in one blackout merge into one press and a double-click gets
            // read as a single (i.e. pause). This keeps its own ~30ms cadence and
            // latches whatever it dispatches, so the controls block picks the event
            // up whenever it next runs. Costs one ~200us I2C read per 30ms, and
            // nothing at all unless a TRRS headset is plugged in.
            hs_button_service();
#endif

            if (!gpio_read(GPIO_SW_OUT)) {
                mp3_save_shutdown(current_track_index, played_frames, track_sample_rate, stream, mp3); // saves + settles the card

                release_power();

                // if we reach here, something went wrong
                sleep_ms(100);
                watchdog_reboot(0, 0, 0); // Force reboot
            }

            // ==================== AUDIO SERVICE ========================
            // BT doorbell + ring refill, I2S DMA feed + buffer rotate, and the
            // decode into buf_decoding. Lifted verbatim into mp3_audio_pump()
            // so the MP3 menu overlay can keep the track fed while it is up.
            // The two escapes below reproduce EXACTLY the control flow this
            // block had while it was inline here.
            switch (mp3_audio_pump(&audio_ctx)) {
                case MP3_PUMP_YIELD: continue;           // was the inline `continue`
                case MP3_PUMP_END:   goto END_PLAYBACK;  // pump already set `result`
                default:             break;
            }

            // Skip controls if too little time remains before the next DMA deadline, or too soon
            // since the last controls pass. Use a fresh time_us_64() here (not the stale i2s_now
            // captured at the top of the loop) so that decode time (~30ms with double buffering)
            // is accounted for in the remaining-budget calculation.
            // Budget: DMA period (~139ms 44.1k / ~128ms 48k) - 90ms guard = ~49ms window for decode+controls.
            static uint64_t last_controls_us = 0;
            uint64_t now_guard = time_us_64();
            // DMA deadline guard: never bypass — skipping controls here protects audio.
            // 10ms minimum-interval guard: bypass when IOX_nINT is asserted (button currently
            // held) so button state is read promptly without waiting for the next 10ms window.
            bool nint_active = !gpio_read(GPIO_IOX_nINT);
            // The DMA-deadline guard protects the I2S refill deadline -- irrelevant
            // over BT (DAC/I2S idle; the ESP's 278ms ring + demand doorbell pace
            // us), where it would instead starve esp_event_poll()/the refill of the
            // last ~70ms of every buffer. Skip it while streaming.
            bool bt_stream_mode = false;
            bool bt_urgent      = false;
#if ENABLE_ESP && USE_I2S_32BIT
            bt_stream_mode = g_bt_streaming;
            // BT's equivalent of the DMA-deadline guard: over BT the deadline isn't
            // a time, it's how much audio the ESP still has in hand. While the ring
            // is short, skip the whole controls/UI pass so the loop gets straight
            // back to decoding and refilling -- LVGL redraws while scrolling the
            // track list steal the slack the ~112ms decode needs to produce a buffer
            // every 139ms, and delivery falls under the 44.1k we owe.
            //
            // LATCHED with hysteresis: a bare threshold chattered on its own
            // boundary (ring fill sat pinned right at it, gating just enough to
            // stutter the UI and never enough to recover). Engage below URGENT,
            // release only once fill is back to RESUME.
            if (bt_stream_mode && bt_free_known) {
                uint32_t fill = (bt_free_est < ESP_SPI_AUDIO_RING_FRAMES)
                              ? (ESP_SPI_AUDIO_RING_FRAMES - bt_free_est) : 0;
                if (!bt_ui_gated) {
                    if (fill < ESP_SPI_AUDIO_URGENT_FRAMES) bt_ui_gated = true;
                } else if (fill >= ESP_SPI_AUDIO_RESUME_FRAMES) {
                    bt_ui_gated = false;
                }
                bt_urgent = bt_ui_gated;
            } else {
                bt_ui_gated = false;
            }
            // ...but never lock the UI out indefinitely: if the decoder simply can't
            // keep up, dropping some audio beats a dead device, so let one controls
            // pass through periodically regardless.
            if (bt_urgent &&
                (uint32_t)(time_us_32() - (uint32_t)last_controls_us) > ESP_SPI_AUDIO_GATE_MAX_UI_GAP_US)
                bt_urgent = false;
#endif
            if (bt_urgent ||
                (!bt_stream_mode &&
                 now_guard - g_mp3_last_i2s > (PCM_FRAME_COUNT*1000000ULL / track_sample_rate) - MP3_UI_RESERVE_US) ||
                (!nint_active && now_guard - last_controls_us < 10*1000)) {
                continue;
            }
            last_controls_us = now_guard;
#if MP3_UI_PASS_PROFILE
            g_ui_pass_start = now_guard;   // closed at the loop top next iteration
#endif
            // ================== BUTTONS + CONTROLS ====================
            read_volume(&i2s_config);

            bool iox_nint    = gpio_read(GPIO_IOX_nINT);
            bool select_btn  = !gpio_read(GPIO_B_SELECT);

            static bool btn_a     = false;
            static bool btn_b     = false;
            static bool btn_up    = false;
            static bool btn_down  = false;
            static bool btn_left  = false;
            static bool btn_right = false;
            static bool btn_start = false;
#if ENABLE_HEADSET_BUTTONS
            // btn_left/btn_right are recomputed every tick as "physical OR headset
            // seek gesture" (see below), so the physical state needs its own home —
            // the IOX only refreshes on an interrupt, and a stale true would leave
            // the loop seeking forever after the remote let go.
            static bool btn_left_phys  = false;
            static bool btn_right_phys = false;
#else
            #define btn_left_phys  btn_left
            #define btn_right_phys btn_right
#endif


            #define ANY_BUTTON_PRESSED \
                (btn_a || btn_b || btn_up || btn_down || btn_left || btn_right || btn_start || select_btn)

            #define NAV_BUTTON_PRESSED \
                (btn_up || btn_down || btn_a)

            if (!iox_nint) {
                read_io_expander_states(0);

                btn_a     = !gpio_read(IOX_B_A);
                btn_b     = !gpio_read(IOX_B_B);
                btn_up    = !gpio_read(IOX_B_UP);
                btn_down  = !gpio_read(IOX_B_DOWN);
                btn_left_phys  = !gpio_read(IOX_B_LEFT);
                btn_right_phys = !gpio_read(IOX_B_RIGHT);
                btn_start = !gpio_read(IOX_B_START);

#if ENABLE_ESP
                // nINT is shared across both IOX ports: a Port1-sourced ESP event
                // (BT state change doorbell) won't be cleared by the Port0 button
                // read above, so also service the ESP event line here (reads Port1,
                // edge-detects P16, clears nINT). bt_audio_service() at the loop top
                // consumes the resulting g_esp_event_pending next iteration.
                esp_event_poll();
#else
                // Same shared-nINT problem, no ESP to service it: if the line is
                // STILL asserted after the Port0 read, the change came from Port1
                // (P17 is an input on these boards) and only a Port1 read clears
                // it. Left latched, nint_active below is permanently true, the
                // 10ms controls guard never applies, and the sub-millisecond
                // passes that follow starve lv_tick_inc() of whole milliseconds —
                // the UI then refreshes and animates at roughly half speed while
                // audio and button reads look perfectly healthy.
                if (!gpio_read(GPIO_IOX_nINT)) iox_clear_port1_latch();
#endif
            }

            uint64_t now_us = time_us_64();

#if ENABLE_HEADSET_BUTTONS
            // Taken here, ahead of every "goto STORE_PREV_BUTTONS", so the seek
            // level is folded into the buttons before anything reads them. The
            // event itself was detected at the top of the loop (hs_button_service)
            // and latched; it's acted on further down, by the B/LEFT/RIGHT taps.
            hs_button_t hs_evt = hs_button_take();
            btn_left  = btn_left_phys  || g_hs_seek == HS_SEEK_REV;
            btn_right = btn_right_phys || g_hs_seek == HS_SEEK_FWD;
#endif

            // ==================================================================
            // Re-sync the button state after a modal menu closes.
            //
            // btn_* are STATIC (they hold the last IOX read between interrupts)
            // but prev_btn_* are plain locals that reset to false on every new
            // track. While the menu is up it does its own read_io_expander_states()
            // and CONSUMES the nINT for the release, so this loop's btn_* never
            // learn the button came back up -- btn_start in particular stays true
            // for the whole menu session after START+SELECT opened it.
            //
            // That was harmless while the menu paused playback, because it always
            // returned into the SAME track with prev_btn_start still true. Now the
            // track can END with the menu open: the next track gets a fresh
            // prev_btn_start = false against a stale btn_start = true, the START
            // handler reads it as a real press, and SHUFFLE SILENTLY TOGGLES OFF.
            // Same trap for every other button; START is just the visible one.
            //
            // Re-read the hardware and seed prev_* to match, which suppresses
            // every stale edge instead of hand-patching one at a time. This
            // replaces the old `prev_btn_b = true` seed and is strictly better:
            // that one over-swallowed a genuine B press when B had already been
            // released before the menu closed.
            // ==================================================================
            #define MP3_RESYNC_BUTTONS_AFTER_MENU() do {                       \
                read_io_expander_states(0);                                    \
                btn_a          = !gpio_read(IOX_B_A);                          \
                btn_b          = !gpio_read(IOX_B_B);                          \
                btn_up         = !gpio_read(IOX_B_UP);                         \
                btn_down       = !gpio_read(IOX_B_DOWN);                       \
                btn_left_phys  = !gpio_read(IOX_B_LEFT);                       \
                btn_right_phys = !gpio_read(IOX_B_RIGHT);                      \
                btn_start      = !gpio_read(IOX_B_START);                      \
                btn_left       = btn_left_phys;                                \
                btn_right      = btn_right_phys;                               \
                prev_btn_a     = btn_a;                                        \
                prev_btn_b     = btn_b;                                        \
                prev_btn_up    = btn_up;                                       \
                prev_btn_down  = btn_down;                                     \
                prev_btn_left  = btn_left;                                     \
                prev_btn_right = btn_right;                                    \
                prev_btn_start = btn_start;                                    \
                prev_btn_select = !gpio_read(GPIO_B_SELECT);                   \
            } while (0)

            bool woke_from_inactive_this_tick = false;

            // Expire the transient "Queue full" notice: restore the left hint to
            // the now-playing track name (only meaningful in the track-list view;
            // Now Playing owns the left label itself).
            if (g_queue_full_flash_until && now_us >= g_queue_full_flash_until) {
                g_queue_full_flash_until = 0;
                if (!show_now_playing && mp3_hint_left_obj)
                    update_mp3_bottom_bar_left(mp3_hint_left_obj, g_playlist[current_index]);
            }

            if (ANY_BUTTON_PRESSED && !g_buttons_locked) {
                last_interaction_us = now_us;
            }

            // ---- Idle check-in: "Still listening?" (only while looping) --------
            // Arm a full-screen prompt once a track has been looping on repeat
            // with no button input for MUSIC_CHECKIN_TIMEOUT_US. Wake out of any
            // idle state first so the overlay is actually on-screen.
            if (g_idle_checkin && !g_mp3_checkin_active && !g_buttons_locked &&
                !paused && g_repeat_mode != REPEAT_OFF &&
                (now_us - last_interaction_us >= MUSIC_CHECKIN_TIMEOUT_US)) {
                if (g_mp3_dimmed) mp3_exit_dim();
                if (g_mp3_inactive) {
                    g_mp3_inactive = false;
                    if (prev_inactive) { start_lcd(true, false); prev_inactive = false; }
                }
                mp3_checkin_show_overlay();
                g_mp3_checkin_active   = true;
                g_mp3_checkin_shown_us = now_us;
                printf("MP3 -> Still listening? (idle check-in)\n");
            }

            if (g_mp3_checkin_active) {
#if ENABLE_HEADSET_BUTTONS
                // A remote click has to dismiss too, and be consumed doing it —
                // otherwise it falls through to the handlers below and PAUSES the
                // music, while the overlay stays up and times out into a pause
                // anyway. Not gated on the button lock: the remote ignores it.
                bool checkin_hs = (hs_evt != HS_BTN_NONE);
#else
                bool checkin_hs = false;
#endif
                if ((ANY_BUTTON_PRESSED && !g_buttons_locked) || checkin_hs) {
                    // Any button dismisses: tear the overlay down, re-arm the
                    // window, and swallow this button (and the rest) until release
                    // so nothing leaks into a GUI action.
                    mp3_checkin_hide_overlay();
                    g_mp3_checkin_active = false;
                    last_interaction_us  = now_us;
                    checkin_swallow      = true;
                    goto STORE_PREV_BUTTONS;
                }
                if (now_us - g_mp3_checkin_shown_us >= MP3_CHECKIN_DISMISS_US) {
                    // Ignored past MP3_CHECKIN_DISMISS_US: assume the user walked away — pause playback
                    // and fall into the usual idle (screen off / dim). A button
                    // wakes + (B) resumes as normal.
                    mp3_checkin_hide_overlay();
                    g_mp3_checkin_active = false;
                    last_interaction_us  = now_us;
                    if (!paused) {
                        paused = true;
                        toggle_speakers_if_paused();
                        update_mp3_bottom_bar_shuffle_repeat(mp3_hint_right_obj, g_repeat_mode, g_shuffle_enabled, paused);
                        printf("Still listening? ignored -> paused\n");
                    }
                    if (g_mp3_always_on) mp3_enter_dim();
                    else                 g_mp3_inactive = true;
                }
            }

            // Swallow the dismiss button until everything is released: keep
            // skipping the action handlers (and their press/release edges) while
            // any button is held, and swallow the final release tick too so no
            // edge fires the moment normal handling resumes.
            if (checkin_swallow) {
                if (ANY_BUTTON_PRESSED) last_interaction_us = now_us;
                else                    checkin_swallow = false;
                goto STORE_PREV_BUTTONS;
            }

            if (!g_mp3_inactive && !g_mp3_dimmed && !g_mp3_checkin_active &&
                (now_us - last_interaction_us >= MP3_INACTIVE_TIMEOUT_US)) {

                if (g_mp3_always_on) {
                    // Always-On: keep the panel + LVGL alive, just dim down.
                    mp3_enter_dim();
                } else {
                    g_mp3_inactive = true;
                    printf("MP3 → inactive mode\n");
                }
            }

            // Wake LCD before any combo/button handler runs so UI-touching
            // combos (e.g. SELECT+START opens the menu) are safe on the same
            // tick the device wakes from inactive. While locked, button
            // presses must NOT wake the screen — only the unlock combo does
            // (it clears g_mp3_inactive itself below).
            if (g_mp3_inactive && ANY_BUTTON_PRESSED && !g_buttons_locked) {
                g_mp3_inactive = false;
                last_interaction_us = now_us;
                woke_from_inactive_this_tick = true;
                if (prev_inactive) {
                    start_lcd(true, false);
                    prev_inactive = false;
                }
            }

            // Always-On dim wake: fade the backlight + button LEDs back up.
            // Consume the press as wake-only (same as the screen-off wake above)
            // so e.g. an A press just brightens instead of committing its action
            // (jumping to the track list / toggling Now Playing).
            if (g_mp3_dimmed && ANY_BUTTON_PRESSED && !g_buttons_locked) {
                mp3_exit_dim();
                woke_from_inactive_this_tick = true;
            }

            // ==================================================================
            // Twist-flick menu gesture (alt to the SELECT tap). Polled ~40ms so
            // the short gyro twist peak isn't missed. Ignored when locked or while
            // the panel is off/dim so a jostle can't pop the menu — mirrors the
            // open sequence in the SELECT release handler.
            // ==================================================================
            if (g_imu_menu_gesture && !g_buttons_locked &&
                !g_mp3_inactive && !g_mp3_dimmed && !woke_from_inactive_this_tick) {
                static uint64_t last_twist_poll_us = 0;
                if (now_us - last_twist_poll_us >= IMU_MENU_GESTURE_POLL_US) {
                    last_twist_poll_us = now_us;
                    if (imu_twist_ensure_ready() && imu_poll_menu_gesture()) {
                        // Playback KEEPS RUNNING for as long as the menu is
                        // up: its loop services mp3_audio_pump() through
                        // g_mp3_audio_ctx, so there is no pause to take here and
                        // no pre-menu pause state to restore on the way out.
                        g_mp3_ui_track_ended = false;
                        open_mp3_menu();
                        // FIRST thing on every return, before any early exit: the
                        // btn_* statics outlive this track and would otherwise
                        // carry a stale "still held" into the next one.
                        MP3_RESYNC_BUTTONS_AFTER_MENU();
                        // The whole aftermath (dirty flags, redraws,
                        // activity stamps) is shared with the other two ways
                        // into this menu -- see mp3_menu_apply_aftermath().
                        if (mp3_menu_apply_aftermath(current_track_index,
                                                     played_frames,
                                                     track_sample_rate,
                                                     stream, mp3,
                                                     &last_interaction_us,
                                                     &last_nav_us)) {
                            // The track ran out with the menu open. The pump has
                            // already set result / next_track_requested, so leave
                            // exactly the way the inline EOF path did.
                            goto END_PLAYBACK;
                        }

                        // This pass is SPENT. We are sitting inside the "SELECT
                        // is held" branch (select_btn was latched true at the top
                        // of the pass, when the combo opened the menu), so simply
                        // falling through runs the SIBLING combos below with the
                        // buttons the user was holding in the menu -- SELECT+B
                        // cycles the EQ, SELECT+A swaps the DAC block. Exiting the
                        // menu with B did exactly that, every single time.
                        //
                        // The select_was_combo gate further down cannot help: it
                        // sits AFTER this whole block, so it guards the rest of
                        // controls but not these siblings. Jump to the same place
                        // it does. (The resync above already stored prev_btn_*;
                        // the label repeats it harmlessly.)
                        goto STORE_PREV_BUTTONS;
                    }
                }
            }

            // ==================================================================
            // NEW: SELECT combos (brightness + lock) + SELECT tap handling
            // ==================================================================

            // Release the unlock latch only after both combo buttons have been
            // up continuously for 150ms (rides out switch bounce).
            if (unlock_hold) {
                if (btn_start || select_btn) {
                    unlock_release_us = now_us;
                } else if (now_us - unlock_release_us >= 150 * 1000) {
                    unlock_hold = false;
                }
            }

            // If SELECT participates in any combo this time it's pressed, we
            // mark it so we DON'T treat it as a solo tap or hold below.
            if (!select_btn) {
#if MP3_SELECT_OPENS_MENU
                // SELECT released without the hold having fired -> it was a TAP,
                // so open the music menu. Repeat mode used to live on this tap;
                // it is a row in that menu now, which is the right home for a
                // setting touched about once a year, and it frees the one button
                // that was a dead end on its own.
                //
                // The tap is the half that HAS to wait for the release: until
                // you let go it is indistinguishable from a hold that hasn't
                // reached 450ms yet. The jump fires early, down in the held
                // branch. Same split as A (tap plays on release, hold queues at
                // the threshold), so the two buttons feel alike.
                if (prev_btn_select && select_press_us && !select_hold_fired &&
                    !select_was_combo && !select_press_wake &&
                    !g_mp3_inactive && !g_mp3_dimmed && !g_buttons_locked && !unlock_hold) {

                    // Playback KEEPS RUNNING for as long as the menu is up: its
                    // loop services mp3_audio_pump() through g_mp3_audio_ctx, so
                    // there is no pause to take here and no pre-menu pause state
                    // to restore on the way out.
                    g_mp3_ui_track_ended = false;
                    open_mp3_menu();
                    // FIRST thing on every return, before any early exit: the
                    // btn_* statics outlive this track and would otherwise carry
                    // a stale "still held" into the next one.
                    MP3_RESYNC_BUTTONS_AFTER_MENU();
                    // Shared with the twist-flick gesture (and the SELECT+START
                    // combo when MP3_SELECT_OPENS_MENU is 0)
                    // -- see mp3_menu_apply_aftermath().
                    if (mp3_menu_apply_aftermath(current_track_index,
                                                 played_frames,
                                                 track_sample_rate,
                                                 stream, mp3,
                                                 &last_interaction_us,
                                                 &last_nav_us)) {
                        // The track ran out with the menu open. The pump has
                        // already set result / next_track_requested, so leave
                        // exactly the way the inline EOF path did.
                        goto END_PLAYBACK;
                    }
                    // This pass is spent: the resync re-read the hardware, so
                    // falling through would run the handlers below against
                    // whatever the user was holding inside the menu.
                    select_press_us   = 0;
                    select_hold_fired = true;
                    select_was_combo  = false;
                    select_press_wake = false;
                    goto STORE_PREV_BUTTONS;
                }
                // Clear the press record and re-latch, so only a fresh press
                // edge can arm either action again.
                select_press_us   = 0;
                select_hold_fired = true;
                select_was_combo  = false;
                select_press_wake = false;
#else
                // MP3_SELECT_OPENS_MENU == 0: the original mapping. A solo
                // SELECT tap cycles repeat mode and nothing is bound to a hold,
                // so the menu is SELECT+START (or the twist flick) only.
                if (prev_btn_select && !select_was_combo) {
                    if (!g_mp3_inactive) {
                        g_repeat_mode = (repeat_mode_t)((g_repeat_mode + 1) % 3);

                        if (g_repeat_mode == REPEAT_OFF) {
                            printf("Repeat: OFF\n");
                        } else if (g_repeat_mode == REPEAT_ONE) {
                            printf("Repeat: ONE (play once more)\n");
                        } else if (g_repeat_mode == REPEAT_INFINITE) {
                            printf("Repeat: INFINITE\n");
                        }
                        update_mp3_bottom_bar_shuffle_repeat(mp3_hint_right_obj,
                                                            g_repeat_mode,
                                                            g_shuffle_enabled,
                                                            paused);
                    }
                }
                // Reset combo flag once SELECT is up
                select_was_combo = false;
#endif
            } else {
#if MP3_SELECT_OPENS_MENU
                // SELECT is held: stamp the press edge -- the only thing that
                // arms the tap/hold pair -- then check for combos.
                if (!prev_btn_select) {
                    select_press_us   = now_us;
                    select_hold_fired = false;
                    // A press that only woke the screen is consumed as wake-only,
                    // exactly like A: waking shouldn't also pop the menu.
                    select_press_wake = woke_from_inactive_this_tick;
                }
#endif

                // 1) START + SELECT → unlock the buttons. With
                // MP3_SELECT_OPENS_MENU on, that is ALL it does: a SELECT tap
                // opens the menu now, so the combo would be a second way in that
                // also has to be held clear of the unlock latch. Unlocking stays
                // here because it cannot move to the tap -- the tap is gated on
                // !g_buttons_locked, which is exactly the state we're leaving.
                if (btn_start && !(prev_btn_start && prev_btn_select)) {
                    select_was_combo = true;
                    if (g_buttons_locked) {
                        // Unlock buttons. Latch the combo so a bounce-driven
                        // re-fire of this edge can't act again, and refresh the
                        // interaction timer so the screen doesn't re-sleep
                        // immediately after waking.
                        g_buttons_locked    = false;
                        g_mp3_inactive      = false;
                        unlock_hold         = true;
                        unlock_release_us   = now_us;
                        last_interaction_us = now_us;
                    }
#if !MP3_SELECT_OPENS_MENU
                    else if (!unlock_hold) {
                        // Open menu. Playback KEEPS RUNNING for as long as it
                        // is up: its loop services mp3_audio_pump() through
                        // g_mp3_audio_ctx, so there is no pause to take here and
                        // no pre-menu pause state to restore on the way out.
                        g_mp3_ui_track_ended = false;
                        open_mp3_menu();
                        // FIRST thing on every return, before any early exit: the
                        // btn_* statics outlive this track and would otherwise
                        // carry a stale "still held" into the next one.
                        MP3_RESYNC_BUTTONS_AFTER_MENU();
                        // The whole aftermath (dirty flags, redraws,
                        // activity stamps) is shared with the other two ways
                        // into this menu -- see mp3_menu_apply_aftermath().
                        if (mp3_menu_apply_aftermath(current_track_index,
                                                     played_frames,
                                                     track_sample_rate,
                                                     stream, mp3,
                                                     &last_interaction_us,
                                                     &last_nav_us)) {
                            // The track ran out with the menu open. The pump has
                            // already set result / next_track_requested, so leave
                            // exactly the way the inline EOF path did.
                            goto END_PLAYBACK;
                        }

                        // This pass is SPENT. We are sitting inside the "SELECT
                        // is held" branch (select_btn was latched true at the top
                        // of the pass, when the combo opened the menu), so simply
                        // falling through runs the SIBLING combos below with the
                        // buttons the user was holding in the menu -- SELECT+B
                        // cycles the EQ, SELECT+A swaps the DAC block. Exiting the
                        // menu with B did exactly that, every single time.
                        //
                        // The select_was_combo gate further down cannot help: it
                        // sits AFTER this whole block, so it guards the rest of
                        // controls but not these siblings. Jump to the same place
                        // it does. (The resync above already stored prev_btn_*;
                        // the label repeats it harmlessly.)
                        goto STORE_PREV_BUTTONS;
                    }
#endif
                }

#if MP3_SELECT_OPENS_MENU
                // The SELECT+X hotkeys are gone once the tap is bound to the
                // menu. Every one of them is a row in that menu already
                // (Display, Buttons, EQ Preset), and keeping them live would
                // mean a modifier button that ALSO fires an action on its own
                // release -- press SELECT, reach for UP, and you have taught
                // yourself a gesture whose outcome depends on your timing.
                //
                // Any other button pressed while SELECT is down is still
                // CONSUMED, though, for the two reasons the old SELECT+A branch
                // was consumed even with its hotkey compiled out: so the press
                // can't leak into play/pause or the now-playing toggle, and so
                // the SELECT release afterwards doesn't pop the menu open.
                if (btn_a || btn_b || btn_up || btn_down || btn_left || btn_right) {
                    select_was_combo = true;
                }

                // SELECT held on its own past SELECT_HOLD_JUMP_MS -> take me back
                // to my song, RIGHT NOW rather than when you let go. Same action
                // as the menu's "Now Playing / Jump" row (it goes to the playing
                // track's CONTEXT, not to whatever screen you were browsing),
                // without the two presses.
                //
                // Deliberately below both things that can set select_was_combo
                // this pass -- the START unlock above and the consume block just
                // above it -- so either one vetoes the jump before it fires, on
                // the same pass rather than one late. Level-driven like A's hold
                // tiers, which is why select_hold_fired has to latch it to one
                // shot: without that it would re-fire every pass you kept
                // holding. The latch is also what tells the release edge this
                // was a hold and not a tap, so the menu doesn't open on the way
                // up.
                if (!select_hold_fired && !select_was_combo && !select_press_wake &&
                    select_press_us &&
                    (now_us - select_press_us) / 1000 >= SELECT_HOLD_JUMP_MS) {
                    select_hold_fired = true;
                    if (!g_mp3_inactive && !g_mp3_dimmed && !g_buttons_locked && !unlock_hold) {
                        mp3_apply_jump_now_playing(&show_now_playing, current_track_index);
                        // Counts as navigation as well as interaction, or the 7 s
                        // auto-swap would pull the list you just asked for right
                        // back to Now Playing.
                        last_interaction_us = now_us;
                        last_nav_us         = now_us;
                        printf("SELECT hold -> jump to now playing\n");
                    }
                }
#else
                // Only allow brightness combos when NOT locked
                if (!g_buttons_locked) {
                    // SELECT + UP   → LCD brighter
                    if (btn_up && (!prev_btn_up || !prev_btn_select)) {
                        if (!low_power) {
#if TIE_PWR_LED_TO_LCD
                            pwr_led_duty_cycle = lcd_led_duty_cycle;
#endif
                            step_pwr_brightness(true);
                        }
                        step_lcd_brightness(true);
                        select_was_combo = true;
                    }

                    // SELECT + DOWN → LCD dimmer
                    if (btn_down && (!prev_btn_down || !prev_btn_select)) {
                        if (!low_power) {
#if TIE_PWR_LED_TO_LCD
                            pwr_led_duty_cycle = lcd_led_duty_cycle;
#endif
                            step_pwr_brightness(false);
                        }
                        step_lcd_brightness(false);
                        select_was_combo = true;
                    }

                    // SELECT + RIGHT → button LEDs brighter
                    if (btn_right && (!prev_btn_right || !prev_btn_select)) {
                        step_button_brightness(true); 
                        select_was_combo = true;
                    }

                    // SELECT + LEFT → button LEDs dimmer
                    if (btn_left && (!prev_btn_left || !prev_btn_select)) {
                        step_button_brightness(false);
                        select_was_combo = true;
                    }

                    // SELECT + A → swap DAC processing block (EQ A/B). Still
                    // consumed as a combo when disabled so a held SELECT can't
                    // leak the A press into the now-playing toggle below.
                    if (btn_a && (!prev_btn_a || !prev_btn_select)) {
#if ENABLE_EQ_BLOCK_AB_HOTKEY
                        alternate_eq();
#endif
                        select_was_combo = true;
                    }

                    // SELECT + B → cycle EQ preset live (no menu/pause → instant A/B)
                    if (btn_b && (!prev_btn_b || !prev_btn_select)) {
#if ENABLE_EQ
                        eq_preset_t eq_next = (eq_preset_t)((g_eq_preset + 1) % EQ_PRESET_COUNT);
                        apply_eq_preset(eq_next);  // live buffer-swap, audio keeps playing
                        static const char *eq_names[] = { "Flat", "Bass+", "Treble+", "V-Curve", "Vocal" };
                        printf("EQ -> %s\n", eq_names[eq_next % EQ_PRESET_COUNT]);
#endif
                        select_was_combo = true;
                    }
                }
#endif  // !MP3_SELECT_OPENS_MENU
            }

#if ENABLE_HEADSET_BUTTONS
            // The remote survives the button lock — locking is for a pocketed
            // device, which is precisely when the remote is the only control the
            // user still has. Physical buttons are zeroed for this tick so that
            // letting the headset past the lock can't also let a pocket press
            // through, and this has to sit AFTER the combo block above or
            // START+SELECT could never unlock.
            //
            // The linger on hs_seek_prev buys one extra tick after a seek gesture
            // ends, so the LEFT/RIGHT handler gets to see the release edge. Without
            // it a gesture released before the seek threshold would do nothing
            // while locked, instead of the next/prev it does when unlocked.
            static hs_seek_t hs_seek_prev = HS_SEEK_NONE;
            bool hs_active = (hs_evt != HS_BTN_NONE) ||
                             (g_hs_seek != HS_SEEK_NONE) || (hs_seek_prev != HS_SEEK_NONE);
            hs_seek_prev = g_hs_seek;

            if (g_buttons_locked && hs_active) {
                btn_a = btn_b = btn_up = btn_down = btn_start = false;
                select_btn = false;
                btn_left   = (g_hs_seek == HS_SEEK_REV);
                btn_right  = (g_hs_seek == HS_SEEK_FWD);
            }
#else
            const bool hs_active = false;
#endif

            // If buttons are locked, ignore everything EXCEPT the lock combo above
            // (we still got here, so START+SELECT can always unlock) and the remote.
            if ((g_buttons_locked && !hs_active) || select_was_combo) {
                goto STORE_PREV_BUTTONS;
            }

            // --------- "Now Playing" auto swap (ONLY UP/DOWN/A) ---------
            if (NAV_BUTTON_PRESSED) {
                last_nav_us = now_us;
            }

            if (!g_mp3_inactive &&
                !show_now_playing &&
                (now_us - last_nav_us) >= MP3_NOW_PLAYING_TIMEOUT_US) {

                show_now_playing = true;
                printf("MP3 → now playing\n");
            }


            // A → tap: play the selected track (or toggle Now Playing).
            //     hold (in the track list): queue the selected track to play
            //     next, without interrupting what's playing now.
            if (a_hold_latch) {
                if (btn_a) {
                    a_hold_release_us = now_us;
                } else {
                    // Once let go, tier 2 can't fire off a bounce either: a
                    // release at ~1.4s plus a bounce press would otherwise see
                    // the original a_press_us cross 1500ms and wipe the queue.
                    a_clear_fired = true;
                    if (now_us - a_hold_release_us >= A_HOLD_RELEASE_DEBOUNCE_MS * 1000)
                        a_hold_latch = false;
                }
            }
            if (!prev_btn_a && btn_a && !a_hold_latch) {
                a_press_us    = now_us;
                a_hold_fired  = false;
                a_clear_fired = false;
                // If A woke the screen this tick, consume the whole press as
                // wake-only so neither tap nor hold fires.
                a_press_wake = woke_from_inactive_this_tick;
            }

            // HOLD tier 1 (~450ms) while browsing the list → add/remove the
            // selected track in the play-next queue.
            // g_selected_file < 0 means the row isn't a track (a "< Back" row or
            // an album/artist row), so there is nothing to queue -- design §2.3
            // and finding J. The tap branch below tests the same thing.
            if (btn_a && !a_hold_fired && !a_press_wake &&
                !g_mp3_inactive && !show_now_playing &&
                g_selected_file >= 0 &&
                (now_us - a_press_us) / 1000 >= A_HOLD_PLAYNEXT_MS) {

                a_hold_fired      = true;
                a_hold_latch      = true;
                a_hold_release_us = now_us;
                // A new track (not already queued) can't fit once the queue is full.
                bool full_add = (mp3_queue_pos(g_selected_file) < 0 &&
                                 g_queue_len >= MP3_QUEUE_MAX);
                // Remember the screen it was queued from -- with shuffle OFF
                // that is where playback carries on once this entry plays.
                uint8_t  q_nav; uint16_t q_grp; uint32_t q_hash;
                (void)mp3_view_ctx(&q_nav, &q_grp, &q_hash);
                mp3_queue_toggle(g_selected_file, q_nav, q_hash);
                printf("Queue toggle: track %d (len=%u)%s\n",
                       g_selected_file, g_queue_len, full_add ? " [FULL]" : "");
                // Redraw so the position markers appear/disappear immediately.
                mp3_draw_view(mp3_list_obj);
                if (full_add) {
                    // Nothing was added — flash a notice in the left hint bar.
                    lv_label_set_text(mp3_hint_left_obj, "Queue full (9)");
                    g_queue_full_flash_until = now_us + (uint64_t)MP3_QUEUE_FULL_FLASH_MS * 1000;
                } else {
                    g_queue_full_flash_until = 0;  // a real add/remove cancels any pending flash
                }
            }

            // HOLD tier 2 (~1500ms) → keep holding to clear the whole queue.
            if (btn_a && a_hold_fired && !a_clear_fired && !a_press_wake &&
                !g_mp3_inactive && !show_now_playing &&
                (now_us - a_press_us) / 1000 >= A_HOLD_CLEAR_QUEUE_MS) {

                a_clear_fired = true;
                mp3_queue_clear();
                printf("Queue cleared\n");
                mp3_draw_view(mp3_list_obj);
                if (g_queue_full_flash_until) {
                    // The full-queue notice from tier-1 is now stale — drop it.
                    g_queue_full_flash_until = 0;
                    update_mp3_bottom_bar_left(mp3_hint_left_obj, g_playlist[current_index]);
                }
            }

            // TAP (released without a hold) → original behaviour.
            if (prev_btn_a && !btn_a && !a_press_wake && !a_hold_fired) {
                // only if mp3 is active can we toggle now playing and play the selected track.
                if (!g_mp3_inactive && !show_now_playing) {
                    // In Albums/Artists, A on a group row DESCENDS into that
                    // group and A on the "< Back" row pops back out. Neither
                    // touches playback -- what is playing keeps playing, and the
                    // player only ever sees a real playlist index.
                    if (g_view.nav != MP3_NAV_SONGS && lib_ready() && !g_view.in_group) {
                        g_view.in_group = true;
                        g_view.group    = (uint16_t)g_view.sel;
                        // Land on "< Back" (row 0). Landing on the first track
                        // instead put the window's top row AT that track, which
                        // rotated Back off the bottom of the screen -- so the way
                        // out of the group wasn't visible on arrival.
                        g_view.sel      = 0;
                        mp3_view_stamp_bump();
                        mp3_view_clamp();
                        mp3_draw_view(mp3_list_obj);
                        last_nav_us = now_us;
                        goto STORE_PREV_BUTTONS;
                    }
                    if (mp3_view_has_back_row() && g_view.sel == 0) {
                        g_view.in_group = false;
                        g_view.sel      = (int)g_view.group;   // back onto the row we came from
                        mp3_view_stamp_bump();
                        mp3_view_clamp();
                        mp3_draw_view(mp3_list_obj);
                        last_nav_us = now_us;
                        goto STORE_PREV_BUTTONS;
                    }
                    // A row with no track behind it can never reach the player.
                    if (g_selected_file < 0) goto STORE_PREV_BUTTONS;

                    show_now_playing = true;
                    paused = false;
                    toggle_speakers_if_paused();
                    update_mp3_bottom_bar_shuffle_repeat(mp3_hint_right_obj, g_repeat_mode, g_shuffle_enabled, paused);
                    result = PLAY_RESULT_SELECTED;
                    goto END_PLAYBACK;
                }
                if (!g_mp3_inactive && show_now_playing) {
                    show_now_playing = false;
                }
            }

            // B → Play / Pause
            if (!prev_btn_b && btn_b) {
                paused = !paused;
                toggle_speakers_if_paused();
                printf(paused ? "Paused\n" : "Playing\n");
                update_mp3_bottom_bar_shuffle_repeat(mp3_hint_right_obj, g_repeat_mode, g_shuffle_enabled, paused);
            }

#if ENABLE_HEADSET_BUTTONS
            // Inline remote on a TRRS headset → the same three actions as B /
            // RIGHT-tap / LEFT-tap (the 2nd/3rd-click-and-hold seek gestures are
            // handled upstream, by feeding those same buttons). Music only: this
            // is the one loop that polls it — the DAC flags presses in-game too,
            // they're just ignored.
            // Live even while the buttons are locked — see the hs_active block at
            // the lock bail above, which is what lets the remote (and only the
            // remote) through. Counts as interaction so the idle check-in doesn't
            // fire at someone who's using it, but does NOT wake the screen: audio
            // control with the display off is the point, locked or not.
            switch (hs_evt) {
                case HS_BTN_PLAYPAUSE:
                    last_interaction_us = now_us;
                    paused = !paused;
                    toggle_speakers_if_paused();
                    printf("[HS] %s\n", paused ? "Paused" : "Playing");
                    update_mp3_bottom_bar_shuffle_repeat(mp3_hint_right_obj, g_repeat_mode, g_shuffle_enabled, paused);
                    break;
                case HS_BTN_NEXT:
                    last_interaction_us = now_us;
                    printf("[HS] >> Next track\n");
                    next_track_requested = true;
                    result = PLAY_RESULT_NEXT;
                    goto END_PLAYBACK;
                case HS_BTN_PREV:
                    last_interaction_us = now_us;
                    printf("[HS] << Previous track\n");
                    prev_track_requested = true;
                    result = PLAY_RESULT_PREV;
                    goto END_PLAYBACK;
                default:
                    break;
            }
#endif

            // LEFT: tap = prev track, hold = seek backward
            if (btn_left) {
                if (!prev_btn_left) {
                    left_press_us     = now_us;
                    left_last_seek_us = now_us;
                    left_held_seek    = false;
                } else {
                    uint64_t held_ms = (now_us - left_press_us) / 1000;

                    if (!left_held_seek && held_ms >= SEEK_HOLD_TIME_MS) {
                        left_held_seek = true;
                        printf("Start rewind (adaptive)\n");
                    }

                    if (left_held_seek) {
                        uint64_t since_last_ms = (now_us - left_last_seek_us) / 1000;
                        if (since_last_ms >= SEEK_REPEAT_INTERVAL_MS) {

                            int step = adaptive_seek_step_ms(held_ms);
                            printf("Rewind -%ds (held %llums)\n", step, (unsigned long long)held_ms);

                            bool seek_ok = false;
                            if (is_wav || is_flac || is_m4a) {
                                int64_t cur_ms = (int64_t)((played_frames - g_time_display_base_frames) * 1000 / track_sample_rate) + g_time_display_offset_ms;
                                int64_t target_ms = cur_ms - (int64_t)step * 1000;
                                if (target_ms < 0) target_ms = 0;
                                uint64_t target_frame = (uint64_t)target_ms * track_sample_rate / 1000;
                                if (is_flac && flac_seekcache) {
                                    // No embedded seektable: byte-oriented seek (1 SD
                                    // seek, safe for hold-to-FF/RW even into an un-played
                                    // gap). Lands on a real frame near target; use it.
                                    uint64_t landed = flac_seek_to_frame_by_byte(flac,
                                        target_frame, (uint64_t)file_size, flac_seekcache, flac_seekcache_count);
                                    // UINT64_MAX = couldn't resync anywhere near the
                                    // target: hold position rather than jump wildly.
                                    if (landed != UINT64_MAX) {
                                        fill_ready = false;
                                        played_frames              = landed;
                                        g_time_display_base_frames = landed;
                                        g_time_display_offset_ms   = (int64_t)(landed * 1000 / track_sample_rate);
                                        seek_ok = true;
                                    }
                                } else {
                                    bool seeked;
                                    if (is_flac) {
                                        // Embedded seektable: bounded by the seekpoint
                                        // interval, but a sparse table can still leave
                                        // dr_flac decoding a whole gap. Pet the dog.
                                        g_flac_seek_active = true;
                                        seeked = drflac_seek_to_pcm_frame(flac, (drflac_uint64)target_frame);
                                        g_flac_seek_active = false;
                                    } else {
                                        seeked = is_wav ? drwav_seek_to_pcm_frame(wav, (drwav_uint64)target_frame)
                                                        : m4a_seek_to_pcm_frame(m4a, target_frame);
                                    }
                                    if (seeked) {
                                        fill_ready = false;
                                        played_frames              = target_frame;
                                        g_time_display_base_frames = target_frame;
                                        g_time_display_offset_ms   = target_ms;
                                        seek_ok = true;
                                    }
                                }
                            } else {
                                uint32_t seeked_pos = 0;
                                if (seek_relative_seconds(stream, mp3, -step, track_sample_rate, &fill_ready, &seeked_pos, played_frames)) {
                                    if (g_total_duration_ms > 0 && file_size > g_mp3_audio_start) {
                                        int64_t audio_bytes = (int64_t)file_size - (int64_t)g_mp3_audio_start;
                                        int64_t off = (int64_t)seeked_pos - (int64_t)g_mp3_audio_start;
                                        if (off < 0) off = 0;
                                        int64_t new_ms = off * (int64_t)g_total_duration_ms / audio_bytes;
                                        g_time_display_base_frames = played_frames;
                                        g_time_display_offset_ms   = new_ms;
                                    }
                                    seek_ok = true;
                                }
                            }
                            (void)seek_ok;
                            left_last_seek_us = now_us;
                        }
                    }
                }
            } else {
                if (prev_btn_left && !left_held_seek) {
                    printf("<< Previous track\n");
                    prev_track_requested = true;
                    result = PLAY_RESULT_PREV;
                    goto END_PLAYBACK;
                }
                left_held_seek = false;
            }

            // RIGHT: tap = next track, hold = seek forward
            if (btn_right) {
                if (!prev_btn_right) {
                    right_press_us     = now_us;
                    right_last_seek_us = now_us;
                    right_held_seek    = false;
                } else {
                    uint64_t held_ms = (now_us - right_press_us) / 1000;

                    if (!right_held_seek && held_ms >= SEEK_HOLD_TIME_MS) {
                        right_held_seek = true;
                        printf("Start fast-forward (adaptive)\n");
                    }

                    if (right_held_seek) {
                        uint64_t since_last_ms = (now_us - right_last_seek_us) / 1000;
                        if (since_last_ms >= SEEK_REPEAT_INTERVAL_MS) {

                            int step = adaptive_seek_step_ms(held_ms);
                            printf("Fast-forward +%ds (held %llums)\n", step, (unsigned long long)held_ms);

                            bool seek_ok = false;
                            if (is_wav || is_flac || is_m4a) {
                                int64_t cur_ms = (int64_t)((played_frames - g_time_display_base_frames) * 1000 / track_sample_rate) + g_time_display_offset_ms;
                                int64_t target_ms = cur_ms + (int64_t)step * 1000;
                                if (target_ms < 0) target_ms = 0;
                                if (g_total_duration_ms > 0 && target_ms > (int64_t)g_total_duration_ms) target_ms = (int64_t)g_total_duration_ms;
                                uint64_t target_frame = (uint64_t)target_ms * track_sample_rate / 1000;
                                if (is_flac && flac_seekcache) {
                                    // No embedded seektable: byte-oriented seek (1 SD
                                    // seek, safe for hold-to-FF/RW even into an un-played
                                    // gap). Lands on a real frame near target; use it.
                                    uint64_t landed = flac_seek_to_frame_by_byte(flac,
                                        target_frame, (uint64_t)file_size, flac_seekcache, flac_seekcache_count);
                                    // UINT64_MAX = couldn't resync anywhere near the
                                    // target: hold position rather than jump wildly.
                                    if (landed != UINT64_MAX) {
                                        fill_ready = false;
                                        played_frames              = landed;
                                        g_time_display_base_frames = landed;
                                        g_time_display_offset_ms   = (int64_t)(landed * 1000 / track_sample_rate);
                                        seek_ok = true;
                                    }
                                } else {
                                    bool seeked;
                                    if (is_flac) {
                                        // Embedded seektable: bounded by the seekpoint
                                        // interval, but a sparse table can still leave
                                        // dr_flac decoding a whole gap. Pet the dog.
                                        g_flac_seek_active = true;
                                        seeked = drflac_seek_to_pcm_frame(flac, (drflac_uint64)target_frame);
                                        g_flac_seek_active = false;
                                    } else {
                                        seeked = is_wav ? drwav_seek_to_pcm_frame(wav, (drwav_uint64)target_frame)
                                                        : m4a_seek_to_pcm_frame(m4a, target_frame);
                                    }
                                    if (seeked) {
                                        fill_ready = false;
                                        played_frames              = target_frame;
                                        g_time_display_base_frames = target_frame;
                                        g_time_display_offset_ms   = target_ms;
                                        seek_ok = true;
                                    }
                                }
                            } else {
                                uint32_t seeked_pos = 0;
                                if (seek_relative_seconds(stream, mp3, step, track_sample_rate, &fill_ready, &seeked_pos, played_frames)) {
                                    if (g_total_duration_ms > 0 && file_size > g_mp3_audio_start) {
                                        int64_t audio_bytes = (int64_t)file_size - (int64_t)g_mp3_audio_start;
                                        int64_t off = (int64_t)seeked_pos - (int64_t)g_mp3_audio_start;
                                        if (off < 0) off = 0;
                                        int64_t new_ms = off * (int64_t)g_total_duration_ms / audio_bytes;
                                        g_time_display_base_frames = played_frames;
                                        g_time_display_offset_ms   = new_ms;
                                    }
                                    seek_ok = true;
                                }
                            }
                            (void)seek_ok;
                            right_last_seek_us = now_us;
                        }
                    }
                }
            } else {
                if (prev_btn_right && !right_held_seek) {
                    printf(">> Next track\n");
                    next_track_requested = true;
                    result = PLAY_RESULT_NEXT;
                    goto END_PLAYBACK;
                }
                right_held_seek = false;
            }

            // ===================== UP (single step + page on hold) =====================
            if (btn_up) {
                if (!prev_btn_up) {
                    // First press
                    up_press_us     = now_us;
                    up_last_page_us = now_us;
                    up_held_paging  = false;
                    up_letter_us    = 0;

                    if (show_now_playing) {
                        // First UP just exits Now Playing
                        show_now_playing = false;
                    } else {
                        // Tap immediately moves 1 item for "short press"
                        mp3_select_relative(-1, mp3_list_obj);
                    }
                } else {
                    // Still holding UP
                    if (!show_now_playing) {  // only page when list is visible
                        uint64_t held_ms = (now_us - up_press_us) / 1000;

                        if (held_ms >= NAV_PAGE_HOLD_TIME_MS) {
                            if (!up_held_paging) {
                                // Hold detected. One more step here, then the
                                // paced auto-repeat below takes over.
                                up_held_paging = true;
                                mp3_select_relative(-1, mp3_list_obj);
                                up_last_page_us = now_us;
                            } else if (NAV_LETTER_JUMP && held_ms >= NAV_LETTER_HOLD_MS &&
                                       mp3_view_is_alphabetical()) {
                                // Stage 3: letters. The first jump lands the
                                // moment the threshold is crossed.
                                if (up_letter_us == 0) {
                                    mp3_select_letter(-1, mp3_list_obj);
                                    up_letter_us = now_us;
                                } else if (now_us - up_letter_us >= (uint64_t)NAV_LETTER_REPEAT_MS * 1000) {
                                    mp3_select_letter(-1, mp3_list_obj);
                                    nav_repeat_advance(&up_letter_us, NAV_LETTER_REPEAT_MS, now_us);
                                }
                            } else {
                                uint32_t iv_ms = nav_repeat_interval_ms(held_ms);
                                // Compared in us, not ms: nav_repeat_advance()
                                // relies on now_us >= *last_us + iv to keep its
                                // unsigned catch-up subtraction from wrapping.
                                if (now_us - up_last_page_us >= (uint64_t)iv_ms * 1000) {
                                    mp3_select_relative(-1, mp3_list_obj);
                                    nav_repeat_advance(&up_last_page_us, iv_ms, now_us);
                                }
                            }
                        }
                    }
                }
            } else {
                // Released
                up_held_paging = false;
                mp3_letter_box_release(now_us);
            }

            // =================== DOWN (single step + page on hold) =====================
            if (btn_down) {
                if (!prev_btn_down) {
                    // First press
                    down_press_us     = now_us;
                    down_last_page_us = now_us;
                    down_held_paging  = false;
                    down_letter_us    = 0;

                    if (show_now_playing) {
                        // First DOWN just exits Now Playing
                        show_now_playing = false;
                    } else {
                        // Tap immediately moves 1 item for "short press"
                        mp3_select_relative(+1, mp3_list_obj);
                    }
                } else {
                    // Still holding DOWN
                    if (!show_now_playing) {
                        uint64_t held_ms = (now_us - down_press_us) / 1000;

                        if (held_ms >= NAV_PAGE_HOLD_TIME_MS) {
                            if (!down_held_paging) {
                                // Hold detected. One more step here, then the
                                // paced auto-repeat below takes over.
                                down_held_paging = true;
                                mp3_select_relative(+1, mp3_list_obj);
                                down_last_page_us = now_us;
                            } else if (NAV_LETTER_JUMP && held_ms >= NAV_LETTER_HOLD_MS &&
                                       mp3_view_is_alphabetical()) {
                                if (down_letter_us == 0) {
                                    mp3_select_letter(+1, mp3_list_obj);
                                    down_letter_us = now_us;
                                } else if (now_us - down_letter_us >= (uint64_t)NAV_LETTER_REPEAT_MS * 1000) {
                                    mp3_select_letter(+1, mp3_list_obj);
                                    nav_repeat_advance(&down_letter_us, NAV_LETTER_REPEAT_MS, now_us);
                                }
                            } else {
                                uint32_t iv_ms = nav_repeat_interval_ms(held_ms);
                                if (now_us - down_last_page_us >= (uint64_t)iv_ms * 1000) {
                                    mp3_select_relative(+1, mp3_list_obj);
                                    nav_repeat_advance(&down_last_page_us, iv_ms, now_us);
                                }
                            }
                        }
                    }
                }
            } else {
                down_held_paging = false;
                mp3_letter_box_release(now_us);
            }
            mp3_letter_box_tick(now_us);

            // START → Shuffle toggle (global flag ONLY; playlist will rebuild order)
            if (!prev_btn_start && btn_start) {
                mp3_shuffle_adopt_view();         // shuffles what you're looking at
                g_shuffle_enabled       = !g_shuffle_enabled;
                g_shuffle_needs_rebuild = true;   // handled in playlist-level loop
                printf("Shuffle: %s\n", g_shuffle_enabled ? "ON" : "OFF");
                update_mp3_bottom_bar_shuffle_repeat(mp3_hint_right_obj, g_repeat_mode, g_shuffle_enabled, paused);
            }

            // -----------------------------------------------------------------
            // Label used for the lock early-exit above:
            // -----------------------------------------------------------------
            STORE_PREV_BUTTONS:
            // Save previous button states
            prev_btn_a      = btn_a;
            prev_btn_b      = btn_b;
            prev_btn_up     = btn_up;
            prev_btn_down   = btn_down;
            prev_btn_left   = btn_left;
            prev_btn_right  = btn_right;
            prev_btn_start  = btn_start;
            prev_btn_select = select_btn;


        // Now Playing shift
        static bool prev_now_playing = false;
        if (show_now_playing && !prev_now_playing) {
            // switch to now playing ui
            mp3_apply_now_playing_theme();
            draw_now_playing(mp3_list_obj);
            prev_now_playing = true;
        }
        else if (!show_now_playing && prev_now_playing) {
            // switch to track list ui
            mp3_apply_now_playing_theme();
            mp3_draw_view(mp3_list_obj);
            prev_now_playing = false;
        }

        // ==================================================
        // LVGL UPDATE (safe spot - DMA just accepted buffer)
        // ==================================================
        static uint64_t last_lvgl_update = 0;
        uint64_t now = time_us_64();
#if MP3_UI_PASS_PROFILE
        // Everything from the gate to here is the controls block (buttons, IOX,
        // volume, now-playing label/bar updates). Stamped rather than accumulated
        // because it runs once per pass. Stays 0 if the iteration continue'd out
        // of the controls block before reaching the UI -- those samples are cheap
        // ones we don't care about, since the worst case always gets this far.
        if (g_ui_pass_start) g_ui_ctrl_us = (uint32_t)(now - g_ui_pass_start);
#endif
        uint64_t time_since_last_update = now - last_lvgl_update;
        if (/*time_since_last_update >= 10000 && */!g_mp3_inactive) {   // 10 ms (100 Hz UI updates)
            // printf("%llu us\n", (unsigned long long)time_since_last_update);
            uint32_t inc_ms = (uint32_t)(time_since_last_update / 1000);
            // Clamp to avoid an anim jump on initial load of a file; otherwise
            // increments range from 10ms-88ms. A clamped gap is DISCARDED, not
            // carried — carrying it would just re-clamp on the next pass and
            // stall the clock permanently.
            bool clamped = (inc_ms > 300);
            if (clamped) inc_ms = 0;
            lv_tick_inc(inc_ms);
#if MP3_UI_PASS_PROFILE
            // Split the UI half three ways. spin_tick mostly INVALIDATES areas
            // (moving the reel/cogs); the redraw it causes is billed to
            // lv_timer_handler, so a small spin + large lvgl means "the background
            // animation is dirtying too much area", which is a different fix from
            // "spin_tick itself is slow".
            {
                uint64_t t_bg = time_us_64();
                mp3_np_bg_spin_tick();
                g_ui_spin_us += (uint32_t)(time_us_64() - t_bg);
                uint64_t t_lv = time_us_64();
                lv_timer_handler();
                g_ui_lvgl_us += (uint32_t)(time_us_64() - t_lv);
            }
#else
            mp3_np_bg_spin_tick();          // advance Now Playing background (frozen when paused)
            lv_timer_handler();
#endif
            // Carry the sub-millisecond remainder rather than dropping it. This
            // block can run far more often than once per millisecond (the 10ms
            // controls guard is bypassed whenever IOX_nINT is asserted), and
            // parking last_lvgl_update at "now" would then throw away the whole
            // interval on EVERY such pass: lv_tick_inc() gets 0, LVGL's clock
            // falls behind real time, and the UI refreshes and animates at a
            // fraction of speed while audio and buttons look perfectly healthy.
            last_lvgl_update = clamped ? now : (now - (time_since_last_update % 1000));

            // Update now-playing time label and progress bar.
            // Use played_frames with seek correction for smooth ~1-second updates.
            {
                uint32_t cur_ms = 0;
                if (track_sample_rate > 0) {
                    int64_t raw_ms = (int64_t)((played_frames - g_time_display_base_frames) * 1000 / track_sample_rate)
                                     + g_time_display_offset_ms;
                    if (raw_ms > 0) cur_ms = (uint32_t)raw_ms;
                    if (g_total_duration_ms > 0 && cur_ms > g_total_duration_ms)
                        cur_ms = g_total_duration_ms;
                }
                mp3_update_progress(cur_ms, g_total_duration_ms);
            }
        }
        // ==================================================

        // BATTERY MONITORING //
        static bool timer_task_flagged = false;
        static bool prev_timer_task_flagged = false;

        // minimal battery monitoring callback function code extracted with the addition of the mp3 save shutdown function.
#if ENABLE_BAT_MONITORING
        bool was_task_flagged = false;
        // Check battery status periodically
        if (battery_task_flag) {
            battery_task_flag = false;
            process_bat_percent();
            was_task_flagged = true;
        }
        if (low_power_shutdown) {
            shutdown_screen(1500);
            mp3_save_shutdown(current_track_index, played_frames, track_sample_rate, stream, mp3); // saves + settles the card

            release_power(); // Cut power hold
            sleep_ms(1);
            watchdog_disable();
            shutdown_peripherals(true);
            sleep_ms(10);
        }
        battery_dead_park();
        timer_task_flagged = was_task_flagged;
#else
        // Battery monitoring disabled: still consume the flag so the edge-detect
        // below can trigger update_status_label (and its RTC sync) each timer tick.
        if (battery_task_flag) {
            battery_task_flag = false;
            timer_task_flagged = true;
        } else {
            timer_task_flagged = false;
        }
#endif
        if (timer_task_flagged) print_mem_stats();

        // we typically don't want to check the battery and update the rtc at the same time
        // this is due to both using i2c which we don't want to block for too long with audio running.
        // so we are going to do the rtc update only when the timer task flag goes from true to false
        // thus meaning the battery was checked in the previous iteration but not this one.
        if (!timer_task_flagged && prev_timer_task_flagged) {
            update_status_label(mp3_status_label_obj);
            // Auto day/night brightness — share the RTC tick. Skip while the
            // screen is off (inactive) or dimmed (always-on idle) so it can't
            // fight the dim ramp; the next tick after wake catches up.
            if (!g_mp3_inactive && !g_mp3_dimmed) night_profile_tick(true);
        }
        prev_timer_task_flagged = timer_task_flagged;

        // ================= Smart Sleep (Always-On off/restore) ==============
        // When enabled, poll the IMU ~1s: if the device is pocketed (pointing
        // down) or lies face down on a table (still for IMU_FACEDOWN_STILL_US),
        // turn the panel OFF to save power (even in Always-On), and restore it
        // when taken out / turned back over. Face down is sampled every
        // IMU_FACEDOWN_POLL_US while it settles so a hand's wobble is seen.
        // Skipped on the battery-service tick so we don't pile onto the same
        // I2C window as the fuel gauge / RTC.
        {
            static uint64_t last_pocket_poll_us = 0;
            static bool     pocket_forced_off   = false;
            static bool     facedown_settling   = false;
            if (g_pocket_detect && !timer_task_flagged &&
                (now - last_pocket_poll_us >=
                 (facedown_settling ? IMU_FACEDOWN_POLL_US : 1000000ULL))) {
                last_pocket_poll_us = now;
                facedown_settling   = false;
                if (imu_pocket_ensure_ready()) {
                    bool in_pocket = imu_in_pocket();
                    if (pocket_forced_off) {
                        // Already off: only turning it over / taking it out wakes
                        // it, so a bump on the table doesn't light the panel.
                        if (!in_pocket) in_pocket = imu_is_face_down();
                    } else if (!in_pocket) {
                        imu_facedown_t fd = imu_facedown_poll();
                        in_pocket         = fd == IMU_FACEDOWN_STILL;
                        facedown_settling = fd == IMU_FACEDOWN_SETTLING;
                    }
                    if (in_pocket) {
                        if (!g_mp3_inactive) {
                            // Collapse any dim state WITHOUT flashing the LEDs back
                            // up, then let the inactivity edge below tear the panel
                            // down (it captures the restored duty vars for wake).
                            if (g_mp3_dimmed) mp3_dim_drop_silent();
                            g_mp3_inactive    = true;
                            pocket_forced_off = true;
                            printf("MP3 -> pocket: display off\n");
                        }
                    } else if (pocket_forced_off) {
                        // Left the pocket: wake the panel (edge below restarts the
                        // LCD). Treat as fresh activity so the normal idle timer
                        // re-dims after MP3_INACTIVE_TIMEOUT_US if Always-On is on.
                        g_mp3_inactive      = false;
                        pocket_forced_off   = false;
                        last_interaction_us = now;
                        printf("MP3 -> pocket cleared: display restored\n");
                    }
                }
            }
        }

        // ================= MP3 Inactivity Handling =================
        if (g_mp3_inactive && !prev_inactive) {
            shutdown_lcd(true, false);
            // underclock_cpu(true);
            // i2s_set_sample_freq(&i2s_config, mp3->sampleRate, false);
            prev_inactive = true;
        }
        else if (!g_mp3_inactive && prev_inactive) {
            // underclock_cpu(false);
            // i2s_set_sample_freq(&i2s_config, mp3->sampleRate, false);
            start_lcd(true, false);
            prev_inactive = false;
        }

        sleep_us(10); // small delay for timers
        tight_loop_contents();
    }

END_PLAYBACK:
    // Nothing is playing from here on: the pump must not run (and the menu's
    // audio service is a no-op) until the next track publishes a new context.
    g_mp3_audio_ctx = NULL;
    // Drop the check-in overlay if we left the loop with it still up (e.g. a
    // track transition) so the next screen doesn't inherit it.
    mp3_checkin_hide_overlay();
    g_mp3_checkin_active = false;

    if (replayed_chunk_count > 0) {
        printf("MP3 underrun recovery events: %lu\n", (unsigned long)replayed_chunk_count);
    }

    // If we exited the loop before hitting inactivity restore, bring LCD back now.
    if (!g_mp3_inactive && prev_inactive) {
        start_lcd(true, false);
        prev_inactive = false;
    }

    // Push silence to let the output settle before freeing buffers
    i2s_dma_write_silence(&i2s_config);

    // pcmA/B are persistent (s_pcmA/B) — don't free them.
    // drmp3 pData (s_drmp3_pdata) persists across MP3 tracks — don't free it here.
    // It IS freed up front when a non-MP3 (WAV/FLAC/M4A) track starts, since only
    // the MP3 decoder uses it (see top of mp3_play_single_track).
    // drflac state is freed by drflac_close() via its allocator callbacks:
    //   DRFLAC_PERSISTENT_SRAM=1 → onFree is a no-op (buffer persists in SRAM)
    //   DRFLAC_PERSISTENT_SRAM=0 → default free() releases ~64KB per track

CLEANUP_MP3:
    if (wav) {
        drwav_uninit(wav);
        free(wav);
        wav = NULL;
    }
    if (flac) {
        if (flac_seekcache) {
            // Restore original NULL state before close; drflac_close frees the pFlac block,
            // not pSeekpoints separately, but be explicit to avoid any future confusion.
            flac->pSeekpoints  = NULL;
            flac->seekpointCount = 0;
            free(flac_seekcache);
            flac_seekcache = NULL;
        }
        drflac_close(flac);
        flac = NULL;
        flac_ra_detach();
    }
    if (m4a) {
        m4a_close(m4a);   // frees ALAC/AAC decoder + sample tables + buffers (not the FIL)
        free(m4a);
        m4a = NULL;
    }
    if (mp3) {
        drmp3_uninit(mp3);
        // Don't free — s_mp3_state keeps this allocation alive for the next track.
        mp3 = NULL;
    }

CLEANUP_FILE:
    f_close(&stream->file);

CLEANUP_STREAM_ONLY:
    if (stream) {
        free(stream);
    }

    return result;
}


// ===================================================================
// Playlist-level player
// ===================================================================
#define EMPTY_TRACK_STRING "-------- - --------------.mp3"
#define NOW_PLAYING_SCROLL 0
const char *loading_msgs[VISIBLE_ITEMS] = {
    "Loading.mp3",
    "Scanning SD Card.mp3",
    "Almost There.mp3",
    "Lots of Music Here.mp3",
    "Organizing Tracks.mp3",
    "Tuning Audio Chip.mp3",
    "Warming Up Speakers.mp3",
    "One Second.mp3",
    "Pico Pal Almost Ready.mp3"
};

lv_obj_t *create_mp3_bottom_bar(lv_obj_t *parent,
                                lv_obj_t **left_out,
                                lv_obj_t **right_out)
{
    lv_obj_t *bottom_bar = lv_obj_create(parent);
    lv_obj_set_size(bottom_bar, DISP_HOR_RES, 20);
    lv_obj_align(bottom_bar, LV_ALIGN_BOTTOM_MID, 0, 15);
    lv_obj_set_style_bg_color(bottom_bar, lv_color_hex(0xE0E0E0), 0);
    lv_obj_set_style_border_width(bottom_bar, 0, 0);
    lv_obj_set_scrollbar_mode(bottom_bar, LV_SCROLLBAR_MODE_OFF);

    // Top border
    lv_obj_set_style_border_width(bottom_bar, 1, 0);
    lv_obj_set_style_border_side(bottom_bar, LV_BORDER_SIDE_TOP, 0);
    lv_obj_set_style_border_color(bottom_bar, lv_color_hex(0x000000), 0);

    // Right label first (so we know how much space it takes)
    lv_obj_t *right = lv_label_create(bottom_bar);
    lv_label_set_text(right, "R/S/P");
    lv_obj_set_style_text_font(right, UI_FONT_10, 0);
    lv_obj_set_style_text_color(right, lv_color_hex(0x202020), 0);
    lv_obj_align(right, LV_ALIGN_RIGHT_MID, -5, 0);

    // Left label (scrolling)
    lv_obj_t *left = lv_label_create(bottom_bar);
    lv_label_set_text(left, "Now Playing");

    // Fix width so it cannot expand over R/S
    int left_width = DISP_HOR_RES - 77;   // 60px reserved for right label margin
    lv_obj_set_width(left, left_width);

    // Only scroll *after* width is fixed
    lv_label_set_long_mode(left, NOW_PLAYING_SCROLL ? LV_LABEL_LONG_SCROLL_CIRCULAR : LV_LABEL_LONG_CLIP);
    lv_obj_set_style_anim_speed(left, 7, 0); // adjust speed

    lv_obj_set_style_text_font(left, UI_FONT_10, 0);
    lv_obj_set_style_text_color(left, lv_color_hex(0x202020), 0);
    lv_obj_align(left, LV_ALIGN_LEFT_MID, 5, 0);

    if (left_out)  *left_out = left;
    if (right_out) *right_out = right;
    return bottom_bar;
}
void update_mp3_bottom_bar(lv_obj_t *left, lv_obj_t *right, const char *left_string, const char *right_string) {
    lv_label_set_text(left,  left_string);
    lv_label_set_text(right, right_string);
}
void update_mp3_bottom_bar_shuffle_repeat(lv_obj_t *right,
                                          uint8_t repeat_state,
                                          bool shuffle, 
                                          bool paused)
{
    char buf[8];
    uint8_t idx = 0;
    bool need_sep = false;

    // ---- Repeat ----
    if (repeat_state != REPEAT_OFF) {
        buf[idx++] = 'R';
        if (repeat_state == REPEAT_ONE)
            buf[idx++] = '1';

        need_sep = true;
    }

    // ---- Shuffle ----
    if (shuffle) {
        if (need_sep) buf[idx++] = '/';
        buf[idx++] = 'S';
        need_sep = true;
    }

    // ---- Paused ----
    if (paused) {
        if (need_sep) buf[idx++] = '/';
        buf[idx++] = 'P';
    }

    buf[idx] = '\0';

    lv_label_set_text(right, buf);
}
void update_mp3_bottom_bar_left(lv_obj_t *left, const char *text)
{
    lv_label_set_text(left, basename_from_path(text));
}

void mp3_apply_now_playing_theme() {
    lv_color_t col = show_now_playing ? lv_color_hex(0xFFFFFF)
                                : lv_color_hex(0xE0E0E0);
    // Clear (translucent) bars over the animated background on Now Playing; solid on
    // the list. With no background selected, keep the original solid bars throughout.
    // 40%: at 70 the art barely showed through and the disc looked cut off at
    // the bar edge.
#ifdef MP3_HAVE_NP_BG
    lv_opa_t bar_opa = show_now_playing ? LV_OPA_40 : LV_OPA_COVER;
#else
    lv_opa_t bar_opa = LV_OPA_COVER;
#endif
    // bottom bar bg
    if (mp3_bottom_bar) {
        lv_obj_set_style_bg_color(mp3_bottom_bar, col, 0);
        lv_obj_set_style_bg_opa(mp3_bottom_bar, bar_opa, 0);
    }
    // top bar bg
    if (mp3_top_bar) {
        lv_obj_set_style_bg_color(mp3_top_bar, col, 0);
        lv_obj_set_style_bg_opa(mp3_top_bar, bar_opa, 0);
    }
    if (show_now_playing) {
        update_mp3_bottom_bar_left(mp3_hint_left_obj, "Now Playing");
    } else {
        update_mp3_bottom_bar_left(mp3_hint_left_obj, g_playlist[current_index]);
    }
    // The art (CD disc / cassette container) lives UNDER the list (child of the
    // full-screen cont, so the list's top edge can't clip it). See through to it
    // on Now Playing by making the list's white background transparent; restore
    // solid white on the track list (which also covers the parked art). Hide the
    // art outright on the track list so scroll redraws don't blit it underneath.
#ifdef MP3_HAVE_NP_BG
    if (mp3_list_obj)
        lv_obj_set_style_bg_opa(mp3_list_obj, show_now_playing ? LV_OPA_TRANSP : LV_OPA_COVER, 0);
    // Whichever look was built for this track (only one exists at a time).
    lv_obj_t *art = NULL;
#ifdef MP3_HAVE_CD
    if (g_cd_img)     art = g_cd_img;
#endif
#ifdef MP3_HAVE_CASSETTE
    if (g_cass_root)  art = g_cass_root;
#endif
#ifdef MP3_HAVE_VINYL
    if (g_vinyl_root) art = g_vinyl_root;
#endif
    if (art) {
        if (show_now_playing) lv_obj_clear_flag(art, LV_OBJ_FLAG_HIDDEN);
        else                  lv_obj_add_flag(art, LV_OBJ_FLAG_HIDDEN);
    }
#endif
}

#ifdef MP3_BG_RUNTIME_SELECT
// Tiny LCG for the RANDOM choice (independent of the shuffle PRNG state).
static uint32_t g_bg_rand_state = 0;
static uint32_t mp3_bg_rand(void) {
    if (g_bg_rand_state == 0) g_bg_rand_state = (uint32_t)time_us_64() | 1u;
    g_bg_rand_state = (g_bg_rand_state * 1664525u) + 1013904223u;
    return g_bg_rand_state;
}

// Which filetype slot a path maps to (.m4a split by codec via g_m4a_is_aac).
static int mp3_bg_ft_for_file(const char *path) {
    if (has_wav_extension(path))  return MP3_FT_WAV;
    if (has_flac_extension(path)) return MP3_FT_FLAC;
    if (has_m4a_extension(path))  return g_m4a_is_aac ? MP3_FT_AAC : MP3_FT_ALAC;
    return MP3_FT_MP3;
}

// Map a user choice to a concrete look (RANDOM resolves freshly per call).
static int mp3_bg_choice_to_mode(uint8_t choice) {
    switch (choice) {
        case MP3_BG_CHOICE_CD:    return MP3_NP_BG_CD;
        case MP3_BG_CHOICE_TAPE:  return MP3_NP_BG_CASSETTE;
        case MP3_BG_CHOICE_VINYL: return MP3_NP_BG_VINYL;
        case MP3_BG_CHOICE_NONE:  return MP3_NP_BG_NONE;
        case MP3_BG_CHOICE_RANDOM: {
            static const uint8_t looks[3] = { MP3_NP_BG_CD, MP3_NP_BG_CASSETTE, MP3_NP_BG_VINYL };
            return looks[mp3_bg_rand() % 3];
        }
        default: return MP3_NP_BG_NONE;
    }
}
#endif // MP3_BG_RUNTIME_SELECT

#ifdef MP3_HAVE_NP_BG
// Pick the look for a given file. In the AUTO build this consults the user's
// per-filetype Background choice (g_np_bg_pref); .m4a is split by codec
// (g_m4a_is_aac, set when the track opened) into AAC vs ALAC. With a forced
// compile-time look, always return that.
static int mp3_np_bg_mode_for_file(const char *path)
{
#if MP3_NOW_PLAYING_BG == MP3_NP_BG_AUTO
    return mp3_bg_choice_to_mode(g_np_bg_pref[mp3_bg_ft_for_file(path)]);
#else
    (void)path;
    return MP3_NOW_PLAYING_BG;
#endif
}
#endif

#ifdef MP3_HAVE_CD
#include "cd_disc_img.h"

// Show the pre-rotated frame nearest the current angle. The frames span 180
// degrees (the rotating art is 2-fold symmetric, like a real disc's two
// iridescence fans), so wrapping reads as continuous rotation. Swapping the
// source is a plain blit — no transform math — and an unchanged frame index
// invalidates nothing.
static void mp3_cd_apply_angle(void)
{
    if (!g_cd_img) return;
    float a = g_np_bg_angle;
    while (a >= 180.0f) a -= 180.0f;
    while (a < 0.0f)    a += 180.0f;
    int idx = (int)lroundf(a * (float)CD_DISC_FRAMES / 180.0f) % CD_DISC_FRAMES;
    if (idx == g_cd_frame) return;
    g_cd_frame = idx;
    lv_img_set_src(g_cd_img, &cd_disc_frames[idx]);
}

// Place the photoreal disc (pre-rotated RGB565 frames in flash) behind the
// now-playing text. The disc lives on the LIST'S PARENT (the full-screen
// cont), not the list: as a list child it gets clipped flat at the list's top
// edge (y=7) regardless of LV_OBJ_FLAG_OVERFLOW_VISIBLE. The list's own white
// background is made transparent on Now Playing (see
// mp3_apply_now_playing_theme) so the disc shows through from underneath.
static void mp3_build_cd(lv_obj_t *parent)
{
    lv_obj_t *scr = lv_obj_get_parent(parent);
    if (!scr) scr = parent;
    g_cd_img   = lv_img_create(scr);
    g_cd_frame = -1;                       // force the first frame set below
    lv_obj_add_flag(g_cd_img, LV_OBJ_FLAG_IGNORE_LAYOUT);
    lv_obj_clear_flag(g_cd_img, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_align(g_cd_img, LV_ALIGN_CENTER, 0, CD_Y_OFFSET);

    mp3_cd_apply_angle();                  // sets the frame for the current angle
    lv_obj_move_background(g_cd_img);      // behind the list (and its text)
}

#endif // MP3_HAVE_CD

#ifdef MP3_HAVE_VINYL
#include "vinyl_disc_img.h"

// Spin the vinyl: swap to the pre-rotated frame nearest the current angle (same
// frame-swap trick as the CD; the rotating sheen is 2-fold symmetric so the
// frames span 180deg). The tonearm is static and not touched here.
static void mp3_vinyl_apply_angle(void)
{
    if (!g_vinyl_img) return;
    float a = g_np_bg_angle;
    while (a >= 180.0f) a -= 180.0f;
    while (a < 0.0f)    a += 180.0f;
    int idx = (int)lroundf(a * (float)VINYL_DISC_FRAMES / 180.0f) % VINYL_DISC_FRAMES;
    if (idx == g_vinyl_frame) return;
    g_vinyl_frame = idx;
    lv_img_set_src(g_vinyl_img, &vinyl_disc_frames[idx]);
}

// Advance the tonearm: pick the pre-rotated sweep frame for the current playback
// progress (frame 0 = outer groove .. last = inner near the label), so the stylus
// tracks inward across the song. Frame-swap only, no runtime rotation. The index
// changes only a handful of times per track, so this is near-zero invalidation
// (skips when unchanged); driven from the same source as the cassette winding and
// frozen on pause (playback, and thus mp3_update_progress, stops).
static void mp3_vinyl_apply_progress(void)
{
    if (!g_vinyl_arm) return;
    float p = g_vinyl_progress;
    if (p < 0.0f) p = 0.0f; else if (p > 1.0f) p = 1.0f;
    int idx = (int)lroundf(p * (float)(VINYL_ARM_FRAMES - 1));
    if (idx < 0) idx = 0; else if (idx >= VINYL_ARM_FRAMES) idx = VINYL_ARM_FRAMES - 1;
    if (idx == g_vinyl_arm_frame) return;
    g_vinyl_arm_frame = idx;
    lv_img_set_src(g_vinyl_arm, &vinyl_tonearm_frames[idx]);
}

// Build the vinyl: the spinning disc + a tonearm overlay, both in one container
// on the list's PARENT (so the list's top edge can't clip it, same fix as the
// CD/cassette). Disc is created first (back), tonearm second (drawn over it); the
// whole container is moved behind the list so the text stays on top. The tonearm
// advances with playback progress (mp3_vinyl_apply_progress), not the spin.
static void mp3_build_vinyl(lv_obj_t *parent)
{
    g_vinyl_img = NULL;
    g_vinyl_frame = -1;
    g_vinyl_arm = NULL;
    g_vinyl_arm_frame = -1;

    lv_obj_t *scr = lv_obj_get_parent(parent);
    if (!scr) scr = parent;

    lv_obj_t *root = lv_obj_create(scr);
    g_vinyl_root = root;
    lv_obj_set_size(root, DISP_HOR_RES, DISP_VER_RES);
    lv_obj_add_flag(root, LV_OBJ_FLAG_IGNORE_LAYOUT);
    lv_obj_clear_flag(root, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_center(root);
    lv_obj_set_style_bg_opa(root, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(root, 0, 0);
    lv_obj_set_style_pad_all(root, 0, 0);

    // Disc (spins) at the back of the container.
    g_vinyl_img = lv_img_create(root);
    lv_obj_add_flag(g_vinyl_img, LV_OBJ_FLAG_IGNORE_LAYOUT);
    lv_obj_clear_flag(g_vinyl_img, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_align(g_vinyl_img, LV_ALIGN_CENTER, 0, VINYL_Y_OFFSET);
    mp3_vinyl_apply_angle();               // set the frame for the current angle

    // Tonearm overlay on top of the disc, entering from the right. Frame chosen
    // for the current progress (seed below), then advanced by mp3_np_bg_set_progress.
    g_vinyl_arm = lv_img_create(root);
    lv_img_set_src(g_vinyl_arm, &vinyl_tonearm_frames[0]);
    lv_obj_add_flag(g_vinyl_arm, LV_OBJ_FLAG_IGNORE_LAYOUT);
    lv_obj_clear_flag(g_vinyl_arm, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_align(g_vinyl_arm, LV_ALIGN_CENTER, VINYL_ARM_DX, VINYL_ARM_DY + VINYL_Y_OFFSET);
    mp3_vinyl_apply_progress();            // seed the arm to the current progress

    lv_obj_move_background(root);          // behind the list (and its text)
}

#endif // MP3_HAVE_VINYL

#ifdef MP3_HAVE_CASSETTE
#include "cassette_img.h"

// Size + place one wound-tape pack (a silver circle) for radius `r`, centred on
// its reel. Diameter is forced EVEN — an odd-diameter LVGL circle renders 1px
// lopsided (the "blobby" look). Skips the work if unchanged (so most progress
// updates invalidate nothing — the radius creeps only over the whole song).
static void mp3_cassette_set_pack(lv_obj_t *pack, int reel_dx, float r)
{
    if (!pack) return;
    int d = 2 * (int)lroundf(r);           // even diameter -> symmetric circle
    if (lv_obj_get_width(pack) == d) return;
    lv_obj_set_size(pack, d, d);
    lv_obj_align(pack, LV_ALIGN_CENTER, reel_dx, CASS_REEL_CY + CASS_Y_OFFSET);
}

// Wind the tape: supply reel (left) empties, takeup reel (right) fills, as
// playback progresses. Tape is conserved, so pack AREA is linear in the amount
// wound -> radius = sqrt(rmin^2 + frac*(rmax^2 - rmin^2)).
static void mp3_cassette_apply_progress(void)
{
    if (!g_cass_built) return;
    float p = g_cass_progress;
    if (p < 0.0f) p = 0.0f; else if (p > 1.0f) p = 1.0f;
    const float rmin2 = (float)(CASS_PACK_RMIN * CASS_PACK_RMIN);
    const float span  = (float)(CASS_PACK_RMAX * CASS_PACK_RMAX) - rmin2;
    mp3_cassette_set_pack(g_cass_packL, -CASS_REEL_DX, sqrtf(rmin2 + (1.0f - p) * span));
    mp3_cassette_set_pack(g_cass_packR,  CASS_REEL_DX, sqrtf(rmin2 +         p  * span));
}

// Spin the hub cogs: pick the pre-rotated frame nearest the current angle. The
// cog has 6-fold symmetry, so the frames span 60deg and wrap seamlessly.
// Unchanged frame index -> no invalidation.
static void mp3_cassette_apply_angle(void)
{
    if (!g_cass_built) return;
    float a = fmodf(g_np_bg_angle, 60.0f);
    if (a < 0.0f) a += 60.0f;
    int idx = (int)lroundf(a * (float)CASS_COG_FRAMES / 60.0f) % CASS_COG_FRAMES;
    if (idx == g_cass_cog_frame) return;
    g_cass_cog_frame = idx;
    if (g_cass_cogL) lv_img_set_src(g_cass_cogL, cassette_cog_frames[idx]);
    if (g_cass_cogR) lv_img_set_src(g_cass_cogR, cassette_cog_frames[idx]);
}

// Create a small accent-recolored image object for `src` centred at (dx,dy).
static lv_obj_t *mp3_cass_img(lv_obj_t *root, const lv_img_dsc_t *src, int dx, int dy)
{
    lv_obj_t *o = lv_img_create(root);
    lv_img_set_src(o, src);
    lv_obj_add_flag(o, LV_OBJ_FLAG_IGNORE_LAYOUT);
    lv_obj_clear_flag(o, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_align(o, LV_ALIGN_CENTER, dx, dy);
    lv_obj_set_style_img_recolor(o, lv_color_hex(ACCENT_COLOR), 0);
    lv_obj_set_style_img_recolor_opa(o, CASS_TINT_OPA, 0);
    return o;
}

// Build the cassette: a static accent-tinted shell image with two live reels
// (dark wound-tape pack + spinning hub cog) on top. Lives on the full-screen
// `cont` (the list's parent) so the list's top edge can't clip it (same fix as
// the CD). All parts go in one container so reset_handles can drop them at once.
static void mp3_build_cassette(lv_obj_t *parent)
{
    g_cass_packL = g_cass_packR = g_cass_cogL = g_cass_cogR = NULL;
    g_cass_cog_frame = -1;
    g_cass_built = false;

    lv_obj_t *scr = lv_obj_get_parent(parent);
    if (!scr) scr = parent;

    lv_obj_t *root = lv_obj_create(scr);
    g_cass_root = root;
    lv_obj_set_size(root, DISP_HOR_RES, DISP_VER_RES);
    lv_obj_add_flag(root, LV_OBJ_FLAG_IGNORE_LAYOUT);
    lv_obj_clear_flag(root, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_center(root);
    lv_obj_set_style_bg_opa(root, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(root, 0, 0);
    lv_obj_set_style_pad_all(root, 0, 0);

    const int rcy = CASS_REEL_CY + CASS_Y_OFFSET;

    // Shell (static, accent-tinted) at the back.
    mp3_cass_img(root, &cassette_shell_img, 0, CASS_Y_OFFSET);

    // Wound-tape packs (silver circles) — sized later by apply_progress. A thin
    // slightly-darker border crisps the circle edge against the window.
    for (int r = 0; r < 2; r++) {
        lv_obj_t *pack = lv_obj_create(root);
        lv_obj_clear_flag(pack, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_style_radius(pack, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(pack, lv_color_hex(CASS_PACK_HEX), 0);
        lv_obj_set_style_bg_opa(pack, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(pack, 1, 0);
        lv_obj_set_style_border_color(pack, lv_color_hex(0x9398A0), 0);
        lv_obj_set_style_pad_all(pack, 0, 0);
        lv_obj_set_size(pack, CASS_PACK_RMIN * 2, CASS_PACK_RMIN * 2);
        lv_obj_align(pack, LV_ALIGN_CENTER, r ? CASS_REEL_DX : -CASS_REEL_DX, rcy);
        if (r == 0) g_cass_packL = pack; else g_cass_packR = pack;
    }

    // Hub cogs (spin) on top of the packs.
    g_cass_cogL = mp3_cass_img(root, cassette_cog_frames[0], -CASS_REEL_DX, rcy);
    g_cass_cogR = mp3_cass_img(root, cassette_cog_frames[0],  CASS_REEL_DX, rcy);

    g_cass_built = true;
    mp3_cassette_apply_progress();         // size packs for current progress
    mp3_cassette_apply_angle();            // set cog frame for current angle
    lv_obj_move_background(root);          // behind the list (and its text)
}
#endif // MP3_HAVE_CASSETTE

// ---- Background dispatch (runtime-selected via g_np_bg_mode) ----
static void mp3_np_bg_reset_handles(void)
{
    // The CD image and the cassette container both live on the list's PARENT,
    // so lv_obj_clean(list) does NOT free them — delete here before dropping
    // the handles. Delete whichever exists (only one is ever built).
#ifdef MP3_HAVE_CD
    if (g_cd_img) lv_obj_del(g_cd_img);
#endif
#ifdef MP3_HAVE_CASSETTE
    if (g_cass_root) lv_obj_del(g_cass_root);   // deletes packs + cogs too
#endif
#ifdef MP3_HAVE_VINYL
    if (g_vinyl_root) lv_obj_del(g_vinyl_root); // deletes disc + tonearm too
#endif
    g_cd_img = NULL; g_cd_frame = -1;
    g_cass_root = NULL; g_cass_packL = g_cass_packR = NULL;
    g_cass_cogL = g_cass_cogR = NULL; g_cass_cog_frame = -1;
    g_cass_built = false;
    g_vinyl_root = NULL; g_vinyl_img = NULL; g_vinyl_frame = -1;
    g_vinyl_arm = NULL; g_vinyl_arm_frame = -1; g_vinyl_progress = 0.0f;
}

#ifdef MP3_HAVE_NP_BG
static void mp3_np_bg_apply_angle(void)
{
#ifdef MP3_HAVE_CD
    if (g_np_bg_mode == MP3_NP_BG_CD)       { mp3_cd_apply_angle(); return; }
#endif
#ifdef MP3_HAVE_CASSETTE
    if (g_np_bg_mode == MP3_NP_BG_CASSETTE) { mp3_cassette_apply_angle(); return; }
#endif
#ifdef MP3_HAVE_VINYL
    if (g_np_bg_mode == MP3_NP_BG_VINYL)    { mp3_vinyl_apply_angle(); return; }
#endif
}
#endif

// Build the look chosen for the current track (g_np_bg_mode, set by the caller).
static void mp3_np_bg_build(lv_obj_t *parent)
{
#ifdef MP3_HAVE_CD
    if (g_np_bg_mode == MP3_NP_BG_CD)       { mp3_build_cd(parent); return; }
#endif
#ifdef MP3_HAVE_CASSETTE
    if (g_np_bg_mode == MP3_NP_BG_CASSETTE) { mp3_build_cassette(parent); return; }
#endif
#ifdef MP3_HAVE_VINYL
    if (g_np_bg_mode == MP3_NP_BG_VINYL)    { mp3_build_vinyl(parent); return; }
#endif
    (void)parent;
}

static void mp3_np_bg_set_progress(float p)
{
#ifdef MP3_HAVE_CASSETTE
    if (g_np_bg_mode == MP3_NP_BG_CASSETTE) {
        g_cass_progress = p;
        mp3_cassette_apply_progress();
        return;
    }
#endif
#ifdef MP3_HAVE_VINYL
    if (g_np_bg_mode == MP3_NP_BG_VINYL) {
        g_vinyl_progress = p;
        mp3_vinyl_apply_progress();
        return;
    }
#endif
    (void)p;
}

// Advance the spin by real elapsed time, throttled to ~NP_BG_FRAME_MS. No-op while
// paused (freezes), off the Now Playing screen, or when no background is selected.
// Call before lv_timer_handler().
static void mp3_np_bg_spin_tick(void)
{
#ifdef MP3_HAVE_NP_BG
    static uint64_t last_us = 0;
    // Re-seed the clock whenever we're not actively spinning, so the next active
    // tick measures dt from NOW — not from before the pause. Otherwise the first
    // post-resume tick would add the whole pause duration to g_np_bg_angle and
    // the disc would jump to a "weird position" instead of continuing where it
    // stopped (the angle itself is preserved in g_np_bg_angle).
    if (!show_now_playing || paused || g_np_bg_mode == MP3_NP_BG_NONE) {
        last_us = 0;
        return;
    }

    uint64_t now = time_us_64();
    if (last_us == 0) { last_us = now; return; }
    uint64_t dt_us = now - last_us;
    if (dt_us < (uint64_t)NP_BG_FRAME_MS * 1000) return;
    last_us = now;

    // The cassette cog spins subtly; the CD spins faster.
    float deg_per_sec = (float)NP_BG_DEG_PER_SEC;
#ifdef MP3_HAVE_CASSETTE
    if (g_np_bg_mode == MP3_NP_BG_CASSETTE) deg_per_sec = (float)CASS_COG_DEG_PER_SEC;
#endif
    g_np_bg_angle += deg_per_sec * (dt_us / 1000000.0f);
    if (g_np_bg_angle >= 360.0f) g_np_bg_angle -= 360.0f;
    mp3_np_bg_apply_angle();
#endif
}

// Artist for the Now Playing screen.
//
// Tags win, as everywhere else. But when a file has none, the browse screens do
// NOT say "Unknown": lib_read_meta() derives an artist from the filename
// ("Artist - Title.mp3"), and the song is filed under that name on the Artists
// screen. This screen used to ignore all of that, so the same song had two
// different artists depending on which screen you were looking at.
//
// Order: tags -> the library's answer for THIS track -> the same filename parse
// run here, which covers the window before the library is built (first launch,
// or a scan still in flight) so the name doesn't change under you when the scan
// lands. The library's "Unknown Artist" placeholder counts as no answer: under
// an "Artist: " label it would read "Artist: Unknown Artist".
static const char *mp3_display_artist(int track_index)
{
    if (g_mp3_tags && g_mp3_tags->artist[0]) return g_mp3_tags->artist;
    if (track_index < 0 || track_index >= g_track_count) return "Unknown";

    const char *lib_name = lib_track_group_name(LIB_KIND_ARTIST, track_index);
    if (lib_name[0] && strcmp(lib_name, lib_unknown_name(LIB_KIND_ARTIST)) != 0)
        return lib_name;

    // Static because the caller gets a borrowed pointer; the label is built from
    // it before anything else can draw, and this screen only ever runs on core0.
    static char fn_artist[LIB_NAME_MAX];
    char        fn_title[LIB_NAME_MAX];
    uint16_t    fn_track = 0;
    lib_parse_filename(g_playlist[track_index], fn_artist, fn_title, &fn_track);
    return fn_artist[0] ? fn_artist : "Unknown";
}

void draw_now_playing(lv_obj_t *parent)
{
    if (!parent) return;

    mp3_clear_track_markers();   // markers live on the parent container, not the list
    lv_obj_clean(parent);
    mp3_np_bg_reset_handles();   // freed by clean above; drop dangling refs
    // A scroll offset left over from the track list survives lv_obj_clean and
    // would shift everything (art included) up by that amount.
    lv_obj_scroll_to(parent, 0, 0, LV_ANIM_OFF);

    // Animated background, chosen for THIS track's format (AUTO: MP3 -> cassette,
    // WAV/FLAC -> CD). Built first so it sits behind the text.
#ifdef MP3_HAVE_NP_BG
    // Resolve the look once per track and cache it. The same track redraws
    // several times (boot placeholder->real metadata, list<->now-playing); a
    // per-redraw resolve would reroll RANDOM each time and flicker the look.
    if (current_index != g_np_bg_resolved_index) {
        g_np_bg_mode = mp3_np_bg_mode_for_file(g_playlist[current_index]);
        g_np_bg_resolved_index = current_index;
    }
#endif
    mp3_np_bg_build(parent);

    lv_color_t txt_color           = lv_color_hex(0x202020);
    lv_color_t highlight_color     = lv_color_hex(ACCENT_COLOR);
    lv_color_t txt_highlight_color = lv_color_hex(ACCENT_COLOR);
    int spacing = 6;

    const char *filename = g_playlist[current_index];

    // NEW: prefer ID3 title if available, else your filename fallback
    const char *display_title =
        (g_mp3_tags && g_mp3_tags->title[0]) ? g_mp3_tags->title : basename_from_path(filename);

    const char *artist = mp3_display_artist(current_index);
    const char *album  = (g_mp3_tags && g_mp3_tags->album[0])  ? g_mp3_tags->album  : "Unknown";

    // ============================================================
    // TRACK TITLE
    // ============================================================
    lv_obj_t *title_label = lv_label_create(parent);
    lv_obj_set_style_text_color(title_label, txt_highlight_color, 0);
    lv_obj_set_width(title_label, DISP_HOR_RES - 26);
    lv_label_set_long_mode(title_label, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_style_anim_speed(title_label, 20, 0);
    lv_label_set_text_fmt(title_label, "%s\n", display_title);
    lv_obj_align(title_label, LV_ALIGN_TOP_LEFT, 13, 13);

    // ============================================================
    // TRACK NUMBER   (e.g. "3 / 25")
    // ============================================================
    lv_obj_t *tracknum_label = lv_label_create(parent);
    lv_obj_set_style_text_color(tracknum_label, txt_color, 0);
    // Inside an album/artist context this counts the CONTEXT ("3 / 12"), not
    // "37 / 1893", which is true but useless there (§3.5). A queued track from
    // outside the context has no context position, so it falls back to the
    // playlist numbers rather than lying about where it sits.
    {
        int ctxp = ctx_is_songs() ? -1 : ctx_pos_of(current_index);
        if (ctxp >= 0)
            lv_label_set_text_fmt(tracknum_label, "%d / %d", ctxp + 1, ctx_count());
        else
            lv_label_set_text_fmt(tracknum_label, "%d / %d", current_index + 1, g_track_count);
    }
    lv_obj_align_to(tracknum_label, title_label, LV_ALIGN_OUT_BOTTOM_LEFT, 0, spacing);

    // ============================================================
    // ARTIST
    // ============================================================
    lv_obj_t *artist_label = lv_label_create(parent);
    lv_obj_set_style_text_color(artist_label, txt_color, 0);
    lv_label_set_text_fmt(artist_label, "Artist: %s", artist);
    lv_obj_align_to(artist_label, tracknum_label, LV_ALIGN_OUT_BOTTOM_LEFT, 0, spacing);

    // ============================================================
    // ALBUM
    // ============================================================
    lv_obj_t *album_label = lv_label_create(parent);
    lv_obj_set_style_text_color(album_label, txt_color, 0);
    lv_label_set_text_fmt(album_label, "Album: %s\n\n", album);
    lv_obj_align_to(album_label, artist_label, LV_ALIGN_OUT_BOTTOM_LEFT, 0, spacing);

    // ============================================================
    // TIME  (0:00 / 0:00)
    // ============================================================
    lv_obj_t *time_label = lv_label_create(parent);
    lv_obj_set_style_text_color(time_label, lv_color_hex(0x888888), 0);
    lv_obj_set_width(time_label, DISP_HOR_RES - 26);
    lv_obj_set_style_text_align(time_label, LV_TEXT_ALIGN_RIGHT, 0);
    g_now_playing_time_label = time_label;
    {
        char cur_buf[8], tot_buf[8], combined[18];
        format_time_ms(cur_buf, sizeof(cur_buf), 0);
        format_time_ms(tot_buf, sizeof(tot_buf), g_total_duration_ms);
        snprintf(combined, sizeof(combined), "%s / %s", cur_buf, tot_buf);
        lv_label_set_text(time_label, combined);
    }
    lv_obj_align_to(time_label, album_label, LV_ALIGN_OUT_BOTTOM_LEFT, 0, spacing);

    // ============================================================
    // PROGRESS BAR
    // ============================================================
    lv_obj_t *bar = lv_bar_create(parent);
    lv_obj_set_size(bar, DISP_HOR_RES - 26, 8);
    lv_obj_align_to(bar, time_label, LV_ALIGN_OUT_BOTTOM_LEFT, 0, spacing);

    // bar background (translucent so the cassette/art shows through the track)
    lv_obj_set_style_bg_color(bar, lv_color_hex(0xD0D0D0), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(bar, LV_OPA_60, LV_PART_MAIN);

    // highlight fill (translucent too, but kept stronger so progress stays clear)
    lv_obj_set_style_bg_color(bar, highlight_color, LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(bar, LV_OPA_60, LV_PART_INDICATOR);

    lv_bar_set_range(bar, 0, MP3_PROGRESS_BAR_RANGE);
    g_now_playing_bar = bar;
    lv_bar_set_value(bar, 0, LV_ANIM_OFF);
}

static void mp3_message_idle_loop(void)
{
    release_power();
    watchdog_disable();

    while (1) {
        __wfi();
        tight_loop_contents();
    }
}

// Full-screen centered title + wrapped body, replacing the track-list UI. Used
// for the "no music" / "SD error" dead-ends so they read as a proper screen
// rather than a one-line list row. Pair with mp3_message_idle_loop().
static void mp3_show_fullscreen_message(const char *title, const char *body)
{
    lv_obj_t *scr = lv_scr_act();
    lv_obj_clean(scr);   // drop the list + bars (we never return from here)
    lv_obj_set_style_bg_color(scr, lv_color_hex(0x000000), 0);

    lv_obj_t *cont = lv_obj_create(scr);
    lv_obj_set_size(cont, DISP_HOR_RES, DISP_VER_RES);
    lv_obj_center(cont);
    lv_obj_set_style_bg_color(cont, lv_color_hex(0x000000), 0);
    lv_obj_set_style_border_width(cont, 0, 0);
    lv_obj_set_scrollbar_mode(cont, LV_SCROLLBAR_MODE_OFF);

    lv_obj_t *t = lv_label_create(cont);
    lv_obj_set_style_text_font(t, UI_FONT_10, 0);
    lv_obj_set_style_text_color(t, lv_color_hex(0xFFD24A), 0);
    lv_obj_align(t, LV_ALIGN_TOP_MID, 0, 16);
    lv_label_set_text(t, title);

    lv_obj_t *bd = lv_label_create(cont);
    lv_obj_set_style_text_font(bd, UI_FONT_10, 0);
    lv_obj_set_style_text_color(bd, lv_color_white(), 0);
    lv_label_set_long_mode(bd, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(bd, DISP_HOR_RES - 20);
    lv_obj_set_style_text_align(bd, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(bd, LV_ALIGN_CENTER, 0, 4);
    lv_label_set_text(bd, body);

    __atomic_store_n(&show_gui, true, __ATOMIC_RELEASE);
    // Force a synchronous redraw: mp3_message_idle_loop() runs right after this
    // and never pumps lv_timer_handler() again, so a deferred refresh would never
    // fire and the previous frame (the "loading" skeleton) would stick.
    lv_refr_now(NULL);
}

void play_mp3_stream(const char *start_filename) {
    // Create list
    lv_init();

    // DO NOT EVER CHANGE THIS
    // We don't need the lvgl framebuffers for mp3 or imu dash
    // because the fb swaps that mess up lvgl only happen 
    // with gbc gameplay for the triple buffering.
    // But when having the lvgl fb buffers allocated,
    // we waste memory and also crash with malloc failures.
    lvgl_free_buffers();
    // Free the spare GBC frame buffer (~46 KB)
	// front_fb->data = lvgl_fb and write_fb->data = lv_buf1, so those must stay.
	if (free_fb) { free(free_fb); free_fb = NULL; }
    lvgl_fb = front_fb->data;
    lv_buf1 = (lv_color_t *)write_fb->data;

#if USE_I2S_32BIT
    // MUSIC feeds directly from its PCM buffers (i2s_dma_write_direct*), so it
    // never needs the ~48KB SRAM dma_buf the copy-path (game/alarm) uses. Release
    // it here to make room for the SRAM PCM double-buffer allocated per-track in
    // mp3_play_single_track. Silence then streams from the zero word. Game/alarm
    // never enter here, so they keep their dma_buf.
    i2s_release_dma_buf(&i2s_config);
#endif

    // Claim the big persistent buffers NOW. This is the heap at its emptiest in
    // the music app: LVGL's buffers have just been freed, the spare GBC frame
    // buffer is gone, and the 32-bit dma_buf has been released -- and crucially
    // nothing below has allocated yet. Everything after this point (LVGL objects,
    // the track list, the playlist prefetch) is small and fragments only the
    // space ABOVE these blocks. See mp3_reserve_big_buffers().
    mp3_reserve_big_buffers();

    static lv_disp_draw_buf_t draw_buf;
    lv_disp_draw_buf_init(&draw_buf, lv_buf1, NULL, DISP_HOR_RES * LV_BUF_LINES);

    lv_disp_drv_init(&disp_drv);
    disp_drv.hor_res = DISP_HOR_RES;
    disp_drv.ver_res = DISP_VER_RES;
    disp_drv.flush_cb = lvgl_flush_cb;
    disp_drv.draw_buf = &draw_buf;

	lv_disp_t * disp = lv_disp_drv_register(&disp_drv);
	///

    // Create a container to hold UI
	lv_obj_t *cont = lv_obj_create(lv_scr_act());
	lv_obj_set_size(cont, DISP_HOR_RES, DISP_VER_RES);
	lv_obj_center(cont);
    lv_obj_set_style_bg_color(cont, lv_color_hex(0xFFFFFF), 0);  // dark gray background
    lv_obj_set_scrollbar_mode(cont, LV_SCROLLBAR_MODE_OFF);

    lv_obj_set_style_bg_color(lv_scr_act(), lv_color_hex(0xFFFFFF), 0);  // match your container

    // Fresh UI tree: drop background-art handles from any previous music
    // session without lv_obj_del (those objects died with the old screen).
    g_cd_img = NULL; g_cd_frame = -1;
    g_cass_root = NULL; g_cass_packL = g_cass_packR = NULL;
    g_cass_cogL = g_cass_cogR = NULL; g_cass_cog_frame = -1; g_cass_built = false;
    for (int i = 0; i < MP3_MAX_TRACK_MARKERS; i++) g_track_marker_objs[i] = NULL;
    g_track_mark_pending = 0;

    // === Music List ===
    lv_obj_t *list = ui_menu_list_create(cont);

    lv_obj_t *status_label;
    mp3_top_bar = create_top_bar(cont, &status_label);
    update_status_label(status_label);

    // === Bottom hint bar ===
    lv_obj_t *hint_left;
    lv_obj_t *hint_right;
    mp3_bottom_bar = create_mp3_bottom_bar(cont, &hint_left, &hint_right);

    // Skeleton tracks until loaded.
    if (!mp3_playlist_init()) {
        printf("Playlist init failed\n");
        g_track_count = 0;
        mp3_show_fullscreen_message("Out of Memory",
            "Couldn't start the music player. Power off and try again.");
        mp3_message_idle_loop();
    }
    // When the home screen has already prefetched the real playlist, skip the
    // fake "loading" skeleton entirely (and crucially don't overwrite the first
    // VISIBLE_ITEMS real tracks with loading_msgs). The real list is drawn below
    // once resume/settings are read, so playback starts instantly.
    if (!g_playlist_prefetched) {
        // Not prefetched: show the "loading" skeleton while we mount + scan.
        for (uint8_t i = 0; i < VISIBLE_ITEMS; i++) {
            snprintf(g_playlist[i], MP3_MAX_PATH_LEN, "%s", loading_msgs[i]);
        }
        draw_track_list(list, g_playlist, VISIBLE_ITEMS, 0, 0);
        lv_tick_inc(1);
        lv_timer_handler();
    }
    // Prefetched: draw nothing here — the very first thing flushed below is the
    // Now Playing screen, so the user never sees an empty track list flash by.

    sd_card_t *pSD = sd_get_by_num(0);
    FRESULT fr = f_mount(&pSD->fatfs, pSD->pcName, 1);
    if (fr != FR_OK) {
        printf("Mount fail %d\n", fr);
        mp3_show_fullscreen_message("SD Error",
            "Couldn't read the SD card. Reinsert it and power back on.");
        mp3_message_idle_loop();
    }

    watchdog_enable(WATCHDOG_TIMEOUT_MS*2, true); // 4 second timeout, pause-on-debug = true
#if ENABLE_SAVE_ON_POWER_OFF
	hold_power(); // keep power on for saving mp3 state
#endif

    // Load resume info
    memset(&g_resume, 0, sizeof(g_resume));
    g_resume_has_view   = false;
    g_resume_has_screen = false;
    g_resume_has_names  = false;

    static FIL rf;
    static UINT br;
    if (f_open(&rf, RESUME_FILE, FA_READ) == FR_OK) {
        br = 0;
        FRESULT rr = f_read(&rf, &g_resume, sizeof(g_resume), &br);
        // A file written by the old sizeof-based writer is 132 bytes of which
        // only 129 are data; charge it the data length so the version gates
        // below compare like with like.
        if (br == RESUME_LEGACY_PADDED_BYTES) br = RESUME_LEGACY_DATA_BYTES;
        if (rr == FR_OK &&
            br >= RESUME_V1_BYTES &&
            g_resume.magic == RESUME_MAGIC) {

            // A short (v1/v2) file leaves the appended fields zeroed, which is a
            // valid "Songs, empty queue" state -- the flag is what stops the
            // restore from treating that as a saved Songs session and looking
            // for a library it never needs.
            g_resume_has_view   = (br >= RESUME_V3_BYTES);
            g_resume_has_screen = (br >= RESUME_V4_BYTES);
            g_resume_has_names  = (br >= RESUME_V5_BYTES);
            printf("Resume loaded: track=%d pos=%ums view=%s screen=%s\n",
                g_resume.track_index, g_resume.position_ms,
                g_resume_has_view ? "yes" : "no (older file)",
                !g_resume_has_screen  ? "n/a (older file)" :
                g_resume.screen_now_playing ? "now-playing" : "list");
        }
        f_close(&rf);
    }

    // Refresh the jack state BEFORE the settings load, because that load ends in
    // apply_audio_mode() and nothing between boot and here has polled the jack:
    // run_launcher() never calls read_volume(), so headphones_present is still
    // whatever setup_dac() saw at power-on. Plug headphones in at the home screen
    // and apply_audio_mode() used to read a stale "not present", leave the class-D
    // amp powered, and the FIRST PCM buffer -- PCM_FRAME_COUNT frames, ~139ms at
    // 44.1k -- went out the SPEAKER at full pot volume until the playback loop's
    // first read_volume() finally caught up.
    //
    // detect_headphones() rather than read_volume() here on purpose: read_volume's
    // detect is a side effect behind a 100ms static gate (next_hp_us), and this is
    // a precondition for the apply_audio_mode() two lines down -- not something to
    // leave to a timer. read_volume() also wants the OTHER side of the load: its
    // routing block is gated on audio_mode == AUDIO_AUTO, and audio_mode only
    // becomes the SAVED value inside load_mp3_audio_settings(). Hence detect here,
    // read_volume below.
    //
    // The prev inversion is belt-and-braces, NOT the fix: on this path the jack
    // change supplies the AUTO edge by itself (prev is still the boot value). It
    // only matters if something re-runs setup_dac(), which repowers the class-D amp
    // unconditionally -- the case in_game_menu.h / battery.h / bt_stream_dropped()
    // each invert prev for. Nothing here does yet; keep it so that stays true.
    detect_headphones();
    prev_headphones_present = !headphones_present;

    // Load saved MP3 audio settings (gain, speaker gain, EQ, 3D, output mode)
    // EQ is applied later after I2S is set up; all others take effect immediately
    if (!load_mp3_audio_settings(true)) { // SD already mounted
        // If load failed, initialize baseline with current defaults
        mp3_init_saved_settings();
    }

    // Now that audio_mode is the SAVED one, settle routing and map the pot onto
    // the DAC's digital volume through the correct (headphone vs speaker) LUT --
    // all of it before a single sample is queued.
    read_volume();

    // Build playlist from /music, then root fallback — unless the launcher
    // already prefetched it in the background (instant playback path).
    if (g_playlist_prefetched && g_track_count > 0) {
        printf("Playlist prefetched: %d tracks (skipping scan)\n", g_track_count);
        // The background prefetch sorted before mp3.bin was loaded, so it used the
        // default order. Re-apply the sort now that g_music_sort_newest reflects the
        // saved pref (cheap, and a no-op if the prefetch already matched).
        mp3_sort_playlist(NULL);
    } else {
        uint64_t t_scan_start = time_us_64();
        mp3_build_playlist();
        uint64_t t_scan_end = time_us_64();
        printf("Playlist scan: %llu ms for %d tracks\n",
               (unsigned long long)((t_scan_end - t_scan_start) / 1000ULL),
               g_track_count);
    }

    if (g_track_count == 0) {
        printf("No MP3 files found on SD.\n");
        f_unmount(pSD->pcName);
        mp3_show_fullscreen_message("No Music Found",
            "Copy MP3, WAV or FLAC files to the SD card root or the music folder, then power back on.");
        mp3_message_idle_loop();
    }

#if MUSIC_LIB_SELFTEST
    // Phase-1 bench hook: build + dump the Albums/Artists library. Blocks for a
    // full scan on first run, so MUSIC_LIB_SELFTEST must be 0 for normal use.
    lib_selftest();
#endif

    // The saved indices were taken against the playlist of the LAST session;
    // put them back on the same tracks before the view/context restore and the
    // resume block below read any of them.
    mp3_resume_remap_by_name();

    // Songs is the baseline; a saved view/context is layered back on top of it.
    // Both run BEFORE the resume block because shuffle_load_state() validates the
    // saved order against the LIVE context -- restoring the context first is what
    // lets an album's shuffle order survive a power cycle instead of being
    // discarded as "an album order applied to All Songs".
    mp3_ctx_reset();
    mp3_restore_view_ctx();

    // Choose initial track index
    static uint32_t resume_position_ms = 0;

    // Priority: explicit filename → saved resume → default 0
    if (start_filename && start_filename[0] != '\0') {
        for (int i = 0; i < g_track_count; i++) {
            const char *base = basename_from_path(g_playlist[i]);
            if (strcmp(base, start_filename) == 0) {
                current_index = i;
                break;
            }
        }
    }
    else if (g_resume.magic == RESUME_MAGIC &&
            g_resume.track_index >= 0 &&
            g_resume.track_index < g_track_count) {

        current_index        = g_resume.track_index;
        // Consumed ONLY by the M4A resume path (exact PCM-frame seek). MP3 /
        // WAV / FLAC still resume from g_byte_offset and ignore this.
        resume_position_ms   = g_resume.position_ms;
        g_byte_offset        = g_resume.byte_offset;
        g_shuffle_enabled    = g_resume.shuffle;
        g_repeat_mode        = (repeat_mode_t)g_resume.repeat_mode;
        g_manual_track_override = g_resume.manual_override;  // Restore manual override if any

        // Restore the play-next queue, dropping any indices that no longer point
        // at a valid track (the playlist may have changed since last session).
        g_queue_len = 0;
        // Per-entry contexts come back WITH the indices and must stay in lockstep
        // with them, so a dropped entry takes its context with it -- writing them
        // by the file's slot k instead of the surviving g_queue_len would shift
        // every later entry's context onto the wrong track. Cleared first so a
        // v1/v2 file (no contexts) reads as "queued from Songs" throughout, which
        // is exactly the pre-phase-3 behaviour those files were written under.
        memset(g_queue_ctx, 0, sizeof(g_queue_ctx));
        for (uint8_t k = 0; k < g_resume.queue_len && k < MP3_QUEUE_MAX; k++) {
            int qi = g_resume.queue[k];
            if (qi >= 0 && qi < g_track_count) {
                if (g_resume_has_view) {
                    g_queue_ctx[g_queue_len].nav        = g_resume.queue_nav[k];
                    g_queue_ctx[g_queue_len].group_hash = g_resume.queue_hash[k];
                }
                g_queue[g_queue_len++] = qi;
            }
        }

        printf("Resuming track %d at %u ms manual_override=%d queue=%u\n",
            current_index, resume_position_ms, g_manual_track_override, g_queue_len);

        if (g_shuffle_enabled) {
            // Try to restore existing shuffle order from disk
            if (!shuffle_load_state()) {
                // Fallback: build fresh order anchored on current_index
                build_shuffle_order(current_index);
            } else {
                // Shuffle was loaded; now set current position based on whether there's a manual override
                if (g_manual_track_override >= 0 && g_manual_track_override < g_track_count) {
                    // A track was manually selected; use that as current_index
                    // but keep g_true_shuffle_pos intact for after the override
                    current_index = g_manual_track_override;
                    int p = shuffle_pos_of(current_index);
                    if (p >= 0) g_shuffle_pos = p;
                } else {
                    // No manual override. The resumed track_index is what was
                    // ACTUALLY playing at power-off, so trust it and re-anchor the
                    // queue position on it -- do NOT let the persisted position
                    // override the track.
                    //
                    // The two can disagree: playing with shuffle OFF advances
                    // current_index linearly but never touches g_true_shuffle_pos,
                    // so "shuffle off -> skip a few tracks -> shuffle back on ->
                    // power off" saves a track and a position pointing at two
                    // different songs. g_shuffle_needs_rebuild would have fixed it
                    // at the next track change, but it isn't persisted and the
                    // power cycle came first. The position used to win, so every
                    // boot resumed the WRONG song -- and identically every time,
                    // because the stale position never moved.
                    //
                    // When they DO agree (an uninterrupted shuffle session) this
                    // finds i == g_true_shuffle_pos and behaves exactly as before.
                    int p = shuffle_pos_of(current_index);
                    if (p >= 0) {
                        g_true_shuffle_pos = p;
                        g_shuffle_pos      = p;
                    } else {
                        // Resumed track isn't in the order at all (playlist changed
                        // under us). Fall back to the persisted position, which is
                        // at least self-consistent.
                        current_index = g_shuffle_order[g_true_shuffle_pos];
                        g_shuffle_pos = g_true_shuffle_pos;
                    }
                }
            }
        }
    }

    update_mp3_bottom_bar_shuffle_repeat(hint_right, g_repeat_mode, g_shuffle_enabled, false);

    mp3_list_obj = list;
    mp3_status_label_obj = status_label;
    mp3_hint_left_obj  = hint_left;
    mp3_hint_right_obj = hint_right;
    // Come up exactly where you left off (design 4.3). The browsed place is
    // restored whichever screen was up -- that is what makes powering off
    // equivalent to the 7 s auto-swap, which does not disturb it either. Only
    // when there is NO place to restore (a pre-v3 file, a cache too stale to
    // resolve the album, a playlist that shrank past the saved row) does the
    // view fall back to the playing track.
    //
    // WHICH SCREEN is in front is a separate question, and with
    // MP3_RESTORE_LAUNCH_SCREEN off (the default) the answer is always Now
    // Playing -- the good-looking first frame. DOWN still lands you exactly
    // where you were browsing.
    show_now_playing = !(g_resume_land_on_list && g_resume_view_pos_ok);
    if (g_resume_view_pos_ok)
        mp3_view_clamp();                        // re-derive g_selected_file
    else
        mp3_view_show_now_playing(current_index);
    g_now_playing_index = current_index;
    // Refine the restored linear cursor onto the track that is actually about to
    // play. In Songs (the identity context) that IS the resumed index. In a
    // restored group context it agrees with the saved ctx_pos whenever the track
    // is in that group, and leaves the saved value alone when it isn't -- a
    // queued one-off from elsewhere, where the cursor must stay where the
    // CONTEXT was, not follow the track.
    mp3_ctx_sync_pos(current_index);
    // Note: g_queue is left as restored above (empty if there was no resume).

    // Draw the landing screen chosen above, *before* the track is opened, so
    // nothing flashes by first. On Now Playing the title shows the filename and
    // the time 0:00 until the decoder reports ID3 tags/duration, at which point
    // draw_now_playing() runs again with the real metadata.
    //
    // The theme runs for BOTH screens -- it is what sets translucent vs solid
    // bars, the list background and the hint-left text from show_now_playing.
    // The list branch was unreachable at startup before the saved-screen
    // restore, so it used to set only the hint text and get away with it.
    mp3_apply_now_playing_theme();
    if (show_now_playing) draw_now_playing(list);
    else                  mp3_draw_view(list);

    lv_tick_inc(1);
    lv_timer_handler();

    while (1) {
        g_now_playing_index = current_index;
        const char *path = g_playlist[current_index];
        const char *base = basename_from_path(path);

        printf("\n--- Now playing [%d/%d]: %s ---\n",
               current_index + 1, g_track_count, base);

        play_result_t r = mp3_play_single_track(path, resume_position_ms, current_index);

        // Any resume was only for the first track
        resume_position_ms = 0;
        g_byte_offset      = 0;

        // If shuffle toggle happened during this track, rebuild order now
        if (g_shuffle_needs_rebuild) {
            g_shuffle_needs_rebuild = false;
            if (g_shuffle_enabled) {
                build_shuffle_order(current_index);
            } else {
                // Shuffle turned OFF: linear from here. Re-anchor the context
                // cursor on the track that is actually playing, or the first
                // linear next would jump to wherever the cursor was left.
                mp3_ctx_sync_pos(current_index);
            }
        }

        if (r == PLAY_RESULT_STOP) {
            // Stop playback (e.g., future menu/quit)
            break;
        } else if (r == PLAY_RESULT_PREV) {
            // Previous track (linear or shuffled)
            if (g_shuffle_enabled && g_shuffle_order && g_shuffle_n > 0) {
                if (g_manual_track_override >= 0) {
                    // Override playing — return to the pre-override queue track (don't decrement)
                    g_manual_track_override = -1;
                } else {
                    g_true_shuffle_pos--;
                    if (g_true_shuffle_pos < 0)
                        g_true_shuffle_pos = g_shuffle_n - 1;
                }
                if (g_true_shuffle_pos >= g_shuffle_n) g_true_shuffle_pos = 0;
                g_shuffle_pos = g_true_shuffle_pos;
                current_index = g_shuffle_order[g_true_shuffle_pos];
            } else {
                int n = ctx_count();
                if (n > 0) {
                    g_ctx_pos--;
                    if (g_ctx_pos < 0) g_ctx_pos = n - 1;
                    if (g_ctx_pos >= n) g_ctx_pos = n - 1;
                    int t = ctx_track_at(g_ctx_pos);
                    if (t >= 0) current_index = t;
                } else {
                    current_index--;
                    if (current_index < 0)
                        current_index = g_track_count - 1;
                }
            }
            if (show_now_playing) {
                // Follow the playing track ONLY in Songs. In an album/artist
                // view the list is a place the user navigated to; a track change
                // must not drag the selection out of it.
                if (g_view.nav == MP3_NAV_SONGS && !g_view.in_group) {
                    g_view.sel = current_index;
                    mp3_view_sync_selected();
                }
            }

        } else if (r == PLAY_RESULT_NEXT) {
            uint8_t  q_nav  = MP3_NAV_SONGS;
            uint32_t q_hash = 0;
            int q_next = mp3_queue_pop(&q_nav, &q_hash);
            if (q_next >= 0 && q_next < g_track_count) {
                // A "play next" track was queued — play it now, then resume the
                // normal queue afterwards (same one-off override semantics as a
                // manual selection).
                current_index = q_next;
                if (g_shuffle_enabled && g_shuffle_order && g_shuffle_n > 0) {
                    g_manual_track_override = current_index;
                    // A track queued from ANOTHER context isn't in this order at
                    // all; leave the display cursor where it is rather than
                    // snapping it to 0.
                    int p = shuffle_pos_of(current_index);
                    if (p >= 0) g_shuffle_pos = p;
                } else {
                    // Shuffle OFF: the queue moves you to where the track came
                    // from, and the cursor lands on the track itself.
                    mp3_ctx_adopt_queued(q_nav, q_hash, current_index);
                }
            }
            // Next track (context shuffle or linear)
            else if (g_shuffle_enabled && g_shuffle_order && g_shuffle_n > 0) {
                g_manual_track_override = -1;  // Clear override (noop if already -1)
                g_true_shuffle_pos++;
                if (g_true_shuffle_pos >= g_shuffle_n)
                    g_true_shuffle_pos = 0;
                g_shuffle_pos = g_true_shuffle_pos;
                current_index = g_shuffle_order[g_true_shuffle_pos];
            } else {
                int n = ctx_count();
                if (n > 0) {
                    g_ctx_pos++;
                    if (g_ctx_pos >= n) g_ctx_pos = 0;
                    int t = ctx_track_at(g_ctx_pos);
                    if (t >= 0) current_index = t;
                } else {
                    current_index++;
                    if (current_index >= g_track_count)
                        current_index = 0;
                }
            }
            if (show_now_playing) {
                // Follow the playing track ONLY in Songs. In an album/artist
                // view the list is a place the user navigated to; a track change
                // must not drag the selection out of it.
                if (g_view.nav == MP3_NAV_SONGS && !g_view.in_group) {
                    g_view.sel = current_index;
                    mp3_view_sync_selected();
                }
            }

        } else if (r == PLAY_RESULT_SELECTED) {
            // §3.3, the governing rule: an A-tap only rebuilds the shuffle order
            // if it CHANGES the context. Tapping inside the context you are
            // already playing from stays a one-off insert that leaves your order
            // and your place in it alone — which is what this code always did.
            const bool ctx_changed = mp3_ctx_adopt_view();
            current_index = g_selected_file;

            if (g_shuffle_enabled && g_shuffle_order && g_track_count > 0) {
                // Arriving in an album/artist ANCHORS the order on the track
                // you tapped -- by reshuffling it (default), or, with
                // MP3_SHUF_MRU_GROUPS at 1, by restoring that group's remembered
                // order and taking the position. Either way the tap is where the
                // group starts, because the alternative is the hardware bug: a
                // one-off never CONSUMES the tapped track, so on a 7-track album
                // it comes back round within a couple of songs and replays
                // instantly whenever it sat at true_pos + 1 (~1 in 6 in an album,
                // ~1 in 500 in All Songs -- exactly why album shuffle felt broken
                // and All Songs felt fine).
                //
                // Everywhere else -- All Songs, and the context you are already
                // playing from -- the tap stays the ONE-OFF it always was: set
                // the override, leave g_true_shuffle_pos alone, so your run
                // survives the detour. A run of 500 is worth protecting at the
                // price of one repeated track; an album you just walked into has
                // no run of yours in it to protect.
                //
                // An order that was BUILT or POSITIONED here is already anchored
                // on the tap, so it skips the one-off entirely.
                bool anchored = false;

                if (ctx_changed) {
                    if (mp3_shuf_mru_restore()) {
                        // We had shuffled this context before: its order and its
                        // place come back (§3.4).
                        int p = -1;
#if MP3_SHUF_MRU_GROUPS
                        // ...but in a GROUP the remembered place is stale intent
                        // from the last visit, and the tap is fresh intent, so
                        // the tap wins on position.
                        if (!ctx_is_songs()) p = shuffle_pos_of(current_index);
#endif
                        if (p >= 0) {
                            g_true_shuffle_pos      = p;
                            g_shuffle_pos           = p;
                            g_manual_track_override = -1;   // positioned: nothing to return to
                            anchored = true;
                            printf("Context change: restored shuffle over %d track(s), positioned on track %d (pos %d)\n",
                                   g_shuffle_n, current_index, p);
                        } else {
                            // Songs: the remembered place rides through and the
                            // tap plays as a one-off on top, so leaving for an
                            // album and coming back continues where Songs left
                            // off. (Or a group whose tapped track isn't in the
                            // restored order at all -- no honest position, so
                            // fall back to the one-off.)
                            printf("Context change: restored shuffle over %d track(s), true pos %d\n",
                                   g_shuffle_n, g_true_shuffle_pos);
                        }
                    } else {
                        // A group (always, unless MP3_SHUF_MRU_GROUPS), or Songs
                        // with no usable history: reshuffle, anchored on the
                        // tapped track.
                        build_shuffle_order(current_index);
                        anchored = true;
                        printf("Context change: reshuffled over %d track(s) from track %d\n",
                               g_shuffle_n, current_index);
                    }
                }

                if (!anchored) {
                    g_manual_track_override = current_index;
                    // Display cursor only; the true queue position is untouched.
                    const int p = shuffle_pos_of(current_index);
                    if (p >= 0) g_shuffle_pos = p;
                    printf("Manual selection: track %d as override (true position stays at %d)\n",
                           g_manual_track_override, g_true_shuffle_pos);
                }
            } else {
                // Shuffle off: play from the tapped track, in this view's order.
                mp3_ctx_sync_pos(current_index);
            }
        }
        if (!show_now_playing) {
            // A track just changed while browsing the list. Point the
            // now-playing index at the new track and redraw so the markers
            // (play glyph / play-next ">") follow it immediately instead of
            // waiting for the next manual nav.
            g_now_playing_index = current_index;
            update_mp3_bottom_bar_left(mp3_hint_left_obj, g_playlist[current_index]);
            mp3_draw_view(mp3_list_obj);
        } else {
            draw_now_playing(mp3_list_obj);
        }
    }

    mp3_dim_cleanup_on_exit();  // restore brightness if we left while dimmed

    f_unmount(pSD->pcName);
    // If you ever want to free playlist:
    // if (g_playlist) { free(g_playlist); g_playlist = NULL; g_playlist_cap = 0; }
    // if (g_shuffle_order) { psram_free(g_shuffle_order); g_shuffle_order = NULL; g_shuffle_pos = 0; }
}

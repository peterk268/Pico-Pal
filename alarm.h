// ================================================================
// Sunrise Alarm Clock
// ================================================================
// Entry: run_alarm_clock() — triggered when UP is held at boot.
//
// UI:  Black bg, warm amber text.  U/D moves the cursor (wake time, then
//      the settings rows), L/R changes the selected value. A opens the
//      wake time as a drum picker: L/R picks hour/minute/AM-PM, U/D spins
//      it, A/B (or Right past AM/PM) closes. START saves alarm and enters sleep.
//
// Sleep: mirrors sleep_and_shutdown_peripherals() — full shutdown
//        (Core 1/DPI off) — but uses a 60s RTC-check loop instead
//        of light_sleep_loop().
//
// Wake: wakeup_and_start_peripherals() (reused verbatim), then
//       alarm_lvgl_init() to take over the display.
//
// Sunrise (user-set window before the alarm; default 30 min):
//   One continuous gamma ramp over the WHOLE window, landing at full
//   brightness exactly at the alarm time:
//     deep red -> orange -> amber -> warm white -> neutral white,
//   then drifting slightly cool for 5 min past the alarm time.
//   Brightness is driven as backlight x RGB-fill together, so the two
//   stop cancelling each other; below the backlight driver's minimum
//   pulse the fill alone carries the dimming.
//   Button LEDs join for the last quarter, capped below the LCD peak.
//   Sound is a BACKSTOP, not the alarm - see alarm_sound_mode_t.
//   Any button dismisses the sound (the light ramp continues); the
//   whole thing powers off 20 min after the alarm time regardless.
//   Holding any button for 2s turns the alarm off: a real power-off after
//   an RTC wake (BOARD_HAS_RTC_WAKE, switch still OFF), else the system sleep.
// ================================================================

// ── Constants ───────────────────────────────────────────────────

// Alarm PCM buffer placement (mirrors the game's GB_AUDIO_FORCE_PSRAM). Default
// SRAM so the i2s_dma_write copy is SRAM->SRAM (no crackle); force PSRAM via
// ALARM_AUDIO_FORCE_PSRAM to reclaim ~48KB SRAM. Alloc/free MUST match pools
// (SRAM=malloc/free, PSRAM=psram_malloc/psram_free) or the heap corrupts.
#if USE_I2S_32BIT && ALARM_AUDIO_FORCE_PSRAM
#define ALARM_PCM_ALLOC(sz) psram_malloc(sz)
#define ALARM_PCM_FREE(p)   psram_free(p)
#else
#define ALARM_PCM_ALLOC(sz) malloc(sz)
#define ALARM_PCM_FREE(p)   free(p)
#endif

// Bumped when alarm_settings_t grew window_idx/sound_mode: an older file is
// rejected (wrong magic AND wrong size) and the defaults below apply.
#define ALARM_MAGIC          0xA1A4C10Eu
#define ALARM_AUDIO_DIR      "/alarm"
#define ALARM_AUDIO_FILE     "/alarm/dawn.mp3"
#define ALARM_README_PATH    "/alarm/README.txt"
#define ALARM_CHIME_PATH     "/alarm/Chime.mp3"
#define ALARM_CHIME_TMP_PATH "/alarm/Chime.tmp"

#include "alarm_chime.h"   /* built-in wake chime (MP3 bytes), copied to ALARM_CHIME_PATH */

// Dropped into /alarm (at card format + lazily when the folder has no sounds)
// so users discover where the alarm's audio files go without needing screen
// space to explain it. CRLF for Windows Notepad. Mirrors the on-device help
// overlay (SELECT on the alarm screen).
static const char ALARM_README_TEXT[] =
    "PICO-PAL SUNRISE ALARM - SOUNDS\r\n"
    "===============================\r\n"
    "\r\n"
    "Pick sounds on the alarm screen: highlight Sound\r\n"
    "(wake) or Sleep Sound and press A. The list shows\r\n"
    "the built-in sleep noises, every file in this\r\n"
    "/alarm folder, and your music library.\r\n"
    "Supported formats: .mp3, .wav, .flac\r\n"
    "\r\n"
    "1) WAKE SOUND - the BACKSTOP for when the light\r\n"
    "   alone did not wake you. Chime.mp3 is the\r\n"
    "   built-in one. The Sound setting picks when,\r\n"
    "   or whether, it plays:\r\n"
    "     Off     - light only, no sound ever\r\n"
    "     At wake - silent until your alarm time,\r\n"
    "               then fades in  (default)\r\n"
    "     Early   - fades in before your alarm time\r\n"
    "   Any button stops the sound; the light stays.\r\n"
    "\r\n"
    "2) SLEEP SOUND - plays as you fall asleep, for\r\n"
    "   the minutes set on the alarm screen. Ocean\r\n"
    "   waves, pink and brown noise are built in;\r\n"
    "   any file works too.\r\n"
    "\r\n"
    "Tip: gentle, seamless-looping tracks work best.\r\n"
    "Point the screen at your pillow, ~30cm away -\r\n"
    "placement matters more than any other setting.\r\n"
    "On the alarm screen: SELECT = help, START = set.\r\n";

#define ALARM_DEBUG 0

// ── Dawn window ────────────────────────────────
// How long the light ramps for before the alarm time. A user setting (the
// "Sunrise" row) rather than a fixed constant. 30 min is both the commercial
// default (Philips wake-up lights) and what the dawn-simulation literature
// uses — the effective exposure is the last ~30 min of habitual sleep.
#define ALARM_WINDOW_OPT_COUNT   4
#define ALARM_WINDOW_DEFAULT_IDX 2               // -> 30 min
#define ALARM_WINDOW_DEFAULT_MIN 30
static const uint8_t ALARM_WINDOW_OPTS[ALARM_WINDOW_OPT_COUNT] = { 15, 20, 30, 45 };

// Live window length in minutes. Seeded from the SD settings on the normal
// path and from battery-backed RTC SRAM on the crash-resume path, so a resumed
// alarm ramps for the same length as the one that was armed.
#if ALARM_DEBUG
static uint8_t g_alarm_window_min = 4;           // short window: testable in one sitting
#else
static uint8_t g_alarm_window_min = ALARM_WINDOW_DEFAULT_MIN;
#endif

static uint8_t alarm_window_idx_to_min(uint8_t idx) {
    if (idx >= ALARM_WINDOW_OPT_COUNT) idx = ALARM_WINDOW_DEFAULT_IDX;
    return ALARM_WINDOW_OPTS[idx];
}

static uint8_t alarm_window_min_to_idx(uint8_t mins) {
    for (uint8_t i = 0; i < ALARM_WINDOW_OPT_COUNT; i++)
        if (ALARM_WINDOW_OPTS[i] == mins) return i;
    return ALARM_WINDOW_DEFAULT_IDX;
}

// ── Wake sound policy ─────────────────────────
// The light is the alarm; sound is the fallback for when it didn't work. The
// default keeps the entire ramp silent so the body can surface on its own, and
// only fades sound in once the alarm time has passed with nothing pressed.
typedef enum {
    ALARM_SOUND_OFF = 0,      // light only, no sound ever
    ALARM_SOUND_AT_WAKE,      // silent ramp; fades in starting AT the alarm time
    ALARM_SOUND_EARLY,        // fades in over the last minutes BEFORE the alarm
    ALARM_SOUND_MODE_COUNT
} alarm_sound_mode_t;

static alarm_sound_mode_t g_alarm_sound_mode = ALARM_SOUND_AT_WAKE;

// AT_WAKE: seconds from the alarm time to full volume. A swell, not a jolt —
// but it does go to full: an alarm you slept through has to escalate.
#define ALARM_SOUND_FADE_S      90
// EARLY: how long before the alarm time sound starts (and its fade length),
// capped to a third of the window so a short window isn't mostly noise.
#define ALARM_SOUND_EARLY_MAX_S 300

// Everything powers off this long after the alarm time if no button is ever
// pressed. Without it, light-only mode holds a lit panel until the pack is flat.
#define ALARM_AUTO_OFF_S        (20 * 60)
// Holding any button this long turns the alarm off (a tap only silences it).
#define ALARM_HOLD_OFF_US       2000000ull

// Colour keeps drifting cooler for this long past the alarm time. Short
// wavelengths are the alerting ones but the closed eyelid is a red-pass filter
// (~0.3% blue vs ~5.6% red transmission), so blue only earns its place once the
// eyes are actually open — i.e. here, and not one second earlier.
#define ALARM_POSTWAKE_COOL_S   (5 * 60)

// Button LEDs join for the last quarter of the ramp (t on the 0..255 scale),
// capped well below the LCD peak: undiffused point sources at parity with the
// panel read as glare, not daylight. A lit button also says "press me".
#define ALARM_BTN_LED_START_T   191
#define ALARM_BTN_LED_PEAK_PCT  45

// Backlight duty under this lands on the driver's minimum-pulse floor, where
// every level collapses into one indistinguishable glow (learned the hard way
// tuning the display curve). The ramp never goes below it — under this point
// it dims by scaling the RGB fill instead, which has far more room to spare.
#define ALARM_BL_FLOOR          35

// ── On-screen clock ──────────────────────────────────────────────
// Shown from the first second of the ramp so the time is readable without
// reaching for a phone — which would mean a face full of blue light at 5am,
// the exact thing this whole app exists to avoid.
//
// Rendered by LVGL, NOT by writing lvgl_fb directly. That matters for more than
// tidiness: lvgl_flush_cb() waits for vblank before it touches the framebuffer
// and a direct fill does not, so core1 could scan the screen out mid-write. A
// torn solid fill is invisible; torn text is not, which is exactly how the
// first attempt looked. Montserrat 28 was already compiled in for the Steps
// app, so the big clock is free — and a real face beats scaling the 10px one,
// which just smears its 4bpp antialiasing.
#define ALARM_CLOCK_FONT    (UI_FONT_28)  // "10:30 PM" = 125px of 160
#define ALARM_GREET_FONT    LV_FONT_DEFAULT           // Montserrat 10, plenty here
#define ALARM_CLOCK_Y       46      // line box 46..76
#define ALARM_GREET_Y       86      // line box 86..97; the pair centres on ~71
#define ALARM_GREET_TEXT    "Good morning :)"
// Straight RTC read on a timer, like the top bar. An earlier version derived
// the time from the ramp position and applied a periodic minute-offset
// correction — which stepped BACKWARDS (5:22 -> 5:21) whenever a read landed on
// the other side of a minute boundary from the derived value and flipped the
// offset's sign. Bounded read: a wedged I2C bus must never stall the sunrise.
#define ALARM_CLOCK_POLL_US   10000000ull
#define ALARM_CLOCK_READ_TO_US     50000u
// Warm amber for UI text / sleep screen
#define ALARM_COLOR_AMBER    0xFF8C00u
// Color for selected field
#define ALARM_COLOR_SELECT   0x33CC66u
// Color for unselected fields
#define ALARM_COLOR_DIM      0x666666u
// Separator rules, and the red a value turns when its sound file is missing
// (same red the SELECT help overlay uses for "Missing").
#define ALARM_COLOR_RULE     0x3A2A10u
#define ALARM_COLOR_MISSING  0xE85050u

// ── Screen layout (160x144, everything at Montserrat 10) ─────────
// Deliberately one non-scrolling screen: this gets used half-asleep in the
// dark, so every field is visible at once and nothing is behind a scroll.
// The old title and "Wake Up At:" caption were dropped to make room; "Sunrise"
// as the window row's name puts the word back on screen.
//
// The wake time has room above and below for the drum picker's up/down
// chevrons (6px of ink at rows 2..7 of their line). Ink rows, measured from
// the font tables: chevron-up 14..19, digits 23..29, chevron-down 32..37.
#define ALARM_ROW_PAD_X   8
#define ALARM_Y_NOW       2
#define ALARM_Y_CHEV_UP   12
#define ALARM_Y_TIME      21
#define ALARM_Y_CHEV_DN   30
#define ALARM_Y_RULE1     41
#define ALARM_Y_ROW0      46
#define ALARM_ROW_STEP    15
#define ALARM_Y_RULE2     106
#define ALARM_Y_HINT1     114
#define ALARM_Y_HINT2     127
// Wake-time pieces: x offsets of each label's centre from screen centre. The
// chevrons use the same offsets, so they sit centred on their column.
#define ALARM_TIME_DX_HOUR   (-28)
#define ALARM_TIME_DX_COLON  (-8)
#define ALARM_TIME_DX_MIN    8
#define ALARM_TIME_DX_AMPM   32
// Max brightness presets for LEDs during alarm
#define ALARM_BRIGHTNESS_LOW    650u    // 16-bit duty scale (0..MAX_BRIGHTNESS)
#define ALARM_BRIGHTNESS_MEDIUM 2900u
#define ALARM_BRIGHTNESS_HIGH   5760u
#define ALARM_MAX_BRIGHTNESS ALARM_BRIGHTNESS_MEDIUM  // default

// Audio restart resilience: consecutive failed loop-restarts tolerated before
// alarm audio gives up for good. A decode returning 0 frames means EOF, but a
// transient SD hiccup (short read) looks exactly the same — without a retry
// budget one bad read used to tear all audio down permanently (silent alarm).
// Each retry backs off, and the card is remounted halfway through the budget.
#define ALARM_AUDIO_MAX_RETRIES      10
#define ALARM_AUDIO_RETRY_BACKOFF_MS 500u

// ── Data Structures ──────────────────────────────────────────────

typedef struct {
    uint32_t magic;
    uint8_t  hour;                  // 0-23 in 24h; 0xFF = never set
    uint8_t  minute;                // 0-59
    uint8_t  brightness_preset;     // 0=Low, 1=Med, 2=High
    uint8_t  sleep_sound_minutes;   // 0=Off, 5..60 in 5-min steps
    uint8_t  window_idx;            // index into ALARM_WINDOW_OPTS (dawn length)
    uint8_t  sound_mode;            // alarm_sound_mode_t
} alarm_settings_t;

typedef enum {
    ALARM_BRIGHTNESS_PRESET_LOW = 0,
    ALARM_BRIGHTNESS_PRESET_MEDIUM,
    ALARM_BRIGHTNESS_PRESET_HIGH,
    ALARM_BRIGHTNESS_PRESET_COUNT
} alarm_brightness_preset_t;

// U/D walks these in the order they appear on screen, top to bottom. The wake
// time is ONE stop; its hour/minute/AM-PM parts only exist inside the picker.
typedef enum {
    ALARM_FIELD_TIME = 0,
    ALARM_FIELD_WINDOW,
    ALARM_FIELD_SOUND,
    ALARM_FIELD_BRIGHTNESS,
    ALARM_FIELD_SLEEP_SOUND,
    ALARM_FIELD_COUNT
} alarm_field_t;

// The drum picker's columns, left to right.
typedef enum {
    ALARM_PART_HOUR = 0,
    ALARM_PART_MINUTE,
    ALARM_PART_AMPM,
    ALARM_PART_COUNT
} alarm_time_part_t;

// The list uses the device-wide mapping: Up/Down walks the fields, Left/Right
// edits the selected one (settings_app.h, mp3_menu.h, in_game_menu.h).
//
// The wake time is the exception, and it is a VISIBLE one. Two earlier designs
// both failed on it: swapping the axes by region (L/R walked the time line,
// U/D the rows) silently reassigned both buttons as the cursor crossed the
// rule; flattening hour/minute/AM-PM into the U/D list made Down step SIDEWAYS
// along the time line. Both came from the time being three loose fields.
// Now it is one stop, and A opens it as a drum picker — L/R picks the column,
// U/D spins it, like a phone's alarm wheels — announced by chevrons on the
// column and the rest of the screen dimming. A/B, or Right past AM/PM,
// closes it. The wake time is usually set once and left, so the extra press
// is cheap.
typedef struct {
    alarm_field_t     field;
    bool              editing;   // drum picker open (field is ALARM_FIELD_TIME)
    alarm_time_part_t part;      // picker column, while editing
} alarm_cursor_t;

// Hold-to-repeat on whatever axis changes a value, at the launcher's timing.
#define ALARM_REPEAT_DELAY_US   (LAUNCHER_NAV_REPEAT_DELAY_MS  * 1000ull)
#define ALARM_REPEAT_PERIOD_US  (LAUNCHER_NAV_REPEAT_PERIOD_MS * 1000ull)
static alarm_field_t alarm_field_step(alarm_field_t f, int dir) {
    int n = (int)f + dir;
    if (n < 0) n = ALARM_FIELD_COUNT - 1;
    if (n >= ALARM_FIELD_COUNT) n = 0;
    return (alarm_field_t)n;
}

// ── Globals ───────────────────────────────────────────────────────

static volatile bool g_alarm_tick = false;
static volatile bool g_alarm_sw_off = false;   // set by the switch-off IRQ during sleep
static alarm_brightness_preset_t g_alarm_brightness_preset = ALARM_BRIGHTNESS_PRESET_MEDIUM;

// ── Sound choice ─────────────────────────────────────────────────
// What the Sound / Sleep Sound pickers chose (alarm_sounds.h: A on either row).
// Its own file rather than more alarm.bin fields: alarm.bin's size IS its
// version check, and these paths are long. Every place a sound is about to
// PLAY (sleep sound, sunrise) reads it straight off the card, so the
// crash-resume path -- which never runs the alarm screen -- plays the same
// choice. A missing or foreign file means "auto" for both, which is exactly
// how the alarm behaved before the pickers existed:
//   wake  auto = /alarm/dawn.mp3, else the first audio file in /alarm
//   sleep auto = /alarm/whitenoise.{mp3,wav,flac}, else the default noise
// A chosen file that has since gone falls back to auto rather than silence.
#define ALARM_SND_FILE_PATH  SETTINGS_DIR "/alarm_snd.bin"
#define ALARM_SND_MAGIC      0xA15D0001u
#define ALARM_SND_PATH_MAX   272   // "/alarm/" or "music/" + a 255-char LFN + NUL
// The built-in chime has been put on this card once. After that a deleted
// Chime.mp3 stays deleted.
#define ALARM_SND_F_CHIME_SEEDED  0x01u

typedef enum {
    ALARM_SLEEP_AUTO = 0,
    ALARM_SLEEP_FILE,              // alarm_snd_t.sleep
    ALARM_SLEEP_OCEAN,             // built-in noises from here on (alarm_noise_fill)
    ALARM_SLEEP_PINK,
    ALARM_SLEEP_BROWN,
    ALARM_SLEEP_SRC_COUNT
} alarm_sleep_src_t;
// White noise was built and dropped (Peter, 2026-11-20: "sounds really bad").
#define ALARM_SLEEP_FIRST_NOISE  ALARM_SLEEP_OCEAN
#define ALARM_NOISE_COUNT        (ALARM_SLEEP_SRC_COUNT - ALARM_SLEEP_FIRST_NOISE)
// Auto with no whitenoise.* on the card (Peter's pick, 2026-11-20).
#define ALARM_NOISE_DEFAULT      (ALARM_SLEEP_OCEAN - ALARM_SLEEP_FIRST_NOISE)
// Picker rows, in alarm_sleep_src_t order from ALARM_SLEEP_FIRST_NOISE.
static const char *const ALARM_NOISE_NAMES[ALARM_NOISE_COUNT] = {
    "Ocean waves", "Pink noise", "Brown noise",
};

typedef struct {
    uint32_t magic;
    uint8_t  sleep_src;                   // alarm_sleep_src_t
    uint8_t  flags;                       // ALARM_SND_F_*
    uint8_t  reserved[2];
    char     wake[ALARM_SND_PATH_MAX];    // "" = auto
    char     sleep[ALARM_SND_PATH_MAX];   // used when sleep_src == ALARM_SLEEP_FILE
} alarm_snd_t;

// The alarm screen's working copy: the saved choice plus what it resolves to
// on this card. Heap, built by alarm_prepare_sd(); the pickers edit it.
typedef struct {
    alarm_snd_t cfg;
    char        wake_res[ALARM_SND_PATH_MAX];    // "" = nothing to play
    char        sleep_res[ALARM_SND_PATH_MAX];   // file, when sleep_noise < 0
    int8_t      sleep_noise;                     // built-in noise index, or -1 = file
} alarm_snd_state_t;

static alarm_snd_state_t *g_alarm_snd = NULL;
static bool g_alarm_snd_dirty = false;   // a picker changed cfg; B/START save it

// Drive the red values + the SELECT help overlay so a sound that won't play is
// caught before bed, not at dawn.
static bool g_alarm_has_sunrise = false;   // the wake sound resolves to a file
static bool g_alarm_has_sleep   = true;    // false = the CHOSEN sleep file is gone

// ── Settings persistence ─────────────────────────────────────────

static bool alarm_load(alarm_settings_t *out) {
    out->magic  = 0;
    out->hour   = 0xFF;  // sentinel: not set
    out->minute = 0;
    // Defaults for a missing file. An older file fails BOTH the magic and the
    // size check below, so it lands here too rather than loading short garbage.
    out->window_idx = ALARM_WINDOW_DEFAULT_IDX;
    out->sound_mode = (uint8_t)ALARM_SOUND_AT_WAKE;

    FATFS *fs = (FATFS *)calloc(1, sizeof(FATFS));
    FIL   *f  = (FIL *)calloc(1, sizeof(FIL));
    sd_card_t *pSD = sd_get_by_num(0);
    FRESULT fr;
    bool mounted = false;
    bool ok = false;

    if (!fs || !f || !pSD) goto done;
    fr = f_mount(fs, pSD->pcName, 1);
    if (fr != FR_OK) goto done;
    mounted = true;

    fr = f_open(f, ALARM_FILE_PATH, FA_READ);
    if (fr != FR_OK) goto done;

    UINT br;
    alarm_settings_t tmp;
    fr = f_read(f, &tmp, sizeof(tmp), &br);
    f_close(f);

    if (fr != FR_OK || br != sizeof(tmp) || tmp.magic != ALARM_MAGIC) goto done;
    *out = tmp;
    ok = true;

done:
    if (mounted) f_mount(NULL, pSD->pcName, 0);
    if (f) free(f);
    if (fs) free(fs);
    return ok;
}

static bool alarm_find_audio_file(char *out_path, size_t max_len);  // defined below

// Write /alarm/README.txt if it's not already there. Assumes the SD card is
// already mounted; best-effort, failures are non-fatal. FA_CREATE_NEW means an
// existing (possibly user-edited) README is never clobbered. Also used by the
// card-format path in sd_gate.h.
static void alarm_write_readme_mounted(void) {
    f_mkdir(ALARM_AUDIO_DIR);   // FR_EXIST is fine
    FILINFO *fno = (FILINFO *)calloc(1, sizeof(FILINFO));
    if (fno && f_stat(ALARM_README_PATH, fno) == FR_OK) { free(fno); return; }
    if (fno) free(fno);

    FIL *f = (FIL *)calloc(1, sizeof(FIL));
    if (!f) return;
    if (f_open(f, ALARM_README_PATH, FA_WRITE | FA_CREATE_NEW) == FR_OK) {
        UINT bw;
        f_write(f, ALARM_README_TEXT, sizeof(ALARM_README_TEXT) - 1, &bw);
        f_close(f);
    }
    free(f);
}

// A regular file at `path`? Card must be mounted.
static bool alarm_file_exists(const char *path) {
    FILINFO *fno = (FILINFO *)calloc(1, sizeof(FILINFO));
    bool ok = fno && f_stat(path, fno) == FR_OK && !(fno->fattrib & AM_DIR);
    free(fno);
    return ok;
}

// Copy the built-in chime to /alarm/Chime.mp3 unless it's already there. Card
// must be mounted and the CALLER holds power (the format path already does).
// Written under a temporary name and renamed at the end, so a cut-off write
// can never leave a truncated .mp3 for the alarm to find; the .tmp name isn't
// an audio extension, so a stray one is invisible to every scanner. Staged
// through SRAM in 4 KB pieces rather than handing FatFs the flash address:
// a whole-sector write goes from the caller's buffer straight to the SD
// driver's DMA.
static bool alarm_write_chime_mounted(void) {
    f_mkdir(ALARM_AUDIO_DIR);   // FR_EXIST is fine
    if (alarm_file_exists(ALARM_CHIME_PATH)) return true;

    enum { STAGE = 4096 };
    FIL     *f     = (FIL *)calloc(1, sizeof(FIL));
    uint8_t *stage = (uint8_t *)malloc(STAGE);
    bool ok = false;
    if (f && stage && f_open(f, ALARM_CHIME_TMP_PATH, FA_WRITE | FA_CREATE_ALWAYS) == FR_OK) {
        ok = true;
        for (uint32_t off = 0; ok && off < ALARM_CHIME_MP3_LEN; off += STAGE) {
            UINT n = (ALARM_CHIME_MP3_LEN - off < STAGE) ? (UINT)(ALARM_CHIME_MP3_LEN - off) : STAGE;
            UINT bw = 0;
            memcpy(stage, alarm_chime_mp3 + off, n);
            watchdog_update();
            ok = (f_write(f, stage, n, &bw) == FR_OK) && bw == n;
        }
        ok = (f_close(f) == FR_OK) && ok;
        if (ok) ok = (f_rename(ALARM_CHIME_TMP_PATH, ALARM_CHIME_PATH) == FR_OK);
        if (!ok) f_unlink(ALARM_CHIME_TMP_PATH);
        printf("Alarm: built-in chime %s\n", ok ? "written" : "write FAILED");
    }
    free(stage);
    free(f);
    return ok;
}

static void alarm_snd_defaults(alarm_snd_t *s) {
    memset(s, 0, sizeof(*s));
    s->magic = ALARM_SND_MAGIC;
}

// The saved choice, or all-auto when there is none. Card must be mounted.
static void alarm_snd_read_mounted(alarm_snd_t *s) {
    alarm_snd_defaults(s);
    FIL *f = (FIL *)calloc(1, sizeof(FIL));
    if (!f) return;
    if (f_open(f, ALARM_SND_FILE_PATH, FA_READ) == FR_OK) {
        UINT br = 0;
        FRESULT fr = f_read(f, s, sizeof(*s), &br);
        f_close(f);
        if (fr != FR_OK || br != sizeof(*s) || s->magic != ALARM_SND_MAGIC)
            alarm_snd_defaults(s);
    }
    free(f);
    s->wake[ALARM_SND_PATH_MAX - 1]  = '\0';
    s->sleep[ALARM_SND_PATH_MAX - 1] = '\0';
    if (s->sleep_src >= ALARM_SLEEP_SRC_COUNT) s->sleep_src = ALARM_SLEEP_AUTO;
}

// Card must be mounted, /settings may not exist yet.
static bool alarm_snd_write_mounted(const alarm_snd_t *s) {
    f_mkdir(SETTINGS_DIR);
    FIL *f = (FIL *)calloc(1, sizeof(FIL));
    if (!f) return false;
    bool ok = false;
    if (f_open(f, ALARM_SND_FILE_PATH, FA_WRITE | FA_CREATE_ALWAYS) == FR_OK) {
        UINT bw = 0;
        ok = (f_write(f, s, sizeof(*s), &bw) == FR_OK) && bw == sizeof(*s);
        ok = (f_close(f) == FR_OK) && ok;
    }
    free(f);
    return ok;
}

// The file the wake sound will play, into `out`. False = nothing to play.
static bool alarm_resolve_wake_mounted(const alarm_snd_t *s, char *out, size_t len) {
    if (s && s->wake[0] && alarm_file_exists(s->wake)) {
        snprintf(out, len, "%s", s->wake);
        return true;
    }
    return alarm_find_audio_file(out, len);
}

// What the sleep sound will play: a built-in noise index (>= 0), or -1 with
// the file in `out`. Never "nothing" -- the noise is always there.
static int alarm_resolve_sleep_mounted(const alarm_snd_t *s, char *out, size_t len) {
    uint8_t src = s ? s->sleep_src : (uint8_t)ALARM_SLEEP_AUTO;
    if (src >= ALARM_SLEEP_FIRST_NOISE) return (int)src - ALARM_SLEEP_FIRST_NOISE;
    if (src == ALARM_SLEEP_FILE && s->sleep[0] && alarm_file_exists(s->sleep)) {
        snprintf(out, len, "%s", s->sleep);
        return -1;
    }
    // Auto, or a chosen file that has gone: the old fixed name, then the noise.
    static const char *const cands[] = {
        "/alarm/whitenoise.mp3", "/alarm/whitenoise.wav", "/alarm/whitenoise.flac",
    };
    for (size_t i = 0; i < sizeof(cands) / sizeof(cands[0]); i++) {
        if (alarm_file_exists(cands[i])) {
            snprintf(out, len, "%s", cands[i]);
            return -1;
        }
    }
    return ALARM_NOISE_DEFAULT;
}

// Re-derive what the working choice plays (card mounted) and the status flags.
static void alarm_snd_resolve_state(alarm_snd_state_t *st) {
    if (!alarm_resolve_wake_mounted(&st->cfg, st->wake_res, sizeof(st->wake_res)))
        st->wake_res[0] = '\0';
    st->sleep_noise = (int8_t)alarm_resolve_sleep_mounted(&st->cfg, st->sleep_res,
                                                          sizeof(st->sleep_res));
    g_alarm_has_sunrise = (st->wake_res[0] != '\0');
    g_alarm_has_sleep   = !(st->cfg.sleep_src == ALARM_SLEEP_FILE &&
                            strcmp(st->sleep_res, st->cfg.sleep) != 0);
}

// Display names for the help overlay / picker title.
static const char *alarm_snd_wake_name(void) {
    if (!g_alarm_snd || !g_alarm_snd->wake_res[0]) return "none";
    return basename_from_path(g_alarm_snd->wake_res);
}
static const char *alarm_snd_sleep_name(void) {
    if (!g_alarm_snd) return ALARM_NOISE_NAMES[ALARM_NOISE_DEFAULT];
    if (g_alarm_snd->sleep_noise >= 0) return ALARM_NOISE_NAMES[g_alarm_snd->sleep_noise];
    return basename_from_path(g_alarm_snd->sleep_res);
}

// The Sound / Sleep Sound picker. Defined in alarm_sounds.h, which comes after
// archive.h in main.c because the picker's file list IS the Archive scan.
static bool alarm_pick_sound(bool sleep);

// One-shot SD pass at alarm-screen entry: load the sound choice and resolve it
// (red values + help overlay), and stock the card:
//   - the built-in chime goes into /alarm ONCE per card, whatever else is in
//     there (ALARM_SND_F_CHIME_SEEDED in alarm_snd.bin), so a card that already
//     had the user's own sounds still gets it, and a deleted one stays deleted;
//   - the README only into an /alarm with no sounds at all, as before.
static void alarm_prepare_sd(void) {
    g_alarm_has_sunrise = false;
    g_alarm_has_sleep   = true;
    if (!g_alarm_snd) g_alarm_snd = (alarm_snd_state_t *)calloc(1, sizeof(alarm_snd_state_t));
    if (!g_alarm_snd) return;
    alarm_snd_defaults(&g_alarm_snd->cfg);
    g_alarm_snd->sleep_noise = ALARM_NOISE_DEFAULT;

    FATFS *fs = (FATFS *)calloc(1, sizeof(FATFS));
    sd_card_t *pSD = sd_get_by_num(0);
    if (!fs || !pSD) { if (fs) free(fs); return; }
    if (f_mount(fs, pSD->pcName, 1) != FR_OK) { free(fs); return; }

    alarm_snd_read_mounted(&g_alarm_snd->cfg);

    // wake_res doubles as scratch: any audio in /alarm at all?
    bool no_sounds = !alarm_find_audio_file(g_alarm_snd->wake_res, sizeof(g_alarm_snd->wake_res));
    bool seed      = !(g_alarm_snd->cfg.flags & ALARM_SND_F_CHIME_SEEDED);
    if (no_sounds || seed) {
        hold_power();
        if (no_sounds) alarm_write_readme_mounted();
        if (seed && alarm_write_chime_mounted()) {
            // Written to the card now, not with the next save: B without
            // changes doesn't save, and the flag is what stops a re-seed.
            g_alarm_snd->cfg.flags |= ALARM_SND_F_CHIME_SEEDED;
            alarm_snd_write_mounted(&g_alarm_snd->cfg);
        }
        release_power();
    }
    alarm_snd_resolve_state(g_alarm_snd);

    f_mount(NULL, pSD->pcName, 0);
    free(fs);
}

static bool alarm_save(const alarm_settings_t *s) {
    hold_power();
    shutdown_lcd(false, false);

    FATFS *fs = (FATFS *)calloc(1, sizeof(FATFS));
    FIL   *f  = (FIL *)calloc(1, sizeof(FIL));
    FRESULT fr;
    bool ok = false;
    bool mounted = false;

    sd_card_t *pSD = sd_get_by_num(0);
    if (!fs || !f || !pSD) goto done;

    fr = f_mount(fs, pSD->pcName, 1);
    if (fr != FR_OK) goto done;
    mounted = true;

    // Create /settings dir if needed
    f_mkdir(SETTINGS_DIR);

    fr = f_open(f, ALARM_FILE_PATH, FA_WRITE | FA_CREATE_ALWAYS);
    if (fr != FR_OK) goto done;

    UINT bw;
    fr = f_write(f, s, sizeof(*s), &bw);
    f_close(f);
    ok = (fr == FR_OK && bw == sizeof(*s));

    // The pickers' choice rides along on the same mount, only when changed.
    if (g_alarm_snd && g_alarm_snd_dirty &&
        alarm_snd_write_mounted(&g_alarm_snd->cfg)) {
        g_alarm_snd_dirty = false;
    }

done:
    if (mounted) f_mount(NULL, pSD->pcName, 0);
    if (f) free(f);
    if (fs) free(fs);
    start_lcd(false, false);
    release_power();
    return ok;
}

// ── LVGL Initialisation ───────────────────────────────────────────
// Mirrors play_mp3_stream() lines 2839-2863 exactly.

static void alarm_lvgl_init(void) {
    lv_init();

    lvgl_free_buffers();
    if (free_fb) { free(free_fb); free_fb = NULL; }
    lvgl_fb = front_fb->data;
    lv_buf1 = (lv_color_t *)write_fb->data;

    static lv_disp_draw_buf_t draw_buf;
    lv_disp_draw_buf_init(&draw_buf, lv_buf1, NULL, DISP_HOR_RES * LV_BUF_LINES);

    lv_disp_drv_init(&disp_drv);
    disp_drv.hor_res  = DISP_HOR_RES;
    disp_drv.ver_res  = DISP_VER_RES;
    disp_drv.flush_cb = lvgl_flush_cb;
    disp_drv.draw_buf = &draw_buf;
    lv_disp_drv_register(&disp_drv);
}

// ── Solid Color Fill ──────────────────────────────────────────────
// Direct write to lvgl_fb; Core 1 scans it via show_gui=true.
// Uses RGB888 → RGB565 conversion.

static void alarm_fill_screen_rgb(uint8_t r, uint8_t g, uint8_t b) {
    uint16_t c = (uint16_t)(((uint16_t)(r >> 3) << 11) |
                             ((uint16_t)(g >> 2) << 5)  |
                              (uint16_t)(b >> 3));
    for (int y = 0; y < DISP_VER_RES; y++) {
        for (int x = 0; x < DISP_HOR_RES; x++) {
            lvgl_fb[y][x] = c;
        }
    }
}

// ── Alarm UI ──────────────────────────────────────────────────────

// Convert 24h hour to display 12h (1-12)
static uint8_t to_12h(uint8_t h24) {
    uint8_t h = h24 % 12;
    return (h == 0) ? 12 : h;
}

static bool is_pm(uint8_t h24) { return h24 >= 12; }

// Convert 12h display + ampm → 24h
static uint8_t to_24h(uint8_t h12, bool pm) {
    if (!pm)  return (h12 == 12) ? 0  : h12;
    else      return (h12 == 12) ? 12 : (uint8_t)(h12 + 12);
}

// Convert brightness preset to actual value
static uint16_t brightness_preset_to_value(alarm_brightness_preset_t preset) {
    switch (preset) {
        case ALARM_BRIGHTNESS_PRESET_LOW:    return ALARM_BRIGHTNESS_LOW;
        case ALARM_BRIGHTNESS_PRESET_MEDIUM: return ALARM_BRIGHTNESS_MEDIUM;
        case ALARM_BRIGHTNESS_PRESET_HIGH:   return ALARM_BRIGHTNESS_HIGH;
        default:                             return ALARM_BRIGHTNESS_MEDIUM;
    }
}

// Get preset name string
static const char* brightness_preset_name(alarm_brightness_preset_t preset) {
    switch (preset) {
        case ALARM_BRIGHTNESS_PRESET_LOW:    return "Low";
        case ALARM_BRIGHTNESS_PRESET_MEDIUM: return "Medium";
        case ALARM_BRIGHTNESS_PRESET_HIGH:   return "High";
        default:                             return "?";
    }
}

// Short enough for the right-hand value column at Montserrat 10.
static const char* alarm_sound_mode_name(alarm_sound_mode_t m) {
    switch (m) {
        case ALARM_SOUND_OFF:     return "Off";
        case ALARM_SOUND_AT_WAKE: return "At wake";
        case ALARM_SOUND_EARLY:   return "Early";
        default:                  return "?";
    }
}

typedef struct {
    lv_obj_t *cur_time_lbl;
    lv_obj_t *countdown_lbl;   // "Bedtime: 8h 48m", above the button hint
    lv_obj_t *hour_lbl;
    lv_obj_t *colon_lbl;
    lv_obj_t *min_lbl;
    lv_obj_t *ampm_lbl;
    lv_obj_t *chev_up, *chev_dn;   // drum-picker chevrons; hidden in the list
    // Each settings row is a name/value PAIR — name left-aligned, value
    // right-aligned — rather than one padded string. The font is proportional,
    // so a "%-10s" value column visibly drifts from row to row.
    lv_obj_t *window_name, *window_val;
    lv_obj_t *sound_name,  *sound_val;
    lv_obj_t *bright_name, *bright_val;
    lv_obj_t *sleep_name,  *sleep_val;
} alarm_ui_t;

// One settings row: name at the left margin, value at the right.
static void alarm_make_row(lv_obj_t *scr, int y, const char *name,
                           lv_obj_t **name_lbl, lv_obj_t **val_lbl) {
    *name_lbl = lv_label_create(scr);
    lv_label_set_text(*name_lbl, name);
    lv_obj_align(*name_lbl, LV_ALIGN_TOP_LEFT, ALARM_ROW_PAD_X, y);
    *val_lbl = lv_label_create(scr);
    lv_obj_align(*val_lbl, LV_ALIGN_TOP_RIGHT, -ALARM_ROW_PAD_X, y);
}

// Thin separator. remove_style_all first: the default theme would draw this as
// a padded, bordered panel rather than a 1px rule.
static void alarm_make_rule(lv_obj_t *scr, int y) {
    lv_obj_t *r = lv_obj_create(scr);
    lv_obj_remove_style_all(r);
    lv_obj_set_size(r, DISP_HOR_RES - 2 * ALARM_ROW_PAD_X, 1);
    lv_obj_set_style_bg_color(r, lv_color_hex(ALARM_COLOR_RULE), 0);
    lv_obj_set_style_bg_opa(r, LV_OPA_COVER, 0);
    lv_obj_align(r, LV_ALIGN_TOP_MID, 0, y);
}

static uint32_t alarm_row_hex(bool selected) {
    return selected ? ALARM_COLOR_SELECT : ALARM_COLOR_AMBER;
}

static void alarm_row_color(lv_obj_t *a, lv_obj_t *b, uint32_t hex) {
    lv_color_t c = lv_color_hex(hex);
    lv_obj_set_style_text_color(a, c, 0);
    lv_obj_set_style_text_color(b, c, 0);
}

// Value text for the Sleep Sound row. A chosen sleep file that has gone from
// the card (it falls back to auto, so it isn't silent) is flagged by turning
// the value RED rather than appending "(no file)": the suffix no longer
// fits the row now that the name lives in its own left-hand column. The SELECT
// overlay names the missing file; this is just the pointer to it.
static void alarm_set_sleep_value(lv_obj_t *val, uint8_t minutes) {
    if (minutes == 0) lv_label_set_text(val, "Off");
    else              lv_label_set_text_fmt(val, "%u min", minutes);
}

// Same treatment for the wake sound: "At wake" with nothing on the card to
// play is exactly the mistake worth catching before you go to sleep.
static bool alarm_sound_row_missing(void) {
    return (g_alarm_sound_mode != ALARM_SOUND_OFF) && !g_alarm_has_sunrise;
}
static bool alarm_sleep_row_missing(uint8_t minutes) {
    return (minutes > 0) && !g_alarm_has_sleep;
}

static void alarm_update_ui_fields(alarm_ui_t *ui, const alarm_settings_t *s,
                                   const alarm_cursor_t *cur, const rtc_time_t *now);

// One piece of the wake time, centred at its column offset.
static lv_obj_t *alarm_make_time_part(lv_obj_t *scr, int dx) {
    lv_obj_t *l = lv_label_create(scr);
    lv_obj_align(l, LV_ALIGN_TOP_MID, dx, ALARM_Y_TIME);
    return l;
}

static lv_obj_t *alarm_make_chevron(lv_obj_t *scr, const char *sym) {
    lv_obj_t *l = lv_label_create(scr);
    lv_label_set_text(l, sym);
    lv_obj_set_style_text_color(l, lv_color_hex(ALARM_COLOR_SELECT), 0);
    lv_obj_add_flag(l, LV_OBJ_FLAG_HIDDEN);
    return l;
}

static alarm_ui_t alarm_create_ui(const alarm_settings_t *s,
                                   const alarm_cursor_t *cur,
                                   const rtc_time_t *now)
{
    alarm_ui_t ui = {0};

    lv_obj_t *scr = lv_scr_act();
    lv_obj_set_style_bg_color(scr, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_clean(scr);

    // Current RTC time, dim — reference, not a control.
    ui.cur_time_lbl = lv_label_create(scr);
    lv_obj_set_style_text_color(ui.cur_time_lbl, lv_color_hex(ALARM_COLOR_DIM), 0);
    lv_obj_align(ui.cur_time_lbl, LV_ALIGN_TOP_MID, 0, ALARM_Y_NOW);

    // Wake time: one stop in the list, three columns in the picker.
    ui.hour_lbl  = alarm_make_time_part(scr, ALARM_TIME_DX_HOUR);
    ui.colon_lbl = alarm_make_time_part(scr, ALARM_TIME_DX_COLON);
    lv_label_set_text(ui.colon_lbl, ":");
    ui.min_lbl   = alarm_make_time_part(scr, ALARM_TIME_DX_MIN);
    ui.ampm_lbl  = alarm_make_time_part(scr, ALARM_TIME_DX_AMPM);

    ui.chev_up = alarm_make_chevron(scr, LV_SYMBOL_UP);
    ui.chev_dn = alarm_make_chevron(scr, LV_SYMBOL_DOWN);

    alarm_make_rule(scr, ALARM_Y_RULE1);

    // Settings rows, in the same order U/D walks them.
    alarm_make_row(scr, ALARM_Y_ROW0 + 0 * ALARM_ROW_STEP, "Sunrise",
                   &ui.window_name, &ui.window_val);
    alarm_make_row(scr, ALARM_Y_ROW0 + 1 * ALARM_ROW_STEP, "Sound",
                   &ui.sound_name, &ui.sound_val);
    alarm_make_row(scr, ALARM_Y_ROW0 + 2 * ALARM_ROW_STEP, "Brightness",
                   &ui.bright_name, &ui.bright_val);
    alarm_make_row(scr, ALARM_Y_ROW0 + 3 * ALARM_ROW_STEP, "Sleep Sound",
                   &ui.sleep_name, &ui.sleep_val);

    alarm_make_rule(scr, ALARM_Y_RULE2);

    // How much sleep the alarm leaves you, counted from now.
    ui.countdown_lbl = lv_label_create(scr);
    lv_obj_set_style_text_color(ui.countdown_lbl, lv_color_hex(ALARM_COLOR_DIM), 0);
    lv_obj_align(ui.countdown_lbl, LV_ALIGN_TOP_MID, 0, ALARM_Y_HINT1);

    lv_obj_t *hint = lv_label_create(scr);
    lv_label_set_text(hint, "SELECT: help   START: set");
    lv_obj_set_style_text_color(hint, lv_color_hex(ALARM_COLOR_DIM), 0);
    lv_obj_align(hint, LV_ALIGN_TOP_MID, 0, ALARM_Y_HINT2);

    // All text + colour lives in one place so create and update can't drift.
    alarm_update_ui_fields(&ui, s, cur, now);

    lv_tick_inc(1);
    lv_timer_handler();
    __atomic_store_n(&show_gui, true, __ATOMIC_RELEASE);

    return ui;
}

static int alarm_minutes_until(const rtc_time_t *now, uint8_t alarm_h, uint8_t alarm_m);

static void alarm_update_ui_fields(alarm_ui_t *ui,
                                    const alarm_settings_t *s,
                                    const alarm_cursor_t *cur,
                                    const rtc_time_t *now)
{
    bool set = (s->hour != 0xFF);
    if (!set) {
        lv_label_set_text(ui->hour_lbl, "--");
        lv_label_set_text(ui->min_lbl,  "--");
        lv_label_set_text(ui->ampm_lbl, "--");
    } else {
        lv_label_set_text_fmt(ui->hour_lbl, "%02u", to_12h(s->hour));
        lv_label_set_text_fmt(ui->min_lbl,  "%02u", s->minute);
        lv_label_set_text(ui->ampm_lbl, is_pm(s->hour) ? "PM" : "AM");
    }

    lv_label_set_text_fmt(ui->window_val, "%u min", g_alarm_window_min);
    lv_label_set_text(ui->sound_val, alarm_sound_mode_name(g_alarm_sound_mode));
    lv_label_set_text(ui->bright_val, brightness_preset_name(g_alarm_brightness_preset));
    alarm_set_sleep_value(ui->sleep_val, s->sleep_sound_minutes);

    // Wake time: green as a whole when it is the list's selection; in the
    // picker only the column being spun is green, with chevrons above/below.
    bool time_sel = (cur->field == ALARM_FIELD_TIME) && !cur->editing;
    lv_obj_t *parts[ALARM_PART_COUNT] = { ui->hour_lbl, ui->min_lbl, ui->ampm_lbl };
    for (int i = 0; i < ALARM_PART_COUNT; i++) {
        bool sel = time_sel || (cur->editing && cur->part == (alarm_time_part_t)i);
        lv_obj_set_style_text_color(parts[i],
            lv_color_hex(sel ? ALARM_COLOR_SELECT : ALARM_COLOR_AMBER), 0);
    }
    lv_obj_set_style_text_color(ui->colon_lbl,
        lv_color_hex(time_sel ? ALARM_COLOR_SELECT : ALARM_COLOR_AMBER), 0);

    if (cur->editing) {
        static const int part_dx[ALARM_PART_COUNT] = {
            ALARM_TIME_DX_HOUR, ALARM_TIME_DX_MIN, ALARM_TIME_DX_AMPM,
        };
        int dx = part_dx[cur->part];
        lv_obj_align(ui->chev_up, LV_ALIGN_TOP_MID, dx, ALARM_Y_CHEV_UP);
        lv_obj_align(ui->chev_dn, LV_ALIGN_TOP_MID, dx, ALARM_Y_CHEV_DN);
        lv_obj_clear_flag(ui->chev_up, LV_OBJ_FLAG_HIDDEN);
        lv_obj_clear_flag(ui->chev_dn, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(ui->chev_up, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(ui->chev_dn, LV_OBJ_FLAG_HIDDEN);
    }

    if (cur->editing) {
        // Everything outside the picker steps back, so it is obvious the
        // D-pad belongs to the time right now. Missing-file red included:
        // it comes back the moment the picker closes.
        alarm_row_color(ui->window_name, ui->window_val, ALARM_COLOR_DIM);
        alarm_row_color(ui->sound_name,  ui->sound_val,  ALARM_COLOR_DIM);
        alarm_row_color(ui->bright_name, ui->bright_val, ALARM_COLOR_DIM);
        alarm_row_color(ui->sleep_name,  ui->sleep_val,  ALARM_COLOR_DIM);
    } else {
        alarm_row_color(ui->window_name, ui->window_val, alarm_row_hex(cur->field == ALARM_FIELD_WINDOW));
        alarm_row_color(ui->sound_name,  ui->sound_val,  alarm_row_hex(cur->field == ALARM_FIELD_SOUND));
        alarm_row_color(ui->bright_name, ui->bright_val, alarm_row_hex(cur->field == ALARM_FIELD_BRIGHTNESS));
        alarm_row_color(ui->sleep_name,  ui->sleep_val,  alarm_row_hex(cur->field == ALARM_FIELD_SLEEP_SOUND));

        // Applied AFTER the selection colours so a missing sound file still reads as
        // missing on the row you happen to be sitting on.
        if (alarm_sound_row_missing())
            lv_obj_set_style_text_color(ui->sound_val, lv_color_hex(ALARM_COLOR_MISSING), 0);
        if (alarm_sleep_row_missing(s->sleep_sound_minutes))
            lv_obj_set_style_text_color(ui->sleep_val, lv_color_hex(ALARM_COLOR_MISSING), 0);
    }


    if (now && ui->cur_time_lbl) {
        lv_label_set_text_fmt(ui->cur_time_lbl, "Now: %02u:%02u %s",
            to_12h(now->hours), now->minutes,
            is_pm(now->hours) ? "PM" : "AM");
    } else if (ui->cur_time_lbl) {
        lv_label_set_text(ui->cur_time_lbl, "Now: --:-- --");
    }

    // Whole minutes, so it can read up to a minute long — fine for "is this
    // the right morning", which is all it is for.
    if (now && set) {
        int m = alarm_minutes_until(now, s->hour, s->minute);
        if (m >= 60) lv_label_set_text_fmt(ui->countdown_lbl, "Bedtime: %dh %02dm", m / 60, m % 60);
        else         lv_label_set_text_fmt(ui->countdown_lbl, "Bedtime: %dm", m);
    } else {
        lv_label_set_text(ui->countdown_lbl, "");
    }
}

// ── Alarm Sleep Tick Timer ────────────────────────────────────────
// Uses timer_hw->alarm[0] + TIMER0_IRQ_0 (same slot as tick_timer_start_50s
// in battery.h — mutually exclusive by boot path).
//
// The wake cadence is short (ALARM_SLEEP_TICK_S) so we can keep the hardware
// watchdog ALIVE across the overnight sleep: it's petted on every wake, well
// within ALARM_WDT_TIMEOUT_MS, so a wedge (stalled timer, hung bus, fault) turns
// into a reset that the boot-resume path recovers — instead of stranding the
// alarm. The RP2350 watchdog tops out near 16.7s, far under a 60s tick, which is
// why the cadence had to drop. Each wake is sub-millisecond at 20MHz, so the
// extra wakeups cost negligible power.
#define ALARM_SLEEP_TICK_S    4u       // wake/pet cadence during sleep
#define ALARM_WDT_TIMEOUT_MS  12000u   // < RP2350 ~16.7s hw max; >> tick for margin
#define ALARM_RTC_CHECK_TICKS (60u / ALARM_SLEEP_TICK_S)  // RTC secondary ~once/min

static void __isr alarm_tick_irq(void) {
    hw_clear_bits(&timer_hw->intr, 1u << 0);
    g_alarm_tick = true;
    // Re-arm for the next tick.
    timer_hw->alarm[0] = timer_hw->timerawl + ALARM_SLEEP_TICK_S * 1000u * 1000u;
}

static void alarm_tick_start(void) {
    g_alarm_tick = false;
    timer_hw->alarm[0] = timer_hw->timerawl + ALARM_SLEEP_TICK_S * 1000u * 1000u;
    hw_set_bits(&timer_hw->inte, 1u << 0);
    irq_set_exclusive_handler(TIMER0_IRQ_0, alarm_tick_irq);
    irq_set_enabled(TIMER0_IRQ_0, true);
}

static void alarm_tick_stop(void) {
    irq_set_enabled(TIMER0_IRQ_0, false);
    hw_clear_bits(&timer_hw->inte, 1u << 0);
    hw_clear_bits(&timer_hw->intr, 1u << 0);
}

// ── Time Math ─────────────────────────────────────────────────────
// Returns minutes until alarm fires. Wraps through midnight.
// Returns 0 if alarm is now or in the past (within current day).

static int alarm_minutes_until(const rtc_time_t *now, uint8_t alarm_h, uint8_t alarm_m) {
    int now_min   = (int)now->hours * 60 + (int)now->minutes;
    int alarm_min = (int)alarm_h    * 60 + (int)alarm_m;
    int delta = alarm_min - now_min;
    if (delta < 0) delta += 1440;  // wrap through midnight
    return delta;
}

// ── Crash/brownout resume state (battery-backed RTC SRAM) ─────────
// An armed alarm lives only in stack RAM while alarm_sleep_loop runs, so any
// reset (brownout on the deep overnight underclock, a glitch) would silently
// drop it. We mirror "an alarm is pending" into the MCP7940N's VBAT-backed SRAM
// so the boot path can resume it (see alarm_resume_if_pending). The flag is
// cleared on a clean switch-off (= user intent: don't resume) and once the alarm
// actually fires, so it never lingers.
#define ALARM_ARM_MAGIC          0x5Bu   // bumped: struct gained the 3 fields below
#define ALARM_ARM_SRAM_OFFSET    0u
#define ALARM_RESUME_GRACE_MIN   30  // still resume up to this many min past target
#define ALARM_RTC_WAKE_LEAD_S    60u // RTC powers us up this long before the dawn window
#define ALARM_RESUME_MAX_RETRIES 2   // cap crash/brownout re-fires so a dying battery
                                     // (or a recurring fault) can't reset-loop forever

typedef struct __attribute__((packed)) {
    uint8_t  magic;
    uint8_t  armed;         // 1 = pending (not yet fired / not disarmed)
    uint8_t  hour;          // target hour (24h)
    uint8_t  minute;        // target minute
    uint32_t target_epoch;  // absolute fire time (mktime at arm) — gates resume
    uint8_t  retries;       // resume attempts so far (0 on a fresh arm)
    // A resumed sunrise has no SD settings to read (the card isn't mounted on
    // that path), so the three knobs that shape the ramp ride along here. Left
    // out, a crash-resume would silently revert to the compiled-in defaults.
    uint8_t  window_min;        // dawn window length, minutes
    uint8_t  sound_mode;        // alarm_sound_mode_t
    uint8_t  brightness_preset; // alarm_brightness_preset_t
    uint8_t  checksum;      // XOR of the preceding bytes
} alarm_arm_state_t;

static uint8_t alarm_arm_checksum(const alarm_arm_state_t *s) {
    const uint8_t *p = (const uint8_t *)s;
    uint8_t c = 0;
    for (size_t i = 0; i < offsetof(alarm_arm_state_t, checksum); i++) c ^= p[i];
    return c;
}

// Absolute epoch of the next occurrence of alarm_h:alarm_m at/after `now`.
static uint32_t alarm_compute_target_epoch(const rtc_time_t *now,
                                           uint8_t alarm_h, uint8_t alarm_m) {
    struct tm tm_now;
    rtc_to_tm(now, &tm_now);              // normalizes + fills, via mktime
    time_t now_epoch = mktime(&tm_now);
    int mins = alarm_minutes_until(now, alarm_h, alarm_m);   // whole minutes, 0..1439
    // Round `now` down to the minute so the target lands on HH:MM:00.
    return (uint32_t)(now_epoch - (time_t)now->seconds + (time_t)mins * 60);
}

static void alarm_arm_persist(uint8_t hour, uint8_t minute, uint32_t target_epoch) {
    alarm_arm_state_t s = {0};
    s.magic = ALARM_ARM_MAGIC;
    s.armed = 1;
    s.hour = hour;
    s.minute = minute;
    s.target_epoch = target_epoch;
    s.window_min        = g_alarm_window_min;
    s.sound_mode        = (uint8_t)g_alarm_sound_mode;
    s.brightness_preset = (uint8_t)g_alarm_brightness_preset;
    s.checksum = alarm_arm_checksum(&s);
    mcp7940n_sram_write(RTC_I2C_PORT, ALARM_ARM_SRAM_OFFSET, (const uint8_t *)&s, sizeof(s));
}

// Re-persist the armed state with an updated retry count (preserving the rest).
// Used by the resume path to record an attempt BEFORE entering the alarm, so a
// crash during it is counted and ultimately bounded by ALARM_RESUME_MAX_RETRIES.
static void alarm_arm_set_retries(alarm_arm_state_t *s, uint8_t retries) {
    s->retries  = retries;
    s->checksum = alarm_arm_checksum(s);
    mcp7940n_sram_write(RTC_I2C_PORT, ALARM_ARM_SRAM_OFFSET, (const uint8_t *)s, sizeof(*s));
}

// Disarm: zero just the `armed` byte. One short I2C write so it fits the
// switch-off handler's window before Vcc drops. A cleared flag never loads.
static void alarm_arm_clear(void) {
    uint8_t zero = 0;
    mcp7940n_sram_write(RTC_I2C_PORT,
                        ALARM_ARM_SRAM_OFFSET + (uint8_t)offsetof(alarm_arm_state_t, armed),
                        &zero, 1);
#if BOARD_HAS_RTC_WAKE
    // The alarm is over or cancelled, so the RTC must not wake us for it -- and
    // if it already has, this lets go of the rail so the power-off can land.
    // Every path that calls this holds PWR_HOLD, so there is time for it.
    rtc_wake_disarm();
    g_rtc_woke = false;
#endif
}

static bool alarm_arm_load(alarm_arm_state_t *out) {
    if (!mcp7940n_sram_read(RTC_I2C_PORT, ALARM_ARM_SRAM_OFFSET, (uint8_t *)out, sizeof(*out)))
        return false;
    if (out->magic != ALARM_ARM_MAGIC) return false;
    if (out->armed != 1) return false;
    if (out->checksum != alarm_arm_checksum(out)) return false;
    // Normalise the ride-along settings before anything divides by them. The
    // checksum is already verified, so this only ever rewrites a value that was
    // written by an older/odd build, never a corrupt read.
    out->window_min = alarm_window_idx_to_min(alarm_window_min_to_idx(out->window_min));
    if (out->sound_mode >= ALARM_SOUND_MODE_COUNT)
        out->sound_mode = (uint8_t)ALARM_SOUND_AT_WAKE;
    if (out->brightness_preset >= ALARM_BRIGHTNESS_PRESET_COUNT)
        out->brightness_preset = (uint8_t)ALARM_BRIGHTNESS_PRESET_MEDIUM;
    return true;
}

// ── Alarm Sleep Loop ──────────────────────────────────────────────
// Wakes only on a 60s tick. Two independent triggers fire the dawn:
//
//   1. PRIMARY — a monotonic deadline derived from the on-chip timer. We seed
//      it from `mins_until_at_arm` (alarm_minutes_until() evaluated once, from a
//      fresh RTC read, the instant the alarm was armed) and `armed_at`. Because
//      it rides the same hardware timer that wakes us — not the external I2C
//      clock — a frozen or unreadable RTC overnight can no longer strand the
//      alarm (the real-world failure that prompted this).
//
//   2. SECONDARY — a bounded per-tick RTC read. When the clock is healthy this
//      corrects for any tick drift and fires precisely on the minute, and it can
//      only ever trigger the dawn *earlier* than the monotonic deadline, never
//      block it.
//
// If `mins_until_at_arm` is negative (RTC was unreadable at arm time) there is
// no monotonic deadline, so we degrade to best-effort RTC-only polling.
//
// Layer 1 (intent capture): this loop HOLDS the power latch and wakes on a
// GPIO_SW_OUT falling edge, so an intentional switch-off runs through firmware
// (clearing the armed flag) instead of cutting Vcc instantly. A brownout/crash
// never runs that path, so its flag survives and the next boot resumes.
//
// This function manages the power latch AND the watchdog itself: it holds power
// and arms the watchdog (petting on every tick) for the duration, and leaves both
// active on the dawn-exit so the sunrise picks them up with no gap. A clean
// switch-off / the disarm path tears them down. The caller need not touch either.

static void alarm_sw_off_cb(uint gpio, uint32_t events) {
    (void)events;
    if (gpio == GPIO_SW_OUT) g_alarm_sw_off = true;
}

// A session the RTC powered up (BOARD_HAS_RTC_WAKE) starts with the switch
// already OFF, so there "the switch is off" cannot mean "the user just turned it
// off". A switch-off therefore counts only once the switch has been seen ON in
// this session: on a switched-on board that is the same as a plain level check,
// and on an RTC wake it means an on-then-off flip.
static bool s_alarm_sw_seen_on = true;

static bool alarm_switch_turned_off(void) {
    if (gpio_read(GPIO_SW_OUT)) {
        s_alarm_sw_seen_on = true;
        return false;
    }
    return s_alarm_sw_seen_on;
}

// Clean shutdown for an intentional switch-off during the alarm sleep. No SD
// settle needed — the alarm sleep never touches the card. Never returns.
//
// With BOARD_HAS_RTC_WAKE and a wake the RTC is holding but hasn't fired yet,
// switch-off is the "go to deep sleep" gesture: the alarm stays armed (RTC SRAM
// + the RTC's alarm registers), power drops to the ~20 uA off floor, and the RTC
// powers us back up for the dawn. Otherwise — a board without the wire, a wake
// that couldn't be armed, or one that already fired — switch-off means what it
// always has: disarm, so we don't auto-resume.
static void alarm_switch_off_poweroff(void) {
    watchdog_disable();          // we're shutting down — must not reset before the
                                 // disarm write lands (else we'd resume on reboot)
#if BOARD_HAS_RTC_WAKE
    if (rtc_wake_state() == RTC_WAKE_ARMED) {
        printf("Alarm: switch off -> RTC holds the wake, powering down\n");
    } else
#endif
    alarm_arm_clear();
    gpio_set_irq_enabled(GPIO_SW_OUT, GPIO_IRQ_EDGE_FALL, false);
    alarm_tick_stop();
    release_power();
    sleep_ms(100);
    watchdog_reboot(0, 0, 0);    // fallback if Vcc somehow didn't drop
    while (1) tight_loop_contents();
}

static void alarm_sleep_loop(uint8_t alarm_h, uint8_t alarm_m,
                             int mins_until_at_arm, absolute_time_t armed_at) {
    bool have_deadline = (mins_until_at_arm >= 0);
    int  secs_to_window = (mins_until_at_arm - (int)g_alarm_window_min) * 60;
    if (secs_to_window < 0) secs_to_window = 0;

    hold_power();
    g_alarm_sw_off = false;
    gpio_set_irq_enabled_with_callback(GPIO_SW_OUT, GPIO_IRQ_EDGE_FALL, true, &alarm_sw_off_cb);

    // Keep the watchdog alive across the sleep: petted on every (short) tick, so a
    // wedge becomes a reset the boot-resume recovers. Scoped to the sleep only —
    // disabled again at dawn so the sunrise's long blocking audio/SD work (which
    // never ran under the dog) isn't reset out from under it.
    watchdog_enable(ALARM_WDT_TIMEOUT_MS, true);

    alarm_tick_start();
    uint32_t rtc_div = 0;

    while (true) {
        // Checked at the top (incl. first pass) so an already-low switch is caught
        // without waiting a full tick. Never returns.
        if (g_alarm_sw_off || alarm_switch_turned_off()) alarm_switch_off_poweroff();

        __wfi();
        tight_loop_contents();

        if (!g_alarm_tick) continue;   // woke on the switch edge → re-check at top
        g_alarm_tick = false;

        watchdog_update();             // mainline progress → pet the dog
        minimal_battery_monitoring_cb();   // safe-shutdown if critically low (prod)

        // PRIMARY: enough wall time has elapsed since arming. RTC-independent —
        // this is what fires even if the I2C clock dies during the night.
        int64_t elapsed_s = absolute_time_diff_us(armed_at, get_absolute_time()) / 1000000LL;
        if (have_deadline && elapsed_s >= secs_to_window) {
            printf("Alarm: monotonic deadline reached (%llds)\n", (long long)elapsed_s);
            break;
        }

        // SECONDARY (~once a minute): bounded read so a locked bus can't wedge the
        // loop. A failed read simply leaves the monotonic deadline in charge.
        if (++rtc_div >= ALARM_RTC_CHECK_TICKS) {
            rtc_div = 0;
            rtc_time_t now;
            if (mcp7940n_get_time_to(RTC_I2C_PORT, &now, 50000u)) {
                int mins = alarm_minutes_until(&now, alarm_h, alarm_m);
                printf("Alarm: %d min until wake (mono %llds/%ds)\n",
                       mins, (long long)elapsed_s, secs_to_window);
                if (mins <= (int)g_alarm_window_min) break;
            }
        }
    }

    gpio_set_irq_enabled(GPIO_SW_OUT, GPIO_IRQ_EDGE_FALL, false);
    alarm_tick_stop();
    // Dawn reached: power stays HELD and the watchdog stays armed straight through
    // wakeup into the sunrise (which re-affirms both) — no unlatched/unguarded gap,
    // and a switch-off during the sunrise is now handled in firmware there.
}

// ── Color Interpolation ───────────────────────────────────────────
// 3-segment lerp through 4 waypoints over [0,1].
// Fixed-point: frac is 0-255.

typedef struct { uint8_t r, g, b; } rgb_t;

static rgb_t alarm_lerp_color(uint8_t a_r, uint8_t a_g, uint8_t a_b,
                               uint8_t b_r, uint8_t b_g, uint8_t b_b,
                               uint8_t frac)  // 0=all-a, 255=all-b
{
    rgb_t out;
    out.r = (uint8_t)(((uint16_t)a_r * (255u - frac) + (uint16_t)b_r * frac) >> 8);
    out.g = (uint8_t)(((uint16_t)a_g * (255u - frac) + (uint16_t)b_g * frac) >> 8);
    out.b = (uint8_t)(((uint16_t)a_b * (255u - frac) + (uint16_t)b_b * frac) >> 8);
    return out;
}

// ── Dawn curve ────────────────────────────────────────────────────
// One continuous ramp across the whole window. Two things the old three-phase
// version got wrong, both fixed here:
//
//  1. It ramped DUTY linearly. Perceived brightness goes roughly as
//     duty^(1/2.2), so a linear duty ramp spends half its perceptual range in
//     the first ~11% of the window — to a dark-adapted eye that reads as a
//     light switch, not a dawn. Everything below is specified in *perceived*
//     output and gamma-mapped on the way out.
//
//  2. It ramped the backlight and the RGB fill independently, but emitted
//     light is the PRODUCT of the two — (duty/MAX) x luma(fill) — so the early
//     minutes came out far darker than intended and the late ones abrupt. Here
//     one target output is split between them, and that split is also what
//     lets us go dimmer than the backlight driver can resolve: once duty hits
//     ALARM_BL_FLOOR we hold it there and keep dimming with the fill, which in
//     RGB565 still has 32 steps of red underneath.

// (i/16)^2.2 in Q16 — the perceptual->linear map.
static const uint32_t ALARM_GAMMA22_Q16[17] = {
        0,   147,   676,  1648,  3104,  5065,  7575, 10634, 14269,
    18479, 23303, 28737, 34808, 41511, 48858, 56867, 65536
};

static uint32_t alarm_gamma22_q16(uint8_t out) {
    uint32_t i = (uint32_t)out >> 4;          // segment 0..15
    uint32_t f = (uint32_t)out & 0x0Fu;       // position within it
    uint32_t a = ALARM_GAMMA22_Q16[i];
    uint32_t b = ALARM_GAMMA22_Q16[i + 1];
    return a + (((b - a) * f) >> 4);
}

// Waypoints carry HUE at full code value plus the perceived output at that
// point. Brightness lives entirely in `out`, which leaves the fill its whole
// 0..255 range for sub-floor dimming. Real dawn runs red -> orange -> amber ->
// warm white; it does not pass through turquoise, and cyan is precisely the
// band a closed eyelid blocks (~0.3% transmission vs ~5.6% for red), so
// nothing blue appears until after the alarm time — see alarm_postwake_color.
typedef struct { uint8_t t, r, g, b, out; } alarm_dawn_wp_t;

static const alarm_dawn_wp_t ALARM_DAWN_WP[] = {
    {   0, 0xFF, 0x14, 0x00,   0 },   //   0%  ember, still effectively black
    {  51, 0xFF, 0x28, 0x00,   6 },   //  20%  deep red, barely present
    { 115, 0xFF, 0x64, 0x0A,  30 },   //  45%  orange
    { 179, 0xFF, 0xA0, 0x40,  92 },   //  70%  amber
    { 230, 0xFF, 0xDC, 0xA5, 190 },   //  90%  warm white
    { 255, 0xFF, 0xF2, 0xE4, 255 },   // 100%  neutral white, at the alarm time
};
#define ALARM_DAWN_WP_COUNT (sizeof(ALARM_DAWN_WP) / sizeof(ALARM_DAWN_WP[0]))

// RGB565 is what the panel actually shows, so every luminance decision below is
// made on the SNAPPED fill. Deriving duty from the unsnapped one is what made
// the ember visibly dip: the two disagree most exactly where light is scarcest.
static rgb_t alarm_snap565(rgb_t c) {
    c.r = (uint8_t)(c.r & 0xF8u);
    c.g = (uint8_t)(c.g & 0xFCu);
    c.b = (uint8_t)(c.b & 0xF8u);
    return c;
}

// Rec.709 relative luminance of a fill, 0..255. May be 0 (callers guard).
static uint32_t alarm_luma255(uint8_t r, uint8_t g, uint8_t b) {
    return (2126u * (uint32_t)r + 7152u * (uint32_t)g + 722u * (uint32_t)b) / 10000u;
}

// Resolve the ramp at t (0..255) for a given peak duty: hands back the fill to
// paint and the backlight duty to drive.
static void alarm_dawn_point(uint8_t t, uint16_t peak_duty,
                             rgb_t *col, uint16_t *duty)
{
    // Segment containing t, clamped so `b` is always a valid next waypoint.
    size_t i = 0;
    while (i < ALARM_DAWN_WP_COUNT - 2 && t >= ALARM_DAWN_WP[i + 1].t) i++;
    const alarm_dawn_wp_t *a = &ALARM_DAWN_WP[i];
    const alarm_dawn_wp_t *b = &ALARM_DAWN_WP[i + 1];
    uint32_t span = (uint32_t)(b->t - a->t);
    uint8_t  f    = span ? (uint8_t)(((uint32_t)(t - a->t) * 255u) / span) : 255u;

    rgb_t c = alarm_lerp_color(a->r, a->g, a->b, b->r, b->g, b->b, f);
    // Rounded /255 rather than >>8 so the top of the ramp lands on exactly 255
    // (and therefore exactly peak_duty) instead of one short.
    uint32_t out = ((uint32_t)a->out * (255u - f) + (uint32_t)b->out * f + 127u) / 255u;
    if (out > 255u) out = 255u;

    //   emitted = (duty / MAX_BRIGHTNESS) * (luma / 255)
    //   target  = (peak_duty / MAX_BRIGHTNESS) * gamma(out)
    // Work in the (duty x luma255) product, the one currency that survives the
    // split between backlight and fill.
    uint32_t light_q16 = alarm_gamma22_q16((uint8_t)out);
    uint32_t P = (uint32_t)(((uint64_t)peak_duty * (uint64_t)light_q16 * 255ull) >> 16);

    rgb_t    q      = alarm_snap565(c);
    uint32_t luma_q = alarm_luma255(q.r, q.g, q.b);
    uint32_t d      = luma_q ? (P / luma_q) : 0u;

    if (d < (uint32_t)ALARM_BL_FLOOR) {
        // Ember: pin the backlight at the floor and let the fill carry the rest.
        // Driven from the TARGET LUMA (which is monotone in P) rather than from
        // a scale factor: the hue itself brightens as t advances, so a
        // scale-based ember dips, and the moment red falls under one 565 step
        // the panel drops to black outright. Picks the dimmest lattice point
        // that still fits, so the result is a monotone ladder.
        uint32_t want = P / (uint32_t)ALARM_BL_FLOOR;   // fill luminance needed
        rgb_t    best = { 0, 0, 0 };
        for (uint32_t sc = 256u; sc-- > 0u; ) {
            rgb_t cand;
            cand.r = (uint8_t)(((uint32_t)c.r * sc) >> 8);
            cand.g = (uint8_t)(((uint32_t)c.g * sc) >> 8);
            cand.b = (uint8_t)(((uint32_t)c.b * sc) >> 8);
            cand = alarm_snap565(cand);
            if (alarm_luma255(cand.r, cand.g, cand.b) <= want) { best = cand; break; }
        }
        q = best;
        d = (uint32_t)ALARM_BL_FLOOR;
    } else if (d > (uint32_t)peak_duty) {
        d = peak_duty;
    }

    *col  = q;
    *duty = (uint16_t)d;
}

// Emitted light of a resolved ramp point, in the same (duty x luma255) units
// alarm_dawn_point targets. The sunrise loop ratchets on this so the light can
// never step backwards: a sunrise that dims, even for one frame, reads as a
// flicker rather than as dawn.
static uint32_t alarm_emitted(rgb_t col, uint16_t duty) {
    return (uint32_t)duty * alarm_luma255(col.r, col.g, col.b);
}

// Ratchet: emitted light may never step down. alarm_dawn_point is monotone
// in exact arithmetic, but the RGB565 lattice it has to land on is not, and
// one dark frame reads as a flicker rather than as dawn. Shared by the real
// sunrise and the settings-screen preview so the two can't drift apart.
typedef struct {
    bool     have;
    uint32_t emitted;
    rgb_t    col;
    uint16_t duty;
} alarm_ratchet_t;

static void alarm_ratchet_apply(alarm_ratchet_t *r, rgb_t *col, uint16_t *duty) {
    uint32_t emitted = alarm_emitted(*col, *duty);
    if (r->have && emitted < r->emitted) {
        *col = r->col; *duty = r->duty;
    } else {
        r->emitted = emitted;
        r->col = *col; r->duty = *duty;
        r->have = true;
    }
}

// Button-LED level at ramp point t: dark until ALARM_BTN_LED_START_T, then a
// gamma rise to btn_peak at t=255.
static uint16_t alarm_btn_led_at(uint8_t t, uint16_t btn_peak) {
    if (t < ALARM_BTN_LED_START_T) return 0;
    uint8_t bt = (uint8_t)(((uint32_t)(t - ALARM_BTN_LED_START_T) * 255u) /
                           (uint32_t)(255u - ALARM_BTN_LED_START_T));
    return (uint16_t)(((uint64_t)btn_peak * (uint64_t)alarm_gamma22_q16(bt)) >> 16);
}

// Text colour tracks the background rather than being fixed black or white.
// Fixed black would be invisible through the ember minutes, when the fill is
// barely above zero — and the clock was asked for at EVERY point of the ramp.
// Fixed white would make a glowing clock the brightest object on a screen whose
// entire job is to stay dim until dawn, and white is the worst case for dark
// adaptation. So: black once the background can carry it, and otherwise the
// background's own hue lifted to a readable level — which in the early phase
// means a dim red clock, the traditional bedside colour, for the same reason.
static rgb_t alarm_clock_text_color(rgb_t bg) {
    uint32_t l = alarm_luma255(bg.r, bg.g, bg.b);
    if (l >= 90u) { rgb_t k = { 0x00, 0x00, 0x00 }; return k; }
    if (l < 6u)   { rgb_t k = { 0x60, 0x0C, 0x00 }; return k; }  // fill has no hue yet
    uint32_t want = l + 70u;
    if (want > 255u) want = 255u;
    uint32_t sc = (want * 256u) / l;                             // >= 256
    rgb_t k;
    uint32_t r = ((uint32_t)bg.r * sc) >> 8; k.r = (uint8_t)(r > 255u ? 255u : r);
    uint32_t g = ((uint32_t)bg.g * sc) >> 8; k.g = (uint8_t)(g > 255u ? 255u : g);
    uint32_t b = ((uint32_t)bg.b * sc) >> 8; k.b = (uint8_t)(b > 255u ? 255u : b);
    return k;
}

// Past the alarm time the fill drifts from the ramp's warm white toward a
// daylight white. Eyes are open by now, so this is where the short wavelengths
// finally do useful work instead of being filtered out by an eyelid.
static rgb_t alarm_postwake_color(int secs_past) {
    const alarm_dawn_wp_t *end = &ALARM_DAWN_WP[ALARM_DAWN_WP_COUNT - 1];
    rgb_t cool = { 0xE8, 0xF0, 0xFF };
    if (secs_past <= 0) return (rgb_t){ end->r, end->g, end->b };
    if (secs_past >= ALARM_POSTWAKE_COOL_S) return cool;
    uint8_t f = (uint8_t)(((uint32_t)secs_past * 255u) / (uint32_t)ALARM_POSTWAKE_COOL_S);
    return alarm_lerp_color(end->r, end->g, end->b, cool.r, cool.g, cool.b, f);
}

// ── Audio: find first alarm audio file ───────────────────────────

static bool alarm_find_audio_file(char *out_path, size_t max_len) {
    FIL *f = (FIL *)calloc(1, sizeof(FIL));
    DIR *dir = (DIR *)calloc(1, sizeof(DIR));
    FILINFO *fno = (FILINFO *)calloc(1, sizeof(FILINFO));
    bool found = false;
    bool dir_open = false;

    if (!f || !dir || !fno) goto done;

    // Try exact name first
    if (f_open(f, ALARM_AUDIO_FILE, FA_READ) == FR_OK) {
        f_close(f);
        strncpy(out_path, ALARM_AUDIO_FILE, max_len - 1);
        out_path[max_len - 1] = '\0';
        found = true;
        goto done;
    }

    // Scan /alarm/ for first audio file
    if (f_opendir(dir, ALARM_AUDIO_DIR) != FR_OK) goto done;
    dir_open = true;

    while (f_readdir(dir, fno) == FR_OK && fno->fname[0]) {
        watchdog_update();   // /alarm is normally tiny, but nothing stops a big drop
        if (fno->fattrib & AM_DIR) continue;
        if (has_mp3_extension(fno->fname) ||
            has_wav_extension(fno->fname) ||
            has_flac_extension(fno->fname)) {
            snprintf(out_path, max_len, "%s/%s", ALARM_AUDIO_DIR, fno->fname);
            found = true;
            break;
        }
    }

done:
    if (dir_open) f_closedir(dir);
    if (fno) free(fno);
    if (dir) free(dir);
    if (f) free(f);
    return found;
}

// ── PCM ping-pong feed ────────────────────────────────────────────
// Every alarm audio loop (sunrise, sleep sound, picker preview) used to feed
// with i2s_dma_write(), which copies the whole 48 KB buffer into dma_buf AFTER
// the previous transfer drains. At 32-bit that copy sits right at the I2S
// FIFO's ~90 us of slack, so it could open a gap every buffer -- choppy audio
// that the same file never has on a PC. The music app solved this long ago
// with a zero-copy double buffer (i2s_dma_write_direct*: the DMA reads the PCM
// buffer itself); this is the same, with the driver's own SRAM dma_buf as the
// SECOND buffer, so it costs no extra RAM:
//
//   out = alarm_pp_buf(own, flip);   decode into out   alarm_pp_feed(out, &flip);
//
// alarm_pp_feed() waits for the playing buffer to end, then starts `out`
// straight away (a couple of register writes). The next decode then lands in
// the OTHER buffer while `out` plays. Falls back to the copy path if dma_buf
// isn't the PCM size (it always is here: every alarm entry resizes it).
static inline bool alarm_pp_ok(void) {
#if USE_I2S_32BIT
    return i2s_config.dma_buf &&
           i2s_config.dma_trans_count == PCM_FRAME_COUNT * I2S_DMA_WORDS_PER_FRAME;
#else
    return false;   // 16-bit: the copy is ~18 us and was always fine
#endif
}
static inline i2s_sample_t *alarm_pp_buf(i2s_sample_t *own, bool flip) {
    return (flip && alarm_pp_ok()) ? (i2s_sample_t *)i2s_config.dma_buf : own;
}
static inline void alarm_pp_feed(const i2s_sample_t *buf, bool *flip) {
#if USE_I2S_32BIT
    if (alarm_pp_ok()) {
        i2s_dma_write_direct(&i2s_config, buf);
        *flip = !*flip;
        return;
    }
#endif
    i2s_dma_write(&i2s_config, buf);
}

// ── Sunrise Sequence ─────────────────────────────────────────────

static void alarm_sunrise_run(uint8_t alarm_h, uint8_t alarm_m) {
    // Window length in seconds. Clamped: g_alarm_window_min arrives from SD
    // settings or from RTC SRAM, and a zero would divide by zero below.
    int window_s = (int)g_alarm_window_min * 60;
    if (window_s < 60) window_s = ALARM_WINDOW_DEFAULT_MIN * 60;

    // How far into the dawn window we already are — the sleep tick can fire
    // late, and a crash-resume can land anywhere inside the window.
    int elapsed_s = 0;
    {
        rtc_time_t now;
        if (mcp7940n_get_time(RTC_I2C_PORT, &now)) {
            // alarm_minutes_until() counts FORWARD to the next occurrence, so a
            // time already past the alarm comes back as ~1439, not as negative.
            // Clamping that to zero (as this used to) restarted the entire ramp
            // from black — a crash-resume landing after the alarm time would
            // have replayed a full 30-minute sunrise, 30 minutes late.
            int mins_left = alarm_minutes_until(&now, alarm_h, alarm_m);
            int elapsed_min;
            if (mins_left > 720) {
                elapsed_min = (int)g_alarm_window_min + (1440 - mins_left);  // past wake
            } else {
                elapsed_min = (int)g_alarm_window_min - mins_left;
                if (elapsed_min < 0) elapsed_min = 0;
            }
            elapsed_s = elapsed_min * 60;
        }
    }

    // cur_s below is measured from the START of the window, so cur_s == window_s
    // is exactly the alarm time and anything past it is "after wake". Tracked
    // off the monotonic timer: ~200ms per iteration in the quiet phases, paced
    // by the blocking DMA write once audio is running.
    absolute_time_t phase_start = get_absolute_time();

    // ── Setup display ───────────────────────────────────────────
    // alarm_lvgl_init() has already been called by the caller. Start fully
    // dark; the ramp owns the backlight from here on.
    lcd_led_duty_cycle = 0;
    adjust_brightness(GPIO_LCD_LED, &lcd_led_duty_cycle, 0, true, false);
    button_led_duty_cycle = 0;
    adjust_brightness(GPIO_BUTTON_LED, &button_led_duty_cycle, 0, true, false);
    pwr_led_duty_cycle = 0;
    adjust_brightness(GPIO_PWR_LED, &pwr_led_duty_cycle, 0, true, false);

    // ── Sunrise screen (LVGL-owned) ─────────────────────────────
    // Everything from here on goes through lv_timer_handler, so every pixel
    // lands via lvgl_flush_cb and inherits its vblank wait.
    lv_obj_t *scr = lv_scr_act();
    lv_obj_clean(scr);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(scr, lv_color_hex(0x000000), 0);

    lv_obj_t *clock_lbl = lv_label_create(scr);
    lv_obj_set_style_text_font(clock_lbl, ALARM_CLOCK_FONT, 0);
    lv_label_set_text(clock_lbl, "");
    lv_obj_align(clock_lbl, LV_ALIGN_TOP_MID, 0, ALARM_CLOCK_Y);

    lv_obj_t *greet_lbl = lv_label_create(scr);
    lv_obj_set_style_text_font(greet_lbl, ALARM_GREET_FONT, 0);
    lv_label_set_text(greet_lbl, ALARM_GREET_TEXT);
    lv_obj_align(greet_lbl, LV_ALIGN_TOP_MID, 0, ALARM_GREET_Y);

    __atomic_store_n(&show_gui, true, __ATOMIC_RELEASE);

    bool audio_open = false;
    mp3_stream_t *stream = NULL;
    drmp3 *mp3_dec = NULL;
    bool mp3_dec_inited = false;
    drwav *wav_dec = NULL;
    drflac *flac_dec = NULL;
    bool is_wav = false;
    bool is_flac = false;
    i2s_sample_t *pcm_buf = NULL;
    enum { ALARM_AUDIO_PATH_MAX = ALARM_SND_PATH_MAX };   // a music-library path fits
    char *audio_path = (char *)calloc(ALARM_AUDIO_PATH_MAX, sizeof(char));
    bool audio_available = false;
    uint8_t audio_retry = 0;   // consecutive zero-frame reads (reset on healthy decode)
    bool pp_flip = false;      // alarm_pp_*: which buffer the next decode goes to
    // Hold power and arm the watchdog across the ENTIRE sunrise. Holding power
    // means a switch-off now runs through firmware in every phase (not just during
    // audio) so it can disarm + tear down gracefully; the watchdog means a crash/
    // fault anywhere in the sunrise becomes a reset the boot path resumes. So
    // power_held is true from the first iteration.
    bool power_held = true;
    hold_power();
    watchdog_enable(ALARM_WDT_TIMEOUT_MS, true);

    // Mount SD once for potential audio use later
    FATFS *fs_audio = (FATFS *)calloc(1, sizeof(FATFS));
    sd_card_t *pSD = sd_get_by_num(0);

    // ── Main sunrise loop ────────────────────────────────────────
    // The preset sets the PEAK only. The ramp always starts at the backlight
    // driver's floor regardless, so the first minutes look identical on Low,
    // Medium and High and only the destination differs.
    const uint16_t peak_duty = brightness_preset_to_value(g_alarm_brightness_preset);
    const uint16_t btn_peak  = (uint16_t)(((uint32_t)peak_duty * ALARM_BTN_LED_PEAK_PCT) / 100u);

    // When sound may start, relative to the window start, and how long it takes
    // to reach full. EARLY lands on full exactly at the alarm time; AT_WAKE
    // starts there and swells over the following 90s.
    int sound_start_s, sound_fade_s;
    if (g_alarm_sound_mode == ALARM_SOUND_EARLY) {
        int lead = window_s / 3;
        if (lead > ALARM_SOUND_EARLY_MAX_S) lead = ALARM_SOUND_EARLY_MAX_S;
        if (lead < 1) lead = 1;
        sound_start_s = window_s - lead;
        sound_fade_s  = lead;
    } else {
        sound_start_s = window_s;                 // AT_WAKE (unused when OFF)
        sound_fade_s  = ALARM_SOUND_FADE_S;
    }
    const bool sound_enabled = (g_alarm_sound_mode != ALARM_SOUND_OFF);

    // Any button means "I'm awake". It silences the sound but deliberately does
    // NOT stop the ramp — you asked to be woken by a sunrise, so you get the
    // whole sunrise; it just stops nagging. Seeded from the first read so a
    // button still held from the resume-cancel prompt can't count as a press
    // whose release we never observed.
    bool dismissed     = false;
    bool btn_seeded    = false;
    bool prev_released = true;
    uint64_t held_since_us = 0;    // start of the current press; 0 = none
    bool held_off      = false;    // a long hold ended the alarm

    alarm_ratchet_t ratchet = {0};   // see alarm_ratchet_apply

    // Minute-of-day last read off the RTC, or -1 if no read has succeeded yet.
    // A failed read keeps the previous value on screen rather than blanking it.
    int clock_min = -1;
    absolute_time_t next_rtc_read = get_absolute_time();   // fire on the first pass

    // What LVGL is currently showing. Setting the screen background invalidates
    // the WHOLE screen, so it is only touched when the colour genuinely moves —
    // 255 times across the ramp, not five times a second.
    // Which exit we took. The two need genuinely different endings — see the
    // shutdown path at the bottom of this function.
    bool auto_off = false;

    rgb_t    shown_col  = { 0xFF, 0xFF, 0xFF };   // impossible first value
    int      shown_min  = -1;
    uint64_t last_lv_us = time_us_64();

    // Power-off point, T+20 — but never less than 5 min from wherever we came
    // in, so a late resume still gets some light instead of an instant blackout.
    int auto_off_at = window_s + ALARM_AUTO_OFF_S;
    if (auto_off_at < elapsed_s + 300) auto_off_at = elapsed_s + 300;

    while (true) {
        watchdog_update();
        minimal_battery_monitoring_cb();   // safe-shutdown if critically low (prod)

        // User flipped the power switch off. We hold power for the whole sunrise,
        // so Vcc is still up — break out, disarm, and tear down cleanly before
        // releasing the latch (power-switch shutdown path below). On an RTC
        // wake the switch starts off, so that takes an on-then-off flip.
        if (alarm_switch_turned_off()) {
            break;
        }

        // Compute current elapsed seconds from the start of the dawn window.
        int64_t us_elapsed = absolute_time_diff_us(phase_start, get_absolute_time());
        int cur_s = elapsed_s + (int)(us_elapsed / 1000000LL);
        if (cur_s < 0) cur_s = 0;

        // Hard stop well past the alarm time. Light-only mode has no other exit:
        // without this, an alarm you slept through holds a lit panel (and the
        // audio path) until the pack is flat. The floor matters for a late
        // crash-resume: the resume grace (30 min) outlasts this cutoff (20 min),
        // so without it such a boot would power straight back off, looking to
        // the user like the device died rather than like a missed alarm.
        if (cur_s >= auto_off_at) {
            printf("Alarm: auto-off at %ds (wake was %ds)\n", cur_s, window_s);
            auto_off = true;
            break;
        }

        // ── Dismiss ("I'm awake") ─────────────────────────────────
        // Polled at whatever rate the loop runs (5Hz quiet, ~7Hz while the
        // blocking DMA write paces us) — ample for a deliberate press, and the
        // only way out of the alarm that isn't the power switch.
        {
            if (!gpio_read(GPIO_IOX_nINT)) read_io_expander_states(0);
            bool pressed = !gpio_read(IOX_B_START) || !gpio_read(IOX_B_A)    ||
                           !gpio_read(IOX_B_B)     || !gpio_read(IOX_B_UP)   ||
                           !gpio_read(IOX_B_DOWN)  || !gpio_read(IOX_B_LEFT) ||
                           !gpio_read(IOX_B_RIGHT) || !gpio_read(GPIO_B_SELECT);
            if (!btn_seeded) {
                btn_seeded = true;              // whatever is held now doesn't count
            } else if (pressed && prev_released) {
                held_since_us = time_us_64();   // a fresh press starts the hold
                if (!dismissed) {
                    dismissed = true;           // falling edge only
                    printf("Alarm: dismissed at %ds (window %ds)\n", cur_s, window_s);
                }
            }
            if (!pressed) held_since_us = 0;
            prev_released = !pressed;

            // Keep holding = alarm OFF. A tap only silences the sound, since the
            // light is meant to keep going; the hold is the deliberate "I'm up".
            // Ends like auto-off: a real power-off when the switch is off (RTC
            // wake), the system sleep when it is on.
            if (held_since_us && (time_us_64() - held_since_us) >= ALARM_HOLD_OFF_US) {
                printf("Alarm: turned off by a button hold at %ds\n", cur_s);
                held_off = true;
                // Go dark and quiet NOW so the hold visibly worked, then wait
                // for the release: with the switch on this ends in the system
                // sleep, and a still-held button would wake it straight into
                // a reboot -- and on into that button's fast-boot shortcut.
                set_volume(0, 0);
                current_volume_level = 0;
                lcd_led_duty_cycle = 0;
                adjust_brightness(GPIO_LCD_LED, &lcd_led_duty_cycle, 0, true, false);
                button_led_duty_cycle = 0;
                adjust_brightness(GPIO_BUTTON_LED, &button_led_duty_cycle, 0, true, false);
                for (int i = 0; i < 500; i++) {   // <= 10s, then carry on regardless
                    watchdog_update();
                    if (!gpio_read(GPIO_IOX_nINT)) read_io_expander_states(0);
                    if (gpio_read(IOX_B_START) && gpio_read(IOX_B_A)    &&
                        gpio_read(IOX_B_B)     && gpio_read(IOX_B_UP)   &&
                        gpio_read(IOX_B_DOWN)  && gpio_read(IOX_B_LEFT) &&
                        gpio_read(IOX_B_RIGHT) && gpio_read(GPIO_B_SELECT)) break;
                    sleep_ms(20);
                }
                break;
            }
        }

        // ── Wall clock for the on-screen readout ──────────────────
        // One bounded RTC read every 10s, straight to the display.
        if (absolute_time_diff_us(get_absolute_time(), next_rtc_read) <= 0) {
            next_rtc_read = delayed_by_us(get_absolute_time(), ALARM_CLOCK_POLL_US);
            rtc_time_t rt;
            if (mcp7940n_get_time_to(RTC_I2C_PORT, &rt, ALARM_CLOCK_READ_TO_US))
                clock_min = (int)rt.hours * 60 + (int)rt.minutes;
        }

        // ── Light: one ramp across the whole window ────────────────
        {
            rgb_t    col;
            uint16_t duty;
            if (cur_s < window_s) {
                uint8_t t = (uint8_t)(((uint64_t)cur_s * 255ull) / (uint64_t)window_s);
                alarm_dawn_point(t, peak_duty, &col, &duty);

                // Ratchet applies to the RAMP only.
                alarm_ratchet_apply(&ratchet, &col, &duty);
            } else {
                // Past the alarm time: hold the peak and let the white drift
                // cool. Deliberately NOT ratcheted — daylight white is very
                // slightly less luminous than the warm white it comes from, and
                // the ratchet would freeze the drift on its first step.
                col  = alarm_snap565(alarm_postwake_color(cur_s - window_s));
                duty = peak_duty;
            }

            if (col.r != shown_col.r || col.g != shown_col.g || col.b != shown_col.b) {
                shown_col = col;
                lv_obj_set_style_bg_color(scr, lv_color_make(col.r, col.g, col.b), 0);
                rgb_t      tc = alarm_clock_text_color(col);
                lv_color_t lc = lv_color_make(tc.r, tc.g, tc.b);
                lv_obj_set_style_text_color(clock_lbl, lc, 0);
                lv_obj_set_style_text_color(greet_lbl, lc, 0);
            }
            if (clock_min != shown_min) {
                shown_min = clock_min;
                if (clock_min < 0) {
                    lv_label_set_text(clock_lbl, "--:--");
                } else {
                    int h24 = clock_min / 60;
                    int h12 = h24 % 12; if (h12 == 0) h12 = 12;
                    lv_label_set_text_fmt(clock_lbl, "%d:%02d %s", h12, clock_min % 60,
                                          h24 >= 12 ? "PM" : "AM");
                }
                lv_obj_align(clock_lbl, LV_ALIGN_TOP_MID, 0, ALARM_CLOCK_Y);
            }

            if (lcd_led_duty_cycle != duty) {
                lcd_led_duty_cycle = duty;
                adjust_brightness(GPIO_LCD_LED, &lcd_led_duty_cycle, 0, true, false);
            }
        }

        // ── Button LEDs: last quarter only, capped ────────────────
        // Late and well below the LCD peak on purpose: they're undiffused point
        // sources, so at parity with the panel they read as glare rather than
        // daylight. A lit button is also the hint that pressing one dismisses.
        // The PWR LED stays dark throughout — a lone indicator dot by the
        // switch, all glare and no useful illuminance.
        {
            uint16_t btn_target = 0;
            if (cur_s >= window_s) {
                btn_target = btn_peak;
            } else {
                uint8_t t = (uint8_t)(((uint64_t)cur_s * 255ull) / (uint64_t)window_s);
                btn_target = alarm_btn_led_at(t, btn_peak);
            }
            if (button_led_duty_cycle < btn_target) {
                button_led_duty_cycle = btn_target;
                adjust_brightness(GPIO_BUTTON_LED, &button_led_duty_cycle, 0, true, false);
            }
        }

        // Pump LVGL here, AHEAD of the audio block — that block `continue`s on
        // every decode, so anything placed after it runs only in the quiet phases.
        {
            uint64_t now_us = time_us_64();
            lv_tick_inc((uint32_t)((now_us - last_lv_us) / 1000u));
            last_lv_us = now_us;
            lv_timer_handler();
        }

        // ── Sound: the backstop, not the alarm ────────────────────
        // Skipped entirely when the mode is OFF or the user already dismissed,
        // so light-only mode never even mounts the card.
        if (sound_enabled && !dismissed && cur_s >= sound_start_s) {
            if (!audio_open && !audio_available) {
                if (!fs_audio || !audio_path) {
                    audio_open = true;
                }
                // Try to open audio file once
                if (!audio_open && f_mount(fs_audio, pSD->pcName, 1) == FR_OK) {
                    // The picker's choice, read off the card here (not from the
                    // alarm screen) so a crash-resumed sunrise plays it too.
                    alarm_snd_t *snd = (alarm_snd_t *)malloc(sizeof(alarm_snd_t));
                    if (snd) alarm_snd_read_mounted(snd);
                    bool wake_found = alarm_resolve_wake_mounted(snd, audio_path, ALARM_AUDIO_PATH_MAX);
                    free(snd);
                    if (wake_found) {
                        is_wav = has_wav_extension(audio_path);
                        is_flac = has_flac_extension(audio_path);
                        stream = (mp3_stream_t *)malloc(sizeof(mp3_stream_t));
                        if (stream) {
                            memset(stream, 0, sizeof(mp3_stream_t));
                            FRESULT fr2 = f_open(&stream->file, audio_path, FA_READ);
                            if (fr2 == FR_OK) {
                                if (is_wav) {
                                    wav_dec = (drwav *)calloc(1, sizeof(drwav));
                                    if (wav_dec && drwav_init(wav_dec, wav_fatfs_read, wav_fatfs_seek, wav_fatfs_tell, &stream->file, NULL)) {
                                        pcm_buf = (wav_dec->channels <= 2)   // 3+ ch would overrun the stereo buffer
                                                  ? (i2s_sample_t *)ALARM_PCM_ALLOC(PCM_FRAME_COUNT * 2 * sizeof(i2s_sample_t)) : NULL;
                                        if (pcm_buf) {
                                            audio_available = true;
                                            audio_open = true;
                                            set_volume(0, 0);
                                            i2s_set_sample_freq(&i2s_config, wav_dec->sampleRate, false);
                                            printf("Alarm audio open: %s\n", audio_path);
                                        }
                                    }
                                } else if (is_flac) {
                                    flac_dec = drflac_open(flac_fatfs_read, flac_fatfs_seek, flac_fatfs_tell, &stream->file, NULL);
                                    if (flac_dec) {
                                        pcm_buf = (flac_dec->channels <= 2)   // 3+ ch would overrun the stereo buffer
                                                  ? (i2s_sample_t *)ALARM_PCM_ALLOC(PCM_FRAME_COUNT * 2 * sizeof(i2s_sample_t)) : NULL;
                                        if (pcm_buf) {
                                            audio_available = true;
                                            audio_open = true;
                                            set_volume(0, 0);
                                            i2s_set_sample_freq(&i2s_config, flac_dec->sampleRate, false);
                                            printf("Alarm audio open: %s\n", audio_path);
                                        }
                                    }
                                } else {
                                    // dr_mp3 streams straight from SD (no ring buffer).
                                    mp3_dec = (drmp3 *)calloc(1, sizeof(drmp3));
                                    if (mp3_dec && drmp3_init(mp3_dec, mp3_fatfs_read, NULL, NULL, NULL,
                                                   stream, &s_drmp3_alloc)) {
                                        mp3_dec_inited = true;
                                        pcm_buf = (mp3_dec->channels <= 2)   // 3+ ch would overrun the stereo buffer
                                                  ? (i2s_sample_t *)ALARM_PCM_ALLOC(PCM_FRAME_COUNT * 2 * sizeof(i2s_sample_t)) : NULL;
                                        if (pcm_buf) {
                                            audio_available = true;
                                            audio_open = true;
                                            set_volume(0, 0);
                                            i2s_set_sample_freq(&i2s_config, mp3_dec->sampleRate, false);
                                            printf("Alarm audio open: %s\n", audio_path);
                                        }
                                    }
                                }
                            }
                            if (!audio_available) {
                                if (mp3_dec_inited) { drmp3_uninit(mp3_dec); mp3_dec_inited = false; }
                                if (mp3_dec) { free(mp3_dec); mp3_dec = NULL; }
                                if (wav_dec) { drwav_uninit(wav_dec); free(wav_dec); wav_dec = NULL; }
                                if (flac_dec) { drflac_close(flac_dec); flac_dec = NULL; }
                                f_close(&stream->file);
                                free(stream);
                                stream = NULL;
                            }
                        }
                    }
                    if (!audio_available) {
                        f_mount(NULL, pSD->pcName, 0);
                        if (fs_audio) { free(fs_audio); fs_audio = NULL; }
                        if (audio_path) { free(audio_path); audio_path = NULL; }
                        audio_available = false;  // mark as not available to avoid retry
                        audio_open = true;         // suppress future attempts
                        printf("Alarm: no audio file in %s\n", ALARM_AUDIO_DIR);
                    }
                }
            }

            if (audio_available && stream && pcm_buf && (mp3_dec || wav_dec || flac_dec)) {
                // SD is mounted and we're about to start streaming. Latch the
                // power hold so a switch toggle can't cut Vcc mid-f_read; the
                // top-of-loop check handles the graceful exit instead.
                if (!power_held) {
                    hold_power();
                    power_held = true;
                    // One-shot alarm-app memory snapshot (pcm_buf placement + heap).
                    printf("Alarm wake audio: pcm_buf @ %p (%s)\n", (void *)pcm_buf,
                           (((uintptr_t)pcm_buf & 0xFF000000u) == 0x20000000u) ? "SRAM" : "PSRAM");
                    print_mem_stats();
                }
                // Fade in over sound_fade_s, always ending at DAC_MAX_VOL_SPK.
                // The volume knob is deliberately NOT consulted: this only ever
                // plays because the light didn't wake you, so it has to be able
                // to — same reason a phone alarm ignores the media volume.
                int fade_s = cur_s - sound_start_s;
                if (fade_s < 0) fade_s = 0;
                if (fade_s > sound_fade_s) fade_s = sound_fade_s;
                uint8_t vol = (uint8_t)(((uint32_t)fade_s * DAC_MAX_VOL_SPK) /
                                        (uint32_t)sound_fade_s);
                if (vol != current_volume_level) {
                    current_volume_level = vol;
                    set_volume(vol, vol);
                }

                // Decode and play one buffer (~139ms at 44.1kHz), into whichever
                // ping-pong buffer isn't playing (alarm_pp_*: zero-copy feed).
                i2s_sample_t *pcm_out = alarm_pp_buf(pcm_buf, pp_flip);
                uint64_t frames;
                if (!is_wav && !is_flac && !mp3_dec_inited) {
                    // A previous restart attempt tore the decoder down — don't
                    // decode with a dead decoder; route back through the
                    // restart path below.
                    frames = 0;
                } else {
#if USE_I2S_32BIT
                    if (is_wav) {
                        frames = (uint64_t)drwav_read_pcm_frames_s32(wav_dec, PCM_FRAME_COUNT, (drwav_int32 *)pcm_out);
                    } else if (is_flac) {
                        frames = (uint64_t)drflac_read_pcm_frames_s32(flac_dec, PCM_FRAME_COUNT, (drflac_int32 *)pcm_out);
                    } else {
                        frames = (uint64_t)mp3_read_pcm_frames_s32(mp3_dec, PCM_FRAME_COUNT, (int32_t *)pcm_out);
                    }
#else
                    if (is_wav) {
                        frames = (uint64_t)drwav_read_pcm_frames_s16(wav_dec, PCM_FRAME_COUNT, pcm_out);
                    } else if (is_flac) {
                        frames = (uint64_t)drflac_read_pcm_frames_s16(flac_dec, PCM_FRAME_COUNT, (drflac_int16 *)pcm_out);
                    } else {
                        frames = (uint64_t)drmp3_read_pcm_frames_s16(mp3_dec, PCM_FRAME_COUNT, pcm_out);
                    }
#endif
                }
                if (frames == 0) {
                    // With direct blocking SD reads a 0-frame decode means true
                    // EOF (or an SD read error) for every format — restart the
                    // file from the top.
                    audio_retry++;
                    if (audio_retry > ALARM_AUDIO_MAX_RETRIES) {
                        printf("Alarm audio: giving up after %d failed restarts\n",
                               ALARM_AUDIO_MAX_RETRIES);
                        if (mp3_dec_inited) { drmp3_uninit(mp3_dec); mp3_dec_inited = false; }
                        if (mp3_dec) { free(mp3_dec); mp3_dec = NULL; }
                        if (wav_dec) { drwav_uninit(wav_dec); free(wav_dec); wav_dec = NULL; }
                        if (flac_dec) { drflac_close(flac_dec); flac_dec = NULL; }
                        f_close(&stream->file);
                        free(stream);
                        stream = NULL;
                        ALARM_PCM_FREE(pcm_buf);
                        pcm_buf = NULL;
                        f_mount(NULL, pSD->pcName, 0);
                        if (fs_audio) { free(fs_audio); fs_audio = NULL; }
                        if (audio_path) { free(audio_path); audio_path = NULL; }
                        audio_available = false;
                        audio_open = true;
                        continue;
                    }
                    if (audio_retry > 1) {
                        // The previous restart didn't produce audio, so this is
                        // an SD hiccup, not a normal loop-around. Back off to
                        // give the card time to recover (the 12s watchdog is
                        // petted at the top of every iteration).
                        printf("Alarm audio: restart retry %d/%d\n",
                               audio_retry, ALARM_AUDIO_MAX_RETRIES);
                        sleep_ms(ALARM_AUDIO_RETRY_BACKOFF_MS);
                        if (!is_wav && !is_flac &&
                            audio_retry == ALARM_AUDIO_MAX_RETRIES / 2) {
                            // Halfway through the budget: stronger reset —
                            // remount the card and reopen the file.
                            f_close(&stream->file);
                            f_mount(NULL, pSD->pcName, 0);
                            if (f_mount(fs_audio, pSD->pcName, 1) != FR_OK ||
                                f_open(&stream->file, audio_path, FA_READ) != FR_OK) {
                                printf("Alarm audio: SD remount failed\n");
                                continue;   // keep burning retries until the cap
                            }
                            printf("Alarm audio: SD remounted\n");
                        }
                    }

                    if (is_wav) {
                        drwav_seek_to_pcm_frame(wav_dec, 0);
                        continue;
                    }
                    if (is_flac) {
                        drflac_seek_to_pcm_frame(flac_dec, 0);
                        continue;
                    }
                    // MP3: rewind and re-init the decoder
                    FRESULT fr_seek = f_lseek(&stream->file, 0);
                    if (fr_seek != FR_OK) {
                        printf("Alarm audio: f_lseek failed (%d)\n", (int)fr_seek);
                        continue;   // retried (or eventually abandoned) above
                    }
                    stream->eof = false;
                    if (mp3_dec_inited) {
                        drmp3_uninit(mp3_dec);
                        mp3_dec_inited = false;
                    }
                    memset(mp3_dec, 0, sizeof(*mp3_dec));
                    if (!drmp3_init(mp3_dec, mp3_fatfs_read, NULL, NULL, NULL,
                                    stream, &s_drmp3_alloc)) {
                        printf("Alarm audio: drmp3 re-init failed\n");
                        continue;   // decoder is down; guard above routes back here
                    }
                    mp3_dec_inited = true;
                    continue;  // skip i2s write this iteration
                }
                audio_retry = 0;   // healthy decode → reset the retry budget
                uint8_t ch = is_wav ? (uint8_t)wav_dec->channels : (is_flac ? (uint8_t)flac_dec->channels : (uint8_t)mp3_dec->channels);
                mp3_pcm_mono_to_stereo(pcm_out, frames, ch);   // buffer is stereo from here on
                mp3_zero_pcm_tail(pcm_out, frames, PCM_FRAME_COUNT, 2);
                alarm_pp_feed(pcm_out, &pp_flip);
                // DMA write blocks ~139ms — that's our update rate during audio phase
                continue;  // skip the sleep_ms below when audio is running
            }
        }

        // Dismissed mid-playback: drop the DAC now. The decoder is left open
        // (teardown happens on the way out) but simply stops being fed, so the
        // loop falls back to the quiet 200ms cadence below.
        if (dismissed && current_volume_level != 0) {
            current_volume_level = 0;
            set_volume(0, 0);
        }

        // Non-audio phases: sleep 200ms between updates
        sleep_ms(200);
    }

    // ── Shutdown path ─────────────────────────────────────────────
    // Two exits, and they need genuinely different endings:
    //
    //   switch-off — the user flipped GPIO_SW_OUT. The rail is an OR of that
    //                switch and our hold, so dropping the hold really does cut
    //                Vcc; the watchdog_reboot at the very end is only a fallback
    //                for a switch that bounced back on.
    //   auto-off   — nobody home, and the switch is still ON. Dropping the hold
    //                does NOT cut power here (the switch is still holding the
    //                rail), so this used to fall through to that fallback and
    //                REBOOT the device — the reported bug. It hands off to the
    //                normal system sleep instead.
    //
    // Either way there's no point freeing structs / uninit-ing decoders: disarm
    // (the alarm has run — it must never auto-resume), stop the watchdog, fade
    // the DAC so it doesn't pop, unmount the SD.
    watchdog_disable();
    alarm_arm_clear();
    set_volume(0, 0);
    current_volume_level = 0;

#if ENABLE_SDCARD
    // The stream was read-only so there's nothing dirty to flush, but
    // unmount anyway for symmetry / future-proofing if writes ever get added.
    // EOF-retry / no-file-found paths already unmounted and cleared audio_available.
    if (audio_available) f_mount(NULL, pSD->pcName, 0);
#endif

    // After an RTC wake the switch can still be OFF at auto-off. Then only our
    // hold (and the RTC latch alarm_arm_clear() just dropped) keeps the rail up,
    // so the switch-off ending below really is a power-off -- take it.
    if ((auto_off || held_off) && gpio_read(GPIO_SW_OUT)) {
        // Our LEDs, our job to put them out: the sleep parks core0 with whatever
        // was left lit still lit.
        lcd_led_duty_cycle = 0;
        adjust_brightness(GPIO_LCD_LED, &lcd_led_duty_cycle, 0, true, false);
        button_led_duty_cycle = 0;
        adjust_brightness(GPIO_BUTTON_LED, &button_led_duty_cycle, 0, true, false);
        pwr_led_duty_cycle = 0;
        adjust_brightness(GPIO_PWR_LED, &pwr_led_duty_cycle, 0, true, false);
        alarm_fill_screen_rgb(0, 0, 0);

        // The standard system sleep: tears down BT / LCD / audio and underclocks,
        // then light_sleep_loop() releases the power hold and disables the
        // watchdog itself and parks core0 until a button, the IOX, or the switch
        // wakes it. Returns only once woken.
        sleep_and_shutdown_peripherals();

        // Woken — or the switch went off, in which case Vcc is already on its way
        // down and this never finishes. The alarm session is over and there's no
        // UI left to return to, so come up as a normal boot rather than resuming
        // a sunrise that already ended. The armed flag was cleared above, so the
        // boot path won't try to resume it.
        watchdog_reboot(0, 0, 0);
        while (1) tight_loop_contents();
    }

#if ENABLE_SDCARD
    sd_settle_for_power_off(); // let the card finish committing before Vcc drops
#endif
    release_power();

    // Fallback if Vcc somehow didn't drop (e.g. switch bounced back on).
    sleep_ms(100);
    watchdog_reboot(0, 0, 0);
}

// ── Built-in sleep noise ──────────────────────────────────────────
// Generated, not played from a file: zero flash, no SD reads all night, and no
// loop seam (a file loop re-inits the MP3 decoder at every wrap, which leaves a
// small gap -- the one thing a noise bed must not have). Each channel runs its
// own generator, so stereo is decorrelated and sounds wide on headphones.
//
//   ocean  brown body crossfading to pink "spray" under a slow swell: each
//          wave gets a random 7-12 s period and 0.6-1.0 height, rising over
//          the first 40% and receding over the rest  (the default)
//   pink   Paul Kellet's refined filter on white noise (-3 dB/octave)
//   brown  leaky integrator (-6 dB/octave)
// (Plain white noise was dropped: too harsh.)
//
// All three go through a 120 Hz high-pass: below that the small speaker only
// spends excursion and headroom. Gains put every type at -18 dBFS RMS (ocean
// -2 dB lower: its crests are tall), so the volume knob means the same thing
// whichever is picked. The gains and the biquad come out of
// assets/alarm_sound/make_alarm_sounds.py, which runs the same recurrences and
// renders noise_*.wav previews -- change one side, re-run, keep them in step.
#define ALARM_NOISE_RATE        44100u
#define ALARM_NOISE_GAIN_PINK   0.135392f
#define ALARM_NOISE_GAIN_BROWN  0.068390f
#define ALARM_NOISE_GAIN_OCEAN  1.525540f   // 1.920515 measured, -2 dB
#define ALARM_NOISE_BROWN_LEAK  0.9985f
#define ALARM_NOISE_HP_B0       0.987983304f   // 2nd-order Butterworth HP, 120 Hz @ 44.1 kHz
#define ALARM_NOISE_HP_B1      (-1.975966608f)
#define ALARM_NOISE_HP_B2       0.987983304f
#define ALARM_NOISE_HP_A1      (-1.975822202f)
#define ALARM_NOISE_HP_A2       0.976111014f

typedef struct {
    float pk[7];        // Kellet pink filter state
    float brown;
    float hz1, hz2;     // high-pass, transposed direct form II
} alarm_noise_ch_t;

typedef struct {
    int              type;          // index into ALARM_NOISE_NAMES
    uint32_t         rng;
    alarm_noise_ch_t ch[2];
    uint32_t         wave_len, wave_pos;   // ocean swell
    float            wave_h;
} alarm_noise_t;

static inline float alarm_noise_rand01(uint32_t *s) {
    uint32_t x = *s;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    *s = x;
    return (float)(x >> 8) * (1.0f / 16777216.0f);
}

static void alarm_noise_new_wave(alarm_noise_t *n) {
    float period = 7.0f + 5.0f * alarm_noise_rand01(&n->rng);
    n->wave_len = (uint32_t)(period * (float)ALARM_NOISE_RATE);
    n->wave_pos = 0;
    n->wave_h   = 0.6f + 0.4f * alarm_noise_rand01(&n->rng);
}

static void alarm_noise_init(alarm_noise_t *n, int type) {
    memset(n, 0, sizeof(*n));
    n->type = (type >= 0 && type < ALARM_NOISE_COUNT) ? type : ALARM_NOISE_DEFAULT;
    n->rng  = (uint32_t)time_us_64() | 1u;   // any non-zero seed
    alarm_noise_new_wave(n);
}

static inline float alarm_noise_pink(alarm_noise_ch_t *c, float w) {
    float *b = c->pk;
    b[0] = 0.99886f * b[0] + w * 0.0555179f;
    b[1] = 0.99332f * b[1] + w * 0.0750759f;
    b[2] = 0.96900f * b[2] + w * 0.1538520f;
    b[3] = 0.86650f * b[3] + w * 0.3104856f;
    b[4] = 0.55000f * b[4] + w * 0.5329522f;
    b[5] = -0.7616f * b[5] - w * 0.0168980f;
    float p = b[0] + b[1] + b[2] + b[3] + b[4] + b[5] + b[6] + w * 0.5362f;
    b[6] = w * 0.115926f;
    return p;
}

// Fill `frames` interleaved stereo frames. Returns frames (always all of them).
static uint32_t alarm_noise_fill(alarm_noise_t *n, i2s_sample_t *out, uint32_t frames) {
#if USE_I2S_32BIT
    const float full = 2147483647.0f;
#else
    const float full = 32767.0f;
#endif
    const int kind = n->type + ALARM_SLEEP_FIRST_NOISE;
    for (uint32_t f = 0; f < frames; f++) {
        float env = 1.0f, k = 0.0f;
        if (kind == ALARM_SLEEP_OCEAN) {
            float ph = (float)n->wave_pos / (float)n->wave_len;
            float sw = (ph < 0.4f) ? 0.5f - 0.5f * cosf(3.14159265f * ph / 0.4f)
                                   : 0.5f + 0.5f * cosf(3.14159265f * (ph - 0.4f) / 0.6f);
            k   = sw * n->wave_h;
            env = 0.22f + 0.78f * k * k;
            if (++n->wave_pos >= n->wave_len) alarm_noise_new_wave(n);
        }
        for (int c = 0; c < 2; c++) {
            alarm_noise_ch_t *ch = &n->ch[c];
            float w = alarm_noise_rand01(&n->rng) + alarm_noise_rand01(&n->rng) - 1.0f;
            float y;
            switch (kind) {
                case ALARM_SLEEP_BROWN:
                    ch->brown = ALARM_NOISE_BROWN_LEAK * ch->brown + w;
                    y = ch->brown * ALARM_NOISE_GAIN_BROWN;
                    break;
                case ALARM_SLEEP_OCEAN: {
                    float p = alarm_noise_pink(ch, w) * ALARM_NOISE_GAIN_PINK;
                    ch->brown = ALARM_NOISE_BROWN_LEAK * ch->brown + w;
                    float b = ch->brown * ALARM_NOISE_GAIN_BROWN;
                    y = (p * k + b * (1.0f - k)) * env * ALARM_NOISE_GAIN_OCEAN;
                    break;
                }
                default:   // pink
                    y = alarm_noise_pink(ch, w) * ALARM_NOISE_GAIN_PINK;
                    break;
            }
            float o = ALARM_NOISE_HP_B0 * y + ch->hz1;
            ch->hz1 = ALARM_NOISE_HP_B1 * y - ALARM_NOISE_HP_A1 * o + ch->hz2;
            ch->hz2 = ALARM_NOISE_HP_B2 * y - ALARM_NOISE_HP_A2 * o;
            if (o >  0.9999f) o =  0.9999f;
            if (o < -0.9999f) o = -0.9999f;
            out[2u * f + (uint32_t)c] = (i2s_sample_t)(o * full);
        }
    }
    return frames;
}

// ── Alarm audio source ────────────────────────────────────────────
// One decoder front end for everything that plays a CHOSEN sound loop: the
// sleep sound and the picker's preview (alarm_sounds.h). A built-in noise or
// an .mp3/.wav/.flac on a MOUNTED card. The sunrise keeps its own inline copy
// (with its SD-remount recovery) -- it's the HW-validated wake path.
typedef enum {
    ALARM_SRC_NONE = 0, ALARM_SRC_NOISE, ALARM_SRC_MP3, ALARM_SRC_WAV, ALARM_SRC_FLAC
} alarm_src_kind_t;

typedef struct {
    alarm_src_kind_t kind;
    mp3_stream_t    *stream;      // the open file (all three file kinds)
    drmp3           *mp3;
    bool             mp3_inited;
    drwav           *wav;
    drflac          *flac;
    alarm_noise_t   *noise;
    uint32_t         rate;        // sample rate to set on the I2S
    uint8_t          ch;          // source channels (1 or 2)
} alarm_src_t;

static void alarm_src_close(alarm_src_t *s) {
    if (s->mp3_inited) drmp3_uninit(s->mp3);
    free(s->mp3);
    if (s->wav) { drwav_uninit(s->wav); free(s->wav); }
    if (s->flac) drflac_close(s->flac);
    if (s->stream) { f_close(&s->stream->file); free(s->stream); }
    free(s->noise);
    memset(s, 0, sizeof(*s));
}

static bool alarm_src_open_noise(alarm_src_t *s, int type) {
    memset(s, 0, sizeof(*s));
    s->noise = (alarm_noise_t *)malloc(sizeof(alarm_noise_t));
    if (!s->noise) return false;
    alarm_noise_init(s->noise, type);
    s->kind = ALARM_SRC_NOISE;
    s->rate = ALARM_NOISE_RATE;
    s->ch   = 2;
    return true;
}

// Card must be mounted. >2 channels is refused: it would overrun the stereo
// PCM buffer during the decode itself.
static bool alarm_src_open_file(alarm_src_t *s, const char *path) {
    memset(s, 0, sizeof(*s));
    s->stream = (mp3_stream_t *)calloc(1, sizeof(mp3_stream_t));
    if (!s->stream || f_open(&s->stream->file, path, FA_READ) != FR_OK) {
        free(s->stream);
        s->stream = NULL;
        return false;
    }
    if (has_wav_extension(path)) {
        s->wav = (drwav *)calloc(1, sizeof(drwav));
        if (s->wav && drwav_init(s->wav, wav_fatfs_read, wav_fatfs_seek,
                                 wav_fatfs_tell, &s->stream->file, NULL)) {
            s->kind = ALARM_SRC_WAV; s->rate = s->wav->sampleRate; s->ch = (uint8_t)s->wav->channels;
        } else {
            free(s->wav); s->wav = NULL;   // init failed: nothing to uninit
        }
    } else if (has_flac_extension(path)) {
        s->flac = drflac_open(flac_fatfs_read, flac_fatfs_seek, flac_fatfs_tell,
                              &s->stream->file, NULL);
        if (s->flac) { s->kind = ALARM_SRC_FLAC; s->rate = s->flac->sampleRate; s->ch = (uint8_t)s->flac->channels; }
    } else {
        // dr_mp3 streams straight from SD (no ring buffer).
        s->mp3 = (drmp3 *)calloc(1, sizeof(drmp3));
        if (s->mp3 && drmp3_init(s->mp3, mp3_fatfs_read, NULL, NULL, NULL,
                                 s->stream, &s_drmp3_alloc)) {
            s->mp3_inited = true;
            s->kind = ALARM_SRC_MP3; s->rate = s->mp3->sampleRate; s->ch = (uint8_t)s->mp3->channels;
        }
    }
    if (s->kind == ALARM_SRC_NONE || s->ch == 0 || s->ch > 2) {
        alarm_src_close(s);
        return false;
    }
    return true;
}

// Decode up to `frames` frames into `pcm` as interleaved STEREO, zero-padding
// a short read. Returns the frames decoded: 0 = end of file or a read error.
static uint32_t alarm_src_read(alarm_src_t *s, i2s_sample_t *pcm, uint32_t frames) {
    uint64_t n = 0;
    switch (s->kind) {
        case ALARM_SRC_NOISE: return alarm_noise_fill(s->noise, pcm, frames);
#if USE_I2S_32BIT
        case ALARM_SRC_WAV:  n = drwav_read_pcm_frames_s32(s->wav, frames, (drwav_int32 *)pcm); break;
        case ALARM_SRC_FLAC: n = drflac_read_pcm_frames_s32(s->flac, frames, (drflac_int32 *)pcm); break;
        case ALARM_SRC_MP3:  n = s->mp3_inited ? mp3_read_pcm_frames_s32(s->mp3, frames, (int32_t *)pcm) : 0; break;
#else
        case ALARM_SRC_WAV:  n = drwav_read_pcm_frames_s16(s->wav, frames, pcm); break;
        case ALARM_SRC_FLAC: n = drflac_read_pcm_frames_s16(s->flac, frames, (drflac_int16 *)pcm); break;
        case ALARM_SRC_MP3:  n = s->mp3_inited ? drmp3_read_pcm_frames_s16(s->mp3, frames, pcm) : 0; break;
#endif
        default: return 0;
    }
    if (n == 0) return 0;
    mp3_pcm_mono_to_stereo(pcm, n, s->ch);   // buffer is stereo from here on
    mp3_zero_pcm_tail(pcm, n, frames, 2);
    return (uint32_t)n;
}

// Back to the top for the next loop. MP3 has no seek callback (streams
// straight from SD), so it rewinds the file and re-inits the decoder; a failed
// re-init leaves mp3_inited false and alarm_src_read() returning 0, which the
// caller's retry budget handles.
static bool alarm_src_rewind(alarm_src_t *s) {
    switch (s->kind) {
        case ALARM_SRC_NOISE: return true;
        case ALARM_SRC_WAV:   return drwav_seek_to_pcm_frame(s->wav, 0);
        case ALARM_SRC_FLAC:  return drflac_seek_to_pcm_frame(s->flac, 0);
        case ALARM_SRC_MP3: {
            FRESULT fr = f_lseek(&s->stream->file, 0);
            if (fr != FR_OK) {
                printf("Alarm audio: f_lseek failed (%d)\n", (int)fr);
                return false;
            }
            s->stream->eof = false;
            if (s->mp3_inited) { drmp3_uninit(s->mp3); s->mp3_inited = false; }
            memset(s->mp3, 0, sizeof(*s->mp3));
            s->mp3_inited = drmp3_init(s->mp3, mp3_fatfs_read, NULL, NULL, NULL,
                                       s->stream, &s_drmp3_alloc);
            if (!s->mp3_inited) printf("Alarm audio: MP3 re-init failed\n");
            return s->mp3_inited;
        }
        default: return false;
    }
}

// ── Sleep Sound ───────────────────────────────────────────────────
// Plays the chosen sleep sound (a built-in noise or a file, see
// alarm_resolve_sleep_mounted) for `duration_min` minutes with volume
// driven live by the analog volume knob. Returns early on START press.
// LEDs are expected to be off before entry; this function does not touch
// them. A file that won't open falls back to the default noise.

static void alarm_play_sleep_sound(uint8_t duration_min) {
    if (duration_min == 0) return;

    FATFS *fs = (FATFS *)calloc(1, sizeof(FATFS));
    sd_card_t *pSD = sd_get_by_num(0);
    // Latched once we're streaming from SD. Declared up here so the goto
    // paths below don't skip the initializer.
    bool power_held = false;
    if (!fs || !pSD) {
        if (fs) free(fs);
        return;
    }
    if (f_mount(fs, pSD->pcName, 1) != FR_OK) {
        free(fs);
        return;
    }

    // Guard the whole sleep-sound phase: it can run up to ~30 min, and a crash/
    // fault here should become a reset the boot path resumes — not a silent hang.
    // The playback loop pets every ~139ms (i2s_dma_write cadence).
    watchdog_enable(ALARM_WDT_TIMEOUT_MS, true);

    // What to play: the picker's choice off the card, resolved the same way
    // the alarm screen shows it -- a built-in noise, or a file.
    char *audio_path = (char *)malloc(ALARM_SND_PATH_MAX);
    int noise_type = ALARM_NOISE_DEFAULT;
    if (audio_path) {
        alarm_snd_t *snd = (alarm_snd_t *)malloc(sizeof(alarm_snd_t));
        if (snd) alarm_snd_read_mounted(snd);
        noise_type = alarm_resolve_sleep_mounted(snd, audio_path, ALARM_SND_PATH_MAX);
        free(snd);
    }
    // A file that won't open (gone between resolve and open) falls back to the
    // built-in noise: the sleep sound is never silent.
    alarm_src_t src;
    i2s_sample_t *pcm_buf = NULL;
    bool ok = false;
    if (noise_type < 0) {
        if (alarm_src_open_file(&src, audio_path)) {
            printf("Sleep sound: opening %s for %u min\n", audio_path, duration_min);
        } else {
            printf("Sleep sound: can't play %s, using built-in noise\n", audio_path);
            noise_type = ALARM_NOISE_DEFAULT;
        }
    }
    if (noise_type >= 0) {
        if (!alarm_src_open_noise(&src, noise_type)) memset(&src, 0, sizeof(src));
        printf("Sleep sound: %s for %u min\n", ALARM_NOISE_NAMES[noise_type], duration_min);
    }
    // pcm_buf AFTER the decoder: allocation order decides what lands in SRAM.
    if (src.kind != ALARM_SRC_NONE) {
        pcm_buf = (i2s_sample_t *)ALARM_PCM_ALLOC(PCM_FRAME_COUNT * 2 * sizeof(i2s_sample_t));
        if (pcm_buf) {
            i2s_set_sample_freq(&i2s_config, src.rate, false);
            ok = true;
        }
    }

    if (!ok) {
        printf("Sleep sound: decoder init failed\n");
        goto cleanup;
    }

    // One-shot alarm sleep-sound memory snapshot (pcm_buf placement + heap).
    printf("Sleep sound: pcm_buf @ %p (%s)\n", (void *)pcm_buf,
           (((uintptr_t)pcm_buf & 0xFF000000u) == 0x20000000u) ? "SRAM" : "PSRAM");
    print_mem_stats();

    // Make sure audio path is energized and start silent — read_volume() will
    // ramp to wherever the knob is sitting on the very first call.
    gpio_write(IOX_AUDIO_EN, 1);
    set_volume(0, 0);
    current_volume_level = 0;

    // SD is mounted and we're about to start streaming. Latch the power
    // hold so a switch toggle can't cut Vcc mid-f_read; the top-of-loop
    // check handles the graceful exit instead.
    hold_power();
    power_held = true;

    // With the RTC holding the wake, a switch-off during the sleep sound means
    // "I'm dozing off", not "stop": keep playing on the power hold, and power
    // down to the off floor when the sound ends (the ending below). Without it,
    // a switch-off stops the sound and cancels the alarm, as it always has.
    bool play_through_off = false;
#if BOARD_HAS_RTC_WAKE
    play_through_off = (rtc_wake_state() == RTC_WAKE_ARMED);
#endif

    uint64_t start_us    = time_us_64();
    uint64_t duration_us = (uint64_t)duration_min * 60ULL * 1000000ULL;

    // Fade-out window: 60s, but never more than half the total duration so
    // short sleep sounds still play at full volume for a meaningful chunk.
    uint64_t fade_window_us = 60ULL * 1000000ULL;
    if (fade_window_us > duration_us / 2) fade_window_us = duration_us / 2;
    bool    fading = false;
    uint8_t fade_start_volume = 0;

    // Drain any stale IOX interrupt from the prior UI loop so we don't
    // falsely register a "START press" on the very first iteration.
    if (!gpio_read(GPIO_IOX_nINT)) read_io_expander_states(0);
    bool btn_start  = gpio_read(IOX_B_START);
    bool prev_start = btn_start;
    uint8_t audio_retry = 0;   // consecutive zero-frame reads (reset on healthy decode)
    bool pp_flip = false;      // alarm_pp_*: which buffer the next decode goes to

    while (true) {
        watchdog_update();
        minimal_battery_monitoring_cb();   // safe-shutdown if critically low (prod)

        // User flipped the power switch off during playback. We've been
        // holding power since the SD mount, so Vcc is still up — break out
        // and unmount cleanly before releasing the latch. (Unless the RTC can
        // wake us: then the sound plays out and the switch-off lands after.)
        if (power_held && !play_through_off && !gpio_read(GPIO_SW_OUT)) break;

        // Time check
        uint64_t elapsed_us = time_us_64() - start_us;
        if (elapsed_us >= duration_us) break;
        uint64_t remaining_us = duration_us - elapsed_us;

        // Button check (IOX nINT asserts low on any button change)
        if (!gpio_read(GPIO_IOX_nINT)) {
            read_io_expander_states(0);
            btn_start = gpio_read(IOX_B_START);
        }
        if (!btn_start && prev_start) {
            printf("Sleep sound: aborted by START\n");
            break;
        }
        prev_start = btn_start;

        // Volume: live-tracked from knob until we enter the fade window,
        // then linearly ramped down from the captured volume to 0.
        if (remaining_us <= fade_window_us && fade_window_us > 0) {
            if (!fading) {
                fade_start_volume = (uint8_t)current_volume_level;
                fading = true;
            }
            uint8_t fade_vol = (uint8_t)(((uint64_t)fade_start_volume * remaining_us) / fade_window_us);
            if (fade_vol != current_volume_level) {
                current_volume_level = fade_vol;
                set_volume(fade_vol, fade_vol);
            }
        } else {
            read_volume();
        }

        // Decode one PCM_FRAME_COUNT chunk into whichever buffer isn't playing
        i2s_sample_t *out = alarm_pp_buf(pcm_buf, pp_flip);
        uint32_t frames = alarm_src_read(&src, out, PCM_FRAME_COUNT);
        if (frames == 0) {
            // With direct blocking SD reads a 0-frame decode means true EOF (or
            // an SD read error) — restart the file, tolerating transient card
            // hiccups (same scheme as the sunrise audio, minus remount).
            audio_retry++;
            if (audio_retry > ALARM_AUDIO_MAX_RETRIES) {
                printf("Sleep sound: giving up after %d failed restarts\n",
                       ALARM_AUDIO_MAX_RETRIES);
                break;
            }
            if (audio_retry > 1) {
                printf("Sleep sound: restart retry %d/%d\n",
                       audio_retry, ALARM_AUDIO_MAX_RETRIES);
                sleep_ms(ALARM_AUDIO_RETRY_BACKOFF_MS);
            }
            alarm_src_rewind(&src);   // a failure is retried (or abandoned) above
            continue;
        }
        audio_retry = 0;   // healthy decode → reset the retry budget
        alarm_pp_feed(out, &pp_flip);  // waits out the playing buffer — paces the loop
    }

    // Fade audio to silent before leaving so we don't pop into shutdown
    set_volume(0, 0);
    current_volume_level = 0;

cleanup:
    if (pcm_buf) ALARM_PCM_FREE(pcm_buf);
    alarm_src_close(&src);

    f_mount(NULL, pSD->pcName, 0);
    free(fs);
    free(audio_path);

    // If the switch is off now (flipped during playback, or played through
    // with an RTC wake), Vcc has been held up by us — finish the shutdown here
    // so the SD card gets its settle window before the rail drops. Otherwise
    // just drop the latch and return to the alarm-set flow, which handles its
    // own power-down.
    if (power_held) {
        if (!gpio_read(GPIO_SW_OUT)) {
            // Intentional switch-off during the sleep sound → disarm so we don't
            // auto-resume the alarm on the next power-up. Stop the watchdog first
            // so it can't reset us before the disarm write lands. With an RTC
            // wake armed it is the deep-sleep gesture instead: keep the alarm
            // and let the RTC power us up (see alarm_switch_off_poweroff).
            watchdog_disable();
#if BOARD_HAS_RTC_WAKE
            if (rtc_wake_state() != RTC_WAKE_ARMED)
#endif
            alarm_arm_clear();
            sd_settle_for_power_off();
            release_power();
            // Fallback if Vcc somehow didn't drop (e.g. switch bounced back on).
            sleep_ms(100);
            watchdog_reboot(0, 0, 0);
        } else {
            release_power();
        }
    }
}

// ── Sunrise Preview ───────────────────────────────────────────────
// A on the Sunrise or Brightness row plays the whole dawn compressed into
// ALARM_PREVIEW_MS at the selected brightness, then holds the peak briefly —
// the presets otherwise only show their END point, which says little about
// how the ramp reads. Same curve, ratchet and button-LED schedule as the real
// sunrise (alarm_dawn_point / alarm_ratchet_apply / alarm_btn_led_at). Drawn
// as the LVGL screen bg, never straight into lvgl_fb (see the on-screen clock
// notes: a direct fill skips the vblank wait). Any fresh press ends it early.
// The caller rebuilds the main UI and restores the LED levels afterwards.
#define ALARM_PREVIEW_MS       10000u
#define ALARM_PREVIEW_HOLD_MS  1500u

static bool alarm_any_button_down(void) {
    if (!gpio_read(GPIO_IOX_nINT)) read_io_expander_states(0);
    return !gpio_read(IOX_B_A)    || !gpio_read(IOX_B_B)    ||
           !gpio_read(IOX_B_UP)   || !gpio_read(IOX_B_DOWN) ||
           !gpio_read(IOX_B_LEFT) || !gpio_read(IOX_B_RIGHT) ||
           !gpio_read(IOX_B_START) || !gpio_read(GPIO_B_SELECT);
}

static void alarm_preview_sunrise(void) {
    const uint16_t peak_duty = brightness_preset_to_value(g_alarm_brightness_preset);
    const uint16_t btn_peak  = (uint16_t)(((uint32_t)peak_duty * ALARM_BTN_LED_PEAK_PCT) / 100u);
    const uint64_t ramp_us   = (uint64_t)ALARM_PREVIEW_MS * 1000ull;
    const uint64_t end_us    = ramp_us + (uint64_t)ALARM_PREVIEW_HOLD_MS * 1000ull;

    lv_obj_t *scr = lv_scr_act();
    lv_obj_clean(scr);
    lv_obj_set_style_bg_color(scr, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);

    button_led_duty_cycle = 0;
    adjust_brightness(GPIO_BUTTON_LED, &button_led_duty_cycle, 0, true, false);

    // Seeded from the live buttons so the A that started this (likely still
    // held) can't end it; it takes a fresh press after everything is up.
    bool prev_any = alarm_any_button_down();

    alarm_ratchet_t ratchet = {0};
    bool     painted = false;
    rgb_t    shown   = { 0, 0, 0 };
    uint64_t start   = time_us_64();
    uint64_t last_tick = start;

    while (true) {
        watchdog_update();

        uint64_t now_us  = time_us_64();
        uint64_t elapsed = now_us - start;
        if (elapsed >= end_us) break;

        uint8_t t = (elapsed >= ramp_us) ? 255u : (uint8_t)((elapsed * 255ull) / ramp_us);
        rgb_t    col;
        uint16_t duty;
        alarm_dawn_point(t, peak_duty, &col, &duty);
        alarm_ratchet_apply(&ratchet, &col, &duty);

        if (!painted || col.r != shown.r || col.g != shown.g || col.b != shown.b) {
            painted = true;
            shown = col;
            lv_obj_set_style_bg_color(scr, lv_color_make(col.r, col.g, col.b), 0);
        }
        if (lcd_led_duty_cycle != duty) {
            lcd_led_duty_cycle = duty;
            adjust_brightness(GPIO_LCD_LED, &lcd_led_duty_cycle, 0, true, false);
        }
        uint16_t btn = alarm_btn_led_at(t, btn_peak);
        if (button_led_duty_cycle != btn) {
            button_led_duty_cycle = btn;
            adjust_brightness(GPIO_BUTTON_LED, &button_led_duty_cycle, 0, true, false);
        }

        bool any = alarm_any_button_down();
        if (any && !prev_any) break;
        prev_any = any;

        lv_tick_inc((uint32_t)((now_us - last_tick) / 1000u));
        last_tick = now_us;
        lv_timer_handler();
        sleep_ms(16);
    }
}

// ── Help Overlay ──────────────────────────────────────────────────
// SELECT from the alarm screen shows this read-only sound reference with
// what each sound resolves to on this card (the main screen has no room).
// Rebuilds the whole screen; SELECT or B returns. The caller must rebuild
// the main UI afterwards (alarm_create_ui) — the labels here replace it.
static void alarm_help_name(char *out, size_t len, const char *name) {
    size_t n = strlen(name);
    if (n < len) {
        memcpy(out, name, n + 1);
    } else {
        memcpy(out, name, len - 4);
        memcpy(out + len - 4, "...", 4);
    }
    for (char *c = out; *c; c++) if (*c == '#') *c = ' ';
}

static void alarm_show_help_overlay(void) {
    lv_obj_t *scr = lv_scr_act();
    lv_obj_clean(scr);
    lv_obj_set_style_bg_color(scr, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);

    lv_obj_t *lbl = lv_label_create(scr);
    lv_label_set_recolor(lbl, true);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(lbl, DISP_HOR_RES - 8);
    // Names go inside recolor runs, so a '#' in a filename would end the run
    // early; it is swapped for a space. Long names are cut to keep one line.
    char wake_nm[28], sleep_nm[28];
    alarm_help_name(wake_nm, sizeof(wake_nm), alarm_snd_wake_name());
    alarm_help_name(sleep_nm, sizeof(sleep_nm), alarm_snd_sleep_name());
    lv_label_set_text_fmt(lbl,
        "#FFB020 SOUNDS#\n"
        "A on Sound/Sleep Sound:\n"
        "  choose a sound\n"
        "Wake:\n"
        "  %s%s#\n"
        "Sleep:\n"
        "  %s%s#\n"
        "Own files: /alarm, music\n"
        "\n"
        "A on Sunrise/Brightness:\n"
        "  previews the sunrise\n"
        "SELECT/B: Back",
        g_alarm_has_sunrise ? "#40C040 " : "#E85050 ", wake_nm,
        g_alarm_has_sleep   ? "#40C040 " : "#E85050 ", sleep_nm);
    lv_obj_set_style_text_color(lbl, lv_color_hex(ALARM_COLOR_AMBER), 0);
    lv_obj_align(lbl, LV_ALIGN_TOP_LEFT, 6, 6);

    __atomic_store_n(&show_gui, true, __ATOMIC_RELEASE);

    // Seed prev-state from the live buttons so the SELECT that opened this
    // overlay (still held) can't immediately dismiss it — we exit on the next
    // fresh falling edge of SELECT or B.
    if (!gpio_read(GPIO_IOX_nINT)) read_io_expander_states(0);
    bool prev_sel = gpio_read(GPIO_B_SELECT);
    bool prev_b   = gpio_read(IOX_B_B);

    uint64_t last_tick = time_us_64();
    while (true) {
        watchdog_update();

        bool sel = prev_sel, b = prev_b;
        sel = gpio_read(GPIO_B_SELECT);           // direct GPIO, not on the IOX
        if (!gpio_read(GPIO_IOX_nINT)) {
            read_io_expander_states(0);
            b = gpio_read(IOX_B_B);
        }
        if ((!sel && prev_sel) || (!b && prev_b)) break;   // falling edge = pressed
        prev_sel = sel;
        prev_b   = b;

        uint64_t now_us = time_us_64();
        lv_tick_inc((uint32_t)((now_us - last_tick) / 1000u));
        last_tick = now_us;
        lv_timer_handler();
        sleep_ms(16);
    }
}

// ── Entry Point ───────────────────────────────────────────────────

void run_alarm_clock(void) {
    // Keep the PWR LED dark for the whole alarm session: suppress the cosmetic
    // low-battery pulse (its 40ms timer would otherwise wake the deep WFI sleep
    // 25x/sec and glow on the nightstand), and cancel any flash the boot-time
    // battery check may have already started. Critical-battery shutdown still runs.
    g_suppress_pwr_led_flash = true;
    remove_pwr_led_flash();

    // Dim the backlight (and park core1) while we read settings and build the
    // LVGL UI, so LVGL's default white screen never flashes on this dark UI.
    // set_sd_busy(false) after the first UI flush restores brightness (its
    // sleep_ms(20) lets core1 render one frame before the light returns).
    set_sd_busy(true);

    alarm_settings_t alarm = {0};
    bool loaded = alarm_load(&alarm);  // hour=0xFF if never set
    if (loaded) {
        // Restore persisted settings (validating every enum range: these also
        // reach the sunrise through RTC SRAM, where a bad value would divide).
        if (alarm.brightness_preset < ALARM_BRIGHTNESS_PRESET_COUNT) {
            g_alarm_brightness_preset = (alarm_brightness_preset_t)alarm.brightness_preset;
        }
        g_alarm_window_min = alarm_window_idx_to_min(alarm.window_idx);
        if (alarm.sound_mode < ALARM_SOUND_MODE_COUNT) {
            g_alarm_sound_mode = (alarm_sound_mode_t)alarm.sound_mode;
        }
    } else {
        // First-run defaults
        alarm.brightness_preset   = (uint8_t)g_alarm_brightness_preset;  // MEDIUM
        alarm.sleep_sound_minutes = 30;
        alarm.window_idx          = ALARM_WINDOW_DEFAULT_IDX;            // 30 min
        alarm.sound_mode          = (uint8_t)g_alarm_sound_mode;         // AT_WAKE
        g_alarm_window_min        = alarm_window_idx_to_min(alarm.window_idx);
    }
    // No saved time yet: start on 7:00 AM rather than "--:--". A blank time
    // made START silently do nothing, which read as a broken button.
    if (alarm.hour == 0xFF) {
        alarm.hour   = 7;
        alarm.minute = 0;
    }
    alarm.magic = ALARM_MAGIC;
    // What's on the card, to tell whether B has anything to save.
    const alarm_settings_t alarm_at_entry = alarm;

    // Scan /alarm for the sunrise + sleep sounds (drives the inline "(no file)"
    // status and the SELECT help overlay) and seed the README into an empty
    // folder. Own mount, before LVGL takes the framebuffer.
    alarm_prepare_sd();

    // Init LVGL for UI
    alarm_lvgl_init();

    // Read current RTC time for display
    rtc_time_t rtc_now = {0};
    bool rtc_ok = mcp7940n_get_time(RTC_I2C_PORT, &rtc_now);

    alarm_cursor_t cur = { ALARM_FIELD_TIME, false, ALARM_PART_HOUR };

    // Working 12h values
    uint8_t disp_hour  = to_12h(alarm.hour);
    uint8_t disp_min   = alarm.minute;
    bool    disp_pm    = is_pm(alarm.hour);

    alarm_ui_t ui = alarm_create_ui(&alarm, &cur, rtc_ok ? &rtc_now : NULL);

    // UI is built and flushed (dark) — reveal it and restore the backlight.
    set_sd_busy(false);

    uint32_t last_rtc_refresh = 0;
    uint64_t last_lvgl_tick   = time_us_64();

    // Edge-detection state — initialise to released (active-low, so true = released)
    bool prev_left = true, prev_right = true;
    bool prev_up   = true, prev_down  = true, prev_start = true, prev_sel = true;
    bool prev_a    = true, prev_b     = true;
    // Current button state (active-low: false = pressed)
    bool btn_left = true, btn_right = true;
    bool btn_up   = true, btn_down  = true, btn_start = true, btn_sel = true;
    bool btn_a    = true, btn_b     = true;

    // Hold-to-repeat on the value axis: the step being repeated (0 = none)
    // and when it next fires.
    int      rep_delta = 0;
    uint64_t rep_due   = 0;

    alarm_field_t prev_field = cur.field;

    while (true) {
        watchdog_update();

        // Refresh RTC display every 2s
        uint32_t now_ms = to_ms_since_boot(get_absolute_time());
        if (now_ms - last_rtc_refresh >= 2000) {
            last_rtc_refresh = now_ms;
            rtc_ok = mcp7940n_get_time(RTC_I2C_PORT, &rtc_now);
            alarm_update_ui_fields(&ui, &alarm, &cur, rtc_ok ? &rtc_now : NULL);
        }

        // Read buttons only when IOX interrupt fires (same as sd.h)
        if (!gpio_read(GPIO_IOX_nINT)) {
            read_io_expander_states(0);
            btn_left  = gpio_read(IOX_B_LEFT);
            btn_right = gpio_read(IOX_B_RIGHT);
            btn_up    = gpio_read(IOX_B_UP);
            btn_down  = gpio_read(IOX_B_DOWN);
            btn_start = gpio_read(IOX_B_START);
            btn_a     = gpio_read(IOX_B_A);
            btn_b     = gpio_read(IOX_B_B);
        }
        btn_sel = gpio_read(GPIO_B_SELECT);   // direct GPIO, not on the IOX

        // Full-screen takeovers: SELECT → sound-file help; A on the Sunrise or
        // Brightness row → sunrise preview. Each owns the screen until done;
        // rebuild the main UI and re-seed edge state afterwards so the button(s)
        // that closed it (possibly still held) don't leak a spurious press.
        bool want_help    = !btn_sel && prev_sel;
        bool want_preview = !want_help && !cur.editing && !btn_a && prev_a &&
                            (cur.field == ALARM_FIELD_WINDOW ||
                             cur.field == ALARM_FIELD_BRIGHTNESS);
        // A on Sound / Sleep Sound: the sound picker (alarm_sounds.h).
        bool want_pick    = !want_help && !cur.editing && !btn_a && prev_a &&
                            (cur.field == ALARM_FIELD_SOUND ||
                             cur.field == ALARM_FIELD_SLEEP_SOUND);
        if (want_help || want_preview || want_pick) {
            if (want_help) {
                alarm_show_help_overlay();
            } else if (want_pick) {
                alarm_pick_sound(cur.field == ALARM_FIELD_SLEEP_SOUND);
            } else {
                alarm_preview_sunrise();
                // Back to the user's levels; on the Brightness row the live
                // preview below re-applies itself (prev_field forced off it).
                lcd_led_duty_cycle    = lcd_target_brightness;
                button_led_duty_cycle = button_target_brightness;
                adjust_brightness(GPIO_LCD_LED, &lcd_led_duty_cycle, 0, true, false);
                adjust_brightness(GPIO_BUTTON_LED, &button_led_duty_cycle, 0, true, false);
            }
            ui = alarm_create_ui(&alarm, &cur, rtc_ok ? &rtc_now : NULL);
            last_rtc_refresh = to_ms_since_boot(get_absolute_time());
            if (!gpio_read(GPIO_IOX_nINT)) read_io_expander_states(0);
            btn_left  = prev_left  = gpio_read(IOX_B_LEFT);
            btn_right = prev_right = gpio_read(IOX_B_RIGHT);
            btn_up    = prev_up    = gpio_read(IOX_B_UP);
            btn_down  = prev_down  = gpio_read(IOX_B_DOWN);
            btn_start = prev_start = gpio_read(IOX_B_START);
            btn_a     = prev_a     = gpio_read(IOX_B_A);
            btn_b     = prev_b     = gpio_read(IOX_B_B);
            btn_sel   = prev_sel   = gpio_read(GPIO_B_SELECT);
            rep_delta  = 0;
            prev_field = want_preview ? ALARM_FIELD_COUNT : cur.field;
            last_lvgl_tick = time_us_64();
            continue;
        }

        bool changed = false;

        // Edge: only act on the falling edge (just pressed). In the list, U/D
        // moves and L/R edits, like every other menu. In the drum picker, L/R
        // picks the column and U/D spins it (Up = bigger number). A opens the
        // picker (except on Sunrise/Brightness, where it previews the dawn,
        // and on Sound/Sleep Sound, where it opens the sound picker);
        // A/B, or Right past AM/PM, close it. L/R on the Time row also opens
        // it — "sideways into the time" is exactly what the hand expects there.
        // B in the list goes back to the home screen.
        int move = 0, delta = 0;
        bool open_picker = false, exit_home = false;
        if (cur.editing) {
            if ((!btn_a && prev_a) || (!btn_b && prev_b)) {
                cur.editing = false;
                changed = true;
            }
            else if (!btn_left  && prev_left)  move  = -1;
            else if (!btn_right && prev_right) move  = +1;
            else if (!btn_up    && prev_up)    delta = +1;
            else if (!btn_down  && prev_down)  delta = -1;
        } else {
            if (!btn_a && prev_a)              open_picker = true;
            else if (!btn_b && prev_b)         exit_home   = true;
            else if (!btn_up    && prev_up)    move  = -1;
            else if (!btn_down  && prev_down)  move  = +1;
            else if (!btn_left  && prev_left)  delta = -1;
            else if (!btn_right && prev_right) delta = +1;
            if (delta != 0 && cur.field == ALARM_FIELD_TIME) {
                open_picker = true;
                delta = 0;
            }
        }

        // B: home, WITHOUT arming. Edits are kept (saved only if something
        // actually changed, same as Settings' B) so tweaking the sunrise and
        // backing out doesn't throw the tweak away. Arming lives in the START
        // path + RTC SRAM, never in alarm.bin, so saving here can't set it.
        if (exit_home) {
            alarm.brightness_preset = (uint8_t)g_alarm_brightness_preset;
            alarm.window_idx        = alarm_window_min_to_idx(g_alarm_window_min);
            alarm.sound_mode        = (uint8_t)g_alarm_sound_mode;
            if (memcmp(&alarm, &alarm_at_entry, sizeof(alarm)) != 0 || g_alarm_snd_dirty)
                alarm_save(&alarm);
            watchdog_update();
            sleep_ms(20);
            watchdog_reboot(0, 0, 0);
            while (1) tight_loop_contents();
        }

        if (open_picker) {
            cur.field   = ALARM_FIELD_TIME;
            cur.editing = true;
            cur.part    = ALARM_PART_HOUR;
            changed = true;
        }

        // Hold-to-repeat. A fresh press starts the delay; holding the SAME
        // button keeps stepping. Any move or mode change cancels it.
        uint64_t loop_us = time_us_64();
        if (delta != 0) {
            rep_delta = delta;
            rep_due   = loop_us + ALARM_REPEAT_DELAY_US;
        } else if (rep_delta != 0) {
            bool held = cur.editing ? !(rep_delta > 0 ? btn_up    : btn_down)
                                    : !(rep_delta > 0 ? btn_right : btn_left);
            if (!held || move != 0 || changed) {
                rep_delta = 0;
            } else if (loop_us >= rep_due) {
                delta    = rep_delta;
                rep_due += ALARM_REPEAT_PERIOD_US;
            }
        }

        if (move != 0) {
            if (cur.editing) {
                // Right off the AM/PM end closes the picker, the same as A —
                // you walk out of the time the way you walked in. The hour
                // end is a wall: wrapping round to AM/PM looks like the
                // cursor jumped.
                int p = (int)cur.part + move;
                if (p >= ALARM_PART_COUNT)  cur.editing = false;
                else if (p >= 0)            cur.part = (alarm_time_part_t)p;
            } else {
                cur.field = alarm_field_step(cur.field, move);
            }
            changed = true;
        } else if (delta != 0) {
            if (cur.editing) {
                switch (cur.part) {
                    case ALARM_PART_HOUR: {
                        int h = (int)disp_hour + delta;
                        if (h < 1)  h = 12;
                        if (h > 12) h = 1;
                        disp_hour = (uint8_t)h;
                        break;
                    }
                    case ALARM_PART_MINUTE: {
                        int m = (int)disp_min + delta;
                        if (m < 0)  m = 59;
                        if (m > 59) m = 0;
                        disp_min = (uint8_t)m;
                        break;
                    }
                    case ALARM_PART_AMPM:
                        // A two-state toggle flickers under repeat; one per press.
                        disp_pm = !disp_pm;
                        rep_delta = 0;
                        break;
                    default: break;
                }
            } else {
                switch (cur.field) {
                    case ALARM_FIELD_WINDOW: {
                        int w = (int)alarm_window_min_to_idx(g_alarm_window_min) + delta;
                        if (w < 0) w = ALARM_WINDOW_OPT_COUNT - 1;
                        if (w >= ALARM_WINDOW_OPT_COUNT) w = 0;
                        g_alarm_window_min = alarm_window_idx_to_min((uint8_t)w);
                        break;
                    }
                    case ALARM_FIELD_SOUND: {
                        int m = (int)g_alarm_sound_mode + delta;
                        if (m < 0) m = ALARM_SOUND_MODE_COUNT - 1;
                        if (m >= ALARM_SOUND_MODE_COUNT) m = 0;
                        g_alarm_sound_mode = (alarm_sound_mode_t)m;
                        break;
                    }
                    case ALARM_FIELD_BRIGHTNESS: {
                        int p = (int)g_alarm_brightness_preset + delta;
                        if (p < 0) p = ALARM_BRIGHTNESS_PRESET_COUNT - 1;
                        if (p >= ALARM_BRIGHTNESS_PRESET_COUNT) p = 0;
                        g_alarm_brightness_preset = (alarm_brightness_preset_t)p;
                        break;
                    }
                    case ALARM_FIELD_SLEEP_SOUND: {
                        int v = (int)alarm.sleep_sound_minutes;
                        if (delta > 0) {
                            if (v == 0)       v = 5;
                            else if (v < 60)  v += 5;
                        } else {
                            if (v <= 5)       v = 0;
                            else              v -= 5;
                        }
                        alarm.sleep_sound_minutes = (uint8_t)v;
                        break;
                    }
                    default: break;
                }
            }
            alarm.magic  = ALARM_MAGIC;
            alarm.hour   = to_24h(disp_hour, disp_pm);
            alarm.minute = disp_min;
            changed = true;
        }

        if (changed) {
            alarm_update_ui_fields(&ui, &alarm, &cur, rtc_ok ? &rtc_now : NULL);
        }

        // Live brightness preview when brightness field is selected
        if (cur.field == ALARM_FIELD_BRIGHTNESS && (prev_field != ALARM_FIELD_BRIGHTNESS || changed)) {
            uint16_t preview_brightness = brightness_preset_to_value(g_alarm_brightness_preset);
            lcd_led_duty_cycle = preview_brightness;
            // Buttons preview at the CAPPED level the sunrise actually drives
            // them to, not the LCD peak — otherwise the preview overstates them.
            button_led_duty_cycle =
                (uint16_t)(((uint32_t)preview_brightness * ALARM_BTN_LED_PEAK_PCT) / 100u);
            adjust_brightness(GPIO_LCD_LED, &lcd_led_duty_cycle, 0, true, false);
            adjust_brightness(GPIO_BUTTON_LED, &button_led_duty_cycle, 0, true, false);
        }
        if (cur.field != ALARM_FIELD_BRIGHTNESS && prev_field == ALARM_FIELD_BRIGHTNESS) {
            // Restore previous target brightness only when leaving the brightness field
            lcd_led_duty_cycle = lcd_target_brightness;
            button_led_duty_cycle = button_target_brightness;
            adjust_brightness(GPIO_LCD_LED, &lcd_led_duty_cycle, 0, true, false);
            adjust_brightness(GPIO_BUTTON_LED, &button_led_duty_cycle, 0, true, false);
        }

        if (!btn_start && prev_start && alarm.hour != 0xFF) {
            alarm.magic = ALARM_MAGIC;
            // ── Sleep screen ─────────────────────────────────────
            lv_obj_clean(lv_scr_act());
            lv_obj_t *sleep_lbl = lv_label_create(lv_scr_act());
            uint64_t sleep_screen_us = 2500000ULL;
            const char *sleep_txt = "Good night,\nsleep well...\n\nzzz";
#if BOARD_HAS_RTC_WAKE
            // Only suggest the switch-off when there is room to arm the RTC
            // wake (the same margin the arming below needs); rtc_now is the
            // clock this screen was just showing.
            bool switch_hint = rtc_ok &&
                alarm_minutes_until(&rtc_now, alarm.hour, alarm.minute) > (int)g_alarm_window_min + 3;
            if (switch_hint) {
                sleep_txt = "Good night,\nsleep well...";
                sleep_screen_us = 4000000ULL;
            }
#endif
            lv_label_set_text(sleep_lbl, sleep_txt);
            lv_obj_set_style_text_color(sleep_lbl, lv_color_hex(ALARM_COLOR_AMBER), 0);
            lv_obj_align(sleep_lbl, LV_ALIGN_CENTER, 0, 0);
#if BOARD_HAS_RTC_WAKE
            if (switch_hint) {
                // Styled like the alarm screen's own control hints: dim, on
                // the bottom hint row, so the greeting stays the main thing.
                lv_obj_t *hint = lv_label_create(lv_scr_act());
                lv_label_set_text(hint, "Switch OFF to save battery.");
                lv_obj_set_style_text_color(hint, lv_color_hex(ALARM_COLOR_DIM), 0);
                lv_obj_align(hint, LV_ALIGN_TOP_MID, 0, ALARM_Y_HINT2);
            }
#endif
            lv_obj_set_style_bg_color(lv_scr_act(), lv_color_hex(0x000000), 0);
            __atomic_store_n(&show_gui, true, __ATOMIC_RELEASE);
            // Pump LVGL for the whole screen time so the refresh timer (60ms period) actually fires.
            uint64_t sleep_start_us = time_us_64();
            uint64_t last_tick_us   = sleep_start_us;
            while ((time_us_64() - sleep_start_us) < sleep_screen_us) {
                uint64_t now_us = time_us_64();
                lv_tick_inc((uint32_t)((now_us - last_tick_us) / 1000u));
                last_tick_us = now_us;
                lv_timer_handler();
                sleep_ms(100);
            }

            // Sync persisted-only fields from globals before write
            alarm.brightness_preset = (uint8_t)g_alarm_brightness_preset;
            alarm.window_idx        = alarm_window_min_to_idx(g_alarm_window_min);
            alarm.sound_mode        = (uint8_t)g_alarm_sound_mode;

            // Save alarm (holds power during SD write)
            alarm_save(&alarm);

#if !ALARM_DEBUG
            // ── Sleep sound (white noise) phase ───────────────────
            // Done BEFORE peripheral shutdown so audio path stays
            // powered. LEDs go off here so it actually feels like
            // bedtime; the LCD backlight at 0 hides the framebuffer.
            lcd_led_duty_cycle = 0;
            adjust_brightness(GPIO_LCD_LED, &lcd_led_duty_cycle, 0, true, false);
            button_led_duty_cycle = 0;
            adjust_brightness(GPIO_BUTTON_LED, &button_led_duty_cycle, 0, true, false);
            pwr_led_duty_cycle = 0;
            adjust_brightness(GPIO_PWR_LED, &pwr_led_duty_cycle, 0, true, false);
            alarm_fill_screen_rgb(0, 0, 0);

            // Seed the alarm schedule from a fresh RTC read taken while the clock
            // is known-good (we were just displaying it). `armed_at` anchors a
            // monotonic deadline (see alarm_sleep_loop) so the wake no longer
            // depends on the RTC reading correctly every tick all night long.
            // mins_until_arm < 0 means the RTC was unreadable here; the sleep
            // loop then falls back to best-effort per-tick RTC polling.
            int mins_until_arm = -1;
            {
                rtc_time_t arm_now;
                if (mcp7940n_get_time_to(RTC_I2C_PORT, &arm_now, 50000u)) {
                    mins_until_arm = alarm_minutes_until(&arm_now, alarm.hour, alarm.minute);
                    // Mirror the armed alarm into battery-backed RTC SRAM so a
                    // brownout/reset overnight can be resumed on the next boot.
                    uint32_t target = alarm_compute_target_epoch(&arm_now, alarm.hour, alarm.minute);
                    alarm_arm_persist(alarm.hour, alarm.minute, target);
#if BOARD_HAS_RTC_WAKE
                    // Give the RTC a wake one lead ahead of the dawn window, so a
                    // switch-off from here on sleeps at the ~20 uA floor instead
                    // of holding the board up at ~13 mA all night; the boot resume
                    // sleeps off the lead and starts the sunrise on time. Too
                    // close to the window, or an RTC that won't take it, leaves
                    // it unarmed and a switch-off cancels, as on older boards.
                    if (!rtc_wake_arm(target - (uint32_t)g_alarm_window_min * 60u
                                             - ALARM_RTC_WAKE_LEAD_S)) {
                        printf("Alarm: RTC wake not armed; switch-off will cancel\n");
                    }
#endif
                }
            }
            absolute_time_t armed_at = get_absolute_time();

            // Cap the sleep sound so it can NEVER play into the dawn window. The
            // window is only checked once the sleep sound returns, so any overlap
            // would swallow the sunrise ramp and — once the alarm minute itself
            // slips past — wrap alarm_minutes_until() to ~24h and miss entirely.
            uint8_t ss_min = alarm.sleep_sound_minutes;
            if (mins_until_arm >= 0) {
                int room = mins_until_arm - (int)g_alarm_window_min;
                if (room < 0) room = 0;
                if (ss_min > room) ss_min = (uint8_t)room;
            }
            if (ss_min > 0) {
                alarm_play_sleep_sound(ss_min);
            }

            // ── Peripheral shutdown (mirrors sleep_and_shutdown_peripherals) ──
#if ENABLE_ESP
            // This is the LONGEST sleep on the device (potentially all night), so
            // an ESP left powered here costs more than every other saving on this
            // path combined. Same hand-down as the game sleep, but WITHOUT
            // remembering the sink: this wakes into the sunrise, whose alarm sound
            // goes through the DAC, and handing audio back to BT would park that
            // DAC in reset -- a silent alarm.
            bt_link_suspend_ex(false);
#endif
            shutdown_lcd(true, true);
            decrease_pwr_brightness(MAX_BRIGHTNESS);
            gpio_write(IOX_AUDIO_EN, 0);
            hyper_underclock_cpu(true);
            sleep_ms(100);
            watchdog_disable();
            // NOTE: power stays HELD — alarm_sleep_loop owns it so a switch-off
            // can disarm cleanly before Vcc drops (Layer 1).

            // ── Sleep until dawn ─────────────────────────────────
            alarm_sleep_loop(alarm.hour, alarm.minute, mins_until_arm, armed_at);

            // NOTE: the resume flag stays SET through the sunrise on purpose — a
            // crash mid-sunrise should reset → resume → re-fire. It's cleared only
            // by a switch-off (sunrise teardown) or the boot stale-gate.

            // ── Wake ─────────────────────────────────────────────
            wakeup_and_start_peripherals(false);
            set_volume(0, 0);

            // LVGL state and buffers are intact from before sleep — just resume
            __atomic_store_n(&show_gui, true, __ATOMIC_RELEASE);
#endif
            // ── Sunrise ──────────────────────────────────────────
            alarm_sunrise_run(alarm.hour, alarm.minute);

            // Never returns — user powers off with switch
            while (1) tight_loop_contents();
        }

        // Save prev states for edge detection next iteration
        prev_left  = btn_left;
        prev_right = btn_right;
        prev_up    = btn_up;
        prev_down  = btn_down;
        prev_start = btn_start;
        prev_sel   = btn_sel;
        prev_a     = btn_a;
        prev_b     = btn_b;
        prev_field = cur.field;

        // Drive LVGL with actual elapsed time — every iteration, regardless of input
        uint64_t now_us = time_us_64();
        uint32_t dt_ms  = (uint32_t)((now_us - last_lvgl_tick) / 1000u);
        last_lvgl_tick  = now_us;
        lv_tick_inc(dt_ms);
        lv_timer_handler();

        sleep_ms(10);  // ~100 Hz UI refresh; fast enough for snappy response
    }
}

// ── Crash/Brownout Resume ─────────────────────────────────────────
// Called once at boot, before the normal app launches. If an alarm was armed and
// we lost power UNEXPECTEDLY (a clean switch-off disarms — see Layer 1), pick up
// where we left off, gated by the wall clock (Layer 2) and an on-screen cancel
// prompt (Layer 3). Never returns if it resumes; returns (normal boot continues)
// otherwise.

// Decide what to do with an armed flag at boot, using an ABSOLUTE target epoch so
// there's no daily-wrap ambiguity. Returns -1 stale/missed (discard), 0 before
// the dawn window (sleep until it), 1 inside the window or just past (sunrise now).
static int alarm_resume_decide(const alarm_arm_state_t *s, const rtc_time_t *now,
                               int *mins_until) {
    struct tm tm_now;
    rtc_to_tm(now, &tm_now);
    time_t now_epoch = mktime(&tm_now);
    int64_t delta = (int64_t)(uint32_t)s->target_epoch - (int64_t)now_epoch;  // secs to target

    if (mins_until) *mins_until = alarm_minutes_until(now, s->hour, s->minute);

    int dawn_s  = (int)s->window_min * 60;   // the window this alarm was armed with
    int grace_s = ALARM_RESUME_GRACE_MIN * 60;

    if (delta < -grace_s) return -1;   // target passed > grace ago → missed, discard
    if (delta <= dawn_s)  return  1;   // within [−grace, dawn] → fire the sunrise now
    return 0;                          // still before the dawn window → sleep until it
}

// Brief "press any key to cancel" screen. Returns true if the user cancelled.
// Assumes alarm_lvgl_init() has already run.
static bool alarm_resume_prompt_cancelled(const alarm_arm_state_t *s) {
    lv_obj_t *scr = lv_scr_act();
    lv_obj_set_style_bg_color(scr, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_clean(scr);

    lv_obj_t *lbl = lv_label_create(scr);
    lv_label_set_text_fmt(lbl, "Resuming alarm\n%02u:%02u %s\n\nPress any key to cancel",
        to_12h(s->hour), s->minute, is_pm(s->hour) ? "PM" : "AM");
    lv_obj_set_style_text_color(lbl, lv_color_hex(ALARM_COLOR_AMBER), 0);
    lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(lbl, LV_ALIGN_CENTER, 0, 0);

    lv_tick_inc(1);
    lv_timer_handler();
    __atomic_store_n(&show_gui, true, __ATOMIC_RELEASE);

    // Backlight on so the prompt is actually visible.
    lcd_led_duty_cycle = lcd_target_brightness ? lcd_target_brightness : ALARM_MAX_BRIGHTNESS;
    adjust_brightness(GPIO_LCD_LED, &lcd_led_duty_cycle, 0, true, false);

    // Drain any stale IOX interrupt so we don't read a phantom press on entry.
    if (!gpio_read(GPIO_IOX_nINT)) read_io_expander_states(0);

    uint64_t start = time_us_64();
    uint64_t last  = start;
    while ((time_us_64() - start) < 5000000ULL) {   // 5s cancel window
        if (!gpio_read(GPIO_IOX_nINT)) {
            read_io_expander_states(0);
            if (!gpio_read(IOX_B_START) || !gpio_read(IOX_B_A) || !gpio_read(IOX_B_B) ||
                !gpio_read(IOX_B_UP)    || !gpio_read(IOX_B_DOWN) ||
                !gpio_read(IOX_B_LEFT)  || !gpio_read(IOX_B_RIGHT))
                return true;
        }
        uint64_t now_us = time_us_64();
        lv_tick_inc((uint32_t)((now_us - last) / 1000u));
        last = now_us;
        lv_timer_handler();
        sleep_ms(20);
    }
    return false;
}

#if BOARD_HAS_RTC_WAKE
// Switched on before the dawn while the RTC still holds the wake: the user woke
// early, or is checking on it. Returns true if they cancelled the alarm.
// Keeping it is the default -- A, a timeout, or flipping the switch straight back
// off -- so a groggy on/off never loses an alarm. B acts on RELEASE (and a B
// already held at switch-on doesn't count), so a cancel can't carry a held B
// into the reboot's fast-boot shortcuts.
#define ALARM_EARLY_PROMPT_US 15000000ULL

static bool alarm_early_prompt_cancelled(const alarm_arm_state_t *s) {
    lv_obj_t *scr = lv_scr_act();
    lv_obj_set_style_bg_color(scr, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_clean(scr);

    lv_obj_t *lbl = lv_label_create(scr);
    lv_label_set_text_fmt(lbl, "Alarm set for %02u:%02u %s\n\nB: cancel alarm\nA: keep it\n\n"
                               "Switch OFF to save battery.",
        to_12h(s->hour), s->minute, is_pm(s->hour) ? "PM" : "AM");
    lv_obj_set_style_text_color(lbl, lv_color_hex(ALARM_COLOR_AMBER), 0);
    lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(lbl, LV_ALIGN_CENTER, 0, 0);

    lv_tick_inc(1);
    lv_timer_handler();
    __atomic_store_n(&show_gui, true, __ATOMIC_RELEASE);

    lcd_led_duty_cycle = lcd_target_brightness ? lcd_target_brightness : ALARM_MAX_BRIGHTNESS;
    adjust_brightness(GPIO_LCD_LED, &lcd_led_duty_cycle, 0, true, false);

    // Drain any stale IOX interrupt so we don't read a phantom press on entry.
    if (!gpio_read(GPIO_IOX_nINT)) read_io_expander_states(0);
    bool b_was_up = gpio_read(IOX_B_B);
    bool b_down   = false;

    uint64_t start = time_us_64();
    uint64_t last  = start;
    while ((time_us_64() - start) < ALARM_EARLY_PROMPT_US) {
        if (!gpio_read(GPIO_SW_OUT)) return false;          // straight back off = keep
        if (!gpio_read(GPIO_IOX_nINT)) read_io_expander_states(0);
        bool b_up = gpio_read(IOX_B_B);
        if (!b_up && b_was_up) b_down = true;               // a fresh press
        if (b_up && b_down) return true;                    // ...released: cancel
        b_was_up = b_up;
        if (!gpio_read(IOX_B_A) || !gpio_read(IOX_B_START)) return false;

        uint64_t now_us = time_us_64();
        lv_tick_inc((uint32_t)((now_us - last) / 1000u));
        last = now_us;
        lv_timer_handler();
        sleep_ms(20);
    }
    return false;
}
#endif

// Drop the armed alarm and carry on with a normal boot -- unless the RTC powered
// us up with the switch OFF. Then there is no normal boot to go to (the switch
// says off), so let go of the rail and power down.
static void alarm_discard(void) {
    bool rtc_woke = g_rtc_woke;   // alarm_arm_clear() resets it
    alarm_arm_clear();
    if (rtc_woke && !gpio_read(GPIO_SW_OUT)) {
#if ENABLE_SDCARD
        sd_settle_for_power_off();   // sd_boot_gate mounted the card on the way here
#endif
        release_power();
        sleep_ms(100);
        watchdog_reboot(0, 0, 0);    // fallback if Vcc somehow didn't drop
        while (1) tight_loop_contents();
    }
}

void alarm_resume_if_pending(void) {
    alarm_arm_state_t s;
    if (!alarm_arm_load(&s)) {
        // Nothing armed → normal boot. An RTC wake with nothing armed (a lost
        // SRAM, a wake nothing recorded) has no alarm to run: let it go.
        if (g_rtc_woke) alarm_discard();
        return;
    }

    // Restore the settings this alarm was ARMED with. The SD card isn't mounted
    // on this path, so battery-backed RTC SRAM is the only source; without this
    // a resumed alarm silently ramps on the compiled-in defaults instead.
    g_alarm_window_min        = s.window_min;
    g_alarm_sound_mode        = (alarm_sound_mode_t)s.sound_mode;
    g_alarm_brightness_preset = (alarm_brightness_preset_t)s.brightness_preset;

    int mins_until = 0;
    int decision;
    rtc_time_t now;
    if (mcp7940n_get_time_to(RTC_I2C_PORT, &now, 50000u)) {
        decision = alarm_resume_decide(&s, &now, &mins_until);
    } else if (g_rtc_woke) {
        // The clock won't read, but the RTC's own alarm match just powered us
        // up, which says it is one lead before the dawn window. Trust that.
        decision   = 0;
        mins_until = (int)s.window_min + (int)((ALARM_RTC_WAKE_LEAD_S + 59u) / 60u);
    } else {
        // RTC unreadable right now — can't gate safely. Leave the flag set and try
        // again on the next boot rather than risk a wrong-time resume.
        return;
    }
    if (decision < 0) { alarm_discard(); return; }   // stale/missed → discard, normal boot

    // Retry budget: bound how many times a crash/brownout can re-fire the alarm, so
    // a dying battery (or a recurring fault) can't reset-loop the device forever.
    // (Battery monitoring also catches this in production via ENABLE_BAT_MONITORING;
    // this is the always-on backstop.)
    if (s.retries >= ALARM_RESUME_MAX_RETRIES) { alarm_discard(); return; }

    // Switched on early, with the wake still sitting in the RTC (not fired, so
    // not g_rtc_woke): offer a cancel rather than silently re-entering the sleep.
    bool early_on = false;
#if BOARD_HAS_RTC_WAKE
    s_alarm_sw_seen_on = gpio_read(GPIO_SW_OUT);   // off here = an RTC wake
    early_on = !g_rtc_woke && decision == 0 && rtc_wake_state() == RTC_WAKE_ARMED;
#endif

    // Committed to resuming — keep the PWR LED dark for the session (see
    // run_alarm_clock). Done after the early-return gates so a normal boot keeps
    // its low-battery warning pulse.
    g_suppress_pwr_led_flash = true;
    remove_pwr_led_flash();

    last_used_app = APP_ALARM;

    // Bring LVGL up (also needed by the sunrise) and offer a cancel. Not on an
    // RTC wake: nobody asked for it, and lighting the panel a minute before a
    // dawn simulation is the one thing it mustn't do.
    alarm_lvgl_init();
#if BOARD_HAS_RTC_WAKE
    if (early_on) {
        if (alarm_early_prompt_cancelled(&s)) {
            alarm_arm_clear();
            watchdog_reboot(0, 0, 0);   // clean restart straight into a normal boot
            while (1) tight_loop_contents();
        }
        // Kept, and the switch went back off: sleep at the off floor, and the
        // RTC wakes us as planned. Kept with the switch on: fall through into
        // the dark alarm sleep below, exactly as if it had never been touched.
        if (!gpio_read(GPIO_SW_OUT)) alarm_switch_off_poweroff();
    } else
#endif
    if (!g_rtc_woke && alarm_resume_prompt_cancelled(&s)) {
        alarm_arm_clear();
        watchdog_reboot(0, 0, 0);   // clean restart straight into a normal boot
        while (1) tight_loop_contents();
    }

    // Count this attempt BEFORE (re)entering the alarm, so a crash during it is
    // recorded and ultimately bounded by the cap above. An early switch-on isn't
    // an attempt -- nothing crashed -- and counting it would let two sleepy
    // on/off checks in a night discard the alarm.
    if (!early_on) alarm_arm_set_retries(&s, (uint8_t)(s.retries + 1));

#if ENABLE_SOUND
    // Alarm audio decodes PCM_FRAME_COUNT frames/chunk; the boot DMA was sized for
    // GBC — give it the larger MP3-sized buffer (mirrors main.c's alarm launch).
    i2s_resize_dma(&i2s_config, PCM_FRAME_COUNT * I2S_DMA_WORDS_PER_FRAME);
#endif

    if (decision == 0) {
        // Still before the dawn window — go back to low-power sleep until it opens.
        lcd_led_duty_cycle = 0;
        adjust_brightness(GPIO_LCD_LED, &lcd_led_duty_cycle, 0, true, false);
        button_led_duty_cycle = 0;
        adjust_brightness(GPIO_BUTTON_LED, &button_led_duty_cycle, 0, true, false);
        pwr_led_duty_cycle = 0;
        adjust_brightness(GPIO_PWR_LED, &pwr_led_duty_cycle, 0, true, false);
        alarm_fill_screen_rgb(0, 0, 0);

        absolute_time_t armed_at = get_absolute_time();
        shutdown_lcd(true, true);
        decrease_pwr_brightness(MAX_BRIGHTNESS);
        gpio_write(IOX_AUDIO_EN, 0);
        hyper_underclock_cpu(true);
        sleep_ms(100);

        // alarm_sleep_loop arms the watchdog + holds power itself.
        alarm_sleep_loop(s.hour, s.minute, mins_until, armed_at);

        wakeup_and_start_peripherals(false);
        set_volume(0, 0);
        __atomic_store_n(&show_gui, true, __ATOMIC_RELEASE);
    } else {
        // decision == 1 (inside the window): peripherals are up from boot and we
        // fall straight through to the sunrise -- so, unlike the sleep path above,
        // wakeup_and_start_peripherals() never runs and NOTHING on this path has
        // ever called read_volume(). alarm_resume_if_pending() is invoked from
        // main.c BEFORE the launcher, and the launcher's play_startup_chime() is
        // the only volume poll on a normal boot; setup_dac() meanwhile powers the
        // class-D amp on unconditionally. The AUTO routing edge has therefore never
        // fired even once, and with headphones plugged in the alarm would ring out
        // of the SPEAKER as well as the jack, at the deliberate DAC_MAX_VOL_SPK
        // ramp. Settle the routing by hand.
        //
        // ROUTING ONLY -- read_volume() must NEVER be called anywhere on the
        // sunrise path. The sound ramp deliberately ignores the volume knob (it
        // only plays because the light didn't wake you, so it has to be able to),
        // and read_volume() would both overwrite that fade with the pot value every
        // 100ms and, with the pot turned down, mute_dac() + power_off_drivers()
        // into a SILENT alarm. Ringing when it shouldn't is recoverable; not
        // ringing is not.
        //
        // spk_on/spk_off rather than apply_audio_mode(): audio_mode is a MUSIC
        // setting read out of mp3.bin by the music app, which never ran on this
        // boot, so it is still the AUDIO_AUTO default -- and auto is what an alarm
        // wants regardless. prev is set to MATCH (not inverted): the routing is
        // correct as of now, so there is no stale edge to leave behind.
        detect_headphones();
        prev_headphones_present = headphones_present;
        if (headphones_present) spk_off();
        else                    spk_on();
    }
    // alarm_sunrise_run arms its own watchdog + holds power.

    // NOTE: the flag stays SET through the sunrise on purpose — a crash mid-sunrise
    // should reset → resume → re-fire. It's cleared only by a switch-off (sunrise
    // teardown) or the boot stale-gate.
    __atomic_store_n(&show_gui, true, __ATOMIC_RELEASE);
    alarm_sunrise_run(s.hour, s.minute);

    // Never returns — user powers off with the switch.
    while (1) tight_loop_contents();
}

// photo_viewer.h — Home-screen Photo Viewer app (APP_PHOTOS).
//
// A full-screen picture browser for every .png / .jpg / .jpeg on the SD card
// (game screenshots live in GBC/Saves/<rom>/screenshotN.png; a future camera
// will drop shots here too). Pictures are shown one at a time, newest-first by
// FAT creation date. The screen is 320x288 (UI_HIRES, see s_pv below): PNGs
// decode at their own size and one smaller than the panel -- every game
// screenshot: GB 160x144, GBA 240x160, NES 256x240 -- is drawn enlarged to fit
// it, nearest neighbour (photo_img_fit_zoom); JPEGs come off phones and cameras
// at sizes no heap here could hold, so jpeg.h scales them down to fit the panel
// during the decode and rotates them upright per their EXIF orientation.
//
//   Left / Right   previous / next picture
//   Up   / Down    jump back / forward 5
//   A              overlay menu: Set as Wallpaper / Delete / Info / Exit
//                  ("Set as Wallpaper" opens a second popup: Day / Night / Both)
//   B              exit to the home screen (reboots, like Settings)
//
// All of those work DURING a slow JPEG decode too: the decoder polls back into
// photo_decode_cancel_cb(), so a press abandons the picture and the direction is
// applied the moment it unwinds -- paging through a folder never gets stuck
// waiting on a 12MP photo it is about to leave anyway.
//
// "Set as Wallpaper" does not copy the file. The picture on screen has already
// been decoded and fitted to the panel, so it is written out as a pre-scaled
// cache (bg_cache_write in sd.h) at the HOME screen's size (160x144 unless
// HOME_HIRES: 46KB, even though Photos itself shows the picture at 320x288)
// instead of a multi-MB original -- and boot reads it with no decoder at all.
//
// A bottom overlay shows "N/M" and the picture's capture date/time; in-game
// screenshots also get a top banner with the game title. The title is recovered
// EXACTLY by matching the screenshot's (lossily-sanitized) save-folder name
// against the real ROM filenames found in the same card scan; if the ROM is no
// longer on the card it falls back to a prettified folder name.
//
// SD safety mirrors the music/gameplay apps: power is latched (hold_power) and
// the watchdog armed for the whole session so a mid-decode switch-off can't
// corrupt the card; the card stays mounted and the dog is fed every loop. A
// power-switch flip or low battery tears the card down cleanly before Vcc drops.
//
// Include order: AFTER sd.h (PNG decoder, top/bottom bars, launcher enum,
// str_endswith_ci, hold_power/watchdog helpers, PATH_MAX_LEN) and
// in_game_menu.h (pressed_edge). Header-only; run_photo_viewer() is dispatched
// from main.c when APP_PHOTOS is chosen and never returns (B reboots home, the
// power switch cuts Vcc).
#pragma once

// The two wallpapers the launcher loads. It shows the one matching the current
// day/night phase (the same phase that drives the LED brightness profiles), so
// "Set as Wallpaper" asks which slot to write: Day, Night, or Both. The
// launcher fades the picture in on the next boot. Kept in sync with
// LAUNCHER_BG_PATH / LAUNCHER_BG_NIGHT_PATH in sd.h.
#ifndef PHOTO_WALLPAPER_DAY_PATH
#define PHOTO_WALLPAPER_DAY_PATH    "homescreen/bg.png"
#endif
#ifndef PHOTO_WALLPAPER_NIGHT_PATH
#define PHOTO_WALLPAPER_NIGHT_PATH  "homescreen/bg_night.png"
#endif
// The same two slots for a JPEG photo: rather than re-encoding it as a PNG the
// file is copied under its own extension and the launcher looks for both.
// Kept in sync with LAUNCHER_BG_JPG_PATH / LAUNCHER_BG_NIGHT_JPG_PATH in sd.h.
#ifndef PHOTO_WALLPAPER_DAY_JPG_PATH
#define PHOTO_WALLPAPER_DAY_JPG_PATH    "homescreen/bg.jpg"
#endif
#ifndef PHOTO_WALLPAPER_NIGHT_JPG_PATH
#define PHOTO_WALLPAPER_NIGHT_JPG_PATH  "homescreen/bg_night.jpg"
#endif

#define PHOTO_PATH_MAX     256    // per-entry stored path cap (longer paths skipped)
#define PHOTO_MAX_COUNT    1200   // list cap (~305KB at this cap, see below)
#define PHOTO_ROM_MAX      512    // real ROM basenames collected for name recovery
#define PHOTO_ROM_NAME_MAX 96     // stored ROM basename cap (ext stripped)
#define PHOTO_JUMP_STEP    5      // Up/Down skip distance
#define PHOTO_DELETE_HOLD_MS 1000 // hold A this long to confirm a delete
#define PHOTO_BAR_IDLE_MS  3000   // fade the bottom bar out after this idle time
#define PHOTO_BAR_FADE_STEP  20   // per-loop opacity step for the bar fade

// --- 320x288 Photos (PHOTOS_HIRES) ------------------------------------------
// Every size below is written in 160x144 pixels and drawn through PVS(): x2 on
// the hi-res surface, so the bars and popups are the same ones -- text in the
// 10px face pixel-doubled (UI_HR_FONT), exactly as before -- and the PICTURE
// gets the whole 320x288: a GBA (240x160) or NES (256x240) screenshot shows
// every pixel instead of being squeezed to 160 wide.
// s_pv is set when the app starts and stays 1 if the surface can't come up.
static int s_pv = 1;
#define PVS(x)   ((x) * s_pv)
#define PV_W     PVS(DISP_HOR_RES)
#define PV_H     PVS(DISP_VER_RES)
#define PV_FONT  (s_pv > 1 ? UI_HR_FONT : UI_FONT_10)

// A picture smaller than the panel is drawn ENLARGED to fit it by LVGL's zoom
// (no second buffer), nearest neighbour so a screenshot's pixels stay sharp
// blocks: a 160x144 one is an exact 2x, exactly what the 2x scan-out made of it
// before. Uniform, so a picture keeps its shape (GBA 240x160 -> 320x213, NES
// 256x240 -> 307x288 between thin black bars). A picture that already fills the
// panel one way is drawn 1:1. 160x144 screen: always 1:1, as before.
static void photo_img_fit_zoom(lv_obj_t *img, int w, int h) {
    uint32_t z = LV_IMG_ZOOM_NONE;
    if (s_pv > 1 && w > 0 && h > 0) {
        uint32_t zw = ((uint32_t)PV_W << 8) / (uint32_t)w;
        uint32_t zh = ((uint32_t)PV_H << 8) / (uint32_t)h;
        z = zw < zh ? zw : zh;
        if (z < LV_IMG_ZOOM_NONE) z = LV_IMG_ZOOM_NONE;   // decodes are fitted down already
    }
    lv_img_set_antialias(img, false);
    lv_img_set_zoom(img, (uint16_t)z);
}

typedef struct {
    char     path[PHOTO_PATH_MAX];
    uint32_t crt;   // packed (fcrdate<<16 | fcrtime); newest = largest
} photo_entry_t;

// Session state, freed on exit.
//
// The two lists are allocated at their FULL cap up front (the scan does not
// know the count in advance) -- ~353KB together. Plain malloc: SRAM first,
// spilling into the big PSRAM pool. psram_malloc() is only for an allocation
// that must be FORCED out of SRAM, and it served a 384KB explicit heap at the time -- these
// lists took 92% of it for no reason, which is what left Zoom & Crop with
// nowhere to allocate (see photo_zoom_build_src).
static photo_entry_t *g_photos     = NULL;   // picture list
static int            g_photo_count = 0;
static int            g_photo_sel   = 0;

// Real ROM basenames (extension stripped) found during the same card scan, used
// to recover a screenshot's exact original game title from its sanitized folder.
static char         (*g_roms)[PHOTO_ROM_NAME_MAX] = NULL;   // ROM-name list
static int            g_pv_rom_count  = 0;

// The decoded pixel buffer currently on screen (owned here; freed on swap/exit).
static uint16_t      *g_photo_pix  = NULL;
static lv_img_dsc_t  *g_photo_dsc  = NULL;

// Shown in place of a picture the decoder could not read: a corrupt file, or a
// progressive JPEG (jpeg.h is baseline-only). Built once with the rest of the
// UI; photo_show_current() shows/hides it. NULL until then.
static lv_obj_t      *g_photo_err_lbl = NULL;

// The picture's size in the FILE, which is what Info shows. For a PNG it is the
// decoded size; a JPEG is scaled down during the decode, so the two differ and
// Info shows both ("3024x4032 -> 108x144").
static int            g_photo_src_w = 0;
static int            g_photo_src_h = 0;

// ---------------------------------------------------------------
// Zoom / crop.
//
// The picture on screen is scaled to fit the panel, so on a big photo every
// detail is thrown away before it is ever drawn. Zoom decodes the SAME file a
// second time at several times panel size, then point-samples a moving window
// of that into the display buffer -- so panning and zooming are a resample, not
// a re-decode, and stay instant.
//
// The working copy goes through PLAIN malloc, which is SRAM-first and spills
// into the big PSRAM pool when (as here) it cannot fit. psram_malloc() is only
// for forcing an allocation out of SRAM -- it serves a separate explicit (384KB at the time)
// heap, and using it here (while the picture lists were also on it) is what
// made every zoom fail with "Zoom unavailable".
//
// The framing survives leaving zoom mode, and "Set as Wallpaper" writes
// whatever is on screen, which is the whole point: it is how you crop a photo
// into a 160x144 wallpaper instead of accepting the letterboxed fit.
// ---------------------------------------------------------------
#define PHOTO_ZOOM_SRC_W   480    // 3x the 160x144 panel (1.5x the 320x288 one):
#define PHOTO_ZOOM_SRC_H   432    // ~414KB, and for a big JPEG still the cheap
                                  // 1/8 TJpgDec descale
#define PHOTO_ZOOM_MAX_LVL 3      // 1 = fill the screen, 2 = 2x that, 3 = 3x
// Pan: a SMALL step per press, the same distance on screen at every level
// (the old step, a fraction of the viewport, was ~26 screen pixels at 2x on a
// screenshot). Holding then GLIDES, by time rather than per loop, speeding up
// the longer it is held. It used to repeat that small step every 40 ms, which
// at 3x on a GBA shot (a 59x53 window) rounded down to 1 source pixel a step:
// ~7 s to cross the picture, ~15 s once the 320x288 redraws slowed the loop --
// it felt stuck in one region. Distances are kept in 1/256 source pixels, so
// nothing rounds away at any level, and a slow redraw makes bigger steps, not a
// slower pan.
#define PHOTO_ZOOM_PAN_PX          4     // a tap: screen pixels (of 160)
#define PHOTO_ZOOM_REPEAT_DELAY_MS 250   // hold this long before it glides
#define PHOTO_ZOOM_GLIDE_PPS       120   // then screen px/s (of 160): 3/4 screen/s...
#define PHOTO_ZOOM_GLIDE_PPS_MAX   480   // ...building to 3 screens/s
#define PHOTO_ZOOM_GLIDE_RAMP_MS   800   // over this long

typedef struct { uint32_t t_down; } photo_pan_rep_t;

// How far one direction moves the view this loop, in 1/256 screen pixels (of
// 160): PHOTO_ZOOM_PAN_PX on the press, then the glide for the dt_ms the loop
// took. Buttons are active-low (pressed = false), as pressed_edge() assumes.
static int32_t photo_pan_tick(photo_pan_rep_t *r, bool prev, bool cur,
                              uint32_t now, uint32_t dt_ms) {
    if (cur) return 0;                                    // not held
    if (prev) { r->t_down = now; return PHOTO_ZOOM_PAN_PX * 256; }   // just pressed
    uint32_t held = now - r->t_down;
    if (held < PHOTO_ZOOM_REPEAT_DELAY_MS) return 0;
    uint32_t ramp = held - PHOTO_ZOOM_REPEAT_DELAY_MS;
    if (ramp > PHOTO_ZOOM_GLIDE_RAMP_MS) ramp = PHOTO_ZOOM_GLIDE_RAMP_MS;
    uint32_t pps = PHOTO_ZOOM_GLIDE_PPS +
                   ((PHOTO_ZOOM_GLIDE_PPS_MAX - PHOTO_ZOOM_GLIDE_PPS) * ramp) / PHOTO_ZOOM_GLIDE_RAMP_MS;
    if (dt_ms > 100) dt_ms = 100;   // one long frame (a toast, a popup) doesn't fling it
    return (int32_t)((pps * dt_ms * 256u) / 1000u);
}

static uint16_t     *g_zoom_src = NULL;     // working copy (ordinary heap)
static int           g_zoom_src_w = 0, g_zoom_src_h = 0;
static uint16_t     *g_zoom_pix = NULL;     // panel-sized render target (PV_W x PV_H)
static lv_img_dsc_t *g_zoom_dsc = NULL;
static int           g_zoom_level = 0;      // 0 = not zoomed (the fitted view)
static int           g_zoom_cx = 0, g_zoom_cy = 0;   // viewport centre, src coords

static const char *photo_zoom_level_name(void) {
    switch (g_zoom_level) {
        case 1:  return "Fill";
        case 2:  return "2x";
        default: return "3x";
    }
}

// Drop every zoom buffer and go back to "showing the fitted decode". Called
// whenever the picture changes and on the way out of the app.
static void photo_zoom_free(void) {
    if (g_zoom_dsc) { free(g_zoom_dsc); g_zoom_dsc = NULL; }
    if (g_zoom_pix) { free(g_zoom_pix); g_zoom_pix = NULL; }
    if (g_zoom_src) { free(g_zoom_src); g_zoom_src = NULL; }
    g_zoom_src_w = g_zoom_src_h = 0;
    g_zoom_level = 0;
}

// The source rectangle shown at the current level: the largest window with the
// panel's aspect ratio that fits the source, divided down by the level.
static void photo_zoom_viewport(int *vw, int *vh) {
    int fw, fh;
    if ((int64_t)g_zoom_src_w * DISP_VER_RES >= (int64_t)g_zoom_src_h * DISP_HOR_RES) {
        fh = g_zoom_src_h;                                        // height-limited
        fw = (int)(((int64_t)g_zoom_src_h * DISP_HOR_RES) / DISP_VER_RES);
    } else {
        fw = g_zoom_src_w;                                        // width-limited
        fh = (int)(((int64_t)g_zoom_src_w * DISP_VER_RES) / DISP_HOR_RES);
    }
    int lvl = g_zoom_level < 1 ? 1 : g_zoom_level;
    *vw = fw / lvl; if (*vw < 1) *vw = 1;
    *vh = fh / lvl; if (*vh < 1) *vh = 1;
}

// Resample the current window into the 160x144 display buffer: area-averaged
// where the window is bigger than the panel (level 1 on a screenshot, the
// lower levels on a photo -- so it matches the fitted view and the wallpaper it
// becomes), point-sampled where it is enlarged (columns and rows worked out
// once each, a straight gather, keeping a pan responsive on PSRAM reads).
static void photo_zoom_render(void) {
    if (!g_zoom_src || !g_zoom_pix) return;
    int vw, vh;
    photo_zoom_viewport(&vw, &vh);

    int x0 = g_zoom_cx - vw / 2, y0 = g_zoom_cy - vh / 2;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x0 > g_zoom_src_w - vw) x0 = g_zoom_src_w - vw;
    if (y0 > g_zoom_src_h - vh) y0 = g_zoom_src_h - vh;

    if ((vw > PV_W || vh > PV_H) &&
        img_resample_rgb565(g_zoom_src, g_zoom_src_w, x0, y0, vw, vh,
                            g_zoom_pix, PV_W, PV_H)) {
        if (g_zoom_dsc) lv_obj_invalidate(lv_scr_act());
        return;
    }

    // Source column per screen column (640 B at 320 wide: heap, not stack or
    // .bss -- see the big-buffers rule; it only lives for this one render).
    const int pw = PV_W, ph = PV_H;
    uint16_t *colx = (uint16_t *)malloc((size_t)pw * sizeof(uint16_t));
    if (!colx) return;   // the old frame stays up
    for (int x = 0; x < pw; x++)
        colx[x] = (uint16_t)(x0 + ((int64_t)x * vw) / pw);

    for (int y = 0; y < ph; y++) {
        const uint16_t *srow = g_zoom_src +
            (size_t)(y0 + ((int64_t)y * vh) / ph) * g_zoom_src_w;
        uint16_t *drow = g_zoom_pix + (size_t)y * pw;
        for (int x = 0; x < pw; x++) drow[x] = srow[colx[x]];
        watchdog_update();
    }
    free(colx);
    if (g_zoom_dsc) lv_obj_invalidate(lv_scr_act());
}

// ---------------------------------------------------------------
// FAT date/time formatting: "YYYY-MM-DD HH:MM" from the packed crt.
// ---------------------------------------------------------------
static void photo_format_date(uint32_t crt, char *out, size_t out_sz) {
    if (crt == 0) { snprintf(out, out_sz, "----"); return; }
    uint16_t fdate = (uint16_t)(crt >> 16);
    uint16_t ftime = (uint16_t)(crt & 0xFFFF);
    unsigned year  = 1980 + ((fdate >> 9) & 0x7F);
    unsigned month = (fdate >> 5) & 0x0F;
    unsigned day   =  fdate       & 0x1F;
    unsigned hour  = (ftime >> 11) & 0x1F;
    unsigned min   = (ftime >> 5)  & 0x3F;
    snprintf(out, out_sz, "%04u-%02u-%02u %02u:%02u", year, month, day, hour, min);
}

// ---------------------------------------------------------------
// If `path` is an in-game screenshot (GBC/Saves/<rom>/screenshot*.png), copy the
// <rom> folder name into `out` and return true; otherwise false. Screenshots are
// the only files build_save_path() names "screenshot*.png", and their parent
// directory is the sanitized ROM name.
// ---------------------------------------------------------------
static bool photo_rom_name(const char *path, char *out, size_t out_sz) {
    const char *slash = strrchr(path, '/');
    if (!slash) return false;
    if (!is_screenshot_png_name(slash + 1)) return false;   // "screenshot*.png"
    const char *dir_end = slash;                 // the '/' right before the basename
    const char *q = dir_end;
    while (q > path && *(q - 1) != '/') q--;      // walk back to the parent-dir name
    size_t len = (size_t)(dir_end - q);
    if (len == 0 || len >= out_sz) return false;
    memcpy(out, q, len);
    out[len] = '\0';
    return true;
}

// ---------------------------------------------------------------
// Best-effort "un-sanitize" of a save-folder name back into a display title.
// build_save_path() collapses spaces/apostrophes/punctuation in the ROM name to
// '_', so we restore '_' -> space and squeeze repeated/edge spaces. The original
// apostrophes/punctuation can't be perfectly recovered (all became '_'), but the
// result reads cleanly, e.g. "Kirby_Tilt__n__Tumble" -> "Kirby Tilt n Tumble".
// ---------------------------------------------------------------
static void photo_prettify_rom(const char *in, char *out, size_t out_sz) {
    size_t o = 0;
    bool prev_space = true;   // start true so leading spaces are trimmed
    for (const char *p = in; *p && o + 1 < out_sz; p++) {
        char c = (*p == '_') ? ' ' : *p;
        if (c == ' ') {
            if (prev_space) continue;   // collapse runs + drop leading
            prev_space = true;
        } else {
            prev_space = false;
        }
        out[o++] = c;
    }
    while (o > 0 && out[o - 1] == ' ') o--;   // trim trailing
    out[o] = '\0';
}

// ---------------------------------------------------------------
// Replicate build_save_path()'s folder sanitizer: keep [A-Za-z0-9_-], map every
// other char to '_'. Used to match a real ROM basename back to its save folder.
// ---------------------------------------------------------------
static void photo_sanitize(const char *in, char *out, size_t out_sz) {
    size_t o = 0;
    for (const char *p = in; *p && o + 1 < out_sz; p++) {
        char c = *p;
        bool keep = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                    (c >= '0' && c <= '9') || c == '_' || c == '-';
        out[o++] = keep ? c : '_';
    }
    out[o] = '\0';
}

// ---------------------------------------------------------------
// Resolve a screenshot's save-folder name to the EXACT original game title by
// matching it against the real ROM filenames collected during the scan (each
// sanitized the same way build_save_path() did). Returns true + the real name on
// a hit; false if no ROM on the card maps to this folder.
// ---------------------------------------------------------------
static bool photo_rom_match_real(const char *folder, char *out, size_t out_sz) {
    char sane[PHOTO_ROM_NAME_MAX];
    for (int i = 0; i < g_pv_rom_count; i++) {
        photo_sanitize(g_roms[i], sane, sizeof(sane));
        if (strcmp(sane, folder) == 0) {
            strncpy(out, g_roms[i], out_sz - 1);
            out[out_sz - 1] = '\0';
            return true;
        }
    }
    return false;
}

// ---------------------------------------------------------------
// Full display title for an in-game screenshot: the exact ROM name if the game
// is still on the card, otherwise a best-effort prettified folder name. Returns
// false for non-screenshot pictures.
// ---------------------------------------------------------------
static bool photo_rom_title(const char *path, char *out, size_t out_sz) {
    char folder[PHOTO_ROM_NAME_MAX];
    if (!photo_rom_name(path, folder, sizeof(folder))) return false;
    if (photo_rom_match_real(folder, out, out_sz)) return true;   // exact original name
    photo_prettify_rom(folder, out, out_sz);                      // fallback approximation
    return true;
}

// True when `path` (card-relative, as built by the scan) IS one of the two
// launcher wallpapers rather than a picture the user took. Compares the whole
// path, not just the tail, so a photo the user happens to store as
// "vacation/bg.png" is still listed.
static bool photo_is_wallpaper_path(const char *path) {
    static const char *const wp[4] = { PHOTO_WALLPAPER_DAY_PATH,
                                       PHOTO_WALLPAPER_NIGHT_PATH,
                                       PHOTO_WALLPAPER_DAY_JPG_PATH,
                                       PHOTO_WALLPAPER_NIGHT_JPG_PATH };
    for (int i = 0; i < 4; i++)
        if (strlen(path) == strlen(wp[i]) && str_endswith_ci(path, wp[i])) return true;
    return false;
}

// ---------------------------------------------------------------
// Recursive scan: collect every *.png on the mounted card into g_photos.
// Modeled on find_random_screenshot_recursive(); the caller has latched power
// and armed the watchdog. Returns false if a switch-off / low-battery abort was
// detected mid-scan (so the caller can power down cleanly).
// ---------------------------------------------------------------
static bool photo_scan_dir(const char *dir) {
    DIR     *d   = (DIR *)malloc(sizeof(DIR));
    FILINFO *fno = (FILINFO *)malloc(sizeof(FILINFO));
    char    *child = (char *)malloc(PHOTO_PATH_MAX);   // off the stack (deep recursion)
    if (!d || !fno || !child) { free(d); free(fno); free(child); return true; }

    bool alive = true;
    if (f_opendir(d, dir) != FR_OK) { free(d); free(fno); free(child); return true; }

    for (;;) {
        if (f_readdir(d, fno) != FR_OK || fno->fname[0] == 0) break;
        watchdog_update();
        // Bail the whole scan on a switch-off / low battery.
        if (!gpio_read(GPIO_SW_OUT) || low_power_shutdown) { alive = false; break; }
        if (g_photo_count >= PHOTO_MAX_COUNT) break;

        const char *name = (const char *)fno->fname;
        if (name[0] == '.') continue;   // skip ".", "..", and hidden entries

        int n;
        if (dir[0]) n = snprintf(child, PHOTO_PATH_MAX, "%s/%s", dir, name);
        else        n = snprintf(child, PHOTO_PATH_MAX, "%s", name);
        if (n <= 0 || n >= PHOTO_PATH_MAX) continue;   // too long to store — skip

        if (fno->fattrib & AM_DIR) {
            if (!photo_scan_dir(child)) { alive = false; break; }
        } else if (str_endswith_ci(name, ".png") || jpg_is_jpeg_name(name)) {
            // Skip the launcher's wallpapers: they're byte copies made by
            // "Set as Wallpaper", not real photos, so listing them would just
            // duplicate the original the user copied from.
            if (photo_is_wallpaper_path(child)) continue;
            photo_entry_t *e = &g_photos[g_photo_count++];
            memcpy(e->path, child, (size_t)n + 1);
            e->crt = ((uint32_t)fno->fcrdate << 16) | fno->fcrtime;
        } else if (g_roms && g_pv_rom_count < PHOTO_ROM_MAX &&
                   (has_gb_extension(name) || has_gg_extension(name) ||
                    has_sms_extension(name) || has_nes_extension(name) ||
                    (ENABLE_GBA && has_gba_extension(name)))) {
            // Real ROM: stash its basename (extension stripped) for name recovery.
            char *slot = g_roms[g_pv_rom_count];
            strncpy(slot, name, PHOTO_ROM_NAME_MAX - 1);
            slot[PHOTO_ROM_NAME_MAX - 1] = '\0';
            char *dot = strrchr(slot, '.');
            if (dot) *dot = '\0';
            g_pv_rom_count++;
        }
    }

    f_closedir(d);
    free(d); free(fno); free(child);
    return alive;
}

// Newest-first: larger packed crt sorts earlier. Ties fall back to path so the
// order is stable/deterministic.
static int photo_cmp_newest(const void *a, const void *b) {
    const photo_entry_t *x = (const photo_entry_t *)a;
    const photo_entry_t *y = (const photo_entry_t *)b;
    if (x->crt != y->crt) return (y->crt > x->crt) ? 1 : -1;
    return strcmp(x->path, y->path);
}

static void photo_shutdown_and_reboot(void);   // defined with the exit paths below
static bool photo_set_wallpaper(uint8_t slots); // zoom mode can install directly

// ---------------------------------------------------------------
// Mid-decode skip.
//
// A phone JPEG can be several seconds of blocking decode, and being stuck in
// one is exactly what happens when you are paging THROUGH a folder rather than
// looking at it. So the decoder polls back into here (g_jpg_cancel_cb) and a
// press abandons the picture: the direction is remembered and applied the
// moment the decode unwinds, so Left/Right/Up/Down keep navigating at button
// speed and B still leaves the app.
//
// The poll is throttled and only touches the I2C expander when nINT says
// something actually changed -- it runs inside the decode's inner loop.
// ---------------------------------------------------------------
#define PHOTO_CANCEL_POLL_US  40000   // at most 25 button polls a second

// Holding a direction keeps paging (the main loop): Left/Right one picture,
// Up/Down PHOTO_JUMP_STEP. After the first press waits PHOTO_NAV_REPEAT_DELAY_MS,
// one step every PHOTO_NAV_REPEAT_MS, each counted from when the previous
// picture went up -- so every picture is on screen at least that long, and a
// slow one just slows the hold down.
#define PHOTO_NAV_REPEAT_DELAY_MS  400   // same feel as the home screen strip
#define PHOTO_NAV_REPEAT_MS        150

// Which button a hold is on (the step alone can't say: PHOTO_JUMP_STEP may be 1).
enum { PV_NAV_LEFT, PV_NAV_RIGHT, PV_NAV_UP, PV_NAV_DOWN };
// Is that button down, given the four states (active-low: false = pressed)?
static inline bool photo_nav_held(int btn, bool l, bool r, bool u, bool d) {
    switch (btn) {
        case PV_NAV_LEFT:  return !l;
        case PV_NAV_RIGHT: return !r;
        case PV_NAV_UP:    return !u;
        default:           return !d;
    }
}

static int  g_photo_cancel_step = 0;      // list step to apply after an abort
static bool g_photo_cancel_exit = false;  // B was pressed: leave the app
static uint64_t s_pv_poll_next  = 0;
static bool s_pv_pu = 1, s_pv_pd = 1, s_pv_pl = 1, s_pv_pr = 1, s_pv_pb = 1;
// A held direction (set by the main loop around a show): its list step (0 =
// none) and button (PV_NAV_*). A
// slow decode that is still running when the hold's next step is due is
// abandoned in that direction, so holding pages through a folder of phone
// photos ("Loading..." each) instead of stopping on every one -- and the one
// it ends on decodes in full once the button is let go. s_pv_hold_first_us is
// when the hold's FIRST repeat is due (press + delay), so a single press that
// is merely slow to lift never skips the picture it asked for.
static int      g_photo_hold_step = 0;
static int      g_photo_hold_btn  = PV_NAV_RIGHT;
static uint64_t s_pv_hold_first_us = 0;
static uint64_t s_pv_hold_due_us  = 0;

// Snapshot the buttons as they are NOW, so the decode's poll only reacts to
// presses that happen from here on.
static void photo_cancel_arm(void) {
    g_photo_cancel_step = 0;
    g_photo_cancel_exit = false;
    read_io_expander_states(0);
    s_pv_pu = gpio_read(IOX_B_UP);   s_pv_pd = gpio_read(IOX_B_DOWN);
    s_pv_pl = gpio_read(IOX_B_LEFT); s_pv_pr = gpio_read(IOX_B_RIGHT);
    s_pv_pb = gpio_read(IOX_B_B);
    const uint64_t now = time_us_64();
    s_pv_poll_next = now + PHOTO_CANCEL_POLL_US;
    s_pv_hold_due_us = now + PHOTO_NAV_REPEAT_MS * 1000ULL;
    if (s_pv_hold_due_us < s_pv_hold_first_us) s_pv_hold_due_us = s_pv_hold_first_us;
}

static bool photo_decode_cancel_cb(void) {
    uint64_t now = time_us_64();
    if (now < s_pv_poll_next) return false;
    s_pv_poll_next = now + PHOTO_CANCEL_POLL_US;
    if (gpio_read(GPIO_IOX_nINT)) {
        // Nothing changed on the expander, so a direction that was held at the
        // last read still is. Page on once its step is due -- unless the list
        // is already at that end (the last picture must get to finish: a
        // step the clamp would undo would just decode this one again, forever).
        const int st = g_photo_hold_step;
        if (st && now >= s_pv_hold_due_us &&
            photo_nav_held(g_photo_hold_btn, s_pv_pl, s_pv_pr, s_pv_pu, s_pv_pd)) {
            int to = g_photo_sel + st;
            if (to < 0) to = 0;
            if (to > g_photo_count - 1) to = g_photo_count - 1;
            if (to != g_photo_sel) {
                g_photo_cancel_step = st;
                return true;
            }
        }
        return false;
    }

    read_io_expander_states(0);
    bool u = gpio_read(IOX_B_UP),   d = gpio_read(IOX_B_DOWN);
    bool l = gpio_read(IOX_B_LEFT), r = gpio_read(IOX_B_RIGHT);
    bool b = gpio_read(IOX_B_B);

    int  step = 0;
    if      (pressed_edge(s_pv_pl, l)) step = -1;
    else if (pressed_edge(s_pv_pr, r)) step = +1;
    else if (pressed_edge(s_pv_pu, u)) step = +PHOTO_JUMP_STEP;   // Up = forward
    else if (pressed_edge(s_pv_pd, d)) step = -PHOTO_JUMP_STEP;
    bool leave = pressed_edge(s_pv_pb, b);

    s_pv_pu = u; s_pv_pd = d; s_pv_pl = l; s_pv_pr = r; s_pv_pb = b;

    if (!step && !leave) return false;
    g_photo_cancel_step = step;
    g_photo_cancel_exit = leave;
    return true;
}

// Keep g_photo_sel inside the list. Both photo_update_overlay() and
// photo_show_current() call this, because the overlay now runs FIRST (see
// below) and would otherwise index the list with an unclamped selection.
static void photo_clamp_sel(void) {
    if (g_photo_sel < 0) g_photo_sel = 0;
    if (g_photo_sel >= g_photo_count) g_photo_sel = g_photo_count - 1;
}

// ---------------------------------------------------------------
// Decode + display the picture at g_photo_sel. Frees the previous buffer first
// to keep the SRAM peak to one image. `img` is the persistent full-screen
// lv_img; on failure it's hidden and false is returned.
// ---------------------------------------------------------------
// Let go of whatever is on screen: one decode's worth of SRAM, not two. The
// widget releases the descriptor BEFORE it is freed -- the "Loading" repaint
// runs LVGL while no picture is decoded, and a stale src would have it drawing
// out of freed memory. (The image cache is off, LV_IMG_CACHE_DEF_SIZE 0, so
// nothing else holds on to the buffer.) The zoom goes with it: a crop belongs
// to the picture that is leaving. Idempotent.
static void photo_release_shown(lv_obj_t *img) {
    lv_img_set_src(img, NULL);
    lv_obj_add_flag(img, LV_OBJ_FLAG_HIDDEN);
    photo_zoom_free();
    if (g_photo_dsc) { free(g_photo_dsc); g_photo_dsc = NULL; }
    if (g_photo_pix) { free(g_photo_pix); g_photo_pix = NULL; }
}

static bool photo_show_current(lv_obj_t *img) {
    photo_release_shown(img);

    if (g_photo_count <= 0) return false;
    photo_clamp_sel();

    const char *path = g_photos[g_photo_sel].path;
    uint16_t *pix = NULL; int w = 0, h = 0;
    bool ok;
    g_photo_src_w = g_photo_src_h = 0;
    if (jpg_is_jpeg_name(path)) {
        // A multi-megapixel JPEG is seconds of blocking decode (SD read +
        // huffman), with no LVGL running inside it -- say so first, and paint
        // it, or the browser just looks wedged on the previous picture.
        if (g_photo_err_lbl) {
            lv_label_set_text(g_photo_err_lbl, "Loading...");
            lv_obj_clear_flag(g_photo_err_lbl, LV_OBJ_FLAG_HIDDEN);
            lv_obj_move_foreground(g_photo_err_lbl);
            lv_tick_inc(1); lv_timer_handler();
        }
        // Fitted to the panel and rotated upright inside the decoder, so the
        // buffer that comes back is the same shape a screenshot's would be.
        // The hook is only installed around THIS call: a PNG decodes fast
        // enough not to need it, and nothing else in the firmware wants the
        // photo viewer's buttons.
        photo_cancel_arm();
        g_jpg_cancel_cb = photo_decode_cancel_cb;
        ok = jpg_load_rgb565_fit(path, PV_W, PV_H,
                                 &pix, &w, &h, &g_photo_src_w, &g_photo_src_h);
        g_jpg_cancel_cb = NULL;
    } else {
        ok = png_load_rgb565_inflate(path, &pix, &w, &h);
        // Record the file's own size for Info BEFORE fitting: a PNG decodes
        // 1:1, so anything bigger than the panel used to be shown centre-
        // cropped (and installed as a cropped wallpaper) while the same photo
        // as a JPEG was shown whole.
        g_photo_src_w = w; g_photo_src_h = h;
        if (ok) img_fit_to(&pix, &w, &h, PV_W, PV_H);
    }
    if (!ok) {
        // A skip is not a failure -- the caller is about to show something
        // else, so leave the notice on "Loading..." rather than blaming the file.
        if (g_photo_cancel_step || g_photo_cancel_exit) return false;
        if (g_photo_err_lbl) {
            lv_label_set_text(g_photo_err_lbl, "Can't show this picture");
            lv_obj_clear_flag(g_photo_err_lbl, LV_OBJ_FLAG_HIDDEN);
            lv_obj_move_foreground(g_photo_err_lbl);
        }
        return false;
    }
    if (g_photo_err_lbl) lv_obj_add_flag(g_photo_err_lbl, LV_OBJ_FLAG_HIDDEN);
    lv_img_dsc_t *dsc = launcher_wrap_img(pix, w, h, false);
    if (!dsc) { free(pix); return false; }   // already hidden above

    g_photo_pix = pix;
    g_photo_dsc = dsc;
    lv_img_set_src(img, dsc);
    photo_img_fit_zoom(img, w, h);
    lv_obj_center(img);
    lv_obj_clear_flag(img, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_background(img);   // stay behind the overlay labels
    return true;
}

// Update the overlays: N/M hugs the left, date/time hugs the right, and the top
// ROM-name banner (shown only for in-game screenshots, hidden otherwise).
static void photo_update_overlay(lv_obj_t *idx_lbl, lv_obj_t *date_lbl, lv_obj_t *rom_lbl) {
    photo_clamp_sel();
    char idx[24];
    if (g_zoom_level > 0)   // a crop survives leaving zoom mode -- say so
        snprintf(idx, sizeof(idx), "%d/%d  %s", g_photo_count ? g_photo_sel + 1 : 0,
                 g_photo_count, photo_zoom_level_name());
    else
        snprintf(idx, sizeof(idx), "%d/%d", g_photo_count ? g_photo_sel + 1 : 0, g_photo_count);
    lv_label_set_text(idx_lbl, idx);

    char date[24];
    photo_format_date(g_photo_count ? g_photos[g_photo_sel].crt : 0, date, sizeof(date));
    lv_label_set_text(date_lbl, date);
    lv_obj_align(date_lbl, LV_ALIGN_RIGHT_MID, PVS(-3), 0);   // re-hug right after text change

    lv_obj_t *bar = lv_obj_get_parent(rom_lbl);   // the full-width top banner
    char title[96];
    if (g_photo_count && photo_rom_title(g_photos[g_photo_sel].path, title, sizeof(title))) {
        lv_label_set_text(rom_lbl, title);         // truncates via LV_LABEL_LONG_DOT
        lv_obj_clear_flag(bar, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(bar);
    } else {
        lv_obj_add_flag(bar, LV_OBJ_FLAG_HIDDEN);
    }
}

// ---------------------------------------------------------------
// Refresh the bars, then decode + show the selection, honouring a mid-decode
// skip: a button pressed inside a slow JPEG aborts it and its direction is
// applied here, so holding Right through a folder of phone photos pages at
// button speed instead of decoding every one of them in full.
//
// The overlay is refreshed BEFORE the decode: photo_show_current() paints a
// "Loading..." frame for a JPEG, and whatever the bars say at that moment is
// what the user reads -- stale bars there showed the PREVIOUS picture's ROM
// banner, index and date.
// ---------------------------------------------------------------
static void photo_show_with_skip(lv_obj_t *img, lv_obj_t *ov,
                                 lv_obj_t *idx_lbl, lv_obj_t *date_lbl, lv_obj_t *rom_lbl) {
    for (;;) {
        photo_release_shown(img);          // clears the zoom BEFORE the bars read it
        photo_update_overlay(idx_lbl, date_lbl, rom_lbl);
        lv_obj_move_foreground(ov);        // keep the overlay above the picture
        photo_show_current(img);

        if (g_photo_cancel_exit) photo_shutdown_and_reboot();
        if (!g_photo_cancel_step) return;

        g_photo_sel += g_photo_cancel_step;
        photo_clamp_sel();
        g_photo_cancel_step = 0;
        // If the clamp left the selection where it was (the end of the list),
        // the next pass simply decodes this picture properly rather than
        // leaving a blank screen -- and can be skipped again by another press.
    }
}

// ---------------------------------------------------------------
// Small modal helpers. Each builds its own objects over the live photo, runs a
// self-contained input loop (feeding the watchdog), then deletes them — the
// photo + overlay underneath are untouched.
// ---------------------------------------------------------------

// A brief centered toast ("Wallpaper Set!") shown for `ms` milliseconds.
static void photo_toast(lv_obj_t *cont, const char *text, uint32_t ms) {
    lv_obj_t *box = lv_obj_create(cont);
    lv_obj_set_size(box, PVS(130), PVS(26));
    lv_obj_align(box, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_radius(box, PVS(6), 0);
    lv_obj_set_style_border_width(box, 0, 0);
    lv_obj_set_style_pad_all(box, 0, 0);
    lv_obj_set_style_bg_color(box, lv_color_hex(0x101010), 0);
    lv_obj_set_style_bg_opa(box, LV_OPA_80, 0);
    lv_obj_clear_flag(box, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_move_foreground(box);
    lv_obj_t *l = lv_label_create(box);
    lv_obj_set_style_text_font(l, PV_FONT, 0);
    lv_obj_set_style_text_color(l, lv_color_white(), 0);
    lv_label_set_text(l, text);
    lv_obj_center(l);

    uint64_t t0 = time_us_64();
    while ((time_us_64() - t0) / 1000 < ms) {
        if (!gpio_read(GPIO_SW_OUT) || low_power_shutdown) break;
        lv_tick_inc(5); lv_timer_handler();
        watchdog_update();
        sleep_ms(5);
    }
    lv_obj_del(box);
}

// Generic overlay list: an optional dimmed `title` line above `count` rows.
// Returns the picked index (0..count-1) or -1 on cancel (B). Both the top-level
// A menu and the "Set as:" wallpaper-slot popup are built from this.
#define PHOTO_MODAL_MAX_ROWS  5   // == the longest menu below, exactly
#define PHOTO_MODAL_ROW_H     18

static int photo_list_modal(lv_obj_t *cont, const char *title,
                            const char *const *opts, int count) {
    if (count > PHOTO_MODAL_MAX_ROWS) count = PHOTO_MODAL_MAX_ROWS;
    const int rows_y = PVS(title ? 16 : 2);   // first row's top, below the title line
    const int height = rows_y + count * PVS(PHOTO_MODAL_ROW_H) + PVS(10);

    lv_obj_t *panel = lv_obj_create(cont);
    lv_obj_set_size(panel, PVS(150), height);
    lv_obj_align(panel, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_radius(panel, PVS(8), 0);
    lv_obj_set_style_border_width(panel, 0, 0);
    lv_obj_set_style_pad_all(panel, PVS(4), 0);
    lv_obj_set_style_bg_color(panel, lv_color_hex(0x101010), 0);
    lv_obj_set_style_bg_opa(panel, LV_OPA_90, 0);
    lv_obj_set_scrollbar_mode(panel, LV_SCROLLBAR_MODE_OFF);
    lv_obj_clear_flag(panel, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_move_foreground(panel);

    if (title) {
        lv_obj_t *t = lv_label_create(panel);
        lv_obj_set_style_text_font(t, PV_FONT, 0);
        lv_obj_set_style_text_color(t, lv_color_hex(0xA0A0A0), 0);
        lv_obj_align(t, LV_ALIGN_TOP_LEFT, PVS(6), 0);
        lv_label_set_text(t, title);
    }

    lv_obj_t *rows[PHOTO_MODAL_MAX_ROWS];
    for (int i = 0; i < count; i++) {
        rows[i] = lv_label_create(panel);
        lv_obj_set_style_text_font(rows[i], PV_FONT, 0);
        lv_obj_align(rows[i], LV_ALIGN_TOP_LEFT, PVS(6), rows_y + i * PVS(PHOTO_MODAL_ROW_H));
    }

    int sel = 0;
    bool up=1, down=1, a=1, b=1, pu=1, pd=1, pa=1, pb=1;
    read_io_expander_states(0);
    pa = gpio_read(IOX_B_A); pb = gpio_read(IOX_B_B);
    pu = gpio_read(IOX_B_UP); pd = gpio_read(IOX_B_DOWN);

    int result = -1;
    while (true) {
        if (!gpio_read(GPIO_IOX_nINT)) {
            read_io_expander_states(0);
            a  = gpio_read(IOX_B_A);  b  = gpio_read(IOX_B_B);
            up = gpio_read(IOX_B_UP); down = gpio_read(IOX_B_DOWN);
        }
        if (!gpio_read(GPIO_SW_OUT) || low_power_shutdown) { result = -1; break; }
        if (pressed_edge(pb, b)) { result = -1; break; }
        if (pressed_edge(pu, up))   sel = (sel == 0) ? count - 1 : sel - 1;
        if (pressed_edge(pd, down)) sel = (sel + 1) % count;
        if (pressed_edge(pa, a)) { result = sel; break; }

        for (int i = 0; i < count; i++) {
            lv_obj_set_style_text_color(rows[i],
                (i == sel) ? lv_color_hex(0xFFD54A) : lv_color_white(), 0);
            char t[28];
            snprintf(t, sizeof(t), "%s %s", (i == sel) ? ">" : " ", opts[i]);
            lv_label_set_text(rows[i], t);
        }

        pu = up; pd = down; pa = a; pb = b;
        lv_tick_inc(5); lv_timer_handler();
        watchdog_update();
        sleep_ms(5);
    }
    lv_obj_del(panel);
    return result;
}

// Top-level A menu.
static int photo_menu_modal(lv_obj_t *cont) {
    static const char *const opts[] = { "Set as Wallpaper", "Zoom & Crop",
                                        "Delete", "Info", "Exit" };
    return photo_list_modal(cont, NULL, opts, 5);
}

// Second popup: which wallpaper slot(s) the picture goes into. Returns a
// PHOTO_WP_* bitmask, or 0 if the user backed out with B.
#define PHOTO_WP_DAY    0x1
#define PHOTO_WP_NIGHT  0x2

static uint8_t photo_wallpaper_slot_modal(lv_obj_t *cont) {
    static const char *const opts[] = { "Day Wallpaper", "Night Wallpaper", "Both" };
    switch (photo_list_modal(cont, "Set as:", opts, 3)) {
        case 0:  return PHOTO_WP_DAY;
        case 1:  return PHOTO_WP_NIGHT;
        case 2:  return PHOTO_WP_DAY | PHOTO_WP_NIGHT;
        default: return 0;
    }
}

// Hold-to-confirm delete: A must be held for PHOTO_DELETE_HOLD_MS. Returns true
// to delete, false if released early or B/switch cancels.
static bool photo_confirm_delete(lv_obj_t *cont) {
    lv_obj_t *panel = lv_obj_create(cont);
    lv_obj_set_size(panel, PVS(150), PVS(44));
    lv_obj_align(panel, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_radius(panel, PVS(8), 0);
    lv_obj_set_style_border_width(panel, 0, 0);
    lv_obj_set_style_pad_all(panel, PVS(4), 0);
    lv_obj_set_style_bg_color(panel, lv_color_hex(0x300808), 0);
    lv_obj_set_style_bg_opa(panel, LV_OPA_90, 0);
    lv_obj_clear_flag(panel, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_move_foreground(panel);

    lv_obj_t *l = lv_label_create(panel);
    lv_obj_set_style_text_font(l, PV_FONT, 0);
    lv_obj_set_style_text_color(l, lv_color_white(), 0);
    lv_obj_align(l, LV_ALIGN_TOP_MID, 0, 0);
    lv_label_set_text(l, "Hold A to Delete");

    lv_obj_t *bar = lv_obj_create(panel);
    lv_obj_set_size(bar, 0, PVS(8));
    lv_obj_align(bar, LV_ALIGN_BOTTOM_LEFT, 0, 0);
    lv_obj_set_style_radius(bar, PVS(2), 0);
    lv_obj_set_style_border_width(bar, 0, 0);
    lv_obj_set_style_pad_all(bar, 0, 0);
    lv_obj_set_style_bg_color(bar, lv_color_hex(0xE04040), 0);

    bool a=1, b=1, pb=1;
    read_io_expander_states(0);
    pb = gpio_read(IOX_B_B);
    uint64_t hold_start = 0;
    bool result = false;

    while (true) {
        if (!gpio_read(GPIO_IOX_nINT)) {
            read_io_expander_states(0);
            a = gpio_read(IOX_B_A); b = gpio_read(IOX_B_B);
        }
        if (!gpio_read(GPIO_SW_OUT) || low_power_shutdown) { result = false; break; }
        if (pressed_edge(pb, b)) { result = false; break; }

        if (!a) {   // A held (active-low)
            if (hold_start == 0) hold_start = time_us_64();
            uint64_t held = (time_us_64() - hold_start) / 1000;
            if (held >= PHOTO_DELETE_HOLD_MS) { result = true; break; }
            lv_obj_set_width(bar, (lv_coord_t)((PVS(142) * held) / PHOTO_DELETE_HOLD_MS));
        } else {
            hold_start = 0;
            lv_obj_set_width(bar, 0);
        }

        pb = b;
        lv_tick_inc(5); lv_timer_handler();
        watchdog_update();
        sleep_ms(5);
    }
    lv_obj_del(panel);
    return result;
}

// ---------------------------------------------------------------
// Decode the current picture a second time, several times panel size, into
// PSRAM. Everything the zoom view draws comes from this one buffer.
//
// Everything here is ordinary heap (free()), so ownership stays uniform however
// the picture arrived. A PNG that is already inside the box is kept as it is --
// it is the decode buffer, no copy needed.
// ---------------------------------------------------------------
static bool photo_zoom_take(uint16_t **pix, int *w, int *h) {
    if (*w > PHOTO_ZOOM_SRC_W || *h > PHOTO_ZOOM_SRC_H)
        return img_fit_to(pix, w, h, PHOTO_ZOOM_SRC_W, PHOTO_ZOOM_SRC_H);
    return true;
}

static bool photo_zoom_build_src(void) {
    if (g_zoom_src) return true;                    // already built for this picture
    const char *path = g_photos[g_photo_sel].path;

    if (g_photo_err_lbl) {                          // the decode blocks; say so
        lv_label_set_text(g_photo_err_lbl, "Loading...");
        lv_obj_clear_flag(g_photo_err_lbl, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(g_photo_err_lbl);
        lv_tick_inc(1); lv_timer_handler();
    }

    uint16_t *pix = NULL; int w = 0, h = 0;
    bool ok;
    photo_cancel_arm();
    g_jpg_cancel_cb = photo_decode_cancel_cb;
    if (jpg_is_jpeg_name(path)) {
        ok = jpg_load_rgb565_fit(path, PHOTO_ZOOM_SRC_W, PHOTO_ZOOM_SRC_H,
                                 &pix, &w, &h, NULL, NULL);
    } else {
        ok = png_load_rgb565_inflate(path, &pix, &w, &h);
        if (ok && !photo_zoom_take(&pix, &w, &h)) { free(pix); pix = NULL; ok = false; }
    }
    g_jpg_cancel_cb = NULL;

    // A button pressed during the decode means "forget it" -- but B still
    // leaves the app. Either way the flags are consumed here, or they would
    // fire as a navigation the next time a picture is shown.
    if (g_photo_cancel_exit) photo_shutdown_and_reboot();
    bool cancelled = (g_photo_cancel_step != 0);
    g_photo_cancel_step = 0;
    g_photo_cancel_exit = false;

    if (g_photo_err_lbl) lv_obj_add_flag(g_photo_err_lbl, LV_OBJ_FLAG_HIDDEN);
    if (!ok) return false;                          // pix is NULL on every failure
    if (cancelled) { free(pix); return false; }

    g_zoom_src = pix; g_zoom_src_w = w; g_zoom_src_h = h;
    g_zoom_cx = w / 2; g_zoom_cy = h / 2;
    printf("[zoom] source %dx%d (%lu KB)\n", w, h,
           (unsigned long)(((size_t)w * h * sizeof(uint16_t)) / 1024));
    return true;
}

// Keep the viewport centre inside the source for the current level.
static void photo_zoom_clamp(void) {
    int vw, vh;
    photo_zoom_viewport(&vw, &vh);
    int minx = vw / 2, maxx = g_zoom_src_w - vw / 2;
    int miny = vh / 2, maxy = g_zoom_src_h - vh / 2;
    if (maxx < minx) maxx = minx;
    if (maxy < miny) maxy = miny;
    if (g_zoom_cx < minx) g_zoom_cx = minx;
    if (g_zoom_cx > maxx) g_zoom_cx = maxx;
    if (g_zoom_cy < miny) g_zoom_cy = miny;
    if (g_zoom_cy > maxy) g_zoom_cy = maxy;
}

// ---------------------------------------------------------------
// Zoom / crop mode. D-pad pans, A steps the zoom, START installs what is on
// screen as a wallpaper, B leaves -- KEEPING the framing, so the ordinary A
// menu can set it too and the bottom bar keeps showing the level.
// ---------------------------------------------------------------
static void photo_zoom_modal(lv_obj_t *cont, lv_obj_t *img, lv_obj_t *ov) {
    if (!photo_zoom_build_src()) {
        photo_toast(cont, "Zoom unavailable", 900);
        return;
    }
    if (!g_zoom_pix) {
        g_zoom_pix = (uint16_t *)malloc((size_t)PV_W * PV_H * sizeof(uint16_t));
        if (!g_zoom_pix) { photo_toast(cont, "Zoom unavailable", 900); return; }
        g_zoom_dsc = launcher_wrap_img(g_zoom_pix, PV_W, PV_H, false);
        if (!g_zoom_dsc) { free(g_zoom_pix); g_zoom_pix = NULL; photo_toast(cont, "Zoom unavailable", 900); return; }
    }
    if (g_zoom_level < 1) g_zoom_level = 1;
    photo_zoom_clamp();
    photo_zoom_render();
    lv_img_set_src(img, g_zoom_dsc);
    photo_img_fit_zoom(img, PV_W, PV_H);   // panel-sized: drawn 1:1
    lv_obj_center(img);
    lv_obj_clear_flag(img, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_background(img);

    // The zoom hint lives where the N/M bar does, so that bar steps aside for
    // the duration. The main loop's fade puts it back (and photo_update_overlay
    // then shows the level it was left at).
    lv_obj_add_flag(ov, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *hint = lv_label_create(cont);
    lv_obj_set_style_text_font(hint, PV_FONT, 0);
    lv_obj_set_style_text_color(hint, lv_color_white(), 0);
    lv_obj_set_style_bg_color(hint, lv_color_hex(0x101010), 0);
    lv_obj_set_style_bg_opa(hint, LV_OPA_70, 0);
    lv_obj_set_style_pad_all(hint, PVS(2), 0);
    lv_obj_set_style_radius(hint, PVS(4), 0);
    lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, PVS(-2));
    lv_obj_move_foreground(hint);

    bool up=1, down=1, left=1, right=1, a=1, b=1, start=1;
    bool pu=1, pd=1, pl=1, pr=1, pa=1, pb=1, ps=1;
    photo_pan_rep_t rep_l = {0}, rep_r = {0}, rep_u = {0}, rep_d = {0};
    read_io_expander_states(0);
    pu = gpio_read(IOX_B_UP);   pd = gpio_read(IOX_B_DOWN);
    pl = gpio_read(IOX_B_LEFT); pr = gpio_read(IOX_B_RIGHT);
    pa = gpio_read(IOX_B_A);    pb = gpio_read(IOX_B_B);
    ps = gpio_read(IOX_B_START);

    bool redraw = true;
    int32_t frac_x = 0, frac_y = 0;   // pan not yet applied, 1/256 source px
    uint32_t last_ms = to_ms_since_boot(get_absolute_time());
    while (true) {
        if (!gpio_read(GPIO_IOX_nINT)) {
            read_io_expander_states(0);
            up    = gpio_read(IOX_B_UP);    down  = gpio_read(IOX_B_DOWN);
            left  = gpio_read(IOX_B_LEFT);  right = gpio_read(IOX_B_RIGHT);
            a     = gpio_read(IOX_B_A);     b     = gpio_read(IOX_B_B);
            start = gpio_read(IOX_B_START);
        }
        if (!gpio_read(GPIO_SW_OUT) || low_power_shutdown) photo_shutdown_and_reboot();
        if (pressed_edge(pb, b)) break;

        int vw, vh;
        photo_zoom_viewport(&vw, &vh);

        const uint32_t now_ms = to_ms_since_boot(get_absolute_time());
        const uint32_t dt_ms  = now_ms - last_ms;
        last_ms = now_ms;
        // Screen distance (1/256 px of 160) -> source distance at this level.
        const int32_t sx = photo_pan_tick(&rep_r, pr, right, now_ms, dt_ms) -
                           photo_pan_tick(&rep_l, pl, left,  now_ms, dt_ms);
        const int32_t sy = photo_pan_tick(&rep_d, pd, down,  now_ms, dt_ms) -
                           photo_pan_tick(&rep_u, pu, up,    now_ms, dt_ms);
        if (sx || sy) {
            frac_x += (int32_t)(((int64_t)sx * vw) / DISP_HOR_RES);
            frac_y += (int32_t)(((int64_t)sy * vh) / DISP_VER_RES);
            const int ix = frac_x / 256, iy = frac_y / 256;   // whole pixels, toward zero
            frac_x -= ix * 256;
            frac_y -= iy * 256;
            if (ix || iy) {
                g_zoom_cx += ix;
                g_zoom_cy += iy;
                redraw = true;
            }
        }
        if (pressed_edge(pa, a)) {
            g_zoom_level = (g_zoom_level % PHOTO_ZOOM_MAX_LVL) + 1;
            redraw = true;
        }
        if (pressed_edge(ps, start)) {
            uint8_t slots = photo_wallpaper_slot_modal(cont);
            if (slots) {
                bool ok = photo_set_wallpaper(slots);
                photo_toast(cont, ok ? "Wallpaper Set!" : "Set Failed", 900);
            }
            // The slot modal ran its own edge loop; re-seed every button.
            read_io_expander_states(0);
            up = pu = gpio_read(IOX_B_UP);     down  = pd = gpio_read(IOX_B_DOWN);
            left = pl = gpio_read(IOX_B_LEFT); right = pr = gpio_read(IOX_B_RIGHT);
            a = pa = gpio_read(IOX_B_A);       b     = pb = gpio_read(IOX_B_B);
            start = ps = gpio_read(IOX_B_START);
            lv_obj_move_foreground(hint);
            // A direction held through the popup starts over (a press, then
            // the glide from its slow end), not at the speed it had reached.
            rep_l.t_down = rep_r.t_down = rep_u.t_down = rep_d.t_down =
                last_ms = to_ms_since_boot(get_absolute_time());
        }

        if (redraw) {
            const int want_x = g_zoom_cx, want_y = g_zoom_cy;
            photo_zoom_clamp();
            // At an edge: drop the leftover fraction, so turning round moves at once.
            if (g_zoom_cx != want_x) frac_x = 0;
            if (g_zoom_cy != want_y) frac_y = 0;
            photo_zoom_render();
            char t[40];
            snprintf(t, sizeof(t), "%s  A:zoom START:set B:ok", photo_zoom_level_name());
            lv_label_set_text(hint, t);
            lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, PVS(-2));
            redraw = false;
            // Show it now rather than at LVGL's next 60 ms refresh: a held
            // direction then moves at the redraw rate (~20+ fps), not 16.
            lv_refr_now(NULL);
        }

        pu=up; pd=down; pl=left; pr=right; pa=a; pb=b; ps=start;
        lv_tick_inc(5); lv_timer_handler();
        watchdog_update();
        sleep_ms(5);
    }
    lv_obj_del(hint);
    lv_obj_clear_flag(ov, LV_OBJ_FLAG_HIDDEN);
}

// Info modal: path (basename), dimensions, capture date. Dismiss with A or B.
static void photo_info_modal(lv_obj_t *cont) {
    const char *path = g_photos[g_photo_sel].path;
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;

    // Dimensions: the file's own size, plus the on-screen size when the decode
    // had to shrink it (every JPEG bigger than the panel).
    int w = g_photo_src_w, h = g_photo_src_h;
    const lv_img_dsc_t *shown = g_zoom_pix ? g_zoom_dsc : g_photo_dsc;
    int sw = shown ? (int)shown->header.w : 0;
    int sh = shown ? (int)shown->header.h : 0;
    char dims[40];
    // "3024x4032 -> 108x144" is ~20 characters: still one line in the 142px
    // label, so the panel keeps its height.
    if (w <= 0 || h <= 0)
        snprintf(dims, sizeof(dims), "size unknown");   // the decode failed
    else if (sw && sh && (sw != w || sh != h))
        snprintf(dims, sizeof(dims), "%dx%d -> %dx%d", w, h, sw, sh);
    else
        snprintf(dims, sizeof(dims), "%dx%d", w, h);
    char date[24];
    photo_format_date(g_photos[g_photo_sel].crt, date, sizeof(date));
    char rom_title[96];
    bool has_rom = photo_rom_title(path, rom_title, sizeof(rom_title));

    lv_obj_t *panel = lv_obj_create(cont);
    lv_obj_set_size(panel, PVS(152), PVS(has_rom ? 80 : 66));
    lv_obj_align(panel, LV_ALIGN_CENTER, 0, 0);
    lv_obj_set_style_radius(panel, PVS(8), 0);
    lv_obj_set_style_border_width(panel, 0, 0);
    lv_obj_set_style_pad_all(panel, PVS(4), 0);
    lv_obj_set_style_bg_color(panel, lv_color_hex(0x101010), 0);
    lv_obj_set_style_bg_opa(panel, LV_OPA_90, 0);
    lv_obj_clear_flag(panel, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_move_foreground(panel);

    lv_obj_t *l = lv_label_create(panel);
    lv_obj_set_style_text_font(l, PV_FONT, 0);
    lv_obj_set_style_text_color(l, lv_color_white(), 0);
    lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(l, PVS(142));
    lv_obj_align(l, LV_ALIGN_TOP_LEFT, 0, 0);
    char buf[200];
    if (has_rom)
        snprintf(buf, sizeof(buf), "%s\nGame: %s\n%s\n%s", base, rom_title, dims, date);
    else
        snprintf(buf, sizeof(buf), "%s\n%s\n%s", base, dims, date);
    lv_label_set_text(l, buf);

    bool a=1, b=1, pa=1, pb=1;
    read_io_expander_states(0);
    pa = gpio_read(IOX_B_A); pb = gpio_read(IOX_B_B);
    while (true) {
        if (!gpio_read(GPIO_IOX_nINT)) {
            read_io_expander_states(0);
            a = gpio_read(IOX_B_A); b = gpio_read(IOX_B_B);
        }
        if (!gpio_read(GPIO_SW_OUT) || low_power_shutdown) break;
        if (pressed_edge(pa, a) || pressed_edge(pb, b)) break;
        pa = a; pb = b;
        lv_tick_inc(5); lv_timer_handler();
        watchdog_update();
        sleep_ms(5);
    }
    lv_obj_del(panel);
}

// ---------------------------------------------------------------
// Install the current picture as one of the launcher's wallpapers.
//
// Nothing is copied: the picture on screen has ALREADY been decoded and fitted
// to the panel, which is exactly what the launcher wants, so it is written
// straight out as a pre-scaled cache (bg_cache_write, see sd.h). A 4MB phone
// JPEG therefore costs 46KB on the card instead of 4MB (the home screen's
// 160x144; bg_cache_write area-averages Photos' bigger picture down to it), and
// boot reads it in one f_read with no decoder at all.
//
// The slot's hand-droppable .png/.jpg are removed on success: they would be a
// stale second wallpaper for the same slot, and the launcher prefers them over
// a cache whose source no longer matches.
// ---------------------------------------------------------------
static bool photo_install_wallpaper(const char *cache, const char *png, const char *jpg) {
    // Whatever is on screen: the zoom render when the user has cropped one,
    // the fitted decode otherwise.
    const uint16_t     *pix = g_zoom_pix ? g_zoom_pix : g_photo_pix;
    const lv_img_dsc_t *dsc = g_zoom_pix ? g_zoom_dsc : g_photo_dsc;
    if (!pix || !dsc) return false;                   // nothing decoded (bad file)

    f_mkdir("homescreen");   // FR_EXIST is fine

    if (!bg_cache_write(cache, pix, (int)dsc->header.w, (int)dsc->header.h,
                        BG_SRC_NONE, 0, 0))
        return false;

    f_unlink(png);           // FR_NO_FILE is fine (usually nothing there)
    f_unlink(jpg);
    return true;
}

// A wallpaper went in this session: the exit records Photos as the last-used
// app, so the home screen comes back on Photos. Browsing alone records nothing.
static bool g_photo_wallpaper_set = false;

// Install the current picture into every slot named by `slots` (PHOTO_WP_*).
// Both halves of "Both" are attempted even if the first fails, so a full card
// still leaves whichever copy fits; false if any one of them failed.
static bool photo_set_wallpaper(uint8_t slots) {
    bool ok = true;
    if (slots & PHOTO_WP_DAY)
        ok &= photo_install_wallpaper(LAUNCHER_BG_CACHE_PATH,
                                      PHOTO_WALLPAPER_DAY_PATH, PHOTO_WALLPAPER_DAY_JPG_PATH);
    if (slots & PHOTO_WP_NIGHT)
        ok &= photo_install_wallpaper(LAUNCHER_BG_NIGHT_CACHE_PATH,
                                      PHOTO_WALLPAPER_NIGHT_PATH, PHOTO_WALLPAPER_NIGHT_JPG_PATH);
    if (ok) g_photo_wallpaper_set = true;
    return ok;
}

// Remove g_photos[g_photo_sel] from the list (after a successful f_unlink) and
// keep the selection on the picture that shifts into its place.
static void photo_drop_current(void) {
    for (int i = g_photo_sel; i < g_photo_count - 1; i++)
        g_photos[i] = g_photos[i + 1];
    g_photo_count--;
    if (g_photo_sel >= g_photo_count) g_photo_sel = g_photo_count - 1;
    if (g_photo_sel < 0) g_photo_sel = 0;
}

// Free the card lists + the on-screen decode. Called on every exit path.
static void photo_free_all(void) {
    photo_zoom_free();
    if (g_photo_dsc) { free(g_photo_dsc); g_photo_dsc = NULL; }
    if (g_photo_pix) { free(g_photo_pix); g_photo_pix = NULL; }
    if (g_photos)    { free(g_photos); g_photos = NULL; }
    if (g_roms)      { free(g_roms); g_roms = NULL; }
    g_photo_count = 0;
    g_photo_sel   = 0;
    g_pv_rom_count   = 0;
}

// Clean teardown shared by the exit paths: unmount, drop power/watchdog, free.
// A power-switch flip or low battery lands here before Vcc falls.
static void photo_shutdown_and_reboot(void) {
    sd_card_t *pSD = sd_get_by_num(0);
    // This is the app's ONLY exit -- B, Exit, a delete, the power switch and a
    // low battery all land here, and every one of them can follow a write (a
    // wallpaper copy or an f_unlink). release_power() below is a real power cut
    // on the switch path, so the card has to be given time to commit first;
    // see [[project_sd_poweroff_settle]] -- "if adding a new save->power-off
    // path, call sd_settle_for_power_off() right before release_power()".
    if (g_photo_wallpaper_set) {
        // Photos' only system.bin write: make it the last-used app. Same
        // diff-gated save as a home-screen power-off; it mounts and unmounts
        // the card itself, and drops the panel (we reboot anyway).
        last_used_app = APP_PHOTOS;
        watchdog_update();
        menu_power_off_save_settings();
    }
    f_unmount(pSD->pcName);
    photo_free_all();
    sd_settle_for_power_off();
    release_power();
    sleep_ms(50);
    watchdog_disable();
    watchdog_reboot(0, 0, 0);
    while (1) tight_loop_contents();
}

// ================================================================
// Photo Viewer entry point — dispatched from main.c (APP_PHOTOS). Never returns
// (B / Exit reboots to the home screen; the power switch cuts Vcc).
// ================================================================
void run_photo_viewer(void) {
    // --- SD protection for the whole session (like play_mp3_stream): latch
    // power so a switch-off can't yank Vcc off the mounted card, and arm the
    // watchdog so a hang in a decode reboots instead of bricking. The card stays
    // mounted until an exit path unmounts it. ---
    hold_power();
    watchdog_enable(WATCHDOG_TIMEOUT_MS, true);
    gpio_write(IOX_AUDIO_EN, 0);        // no audio this whole app

    sd_card_t *pSD = sd_get_by_num(0);
    // Recovering mount: a card wedged by an earlier bus error is what made this
    // app report "no SD card" for a whole boot (see sd_mount_retry in sd.h).
    bool mounted = sd_mount_retry("photos");

    // --- LVGL bring-up (same hand-off as G-Meter/Settings: the launcher tore
    // LVGL down before dispatching us). ---
    lv_init();

    // 320x288 (UI_HIRES): the surface is laid over fb0-fb2 + lvgl_fb and
    // lv_buf1 is its draw buffer, so all five stay -- the ~138 KB the 160x144
    // path below hands back is what the bigger screen costs. The app has the
    // donated game RAM on top of the heap, and the 320x288 picture buffers
    // (zoom render, a fitted JPEG) go to PSRAM like the zoom source always has.
    s_pv = 1;
#if PHOTOS_HIRES
    if (lvgl_hires_display_begin()) s_pv = UI_HR_SCALE;
    else printf("[photos] hi-res surface unavailable -- 160x144\n");
#endif
    if (s_pv == 1) {
        // Reclaim RAM like the Steps/G-Meter/Music apps: free the dedicated LVGL
        // buffers and the spare GB framebuffer, and reuse the idle front_fb/write_fb
        // as LVGL's display + draw buffers (see step_app.h for why the aliasing is
        // safe through auto-sleep). fb_init() allocated fb2, lvgl_fb and lv_buf1
        // back to back, so this hands ~138 KB back as one run -- without it the
        // picture list's neighbours and every decode spilled to PSRAM.
        lvgl_free_buffers();
        if (free_fb) { free(free_fb); free_fb = NULL; }
        lvgl_fb = front_fb->data;
        lv_buf1 = (lv_color_t *)write_fb->data;
        for (size_t i = 0; i < (lvgl_fb_bytes / 2); i++) ((uint16_t*)lvgl_fb)[i] = 0x0000;

        static lv_disp_draw_buf_t draw_buf;
        lv_disp_draw_buf_init(&draw_buf, lv_buf1, NULL, DISP_HOR_RES * LV_BUF_LINES);
        lv_disp_drv_init(&disp_drv);
        disp_drv.hor_res  = DISP_HOR_RES;
        disp_drv.ver_res  = DISP_VER_RES;
        disp_drv.flush_cb = lvgl_flush_cb;
        disp_drv.draw_buf = &draw_buf;
        lv_disp_drv_register(&disp_drv);
    }

    g_rom_selector_has_bg = false;   // plain bars/theme, no launcher background

    lv_obj_t *cont = lv_obj_create(lv_scr_act());
    lv_obj_set_size(cont, PV_W, PV_H);
    lv_obj_center(cont);
    lv_obj_set_style_bg_color(cont, lv_color_hex(0x000000), 0);
    lv_obj_set_style_border_width(cont, 0, 0);
    lv_obj_set_style_pad_all(cont, 0, 0);
    lv_obj_set_scrollbar_mode(cont, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_bg_color(lv_scr_act(), lv_color_hex(0x000000), 0);

    // Full-screen picture layer.
    lv_obj_t *img = lv_img_create(cont);
    lv_obj_clear_flag(img, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_center(img);
    lv_obj_add_flag(img, LV_OBJ_FLAG_HIDDEN);

    // Bottom overlay: translucent bar with "N/M   date" (left) + "A:Menu" (right).
    lv_obj_t *ov = lv_obj_create(cont);
    lv_obj_set_size(ov, PV_W, PVS(16));
    lv_obj_align(ov, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_set_style_radius(ov, 0, 0);
    lv_obj_set_style_border_width(ov, 0, 0);
    lv_obj_set_style_pad_all(ov, 0, 0);
    lv_obj_set_style_bg_color(ov, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(ov, LV_OPA_50, 0);
    lv_obj_clear_flag(ov, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *idx_lbl = lv_label_create(ov);
    lv_obj_set_style_text_font(idx_lbl, PV_FONT, 0);
    lv_obj_set_style_text_color(idx_lbl, lv_color_white(), 0);
    lv_obj_align(idx_lbl, LV_ALIGN_LEFT_MID, PVS(3), 0);

    // Date/time hugs the right edge; the N/M index hugs the left (idx_lbl above).
    lv_obj_t *date_lbl = lv_label_create(ov);
    lv_obj_set_style_text_font(date_lbl, PV_FONT, 0);
    lv_obj_set_style_text_color(date_lbl, lv_color_white(), 0);
    lv_obj_align(date_lbl, LV_ALIGN_RIGHT_MID, PVS(-3), 0);
    lv_label_set_text(date_lbl, "");

    // Top banner: a full-width translucent bar (mirrors the bottom bar) showing
    // the ROM name, only for in-game screenshots. The centered label truncates
    // with an ellipsis when the name is too wide to fit.
    lv_obj_t *tov = lv_obj_create(cont);
    lv_obj_set_size(tov, PV_W, PVS(16));
    lv_obj_align(tov, LV_ALIGN_TOP_MID, 0, 0);
    lv_obj_set_style_radius(tov, 0, 0);
    lv_obj_set_style_border_width(tov, 0, 0);
    lv_obj_set_style_pad_all(tov, 0, 0);
    lv_obj_set_style_bg_color(tov, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(tov, LV_OPA_50, 0);
    lv_obj_clear_flag(tov, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(tov, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *rom_lbl = lv_label_create(tov);
    lv_obj_set_style_text_font(rom_lbl, PV_FONT, 0);
    lv_obj_set_style_text_color(rom_lbl, lv_color_white(), 0);
    lv_obj_set_style_text_align(rom_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(rom_lbl, LV_LABEL_LONG_DOT);
    lv_obj_set_width(rom_lbl, PV_W - PVS(8));
    lv_obj_align(rom_lbl, LV_ALIGN_CENTER, 0, 0);

    // Status label for the "Scanning..." / empty states (reuses the overlay).
    lv_label_set_text(idx_lbl, mounted ? "Scanning..." : "No SD card");
    __atomic_store_n(&show_gui, true, __ATOMIC_RELEASE);
    lv_tick_inc(1); lv_timer_handler();

    // --- Scan the whole card: collect .png/.jpg pictures (newest-first) and, in
    //     the same pass, real ROM basenames for exact screenshot title recovery. ---
    if (mounted) {
        g_photos = (photo_entry_t *)malloc(sizeof(photo_entry_t) * PHOTO_MAX_COUNT);
        g_roms   = (char (*)[PHOTO_ROM_NAME_MAX])malloc(PHOTO_ROM_MAX * PHOTO_ROM_NAME_MAX);
        g_photo_count = 0;
        g_pv_rom_count   = 0;
        g_photo_sel   = 0;
        if (g_photos) {
            if (!photo_scan_dir("")) {   // aborted by switch-off / low battery
                photo_shutdown_and_reboot();
            }
            qsort(g_photos, g_photo_count, sizeof(photo_entry_t), photo_cmp_newest);
        }
    }

    // --- Empty / error state: show a message, wait for B, then reboot home. ---
    if (g_photo_count <= 0) {
        lv_label_set_text(date_lbl, "B:Home");
        lv_label_set_text(idx_lbl, mounted ? "No photos found" : "No SD card");
        bool b=1, pb=1;
        read_io_expander_states(0); pb = gpio_read(IOX_B_B);
        while (true) {
            if (!gpio_read(GPIO_IOX_nINT)) { read_io_expander_states(0); b = gpio_read(IOX_B_B); }
            if (!gpio_read(GPIO_SW_OUT) || low_power_shutdown || pressed_edge(pb, b))
                photo_shutdown_and_reboot();
            pb = b;
            lv_tick_inc(5); lv_timer_handler();
            watchdog_update();
            sleep_ms(5);
        }
    }

    // Undecodable-picture notice, hidden until a decode fails.
    g_photo_err_lbl = lv_label_create(cont);
    lv_obj_set_style_text_font(g_photo_err_lbl, PV_FONT, 0);
    lv_obj_set_style_text_color(g_photo_err_lbl, lv_color_white(), 0);
    lv_obj_set_style_text_align(g_photo_err_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_bg_color(g_photo_err_lbl, lv_color_hex(0x101010), 0);
    lv_obj_set_style_bg_opa(g_photo_err_lbl, LV_OPA_80, 0);
    lv_obj_set_style_pad_all(g_photo_err_lbl, PVS(4), 0);
    lv_obj_set_style_radius(g_photo_err_lbl, PVS(6), 0);
    lv_label_set_long_mode(g_photo_err_lbl, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(g_photo_err_lbl, PVS(130));
    lv_label_set_text(g_photo_err_lbl, "Can't show this picture");
    lv_obj_align(g_photo_err_lbl, LV_ALIGN_CENTER, 0, 0);
    lv_obj_add_flag(g_photo_err_lbl, LV_OBJ_FLAG_HIDDEN);

    // --- Show the first (newest) picture. ---
    photo_show_with_skip(img, ov, idx_lbl, date_lbl, rom_lbl);

    // --- Input loop. ---
    bool up=1, down=1, left=1, right=1, a=1, b=1;
    bool pu=1, pd=1, pl=1, pr=1, pa=1, pb=1;
    read_io_expander_states(0);
    pu = gpio_read(IOX_B_UP);   pd = gpio_read(IOX_B_DOWN);
    pl = gpio_read(IOX_B_LEFT); pr = gpio_read(IOX_B_RIGHT);
    pa = gpio_read(IOX_B_A);    pb = gpio_read(IOX_B_B);
#if JPG_BENCH
    bool psel = gpio_get(GPIO_B_SELECT);
#endif
    uint64_t last_tick = time_us_64();

    // Bottom-bar auto-fade: fully visible while the user interacts, then fades
    // out after PHOTO_BAR_IDLE_MS of no button activity; any press brings it back.
    lv_opa_t  bar_opa      = LV_OPA_COVER;
    uint64_t  last_activity = time_us_64();

    // Hold a direction to keep paging (PHOTO_NAV_REPEAT_*): the held step
    // (0 = none) and its button, when its next step is due, and whether it has
    // started repeating yet.
    int      nav_hold      = 0;
    int      nav_btn       = PV_NAV_RIGHT;
    uint64_t nav_due_us    = 0;
    bool     nav_repeating = false;

    while (true) {
        if (!gpio_read(GPIO_IOX_nINT)) {
            read_io_expander_states(0);
            up    = gpio_read(IOX_B_UP);    down  = gpio_read(IOX_B_DOWN);
            left  = gpio_read(IOX_B_LEFT);  right = gpio_read(IOX_B_RIGHT);
            a     = gpio_read(IOX_B_A);     b     = gpio_read(IOX_B_B);
        }

        // Power switch off / low battery: clean teardown before Vcc drops.
        if (!gpio_read(GPIO_SW_OUT) || low_power_shutdown) photo_shutdown_and_reboot();

        // B → exit to the home screen (reboot, like Settings).
        if (pressed_edge(pb, b)) photo_shutdown_and_reboot();

        // Any button edge counts as activity (wakes the bottom bar).
        bool activity = pressed_edge(pl, left) || pressed_edge(pr, right) ||
                        pressed_edge(pu, up)   || pressed_edge(pd, down)  ||
                        pressed_edge(pa, a);

        int old_sel = g_photo_sel;
        const uint64_t now_us = time_us_64();
        // A press moves at once and starts that button's hold.
#define PHOTO_NAV_PRESS(btn, step) do {                                   \
            g_photo_sel += (step);                                        \
            nav_hold = (step); nav_btn = (btn); nav_repeating = false;    \
            nav_due_us = now_us + PHOTO_NAV_REPEAT_DELAY_MS * 1000ULL;    \
        } while (0)
        if (pressed_edge(pl, left))  PHOTO_NAV_PRESS(PV_NAV_LEFT,  -1);
        if (pressed_edge(pr, right)) PHOTO_NAV_PRESS(PV_NAV_RIGHT, +1);
        if (pressed_edge(pu, up))    PHOTO_NAV_PRESS(PV_NAV_UP,    +PHOTO_JUMP_STEP);   // Up = forward
        if (pressed_edge(pd, down))  PHOTO_NAV_PRESS(PV_NAV_DOWN,  -PHOTO_JUMP_STEP);   // Down = back
#undef PHOTO_NAV_PRESS
        // Still holding it: keep going once the next step is due.
        if (nav_hold && !photo_nav_held(nav_btn, left, right, up, down)) {
            nav_hold = 0;
        } else if (nav_hold && g_photo_sel == old_sel && now_us >= nav_due_us) {
            g_photo_sel += nav_hold;
            nav_repeating = true;
            activity = true;            // keeps the bars up while it pages
        }
        if (g_photo_sel < 0) g_photo_sel = 0;
        if (g_photo_sel >= g_photo_count) g_photo_sel = g_photo_count - 1;
        if (g_photo_sel != old_sel) {
            // Let a slow JPEG decode give way to the hold too (see
            // photo_decode_cancel_cb), but never before the hold's first repeat.
            g_photo_hold_step  = nav_hold;
            g_photo_hold_btn   = nav_btn;
            s_pv_hold_first_us = nav_repeating ? 0 : nav_due_us;
            photo_show_with_skip(img, ov, idx_lbl, date_lbl, rom_lbl);
            g_photo_hold_step  = 0;
            s_pv_hold_first_us = 0;
            // The next step counts from THIS picture being up, so each one is
            // seen for at least PHOTO_NAV_REPEAT_MS however long it took.
            const uint64_t shown_until = time_us_64() + PHOTO_NAV_REPEAT_MS * 1000ULL;
            if (nav_due_us < shown_until) nav_due_us = shown_until;
            // A skip consumed button edges of its own; re-seed the loop's
            // previous states or the press that skipped fires a second time.
            read_io_expander_states(0);
            up = pu = gpio_read(IOX_B_UP);    down  = pd = gpio_read(IOX_B_DOWN);
            left = pl = gpio_read(IOX_B_LEFT); right = pr = gpio_read(IOX_B_RIGHT);
            a = pa = gpio_read(IOX_B_A);      b     = pb = gpio_read(IOX_B_B);
        }

        // A → overlay menu.
        if (pressed_edge(pa, a)) {
            int choice = photo_menu_modal(cont);
            if (choice == 0) {                       // Set as Wallpaper -> Day/Night/Both
                uint8_t slots = photo_wallpaper_slot_modal(cont);
                if (slots) {
                    bool ok = photo_set_wallpaper(slots);
                    photo_toast(cont, ok ? "Wallpaper Set!" : "Set Failed", 900);
                }
            } else if (choice == 1) {                // Zoom & Crop
                photo_zoom_modal(cont, img, ov);
            } else if (choice == 2) {                // Delete (hold-to-confirm)
                if (photo_confirm_delete(cont)) {
                    if (f_unlink(g_photos[g_photo_sel].path) == FR_OK) {
                        photo_drop_current();
                        if (g_photo_count <= 0) {
                            lv_obj_add_flag(img, LV_OBJ_FLAG_HIDDEN);
                            photo_update_overlay(idx_lbl, date_lbl, rom_lbl);
                            photo_toast(cont, "No photos left", 900);
                            photo_shutdown_and_reboot();
                        }
                        photo_show_with_skip(img, ov, idx_lbl, date_lbl, rom_lbl);
                    } else {
                        photo_toast(cont, "Delete Failed", 900);
                    }
                }
            } else if (choice == 3) {                // Info
                photo_info_modal(cont);
            } else if (choice == 4) {                // Exit
                photo_shutdown_and_reboot();
            }
            photo_update_overlay(idx_lbl, date_lbl, rom_lbl);
            lv_obj_move_foreground(ov);
            nav_hold = 0;   // a direction held through the menu starts over
            // The menu's A/B press is drained by its own edge loop, and a
            // post-delete decode may have consumed d-pad edges of its own
            // (photo_decode_cancel_cb) -- re-seed every button, not just A/B.
            read_io_expander_states(0);
            up   = pu = gpio_read(IOX_B_UP);    down  = pd = gpio_read(IOX_B_DOWN);
            left = pl = gpio_read(IOX_B_LEFT);  right = pr = gpio_read(IOX_B_RIGHT);
            a    = pa = gpio_read(IOX_B_A);     b     = pb = gpio_read(IOX_B_B);
        }

        pu=up; pd=down; pl=left; pr=right; pa=a; pb=b;

#if JPG_BENCH
        // SELECT -> time a full-size decode of the JPEG on screen (jpeg.h).
        bool sel = gpio_get(GPIO_B_SELECT);
        if (pressed_edge(psel, sel) && g_photo_count > 0 &&
            jpg_is_jpeg_name(g_photos[g_photo_sel].path)) {
            char msg[40];
            jpg_bench_file(g_photos[g_photo_sel].path, msg, sizeof msg);
            photo_toast(cont, msg, 2500);
            sel = gpio_get(GPIO_B_SELECT);
        }
        psel = sel;
#endif

        // Overlay auto-fade: bump the timer on activity, then ease bar_opa toward
        // full (recent activity) or transparent (idle > PHOTO_BAR_IDLE_MS). Both
        // the top ROM banner and the bottom info bar fade together.
        if (activity) last_activity = time_us_64();
        lv_opa_t target = ((time_us_64() - last_activity) >= PHOTO_BAR_IDLE_MS * 1000ULL)
                              ? LV_OPA_TRANSP : LV_OPA_COVER;
        if (bar_opa != target) {
            if (bar_opa < target)
                bar_opa = (bar_opa + PHOTO_BAR_FADE_STEP >= target) ? target : bar_opa + PHOTO_BAR_FADE_STEP;
            else
                bar_opa = (bar_opa - PHOTO_BAR_FADE_STEP <= target) ? target : bar_opa - PHOTO_BAR_FADE_STEP;
            lv_obj_set_style_opa(ov,  bar_opa, 0);   // bottom bar + its labels
            lv_obj_set_style_opa(tov, bar_opa, 0);   // top ROM banner + its label
        }

        uint64_t now = time_us_64();
        lv_tick_inc((uint32_t)((now - last_tick) / 1000));
        last_tick = now;
        lv_timer_handler();
        watchdog_update();
        sleep_ms(5);
        tight_loop_contents();
    }
}

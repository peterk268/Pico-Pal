#ifndef FILE_TRANSFER_H
#define FILE_TRANSFER_H

// ============================================================================
// File Transfer — put files on the SD card from a computer or a phone.
// (docs/wifi-file-transfer.md; launcher icon between G-Meter and Settings.)
//
// Two transports, one screen:
//
//   USB   the card appears on a host computer as a mass-storage drive. The
//         RP2350 unmounts its own FatFs and serves raw sectors over TinyUSB
//         (usb_msc.h). No co-processor involved, so this half of the app also
//         exists on boards built with ENABLE_ESP=0.
//
//   Wi-Fi the ESP32 raises its own WPA2 access point and serves the card as a
//         web file manager at http://picopal.local/ (or http://192.168.4.1/).
//         The handheld has no keyboard, so it never joins a network -- it
//         HOSTS one, displays the password, and you type that on a device that
//         does have a keyboard.
//
// THE APP OPENS IN USB MODE. It is instant, needs no credentials typed off a
// 160x144 screen, charges the battery while it runs, is several times faster
// than the 16 MHz SoftAP path, and needs no ESP at all -- whereas Wi-Fi stops
// Bluetooth on the co-processor, takes seconds to raise and drains the pack.
// So USB is the default and A switches to Wi-Fi, rather than asking a question
// on entry that the device can mostly answer for itself.
//
// EXACTLY ONE FILESYSTEM OWNER, ALWAYS. Both transports take the card away from
// our own FatFs, and each mode returns it before handing over to the other:
//
//   USB    unmount -> usb_msc_insert() -> [host owns the FAT] -> remove -> mount
//   Wi-Fi  unmount -> SD_TAKE(MOUNT)   -> [ESP owns the FAT]  -> GIVE   -> mount
//
// so the switch between them always passes back through a mounted, consistent
// card rather than trying to hand a live filesystem sideways.
//
// THE SCREEN STAYS LIVE THROUGHOUT. That looks wrong next to the original
// cart-dump plan ("draw a static screen, then stop touching SPI"), but it is
// correct here: pixels reach the panel over the DPI path that core1 scans out
// of lvgl_fb, and lvgl_flush_cb only writes into that buffer (gpu.h). Only
// ILI9488 COMMAND writes go over the shared SPI bus, and this app issues none --
// no shutdown_lcd, no display_freeze, no start_lcd, for the whole session.
// Buttons and battery are on I2C and are unaffected.
//
// Header-only; run_file_transfer_app() is dispatched from main.c (APP_TRANSFER)
// and never returns — B ends the session and reboots back to the launcher, the
// same exit the Settings app uses. Include AFTER sd.h, usb_msc.h, esp_link.h
// and battery.h.
// ============================================================================

#include <stdarg.h>
#include "pico/rand.h"

#ifndef FT_LOOP_MS
#define FT_LOOP_MS      33
#endif

// A transfer session is long and idle by nature — the user is at their laptop,
// not holding the device — so the dog has to be wide enough to cover a stalled
// UART round trip without ever firing on a healthy wait.
#ifndef FT_WATCHDOG_MS
#define FT_WATCHDOG_MS  8000
#endif

#if ENABLE_ESP

// Status poll cadence. Each poll is one short UART round trip to the ESP; 500 ms
// keeps "1 device connected" feeling immediate without putting UART traffic in
// the way of an upload the ESP is servicing on the same chip.
#ifndef FT_POLL_MS
#define FT_POLL_MS      500
#endif

// Session clock for the lease, sent to the ESP in SD_TAKE (0 = the ESP's own
// 8 MHz default). 16 MHz is the CEILING here, and it is set by IDF, not by the
// card or the traces:
//
//   Every transfer on that bus is full duplex (SD needs MOSI high while
//   reading), and IDF refuses a full-duplex device fast enough to need dummy
//   cycles. SCK (ESP GPIO14) is the HSPI IOMUX pin but MOSI (25) and MISO (26)
//   are not, so the bus is GPIO-matrix routed and pays 25 ns of matrix delay on
//   top of its 25 ns input_delay_ns. That works out to 4 APB clocks, and the
//   rule is 80 MHz / clk > 4 -- so 20 MHz needs a dummy cycle and is rejected,
//   and 16 MHz (80/5) is the fastest legal rate.
//
// 20 MHz was tried on hardware 2026-09-01 and PANICKED the ESP mid-take (it
// came back as an unexplained SD_TAKE timeout). bus_up() on the ESP now clamps,
// so an over-fast value here costs speed rather than the session -- but set it
// to something legal anyway. The clock rides in the take request, so changing
// it needs no ESP reflash; SD_STATUS reports actual_hz if the clamp engages.
#ifndef FT_SESSION_HZ
#define FT_SESSION_HZ   16000000
#endif

// ---------------------------------------------------------------- credentials
//
// SSID: derived from the ESP's MAC. It is a name, not a secret, and the AP
// broadcasts its MAC as the BSSID anyway.
//
// PASSWORD: RANDOM, from the RP2350's hardware TRNG (pico_rand), generated the
// first time Wi-Fi is used and kept in /settings/wifi.txt so a phone remembers
// the network across sessions. It used to be FNV-1a(MAC + fixed salt) -- but
// the SoftAP BSSID (= STA MAC + 1 on IDF) is in every beacon and the salt is in
// the firmware, so anyone in radio range could compute it without ever seeing
// the screen. EN 18031-1 (RED cybersecurity) rejects exactly that: per-device
// passwords must not be derivable from public information such as a MAC.
//
// Deleting /settings/wifi.txt (over USB, or from the web file manager itself)
// rolls a new password on the next Wi-Fi session.
//
// The alphabet deliberately omits 0/O/1/l/I — this password gets read off a
// 160x144 screen and typed on a phone, and those four are where that goes wrong.
// 10 symbols from 31 = ~49.5 bits: out of reach of an offline WPA2 handshake
// crack, still short enough to type.
static const char ft_pw_alphabet[] = "abcdefghjkmnpqrstuvwxyz23456789";
#define FT_PW_LEN        10
#define FT_PW_FILE_PATH  SETTINGS_DIR "/wifi.txt"

static void ft_make_ssid(const uint8_t mac[6], char *out, size_t n) {
    snprintf(out, n, "PicoPal-%02X%02X", mac[4], mac[5]);
}

static bool ft_password_valid(const char *pw, size_t len) {
    if (len != FT_PW_LEN) return false;
    for (size_t i = 0; i < len; i++) {
        if (!strchr(ft_pw_alphabet, pw[i]) || pw[i] == '\0') return false;
    }
    return true;
}

static void ft_random_password(char out[FT_PW_LEN + 1]) {
    const unsigned alpha_n = sizeof(ft_pw_alphabet) - 1;            // 31
    const unsigned limit   = 256u - (256u % alpha_n);               // 248: no modulo bias
    size_t i = 0;
    while (i < FT_PW_LEN) {
        uint32_t r = get_rand_32();
        for (int b = 0; b < 4 && i < FT_PW_LEN; b++, r >>= 8) {
            unsigned byte = r & 0xFFu;
            if (byte < limit) out[i++] = ft_pw_alphabet[byte % alpha_n];
        }
    }
    out[FT_PW_LEN] = '\0';
}

// Needs the card MOUNTED. Loads the stored password, or rolls and stores a new
// one when the file is missing or not something we wrote. A failed write still
// returns a usable random password -- it just won't survive to the next session.
static void ft_load_or_create_password(char *out, size_t n) {
    FIL *f = (FIL *)calloc(1, sizeof(FIL));
    char buf[FT_PW_LEN + 4] = {0};
    UINT br = 0;

    if (f && f_open(f, FT_PW_FILE_PATH, FA_READ) == FR_OK) {
        f_read(f, buf, sizeof(buf) - 1, &br);
        f_close(f);
        while (br > 0 && (buf[br - 1] == '\n' || buf[br - 1] == '\r')) buf[--br] = '\0';
        if (ft_password_valid(buf, br)) {
            snprintf(out, n, "%s", buf);
            free(f);
            return;
        }
        printf("[file_transfer] %s unusable, rolling a new password\n", FT_PW_FILE_PATH);
    }

    char pw[FT_PW_LEN + 1];
    ft_random_password(pw);
    snprintf(out, n, "%s", pw);

    if (f) {
        f_mkdir(SETTINGS_DIR);
        UINT bw = 0;
        if (f_open(f, FT_PW_FILE_PATH, FA_WRITE | FA_CREATE_ALWAYS) == FR_OK) {
            f_write(f, pw, FT_PW_LEN, &bw);
            f_write(f, "\n", 1, &bw);
            f_close(f);
        } else {
            printf("[file_transfer] could not write %s\n", FT_PW_FILE_PATH);
        }
        free(f);
    }
}

#endif /* ENABLE_ESP */

// Human-readable size for the counters line.
static void ft_fmt_kib(char *buf, size_t n, uint32_t kib) {
    if (kib < 1024u)            snprintf(buf, n, "%lu KB", (unsigned long)kib);
    else if (kib < 1024u * 100) snprintf(buf, n, "%.1f MB", (double)kib / 1024.0);
    else                        snprintf(buf, n, "%lu MB", (unsigned long)(kib / 1024u));
}

// Bring-up instrumentation for the USB transport. Everything it prints goes to
// UART, NOT to USB serial -- the whole point of this app is that USB stdio is
// handed over, so a USB console cannot report on its own handover. The on-screen
// half needs no cable at all: the counters row carries a live state line, and a
// second counter that keeps ticking is proof the firmware is alive even when the
// host sees nothing. Set to 0 once this is validated on hardware.
#ifndef FT_USB_DEBUG
#define FT_USB_DEBUG 0
#endif

// Force the host to re-enumerate on entering/leaving USB mode instead of waiting
// for it to re-poll TEST UNIT READY. Bisect knob: with this off the device never
// leaves the bus, so if the drive appears with 0 and vanishes with 1, the
// disconnect/connect pair is the fault and nothing else is.
#ifndef FT_USB_REENUMERATE
#define FT_USB_REENUMERATE 1
#endif

// The FAT volume label the card is given before a USB session, so the drive is
// recognisably this device on the desktop whatever the card came labelled as.
#ifndef FT_VOLUME_LABEL
#define FT_VOLUME_LABEL "PICOPAL"
#endif

// ------------------------------------------------------------- on-screen log
//
// This device has no UART console attached, so a USB app cannot report on
// itself: the one transport that could carry a log is the one being handed
// away. So the trace goes on the panel. Six lines of scrollback, repainted and
// pumped through LVGL on every append, which also means a step that hangs
// leaves its own last line on screen as the marker for where it died.
#if FT_USB_DEBUG
#define FT_LOG_LINES 6
#define FT_LOG_COLS  34

static char      ft_log_buf[FT_LOG_LINES][FT_LOG_COLS];
static uint8_t   ft_log_n = 0;
static lv_obj_t *ft_log_label = NULL;
static char      ft_log_render[FT_LOG_LINES * FT_LOG_COLS + 8];

static void ft_log(const char *fmt, ...) {
    if (ft_log_n == FT_LOG_LINES) {         // scroll the oldest line off
        memmove(ft_log_buf[0], ft_log_buf[1], (FT_LOG_LINES - 1) * FT_LOG_COLS);
        ft_log_n = FT_LOG_LINES - 1;
    }
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(ft_log_buf[ft_log_n], FT_LOG_COLS, fmt, ap);
    va_end(ap);
    ft_log_n++;

    size_t o = 0;
    for (int i = 0; i < ft_log_n && o < sizeof(ft_log_render) - 1; i++) {
        o += snprintf(ft_log_render + o, sizeof(ft_log_render) - o,
                      "%s%s", i ? "\n" : "", ft_log_buf[i]);
    }
    printf("[ft-usb] %s\n", ft_log_buf[ft_log_n - 1]);
    if (ft_log_label) {
        lv_label_set_text(ft_log_label, ft_log_render);
        lv_tick_inc(1);
        lv_timer_handler();
    }
}
#else
#define ft_log(...) do { } while (0)
#endif

// ---------------------------------------------------------------------- state
//
// The label objects the two transports share. Each mode owns what it puts in
// them and clears what it does not use, so switching never leaves the other
// transport's text stranded on screen.
typedef struct {
    lv_obj_t *head, *ssid, *pass, *url, *stat, *count;
    lv_obj_t *bl, *br, *status_right;
} ft_ui_t;

// How a transport ended. Each mode has already returned the card and torn its
// own transport down by the time it returns one of these.
typedef enum {
    FT_EXIT_BACK,     // B: end the session and show the result screen
    FT_SWITCH_MODE,   // A: hand over to the other transport
    FT_EXIT_POWER,    // power switch flipped off mid-session
} ft_action_t;

// What the USB screen is showing. "Connecting" is its own state on purpose:
// tud_mounted() only means the host has enumerated us, and on a big card there
// is a long gap after that while it reads the FAT before the drive appears --
// which, with nothing on screen, reads as the app having hung.
typedef enum {
    FTU_NONE = 0,
    FTU_WAIT_CABLE,   // nothing on the other end of the cable
    FTU_CONNECTING,   // enumerated, but the host has not touched the card yet
    FTU_OPENING,      // host is reading hard and has never settled: the mount
    FTU_BUSY,         // host is moving data after it settled once: a copy
    FTU_READY,        // settled and quiet -- the drive is sitting on the desktop
    FTU_EJECTED,      // host ejected it; safe to unplug
} ftu_state_t;

// How long the host has to stay quiet before we call a burst finished. Long
// enough not to flicker between BUSY and READY inside one copy, short enough
// that the drive appearing and the screen agreeing feel simultaneous.
#ifndef FT_USB_SETTLE_MS
#define FT_USB_SETTLE_MS 700u
#endif

// The counters row is the debug heartbeat when FT_USB_DEBUG is on, so every
// non-debug write to it goes through here rather than fighting over the label.
static void ft_set_count(ft_ui_t *ui, const char *txt) {
#if FT_USB_DEBUG
    (void)ui; (void)txt;
#else
    lv_label_set_text(ui->count, txt);
#endif
}

static void ft_clear_rows(ft_ui_t *ui) {
    lv_label_set_text(ui->ssid,  "");
    lv_label_set_text(ui->pass,  "");
    lv_label_set_text(ui->url,   "");
    lv_label_set_text(ui->count, "");
}

// The two transports want different vertical rhythms out of the same six rows:
// Wi-Fi fills all of them (network, password, URL, status, counters), USB fills
// three. Rather than leave USB with an empty top third, the rows it does use
// move up. Alignment is the only thing that changes -- the objects are created
// once, in run_file_transfer_app().
static void ft_layout_usb(ft_ui_t *ui) {
#if FT_USB_DEBUG
    // The log owns the middle of the screen; the status rows shuffle to the
    // bottom and the counters row turns into the once-a-second state line, so
    // it is dark enough to actually read.
    lv_obj_align(ui->url,   LV_ALIGN_TOP_MID, 0, 82);
    lv_obj_align(ui->stat,  LV_ALIGN_TOP_MID, 0, 94);
    lv_obj_align(ui->count, LV_ALIGN_TOP_MID, 0, 106);
    lv_obj_set_style_text_color(ui->count, lv_color_hex(0x101010), 0);
    if (ft_log_label) lv_obj_clear_flag(ft_log_label, LV_OBJ_FLAG_HIDDEN);
#else
    lv_obj_align(ui->url,  LV_ALIGN_TOP_MID, 0, 38);
    lv_obj_align(ui->stat, LV_ALIGN_TOP_MID, 0, 62);
#endif
}

#if ENABLE_ESP
static void ft_layout_wifi(ft_ui_t *ui) {
    lv_obj_align(ui->url,   LV_ALIGN_TOP_MID, 0, 54);
    lv_obj_align(ui->stat,  LV_ALIGN_TOP_MID, 0, 76);
    lv_obj_align(ui->count, LV_ALIGN_TOP_MID, 0, 90);
#if FT_USB_DEBUG
    lv_obj_set_style_text_color(ui->count, lv_color_hex(0x909090), 0);
    if (ft_log_label) lv_obj_add_flag(ft_log_label, LV_OBJ_FLAG_HIDDEN);
#endif
}
#endif

// Advance LVGL by the time that ACTUALLY passed, not a flat 1 ms.
//
// This is called once per ~33 ms frame, so a flat lv_tick_inc(1) ran LVGL's
// clock 33x slow: its refresh timer needs LV_DISP_DEF_REFR_PERIOD of ticks
// before it will redraw anything, so the screen updated about once a second and
// nothing that animates could animate. Same lesson as the launcher's frame
// pacing -- feed it real elapsed milliseconds.
static void ft_pump(void) {
    static uint32_t ft_last_tick_ms = 0;
    const uint32_t now = to_ms_since_boot(get_absolute_time());
    if (ft_last_tick_ms == 0) ft_last_tick_ms = now;
    lv_tick_inc(now - ft_last_tick_ms);
    ft_last_tick_ms = now;
    lv_timer_handler();
}

// Put pending changes on the panel NOW, before blocking on something.
// lv_timer_handler() will not do it on its own -- the refresh timer only fires
// once a full period of ticks has accumulated, so a label set immediately
// before a blocking call never reaches the screen at all. Same lv_refr_now()
// the SD gate uses before its probe.
static void ft_paint(void) {
    ft_pump();
    lv_refr_now(NULL);
}

// Idle for `ms` while keeping TinyUSB serviced at the ~1 kHz cadence the SDK's
// own background task uses.
//
// This is not a nicety. The loop used to sleep the whole 33 ms frame between
// tud_task() calls, which makes every stage of every control transfer wait up
// to a frame -- enumeration turns into a long chain of NAKs, and bulk transfers
// run at a fraction of the link rate. A host that gives up during that window
// simply never lists the device.
static void ft_usb_idle(uint32_t ms) {
    // Spin, deliberately. An earlier version slept 1 ms between calls, which
    // caps tud_task() at 1 kHz -- and since a bulk transfer needs several task
    // passes per 4 KB payload, that alone was enough to make mounting a 60 GB
    // card take the better part of a minute. Nothing else wants core0 during a
    // USB session (the card is handed over, audio is off, core1 scans out the
    // framebuffer on its own), so the honest thing is to give USB all of it.
    const absolute_time_t deadline = make_timeout_time_ms(ms);
    do {
        tud_task();
        usb_msc_service();   // close an SD stream the host has gone quiet on
        watchdog_update();
    } while (!time_reached(deadline));
}

// Battery + clock housekeeping shared by both session loops. Returns true if
// the battery has given up and the session must end.
static bool ft_housekeeping(ft_ui_t *ui) {
    if (battery_task_flag) {
        battery_task_flag = false;
#if ENABLE_BAT_MONITORING
        process_bat_percent();
#endif
        update_status_label(ui->status_right);
        lv_label_set_text(ui->status_right, g_status_time_str);
    }
#if ENABLE_BAT_MONITORING
    // A dying battery mid-transfer: end the session cleanly FIRST so the card
    // is handed back and flushed, then shut down the normal way. Losing power
    // with a filesystem cache dirty is the one genuinely destructive failure
    // this app has.
    if (low_power_shutdown) return true;
#endif
    return false;
}

// ============================================================================
// USB transport — the card as a mass-storage drive on a host computer.
// ============================================================================

// Give the card the fixed FT_VOLUME_LABEL so it always mounts under the same
// name, whatever it was labelled before. Done while WE still own the
// filesystem, and only when it actually differs, so a session normally costs no
// write at all. A failure here is cosmetic: the transfer works regardless.
static void ft_apply_volume_label(void) {
    char label[24] = "";
    if (f_getlabel("", label, NULL) == FR_OK &&
        strncmp(label, FT_VOLUME_LABEL, sizeof(label)) == 0) {
        return;
    }
    FRESULT fr = f_setlabel(FT_VOLUME_LABEL);
    if (fr != FR_OK) {
        printf("[file_transfer] f_setlabel(%s) -> %s (%d)\n",
               FT_VOLUME_LABEL, FRESULT_str(fr), fr);
    }
}

// Tell macOS not to spend the session indexing and journalling the card. On
// mount, Spotlight (mds) crawls every file on a new volume and fseventsd starts
// writing a change log to it -- both compete with the user's own copies over a
// ~1 MB/s full-speed link and stretch the time before the drive settles.
//   /.metadata_never_index  -- Spotlight skips the volume (empty marker file)
//   /.fseventsd/no_log      -- fseventsd keeps no on-disk log for the volume
// Created once, while WE own the filesystem, and only if missing, so a normal
// session writes nothing. Windows and Linux ignore both. Failures are cosmetic.
static void ft_apply_mac_hints(void) {
    static const char *const files[] = { "/.metadata_never_index",
                                         "/.fseventsd/no_log" };
    FILINFO fno;
    if (f_stat("/.fseventsd", &fno) != FR_OK) f_mkdir("/.fseventsd");
    for (unsigned i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
        if (f_stat(files[i], &fno) == FR_OK) continue;
        FIL f;
        FRESULT fr = f_open(&f, files[i], FA_CREATE_NEW | FA_WRITE);
        if (fr == FR_OK) {
            f_close(&f);
        } else {
            printf("[file_transfer] create %s -> %s (%d)\n",
                   files[i], FRESULT_str(fr), fr);
        }
    }
}

// tud_task() normally runs from the SDK's low-priority background IRQ, which is
// the one place these SCSI callbacks must NOT run: they block on SPI and take
// the SD driver's mutex. stdio_usb_deinit() takes that background task away (and
// with it USB serial logging -- UART logging is unaffected), leaving this app's
// own loop as the only caller of tud_task(). One-way and once per boot: the app
// always leaves through watchdog_reboot(), and unclaiming the IRQ twice panics.
// Returns false if the handover did NOT happen, which is a hard error rather
// than a degraded mode: the SDK's background task would still be calling
// tud_task() from its IRQ while this app calls it from the loop, and re-entrant
// tud_task() corrupts the control-transfer state machine -- the device stops
// answering the host and simply disappears off the bus.
static bool ft_usb_take_over_task(void) {
    static bool done = false;
    static bool ok = false;
    if (done) return ok;
    done = true;
    ok = stdio_usb_deinit();
    ft_log("4 deinit=%d %s", (int)ok, ok ? "ours" : "SHARED!");
    return ok;
}

// Make the host re-enumerate. A host that has already seen the empty reader may
// be lazy about re-polling TEST UNIT READY, so rather than wait for it to
// notice the medium we drop off the bus and come back with the card in.
static void ft_usb_reenumerate(void) {
#if FT_USB_REENUMERATE
    // 120 ms was too tight to be sure of: a host debounces a detach over
    // roughly that long, so a shorter drop can be missed entirely and a
    // reconnect the host never saw leave looks like a device that vanished.
    tud_disconnect();
    for (int i = 0; i < 8; i++) { sleep_ms(40); watchdog_update(); }
    tud_connect();
    // Just enough of a serviced window to get the bus back up; the session loop
    // services USB at the same rate and can put a live "Connecting..." on the
    // screen while the host works through enumeration and the FAT, which a
    // blind wait here cannot.
    ft_usb_idle(250);
    ft_log("6 reenum m=%d r=%d", (int)tud_mounted(), (int)tud_ready());
#else
    ft_log("6 reenum SKIPPED");
#endif
}

#if USB_MSC_STATS
// Session totals for the USB_MSC_STATS summary on the Ejected screen (USB
// serial is gone for the whole session, so the panel is the only place to put
// it). Time is sampled in windows of about a second and only windows that moved
// data count, so time sitting idle on the desktop does not dilute the rate. Each
// window goes to whichever direction moved more (see ft_stat_fold); the
// mount-time FAT walk lands in the read line along with any card->Mac copy.
typedef struct {
    uint32_t kib, us, sd_us, ui_us, seeks;
} ft_stat_dir_t;
typedef struct {
    uint32_t t0_us, ui_us, rd0, wr0;
    ft_stat_dir_t w, r;
} ft_stat_t;

static void ft_stat_fold(ft_stat_t *st) {
    const uint32_t now = time_us_32();
    const uint32_t rd = usb_msc_kib_read(), wr = usb_msc_kib_written();
    const uint32_t dr = rd - st->rd0, dw = wr - st->wr0;
    if (dr || dw) {
        // Majority wins, and the window's rate counts BOTH directions. Keying on
        // "any write" filed a whole card->Mac copy under W: macOS writes a little
        // back (FAT access dates) nearly every second while it reads.
        ft_stat_dir_t *d = (dw >= dr) ? &st->w : &st->r;
        d->kib   += dr + dw;
        d->us    += now - st->t0_us;
        d->sd_us += g_msc_sd_us;
        d->ui_us += st->ui_us;
        d->seeks += g_msc_seeks;
    }
    st->t0_us = now;
    st->rd0 = rd;
    st->wr0 = wr;
    st->ui_us = 0;
    g_msc_sd_us = 0;
    g_msc_seeks = 0;
}

// "W 770K/s sd38% ui6% sk12" -- rate, % of the time inside SD calls, % inside
// the screen repaint, and callbacks that did not continue the previous one.
// Whatever SD and UI leave is USB itself.
static void ft_stat_fmt(char *out, size_t n, char tag, const ft_stat_dir_t *d) {
    if (!d->us) { snprintf(out, n, "%c -", tag); return; }
    snprintf(out, n, "%c %luK/s sd%lu%% ui%lu%% sk%lu", tag,
             (unsigned long)((uint64_t)d->kib * 1000000u / d->us),
             (unsigned long)((uint64_t)d->sd_us * 100u / d->us),
             (unsigned long)((uint64_t)d->ui_us * 100u / d->us),
             (unsigned long)d->seeks);
}

static void ft_stat_show(ft_ui_t *ui, const ft_stat_t *st) {
    char wl[48], rl[48];
    ft_stat_fmt(wl, sizeof(wl), 'W', &st->w);
    ft_stat_fmt(rl, sizeof(rl), 'R', &st->r);
    lv_label_set_text(ui->stat,  wl);
    lv_label_set_text(ui->count, rl);
}
#endif

static ft_action_t ft_run_usb(ft_ui_t *ui, const char **fail_msg, bool esp_available) {
    sd_card_t *pSD = sd_get_by_num(0);

    lv_label_set_text(ui->head, "USB Transfer");
    ft_clear_rows(ui);
    ft_layout_usb(ui);
    lv_label_set_text(ui->url,  "Reading the card");
    lv_label_set_text(ui->stat, "One moment...");
    lv_label_set_text(ui->bl, "B: Finish");
    lv_label_set_text(ui->br, esp_available ? "A: Wi-Fi" : "");
    ft_paint();

    ft_log("1 enter ti=%d tm=%d", (int)tud_inited(), (int)tud_mounted());

    if (!sd_mount_retry("file_transfer-usb")) {
        ft_log("2 MOUNT FAILED");
        *fail_msg = "SD card not readable";
        return FT_EXIT_BACK;
    }
    ft_log("2 mounted");
    lv_label_set_text(ui->url,  "Handing over the card");
    lv_label_set_text(ui->stat, "One moment...");
    ft_paint();
    ft_apply_volume_label();
    ft_apply_mac_hints();
    f_unmount(pSD->pcName);
    ft_log("3 unmount ok sec=%lu", (unsigned long)sd_sectors(pSD));

    if (!ft_usb_take_over_task()) {
        // Refusing here is the safe answer: calling tud_task() from the loop
        // alongside the SDK's background IRQ is what makes the whole device
        // disappear off the bus, and a card left unmounted is worse than a mode
        // that declines to start.
        sd_mount_retry("file_transfer-usb-abort");
        *fail_msg = "USB stack handover failed";
        return FT_EXIT_BACK;
    }
    usb_msc_insert(pSD);
    ft_log("5 medium in");
    lv_label_set_text(ui->url,  "Starting USB");
    lv_label_set_text(ui->stat, "One moment...");
    ft_paint();
    ft_usb_reenumerate();

    ft_action_t action = FT_EXIT_BACK;
    bool eject_warned = false;          // second press overrides the warning
    bool io_err_shown = false;
    ftu_state_t last_st = FTU_NONE;
    uint32_t last_kib = 0xFFFFFFFFu;
    uint32_t anim_ms = 0;
    int anim_dots = 0;
    bool settled = false;       // the host has gone quiet at least once
#if USB_MSC_STATS
    ft_stat_t stat = { .t0_us = time_us_32() };
#endif
#if FT_USB_DEBUG
    const uint64_t t0_us = time_us_64();
    uint32_t last_secs = 0xFFFFFFFFu;
#endif

    // Seed the button edges from what is held RIGHT NOW: arriving here from the
    // launcher (A) or from the Wi-Fi screen (A) leaves A down, and an edge
    // seeded false would fire instantly and bounce straight back out.
    read_io_expander_states(0);
    bool prev_a = !gpio_read(IOX_B_A);
    bool prev_b = !gpio_read(IOX_B_B);

    while (true) {
        watchdog_update();
        tud_task();                     // the SCSI callbacks run in here

        if (ft_housekeeping(ui)) {
            lv_label_set_text(ui->stat, "Battery low - finishing");
            ft_pump();
            action = FT_EXIT_POWER;
            break;
        }
        if (!gpio_read(GPIO_SW_OUT)) { action = FT_EXIT_POWER; break; }

        // --- status ---
        //
        // "Enumerated" and "on the desktop" are seconds apart on a big card:
        // the host walks the FAT in between, and the first read10 lands in the
        // first millisecond of that. Keying the screen on "has the host read us
        // at all" therefore skipped the whole interesting part -- it went to
        // READY instantly and then sat there for five seconds looking wrong.
        // Key it on whether the host is STILL working instead.
        const bool opened = usb_msc_host_opened();
        const bool active = opened && usb_msc_ms_since_io() < FT_USB_SETTLE_MS;
        if (!opened)             settled = false;
        else if (!active)        settled = true;

        const ftu_state_t st =
            usb_msc_was_ejected()      ? FTU_EJECTED    :
            !usb_msc_host_connected()  ? FTU_WAIT_CABLE :
            !opened                    ? FTU_CONNECTING :
            !active                    ? FTU_READY      :
            settled                    ? FTU_BUSY       : FTU_OPENING;

        const uint32_t now_ms = to_ms_since_boot(get_absolute_time());
        const bool st_changed = (st != last_st);
        // A real state change supersedes a standing eject warning; short of
        // that the warning owns these two rows until a button resolves it.
        if (st_changed) eject_warned = false;
        // Only the connecting state animates; the others are stable text and
        // repainting them every frame would invalidate the row for nothing.
        const bool animated = (st == FTU_CONNECTING || st == FTU_OPENING ||
                               st == FTU_BUSY);
        const bool tick = animated && (now_ms - anim_ms >= 350u);

        if (st_changed || (tick && !eject_warned)) {
            if (st_changed) {
                if (last_st != FTU_NONE) ft_log("7 state %d->%d", (int)last_st, (int)st);
                last_st      = st;
                last_kib     = 0xFFFFFFFFu;   // repaint with the new wording
                anim_dots    = 0;
            }
            if (tick) { anim_ms = now_ms; anim_dots = (anim_dots + 1) & 3; }

            char line[40];
            switch (st) {
                case FTU_EJECTED:
                    lv_label_set_text(ui->url,  "Ejected");
                    lv_label_set_text(ui->stat, "Safe to unplug");
#if USB_MSC_STATS
                    ft_stat_fold(&stat);        // the copy's last partial second
                    ft_stat_show(ui, &stat);
#endif
                    break;
                case FTU_READY:
                    lv_label_set_text(ui->url,  FT_VOLUME_LABEL);
                    lv_label_set_text(ui->stat, "is on your computer");
                    break;
                case FTU_CONNECTING:
                    snprintf(line, sizeof(line), "Connecting%.*s", anim_dots, "...");
                    lv_label_set_text(ui->url,  line);
                    lv_label_set_text(ui->stat, "Talking to your computer");
                    break;
                case FTU_OPENING:
                    // The 3-5 second window. The dots say we are alive; the KB
                    // counter underneath says the host is really pulling data.
                    snprintf(line, sizeof(line), "Opening%.*s", anim_dots, "...");
                    lv_label_set_text(ui->url,  line);
                    lv_label_set_text(ui->stat, FT_VOLUME_LABEL " on your computer");
                    break;
                case FTU_BUSY:
                    snprintf(line, sizeof(line), "Transferring%.*s", anim_dots, "...");
                    lv_label_set_text(ui->url,  line);
                    lv_label_set_text(ui->stat, "Do not unplug");
                    break;
                default:
                    lv_label_set_text(ui->url,  "Connect a USB cable");
                    lv_label_set_text(ui->stat, "The card appears as " FT_VOLUME_LABEL);
                    break;
            }
        }

        // --- byte counters ---
        const uint32_t kib = usb_msc_kib_read() + usb_msc_kib_written();
        if (kib != last_kib && !io_err_shown && !USB_MSC_STATS) {
            last_kib = kib;
            if (kib == 0) {
                ft_set_count(ui, "");
            } else {
                char sz[16], buf[48];
                ft_fmt_kib(sz, sizeof(sz), kib);
                snprintf(buf, sizeof(buf), "%s %s", sz,
                         st == FTU_OPENING ? "read" : "transferred");
                ft_set_count(ui, buf);
            }
        }
        // Sticky, and painted once: re-setting the text every frame would
        // invalidate the row on every pass for no visible change.
        if (usb_msc_had_io_error() && !io_err_shown) {
            io_err_shown = true;
            lv_label_set_text(ui->count, "Card read/write error");
        }

#if FT_USB_DEBUG
        // One line a second, on screen and on UART. The seconds counter is the
        // load-bearing part: if it keeps climbing while the host sees nothing,
        // the firmware is alive and the fault is in USB; if it freezes, it is
        // not, and the USB symptom is a consequence rather than the cause.
        {
            const uint32_t secs = (uint32_t)((time_us_64() - t0_us) / 1000000ULL);
            if (secs != last_secs) {
                last_secs = secs;
                char dbg[48];
                snprintf(dbg, sizeof(dbg), "m%d r%d c%d s%d  t%lu",
                         (int)tud_mounted(), (int)tud_ready(),
                         (int)tud_connected(), (int)tud_suspended(),
                         (unsigned long)secs);
                lv_label_set_text(ui->count, dbg);
            }
        }
#endif

        // --- buttons ---
        if (!gpio_read(GPIO_IOX_nINT)) {
            read_io_expander_states(0);
            const bool a_now = !gpio_read(IOX_B_A);
            const bool b_now = !gpio_read(IOX_B_B);
            const bool a_edge = a_now && !prev_a;
            const bool b_edge = b_now && !prev_b;
            prev_a = a_now;
            prev_b = b_now;

            if (a_edge || b_edge) {
                // Yanking the drive out from under a computer that still has it
                // mounted is the one way this screen can lose the user's data,
                // so it costs one extra press -- and only when the host really
                // does still hold the volume.
                if (usb_msc_host_has_volume() && !eject_warned &&
                    (b_edge || esp_available)) {
                    eject_warned = true;
                    lv_label_set_text(ui->url, "Eject " FT_VOLUME_LABEL " first");
                    lv_label_set_text(ui->stat,
                                      b_edge ? "B again: finish anyway"
                                             : "A again: switch anyway");
                } else if (a_edge && esp_available) {
                    action = FT_SWITCH_MODE;
                    break;
                } else if (b_edge) {
                    action = FT_EXIT_BACK;
                    break;
                }
            }
        }

#if USB_MSC_STATS
        const uint32_t pump_t0 = time_us_32();
#endif
        ft_pump();
#if USB_MSC_STATS
        stat.ui_us += time_us_32() - pump_t0;
        if (time_us_32() - stat.t0_us >= 1000000u) ft_stat_fold(&stat);
#endif
        ft_usb_idle(FT_LOOP_MS);
    }

    // --- teardown: card out of the reader, filesystem back on this side ---
    lv_label_set_text(ui->stat, "Finishing...");
    lv_label_set_text(ui->bl, "");
    lv_label_set_text(ui->br, "");
    ft_pump();

    usb_msc_remove();
    // Drop off the bus while the medium is gone. A host looking at the drive
    // sees the device leave rather than a reader whose card vanished mid-read,
    // and it comes back as an empty reader on the next connect.
    tud_disconnect();
    for (int i = 0; i < 3; i++) { sleep_ms(30); watchdog_update(); }
    tud_connect();

    if (!sd_mount_retry("file_transfer-usb-reclaim")) {
        *fail_msg = "SD card did not come back";
        // A flipped power switch still means power off -- only a pending mode
        // switch is cancelled, since there is no card left to switch to.
        if (action == FT_SWITCH_MODE) action = FT_EXIT_BACK;
    }
    return action;
}

#if ENABLE_ESP
// ============================================================================
// Wi-Fi transport — the ESP hosts an AP and serves the leased card over HTTP.
// ============================================================================
static ft_action_t ft_run_wifi(ft_ui_t *ui, const char **fail_msg) {
    sd_card_t *pSD = sd_get_by_num(0);
    char ssid[33] = "", pass[16] = "", buf[48];
    bool leased = false, wifi_up = false, unmounted = false;
    ft_action_t action = FT_EXIT_BACK;

    lv_label_set_text(ui->head, "Starting Wi-Fi...");
    ft_clear_rows(ui);
    ft_layout_wifi(ui);
    lv_label_set_text(ui->stat, "");
    lv_label_set_text(ui->bl, "B: Finish");
    lv_label_set_text(ui->br, "A: USB");
    ft_pump();

    // --- Power the ESP first. THIS IS NOT OPTIONAL ---
    //
    // The ESP is powered ON only while it has a job (audio.h: "the radio is the
    // single largest consumer on the board"), so at the home screen it is
    // usually OFF -- the launcher log says so outright: "[bt] release: ESP off".
    // Every UART call into an unpowered ESP costs a full timeout and then looks
    // exactly like a dead co-processor, which is what this screen used to report.
    //
    // The blocking variant is right here: unlike the BT connect job, which waits
    // out the cold boot asynchronously, we have nothing to do until the ESP can
    // answer. It is a no-op when the ESP is already up (music playing over BT).
    //
    // No matching power-down at the end: this app always exits through
    // watchdog_reboot(), and IOX_ESP_EN returns to its default on the way up.
    bt_esp_power_up_blocking();

    // --- Credentials, from the ESP's own MAC ---
    esp_link_info_t info;
    bool have_info = false;
    // The power-up settle covers the ESP app booting far enough to answer UART;
    // a couple of retries cover the edge of that window rather than failing the
    // whole app on one unlucky first packet.
    for (int attempt = 0; attempt < 3 && !have_info; attempt++) {
        have_info = esp_link_get_info(&info);
        if (!have_info) {
            for (int i = 0; i < 4; i++) { sleep_ms(50); watchdog_update(); }
        }
    }
    if (!have_info) {
        *fail_msg = "Co-processor not responding";
        goto wifi_finish;
    }
    ft_make_ssid(info.mac, ssid, sizeof(ssid));

    // The password lives on the card (see ft_load_or_create_password), so the
    // card has to be ours for a moment before the ESP ever sees it. Step 2
    // re-mounts and then unmounts for the handover, exactly as before.
    if (!sd_mount_retry("file_transfer-pw")) {
        *fail_msg = "SD card not readable";
        goto wifi_finish;
    }
    ft_load_or_create_password(pass, sizeof(pass));

    // --- 1. Radio up. This also stops Bluetooth on the ESP (the two stacks
    //        cannot share its RAM), so it takes a couple of seconds. ---
    if (!esp_link_xfer_wifi_start(ssid, pass, 6)) {
        *fail_msg = "Could not start Wi-Fi";
        goto wifi_finish;
    }
    wifi_up = true;

    // XFER_WIFI_START ACKing is not the same as an AP on the air, and the gap
    // between them is exactly where a reset on the ESP hides: it answers the
    // command, restarts, and comes back with no AP and a virgin state -- which
    // then shows up as an unexplained SD_TAKE timeout several seconds later,
    // pointing at the wrong subsystem entirely. One poll here separates
    // "the radio did not come up" from "the handover failed", and free_heap is
    // the number that says which (WiFi and BT are tight together on that chip).
    {
        esp_link_xfer_status_t xs0;
        if (!esp_link_xfer_get_status(&xs0)) {
            printf("[file_transfer] AP check: no status reply after wifi start\n");
            *fail_msg = "Wi-Fi did not come up";
            goto wifi_finish;
        }
        printf("[file_transfer] AP up=%u http=%u free_heap=%lu\n",
               xs0.ap_up, xs0.http_up, (unsigned long)xs0.free_heap);
        if (!xs0.ap_up) {
            *fail_msg = "Wi-Fi did not come up";
            goto wifi_finish;
        }
    }

    snprintf(buf, sizeof(buf), "Wi-Fi: %s", ssid);
    lv_label_set_text(ui->ssid, buf);
    snprintf(buf, sizeof(buf), "Password: %s", pass);
    lv_label_set_text(ui->pass, buf);
    // The name is what people type; the IP stays on screen, in the grey
    // counters row, for a client that resolves neither mDNS nor our DNS. The
    // counts take that row over once files move -- by then they are connected.
    lv_label_set_text(ui->url, "http://" ESP_LINK_AP_HOSTNAME ".local");
    lv_label_set_text(ui->count, "or http://" ESP_LINK_AP_IP);
    lv_label_set_text(ui->head, "Wi-Fi Transfer");
    lv_label_set_text(ui->stat, "Handing over the card...");
    ft_pump();

    // --- 2. Hand the card over. Our FatFs must be gone BEFORE the ESP mounts:
    //        two filesystems over one card is silent corruption. ---
    if (!sd_mount_retry("file_transfer")) {
        *fail_msg = "SD card not readable";
        goto wifi_finish;
    }
    f_unmount(pSD->pcName);
    unmounted = true;

    if (!esp_link_sd_take_mode(ESP_LINK_SD_MODE_MOUNT, FT_SESSION_HZ)) {
        // Post-recovery view. esp_link_sd_take_mode() already dumped the state
        // as of the timeout itself, before its recovery give reset it to IDLE.
        printf("[file_transfer] --- lease state after recovery ---\n");
        esp_link_dump_sd_status();      // serial only; the screen stays readable
        // A take that fails with the ESP's SD stage flags ALL CLEAR did not
        // fail on the card -- it never ran a single SPI cycle, so the session
        // clock and the bus wiring are not on trial. The two things that
        // actually produce that are a reset on the ESP (its state is virgin
        // because the chip is) and a command that never arrived. Read the reset
        // reason back; it separates them in one line.
        // NOTE on reading reset=: this app power-cycles the ESP itself
        // (bt_esp_power_up_blocking), so "power-on" is the HONEST answer for a
        // healthy run and does NOT rule out a second reset of the same kind.
        // PANIC / BROWNOUT / any WDT is conclusive on its own; for the rest,
        // ap_up is the discriminator. It was verified 1 a few seconds ago, and
        // only a restart of the chip can take it back to 0.
        esp_link_info_t post;
        if (esp_link_get_info(&post)) {
            printf("[file_transfer] ESP after failed take: fw=%u.%u reset=%s\n",
                   post.fw_major, post.fw_minor,
                   esp_link_reset_reason_name(post.reset_reason));
        } else {
            printf("[file_transfer] ESP after failed take: not answering at all\n");
        }
        esp_link_xfer_status_t xs1;
        if (esp_link_xfer_get_status(&xs1)) {
            printf("[file_transfer] ESP after failed take: ap_up=%u http=%u "
                   "free_heap=%lu%s\n",
                   xs1.ap_up, xs1.http_up, (unsigned long)xs1.free_heap,
                   xs1.ap_up ? "" : "  <-- AP WAS UP AND IS NOW GONE: the ESP reset");
        }
        *fail_msg = "Could not hand over the card";
        goto wifi_finish;
    }
    leased = true;
    lv_label_set_text(ui->stat, "Ready - join the Wi-Fi");

    // --- 3. Session loop. No SPI, no filesystem, no LCD commands on this side:
    //        just I2C (buttons, battery) and UART (status). ---
    {
        uint64_t now = time_us_64();
        uint64_t next_poll_us = now;
        uint8_t  last_stations = 0xFF;
        uint32_t last_files = 0xFFFFFFFFu, last_kib = 0xFFFFFFFFu;

        // Seeded from what is held right now -- arriving from the USB screen
        // leaves A down, and an edge seeded false would bounce straight back.
        read_io_expander_states(0);
        bool prev_a = !gpio_read(IOX_B_A);
        bool prev_b = !gpio_read(IOX_B_B);

        while (true) {
            watchdog_update();
            now = time_us_64();

            if (ft_housekeeping(ui)) {
                lv_label_set_text(ui->stat, "Battery low - finishing");
                ft_pump();
                action = FT_EXIT_POWER;
                goto wifi_finish;
            }
            // Switch flipped off: same reasoning, and the lease teardown has to
            // happen while there is still power to do it in.
            if (!gpio_read(GPIO_SW_OUT)) {
                action = FT_EXIT_POWER;
                goto wifi_finish;
            }

            // B = finish, A = switch to USB. Edge-triggered: a held button must
            // not re-fire.
            if (!gpio_read(GPIO_IOX_nINT)) {
                read_io_expander_states(0);
                const bool a_now = !gpio_read(IOX_B_A);
                const bool b_now = !gpio_read(IOX_B_B);
                const bool a_edge = a_now && !prev_a;
                const bool b_edge = b_now && !prev_b;
                prev_a = a_now;
                prev_b = b_now;
                if (b_edge) { action = FT_EXIT_BACK;   goto wifi_finish; }
                if (a_edge) { action = FT_SWITCH_MODE; goto wifi_finish; }
            }

            // --- Poll the ESP for session state ---
            if (now >= next_poll_us) {
                next_poll_us = now + (uint64_t)FT_POLL_MS * 1000ULL;
                esp_link_xfer_status_t xs;
                if (esp_link_xfer_get_status(&xs)) {
                    if (xs.stations != last_stations) {
                        last_stations = xs.stations;
                        if (xs.stations == 0) {
                            lv_label_set_text(ui->stat, "Ready - join the Wi-Fi");
                        } else {
                            snprintf(buf, sizeof(buf), "%u device%s connected",
                                     xs.stations, xs.stations == 1 ? "" : "s");
                            lv_label_set_text(ui->stat, buf);
                        }
                    }
                    const uint32_t files = xs.files_up + xs.files_down;
                    const uint32_t kib   = xs.kib_up + xs.kib_down;
                    if (files != last_files || kib != last_kib) {
                        last_files = files;
                        last_kib   = kib;
                        if (files == 0) {
                            lv_label_set_text(ui->count, "or http://" ESP_LINK_AP_IP);
                        } else {
                            char sz[16];
                            ft_fmt_kib(sz, sizeof(sz), kib);
                            snprintf(buf, sizeof(buf), "%lu file%s - %s",
                                     (unsigned long)files, files == 1 ? "" : "s", sz);
                            lv_label_set_text(ui->count, buf);
                        }
                    }
                }
            }

            lv_tick_inc(FT_LOOP_MS);
            lv_timer_handler();
            sleep_ms(FT_LOOP_MS);
        }
    }

wifi_finish:
    lv_label_set_text(ui->stat, "Finishing...");
    lv_label_set_text(ui->bl, "");
    lv_label_set_text(ui->br, "");
    ft_pump();

    if (leased) {
        // GIVE stops the web server first (so no upload is half-written), then
        // flushes and unmounts the ESP's filesystem, then drops the bus.
        if (!esp_link_sd_give()) {
            printf("[file_transfer] give did not ACK cleanly (bus reclaimed anyway)\n");
        }
    }
    // Remount whenever we unmounted -- including the case where the take FAILED
    // after our filesystem was already gone. Leaving the card unmounted there
    // would strand it until the next boot for no reason.
    if (unmounted) {
        // The ESP may have run CMD0 on this card, so redo our own full bring-up
        // rather than trusting the driver's cached state.
        sd_mark_uninitialized(pSD);
        if (!sd_mount_retry("file_transfer-reclaim")) {
            *fail_msg = "SD card did not come back";
            // Nothing to switch to with no card: force the result screen.
            if (action == FT_SWITCH_MODE) action = FT_EXIT_BACK;
        }
    }
    if (wifi_up) {
        // Also restarts Bluetooth on the ESP, so it is not instant.
        esp_link_xfer_wifi_stop();
    }
    ft_clear_rows(ui);
    return action;
}
#endif /* ENABLE_ESP */

// ============================================================================
// File Transfer entry point — dispatched from main.c (APP_TRANSFER).
// Never returns: B (or a failure) reboots back to the launcher.
// ============================================================================
void run_file_transfer_app(void) {
    hold_power();                       // a switch flip mid-write must not cut Vcc
    watchdog_enable(FT_WATCHDOG_MS, true);
    gpio_write(IOX_AUDIO_EN, 0);        // no audio this whole app

    // --- LVGL bring-up (the launcher tore it down before dispatching us) ---
    lv_init();
    lvgl_free_buffers();
    if (free_fb) { free(free_fb); free_fb = NULL; }
    lvgl_fb = front_fb->data;
    lv_buf1 = (lv_color_t *)write_fb->data;
    for (size_t i = 0; i < (lvgl_fb_bytes / 2); i++) ((uint16_t *)lvgl_fb)[i] = 0xFFFF;

    static lv_disp_draw_buf_t draw_buf;
    lv_disp_draw_buf_init(&draw_buf, lv_buf1, NULL, DISP_HOR_RES * LV_BUF_LINES);
    lv_disp_drv_init(&disp_drv);
    disp_drv.hor_res  = DISP_HOR_RES;
    disp_drv.ver_res  = DISP_VER_RES;
    disp_drv.flush_cb = lvgl_flush_cb;
    disp_drv.draw_buf = &draw_buf;
    lv_disp_drv_register(&disp_drv);

    g_rom_selector_has_bg = false;

    lv_obj_t *cont = lv_obj_create(lv_scr_act());
    lv_obj_set_size(cont, DISP_HOR_RES, DISP_VER_RES);
    lv_obj_center(cont);
    lv_obj_set_style_bg_color(cont, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_scrollbar_mode(cont, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_bg_color(lv_scr_act(), lv_color_hex(0xFFFFFF), 0);

    lv_obj_t *body = lv_obj_create(cont);
    lv_obj_set_size(body, DISP_HOR_RES, DISP_VER_RES - 20);
    lv_obj_align(body, LV_ALIGN_TOP_MID, 0, 7);
    lv_obj_set_style_bg_color(body, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_border_width(body, 0, 0);
    lv_obj_set_scrollbar_mode(body, LV_SCROLLBAR_MODE_OFF);

    ft_ui_t ui;
    lv_obj_t *top_bar = create_top_bar(cont, &ui.status_right);
    (void)top_bar;
    create_bottom_bar(cont, &ui.bl, &ui.br);
    lv_label_set_text(ui.bl, "");
    lv_label_set_text(ui.br, "");

    // --- Body rows. Laid out once; only the text changes afterwards. ---
    #define FT_ROW(var, y, font, colour)                                      \
        ui.var = lv_label_create(body);                                       \
        lv_obj_set_style_text_font(ui.var, font, 0);                          \
        lv_obj_set_style_text_color(ui.var, lv_color_hex(colour), 0);         \
        lv_label_set_long_mode(ui.var, LV_LABEL_LONG_DOT);                    \
        lv_obj_set_width(ui.var, DISP_HOR_RES - 8);                           \
        lv_obj_set_style_text_align(ui.var, LV_TEXT_ALIGN_CENTER, 0);         \
        lv_obj_align(ui.var, LV_ALIGN_TOP_MID, 0, y);                         \
        lv_label_set_text(ui.var, "")

    FT_ROW(head,  2,  UI_FONT_10, 0x101010);
    FT_ROW(ssid,  22, UI_FONT_10, 0x1565C0);
    FT_ROW(pass,  36, UI_FONT_10, 0x1565C0);
    FT_ROW(url,   54, UI_FONT_10, 0x101010);
    FT_ROW(stat,  76, UI_FONT_10, 0x00796B);
    FT_ROW(count, 90, UI_FONT_10, 0x909090);
    #undef FT_ROW

#if FT_USB_DEBUG
    // Left-aligned and dark: this is a log, not a status line, and it has to be
    // readable at a glance on a 160x144 panel.
    ft_log_label = lv_label_create(body);
    lv_obj_set_style_text_font(ft_log_label, UI_FONT_10, 0);
    lv_obj_set_style_text_color(ft_log_label, lv_color_hex(0x101010), 0);
    // Montserrat 10 leads at 13 px, so six lines would run into the status rows
    // at y=82. -2 brings the block to 66 px and it clears them.
    lv_obj_set_style_text_line_space(ft_log_label, -2, 0);
    lv_label_set_long_mode(ft_log_label, LV_LABEL_LONG_CLIP);
    lv_obj_set_width(ft_log_label, DISP_HOR_RES - 6);
    lv_obj_set_style_text_align(ft_log_label, LV_TEXT_ALIGN_LEFT, 0);
    lv_obj_align(ft_log_label, LV_ALIGN_TOP_LEFT, 3, 14);
    lv_label_set_text(ft_log_label, "");
#endif

    lv_label_set_text(ui.head, "File Transfer");
    __atomic_store_n(&show_gui, true, __ATOMIC_RELEASE);
    ft_paint();                 // bars and title up before anything can block
    ft_log("0 app start");

    // Why this is not just an lv_label_set_text at each failure site: the
    // result screen below overwrites the status row, so a failure message set
    // inside a transport would be erased on the way out. Hold the reason here
    // and put it back at the end.
    const char *fail_msg = NULL;
#if ENABLE_ESP
    const bool esp_available = true;
#else
    const bool esp_available = false;
#endif

    // --- Mode loop. USB first (see the header comment); A switches. ---
    bool usb_mode = true;
    ft_action_t action;
    while (true) {
        if (usb_mode) {
            action = ft_run_usb(&ui, &fail_msg, esp_available);
        } else {
#if ENABLE_ESP
            action = ft_run_wifi(&ui, &fail_msg);
#else
            action = FT_EXIT_BACK;      // unreachable: A never switches modes
#endif
        }
        if (action != FT_SWITCH_MODE) break;
        usb_mode = !usb_mode;
        fail_msg = NULL;
    }

    // --- Result screen ---
    ft_clear_rows(&ui);
    if (action == FT_EXIT_POWER) {
        // The card is already back and the transports are down; finish the
        // power-off the switch asked for.
        sd_settle_for_power_off();
        release_power();
        sleep_ms(100);
        watchdog_reboot(0, 0, 0);
        while (1) tight_loop_contents();
    }

    lv_label_set_text(ui.head, fail_msg ? "File Transfer" : "Transfer complete");
    lv_label_set_text(ui.stat, fail_msg ? fail_msg : "Card is back.");

    // Sit on the result until B, then reboot into the launcher — the same exit
    // the Settings app uses (the launcher is only reachable through a fresh boot).
    lv_label_set_text(ui.bl, "B: Back");
    lv_label_set_text(ui.br, "");
    ft_pump();
    {
        // Seed from what B is doing RIGHT NOW rather than assuming. Arriving
        // here by pressing B leaves it held, and a press edge seeded false would
        // fire instantly and skip the result screen; arriving from a failure
        // leaves it released, and a seed of "held" would swallow the user's
        // first press. Reading the pin answers both.
        read_io_expander_states(0);
        bool prev_b = !gpio_read(IOX_B_B);
        while (true) {
            watchdog_update();
            if (!gpio_read(GPIO_SW_OUT)) {
                sd_settle_for_power_off();
                release_power();
                sleep_ms(100);
                watchdog_reboot(0, 0, 0);
            }
            if (!gpio_read(GPIO_IOX_nINT)) {
                read_io_expander_states(0);
                bool b_now = !gpio_read(IOX_B_B);
                if (b_now && !prev_b) break;
                prev_b = b_now;
            }
            lv_tick_inc(FT_LOOP_MS);
            lv_timer_handler();
            sleep_ms(FT_LOOP_MS);
        }
    }

    sd_settle_for_power_off();
    watchdog_reboot(0, 0, 0);
    while (1) tight_loop_contents();
}

#endif /* FILE_TRANSFER_H */

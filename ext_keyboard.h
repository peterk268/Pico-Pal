#ifndef EXT_KEYBOARD_H
#define EXT_KEYBOARD_H

// ============================================================================
// ext_keyboard.h — USB and Bluetooth keyboards for Notes (docs/notes-app.md §9).
//
// Two transports, one parser (kb_hid.h), one event queue. Notes drains the
// queue the same way it takes the on-screen keyboard's ops (§5.7); nothing here
// knows about notes.
//
//   USB (ENABLE_USB_KEYBOARD) — the RP2350's port turns HOST, through TinyUSB.
//     The port is a DEVICE from boot (USB serial, picotool's reset interface,
//     the File Transfer drive), so starting this tears that down first:
//     stdio_usb_deinit(), tud_deinit(), then the host stack. It is ONE-WAY on
//     purpose -- Notes always leaves through a reboot (notes_exit), which brings
//     the device back, so there is no host-to-device switch to get wrong. The
//     cost: no USB serial log from the moment a USB keyboard is asked for.
//     5 V on VBUS is NOT ours to raise yet (board_rev.h ENABLE_USB_KEYBOARD):
//     the mockup has it injected by hand, as v6's OTG boost will provide it.
//
//   Bluetooth (ENABLE_BT_KEYBOARD) — the ESP's Classic HID host (fw 1.63). The
//     ESP is powered for the session like it is for BT audio; the reports ride
//     the UART link (BT_KB_POLL), pulled when the event doorbell rings, with a
//     slow timer poll behind it. One keyboard is remembered, in
//     /settings/bt_keyboard.bin; the bond itself lives in the ESP's NVS.
//
// Header-only; include from notes_app.h (after audio.h, sd.h, esp_link.h).
// Everything runs on core0 inside the app loop: TinyUSB's callbacks fire from
// tuh_task(), which ext_kb_service() calls.
// ============================================================================

#include "kb_hid.h"

#if ENABLE_USB_KEYBOARD || ENABLE_BT_KEYBOARD
#define EXT_KB 1
#else
#define EXT_KB 0
#endif

#if EXT_KB

static kb_evq_t g_kb_q;                       // what the keyboards typed, oldest first

static inline bool ext_kb_pop(kb_ev_t *e) { return kb_evq_pop(&g_kb_q, e); }
static inline void ext_kb_flush(void)     { kb_evq_clear(&g_kb_q); }

// ===================================================================== USB ==
#if ENABLE_USB_KEYBOARD
#include "tusb.h"
#include "pico/stdio_usb.h"

#define KBU_MAX 2                             // keyboards at once (a hub, or two ports of one)

typedef struct { bool used; uint8_t dev, inst; kb_hid_t hid; } kbu_slot_t;
static kbu_slot_t s_kbu[KBU_MAX];
static bool       s_kbu_host;                 // the port is a host now (until the reboot)

static kbu_slot_t *kbu_find(uint8_t dev, uint8_t inst) {
    for (int i = 0; i < KBU_MAX; i++)
        if (s_kbu[i].used && s_kbu[i].dev == dev && s_kbu[i].inst == inst) return &s_kbu[i];
    return NULL;
}

// TinyUSB: an HID interface appeared. Only BOOT keyboards are taken (TinyUSB
// has already put them in boot protocol, its default), which is every real
// keyboard: the boot interface is what a BIOS types with.
void tuh_hid_mount_cb(uint8_t dev, uint8_t inst, uint8_t const *desc, uint16_t desc_len) {
    (void)desc; (void)desc_len;
    if (tuh_hid_interface_protocol(dev, inst) != HID_ITF_PROTOCOL_KEYBOARD) return;
    for (int i = 0; i < KBU_MAX; i++) {
        if (s_kbu[i].used) continue;
        s_kbu[i].used = true;
        s_kbu[i].dev = dev;
        s_kbu[i].inst = inst;
        kb_hid_reset(&s_kbu[i].hid);
        tuh_hid_receive_report(dev, inst);
        printf("[kb] USB keyboard %u/%u up\n", dev, inst);   // UART only: USB serial is gone
        return;
    }
}

void tuh_hid_umount_cb(uint8_t dev, uint8_t inst) {
    kbu_slot_t *s = kbu_find(dev, inst);
    if (s) s->used = false;                   // a held key dies with it: no repeat survives
}

void tuh_hid_report_received_cb(uint8_t dev, uint8_t inst, uint8_t const *rpt, uint16_t len) {
    kbu_slot_t *s = kbu_find(dev, inst);
    if (!s) return;
    if (len >= KB_HID_REPORT_LEN) kb_hid_report(&s->hid, rpt, time_us_64(), &g_kb_q);
    tuh_hid_receive_report(dev, inst);        // arm the next one
}

// Turn the port into a host. True once it is one (also on a second call).
static bool ext_kb_usb_start(void) {
    if (s_kbu_host) return true;
    // USB serial first: its low-priority IRQ and timer call tud_task(), which
    // must not outlive the device stack. Must run on the alarm pool's core,
    // core0, which is where Notes runs.
    stdio_usb_deinit();
    tud_deinit(0);                            // resets the USB block on the way out
    const tusb_rhport_init_t host = { .role = TUSB_ROLE_HOST, .speed = TUSB_SPEED_FULL };
    if (!tusb_rhport_init(0, &host)) {
        printf("[kb] USB host init failed\n");
        return false;
    }
    memset(s_kbu, 0, sizeof(s_kbu));
    s_kbu_host = true;
    return true;
}

static inline bool ext_kb_usb_on(void) { return s_kbu_host; }

static bool ext_kb_usb_connected(void) {
    for (int i = 0; i < KBU_MAX; i++) if (s_kbu[i].used) return true;
    return false;
}

static void ext_kb_usb_service(uint64_t now) {
    if (!s_kbu_host) return;
    tuh_task();                               // enumeration + the report callbacks above
    for (int i = 0; i < KBU_MAX; i++)
        if (s_kbu[i].used) kb_hid_tick(&s_kbu[i].hid, now, &g_kb_q);
}
#else
static inline bool ext_kb_usb_on(void)        { return false; }
static inline bool ext_kb_usb_connected(void) { return false; }
#endif /* ENABLE_USB_KEYBOARD */

// =============================================================== Bluetooth ==
#if ENABLE_BT_KEYBOARD

#define BTKB_FILE_PATH   SETTINGS_DIR "/bt_keyboard.bin"
#define BTKB_FILE_MAGIC  0x30424B42u          // 'BKB0' (LE)
#define BTKB_POLL_US     (250ULL * 1000ULL)   // behind the doorbell, in case an edge is lost
#define BTKB_RETRY_US    (4000ULL * 1000ULL)  // re-page while the user waits on "Connecting"

typedef struct {
    uint32_t magic;
    uint8_t  mac[6];
    uint8_t  in_use;
    uint8_t  name_len;
    char     name[ESP_LINK_BT_NAME_MAX];
} btkb_file_t;                                // 36 bytes

static btkb_file_t s_btkb;                    // the remembered keyboard
static bool        s_btkb_on;                 // a session: the ESP is up for a keyboard
static uint8_t     s_btkb_state = ESP_LINK_KB_OFF;   // as last polled
static uint32_t    s_btkb_passkey = ESP_LINK_KB_PASSKEY_NONE;
static bool        s_btkb_paging;             // keep re-issuing the connect (the UI is waiting)
static uint64_t    s_btkb_next_poll, s_btkb_next_page;
static uint8_t     s_btkb_target[6];          // the keyboard being paged (a NEW one while pairing)
static uint8_t     s_btkb_last_err;           // latest nonzero BT_KB_POLL.last_err; sticky across retries
static uint8_t     s_btkb_tries;              // pages issued this attempt
static kb_hid_t    s_btkb_hid;

// The card is mounted for the whole Notes session, so these are plain f_* calls.
static void ext_kb_bt_load(void) {
    memset(&s_btkb, 0, sizeof(s_btkb));
    FIL f; UINT br = 0;
    if (f_open(&f, BTKB_FILE_PATH, FA_READ) != FR_OK) return;
    btkb_file_t t;
    f_read(&f, &t, sizeof(t), &br);
    f_close(&f);
    if (br == sizeof(t) && t.magic == BTKB_FILE_MAGIC && t.in_use) {
        if (t.name_len > ESP_LINK_BT_NAME_MAX) t.name_len = ESP_LINK_BT_NAME_MAX;
        s_btkb = t;
    }
}

// Written straight away, like a note is: Notes already writes the card with
// the panel up, and a pairing that only reached the card at power-off would be
// lost to a battery pull.
static bool ext_kb_bt_save(void) {
    if (!ensure_settings_dir()) return false;
    s_btkb.magic = BTKB_FILE_MAGIC;
    FIL f; UINT bw = 0;
    if (f_open(&f, BTKB_FILE_PATH, FA_CREATE_ALWAYS | FA_WRITE) != FR_OK) return false;
    f_write(&f, &s_btkb, sizeof(s_btkb), &bw);
    f_close(&f);
    return bw == sizeof(s_btkb);
}

static inline bool ext_kb_bt_paired(void) { return s_btkb.in_use != 0; }

static void ext_kb_bt_name(char *out, size_t cap) {
    uint8_t n = s_btkb.name_len;
    if (!n) { snprintf(out, cap, "%02X:%02X", s_btkb.mac[4], s_btkb.mac[5]); return; }
    if (n >= cap) n = (uint8_t)(cap - 1);
    memcpy(out, s_btkb.name, n);
    out[n] = '\0';
}

static void ext_kb_bt_remember(const uint8_t mac[6], const char *name, uint8_t name_len) {
    memset(&s_btkb, 0, sizeof(s_btkb));
    memcpy(s_btkb.mac, mac, 6);
    s_btkb.in_use = 1;
    if (name_len > ESP_LINK_BT_NAME_MAX) name_len = ESP_LINK_BT_NAME_MAX;
    memcpy(s_btkb.name, name, name_len);
    s_btkb.name_len = name_len;
    ext_kb_bt_save();
}

static inline bool ext_kb_bt_on(void)        { return s_btkb_on; }
static inline bool ext_kb_bt_connected(void) { return s_btkb_on && s_btkb_state == ESP_LINK_KB_CONNECTED; }
static inline uint8_t ext_kb_bt_state(void)  { return s_btkb_on ? s_btkb_state : ESP_LINK_KB_OFF; }
static inline uint32_t ext_kb_bt_passkey(void) { return s_btkb_passkey; }
static inline uint8_t ext_kb_bt_last_err(void) { return s_btkb_last_err; }
static inline uint8_t ext_kb_bt_tries(void)    { return s_btkb_tries; }

// Power the ESP (if it isn't), wait for its BT stack, and page `mac`. Blocking
// for the ESP's boot (~1 s cold), so the caller shows "Connecting..." first.
// The page itself is asynchronous: ext_kb_bt_service() follows it, and keeps
// re-issuing it while `s_btkb_paging` (most keyboards sleep and only answer
// once a key is pressed -- or page US back, which the ESP is listening for).
// Power the ESP and wait for its BT stack. The link wait inside can run
// ESP_LINK_READY_MS (3 s) without petting the watchdog, and Notes runs with
// the 2 s one armed, so the dog is widened around it -- a slow ESP must cost a
// wait, not a reboot that throws the open note away.
static bool ext_kb_bt_esp_up(void) {
    if (bt_esp_is_powered() && g_esp_event_line_enabled) return true;
    watchdog_enable(ESP_LINK_READY_MS + 2000u, true);
    bt_esp_power_up_blocking();               // link + BT stack, or a timeout
    watchdog_enable(WATCHDOG_TIMEOUT_MS, true);
    return bt_esp_is_powered();
}

static bool ext_kb_bt_connect(const uint8_t mac[6]) {
    if (!ext_kb_bt_esp_up()) return false;
    s_btkb_on = true;
    s_btkb_paging = true;
    s_btkb_passkey = ESP_LINK_KB_PASSKEY_NONE;
    memcpy(s_btkb_target, mac, 6);
    s_btkb_last_err = 0;
    s_btkb_tries = 1;
    kb_hid_reset(&s_btkb_hid);
    const uint64_t now = time_us_64();
    s_btkb_next_page = now + BTKB_RETRY_US;
    s_btkb_next_poll = now;
    if (!esp_link_bt_kb_connect(mac)) {
        s_btkb_state = ESP_LINK_KB_IDLE;
        return false;
    }
    s_btkb_state = ESP_LINK_KB_CONNECTING;
    return true;
}

// The UI gave up waiting (B, or its window ran out): stop re-paging. The ESP
// stays up and connectable, so the keyboard can still come in on a keypress.
static inline void ext_kb_bt_stop_paging(void) { s_btkb_paging = false; }

// End the session: drop the keyboard and the ESP's power ("the ESP is only
// powered when it has something to do", bluetooth.h). The rail drop also ends
// a session nobody could tell the ESP about.
static void ext_kb_bt_end(void) {
    if (!s_btkb_on) return;
    if (bt_esp_is_powered()) esp_link_bt_kb_disconnect();
    bt_link_release();
    s_btkb_on = false;
    s_btkb_paging = false;
    s_btkb_state = ESP_LINK_KB_OFF;
    s_btkb_passkey = ESP_LINK_KB_PASSKEY_NONE;
    kb_hid_reset(&s_btkb_hid);
}

// Forget the remembered keyboard: the bond on the ESP too, if it is up.
static void ext_kb_bt_forget(void) {
    if (s_btkb_on && bt_esp_is_powered()) esp_link_bt_forget(s_btkb.mac);
    ext_kb_bt_end();
    memset(&s_btkb, 0, sizeof(s_btkb));
    f_unlink(BTKB_FILE_PATH);
}

// One poll: the state, a passkey, and every queued report through the parser.
// A queue deeper than one answer is drained in a few back-to-back polls.
static void ext_kb_bt_poll(uint64_t now) {
    uint8_t rpts[ESP_LINK_KB_POLL_MAX * ESP_LINK_KB_REPORT_LEN];
    for (int round = 0; round < 4; round++) {
        esp_link_bt_kb_poll_t h;
        if (!esp_link_bt_kb_poll(&h, rpts)) return;
        if (h.state != ESP_LINK_KB_CONNECTED && s_btkb_state == ESP_LINK_KB_CONNECTED)
            kb_hid_reset(&s_btkb_hid);        // dropped mid-key: no repeat runs on
        s_btkb_state = h.state;
        s_btkb_passkey = h.passkey;
        if (h.last_err) s_btkb_last_err = h.last_err;
        for (uint8_t i = 0; i < h.count; i++)
            kb_hid_report(&s_btkb_hid, rpts + i * ESP_LINK_KB_REPORT_LEN, now, &g_kb_q);
        if (!h.more) return;
    }
}

static void ext_kb_bt_service(uint64_t now) {
    if (!s_btkb_on || !bt_esp_is_powered()) return;
    // The doorbell: P16 on the IO expander's PORT1, which the app's button read
    // (PORT0) never clears. esp_event_poll() reads it, clearing the nINT.
    bool rang = false;
    if (!gpio_read(GPIO_IOX_nINT)) rang = esp_event_poll();
    if (g_esp_event_pending) { g_esp_event_pending = false; rang = true; }
    if (rang || now >= s_btkb_next_poll) {
        ext_kb_bt_poll(now);
        s_btkb_next_poll = now + BTKB_POLL_US;
    }
    if (s_btkb_state == ESP_LINK_KB_CONNECTED) {
        s_btkb_paging = false;                // it's here: nothing left to page for
    } else if (s_btkb_paging && s_btkb_state == ESP_LINK_KB_IDLE && now >= s_btkb_next_page) {
        // The last page failed (the keyboard is asleep, or pairing fell
        // through): page again -- the keyboard ASKED for, which while pairing
        // is not the remembered one (that was all zeros on a first pairing).
        s_btkb_next_page = now + BTKB_RETRY_US;
        if (s_btkb_tries < 255) s_btkb_tries++;
        if (esp_link_bt_kb_connect(s_btkb_target)) s_btkb_state = ESP_LINK_KB_CONNECTING;
    }
    kb_hid_tick(&s_btkb_hid, now, &g_kb_q);
}
#else
static inline bool ext_kb_bt_connected(void) { return false; }
#endif /* ENABLE_BT_KEYBOARD */

// ================================================================= shared ==

static inline bool ext_kb_any_connected(void) {
    return ext_kb_usb_connected() || ext_kb_bt_connected();
}

// Once a loop, from every Notes loop (nu_tick).
static void ext_kb_service(void) {
    const uint64_t now = time_us_64();
#if ENABLE_USB_KEYBOARD
    ext_kb_usb_service(now);
#endif
#if ENABLE_BT_KEYBOARD
    ext_kb_bt_service(now);
#endif
    (void)now;
}

#else  /* !EXT_KB: nothing types, and the callers compile unchanged */
static inline bool ext_kb_pop(kb_ev_t *e)        { (void)e; return false; }
static inline void ext_kb_flush(void)            {}
static inline void ext_kb_service(void)          {}
static inline bool ext_kb_any_connected(void)    { return false; }
#endif /* EXT_KB */

#endif /* EXT_KEYBOARD_H */

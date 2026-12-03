#ifndef BLUETOOTH_H
#define BLUETOOTH_H

/* ============================================================
 * Bluetooth device menu + pairing store.  See [[project_bt_audio_plan]] P4.
 *
 * THE ESP IS ONLY POWERED WHEN IT HAS SOMETHING TO DO. There is deliberately no
 * "Bluetooth: ON" toggle -- an idle-but-powered radio is the single largest
 * consumer on the board and the one state the user can never usefully be in. The
 * ESP comes up for exactly four reasons and goes back down as soon as they end:
 *
 *   - auto-connect at boot, if it is on and at least one device is paired
 *   - the user pressing A on a paired device
 *   - the "Add New Device" scan
 *   - a live link (it stays up as long as audio is flowing)
 *
 * so "Disconnect" IS the off switch, and Auto-Connect OFF is "never come up on
 * your own". Both are reachable from the same screen.
 *
 * The connect itself is NOT implemented here: bt_request_connect_ex() (audio.h)
 * hands it to the same state machine the sleep/power-save wake uses, which
 * already knows how to re-power a cold ESP, wait out its ~500ms boot, hand P16
 * back as the doorbell, retry and give up.
 *
 * Requires (include AFTER these): esp_link.h (esp_link_bt_*), audio.h (the
 * connect engine + g_bt_streaming), sd.h (SETTINGS_DIR, ensure_settings_dir,
 * bars), in_game_menu.h (the shared menu model + draw_options_list).
 * run_bt_screen()/bt_auto_service() are forward-declared in prototypes.h so the
 * earlier headers can call them.
 * ============================================================ */

#if ENABLE_ESP

/* ---------------------------------------------------------------- store ---- */

#define BT_FILE_PATH    SETTINGS_DIR "/bt_devices.bin"
#define BT_FILE_MAGIC   0x30565442u   /* 'BTV0' (LE) */
#define BT_SLOT_COUNT   3
#define BT_SLOT_NONE    0xFFu

/* One paired sink. The MAC is what actually matters -- the bond itself lives in
 * the ESP's NVS and survives both an ESP power cut and an RP2350 reflash; this
 * file only remembers WHICH devices to offer and what to call them. */
typedef struct {
    uint8_t mac[6];
    uint8_t in_use;
    uint8_t name_len;                    /* 0..ESP_LINK_BT_NAME_MAX */
    char    name[ESP_LINK_BT_NAME_MAX];
} bt_slot_t;                             /* 32 bytes */

typedef struct {
    uint32_t  magic;
    uint8_t   version;
    uint8_t   auto_connect;              /* try the paired sinks at power-on */
    uint8_t   preferred;                 /* slot tried first, BT_SLOT_NONE if none */
    uint8_t   reserved;
    bt_slot_t slots[BT_SLOT_COUNT];
} bt_devices_file_t;                     /* 104 bytes */

static bt_devices_file_t g_bt_dev = {
    .magic = BT_FILE_MAGIC, .version = 1,
    .auto_connect = 1, .preferred = BT_SLOT_NONE,
};
static bool s_bt_dev_loaded = false;
/* Unsaved changes pending. See bt_devices_save_if_dirty(). */
static bool s_bt_dev_dirty = false;

/* Timings (ESP_BT_AUTO_TRY_MS / ESP_BT_MENU_TRY_MS / ESP_BT_SCAN_MS) live in
 * settings_esp_link.h with the rest of the link's knobs. */

/* NUL-terminate a slot name for display. Falls back to the MAC tail so a device
 * whose EIR carried no name is still distinguishable from the others. */
static void bt_slot_name(const bt_slot_t *s, char *out, size_t out_sz) {
    uint8_t n = s->name_len > ESP_LINK_BT_NAME_MAX ? ESP_LINK_BT_NAME_MAX : s->name_len;
    if (n == 0 || out_sz < 2) {
        snprintf(out, out_sz, "%02x:%02x", s->mac[4], s->mac[5]);
        return;
    }
    if (n >= out_sz) n = (uint8_t)(out_sz - 1);
    memcpy(out, s->name, n);
    out[n] = '\0';
}

static inline bool bt_mac_eq(const uint8_t a[6], const uint8_t b[6]) {
    return memcmp(a, b, 6) == 0;
}

static int bt_slot_find(const uint8_t mac[6]) {
    for (int i = 0; i < BT_SLOT_COUNT; ++i)
        if (g_bt_dev.slots[i].in_use && bt_mac_eq(g_bt_dev.slots[i].mac, mac)) return i;
    return -1;
}

static int bt_slot_count_used(void) {
    int n = 0;
    for (int i = 0; i < BT_SLOT_COUNT; ++i) if (g_bt_dev.slots[i].in_use) n++;
    return n;
}

/* NEVER mount or unmount a volume somebody else already owns.
 *
 * Both are destructive to a running app: `f_mount` bumps `fs->id`, which turns
 * every FIL already open into FR_INVALID_OBJECT (9), and `f_unmount` leaves the
 * volume with no work area so every later f_open returns FR_NOT_ENABLED (12) --
 * a music session dies mid-track and stays dead until reboot. (A FAILED f_mount
 * does the same, because FatFs clears the old registration before it tries.)
 * mp3.h's settings load/save take an `sd_mounted` flag for exactly this reason;
 * this self-detects instead, since the store is written from several contexts. */
static inline bool bt_sd_is_mounted(void) {
    sd_card_t *pSD = sd_get_by_num(0);
    return pSD && pSD->fatfs.fs_type != 0;
}

/* Load the pairing store. Best-effort: a missing/short/foreign file just leaves
 * the defaults (auto-connect on, nothing paired), and nothing is written back
 * until the user actually changes something. */
void bt_devices_load(void) {
    s_bt_dev_loaded = true;

    sd_card_t *pSD = sd_get_by_num(0);
    bool mounted = bt_sd_is_mounted();
    if (!mounted && f_mount(&pSD->fatfs, pSD->pcName, 1) != FR_OK) return;

    bt_devices_file_t f;
    FIL fil; UINT br = 0;
    if (f_open(&fil, BT_FILE_PATH, FA_READ) == FR_OK) {
        f_read(&fil, &f, sizeof(f), &br);
        f_close(&fil);
        if (br == sizeof(f) && f.magic == BT_FILE_MAGIC) {
            g_bt_dev = f;
            if (g_bt_dev.preferred >= BT_SLOT_COUNT) g_bt_dev.preferred = BT_SLOT_NONE;
        }
    }
    if (!mounted) f_unmount(pSD->pcName);
}

/* Edits only mark the store dirty; the card is written at POWER-OFF, alongside
 * steps.bin and system.bin, exactly like every other small settings file here.
 *
 * Writing on each edit instead would mean writing while the panel is live, and
 * SD traffic under core1's scanout tears it ([[project_shutdown_lcd_sd_xip]]) --
 * which would need the display torn down or frozen around a change the user made
 * in a menu. The power-off paths have already done that teardown, so the write
 * costs nothing there and needs no display handling of its own.
 *
 * The trade: a battery pull (not a switch-off) between pairing and power-off
 * loses the slot. Cheap to recover -- the ESP-side SSP bond lives in its NVS and
 * survives regardless, so re-adding the device connects immediately. */
static inline void bt_devices_mark_dirty(void) { s_bt_dev_dirty = true; }

/* Write the store. ONLY safe from a power-off / pre-reboot path: the panel must
 * already be down (every caller has just run save_system_settings with
 * hold_sd_busy=true, or the equivalent teardown). Never call it from a menu. */
void bt_devices_save_if_dirty(void) {
    if (!s_bt_dev_dirty) return;
    if (!s_bt_dev_loaded) return;   /* never loaded -> don't stamp defaults over a real file */
    s_bt_dev_dirty = false;

    g_bt_dev.magic   = BT_FILE_MAGIC;
    g_bt_dev.version = 1;

    sd_card_t *pSD = sd_get_by_num(0);
    if (f_mount(&pSD->fatfs, pSD->pcName, 1) == FR_OK) {
        if (ensure_settings_dir()) {
            FIL fil; UINT bw = 0;
            if (f_open(&fil, BT_FILE_PATH, FA_CREATE_ALWAYS | FA_WRITE) == FR_OK) {
                f_write(&fil, &g_bt_dev, sizeof(g_bt_dev), &bw);
                f_close(&fil);
                printf("I Saved BT devices (%u bytes)\n", bw);
            }
        }
        f_unmount(pSD->pcName);
    }
    watchdog_update();
}

/* Remember a newly paired device. Reuses the slot a known MAC already holds (so
 * re-pairing refreshes the name instead of eating a second slot). Returns the
 * slot, or -1 when all three are taken -- the caller tells the user to remove
 * one rather than silently evicting a device they still use. */
static int bt_slot_add(const uint8_t mac[6], const char *name, uint8_t name_len) {
    /* Never persist an all-zero MAC. Nothing on air has one, so it only gets here
     * from an entry we failed to read off the ESP -- and the damage is permanent
     * and invisible: it eats one of three slots, shows up as "00:00", and the boot
     * sweep spends a full ESP_BT_AUTO_TRY_MS of radio paging it every single boot
     * until the user works out they have to Remove it. The scan loop below already
     * truncates rather than leaving such a hole; this is the funnel every add goes
     * through, so it is the cheap place to make the store itself unspoilable. */
    static const uint8_t bt_mac_zero[6] = {0};
    if (!mac || bt_mac_eq(mac, bt_mac_zero)) return -1;

    int idx = bt_slot_find(mac);
    if (idx < 0) {
        for (int i = 0; i < BT_SLOT_COUNT && idx < 0; ++i)
            if (!g_bt_dev.slots[i].in_use) idx = i;
    }
    if (idx < 0) return -1;

    bt_slot_t *s = &g_bt_dev.slots[idx];
    memset(s, 0, sizeof(*s));
    memcpy(s->mac, mac, 6);
    s->in_use = 1;
    if (name && name_len) {
        if (name_len > ESP_LINK_BT_NAME_MAX) name_len = ESP_LINK_BT_NAME_MAX;
        memcpy(s->name, name, name_len);
        s->name_len = name_len;
    }
    return idx;
}

/* Record which slot last connected, so the auto-connect sweep tries it first.
 * Marks dirty only on an actual change -- a boot that reconnects the same sink
 * must not dirty the store every time. */
static void bt_slot_mark_preferred(int idx) {
    if (idx < 0 || idx >= BT_SLOT_COUNT) return;
    if (g_bt_dev.preferred == (uint8_t)idx) return;
    g_bt_dev.preferred = (uint8_t)idx;
    bt_devices_mark_dirty();
}

/* ------------------------------------------------------- auto-connect ------ */
/*
 * A sweep over the paired slots, preferred first. One candidate is in flight at
 * a time (the engine in audio.h owns the attempt); when it gives up we step to
 * the next, and when the list is exhausted with nothing connected we power the
 * ESP back down -- that is the whole point of the sweep, not just a tidy-up.
 *
 * Stepped from bt_auto_service(), which audio.h's per-loop BT hooks already call
 * from every app loop, so it needs no timer of its own.
 */
static bool    s_bt_sweep_run  = false;
static uint8_t s_bt_sweep_order[BT_SLOT_COUNT];
static uint8_t s_bt_sweep_n    = 0;   /* candidates in the order list */
static uint8_t s_bt_sweep_pos  = 0;   /* next candidate to try */

bool bt_auto_connect_enabled(void) { return g_bt_dev.auto_connect != 0; }

/* "The sweep owns the radio." Distinct from bt_link_busy(): between two
 * candidates the sweep holds the ESP up with no connect in flight. Exported so
 * audio.h's radio invariant can tell that apart from "nothing has a job". */
bool bt_sweep_running(void) { return s_bt_sweep_run; }

/* Build the candidate order: preferred slot first, then the rest in slot order. */
static void bt_sweep_build_order(void) {
    s_bt_sweep_n = 0;
    if (g_bt_dev.preferred < BT_SLOT_COUNT &&
        g_bt_dev.slots[g_bt_dev.preferred].in_use) {
        s_bt_sweep_order[s_bt_sweep_n++] = g_bt_dev.preferred;
    }
    for (uint8_t i = 0; i < BT_SLOT_COUNT; ++i) {
        if (!g_bt_dev.slots[i].in_use) continue;
        if (s_bt_sweep_n && s_bt_sweep_order[0] == i) continue;   /* already first */
        s_bt_sweep_order[s_bt_sweep_n++] = i;
    }
    s_bt_sweep_pos = 0;
}

/* Kick off an auto-connect sweep (boot, or an app entry that wants another try).
 * No-op when auto-connect is off, nothing is paired, audio is already on BT, or
 * a connect is already in flight. */
void bt_auto_connect_start(void) {
    if (!g_bt_dev.auto_connect) return;
    if (g_bt_streaming || bt_link_busy() || s_bt_sweep_run) return;
    bt_sweep_build_order();
    if (s_bt_sweep_n == 0) return;
    s_bt_sweep_run = true;
    bt_auto_service();          /* fire the first candidate now */
}

void bt_auto_service(void) {
    if (!s_bt_sweep_run) return;

    /* Connected: the sweep's job is done. Remember the winner so the next boot
     * tries it first. */
    if (g_bt_streaming) {
        s_bt_sweep_run = false;
        if (s_bt_sweep_pos > 0)
            bt_slot_mark_preferred(s_bt_sweep_order[s_bt_sweep_pos - 1]);
        return;
    }
    if (bt_link_busy()) return;             /* attempt still in flight */

    if (s_bt_sweep_pos >= s_bt_sweep_n) {   /* nobody answered */
        s_bt_sweep_run = false;
        printf("[bt] auto-connect: no paired device answered -> ESP off\n");
        bt_link_power_down();
        return;
    }

    const bt_slot_t *s = &g_bt_dev.slots[s_bt_sweep_order[s_bt_sweep_pos++]];
    char nm[ESP_LINK_BT_NAME_MAX + 1];
    bt_slot_name(s, nm, sizeof(nm));
    printf("[bt] auto-connect: trying '%s'\n", nm);
    bt_request_connect_ex(s->mac, ESP_BT_AUTO_TRY_MS);
}

/* The sink went away ON ITS OWN -- headphones into a case, walked out of range,
 * sink powered off. NOT a deliberate teardown (those call bt_link_power_down()
 * directly and must never land here, or pressing Disconnect would immediately
 * dial the device back). bt_stream_dropped() has already put audio back on the
 * speaker by the time we get here; the only question left is the radio.
 *
 * Historically this path did NOTHING to the ESP -- it predates the power model,
 * so the single most common way a session ends left the radio powered with no
 * link and no job, which is precisely the state the rest of this file exists to
 * make unreachable.
 *
 * Brief drops self-heal, so it is worth ONE attempt at getting the sink back
 * before giving up. Deliberately NOT the full auto-connect sweep: this is a
 * recovery, not a search. The user was listening on a specific device, and
 * falling through to the next paired slot would move their audio to a different
 * one -- a speaker in another room, a car -- which is never what someone whose
 * headphones just died is asking for. One candidate: the device that dropped.
 *
 * The sweep machinery is still what runs it, loaded with that single slot, so
 * the give-up path (power the ESP down when the candidate list is exhausted)
 * comes for free. A sink that connects-and-drops repeatedly must NOT be able to
 * hold the radio hot through this door, hence the rate limit -- past it a drop
 * powers down instead of retrying. */
void bt_on_stream_lost(void) {
    static uint32_t s_next_recover_us = 0;
    uint32_t now = time_us_32();

    /* The device we were on. Every path that establishes a link marks it
     * preferred, so this is the one that just went away. */
    int slot = (g_bt_dev.preferred < BT_SLOT_COUNT &&
                g_bt_dev.slots[g_bt_dev.preferred].in_use)
                 ? (int)g_bt_dev.preferred : -1;

    bool may_recover = g_bt_dev.auto_connect && slot >= 0 &&
                       (s_next_recover_us == 0 ||
                        (int32_t)(now - s_next_recover_us) >= 0);

    if (may_recover) {
        s_next_recover_us = now + ESP_BT_RECOVER_MIN_GAP_MS * 1000u;
        char nm[ESP_LINK_BT_NAME_MAX + 1];
        bt_slot_name(&g_bt_dev.slots[slot], nm, sizeof(nm));
        printf("[bt] link lost -> trying to get '%s' back\n", nm);
        s_bt_sweep_order[0] = (uint8_t)slot;   /* that device ONLY */
        s_bt_sweep_n        = 1;
        s_bt_sweep_pos      = 0;
        s_bt_sweep_run      = true;
        bt_auto_service();                     /* fires it now */
        return;
    }

    printf("[bt] link lost -> ESP off\n");
    s_bt_sweep_run = false;
    bt_link_power_down();
}

/* Give up on any sweep in progress and drop the radio. Called by the launcher's
 * app dispatch for every app that has no audio to send over BT -- there is
 * nothing for the radio to carry there, so it must not stay up.
 *
 * bt_link_release(), NOT bt_link_power_down(): no disconnect is announced, the
 * radio simply goes away under the sink. Telling it we are leaving makes it treat
 * the session as finished and go idle, and the next auto-connect then has to wait
 * for it to wake up -- observed on hardware, and the same reason the power-off
 * paths leave the link live (see the note further down). Here the sink sees
 * exactly what it sees on a power-off: a source that vanished, which it handles
 * by holding the link out and re-paging us until we come back. It also skips both
 * UART round trips, so an app launch costs nothing at all. */
void bt_app_release_esp(void) {
    s_bt_sweep_run = false;
    if (bt_esp_is_powered()) bt_link_release();
}

/* DEVICE POWER-OFF: we deliberately do NOT disconnect. TESTED ON HARDWARE, and
 * the result was the opposite of what the tidy version predicts.
 *
 * The power-off paths (switch flip, battery die, the Settings save+reboot -- the
 * reboot pulls the ESP's rail too, IOX_ESP_EN returns to its default on the way
 * up) save the store and then let the rail collapse with A2DP still live. The
 * sink is left holding a link to a source that vanished, which LOOKS like the
 * thing to fix: it holds that link until its supervision timeout, so headphones
 * won't fall back to a phone and a speaker sits "connected" for a few seconds.
 *
 * Handing the link down first was tried and REVERTED -- it made the next power-on
 * reconnect noticeably worse. Sinks treat an explicit disconnect as "the user
 * ended this session" and go idle: slower page scan, sniff, or not connectable at
 * all until something pokes them. An abrupt loss does the opposite -- the sink
 * holds the link through its timeout and keeps actively re-paging the source it
 * lost, so it is still wide awake when we come back up. Our whole model is that
 * WE page THEM (bt_auto_connect_start), so anything that makes the sink less
 * page-scannable is paid straight out of our reconnect time. The few seconds of a
 * stale link on the sink cost less than a boot that can't get the sink back.
 *
 * This is only true of the rail dropping. Sleep and the deliberate teardowns
 * (Disconnect, sweep give-up, a non-audio app launch) still disconnect properly
 * via bt_link_suspend/bt_link_power_down -- those keep running afterwards, so
 * leaving a sink hanging there would be a bug, not a trade. */

/* Per-pass BT upkeep for the screens that sit BEFORE audio.h in the include
 * order (the launcher + ROM picker live in sd.h, and bt_audio_service() is
 * static inline). Same call, just reachable through prototypes.h. */
void bt_service_idle(void) { bt_audio_service(); }

/* ------------------------------------------------------------- UI ---------- */
/*
 * Rows are rebuilt on every refresh because their text carries live state (the
 * connection dot). The shared menu model has no per-row context, so labels are
 * formatted into these buffers and pointed at directly.
 */
#define BT_UI_MAX_ROWS  (BT_SLOT_COUNT + 3)
#define BT_UI_LABEL_LEN 40
#define BT_FOUND_MAX    8

/* Row scratch lives on the HEAP for exactly as long as a screen is open, never
 * in .bss. These screens are opened rarely and briefly, while SRAM here is the
 * scarce resource -- during music the free pool sits around 22 KB with an 8 KB
 * largest hole, so ~1.5 KB of permanently-resident menu scratch is real money.
 * Same lifecycle the shared menus already use (ig_menu_items_init_heap /
 * mp3_menu_items_init): allocate on entry, free on exit. Too big for the stack
 * as well -- the core stacks are 8 KB (see [[feedback_big_buffers_heap]]). */
typedef struct {
    char           label[BT_UI_MAX_ROWS][BT_UI_LABEL_LEN];
    ig_menu_item_t items[BT_UI_MAX_ROWS];
    int8_t         slot[BT_UI_MAX_ROWS];   /* slot a row edits, <0 = a BT_ROW_* kind */
    int            count;
} bt_ui_rows_t;
static bt_ui_rows_t *s_bt_ui = NULL;       /* non-NULL only while the screen is up */

/* Row kinds, kept out of the shared IG_ACT_* enum -- they never leave this file. */
enum { BT_ROW_OTHER = -1, BT_ROW_AUTO = -2, BT_ROW_ADD = -3, BT_ROW_REMOVE = -4 };

/* Live view of the link, refreshed from the ESP only while it is powered (every
 * UART call against a powered-down ESP costs a full timeout). */
static uint8_t s_bt_ui_state = ESP_LINK_BT_OFF;
static uint8_t s_bt_ui_peer[6] = {0};
static int     s_bt_ui_connecting_slot = -1;   /* shows the hollow dot */

static void bt_ui_refresh_status(void) {
    if (!bt_esp_is_powered()) {
        s_bt_ui_state = ESP_LINK_BT_OFF;
        memset(s_bt_ui_peer, 0, 6);
        return;
    }
    esp_link_bt_status_t st;
    if (!esp_link_bt_get_status(&st)) return;   /* keep the last known view */
    s_bt_ui_state = st.state;
    memcpy(s_bt_ui_peer, st.mac, 6);
}

static bool bt_ui_slot_connected(int slot) {
    if (slot < 0 || !g_bt_dev.slots[slot].in_use) return false;
    if (s_bt_ui_state != ESP_LINK_BT_CONNECTED &&
        s_bt_ui_state != ESP_LINK_BT_STREAMING) return false;
    return bt_mac_eq(g_bt_dev.slots[slot].mac, s_bt_ui_peer);
}

static void bt_get_auto_text(char *out, size_t sz) {
    snprintf(out, sz, "%s", g_bt_dev.auto_connect ? "ON" : "OFF");
}

static void bt_toggle_auto(void) {
    g_bt_dev.auto_connect = !g_bt_dev.auto_connect;
    bt_devices_mark_dirty();
}

/* Build the device list. Only PAIRED slots get a row: empty placeholders say
 * nothing that "Add New Device" two rows down doesn't already say.
 *
 * The dot is the connection state -- filled for the connected device, grey for
 * the one being connected, absent otherwise. (U+2022 is in the Montserrat build;
 * a hollow dot is not, so "empty" is the same glyph recolored -- the row
 * renderer has recoloring on.) */
static void bt_ui_build(void) {
    int n = 0;

    snprintf(s_bt_ui->label[n], BT_UI_LABEL_LEN, "Auto-Connect  ");
    s_bt_ui->items[n] = (ig_menu_item_t){ s_bt_ui->label[n], IG_ITEM_TOGGLE,
        bt_get_auto_text, bt_toggle_auto, bt_toggle_auto, bt_toggle_auto, IG_ACT_NONE };
    s_bt_ui->slot[n] = BT_ROW_AUTO;
    n++;

    for (int i = 0; i < BT_SLOT_COUNT; ++i) {
        if (!g_bt_dev.slots[i].in_use) continue;
        char nm[ESP_LINK_BT_NAME_MAX + 1];
        bt_slot_name(&g_bt_dev.slots[i], nm, sizeof(nm));

        if (bt_ui_slot_connected(i))
            snprintf(s_bt_ui->label[n], BT_UI_LABEL_LEN, "\xE2\x80\xA2 %s", nm);
        else if (i == s_bt_ui_connecting_slot)
            snprintf(s_bt_ui->label[n], BT_UI_LABEL_LEN, "#808080 \xE2\x80\xA2# %s", nm);
        else
            snprintf(s_bt_ui->label[n], BT_UI_LABEL_LEN, "   %s", nm);

        s_bt_ui->items[n] = (ig_menu_item_t){ s_bt_ui->label[n], IG_ITEM_ACTION,
            NULL, NULL, NULL, NULL, IG_ACT_NONE };
        s_bt_ui->slot[n] = (int8_t)i;
        n++;
    }

    snprintf(s_bt_ui->label[n], BT_UI_LABEL_LEN, "Add New Device ->");
    s_bt_ui->items[n] = (ig_menu_item_t){ s_bt_ui->label[n], IG_ITEM_ACTION,
        NULL, NULL, NULL, NULL, IG_ACT_NONE };
    s_bt_ui->slot[n] = BT_ROW_ADD;
    n++;

    if (bt_slot_count_used() > 0) {
        snprintf(s_bt_ui->label[n], BT_UI_LABEL_LEN, "Remove Device ->");
        s_bt_ui->items[n] = (ig_menu_item_t){ s_bt_ui->label[n], IG_ITEM_ACTION,
            NULL, NULL, NULL, NULL, IG_ACT_NONE };
        s_bt_ui->slot[n] = BT_ROW_REMOVE;
        n++;
    }

    s_bt_ui->count = n;
}

/* What A does on the highlighted row. */
static void bt_ui_hint(int sel, lv_obj_t *hint_left) {
    if (sel < 0 || sel >= s_bt_ui->count) { lv_label_set_text(hint_left, ""); return; }
    int slot = s_bt_ui->slot[sel];
    if (slot == BT_ROW_AUTO)        lv_label_set_text(hint_left, "A: Toggle");
    else if (slot >= 0)             lv_label_set_text(hint_left,
                                        bt_ui_slot_connected(slot) ? "A: Disconnect"
                                                                   : "A: Connect");
    else                            lv_label_set_text(hint_left, "A: Select");
}

/* Pump LVGL + the watchdog for one UI frame. Used by the blocking waits (connect,
 * scan) so the screen stays alive and the dog stays fed while the controls are
 * locked. Returns false if the user is powering off / the battery died, so the
 * wait can bail out. */
static bool bt_ui_pump(uint32_t *last_tick_ms) {
    uint32_t now = to_ms_since_boot(get_absolute_time());
    lv_tick_inc(now - *last_tick_ms);
    *last_tick_ms = now;
    lv_timer_handler();
    watchdog_update();
    sleep_ms(10);
    return gpio_read(GPIO_SW_OUT) && !low_power_shutdown;
}

/* B during one of the blocking connect waits = "stop trying".
 *
 * The engine's window bounds those waits, but only loosely: ESP_BT_MENU_TRY_MS
 * plus the ESP_BT_CONNECT_GRACE_MS progress extension is a long time to sit with
 * the controls dead and no way out, and a sink that is simply not coming back
 * (left at home, flat battery) burns all of it.
 *
 * No edge tracking needed: these loops are only ever entered from an A press, so
 * B is up when they start and any B we see here is a fresh one. The release wait
 * is not optional though -- the caller's prev_b still says "up", so without it the
 * very same press is read again as "B: Back" the instant we return and the user
 * would be thrown out of the screen for cancelling. Same drain idiom the screens
 * below use, and it bails on power-off rather than spinning. */
static bool bt_ui_cancel_requested(void) {
    if (gpio_read(GPIO_IOX_nINT)) return false;   /* nothing latched on the IOX */
    read_io_expander_states(0);
    if (gpio_read(IOX_B_B)) return false;         /* ...something other than B moved */
    do {
        read_io_expander_states(0);
        watchdog_update();
        sleep_ms(5);
    } while (!gpio_read(IOX_B_B) && gpio_read(GPIO_SW_OUT) && !low_power_shutdown);
    return true;
}

/* Drive a connect attempt to its conclusion with the controls locked, as the
 * user asked for: the whole point is that they can see WHICH device is being
 * tried (the grey dot) and cannot start a second attempt on top of it. B is the
 * one exception -- it abandons the attempt (see bt_ui_cancel_requested). */
static void bt_ui_wait_for_connect(lv_obj_t *list, lv_obj_t *hint_left,
                                   lv_obj_t *hint_right, uint32_t accent,
                                   int selected) {
    uint32_t last_tick = to_ms_since_boot(get_absolute_time());

    lv_label_set_text(hint_left, "Connecting...");
    lv_label_set_text(hint_right, "B: Stop");

    while (bt_link_busy() && !g_bt_streaming) {
        bt_link_service();                       /* the state machine's only driver here */
        if (bt_ui_cancel_requested()) { bt_link_cancel_connect(); break; }
        if (!bt_ui_pump(&last_tick)) break;
    }

    s_bt_ui_connecting_slot = -1;
    bt_ui_refresh_status();
    bt_ui_build();
    if (selected >= s_bt_ui->count) selected = s_bt_ui->count - 1;
    draw_options_list(list, s_bt_ui->items, s_bt_ui->count, selected, 0, accent);
    bt_ui_hint(selected, hint_left);
    lv_label_set_text(hint_right, "B: Back");
}

/* ------------------------------------------------------ add new device ----- */
/*
 * Runs an ESP inquiry and lists what comes back. The ESP is powered up for the
 * scan and powered down again on the way out unless something actually
 * connected -- entering this screen must not leave the radio running.
 */
static void run_bt_add_screen(lv_obj_t *list, lv_obj_t *hint_left,
                              lv_obj_t *hint_right, uint32_t accent) {
    /* Heap, not .bss: ~800 bytes that only matter while a scan is on screen. */
    struct bt_found_scratch {
        char              label[BT_FOUND_MAX][BT_UI_LABEL_LEN];
        ig_menu_item_t    items[BT_FOUND_MAX];
        esp_link_bt_dev_t dev[BT_FOUND_MAX];
    } *sc = (struct bt_found_scratch *)malloc(sizeof(*sc));
    if (!sc) {
        lv_label_set_text(hint_left, "Out of memory");
        sleep_ms(800);
        return;
    }
    memset(sc, 0, sizeof(*sc));
    #define found_label sc->label
    #define found_items sc->items
    #define found       sc->dev

    int found_n = 0, sel = 0, page = 0;

    bool was_powered = bt_esp_is_powered();
    bool connected   = false;

    lv_obj_clean(list);
    lv_label_set_text(hint_left, "Scanning...");
    lv_label_set_text(hint_right, "B: Back");

    uint32_t last_tick = to_ms_since_boot(get_absolute_time());

    /* ~500ms of cold boot if the radio was off. Blocking (it feeds the dog), with
     * the screen already saying "Scanning..." so the pause reads as progress. */
    lv_timer_handler();
    bt_esp_power_up_blocking();
    esp_link_bt_inquiry(true);

    uint32_t scan_started = to_ms_since_boot(get_absolute_time());
    uint32_t next_poll    = 0;
    bool     scanning     = true;
    /* Mirrors `scanning` for the top bar's dim BT glyph -- the menu overlay's
     * status label is still on screen behind this list, and its flash timer runs
     * off the lv_timer_handler() in bt_ui_pump(). Kept in step at every site
     * that flips `scanning`, and cleared unconditionally on the way out. */
    g_bt_scanning = true;

    bool a = 1, b = 1, up = 1, down = 1;
    bool pa = 1, pb = 1, pu = 1, pd = 1;
    read_io_expander_states(0);
    pa = gpio_read(IOX_B_A); pb = gpio_read(IOX_B_B);
    pu = gpio_read(IOX_B_UP); pd = gpio_read(IOX_B_DOWN);

    while (true) {
        if (!gpio_read(GPIO_IOX_nINT)) {
            read_io_expander_states(0);
            a = gpio_read(IOX_B_A); b = gpio_read(IOX_B_B);
            up = gpio_read(IOX_B_UP); down = gpio_read(IOX_B_DOWN);
        }

        if (pressed_edge(pb, b) || !gpio_read(GPIO_SW_OUT) || low_power_shutdown) {
            do {
                read_io_expander_states(0);
                watchdog_update();
                sleep_ms(5);
            } while (!gpio_read(IOX_B_B) && gpio_read(GPIO_SW_OUT) && !low_power_shutdown);
            break;
        }

        uint32_t now = to_ms_since_boot(get_absolute_time());

        /* Poll the ESP's found list ~1.4x/s and rebuild the rows when it grows.
         * The list is cumulative and deduped on the ESP side, so rows never
         * shuffle under the cursor mid-scan. */
        if (scanning && now >= next_poll) {
            next_poll = now + 700;
            uint8_t n = esp_link_bt_found_count();
            if (n > BT_FOUND_MAX) n = BT_FOUND_MAX;
            /* The ESP's found list is cumulative and deduped, so while a scan is
             * running it can only GROW. A count that goes BACKWARDS is therefore
             * never an emptier list -- it is esp_link_bt_found_count() reporting a
             * failed UART round trip, which it can only do by returning 0. Acting
             * on that wipes the rows and resets the cursor for 700ms; worse, if it
             * lands on the last poll before the scan window closes there IS no
             * next poll, and a 20s scan that found devices ends on an empty list
             * reading "Nothing found". Hold the last good count instead. */
            if (n < found_n) n = found_n;
            if (n != found_n) {
                found_n = n;
                for (int i = 0; i < found_n; ++i) {
                    if (!esp_link_bt_get_found((uint8_t)i, &found[i])) {
                        /* Skipping the entry would leave a HOLE: found[i] stays
                         * all-zero and found_items[i] keeps its NULL label, so the
                         * row draws blank but stays selectable -- and pressing A on
                         * it pairs MAC 00:00:00:00:00:00 into the store for good.
                         * The rebuild only runs when the COUNT changes, so nothing
                         * would ever re-read index i either. Truncate instead: the
                         * next poll sees a different count and re-reads the lot. */
                        found_n = i;
                        break;
                    }
                    uint8_t nl = found[i].name_len > ESP_LINK_BT_NAME_MAX
                                   ? ESP_LINK_BT_NAME_MAX : found[i].name_len;
                    if (nl) {
                        if (nl >= BT_UI_LABEL_LEN) nl = BT_UI_LABEL_LEN - 1;
                        memcpy(found_label[i], found[i].name, nl);
                        found_label[i][nl] = '\0';
                    } else {
                        snprintf(found_label[i], BT_UI_LABEL_LEN,
                                 "%02x:%02x:%02x:%02x:%02x:%02x",
                                 found[i].mac[0], found[i].mac[1], found[i].mac[2],
                                 found[i].mac[3], found[i].mac[4], found[i].mac[5]);
                    }
                    found_items[i] = (ig_menu_item_t){ found_label[i], IG_ITEM_ACTION,
                        NULL, NULL, NULL, NULL, IG_ACT_NONE };
                }
                if (sel >= found_n) sel = found_n ? found_n - 1 : 0;
                draw_options_list(list, found_items, found_n, sel, page, accent);
                lv_label_set_text(hint_left, found_n ? "A: Pair" : "Scanning...");
            }

            if (now - scan_started >= ESP_BT_SCAN_MS) {
                esp_link_bt_inquiry(false);
                scanning = false; g_bt_scanning = false;
                lv_label_set_text(hint_left, found_n ? "A: Pair" : "Nothing found");
            }
        }

        bool ue = pressed_edge(pu, up), de = pressed_edge(pd, down);
        bool ae = pressed_edge(pa, a);

        if (found_n > 0 && (ue || de)) {
            if (ue) sel = (sel == 0) ? found_n - 1 : sel - 1;
            else    sel = (sel >= found_n - 1) ? 0 : sel + 1;
            if (sel < page) page = sel;
            else if (sel >= page + IG_VISIBLE_ITEMS) page = sel - (IG_VISIBLE_ITEMS - 1);
            draw_options_list(list, found_items, found_n, sel, page, accent);
        }

        if (ae && found_n > 0 && sel < found_n) {
            if (scanning) { esp_link_bt_inquiry(false); scanning = false; g_bt_scanning = false; }

            int slot = bt_slot_add(found[sel].mac, found[sel].name, found[sel].name_len);
            if (slot < 0) {
                /* Three is the limit by design -- silently evicting a device the
                 * user still uses would be worse than asking. The other way to get
                 * here is bt_slot_add rejecting a bad MAC, which says something
                 * quite different, so don't report both as "Full". */
                lv_label_set_text(hint_left,
                    bt_slot_count_used() >= BT_SLOT_COUNT ? "Full - remove one first"
                                                          : "Bad device - rescan");
            } else {
                bt_devices_mark_dirty();
                s_bt_ui_connecting_slot = slot;
                /* The user picked a device by name; a sweep still in flight must
                 * not dial past it -- or straight back over a cancel. */
                s_bt_sweep_run = false;
                bt_request_connect_ex(found[sel].mac, ESP_BT_MENU_TRY_MS);

                lv_label_set_text(hint_left, "Connecting...");
                lv_label_set_text(hint_right, "B: Stop");
                while (bt_link_busy() && !g_bt_streaming) {
                    bt_link_service();
                    if (bt_ui_cancel_requested()) { bt_link_cancel_connect(); break; }
                    if (!bt_ui_pump(&last_tick)) break;
                }
                s_bt_ui_connecting_slot = -1;
                connected = g_bt_streaming;
                if (connected) bt_slot_mark_preferred(slot);
                break;      /* pairing done (or timed out) -> back to the list */
            }
        }

        pu = up; pd = down; pa = a; pb = b;

        if (!bt_ui_pump(&last_tick)) break;
    }

    if (scanning) esp_link_bt_inquiry(false);
    g_bt_scanning = false;      /* every exit, including the B-back break */

    /* Leave the radio exactly as we found it unless it earned its keep. */
    if (!connected && !g_bt_streaming && !bt_link_busy() && !was_powered)
        bt_link_power_down();

    #undef found_label
    #undef found_items
    #undef found
    free(sc);
}

/* ------------------------------------------------------- remove device ----- */
static void run_bt_remove_screen(lv_obj_t *list, lv_obj_t *hint_left,
                                 lv_obj_t *hint_right, uint32_t accent) {
    /* Heap, not .bss -- same reasoning as the other two screens. */
    struct bt_rm_scratch {
        char           label[BT_SLOT_COUNT][BT_UI_LABEL_LEN];
        ig_menu_item_t items[BT_SLOT_COUNT];
        int8_t         slot[BT_SLOT_COUNT];
    } *sc = (struct bt_rm_scratch *)malloc(sizeof(*sc));
    if (!sc) {
        lv_label_set_text(hint_left, "Out of memory");
        sleep_ms(800);
        return;
    }
    memset(sc, 0, sizeof(*sc));
    #define rm_label sc->label
    #define rm_items sc->items
    #define rm_slot  sc->slot

    int sel = 0;

    lv_label_set_text(hint_left, "A: Remove");
    lv_label_set_text(hint_right, "B: Back");

    bool a = 1, b = 1, up = 1, down = 1;
    bool pa = 1, pb = 1, pu = 1, pd = 1;
    read_io_expander_states(0);
    pa = gpio_read(IOX_B_A); pb = gpio_read(IOX_B_B);
    pu = gpio_read(IOX_B_UP); pd = gpio_read(IOX_B_DOWN);

    uint32_t last_tick = to_ms_since_boot(get_absolute_time());

    #define BT_RM_REBUILD() do {                                                  \
        int n = 0;                                                                \
        for (int i = 0; i < BT_SLOT_COUNT; ++i) {                                 \
            if (!g_bt_dev.slots[i].in_use) continue;                              \
            char nm[ESP_LINK_BT_NAME_MAX + 1];                                    \
            bt_slot_name(&g_bt_dev.slots[i], nm, sizeof(nm));                     \
            snprintf(rm_label[n], BT_UI_LABEL_LEN, "%s", nm);                     \
            rm_items[n] = (ig_menu_item_t){ rm_label[n], IG_ITEM_ACTION,          \
                NULL, NULL, NULL, NULL, IG_ACT_NONE };                            \
            rm_slot[n] = (int8_t)i;                                               \
            n++;                                                                  \
        }                                                                         \
        rm_count = n;                                                             \
        if (sel >= rm_count) sel = rm_count ? rm_count - 1 : 0;                   \
        draw_options_list(list, rm_items, rm_count, sel, 0, accent);              \
    } while (0)

    int rm_count = 0;
    BT_RM_REBUILD();

    while (rm_count > 0) {
        if (!gpio_read(GPIO_IOX_nINT)) {
            read_io_expander_states(0);
            a = gpio_read(IOX_B_A); b = gpio_read(IOX_B_B);
            up = gpio_read(IOX_B_UP); down = gpio_read(IOX_B_DOWN);
        }

        if (pressed_edge(pb, b) || !gpio_read(GPIO_SW_OUT) || low_power_shutdown) {
            do {
                read_io_expander_states(0);
                watchdog_update();
                sleep_ms(5);
            } while (!gpio_read(IOX_B_B) && gpio_read(GPIO_SW_OUT) && !low_power_shutdown);
            break;
        }

        bool ue = pressed_edge(pu, up), de = pressed_edge(pd, down);
        bool ae = pressed_edge(pa, a);

        if (ue || de) {
            if (ue) sel = (sel == 0) ? rm_count - 1 : sel - 1;
            else    sel = (sel >= rm_count - 1) ? 0 : sel + 1;
            draw_options_list(list, rm_items, rm_count, sel, 0, accent);
        }

        if (ae) {
            int slot = rm_slot[sel];

            /* Removing the device we are connected to has to drop the link first,
             * or audio would keep flowing to a sink the user just deleted. */
            if (bt_ui_slot_connected(slot)) {
                s_bt_sweep_run = false;
                bt_link_power_down();
            }
            /* Clear the ESP-side bond too, but only if the radio is up: powering
             * it on purely to forget a bond is not worth ~500ms + the draw, and a
             * stale bond is invisible (re-pairing overwrites it). */
            if (bt_esp_is_powered()) esp_link_bt_forget(g_bt_dev.slots[slot].mac);

            memset(&g_bt_dev.slots[slot], 0, sizeof(g_bt_dev.slots[slot]));
            if (g_bt_dev.preferred == (uint8_t)slot) g_bt_dev.preferred = BT_SLOT_NONE;
            bt_devices_mark_dirty();

            bt_ui_refresh_status();
            BT_RM_REBUILD();
            if (rm_count == 0) break;
        }

        pu = up; pd = down; pa = a; pb = b;
        if (!bt_ui_pump(&last_tick)) break;
    }

    #undef BT_RM_REBUILD
    #undef rm_label
    #undef rm_items
    #undef rm_slot
    free(sc);
}

/* ------------------------------------------------------- main screen ------- */
/*
 * Runs on the caller's existing list + hint bars (no LVGL teardown), exactly
 * like the Settings sub-screens. Reached from the "Bluetooth ->" row of the
 * in-game menu, the Now Playing menu and the home-screen Settings app.
 */
void run_bt_screen(lv_obj_t *list, lv_obj_t *hint_left, lv_obj_t *hint_right,
                   uint32_t accent) {
    int sel = 0;

    s_bt_ui = (bt_ui_rows_t *)malloc(sizeof(*s_bt_ui));
    if (!s_bt_ui) {                       /* no room right now -- say so, don't crash */
        lv_obj_clean(list);
        lv_label_set_text(hint_left, "Out of memory");
        lv_label_set_text(hint_right, "B: Back");
        sleep_ms(800);
        return;
    }
    memset(s_bt_ui, 0, sizeof(*s_bt_ui));

    s_bt_ui_connecting_slot = -1;
    bt_ui_refresh_status();
    bt_ui_build();
    draw_options_list(list, s_bt_ui->items, s_bt_ui->count, sel, 0, accent);
    bt_ui_hint(sel, hint_left);
    lv_label_set_text(hint_right, "B: Back");

    bool a = 1, b = 1, up = 1, down = 1, left = 1, right = 1;
    bool pa = 1, pb = 1, pu = 1, pd = 1, pl = 1, pr = 1;
    read_io_expander_states(0);
    pa = gpio_read(IOX_B_A); pb = gpio_read(IOX_B_B);
    pu = gpio_read(IOX_B_UP); pd = gpio_read(IOX_B_DOWN);
    pl = gpio_read(IOX_B_LEFT); pr = gpio_read(IOX_B_RIGHT);

    uint32_t last_tick = to_ms_since_boot(get_absolute_time());
    uint32_t next_status_poll = to_ms_since_boot(get_absolute_time()) + 1000;

    while (true) {
        if (!gpio_read(GPIO_IOX_nINT)) {
            read_io_expander_states(0);
            a = gpio_read(IOX_B_A); b = gpio_read(IOX_B_B);
            up = gpio_read(IOX_B_UP); down = gpio_read(IOX_B_DOWN);
            left = gpio_read(IOX_B_LEFT); right = gpio_read(IOX_B_RIGHT);
        }

        if (pressed_edge(pb, b) || !gpio_read(GPIO_SW_OUT) || low_power_shutdown) {
            do {
                read_io_expander_states(0);
                watchdog_update();
                sleep_ms(5);
            } while (!gpio_read(IOX_B_B) && gpio_read(GPIO_SW_OUT) && !low_power_shutdown);
            break;
        }

        /* A background reconnect (post-sleep, or a sweep started elsewhere) can
         * land while this screen is open -- keep driving it and keep the dot
         * honest. Costs one UART round trip a second, and only while powered. */
        uint32_t now = to_ms_since_boot(get_absolute_time());
        bt_link_service();
        if (now >= next_status_poll) {
            next_status_poll = now + 1000;
            uint8_t was_state = s_bt_ui_state;
            bt_ui_refresh_status();
            if (was_state != s_bt_ui_state) {
                bt_ui_build();
                if (sel >= s_bt_ui->count) sel = s_bt_ui->count - 1;
                draw_options_list(list, s_bt_ui->items, s_bt_ui->count, sel, 0, accent);
                bt_ui_hint(sel, hint_left);
            }
        }

        bool ue = pressed_edge(pu, up), de = pressed_edge(pd, down);
        bool le = pressed_edge(pl, left), re = pressed_edge(pr, right);
        bool ae = pressed_edge(pa, a);
        bool redraw = false;

        if (ue) { sel = (sel == 0) ? s_bt_ui->count - 1 : sel - 1; redraw = true; }
        if (de) { sel = (sel >= s_bt_ui->count - 1) ? 0 : sel + 1; redraw = true; }

        int slot = (sel >= 0 && sel < s_bt_ui->count) ? s_bt_ui->slot[sel] : BT_ROW_OTHER;

        if ((le || re) && slot == BT_ROW_AUTO) { bt_toggle_auto(); redraw = true; }

        if (ae) {
            if (slot == BT_ROW_AUTO) {
                bt_toggle_auto();
                redraw = true;
            } else if (slot == BT_ROW_ADD) {
                run_bt_add_screen(list, hint_left, hint_right, accent);
                bt_ui_refresh_status();
                redraw = true;
            } else if (slot == BT_ROW_REMOVE) {
                run_bt_remove_screen(list, hint_left, hint_right, accent);
                bt_ui_refresh_status();
                if (sel >= s_bt_ui->count) sel = 0;
                redraw = true;
            } else if (slot >= 0) {
                if (bt_ui_slot_connected(slot)) {
                    /* Disconnect IS the off switch: drop the link and cut the
                     * ESP's power (and stop any sweep, or it would just dial
                     * the next device straight back). */
                    s_bt_sweep_run = false;
                    bt_link_power_down();
                    bt_ui_refresh_status();
                    redraw = true;
                } else {
                    s_bt_ui_connecting_slot = slot;
                    bt_ui_build();
                    draw_options_list(list, s_bt_ui->items, s_bt_ui->count, sel, 0, accent);
                    s_bt_sweep_run = false;     /* the user picked; don't sweep past it */
                    bt_request_connect_ex(g_bt_dev.slots[slot].mac, ESP_BT_MENU_TRY_MS);
                    bt_ui_wait_for_connect(list, hint_left, hint_right, accent, sel);
                    if (g_bt_streaming) bt_slot_mark_preferred(slot);
                    redraw = false;             /* the wait already redrew */
                }
            }
        }

        if (redraw) {
            bt_ui_build();
            if (sel >= s_bt_ui->count) sel = s_bt_ui->count - 1;
            if (sel < 0) sel = 0;
            draw_options_list(list, s_bt_ui->items, s_bt_ui->count, sel, 0, accent);
            bt_ui_hint(sel, hint_left);
            lv_label_set_text(hint_right, "B: Back");
        }

        pu = up; pd = down; pl = left; pr = right; pa = a; pb = b;
        if (!bt_ui_pump(&last_tick)) break;
    }

    /* The invariant this whole design rests on: never leave the radio powered
     * with nothing to do. A connect still in flight or a live stream both count
     * as something to do. */
    if (bt_esp_is_powered() && !g_bt_streaming && !bt_link_busy() && !s_bt_sweep_run)
        bt_link_power_down();

    free(s_bt_ui);
    s_bt_ui = NULL;
}

#endif /* ENABLE_ESP */
#endif /* BLUETOOTH_H */

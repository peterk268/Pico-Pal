/*
 * esp_link_bt.c - Bluetooth Classic A2DP source, RP2350-driven (Phase 1).
 *
 * Adapted from the ESP-IDF classic_bt/a2dp_source example (SPDX Unlicense OR
 * CC0-1.0), but the auto-connect state machine is gone: the stack comes up idle
 * and the RP2350 drives scan/connect/disconnect/forget/status over the UART
 * link (esp_link_device.c command handlers call the entry points here). SSP
 * "Just Works" pairing. The streamed audio is still a 440 Hz sine tone (Phase 2
 * swaps in real PCM over the SPI fat pipe).
 *
 * Threading:
 *   - control entry points (esp_link_bt_*) run on the UART link task;
 *   - GAP callback runs on the Bluedroid stack task;
 *   - A2DP events are marshalled onto BtAppTask via bt_app_work_dispatch.
 * Shared state (found list, current-peer name/mac) is guarded by s_lock; the
 * coarse s_bt_state is a plain volatile (single-byte, ordered enum).
 */

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "esp_log.h"
#include "esp_bt.h"
#include "esp_bt_main.h"
#include "esp_bt_device.h"
#include "esp_gap_bt_api.h"
#include "esp_a2dp_api.h"
#include "sdkconfig.h"
#if CONFIG_BT_HID_HOST_ENABLED
#include "esp_hidh_api.h"
#include "esp_random.h"
#endif

#include "esp_link_bt.h"
#include "esp_link_device.h"   /* esp_link_event_signal() - the RP2350 doorbell */
#include "bt_app_core.h"

static const char *TAG = "esp_link_bt";

#define LOCAL_DEVICE_NAME  "PicoPal"

#define BT_FOUND_MAX       8

/* ---- PCM ring for BT audio (Phase 2) --------------------------------------
 * SPSC lock-free ring: producer = the SPI slave task (pushes AUDIO chunks the
 * RP2350 streams over the fat pipe), consumer = the A2DP data callback (drains
 * at the SBC rate). 16-bit stereo, interleaved L,R. Monotonic frame counters:
 * count = w - r, free = CAP - count (uint32 wrap is fine for the difference).
 * ~278 ms deep to cover BT buffering latency + producer jitter + SD-save gaps. */
#define BT_RING_FRAMES     12288u                 /* 48 KB; ~278 ms @ 44.1 kHz  */

/* HEAP, not .bss. At 48 KB this is by far the largest single object in the
 * firmware, and as a static array it pushed the image past the ESP32's DRAM
 * segment once the WiFi stack was linked in alongside Bluetooth (both are
 * resident in one image even though a file-transfer session and BT audio can
 * never be live at the same time). Allocated by esp_link_bt_start() and freed
 * by esp_link_bt_stop(), so the RAM belongs to whichever feature is actually
 * running. Every access is guarded: a NULL ring behaves as permanently empty,
 * which degrades to silence rather than a crash. */
static int16_t *s_ring;
static volatile uint32_t s_ring_w, s_ring_r;      /* frame indices, free-running */

/* Demand-refill doorbell: when the A2DP consumer has drained the ring to at least
 * BT_REFILL_SIGNAL_FREE frames of free space, ring the RP2350 (same nINT doorbell
 * as state changes; the RP demuxes via the MISO status) so it tops the ring back
 * up. Level-triggered but rate-limited to once per BT_REFILL_MIN_GAP_FRAMES
 * actually drained, so a lagging producer keeps getting nudged (no deadlock) while
 * a keeping-up one isn't spammed. Must exceed the RP's ESP_SPI_AUDIO_REFILL_
 * TARGET_FREE so the two form a hysteresis band. */
#define BT_REFILL_SIGNAL_FREE    6144u
#define BT_REFILL_MIN_GAP_FRAMES 1024u
static uint32_t s_refill_drained;                 /* frames drained since last poke */

/* A2DP callback events are dispatched to BtAppTask through this signal. */
enum { BT_SM_A2D_EVT = 0x01 };

/* ------------------------------------------------------------ shared state */
static volatile uint8_t s_bt_state = ESP_LINK_BT_OFF;
static volatile bool    s_scan_active = false;
/* What the running inquiry lists: ESP_LINK_BT_SCAN_AUDIO or _KEYBOARD. */
static volatile uint8_t s_scan_kind = ESP_LINK_BT_SCAN_AUDIO;

/* Guards s_found[]/s_found_n and s_cur_bda/s_cur_name[]. Short critical
 * sections only (small memcpys), so a portMUX spinlock is fine. */
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;

static esp_link_bt_dev_t s_found[BT_FOUND_MAX];
static uint8_t           s_found_n;

static esp_bd_addr_t s_cur_bda;          /* connected/target peer, 0 if none  */
static char          s_cur_name[ESP_LINK_BT_NAME_MAX];
static uint8_t       s_cur_name_len;

/* ----------------------------------------------------------- forward decls */
static void bt_app_gap_cb(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t *param);
static void bt_app_a2d_cb(esp_a2d_cb_event_t event, esp_a2d_cb_param_t *param);
static int32_t bt_app_a2d_data_cb(uint8_t *data, int32_t len);
static void bt_a2d_sm(uint16_t event, void *param);

uint8_t esp_link_bt_state(void) { return s_bt_state; }

/* ------------------------------------------------------ keyboard state (1.63)
 * The HID host is a second, independent role: its own state, its own peer, and
 * a queue of 8-byte boot reports the console drains with BT_KB_POLL. Reports
 * are written on the Bluedroid BTC task (bt_hidh_cb) and read on the UART link
 * task, so the queue and the peer sit under s_lock like the found list. */
#define BT_KB_QUEUE        32u                    /* ~0.5 s of fast typing      */

static volatile uint8_t  s_kb_state   = ESP_LINK_KB_OFF;
static volatile uint32_t s_kb_passkey = ESP_LINK_KB_PASSKEY_NONE;
static volatile uint8_t  s_kb_last_err;
static esp_bd_addr_t     s_kb_bda;                /* the keyboard asked for     */
static uint8_t           s_kb_q[BT_KB_QUEUE][ESP_LINK_KB_REPORT_LEN];
static uint8_t           s_kb_q_r, s_kb_q_n;      /* ring: read index, fill     */
/* A connect that arrived while the inquiry was still winding down (1.64). A
 * page issued before DISCOVERY_STOPPED can fail outright, so the open waits
 * for that event. Taken exactly once, by whichever side sees it last. */
static bool              s_kb_open_pending;

/* Last keyboard failure for BT_KB_POLL.last_err: an HID open status, or
 * KB_ERR_AUTH | the GAP status when pairing itself failed. The FIRST failure
 * of an attempt is kept -- a failed pairing always ends in a failed open too,
 * and that second code says less. */
#define KB_ERR_AUTH        0x80u

/* State change -> doorbell, the same way bt_set_state() does it for audio. */
static inline void kb_set_state(uint8_t s)
{
    if (s == s_kb_state) return;
    s_kb_state = s;
    esp_link_event_signal();
}

#if CONFIG_BT_HID_HOST_ENABLED
static bool kb_take_open_pending(void)
{
    portENTER_CRITICAL(&s_lock);
    bool p = s_kb_open_pending;
    s_kb_open_pending = false;
    portEXIT_CRITICAL(&s_lock);
    return p;
}

/* Page s_kb_bda. The result comes back as ESP_HIDH_OPEN_EVT. */
static void kb_open_now(void)
{
    esp_bd_addr_t bda;
    portENTER_CRITICAL(&s_lock);
    memcpy(bda, s_kb_bda, sizeof(bda));
    portEXIT_CRITICAL(&s_lock);
    if (esp_bt_hid_host_connect(bda) != ESP_OK) {
        if (!s_kb_last_err) s_kb_last_err = 0xFF;
        kb_set_state(ESP_LINK_KB_IDLE);
    }
}
#endif

/* Pairing IO capability. Audio sinks are NoInputNoOutput, so pairing with them
 * is "Just Works" whatever we claim. A keyboard is KeyboardOnly: if WE claim no
 * IO too it is Just Works as well, but many keyboards insist on the passkey
 * entry a phone does -- show six digits, the user types them on the keyboard.
 * DisplayOnly gets exactly that (KEY_NOTIF_EVT below) and is still Just Works
 * against a sink, but it is only switched on for keyboard work, so the audio
 * path pairs precisely as it always has. */
static void bt_set_iocap(bool display)
{
    esp_bt_io_cap_t iocap = display ? ESP_BT_IO_CAP_OUT : ESP_BT_IO_CAP_NONE;
    esp_bt_gap_set_security_param(ESP_BT_SP_IOCAP_MODE, &iocap, sizeof(uint8_t));
}

/* Assign the coarse BT state and, on a CHANGE, ring the RP2350 doorbell (toggle
 * GPIO0 -> IOX P16 -> IOX nINT). This makes the host react to connect / stream /
 * disconnect EVENT-DRIVEN (it does one UART GET_STATUS on the edge) instead of
 * polling status on a timer. All state writes go through here. */
static inline void bt_set_state(uint8_t s)
{
    if (s == s_bt_state) return;
    s_bt_state = s;
    esp_link_event_signal();
}

/* ------------------------------------------------------------- found list */

static bool get_name_from_eir(uint8_t *eir, char *name, uint8_t *name_len)
{
    uint8_t *n = NULL;
    uint8_t nl = 0;
    if (!eir) {
        return false;
    }
    n = esp_bt_gap_resolve_eir_data(eir, ESP_BT_EIR_TYPE_CMPL_LOCAL_NAME, &nl);
    if (!n) {
        n = esp_bt_gap_resolve_eir_data(eir, ESP_BT_EIR_TYPE_SHORT_LOCAL_NAME, &nl);
    }
    if (!n) {
        return false;
    }
    if (nl > ESP_LINK_BT_NAME_MAX) {
        nl = ESP_LINK_BT_NAME_MAX;
    }
    memcpy(name, n, nl);
    *name_len = nl;
    return true;
}

static void found_add(const uint8_t *bda, int8_t rssi, const char *name, uint8_t nlen)
{
    if (nlen > ESP_LINK_BT_NAME_MAX) {
        nlen = ESP_LINK_BT_NAME_MAX;
    }
    portENTER_CRITICAL(&s_lock);
    int idx = -1;
    for (int i = 0; i < s_found_n; i++) {
        if (memcmp(s_found[i].mac, bda, 6) == 0) { idx = i; break; }
    }
    if (idx < 0 && s_found_n < BT_FOUND_MAX) {
        idx = s_found_n++;
        memset(&s_found[idx], 0, sizeof(s_found[idx]));
        memcpy(s_found[idx].mac, bda, 6);
    }
    if (idx >= 0) {
        s_found[idx].rssi = rssi;
        if (nlen) {                        /* keep the first non-empty name    */
            s_found[idx].name_len = nlen;
            memcpy(s_found[idx].name, name, nlen);
        }
    }
    portEXIT_CRITICAL(&s_lock);
}

uint8_t esp_link_bt_found_count(void)
{
    portENTER_CRITICAL(&s_lock);
    uint8_t n = s_found_n;
    portEXIT_CRITICAL(&s_lock);
    return n;
}

bool esp_link_bt_copy_found(uint8_t idx, esp_link_bt_dev_t *out)
{
    bool ok = false;
    portENTER_CRITICAL(&s_lock);
    if (idx < s_found_n) {
        *out = s_found[idx];
        ok = true;
    }
    portEXIT_CRITICAL(&s_lock);
    return ok;
}

/* ------------------------------------------------------------- discovery */

static void filter_inquiry_scan_result(esp_bt_gap_cb_param_t *param)
{
    uint32_t cod = 0;
    int8_t   rssi = 0;
    uint8_t *eir = NULL;

    for (int i = 0; i < param->disc_res.num_prop; i++) {
        esp_bt_gap_dev_prop_t *p = param->disc_res.prop + i;
        switch (p->type) {
        case ESP_BT_GAP_DEV_PROP_COD:  cod  = *(uint32_t *)(p->val); break;
        case ESP_BT_GAP_DEV_PROP_RSSI: rssi = *(int8_t *)(p->val);   break;
        case ESP_BT_GAP_DEV_PROP_EIR:  eir  = (uint8_t *)(p->val);   break;
        default: break;
        }
    }

    if (!esp_bt_gap_is_valid_cod(cod)) {
        return;
    }
    if (s_scan_kind == ESP_LINK_BT_SCAN_KEYBOARD) {
        /* Peripherals whose minor class carries the keyboard bit (keyboards and
         * keyboard+pointer combos), plus "uncategorised" peripherals -- some
         * keyboards ship with a minor class of 0. Mice (pointer bit only),
         * joysticks and remotes are left out. Minor bits 5:4 = pointer:keyboard. */
        uint32_t minor = esp_bt_gap_get_cod_minor_dev(cod);
        if (esp_bt_gap_get_cod_major_dev(cod) != ESP_BT_COD_MAJOR_DEV_PERIPHERAL ||
                !((minor & 0x10u) || (minor & 0x30u) == 0)) {
            return;
        }
    } else if (!(esp_bt_gap_get_cod_srvc(cod) & ESP_BT_COD_SRVC_RENDERING)) {
        /* Audio: only offer sinks (rendering service class). */
        return;
    }

    char name[ESP_LINK_BT_NAME_MAX];
    uint8_t nlen = 0;
    if (eir) {
        get_name_from_eir(eir, name, &nlen);
    }
    found_add(param->disc_res.bda, rssi, name, nlen);
    ESP_LOGI(TAG, "found #%u rssi=%d", esp_link_bt_found_count(), rssi);
}

static void bt_app_gap_cb(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t *param)
{
    switch (event) {
    case ESP_BT_GAP_DISC_RES_EVT:
        if (s_bt_state == ESP_LINK_BT_DISCOVERING) {
            filter_inquiry_scan_result(param);
        }
        break;
    case ESP_BT_GAP_DISC_STATE_CHANGED_EVT:
        if (param->disc_st_chg.state == ESP_BT_GAP_DISCOVERY_STOPPED &&
                s_bt_state == ESP_LINK_BT_DISCOVERING) {
            if (s_scan_active) {
                /* window ended but the RP2350 hasn't stopped us: keep scanning */
                esp_bt_gap_start_discovery(ESP_BT_INQ_MODE_GENERAL_INQUIRY, 10, 0);
            } else {
                bt_set_state(ESP_LINK_BT_READY);
            }
        }
#if CONFIG_BT_HID_HOST_ENABLED
        if (param->disc_st_chg.state == ESP_BT_GAP_DISCOVERY_STOPPED &&
                kb_take_open_pending()) {
            kb_open_now();                           /* deferred by kb_connect */
        }
#endif
        break;
    case ESP_BT_GAP_AUTH_CMPL_EVT:
        if (s_kb_passkey != ESP_LINK_KB_PASSKEY_NONE) {
            s_kb_passkey = ESP_LINK_KB_PASSKEY_NONE;   /* typed (or given up on) */
            esp_link_event_signal();
        }
        if (param->auth_cmpl.stat == ESP_BT_STATUS_SUCCESS) {
            ESP_LOGI(TAG, "auth success: %s", param->auth_cmpl.device_name);
            /* Learn the peer name here too (covers reconnect-by-mac with no scan). */
            uint8_t nl = (uint8_t)strnlen((char *)param->auth_cmpl.device_name,
                                          ESP_LINK_BT_NAME_MAX);
            portENTER_CRITICAL(&s_lock);
            if (nl && s_cur_name_len == 0) {
                s_cur_name_len = nl;
                memcpy(s_cur_name, param->auth_cmpl.device_name, nl);
            }
            portEXIT_CRITICAL(&s_lock);
        } else {
            ESP_LOGE(TAG, "auth failed, status: %d", param->auth_cmpl.stat);
            if (s_kb_state == ESP_LINK_KB_CONNECTING && !s_kb_last_err) {
                s_kb_last_err = (uint8_t)(KB_ERR_AUTH | (param->auth_cmpl.stat & 0x7Fu));
                esp_link_event_signal();
            }
        }
        break;
    case ESP_BT_GAP_PIN_REQ_EVT: {
        /* Legacy pairing fallback (pre-2.1 devices). */
        if (s_kb_state == ESP_LINK_KB_CONNECTING && !param->pin_req.min_16_digit) {
            /* A pre-2.1 KEYBOARD: the user types the PIN on it, then Enter --
             * so it has to be one they can see. Answering a fixed PIN here
             * (as for headphones) left the keyboard waiting for keys nobody
             * was shown, and the console sat on "Connecting...". Random six
             * digits, answered now (the controller holds them while the
             * keyboard collects its half); the console shows them exactly as
             * an SSP passkey. */
            uint32_t pin = esp_random() % 1000000u;
            esp_bt_pin_code_t pin_code;
            uint32_t v = pin;
            for (int i = 5; i >= 0; i--) {
                pin_code[i] = (uint8_t)('0' + v % 10u);
                v /= 10u;
            }
            esp_bt_gap_pin_reply(param->pin_req.bda, true, 6, pin_code);
            s_kb_passkey = pin;
            esp_link_event_signal();
            ESP_LOGI(TAG, "keyboard legacy PIN shown");
        } else if (param->pin_req.min_16_digit) {
            esp_bt_pin_code_t pin_code = {0};
            esp_bt_gap_pin_reply(param->pin_req.bda, true, 16, pin_code);
        } else {
            esp_bt_pin_code_t pin_code = { '1', '2', '3', '4' };
            esp_bt_gap_pin_reply(param->pin_req.bda, true, 4, pin_code);
        }
        break;
    }
    /* SSP "Just Works" (NoIO): auto-accept. Always compiled in on this IDF. */
    case ESP_BT_GAP_CFM_REQ_EVT:
        esp_bt_gap_ssp_confirm_reply(param->cfm_req.bda, true);
        break;
    /* SSP passkey entry (a keyboard, with our IO cap at DisplayOnly): the
     * keyboard wants these six digits typed on it, then Enter. The console
     * shows them; pairing completes (AUTH_CMPL) without any reply from us. */
    case ESP_BT_GAP_KEY_NOTIF_EVT:
        s_kb_passkey = param->key_notif.passkey;
        esp_link_event_signal();
        break;
    /* We have no keypad to type a passkey on: refuse rather than stall. */
    case ESP_BT_GAP_KEY_REQ_EVT:
        esp_bt_gap_ssp_passkey_reply(param->key_req.bda, false, 0);
        break;
    case ESP_BT_GAP_MODE_CHG_EVT:
    default:
        break;
    }
}

/* ------------------------------------------------------------ A2DP source */

static void bt_app_a2d_cb(esp_a2d_cb_event_t event, esp_a2d_cb_param_t *param)
{
    bt_app_work_dispatch(bt_a2d_sm, event, param, sizeof(esp_a2d_cb_param_t), NULL);
}

/* Producer: push nframes of 16-bit stereo PCM into the ring (called from the SPI
 * slave task as AUDIO chunks arrive). Drops the tail if the ring is full. */
void esp_link_bt_audio_push(const int16_t *pcm, uint16_t nframes)
{
    if (!s_ring) return;
    uint32_t w = s_ring_w;
    uint32_t freef = BT_RING_FRAMES - (w - s_ring_r);
    if (nframes > freef) {
        nframes = (uint16_t)freef;          /* overflow -> drop */
    }
    for (uint16_t i = 0; i < nframes; i++) {
        uint32_t idx = (w % BT_RING_FRAMES) * 2;
        s_ring[idx]     = pcm[i * 2];
        s_ring[idx + 1] = pcm[i * 2 + 1];
        w++;
    }
    __atomic_thread_fence(__ATOMIC_RELEASE); /* data lands before w is published */
    s_ring_w = w;
}

/* Discard everything currently queued, so a new streaming session never opens
 * with audio from the previous one.
 *
 * The ring is free-running and survives a disconnect: a sink that vanishes
 * mid-stream (headphones back in their case) leaves up to a full ring -- ~278 ms
 * -- undrained, and the media task plays exactly that on the NEXT connect,
 * before any fresh audio can arrive. Heard as a frame of the old track.
 *
 * Advances the CONSUMER index to the producer's rather than zeroing both: the
 * producer (SPI slave task) may still be pushing when the RP2350 has yet to
 * notice the drop, and `r` only ever moves forward toward `w`, so the SPSC
 * invariant holds no matter how the two interleave. Zeroing both would race. */
static void bt_ring_flush(void)
{
    s_ring_r = s_ring_w;
    s_refill_drained = 0;
}

/* Ring free space in frames (for the MISO flow-control status). */
uint16_t esp_link_bt_audio_free(void)
{
    if (!s_ring) return 0;   /* no ring == no room; the RP2350 stops pushing */
    uint32_t f = BT_RING_FRAMES - (s_ring_w - s_ring_r);
    return f > 0xFFFFu ? 0xFFFFu : (uint16_t)f;
}

/* Consumer: A2DP source pulls `len` bytes of 16-bit stereo PCM. Drain the ring;
 * pad silence on underflow so the encoder never starves. */
static int32_t bt_app_a2d_data_cb(uint8_t *data, int32_t len)
{
    if (data == NULL || len < 0) {
        return 0;
    }
    int need = len / 4;
    int16_t *out = (int16_t *)data;
    if (!s_ring) {                           /* ring released -> encode silence */
        memset(data, 0, (size_t)need * 4);
        return need * 4;
    }
    uint32_t w = s_ring_w;                   /* snapshot producer index once     */
    __atomic_thread_fence(__ATOMIC_ACQUIRE); /* ...before reading the ring data  */
    uint32_t r = s_ring_r;
    uint32_t r0 = r;
    for (int i = 0; i < need; i++) {
        if (w != r) {                        /* data available */
            uint32_t idx = (r % BT_RING_FRAMES) * 2;
            *out++ = s_ring[idx];
            *out++ = s_ring[idx + 1];
            r++;
        } else {                            /* underflow -> silence */
            *out++ = 0;
            *out++ = 0;
        }
    }
    s_ring_r = r;

    /* Demand-refill doorbell (see BT_REFILL_* above). */
    s_refill_drained += (r - r0);
    uint32_t freef = BT_RING_FRAMES - (w - r);
    if (freef >= BT_REFILL_SIGNAL_FREE && s_refill_drained >= BT_REFILL_MIN_GAP_FRAMES) {
        s_refill_drained = 0;
        esp_link_event_signal();
    }
    return need * 4;
}

/* A2DP event state machine (runs on BtAppTask). Media start is event-driven:
 * CONNECTED -> CHECK_SRC_RDY -> START -> STREAMING. */
static void bt_a2d_sm(uint16_t event, void *param)
{
    esp_a2d_cb_param_t *a2d = (esp_a2d_cb_param_t *)param;

    switch (event) {
    case ESP_A2D_CONNECTION_STATE_EVT:
        if (a2d->conn_stat.state == ESP_A2D_CONNECTION_STATE_CONNECTED) {
            ESP_LOGI(TAG, "a2dp connected");
            bt_set_state(ESP_LINK_BT_CONNECTED);
            esp_a2d_media_ctrl(ESP_A2D_MEDIA_CTRL_CHECK_SRC_RDY);
        } else if (a2d->conn_stat.state == ESP_A2D_CONNECTION_STATE_DISCONNECTED) {
            ESP_LOGI(TAG, "a2dp disconnected");
            bt_ring_flush();          /* don't carry this session's tail into the next */
            bt_set_state(ESP_LINK_BT_READY);
            portENTER_CRITICAL(&s_lock);
            memset(s_cur_bda, 0, sizeof(s_cur_bda));
            s_cur_name_len = 0;
            portEXIT_CRITICAL(&s_lock);
        }
        break;
    case ESP_A2D_MEDIA_CTRL_ACK_EVT:
        if (a2d->media_ctrl_stat.status == ESP_A2D_MEDIA_CTRL_ACK_SUCCESS) {
            if (a2d->media_ctrl_stat.cmd == ESP_A2D_MEDIA_CTRL_CHECK_SRC_RDY) {
                esp_a2d_media_ctrl(ESP_A2D_MEDIA_CTRL_START);
            } else if (a2d->media_ctrl_stat.cmd == ESP_A2D_MEDIA_CTRL_START) {
                ESP_LOGI(TAG, "a2dp streaming");
                // Belt and braces: the disconnect flush above is the real fix, but
                // a link that dropped without one (out of range, ESP power cut
                // mid-stream) never ran it. Safe here -- the RP2350 only starts
                // pushing once it sees STREAMING, which this line is about to set.
                bt_ring_flush();
                bt_set_state(ESP_LINK_BT_STREAMING);
            }
        }
        break;
    default:
        break;
    }
}

/* --------------------------------------------------------- control API */

void esp_link_bt_inquiry(bool start, uint8_t kind)
{
    if (s_bt_state == ESP_LINK_BT_OFF) {
        return;
    }
    if (start) {
        portENTER_CRITICAL(&s_lock);
        s_found_n = 0;
        portEXIT_CRITICAL(&s_lock);
        s_scan_kind = (kind == ESP_LINK_BT_SCAN_KEYBOARD) ? ESP_LINK_BT_SCAN_KEYBOARD
                                                          : ESP_LINK_BT_SCAN_AUDIO;
        s_scan_active = true;
        if (s_bt_state == ESP_LINK_BT_READY) {
            bt_set_state(ESP_LINK_BT_DISCOVERING);
            esp_bt_gap_start_discovery(ESP_BT_INQ_MODE_GENERAL_INQUIRY, 10, 0);
        }
    } else {
        s_scan_active = false;
        esp_bt_gap_cancel_discovery();
    }
}

bool esp_link_bt_connect(const uint8_t mac[6])
{
    if (s_bt_state == ESP_LINK_BT_OFF) {
        return false;
    }
    s_scan_active = false;
    esp_bt_gap_cancel_discovery();

    portENTER_CRITICAL(&s_lock);
    memcpy(s_cur_bda, mac, 6);
    s_cur_name_len = 0;
    for (int i = 0; i < s_found_n; i++) {          /* pull name from the scan  */
        if (memcmp(s_found[i].mac, mac, 6) == 0) {
            s_cur_name_len = s_found[i].name_len;
            memcpy(s_cur_name, s_found[i].name, s_cur_name_len);
            break;
        }
    }
    portEXIT_CRITICAL(&s_lock);

    bt_set_iocap(false);         /* a keyboard session may have left DisplayOnly */
    bt_set_state(ESP_LINK_BT_CONNECTING);
    return esp_a2d_source_connect((uint8_t *)mac) == ESP_OK;
}

void esp_link_bt_disconnect(void)
{
    if (s_bt_state >= ESP_LINK_BT_CONNECTING) {
        esp_a2d_source_disconnect(s_cur_bda);
    }
}

bool esp_link_bt_forget(const uint8_t mac[6])
{
    /* Same gate as connect: the stack may still be coming up (see
     * esp_link_bt_start_async), and OFF is the one state guaranteed to mean
     * "no Bluedroid call is safe yet". */
    if (s_bt_state == ESP_LINK_BT_OFF) {
        return false;
    }
    return esp_bt_gap_remove_bond_device((uint8_t *)mac) == ESP_OK;
}

void esp_link_bt_copy_status(esp_link_bt_status_t *out)
{
    memset(out, 0, sizeof(*out));
    out->state = s_bt_state;
    portENTER_CRITICAL(&s_lock);
    memcpy(out->mac, s_cur_bda, 6);
    out->name_len = s_cur_name_len;
    if (s_cur_name_len) {
        memcpy(out->name, s_cur_name, s_cur_name_len);
    }
    portEXIT_CRITICAL(&s_lock);
}

/* ------------------------------------------------------ keyboard (1.63) */

#if CONFIG_BT_HID_HOST_ENABLED
/* Queue one 8-byte boot report; the oldest is dropped when full (a stuck key
 * comes right in the next report, so losing the oldest is the cheap side). */
static void kb_queue_push(const uint8_t *rpt)
{
    portENTER_CRITICAL(&s_lock);
    if (s_kb_q_n == BT_KB_QUEUE) {
        s_kb_q_r = (uint8_t)((s_kb_q_r + 1u) % BT_KB_QUEUE);
        s_kb_q_n--;
    }
    memcpy(s_kb_q[(s_kb_q_r + s_kb_q_n) % BT_KB_QUEUE], rpt, ESP_LINK_KB_REPORT_LEN);
    s_kb_q_n++;
    portEXIT_CRITICAL(&s_lock);
}

static void kb_queue_clear(void)
{
    portENTER_CRITICAL(&s_lock);
    s_kb_q_r = 0;
    s_kb_q_n = 0;
    portEXIT_CRITICAL(&s_lock);
}

/* Runs on the BTC task. */
static void bt_hidh_cb(esp_hidh_cb_event_t event, esp_hidh_cb_param_t *param)
{
    switch (event) {
    case ESP_HIDH_INIT_EVT:
        if (param->init.status == ESP_HIDH_OK) {
            s_kb_state = ESP_LINK_KB_IDLE;     /* no doorbell: nobody is waiting */
        }
        ESP_LOGI(TAG, "hid host init: %d", param->init.status);
        break;
    case ESP_HIDH_OPEN_EVT:
        if (param->open.status == ESP_HIDH_OK &&
                param->open.conn_status == ESP_HIDH_CONN_STATE_CONNECTED) {
            /* Covers both directions: our connect, and a bonded keyboard that
             * paged US when a key was pressed (is_orig false). */
            portENTER_CRITICAL(&s_lock);
            memcpy(s_kb_bda, param->open.bd_addr, sizeof(esp_bd_addr_t));
            portEXIT_CRITICAL(&s_lock);
            kb_queue_clear();
            s_kb_passkey = ESP_LINK_KB_PASSKEY_NONE;
            /* Boot protocol: 8-byte reports, no report descriptor to parse --
             * the console's one parser serves USB and Bluetooth alike. A
             * keyboard that refuses keeps report mode; DATA_IND copes with the
             * common [id=1][8 bytes] layout of that too. */
            esp_bt_hid_host_set_protocol(param->open.bd_addr, ESP_HIDH_BOOT_MODE);
            ESP_LOGI(TAG, "keyboard connected (orig=%d)", param->open.is_orig);
            kb_set_state(ESP_LINK_KB_CONNECTED);
        } else if (param->open.conn_status != ESP_HIDH_CONN_STATE_CONNECTING) {
            if (!s_kb_last_err) {
                s_kb_last_err = param->open.status ? (uint8_t)param->open.status : 0xFEu;
            }
            ESP_LOGW(TAG, "keyboard open failed: %d", param->open.status);
            kb_set_state(ESP_LINK_KB_IDLE);
        }
        break;
    case ESP_HIDH_CLOSE_EVT:
        ESP_LOGI(TAG, "keyboard closed, reason %u", param->close.reason);
        kb_queue_clear();
        kb_set_state(ESP_LINK_KB_IDLE);
        break;
    case ESP_HIDH_DATA_IND_EVT: {
        const uint8_t *d = param->data_ind.data;
        uint16_t len = param->data_ind.len;
        if (!d) break;
        /* Boot protocol over Bluetooth carries the report ID first (1 =
         * keyboard, 2 = mouse); report mode on most keyboards is the same
         * layout. A bare 8-byte report is taken as it is. Anything else
         * (consumer keys, a mouse) is not typing. */
        if (len >= ESP_LINK_KB_REPORT_LEN + 1 && d[0] == 1) {
            kb_queue_push(d + 1);
        } else if (len == ESP_LINK_KB_REPORT_LEN) {
            kb_queue_push(d);
        } else {
            break;
        }
        esp_link_event_signal();               /* the console drains on the edge */
        break;
    }
    default:
        break;
    }
}
#endif /* CONFIG_BT_HID_HOST_ENABLED */

bool esp_link_bt_kb_connect(const uint8_t mac[6])
{
#if CONFIG_BT_HID_HOST_ENABLED
    if (s_bt_state == ESP_LINK_BT_OFF || s_kb_state == ESP_LINK_KB_OFF) {
        return false;
    }
    if (s_kb_state == ESP_LINK_KB_CONNECTED && memcmp(s_kb_bda, mac, 6) == 0) {
        return true;                           /* already there */
    }
    s_scan_active = false;
    esp_bt_gap_cancel_discovery();

    /* DisplayOnly for the passkey (see bt_set_iocap), and CONNECTABLE: most
     * keyboards sleep within seconds and do not answer a page, but a bonded
     * one pages US back as soon as a key is pressed -- which only works while
     * we listen. Both are put back by esp_link_bt_kb_disconnect(). */
    bt_set_iocap(true);
    esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE, ESP_BT_NON_DISCOVERABLE);

    portENTER_CRITICAL(&s_lock);
    memcpy(s_kb_bda, mac, 6);
    portEXIT_CRITICAL(&s_lock);
    s_kb_passkey  = ESP_LINK_KB_PASSKEY_NONE;
    s_kb_last_err = 0;
    kb_set_state(ESP_LINK_KB_CONNECTING);
    /* Picked off the scan list, the inquiry is usually still stopping (the
     * cancel above is asynchronous): open on DISCOVERY_STOPPED instead. The
     * flag goes up FIRST, so a STOPPED landing in between still finds it. */
    portENTER_CRITICAL(&s_lock);
    s_kb_open_pending = true;
    portEXIT_CRITICAL(&s_lock);
    if (s_bt_state != ESP_LINK_BT_DISCOVERING && kb_take_open_pending()) {
        kb_open_now();
    }
    return s_kb_state != ESP_LINK_KB_IDLE;
#else
    (void)mac;
    return false;
#endif
}

void esp_link_bt_kb_disconnect(void)
{
#if CONFIG_BT_HID_HOST_ENABLED
    if (s_kb_state == ESP_LINK_KB_OFF) {
        return;
    }
    bool never_paged = kb_take_open_pending();
    if (s_kb_state != ESP_LINK_KB_IDLE && !never_paged) {
        esp_bt_hid_host_disconnect(s_kb_bda);
    }
    esp_bt_gap_set_scan_mode(ESP_BT_NON_CONNECTABLE, ESP_BT_NON_DISCOVERABLE);
    bt_set_iocap(false);
    s_kb_passkey = ESP_LINK_KB_PASSKEY_NONE;
    kb_queue_clear();
    kb_set_state(ESP_LINK_KB_IDLE);
#endif
}

/* Header + up to ESP_LINK_KB_POLL_MAX queued reports into `out`. Returns the
 * byte count to send. */
size_t esp_link_bt_kb_poll(uint8_t *out, size_t cap)
{
    esp_link_bt_kb_poll_t h;
    memset(&h, 0, sizeof(h));
    h.state    = s_kb_state;
    h.passkey  = s_kb_passkey;
    h.last_err = s_kb_last_err;
    size_t room = (cap - sizeof(h)) / ESP_LINK_KB_REPORT_LEN;
    if (room > ESP_LINK_KB_POLL_MAX) room = ESP_LINK_KB_POLL_MAX;

    portENTER_CRITICAL(&s_lock);
    while (h.count < room && s_kb_q_n) {
        memcpy(out + sizeof(h) + (size_t)h.count * ESP_LINK_KB_REPORT_LEN,
               s_kb_q[s_kb_q_r], ESP_LINK_KB_REPORT_LEN);
        s_kb_q_r = (uint8_t)((s_kb_q_r + 1u) % BT_KB_QUEUE);
        s_kb_q_n--;
        h.count++;
    }
    h.more = s_kb_q_n ? 1 : 0;
    portEXIT_CRITICAL(&s_lock);

    memcpy(out, &h, sizeof(h));
    return sizeof(h) + (size_t)h.count * ESP_LINK_KB_REPORT_LEN;
}

/* ---------------------------------------------------------- bring-up */

/* Start and stop are serialised. Since fw 1.43 the start normally runs on its
 * own task (esp_link_bt_start_async) while the link is already answering, so an
 * XFER_WIFI_START -- which stops Bluetooth to make room for the AP -- can arrive
 * in the middle of it; tearing down a stack that is half-way up is how you get
 * a crash nobody can see. A BINARY semaphore rather than a mutex because the
 * async start takes it on the caller's task and gives it back on its own, which
 * a mutex's owner tracking does not allow. Given = free. */
static SemaphoreHandle_t s_bt_lock;

static void bt_lock(void)
{
    /* Only lazily created when the async start never ran (an image built with
     * ESP_LINK_BT_ENABLE=0), and then every caller is the link task -- so the
     * creation cannot race. No semaphore at all (no heap) degrades to the
     * unserialised behaviour this replaced, rather than to a crash. */
    if (!s_bt_lock) {
        s_bt_lock = xSemaphoreCreateBinary();
        if (!s_bt_lock) {
            return;
        }
        xSemaphoreGive(s_bt_lock);
    }
    xSemaphoreTake(s_bt_lock, portMAX_DELAY);
}

static void bt_unlock(void)
{
    if (s_bt_lock) {
        xSemaphoreGive(s_bt_lock);
    }
}

static void bt_start_locked(void)
{
    /* Idempotent. A second start on a live stack used to fail at
     * esp_bt_controller_init() and mark it OFF -- while it was still up. */
    if (s_bt_state != ESP_LINK_BT_OFF) {
        return;
    }

    if (!s_ring) {
        s_ring = malloc(sizeof(int16_t) * BT_RING_FRAMES * 2);
        if (!s_ring) {
            ESP_LOGE(TAG, "no heap for the %u KB audio ring",
                     (unsigned)(sizeof(int16_t) * BT_RING_FRAMES * 2 / 1024));
            s_bt_state = ESP_LINK_BT_OFF;
            return;
        }
        s_ring_w = 0;
        s_ring_r = 0;
    }

    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        ret = nvs_flash_init();
    }
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "nvs_flash_init failed: %s", esp_err_to_name(ret));
        s_bt_state = ESP_LINK_BT_OFF;
        return;
    }

    esp_bt_controller_mem_release(ESP_BT_MODE_BLE);

    esp_bt_controller_config_t bt_cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    if (esp_bt_controller_init(&bt_cfg) != ESP_OK ||
        esp_bt_controller_enable(ESP_BT_MODE_CLASSIC_BT) != ESP_OK) {
        ESP_LOGE(TAG, "controller bring-up failed");
        s_bt_state = ESP_LINK_BT_OFF;
        return;
    }

    esp_bluedroid_config_t bd_cfg = BT_BLUEDROID_INIT_CONFIG_DEFAULT();
    if (esp_bluedroid_init_with_cfg(&bd_cfg) != ESP_OK ||
        esp_bluedroid_enable() != ESP_OK) {
        ESP_LOGE(TAG, "bluedroid bring-up failed");
        s_bt_state = ESP_LINK_BT_OFF;
        return;
    }

    /* SSP "Just Works" (NoInputNoOutput) — modern BT audio expects this. */
    esp_bt_sp_param_t sp_param = ESP_BT_SP_IOCAP_MODE;
    esp_bt_io_cap_t iocap = ESP_BT_IO_CAP_NONE;
    esp_bt_gap_set_security_param(sp_param, &iocap, sizeof(uint8_t));

    /* Variable-PIN legacy pairing, fallback for pre-2.1 devices. */
    esp_bt_pin_type_t pin_type = ESP_BT_PIN_TYPE_VARIABLE;
    esp_bt_pin_code_t pin_code;
    esp_bt_gap_set_pin(pin_type, 0, pin_code);

    esp_bt_gap_set_device_name(LOCAL_DEVICE_NAME);
    esp_bt_gap_register_callback(bt_app_gap_cb);

    esp_a2d_source_init();
    esp_a2d_register_callback(&bt_app_a2d_cb);
    esp_a2d_source_register_data_callback(bt_app_a2d_data_cb);

#if CONFIG_BT_HID_HOST_ENABLED
    /* The keyboard role. Idle until BT_KB_CONNECT: nothing is paged and we
     * stay non-connectable until then. INIT_EVT moves s_kb_state to IDLE. */
    esp_bt_hid_host_register_callback(bt_hidh_cb);
    if (esp_bt_hid_host_init() != ESP_OK) {
        ESP_LOGE(TAG, "hid host init failed");
    }
#endif

    /* We are the source: not connectable/discoverable ourselves. */
    esp_bt_gap_set_scan_mode(ESP_BT_NON_CONNECTABLE, ESP_BT_NON_DISCOVERABLE);

    bt_app_task_start_up();

    /* Only now, and deliberately without bt_set_state()'s doorbell. Every
     * handler reads OFF as "no Bluedroid call yet" and the console waits for
     * this transition itself (bt_esp_wait_stack) -- and a doorbell here could
     * drive GPIO0 before the console has handed P16 over as the event line. */
    s_bt_state = ESP_LINK_BT_READY;
    ESP_LOGI(TAG, "A2DP source ready (idle), name '%s'", LOCAL_DEVICE_NAME);
}

void esp_link_bt_start(void)
{
    bt_lock();
    bt_start_locked();
    bt_unlock();
}

static void bt_start_task(void *arg)
{
    (void)arg;
    bt_start_locked();          /* the lock was taken for us by start_async */
    bt_unlock();
    vTaskDelete(NULL);
}

/* Bring Bluetooth up WITHOUT holding up the link.
 *
 * The start is ~0.8 s of controller, RF calibration and Bluedroid, and it used
 * to run in app_main ahead of esp_link_device_run() -- so the UART did not
 * answer until it finished, and every cold wake paid it (~1.3 s of the console
 * waiting), including the ones that only wanted the cartridge port and never
 * touch Bluetooth at all. Now the link answers as soon as the app is up and
 * the stack comes up behind it.
 *
 * Same core and same priority the start always ran at -- the caller's, i.e.
 * app_main's -- so it time-slices with the link task exactly as before rather
 * than jumping ahead of it. The lock is taken HERE, before the task exists, so
 * a stop that arrives before the task has even been scheduled still waits for
 * the start instead of beating it. */
void esp_link_bt_start_async(void)
{
    /* Created EMPTY, i.e. already held -- on the start task's behalf. */
    s_bt_lock = xSemaphoreCreateBinary();
    if (!s_bt_lock ||
        xTaskCreatePinnedToCore(bt_start_task, "bt_start", 4096, NULL,
                                uxTaskPriorityGet(NULL), NULL,
                                xPortGetCoreID()) != pdPASS) {
        /* No task: start in line, the pre-1.43 way. Still app_main, still
         * ahead of the link loop, so there is nothing to race. */
        bt_start_locked();
        bt_unlock();
    }
}

/* Shut the whole Bluetooth stack down and give its memory back.
 *
 * Exists for the WiFi file-transfer session: the ESP32 cannot afford the
 * Bluetooth host, the Bluetooth controller and a WiFi SoftAP at once, and it
 * does not have to -- a transfer session has no audio (the RP2350 has handed
 * the SD card away, so there is nothing to play). The RP2350 calls this before
 * raising the AP and calls esp_link_bt_start() again after the session, so
 * Bluetooth is back exactly as it was without a reboot.
 *
 * Teardown order is the documented reverse of bring-up. Each step is allowed to
 * fail: a stack that was never up, or is already half down, must still end with
 * the ring freed and the state OFF.
 *
 * Takes the start/stop lock, so a stop that lands while the background start is
 * still running waits for it to finish and then takes the whole stack down,
 * rather than racing it. */
void esp_link_bt_stop(void)
{
    bt_lock();
#if CONFIG_BT_HID_HOST_ENABLED
    if (s_kb_state != ESP_LINK_KB_OFF) {
        esp_bt_hid_host_deinit();
    }
    s_kb_state   = ESP_LINK_KB_OFF;
    s_kb_passkey = ESP_LINK_KB_PASSKEY_NONE;
    kb_queue_clear();
#endif
    esp_a2d_source_deinit();
    esp_bluedroid_disable();
    esp_bluedroid_deinit();
    esp_bt_controller_disable();
    esp_bt_controller_deinit();
    bt_app_task_shut_down();

    if (s_ring) {
        free(s_ring);
        s_ring = NULL;
    }
    s_ring_w = 0;
    s_ring_r = 0;
    s_bt_state = ESP_LINK_BT_OFF;
    ESP_LOGI(TAG, "Bluetooth stopped, RAM released");
    bt_unlock();
}

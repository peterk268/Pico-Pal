/*
 * esp_link_bt.c - Bluetooth Classic A2DP source (Phase 0 feasibility gate).
 *
 * Adapted from the ESP-IDF classic_bt/a2dp_source example (SPDX Unlicense OR
 * CC0-1.0). Differences from the example:
 *   - no fixed target NAME: connect to the FIRST device that advertises the
 *     "rendering" service class (put headphones/speaker in pairing mode);
 *   - AVRCP dropped (not needed to stream; saves a little RAM/code);
 *   - the data source is a generated 440 Hz sine tone (clean "it works" signal),
 *     not random noise, and it streams continuously (no demo auto-suspend);
 *   - a coarse state is published for the RP2350's GET_HEAP status readout.
 *
 * See esp_link_bt.h. Real PCM-over-SPI + UART pair/connect control come later.
 */

#include <stdint.h>
#include <string.h>
#include <math.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/timers.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "esp_log.h"
#include "esp_bt.h"
#include "esp_bt_main.h"
#include "esp_bt_device.h"
#include "esp_gap_bt_api.h"
#include "esp_a2dp_api.h"

#include "esp_link_bt.h"
#include "bt_app_core.h"

static const char *TAG = "esp_link_bt";

#define LOCAL_DEVICE_NAME  "PicoPal"

/* generated tone */
#define TONE_HZ            440.0f
#define TONE_SR            44100.0f
#define TONE_AMPL          8000     /* ~ -12 dBFS, comfortable */

enum {
    BT_APP_STACK_UP_EVT   = 0x0000,
    BT_APP_HEART_BEAT_EVT = 0xff00,
};

/* A2DP global states (mirror the example) */
enum {
    APP_AV_STATE_IDLE,
    APP_AV_STATE_DISCOVERING,
    APP_AV_STATE_DISCOVERED,
    APP_AV_STATE_UNCONNECTED,
    APP_AV_STATE_CONNECTING,
    APP_AV_STATE_CONNECTED,
    APP_AV_STATE_DISCONNECTING,
};

/* sub states of APP_AV_STATE_CONNECTED */
enum {
    APP_AV_MEDIA_STATE_IDLE,
    APP_AV_MEDIA_STATE_STARTING,
    APP_AV_MEDIA_STATE_STARTED,
    APP_AV_MEDIA_STATE_STOPPING,
};

static esp_bd_addr_t s_peer_bda = {0};
static uint8_t  s_peer_bdname[ESP_BT_GAP_MAX_BDNAME_LEN + 1];
static int      s_a2d_state = APP_AV_STATE_IDLE;
static int      s_media_state = APP_AV_MEDIA_STATE_IDLE;
static int      s_connecting_intv = 0;
static uint32_t s_pkt_cnt = 0;
static TimerHandle_t s_tmr;
static volatile uint8_t s_bt_state = ESP_LINK_BT_OFF;

/* ----------------------------------------------------------- forward decls */
static void bt_av_hdl_stack_evt(uint16_t event, void *p_param);
static void bt_app_gap_cb(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t *param);
static void bt_app_a2d_cb(esp_a2d_cb_event_t event, esp_a2d_cb_param_t *param);
static int32_t bt_app_a2d_data_cb(uint8_t *data, int32_t len);
static void bt_app_a2d_heart_beat(TimerHandle_t arg);
static void bt_app_av_sm_hdlr(uint16_t event, void *param);
static void bt_app_av_state_unconnected_hdlr(uint16_t event, void *param);
static void bt_app_av_state_connecting_hdlr(uint16_t event, void *param);
static void bt_app_av_state_connected_hdlr(uint16_t event, void *param);
static void bt_app_av_state_disconnecting_hdlr(uint16_t event, void *param);

uint8_t esp_link_bt_state(void) { return s_bt_state; }

/* ------------------------------------------------------------- discovery */

static bool get_name_from_eir(uint8_t *eir, uint8_t *bdname, uint8_t *bdname_len)
{
    uint8_t *rmt_bdname = NULL;
    uint8_t rmt_bdname_len = 0;

    if (!eir) {
        return false;
    }
    rmt_bdname = esp_bt_gap_resolve_eir_data(eir, ESP_BT_EIR_TYPE_CMPL_LOCAL_NAME, &rmt_bdname_len);
    if (!rmt_bdname) {
        rmt_bdname = esp_bt_gap_resolve_eir_data(eir, ESP_BT_EIR_TYPE_SHORT_LOCAL_NAME, &rmt_bdname_len);
    }
    if (rmt_bdname) {
        if (rmt_bdname_len > ESP_BT_GAP_MAX_BDNAME_LEN) {
            rmt_bdname_len = ESP_BT_GAP_MAX_BDNAME_LEN;
        }
        if (bdname) {
            memcpy(bdname, rmt_bdname, rmt_bdname_len);
            bdname[rmt_bdname_len] = '\0';
        }
        if (bdname_len) {
            *bdname_len = rmt_bdname_len;
        }
        return true;
    }
    return false;
}

static void filter_inquiry_scan_result(esp_bt_gap_cb_param_t *param)
{
    uint32_t cod = 0;
    uint8_t *eir = NULL;
    esp_bt_gap_dev_prop_t *p;

    for (int i = 0; i < param->disc_res.num_prop; i++) {
        p = param->disc_res.prop + i;
        switch (p->type) {
        case ESP_BT_GAP_DEV_PROP_COD:
            cod = *(uint32_t *)(p->val);
            break;
        case ESP_BT_GAP_DEV_PROP_EIR:
            eir = (uint8_t *)(p->val);
            break;
        default:
            break;
        }
    }

    /* Phase 0: accept the FIRST device whose MAJOR service class is "rendering"
     * (headphones/speakers). No name filter — whatever is in pairing mode. */
    if (!esp_bt_gap_is_valid_cod(cod) ||
            !(esp_bt_gap_get_cod_srvc(cod) & ESP_BT_COD_SRVC_RENDERING)) {
        return;
    }

    s_peer_bdname[0] = '\0';
    if (eir) {
        get_name_from_eir(eir, s_peer_bdname, NULL);
    }
    ESP_LOGI(TAG, "Found a rendering device '%s' [%02x:%02x:%02x:%02x:%02x:%02x], connecting",
             s_peer_bdname, param->disc_res.bda[0], param->disc_res.bda[1],
             param->disc_res.bda[2], param->disc_res.bda[3],
             param->disc_res.bda[4], param->disc_res.bda[5]);
    s_a2d_state = APP_AV_STATE_DISCOVERED;
    memcpy(s_peer_bda, param->disc_res.bda, ESP_BD_ADDR_LEN);
    esp_bt_gap_cancel_discovery();
}

static void bt_app_gap_cb(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t *param)
{
    switch (event) {
    case ESP_BT_GAP_DISC_RES_EVT:
        if (s_a2d_state == APP_AV_STATE_DISCOVERING) {
            filter_inquiry_scan_result(param);
        }
        break;
    case ESP_BT_GAP_DISC_STATE_CHANGED_EVT:
        if (param->disc_st_chg.state == ESP_BT_GAP_DISCOVERY_STOPPED) {
            if (s_a2d_state == APP_AV_STATE_DISCOVERED) {
                s_a2d_state = APP_AV_STATE_CONNECTING;
                s_bt_state = ESP_LINK_BT_CONNECTING;
                ESP_LOGI(TAG, "a2dp connecting to '%s'", s_peer_bdname);
                esp_a2d_source_connect(s_peer_bda);
            } else {
                ESP_LOGI(TAG, "no rendering device yet, re-scanning...");
                esp_bt_gap_start_discovery(ESP_BT_INQ_MODE_GENERAL_INQUIRY, 10, 0);
            }
        }
        break;
    case ESP_BT_GAP_AUTH_CMPL_EVT:
        if (param->auth_cmpl.stat == ESP_BT_STATUS_SUCCESS) {
            ESP_LOGI(TAG, "auth success: %s", param->auth_cmpl.device_name);
        } else {
            ESP_LOGE(TAG, "auth failed, status: %d", param->auth_cmpl.stat);
        }
        break;
    case ESP_BT_GAP_PIN_REQ_EVT: {
        /* Legacy pairing fallback (old devices): reply with common default PINs. */
        if (param->pin_req.min_16_digit) {
            esp_bt_pin_code_t pin_code = {0};
            esp_bt_gap_pin_reply(param->pin_req.bda, true, 16, pin_code);
        } else {
            esp_bt_pin_code_t pin_code = { '1', '2', '3', '4' };
            esp_bt_gap_pin_reply(param->pin_req.bda, true, 4, pin_code);
        }
        break;
    }
    /* Secure Simple Pairing (AirPods & all modern BT audio): we advertise NoIO
     * capability, so pairing is "Just Works" — auto-accept the confirmation.
     * (SSP is always compiled into Bluedroid on this IDF; no config gate.) */
    case ESP_BT_GAP_CFM_REQ_EVT:
        ESP_LOGI(TAG, "SSP confirm request, auto-accepting (val %lu)",
                 (unsigned long)param->cfm_req.num_val);
        esp_bt_gap_ssp_confirm_reply(param->cfm_req.bda, true);
        break;
    case ESP_BT_GAP_KEY_NOTIF_EVT:
        ESP_LOGI(TAG, "SSP passkey: %lu", (unsigned long)param->key_notif.passkey);
        break;
    case ESP_BT_GAP_KEY_REQ_EVT:
        ESP_LOGI(TAG, "SSP passkey requested");
        break;
    case ESP_BT_GAP_MODE_CHG_EVT:
        ESP_LOGI(TAG, "GAP mode change: %d", param->mode_chg.mode);
        break;
    default:
        break;
    }
}

/* ------------------------------------------------------------ A2DP source */

static void bt_app_a2d_cb(esp_a2d_cb_event_t event, esp_a2d_cb_param_t *param)
{
    bt_app_work_dispatch(bt_app_av_sm_hdlr, event, param, sizeof(esp_a2d_cb_param_t), NULL);
}

/* A2DP source pull callback: fill `len` bytes of 44.1 kHz stereo 16-bit PCM with
 * a continuous 440 Hz sine. Phase kept in a static accumulator across calls so
 * there are no clicks at buffer boundaries. */
static int32_t bt_app_a2d_data_cb(uint8_t *data, int32_t len)
{
    static float phase = 0.0f;
    const float step = 2.0f * (float)M_PI * TONE_HZ / TONE_SR;

    if (data == NULL || len < 0) {
        return 0;
    }

    int frames = len / 4;               /* stereo, 2 bytes/sample */
    int16_t *p = (int16_t *)data;
    for (int i = 0; i < frames; i++) {
        int16_t s = (int16_t)(sinf(phase) * TONE_AMPL);
        phase += step;
        if (phase >= 2.0f * (float)M_PI) {
            phase -= 2.0f * (float)M_PI;
        }
        *p++ = s;                        /* L */
        *p++ = s;                        /* R */
    }
    s_pkt_cnt++;
    return frames * 4;
}

static void bt_app_a2d_heart_beat(TimerHandle_t arg)
{
    bt_app_work_dispatch(bt_app_av_sm_hdlr, BT_APP_HEART_BEAT_EVT, NULL, 0, NULL);
}

static void bt_app_av_sm_hdlr(uint16_t event, void *param)
{
    switch (s_a2d_state) {
    case APP_AV_STATE_DISCOVERING:
    case APP_AV_STATE_DISCOVERED:
        break;
    case APP_AV_STATE_UNCONNECTED:
        bt_app_av_state_unconnected_hdlr(event, param);
        break;
    case APP_AV_STATE_CONNECTING:
        bt_app_av_state_connecting_hdlr(event, param);
        break;
    case APP_AV_STATE_CONNECTED:
        bt_app_av_state_connected_hdlr(event, param);
        break;
    case APP_AV_STATE_DISCONNECTING:
        bt_app_av_state_disconnecting_hdlr(event, param);
        break;
    default:
        break;
    }
}

static void bt_app_av_state_unconnected_hdlr(uint16_t event, void *param)
{
    switch (event) {
    case ESP_A2D_CONNECTION_STATE_EVT:
    case ESP_A2D_AUDIO_STATE_EVT:
    case ESP_A2D_AUDIO_CFG_EVT:
    case ESP_A2D_MEDIA_CTRL_ACK_EVT:
        break;
    case BT_APP_HEART_BEAT_EVT:
        s_bt_state = ESP_LINK_BT_CONNECTING;
        esp_a2d_source_connect(s_peer_bda);
        s_a2d_state = APP_AV_STATE_CONNECTING;
        s_connecting_intv = 0;
        break;
    default:
        break;
    }
}

static void bt_app_av_state_connecting_hdlr(uint16_t event, void *param)
{
    esp_a2d_cb_param_t *a2d = (esp_a2d_cb_param_t *)param;

    switch (event) {
    case ESP_A2D_CONNECTION_STATE_EVT:
        if (a2d->conn_stat.state == ESP_A2D_CONNECTION_STATE_CONNECTED) {
            ESP_LOGI(TAG, "a2dp connected");
            s_a2d_state = APP_AV_STATE_CONNECTED;
            s_media_state = APP_AV_MEDIA_STATE_IDLE;
            s_bt_state = ESP_LINK_BT_CONNECTED;
        } else if (a2d->conn_stat.state == ESP_A2D_CONNECTION_STATE_DISCONNECTED) {
            s_a2d_state = APP_AV_STATE_UNCONNECTED;
        }
        break;
    case BT_APP_HEART_BEAT_EVT:
        if (++s_connecting_intv >= 2) {
            s_a2d_state = APP_AV_STATE_UNCONNECTED;
            s_connecting_intv = 0;
        }
        break;
    default:
        break;
    }
}

static void bt_app_av_media_proc(uint16_t event, void *param)
{
    esp_a2d_cb_param_t *a2d = (esp_a2d_cb_param_t *)param;

    switch (s_media_state) {
    case APP_AV_MEDIA_STATE_IDLE:
        if (event == BT_APP_HEART_BEAT_EVT) {
            esp_a2d_media_ctrl(ESP_A2D_MEDIA_CTRL_CHECK_SRC_RDY);
        } else if (event == ESP_A2D_MEDIA_CTRL_ACK_EVT) {
            if (a2d->media_ctrl_stat.cmd == ESP_A2D_MEDIA_CTRL_CHECK_SRC_RDY &&
                    a2d->media_ctrl_stat.status == ESP_A2D_MEDIA_CTRL_ACK_SUCCESS) {
                ESP_LOGI(TAG, "a2dp media ready, starting ...");
                esp_a2d_media_ctrl(ESP_A2D_MEDIA_CTRL_START);
                s_media_state = APP_AV_MEDIA_STATE_STARTING;
            }
        }
        break;
    case APP_AV_MEDIA_STATE_STARTING:
        if (event == ESP_A2D_MEDIA_CTRL_ACK_EVT) {
            if (a2d->media_ctrl_stat.cmd == ESP_A2D_MEDIA_CTRL_START &&
                    a2d->media_ctrl_stat.status == ESP_A2D_MEDIA_CTRL_ACK_SUCCESS) {
                ESP_LOGI(TAG, "a2dp media started - streaming tone");
                s_media_state = APP_AV_MEDIA_STATE_STARTED;
                s_bt_state = ESP_LINK_BT_STREAMING;
            } else {
                s_media_state = APP_AV_MEDIA_STATE_IDLE;
            }
        }
        break;
    case APP_AV_MEDIA_STATE_STARTED:
        /* Phase 0: keep streaming the tone (no demo auto-suspend). */
        break;
    default:
        break;
    }
}

static void bt_app_av_state_connected_hdlr(uint16_t event, void *param)
{
    esp_a2d_cb_param_t *a2d = (esp_a2d_cb_param_t *)param;

    switch (event) {
    case ESP_A2D_CONNECTION_STATE_EVT:
        if (a2d->conn_stat.state == ESP_A2D_CONNECTION_STATE_DISCONNECTED) {
            ESP_LOGI(TAG, "a2dp disconnected");
            s_a2d_state = APP_AV_STATE_UNCONNECTED;
            s_bt_state = ESP_LINK_BT_CONNECTING;
        }
        break;
    case ESP_A2D_AUDIO_STATE_EVT:
        if (a2d->audio_stat.state == ESP_A2D_AUDIO_STATE_STARTED) {
            s_pkt_cnt = 0;
        }
        break;
    case ESP_A2D_MEDIA_CTRL_ACK_EVT:
    case BT_APP_HEART_BEAT_EVT:
        bt_app_av_media_proc(event, param);
        break;
    default:
        break;
    }
}

static void bt_app_av_state_disconnecting_hdlr(uint16_t event, void *param)
{
    esp_a2d_cb_param_t *a2d = (esp_a2d_cb_param_t *)param;

    if (event == ESP_A2D_CONNECTION_STATE_EVT &&
            a2d->conn_stat.state == ESP_A2D_CONNECTION_STATE_DISCONNECTED) {
        ESP_LOGI(TAG, "a2dp disconnected");
        s_a2d_state = APP_AV_STATE_UNCONNECTED;
    }
}

/* ---------------------------------------------------------- stack bring-up */

static void bt_av_hdl_stack_evt(uint16_t event, void *p_param)
{
    switch (event) {
    case BT_APP_STACK_UP_EVT: {
        esp_bt_gap_set_device_name(LOCAL_DEVICE_NAME);
        esp_bt_gap_register_callback(bt_app_gap_cb);

        esp_a2d_source_init();
        esp_a2d_register_callback(&bt_app_a2d_cb);
        esp_a2d_source_register_data_callback(bt_app_a2d_data_cb);

        /* We are the source: not connectable/discoverable ourselves. */
        esp_bt_gap_set_scan_mode(ESP_BT_NON_CONNECTABLE, ESP_BT_NON_DISCOVERABLE);

        ESP_LOGI(TAG, "starting device discovery...");
        s_a2d_state = APP_AV_STATE_DISCOVERING;
        s_bt_state = ESP_LINK_BT_DISCOVERING;
        esp_bt_gap_start_discovery(ESP_BT_INQ_MODE_GENERAL_INQUIRY, 10, 0);

        int tmr_id = 0;
        s_tmr = xTimerCreate("connTmr", (10000 / portTICK_PERIOD_MS),
                             pdTRUE, (void *)&tmr_id, bt_app_a2d_heart_beat);
        xTimerStart(s_tmr, portMAX_DELAY);
        break;
    }
    default:
        break;
    }
}

void esp_link_bt_start(void)
{
    s_bt_state = ESP_LINK_BT_INIT;

    /* NVS backs BT PHY calibration + (later) bond keys. */
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        ret = nvs_flash_init();
    }
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "nvs_flash_init failed: %s", esp_err_to_name(ret));
        return;
    }

    /* Classic BT only: hand the BLE controller memory back for our use. */
    esp_bt_controller_mem_release(ESP_BT_MODE_BLE);

    esp_bt_controller_config_t bt_cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    if (esp_bt_controller_init(&bt_cfg) != ESP_OK) {
        ESP_LOGE(TAG, "controller init failed");
        return;
    }
    if (esp_bt_controller_enable(ESP_BT_MODE_CLASSIC_BT) != ESP_OK) {
        ESP_LOGE(TAG, "controller enable failed");
        return;
    }

    esp_bluedroid_config_t bd_cfg = BT_BLUEDROID_INIT_CONFIG_DEFAULT();
    if (esp_bluedroid_init_with_cfg(&bd_cfg) != ESP_OK) {   /* ssp_en default true */
        ESP_LOGE(TAG, "bluedroid init failed");
        return;
    }
    if (esp_bluedroid_enable() != ESP_OK) {
        ESP_LOGE(TAG, "bluedroid enable failed");
        return;
    }

    /* Secure Simple Pairing with No-Input-No-Output => "Just Works" bonding,
     * which is what AirPods / modern BT headphones expect from a source. */
    esp_bt_sp_param_t sp_param = ESP_BT_SP_IOCAP_MODE;
    esp_bt_io_cap_t iocap = ESP_BT_IO_CAP_NONE;
    esp_bt_gap_set_security_param(sp_param, &iocap, sizeof(uint8_t));

    /* Variable-PIN legacy pairing, kept as a fallback for pre-2.1 devices. */
    esp_bt_pin_type_t pin_type = ESP_BT_PIN_TYPE_VARIABLE;
    esp_bt_pin_code_t pin_code;
    esp_bt_gap_set_pin(pin_type, 0, pin_code);

    bt_app_task_start_up();
    bt_app_work_dispatch(bt_av_hdl_stack_evt, BT_APP_STACK_UP_EVT, NULL, 0, NULL);

    ESP_LOGI(TAG, "A2DP source up (local name '%s')", LOCAL_DEVICE_NAME);
}

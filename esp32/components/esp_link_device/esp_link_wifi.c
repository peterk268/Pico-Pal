/*
 * esp_link_wifi.c - SoftAP lifecycle for the File Transfer app.
 * See esp_link_wifi.h for the contract and docs/wifi-file-transfer.md.
 *
 * Everything here is torn down again at the end of a session, which is why the
 * netif and the event handlers are created in start() rather than at boot: an
 * idle handheld should have no radio up and no memory committed to one.
 */

#include <string.h>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "nvs_flash.h"

#include "esp_link_names.h"
#include "esp_link_wifi.h"

static const char *TAG = "esp_link_wifi";

static esp_netif_t *s_ap_netif;
static bool         s_up;
static uint8_t      s_stations;

static void wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg; (void)base; (void)data;
    /* Only used to drive the "N connected" number the RP2350 shows after a
     * session; association is not a gate on anything. */
    if (id == WIFI_EVENT_AP_STACONNECTED) {
        if (s_stations < 255) s_stations++;
    } else if (id == WIFI_EVENT_AP_STADISCONNECTED) {
        if (s_stations > 0) s_stations--;
    }
}

/* The picopal.local / picopal responders (esp_link_names.c) start when the
 * first client is handed an address. Not on WIFI_EVENT_AP_START: the lwIP
 * netif is only added by esp_netif's OWN handler for that event, and the order
 * between it and ours is not something to lean on -- whereas a client holding
 * a DHCP lease proves the netif is up. No client can look a name up before it
 * has an address anyway. names_start is idempotent, so later clients are no-ops. */
static void ip_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg; (void)base; (void)id; (void)data;
    esp_link_names_start(s_ap_netif);
}

bool esp_link_wifi_ap_up(void)     { return s_up; }
uint8_t esp_link_wifi_sta_count(void) { return s_stations; }

int32_t esp_link_wifi_ap_start(const char *ssid, const char *pass, uint8_t channel)
{
    if (s_up) return 0;

    const size_t ssid_len = strnlen(ssid, 33);
    const size_t pass_len = strnlen(pass, 64);
    /* A too-short password would otherwise be accepted by esp_wifi_set_config
     * and quietly downgrade the AP to OPEN, putting the user's SD card on an
     * unauthenticated network. Refuse instead. */
    if (ssid_len == 0 || ssid_len > 32 || pass_len < 8 || pass_len > 63) {
        return ESP_ERR_INVALID_ARG;
    }

    /* WiFi keeps calibration data in NVS. Both may already be initialised (the
     * BT stack shares them), so a second call returning INVALID_STATE is the
     * expected path, not an error. */
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        err = nvs_flash_init();
    }
    if (err != ESP_OK && err != ESP_ERR_NVS_NO_FREE_PAGES) {
        ESP_LOGW(TAG, "nvs: %s", esp_err_to_name(err));
    }

    err = esp_netif_init();
    if (err != ESP_OK) return (int32_t)err;
    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) return (int32_t)err;

    s_ap_netif = esp_netif_create_default_wifi_ap();
    if (!s_ap_netif) return ESP_ERR_NO_MEM;

    /* Buffer pools are trimmed in sdkconfig.defaults rather than here: the
     * static RX pool is reserved in DRAM at LINK time, so a runtime override
     * cannot give it back -- and with the Bluetooth stack also resident, the
     * default pool is what pushes the image past the DRAM segment entirely. */
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();

    err = esp_wifi_init(&cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "wifi_init: %s", esp_err_to_name(err));
        esp_netif_destroy_default_wifi(s_ap_netif);
        s_ap_netif = NULL;
        return (int32_t)err;
    }

    /* RAM storage: nothing about this AP should outlive the session. */
    esp_wifi_set_storage(WIFI_STORAGE_RAM);
    esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                        &wifi_event, NULL, NULL);
    esp_event_handler_register(IP_EVENT, IP_EVENT_AP_STAIPASSIGNED,
                               &ip_event, NULL);

    wifi_config_t wc = {0};
    memcpy(wc.ap.ssid, ssid, ssid_len);
    wc.ap.ssid_len = (uint8_t)ssid_len;
    memcpy(wc.ap.password, pass, pass_len);
    wc.ap.channel        = channel ? channel : 6;
    wc.ap.authmode       = WIFI_AUTH_WPA2_PSK;
    wc.ap.max_connection = 2;
    wc.ap.beacon_interval = 100;
    /* PMF optional rather than required: an "open the page on my old laptop"
     * device should not be excluded from its own handheld's file transfer. */
    wc.ap.pmf_cfg.required = false;

    err = esp_wifi_set_mode(WIFI_MODE_AP);
    if (err == ESP_OK) err = esp_wifi_set_config(WIFI_IF_AP, &wc);
    if (err == ESP_OK) err = esp_wifi_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ap start: %s", esp_err_to_name(err));
        esp_event_handler_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event);
        esp_event_handler_unregister(IP_EVENT, IP_EVENT_AP_STAIPASSIGNED, &ip_event);
        esp_wifi_deinit();
        esp_netif_destroy_default_wifi(s_ap_netif);
        s_ap_netif = NULL;
        return (int32_t)err;
    }

    s_stations = 0;
    s_up = true;
    ESP_LOGI(TAG, "AP up: %s ch%u", ssid, wc.ap.channel);
    return 0;
}

void esp_link_wifi_ap_stop(void)
{
    if (!s_up) return;
    s_up = false;
    s_stations = 0;

    esp_event_handler_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event);
    esp_event_handler_unregister(IP_EVENT, IP_EVENT_AP_STAIPASSIGNED, &ip_event);
    esp_link_names_stop();      /* before the netif it points at goes away */
    esp_wifi_stop();
    esp_wifi_deinit();
    if (s_ap_netif) {
        esp_netif_destroy_default_wifi(s_ap_netif);
        s_ap_netif = NULL;
    }
    ESP_LOGI(TAG, "AP down");
}

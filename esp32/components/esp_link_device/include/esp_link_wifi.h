/*
 * esp_link_wifi.h - SoftAP for the File Transfer app.
 *
 * The handheld has no keyboard, so it never joins an existing network: it
 * HOSTS one. The ESP comes up as a WPA2 access point whose SSID and password
 * the RP2350 puts on screen, the user joins it from a phone or laptop (which
 * does have a keyboard), and the file manager in esp_link_http.c serves the
 * leased SD card at http://192.168.4.1/ -- also reachable as
 * http://picopal.local/ (esp_link_names.c).
 *
 * The credentials arrive from the RP2350 rather than being decided here: it
 * owns the screen that displays them, and deriving them on the side that shows
 * them means they can never disagree. See docs/wifi-file-transfer.md.
 *
 * The AP is up ONLY for the duration of a transfer session. There is no
 * always-on radio, no station mode and nothing persisted -- a device that is
 * not transferring files is not on any network.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ESP_LINK_AP_IP lives in the shared esp_link_proto.h: the RP2350 prints it on
 * the session screen, so both sides must agree on it. */
#include "esp_link_proto.h"

/* Bring up the access point. `ssid` and `pass` are NUL-terminated; `pass` must
 * be 8..63 characters (WPA2's own limit) or the AP is refused rather than
 * silently brought up OPEN. Returns 0 on success, else an esp_err_t.
 *
 * ESP_ERR_NO_MEM here is the expected failure on a build with the Bluetooth
 * stack also resident -- both want a large slice of internal RAM. The RP2350
 * reports it as "not enough memory" and ends the session cleanly. */
int32_t esp_link_wifi_ap_start(const char *ssid, const char *pass, uint8_t channel);

/* Tear the AP down. Idempotent. */
void esp_link_wifi_ap_stop(void);

bool    esp_link_wifi_ap_up(void);
uint8_t esp_link_wifi_sta_count(void);   /* clients currently associated */

#ifdef __cplusplus
}
#endif

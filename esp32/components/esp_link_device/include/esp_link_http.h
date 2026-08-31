/*
 * esp_link_http.h - the file manager served over the SoftAP.
 *
 * One self-contained page plus a small JSON API over the leased SD card. No
 * client to install: any phone or laptop browser can list folders, download,
 * upload (drag and drop), rename, delete and create directories.
 *
 * LIFETIME IS THE SAFETY MECHANISM. The server is started only after the card
 * is mounted inside a lease, and stopped before the lease is given back, so an
 * HTTP handler can never touch the SPI bus at a moment when the RP2350 owns it.
 * httpd_stop() joins the server task, which means "stopped" really does mean no
 * handler is mid-write -- that is why there is no filesystem mutex here.
 *
 * Everything is served unauthenticated to whoever is on the AP. That is the
 * same trust boundary as the WPA2 password on the device's screen: if you are
 * on this network, you were shown the password.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Start/stop the server. start() requires the filesystem to be mounted
 * (esp_link_sd_fat_mounted()); it returns 0 on success or an esp_err_t.
 * stop() is idempotent and blocks until no handler is running. */
int32_t esp_link_http_start(void);
void    esp_link_http_stop(void);

bool esp_link_http_running(void);

/* Session totals, for the result screen the RP2350 shows afterwards. Reset
 * whenever the server starts. */
typedef struct {
    uint32_t files_up;
    uint32_t files_down;
    uint64_t bytes_up;
    uint64_t bytes_down;
    uint32_t requests;
    uint32_t errors;
} esp_link_http_stats_t;

void esp_link_http_get_stats(esp_link_http_stats_t *out);

#ifdef __cplusplus
}
#endif

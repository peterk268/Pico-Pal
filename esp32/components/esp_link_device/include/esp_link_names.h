/*
 * esp_link_names.h - a name for the File Transfer page, so the user types
 * http://picopal.local instead of 192.168.4.1.
 *
 * Two tiny responders, both answering ONLY for ESP_LINK_AP_HOSTNAME:
 *
 *   mDNS (224.0.0.251:5353)  "picopal.local". This is the one that matters:
 *                            it is link-local, so a phone resolves it over the
 *                            Wi-Fi it joined even while it sends everything
 *                            else over cellular because this network has no
 *                            internet. Apple devices, Windows 10+, recent
 *                            Android, Linux with Avahi.
 *   DNS  (port 53)           "picopal" and "picopal.local", for clients without
 *                            mDNS. The IDF's DHCP server ALREADY hands out
 *                            192.168.4.1 as the DNS server (dhcpserver.c falls
 *                            back to its own address), so nothing changes in
 *                            DHCP. Every other name gets NXDOMAIN, which is
 *                            what an internet-less network should say.
 *
 * Both are raw lwIP UDP pcbs: callbacks on the tcpip thread, no socket (the
 * HTTP server's CONFIG_LWIP_MAX_SOCKETS budget is untouched) and no task stack.
 * Lifetime = the AP's: started from WIFI_EVENT_AP_START (the lwIP netif does
 * not exist before that), stopped in esp_link_wifi_ap_stop().
 */

#pragma once

#include "esp_netif.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Idempotent. Failures are logged and leave the AP serving by IP as before. */
void esp_link_names_start(esp_netif_t *ap_netif);
void esp_link_names_stop(void);

#ifdef __cplusplus
}
#endif

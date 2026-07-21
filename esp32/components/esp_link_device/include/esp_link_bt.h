/*
 * esp_link_bt.h - Bluetooth Classic A2DP *source* for the ESP32 co-processor.
 *
 * PHASE 0 (feasibility gate): prove the classic-ESP32 can run an A2DP source
 * (BR/EDR + Bluedroid + SBC) alongside our SPI slave + UART link, RAM-wise, and
 * actually stream audio to real headphones. This first cut auto-discovers the
 * first Bluetooth device advertising the "rendering" service (put your
 * headphones/speaker in pairing mode) and streams a generated sine tone.
 *
 * Later phases replace the tone with PCM fed over the SPI fat pipe and add
 * pair/connect/forget control over the UART link. Kept behind ESP_LINK_BT_ENABLE
 * so a flag-off build links the stack but never starts it.
 */

#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Coarse BT state, reported to the RP2350 via the GET_HEAP UART command so the
 * host can show progress without the (disabled) ESP console. */
enum {
    ESP_LINK_BT_OFF        = 0,  /* not started (ESP_LINK_BT_ENABLE==0)     */
    ESP_LINK_BT_INIT       = 1,  /* controller/bluedroid coming up          */
    ESP_LINK_BT_DISCOVERING= 2,  /* scanning for a rendering device         */
    ESP_LINK_BT_CONNECTING = 3,  /* found a sink, connecting                */
    ESP_LINK_BT_CONNECTED  = 4,  /* A2DP connected, media idle              */
    ESP_LINK_BT_STREAMING  = 5,  /* media started (audio flowing)           */
};

/* Bring up the BT controller + Bluedroid + A2DP source and start discovery.
 * Non-blocking (spins up its own task). Call once from app_main. */
void esp_link_bt_start(void);

/* Current coarse state (one of ESP_LINK_BT_*). ESP_LINK_BT_OFF until start(). */
uint8_t esp_link_bt_state(void);

#ifdef __cplusplus
}
#endif

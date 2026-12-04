/*
 * esp_link_bt.h - Bluetooth Classic A2DP *source* for the ESP32 co-processor.
 *
 * PHASE 1 (RP2350-driven control): the BT stack comes up idle at boot; the
 * RP2350 drives everything over the UART link — scan for sinks, pick one,
 * connect, disconnect, forget, and poll status. (Phase 0's auto-connect-first-
 * rendering-device scaffolding is gone.) The streamed audio is still the Phase 0
 * sine tone; Phase 2 replaces it with PCM over the SPI fat pipe.
 *
 * Kept behind ESP_LINK_BT_ENABLE: a flag-off build links the stack but never
 * calls esp_link_bt_start(), so the radio stays down.
 *
 * Threading: the control entry points below are called from the UART link task;
 * they issue Bluedroid calls (which marshal internally) and touch shared state
 * under a short critical section. Safe to call from that single task.
 */

#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#include "esp_link_proto.h"   /* ESP_LINK_BT_* states, esp_link_bt_dev_t/status_t */

#ifdef __cplusplus
extern "C" {
#endif

/* Bring up controller + Bluedroid + A2DP source and sit idle (no discovery, no
 * connect). Blocks for the whole bring-up (~0.8 s). A no-op if the stack is
 * already up. Used to restore Bluetooth after a WiFi session. */
void esp_link_bt_start(void);

/* The same bring-up on a task of its own, so app_main can go straight on to the
 * link loop and the UART answers without waiting for Bluetooth (fw 1.43+).
 * State reads ESP_LINK_BT_OFF until the stack is fully up. Call once, from
 * app_main, before esp_link_device_run(). */
void esp_link_bt_start_async(void);

/* Tear the Bluetooth stack down and release its RAM (including the 48 KB audio
 * ring). Used by the WiFi file-transfer session, which cannot share the chip's
 * internal memory with the Bluetooth host and controller -- and does not need
 * to, since a session has no audio. Reversible: call esp_link_bt_start() again
 * afterwards. Idempotent. Waits out a background start still in progress. */
void esp_link_bt_stop(void);

/* Current coarse state (ESP_LINK_BT_*). ESP_LINK_BT_OFF until the bring-up has
 * FINISHED -- every control call below treats OFF as "not yet". */
uint8_t esp_link_bt_state(void);

/* Start (start=true) or stop (false) an inquiry scan. Starting clears the
 * found list and accumulates matching devices into it: rendering-class sinks
 * for ESP_LINK_BT_SCAN_AUDIO, keyboards for ESP_LINK_BT_SCAN_KEYBOARD. */
void esp_link_bt_inquiry(bool start, uint8_t kind);

/* Keyboard (HID host, fw 1.63). Connect pages `mac` (pairing it first if it is
 * new); the outcome, any passkey to type, and the queued 8-byte boot reports
 * all come back through esp_link_bt_kb_poll(), which writes an
 * esp_link_bt_kb_poll_t header followed by its reports and returns the length. */
bool   esp_link_bt_kb_connect(const uint8_t mac[6]);
void   esp_link_bt_kb_disconnect(void);
size_t esp_link_bt_kb_poll(uint8_t *out, size_t cap);

/* Number of devices in the found list, and copy one out by index (0-based).
 * copy_found returns false if idx is out of range. */
uint8_t esp_link_bt_found_count(void);
bool    esp_link_bt_copy_found(uint8_t idx, esp_link_bt_dev_t *out);

/* Connect the A2DP source to `mac` (cancels any scan first). Returns false only
 * if a connect couldn't be issued; the real result arrives asynchronously and
 * is observed via esp_link_bt_state()/status (CONNECTING -> CONNECTED/READY). */
bool esp_link_bt_connect(const uint8_t mac[6]);

/* Disconnect the current A2DP link (if any). */
void esp_link_bt_disconnect(void);

/* Remove the stored bond for `mac` (NVS). Returns true on success. */
bool esp_link_bt_forget(const uint8_t mac[6]);

/* Fill *out with the current state + connected/target peer (mac all-zero if
 * none). */
void esp_link_bt_copy_status(esp_link_bt_status_t *out);

/* ---- Phase 2: PCM ring (fed by the SPI slave, drained by the A2DP source) ----
 * push: enqueue nframes of 16-bit stereo (L,R) PCM (drops tail if full).
 * free: ring free space in frames, for the SPI MISO flow-control status. */
void     esp_link_bt_audio_push(const int16_t *pcm, uint16_t nframes);
uint16_t esp_link_bt_audio_free(void);

#ifdef __cplusplus
}
#endif

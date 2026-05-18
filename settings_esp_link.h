/*
 * settings_esp_link.h - compile-time knobs for the ESP32 co-processor link.
 *
 * Header-guarded on purpose: it is included BOTH by settings.h (for the
 * main.c translation unit) and directly by esp_link.c.
 */

#ifndef SETTINGS_ESP_LINK_H
#define SETTINGS_ESP_LINK_H

/* Master enable for the ESP link feature. */
#ifndef ESP_LINK_ENABLE
#define ESP_LINK_ENABLE 0
#endif

/* Run the guarded end-to-end bring-up test from main() after I2C/IOX init.
 * Set to 0 for normal firmware once the link is verified. */
#ifndef ESP_LINK_BRINGUP_TEST
#define ESP_LINK_BRINGUP_TEST 1
#endif

/* ---- Brick-proof recovery path (future board rev) ----
 * Today GPIO0 is not wired (IO-expander Port 1 is full). When a future
 * board revision routes ESP GPIO0 to a spare *direct* RP2350 GPIO, set
 * ESP_LINK_HAVE_GPIO0 to 1 and ESP_LINK_GPIO0_PIN to that GPIO number.
 * esp_link.c then uses the firmware-INDEPENDENT classic esptool sequence
 * (works even if ESP flash is empty/corrupt). See
 * docs/esp-gpio0-hw-note.md. */
#ifndef ESP_LINK_HAVE_GPIO0
#define ESP_LINK_HAVE_GPIO0 0
#endif
#ifndef ESP_LINK_GPIO0_PIN
#define ESP_LINK_GPIO0_PIN 0xFF   /* unused while ESP_LINK_HAVE_GPIO0 == 0 */
#endif

/* Flash offset the bring-up test writes the new image to.
 * Single-slot design: this is the standard ESP-IDF single-app `factory`
 * offset (0x10000). The bootloader @0x1000 and partition table @0x8000 are
 * left intact (installed once by the bench bootstrap); only the app is
 * rewritten. Brick-proofing for step 1 = the planned GPIO0 hardware line
 * (firmware-independent recovery) + the one-time bootstrap. */
#ifndef ESP_LINK_TESTAPP_FLASH_OFFSET
#define ESP_LINK_TESTAPP_FLASH_OFFSET 0x10000u
#endif

#endif /* SETTINGS_ESP_LINK_H */

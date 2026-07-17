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

/* ---- Brick-proof recovery path: ESP GPIO0 boot strap ----
 * The ENABLE_ESP board frees IOX P16 (was SD_nEN, SD is now hardwired-enabled)
 * and routes it to ESP GPIO0. esp_link.c drives it over the I2C IO-expander via
 * gpio_write() to run the firmware-INDEPENDENT classic esptool EN/GPIO0 download
 * sequence - it works even if the ESP flash is empty/corrupt. Mirrors gpio.h
 * IOX_ESP_BOOT (16 + 48); kept here so esp_link.c needn't include gpio.h. */
#ifndef ESP_LINK_HAVE_IOX_GPIO0
#define ESP_LINK_HAVE_IOX_GPIO0 1
#endif
#ifndef ESP_LINK_IOX_GPIO0_PIN
#define ESP_LINK_IOX_GPIO0_PIN (16 + 48)   /* 64 - IOX P16, == gpio.h IOX_ESP_BOOT */
#endif

/* Alternative: ESP GPIO0 on a spare *direct* RP2350 GPIO (no IO-expander).
 * Unused on the ENABLE_ESP board (strap is on the IOX, above); left for a
 * hypothetical future rev that wires GPIO0 straight to the RP2350. */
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

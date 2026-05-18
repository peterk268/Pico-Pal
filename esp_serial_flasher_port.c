/*
 * esp_serial_flasher_port.c - esp-serial-flasher USER_DEFINED port for the
 * RP2350 GBC board.
 *
 * Serial I/O runs on uart1 (already initialised by esp_link_init()).
 * Reset / bootloader-entry are delegated to esp_link.c because:
 *   - reset is the IOX_ESP_EN line behind the I2C IO-expander, and
 *   - download-mode entry is software (RTC force-download via the resident
 *     stub) until a GPIO0 hardware line exists.
 *
 * Based on the upstream pi_pico_port.c (Apache-2.0, Espressif), trimmed and
 * adapted. The busy-wait loops feed the startup watchdog so a long
 * erase/flash cannot trip it (mirrors the SD ROM-load path in sd.h).
 */

#include <stdio.h>
#include "pico/time.h"
#include "hardware/uart.h"
#include "hardware/watchdog.h"

#include "esp_loader_io.h"
#include "esp_link.h"   /* ESP_LINK_UART + port hooks */

static uint32_t s_time_end;

static bool baud_within_tolerance(uint requested, uint got)
{
    const float err = ((float)((int)requested - (int)got) / (float)requested) * 100.0f;
    return (err < 1.0f) && (err > -1.0f);
}

esp_loader_error_t loader_port_write(const uint8_t *data, const uint16_t size,
                                     const uint32_t timeout)
{
    const uint32_t deadline = to_ms_since_boot(get_absolute_time()) + timeout;
    size_t pos = 0;
    while (pos < size) {
        if (to_ms_since_boot(get_absolute_time()) > deadline) {
            break;
        }
        if (uart_is_writable(ESP_LINK_UART)) {
            uart_putc_raw(ESP_LINK_UART, data[pos++]);
        }
        watchdog_update();
    }
    return (pos == size) ? ESP_LOADER_SUCCESS : ESP_LOADER_ERROR_TIMEOUT;
}

esp_loader_error_t loader_port_read(uint8_t *data, const uint16_t size,
                                    const uint32_t timeout)
{
    const uint32_t deadline = to_ms_since_boot(get_absolute_time()) + timeout;
    size_t pos = 0;
    while (pos < size) {
        if (to_ms_since_boot(get_absolute_time()) > deadline) {
            break;
        }
        if (uart_is_readable(ESP_LINK_UART)) {
            data[pos++] = (uint8_t)uart_getc(ESP_LINK_UART);
        }
        watchdog_update();
    }
    return (pos == size) ? ESP_LOADER_SUCCESS : ESP_LOADER_ERROR_TIMEOUT;
}

void loader_port_enter_bootloader(void)
{
    esp_link_port_enter_bootloader();
}

void loader_port_reset_target(void)
{
    esp_link_port_reset_target();
}

void loader_port_delay_ms(const uint32_t ms)
{
    /* Keep the watchdog fed across long library-requested delays. */
    uint32_t remaining = ms;
    while (remaining > 0) {
        uint32_t step = remaining > 50 ? 50 : remaining;
        sleep_ms(step);
        watchdog_update();
        remaining -= step;
    }
}

void loader_port_start_timer(const uint32_t ms)
{
    s_time_end = to_ms_since_boot(get_absolute_time()) + ms;
}

uint32_t loader_port_remaining_time(void)
{
    int32_t remaining = (int32_t)(s_time_end - to_ms_since_boot(get_absolute_time()));
    return (remaining > 0) ? (uint32_t)remaining : 0;
}

void loader_port_debug_print(const char *str)
{
    printf("[flasher] %s", str);
}

esp_loader_error_t loader_port_change_transmission_rate(const uint32_t baudrate)
{
    const uint got = uart_set_baudrate(ESP_LINK_UART, baudrate);
    return baud_within_tolerance(baudrate, got) ? ESP_LOADER_SUCCESS
                                                : ESP_LOADER_ERROR_FAIL;
}

/*
 * esp_link_ir.c - infrared TRANSMIT path (IrDA SIR) on the ESP32.
 *
 * RETIRED (ESP_LINK_IR_ENABLE, default 0). The hardware described below has
 * been removed from the board and IR returns as a cartridge-slot accessory;
 * these pads are cart-port pins now. Everything from here down is kept because
 * it is all still true of an IR emitter driven by a UART -- the polarity
 * unknown, the parked-low invariant, the GPIO-matrix reroute -- and the
 * accessory version will want it. See esp_link_ir.h before re-enabling.
 *
 * Hardware this file was written for (docs/ir-and-pokewalker.md §0):
 *   IR_TX  = ESP GPIO32 -> R41 120R -> gate of Q4 (DMN2310UW-7), R58 100k gate
 *            pulldown, D1 IR12-21C LED through 2x120R || = 60R to 3V3 (~35 mA).
 *            Pin HIGH  =  FET on  =  LED lit.
 *   IR_RX  = ESP GPIO35 <- TSOP77438 (38 kHz demodulator). Useless for SIR;
 *            routed here only so the UART has a real RX pad and so the pin is
 *            already correct if a PD12-21B front end is ever fitted (Phase 3).
 *
 * Why UART2 and not RMT: the ESP32 UART has a hardware IrDA (SIR) encoder, so
 * the 3/16-bit-time pulse shaping is free and jitter-free. RMT would mean
 * bit-banging the same thing in software.
 *
 * ---- The parked-low invariant (read before changing anything here) ----
 * A UART TX line idles HIGH. On this board HIGH means the LED is LIT, so a
 * configured-but-idle UART would sit 35 mA through the emitter continuously:
 * wasted power, and it would swamp the walker's receiver so nothing could ever
 * be decoded. The SIR encoder is supposed to idle low, but that is exactly the
 * kind of assumption that needs a scope to confirm, so we do not rely on it.
 *
 * Instead the pad is only handed to the UART for the duration of a transmit and
 * is otherwise driven low as a plain GPIO. NOTE that this is done by RE-ROUTING
 * the GPIO matrix signal, not by clearing the pad's output enable: a
 * matrix-routed peripheral output's OE follows the PERIPHERAL, not GPIO_ENABLE,
 * so toggling direction does NOT release the pad. That lesson cost real time on
 * the SPI slave's MISO gating -- see esp_link_spi.c and project_esp_spi_link.
 *
 * The same reroute carries the polarity knob for free: esp_rom_gpio_connect_
 * out_signal()'s `out_inv` argument inverts the SIR output at the pad, so both
 * polarities can be tried at runtime without reflashing the ESP.
 */

#include <string.h>

#include "driver/uart.h"
#include "driver/gpio.h"
#include "esp_err.h"
#include "esp_rom_gpio.h"
#include "soc/gpio_sig_map.h"

#include "esp_link_ir.h"

#if ESP_LINK_IR_ENABLE

#include "esp_link_cart.h"   /* pin-collision guard, below */

#define IR_UART        UART_NUM_2
#define IR_TX_GPIO     32
#define IR_RX_GPIO     35     /* TSOP today; PD12-21B front end tomorrow */

/* The board this file describes no longer exists: the emitter and the TSOP came
 * off, and their pads are the cart port's now. Repoint these before enabling.
 * GPIO32 is CART_EN -- an IrDA transmit on it cuts cartridge power mid-dump --
 * or, on the real v6, nCS_SRAM2, where it would strobe a GBA save chip. */
#if CART_RAIL_SPLIT
#define IR_TX_ON_CART (IR_TX_GPIO == CART_PIN_CART_EN || \
                       IR_TX_GPIO == CART_PIN_nCS_SRAM2)
#else
#define IR_TX_ON_CART (IR_TX_GPIO == CART_PIN_CART_EN)
#endif
#if IR_TX_ON_CART || IR_TX_GPIO == CART_PIN_MODE_SEL || \
    IR_RX_GPIO == CART_PIN_ACC_IN1 || IR_RX_GPIO == CART_PIN_ACC_IN0
#error "esp_link_ir.c still points at the removed on-board IR hardware, whose \
pads are now cart-port pins. Repoint IR_TX_GPIO/IR_RX_GPIO at the accessory \
port before setting ESP_LINK_IR_ENABLE."
#endif
#define IR_TX_BUFSZ    512
#define IR_RX_BUFSZ    256    /* unused, but the driver requires > FIFO len */

/* Longest a single IR_TX_BYTES may take to leave the pin. 128 bytes at the
 * slowest baud we would ever configure is a few tens of ms; 500 ms is a
 * generous ceiling that still cannot wedge the link task forever. */
#define IR_TX_DONE_MS  500

static bool     s_installed;
static uint8_t  s_invert;
static uint32_t s_baud;
static uint32_t s_bytes_tx;
static uint32_t s_packets_tx;
static int32_t  s_last_err;

/* Point the LED pad at plain GPIO, driven low: LED off, whatever the UART does. */
static void ir_pad_park(void)
{
    gpio_set_level(IR_TX_GPIO, 0);
    esp_rom_gpio_connect_out_signal(IR_TX_GPIO, SIG_GPIO_OUT_IDX, false, false);
}

/* Hand the LED pad to the SIR encoder for a transmit. */
static void ir_pad_arm(void)
{
    esp_rom_gpio_connect_out_signal(IR_TX_GPIO, U2TXD_OUT_IDX, s_invert != 0, false);
}

int32_t esp_link_ir_configure(uint8_t on, uint8_t invert, uint32_t baud)
{
    if (!on) {
        if (s_installed) {
            ir_pad_park();
            uart_driver_delete(IR_UART);
            s_installed = false;
        }
        s_last_err = ESP_OK;
        return ESP_OK;
    }

    if (baud == 0) baud = ESP_LINK_IR_SIR_BAUD;

    /* Re-configuring is a normal case: the probe sweeps polarity and baud
     * without power-cycling anything, so tear down first and rebuild clean. */
    if (s_installed) {
        ir_pad_park();
        uart_driver_delete(IR_UART);
        s_installed = false;
    }

    /* Park the pad BEFORE the UART exists, so there is no window in which a
     * freshly-configured idle-high TX can light the LED. */
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << IR_TX_GPIO,
        .mode         = GPIO_MODE_OUTPUT,
        .pull_up_en   = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type    = GPIO_INTR_DISABLE,
    };
    esp_err_t err = gpio_config(&io);
    if (err != ESP_OK) { s_last_err = err; return err; }
    ir_pad_park();

    const uart_config_t uc = {
        .baud_rate = (int)baud,
        .data_bits = UART_DATA_8_BITS,
        .parity    = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    err = uart_driver_install(IR_UART, IR_RX_BUFSZ, IR_TX_BUFSZ, 0, NULL, 0);
    if (err != ESP_OK) { s_last_err = err; return err; }

    err = uart_param_config(IR_UART, &uc);
    if (err != ESP_OK) goto fail;

    err = uart_set_pin(IR_UART, IR_TX_GPIO, IR_RX_GPIO,
                       UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    if (err != ESP_OK) goto fail;

    /* The whole point: hardware 3/16 SIR pulse encoding. */
    err = uart_set_mode(IR_UART, UART_MODE_IRDA);
    if (err != ESP_OK) goto fail;

    s_invert    = invert;
    s_baud      = baud;
    s_installed = true;

    /* uart_set_pin() just re-routed the pad to the UART. Take it straight back
     * -- the invariant is "parked unless actively transmitting". */
    ir_pad_park();

    s_last_err = ESP_OK;
    return ESP_OK;

fail:
    uart_driver_delete(IR_UART);
    ir_pad_park();
    s_last_err = err;
    return err;
}

int32_t esp_link_ir_tx(const uint8_t *data, uint32_t len)
{
    if (!s_installed) {
        s_last_err = ESP_ERR_INVALID_STATE;
        return ESP_ERR_INVALID_STATE;
    }
    if (len == 0) {
        s_last_err = ESP_OK;
        return ESP_OK;
    }

    /* uart_flush() clears the RX ring, not TX. That is exactly what we want:
     * the RX pad is the TSOP, which emits a demodulated pulse train at every
     * TV remote, fluorescent lamp and IR reflection in the room. Nothing ever
     * reads that ring, so without this it simply fills and stays full. Purely
     * hygiene -- it has no effect on what we are about to transmit. */
    uart_flush(IR_UART);

    ir_pad_arm();
    int written = uart_write_bytes(IR_UART, data, len);
    /* Block until the last pulse is out BEFORE parking, or we would cut the
     * tail of the packet off at the pad. */
    esp_err_t err = uart_wait_tx_done(IR_UART, pdMS_TO_TICKS(IR_TX_DONE_MS));
    ir_pad_park();

    if (written < 0) {
        s_last_err = ESP_FAIL;
        return ESP_FAIL;
    }
    if (err != ESP_OK) {
        s_last_err = err;
        return err;
    }

    s_bytes_tx += (uint32_t)written;
    s_packets_tx++;
    s_last_err = ESP_OK;
    return ESP_OK;
}

void esp_link_ir_get_stats(esp_link_ir_stats_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->bytes_tx   = s_bytes_tx;
    out->packets_tx = s_packets_tx;
    out->last_err   = s_last_err;
    out->enabled    = s_installed ? 1u : 0u;
    out->invert     = s_invert;
    out->tx_gpio    = IR_TX_GPIO;
}

#else  /* !ESP_LINK_IR_ENABLE -- retired; touch no pins */

#include <string.h>

int32_t esp_link_ir_configure(uint8_t on, uint8_t invert, uint32_t baud)
{
    (void)on; (void)invert; (void)baud;
    return ESP_ERR_NOT_SUPPORTED;
}

int32_t esp_link_ir_tx(const uint8_t *data, uint32_t len)
{
    (void)data; (void)len;
    return ESP_ERR_NOT_SUPPORTED;
}

void esp_link_ir_get_stats(esp_link_ir_stats_t *out)
{
    if (out) {
        memset(out, 0, sizeof(*out));
        out->last_err = ESP_ERR_NOT_SUPPORTED;
    }
}

#endif /* ESP_LINK_IR_ENABLE */

// MARK: - Ports
#define SD_SPI               spi0
#define LCD_SPI              spi0
#define ESP_SPI              spi0

#define IOX_I2C_PORT         i2c1
#define BAT_MONITOR_I2C_PORT i2c1
#define IMU_I2C_PORT         i2c1
#define RTC_I2C_PORT         i2c1
#define DAC_I2C_PORT         i2c1

#define I2S_PIO              pio1
#define I2S_PIO_GPIO         GPIO_FUNC_PIO1

// MARK: - GPIO Pin Definitions

// Misc.
#define GPIO_QSPI_CS1        0  // PSRAM CS1
// PWR HOLD gets moved to gpio 1 and imu int to iox and sd card detect removed
#define GPIO_PWR_HOLD        1

// SD, LCD, ESP SPI (SPI0 Shared)
#define GPIO_SPI0_SCK        2
#define GPIO_SPI0_MOSI       3
#define GPIO_SPI0_MISO       4

#define GPIO_SW_OUT          5

// IOX & I2C Peripherals (I2C1 Shared)
#define GPIO_I2C1_SDA        6
#define GPIO_I2C1_SCL        7

// ESP32 UART
#define GPIO_ESP_UART1_TX    8
#define GPIO_ESP_UART1_RX    9

#define GPIO_B_SELECT        10
#define GPIO_IOX_nINT        11

// DVI
#define GPIO_DVI_D2P         12
#define GPIO_DVI_D2N         13
#define GPIO_DVI_CLKP        14
#define GPIO_DVI_CLKN        15
#define GPIO_DVI_D1P         16
#define GPIO_DVI_D1N         17
#define GPIO_DVI_D0P         18
#define GPIO_DVI_D0N         19

// I2S
#define GPIO_I2S_MCLK        20
#define GPIO_I2S_BCLK        21
#define GPIO_I2S_LRCLK       22
#define GPIO_I2S_DIN         23

#define GPIO_LCD_LED         24

// DPI
#define GPIO_DPI_B0          25
#define GPIO_DPI_B1          26
#define GPIO_DPI_B2          27
#define GPIO_DPI_B3          28
#define GPIO_DPI_B4          29
#define GPIO_DPI_G0          30
#define GPIO_DPI_G1          31
#define GPIO_DPI_G2          32
#define GPIO_DPI_G3          33
#define GPIO_DPI_G4          34
#define GPIO_DPI_G5          35
#define GPIO_DPI_R0          36
#define GPIO_DPI_R1          37
#define GPIO_DPI_R2          38
#define GPIO_DPI_R3          39
#define GPIO_DPI_R4          40
// Order set by BOARD_DPI_ALT_SYNC_ORDER (board_rev.h), which also patches
// pico-extras' timing PIO program to match.
#if BOARD_DPI_ALT_SYNC_ORDER
#define GPIO_DPI_VSYNC       41
#define GPIO_DPI_HSYNC       42
#define GPIO_DPI_PCLK        43
#define GPIO_DPI_DEN         44
#else
#define GPIO_DPI_HSYNC       41
#define GPIO_DPI_VSYNC       42
#define GPIO_DPI_DEN         43
#define GPIO_DPI_PCLK        44
#endif

// Additional Pins
#define GPIO_PWR_LED         45
#define GPIO_BUTTON_LED      46
#define GPIO_AUD_POT_ADC     47

// MARK: - IOX Pin Definitions
#define IOX_B_A              (0  + 48)
#define IOX_B_B              (1  + 48)
#define IOX_B_UP             (2  + 48)
#define IOX_B_DOWN           (3  + 48)
#define IOX_B_LEFT           (4  + 48)
#define IOX_B_RIGHT          (5  + 48)
#define IOX_B_START          (6  + 48)
#define IOX_DVI_DETECT       (7  + 48)

#define IOX_SD_CS            (10 + 48)
#define IOX_LCD_nCS          (11 + 48)
#define IOX_ESP_nCS          (12 + 48)
#define IOX_LCD_nRST         (13 + 48)
#define IOX_ESP_EN           (14 + 48)
#define IOX_AUDIO_EN         (15 + 48)
#define IOX_SD_nEN           (16 + 48)
#define IOX_ACCESSORY_nCS       (17 + 48)

#if ENABLE_ESP
// New HW variant: IOX P16 is repurposed as the ESP32 boot-mode strap (GPIO0).
// Same physical bit as the legacy SD_nEN, but the SD card is hardwired-enabled
// on this board so SD code never drives it — only the ESP link does. The alias
// lets the port1 state machine (sd_nen_state, IOX_SD_nEN switch cases) stay
// unchanged while ESP code addresses the pin by its real name.
#define IOX_ESP_BOOT         IOX_SD_nEN
#endif

// IOX Port 1 direction byte: 1 = input, 0 = output. Register bit N == pin P1N,
// so bit7 is P17 (IOX_ACCESSORY_nCS) and bit6 is P16.
//
// Every Port 1 config write must start from this, so the two call sites can't
// drift apart — esp_event_line_enable() re-asserts the WHOLE byte when it flips
// P16 to an input, which would otherwise silently turn P17 back into an output.
// P17 is an input unless the board has an accessory on it; see BOARD_HAS_ACCESSORY
// in settings.h for why driving it is harmful on the boards that don't.
#if BOARD_HAS_ACCESSORY
#define IOX_PORT1_CONFIG   0b00000000
#else
#define IOX_PORT1_CONFIG   0b10000000
#endif


void set_up_select() {
    gpio_set_function(GPIO_B_SELECT, GPIO_FUNC_SIO);
    gpio_set_dir(GPIO_B_SELECT, false);
    gpio_pull_up(GPIO_B_SELECT);
    sleep_ms(1);

    // If the Select button is pressed during power-on, we should go into bootloader mode.
    if (!gpio_get(GPIO_B_SELECT)) {
        // Parameters: gpio_activity_pin_mask, disable_interface_mask
        reset_usb_boot(0, 0);
    }
}

void gpio_write(uint8_t gpio_num, bool value);

void setup_hold_power() {
    printf("Setting up power hold on GPIO %d\n", GPIO_PWR_HOLD);
    gpio_set_function(GPIO_PWR_HOLD, GPIO_FUNC_SIO);
	gpio_set_dir(GPIO_PWR_HOLD, true);
    gpio_write(GPIO_PWR_HOLD, false);

    gpio_init(GPIO_SW_OUT);
    gpio_set_dir(GPIO_SW_OUT, GPIO_IN);
}

void hold_power() {
    gpio_write(GPIO_PWR_HOLD, true);
}
void release_power() {
    gpio_write(GPIO_PWR_HOLD, false);
}

void test_hold_power() {
    hold_power();
    sleep_ms(5000);
    release_power();
}

// ============================================================================
// i2c1 hardening. Everything shares this one bus (IOX, gauge, RTC, DAC, IMU),
// so one slave stuck holding SDA low takes ALL of them out -- and the SDK's
// i2c_*_blocking() then waits forever. That was the cold-boot "blink, then dark"
// hang (2026-10-27): the rail inrush at the AUDIO_EN IOX write knocked a slave
// out of sync mid-byte; the watchdog reset only the RP2350, the slave stayed
// stuck, and every reboot hung again in config_battery_monitor() -- a watchdog
// loop (USB CDC flapping, PWR LED dark) only the power switch could break.
// Two halves: clear the bus at every boot, and bound + self-heal every transfer.
// ============================================================================
#define I2C_RECOVERY_CLOCKS 9
#define I2C1_BAUD_HZ        (400 * 1000)
#define I2C_XFER_TIMEOUT_US 50000u   // >> any real transfer (32B @400kHz ~0.8ms)

// Open-drain by hand: a line is either driven LOW (output, latch 0) or released
// (input, pulled up). Never driven high -- the stuck slave is pulling SDA low,
// and a push-pull high would fight it.
static inline void i2c_line_low(uint pin)     { gpio_set_dir(pin, GPIO_OUT); }
static inline void i2c_line_release(uint pin) { gpio_set_dir(pin, GPIO_IN); }

typedef enum { I2C_BUS_FREE = 0, I2C_BUS_CLEARED, I2C_BUS_STILL_STUCK } i2c_bus_state_t;

// Bus clear: clock SCL until the slave lets go of SDA (at most 9 -- one byte
// plus its ACK), then STOP. Busy-waits only, so it's safe anywhere. Leaves both
// pins as SIO inputs; the caller hands them back to the I2C block.
static i2c_bus_state_t i2c_recover_bus(uint sda_pin, uint scl_pin) {
    gpio_init(sda_pin);   // SIO, input, output latch 0
    gpio_init(scl_pin);
    gpio_pull_up(sda_pin);
    gpio_pull_up(scl_pin);
    busy_wait_us(5);
    const bool was_stuck = !gpio_get(sda_pin) || !gpio_get(scl_pin);

    for (int i = 0; i < I2C_RECOVERY_CLOCKS && !gpio_get(sda_pin); i++) {
        i2c_line_low(scl_pin);
        busy_wait_us(5);
        i2c_line_release(scl_pin);
        for (int t = 0; t < 1000 && !gpio_get(scl_pin); t++) busy_wait_us(1);   // clock stretch
        busy_wait_us(5);
    }

    // STOP: SDA rises while SCL is high.
    i2c_line_low(scl_pin);     busy_wait_us(5);
    i2c_line_low(sda_pin);     busy_wait_us(5);
    i2c_line_release(scl_pin); busy_wait_us(5);
    i2c_line_release(sda_pin); busy_wait_us(5);

    if (!gpio_get(sda_pin) || !gpio_get(scl_pin)) return I2C_BUS_STILL_STUCK;
    return was_stuck ? I2C_BUS_CLEARED : I2C_BUS_FREE;
}

static void i2c1_attach_pins(void) {
    gpio_set_function(GPIO_I2C1_SDA, GPIO_FUNC_I2C);
    gpio_set_function(GPIO_I2C1_SCL, GPIO_FUNC_I2C);
    gpio_pull_up(GPIO_I2C1_SDA);
    gpio_pull_up(GPIO_I2C1_SCL);
}

i2c_bus_state_t g_i2c_boot_bus = I2C_BUS_FREE;   // for boot_log_flush()
uint32_t g_i2c_bus_recoveries = 0;               // runtime clears since boot

// The FIRST time this run a slave held the bus after init_i2c(): which boot step
// was running, which line was down, and whether the bus clear freed it. This is
// the evidence boot_log_flush() is after -- the cold-boot hang has the bus going
// dead right after the AUDIO_EN rail (DAC DVDD + its RESET) comes up.
#define I2C_HELD_SDA 0x01u
#define I2C_HELD_SCL 0x02u
uint8_t         g_i2c_held_stage  = BS_NONE;   // BS_NONE = never held
uint8_t         g_i2c_held_lines  = 0;         // I2C_HELD_*, sampled before the clear
i2c_bus_state_t g_i2c_held_result = I2C_BUS_FREE;
uint32_t        g_i2c_held_count  = 0;         // every time a line was found held

static inline uint8_t i2c1_held_lines(void) {
    return (gpio_get(GPIO_I2C1_SDA) ? 0 : I2C_HELD_SDA) | (gpio_get(GPIO_I2C1_SCL) ? 0 : I2C_HELD_SCL);
}

// Bus clear, recording the first occurrence. No printf: transfers can run from
// IRQ context at runtime, and boot_log_flush() reports it anyway.
static void i2c1_clear_held(uint8_t lines) {
    const i2c_bus_state_t r = i2c_recover_bus(GPIO_I2C1_SDA, GPIO_I2C1_SCL);
    if (r != I2C_BUS_FREE) g_i2c_bus_recoveries++;
    if (g_i2c_held_count++ == 0) {
        g_i2c_held_stage  = boot_stage_current();
        g_i2c_held_lines  = lines;
        g_i2c_held_result = r;
    }
}

// After a failed transfer: if a slave is holding a line, clear the bus; after a
// timeout, also restart the controller (it can still be mid-transfer). A plain
// NACK -- a device that isn't there -- leaves both lines high and costs nothing.
static void i2c1_unstick(int result) {
    const uint8_t held = i2c1_held_lines();
    if (!held && result != PICO_ERROR_TIMEOUT) return;
    if (held) i2c1_clear_held(held);
    i2c_init(i2c1, I2C1_BAUD_HZ);
    i2c1_attach_pins();
}

// Idle-bus check with no transfer: both lines must be high between transfers, so
// a low one is a slave holding it. For right after a rail switches on, so a
// device that powers up holding the bus is caught (and named) at that step
// rather than at whichever transfer happens to fail next.
static void i2c1_check_idle(void) {
    const uint8_t held = i2c1_held_lines();
    if (!held) return;
    i2c1_clear_held(held);
    i2c_init(i2c1, I2C1_BAUD_HZ);
    i2c1_attach_pins();
}

int i2c_bounded_write_to(i2c_inst_t *i2c, uint8_t addr, const uint8_t *src, size_t len, bool nostop, uint32_t timeout_us) {
    const int r = i2c_write_timeout_us(i2c, addr, src, len, nostop, timeout_us);
    if (r < 0 && i2c == i2c1) i2c1_unstick(r);
    return r;
}

int i2c_bounded_read_to(i2c_inst_t *i2c, uint8_t addr, uint8_t *dst, size_t len, bool nostop, uint32_t timeout_us) {
    const int r = i2c_read_timeout_us(i2c, addr, dst, len, nostop, timeout_us);
    if (r < 0 && i2c == i2c1) i2c1_unstick(r);
    return r;
}

int i2c_bounded_write(i2c_inst_t *i2c, uint8_t addr, const uint8_t *src, size_t len, bool nostop) {
    return i2c_bounded_write_to(i2c, addr, src, len, nostop, I2C_XFER_TIMEOUT_US);
}

int i2c_bounded_read(i2c_inst_t *i2c, uint8_t addr, uint8_t *dst, size_t len, bool nostop) {
    return i2c_bounded_read_to(i2c, addr, dst, len, nostop, I2C_XFER_TIMEOUT_US);
}

// Every i2c_*_blocking() call from here on -- this file, battery.h, audio.h,
// rtc.h, imu.h, all in this one translation unit -- becomes bounded. Variadic
// on purpose: several callers pass compound literals, whose braces don't
// protect their commas from the preprocessor. Same return contract as the SDK
// (byte count, or negative), so no caller changes.
#define i2c_write_blocking(...) i2c_bounded_write(__VA_ARGS__)
#define i2c_read_blocking(...)  i2c_bounded_read(__VA_ARGS__)

void init_i2c() {
    // Every boot, before the first transfer: a watchdog reset leaves every
    // slave powered, so one stuck mid-byte is still stuck here.
    g_i2c_boot_bus = i2c_recover_bus(GPIO_I2C1_SDA, GPIO_I2C1_SCL);
    i2c1_attach_pins();

    sleep_us(100);

    i2c_init(IOX_I2C_PORT, I2C1_BAUD_HZ); // 400 kHz

    sleep_ms(1);
    if (g_i2c_boot_bus != I2C_BUS_FREE)
        printf("[I2C] bus was stuck at boot: %s\n",
               g_i2c_boot_bus == I2C_BUS_CLEARED ? "cleared" : "STILL STUCK (SCL held?)");
}

// Waits until the I2C bus is idle and optionally checks if a device ACKs.
// Returns true if ready, false if timeout.
bool i2c_wait_ready(i2c_inst_t *i2c, uint8_t dev_addr, uint32_t timeout_ms) {
    absolute_time_t start_time = get_absolute_time();
    
    while (true) {
        // 1. Check if master is active
        if (!(i2c_get_hw(i2c)->status & I2C_IC_STATUS_MST_ACTIVITY_BITS)) {
            // Bus is idle, now check device if address is provided
            if (dev_addr != 0xFF) {
                int ret = i2c_write_blocking(i2c, dev_addr, NULL, 0, false);
                if (ret >= 0) {
                    printf("I2C device 0x%02X is ready\n", dev_addr);
                    return true; // Device responded
                }
            } else {
                printf("I2C bus idle\n");
                return true; // Bus idle, no device check requested
            }
        }

        // Timeout
        if (absolute_time_diff_us(start_time, get_absolute_time()) > timeout_ms * 1000) {
            printf("I2C wait timeout\n");
            return false;
        }

        sleep_ms(1); // Small delay to avoid tight loop
    }
}

// MARK: - Boolean variables for IO Expander pins
bool b_a_state = 0;
bool b_b_state = 0;
bool b_up_state = 0;
bool b_down_state = 0;
bool b_left_state = 0;
bool b_right_state = 0;
bool b_start_state = 0;
bool dvi_detect_state = 0;

bool sd_cs_state = 0;
bool lcd_ncs_state = 1;
bool esp_ncs_state = 1;
bool lcd_rst_state = 0;
bool esp_en_state = 0;
bool audio_en_state = 0;
#if ENABLE_ESP
// New HW: IOX P16 is the ESP boot/event-line pin (see IOX_ESP_BOOT), so make the
// ESP-role name the REAL storage. sd_nen_state is kept as a fallback alias so the
// shared Port1 state machine (get_iox_port_states(1), the `case IOX_SD_nEN:`
// switches) and any older-HW paths keep compiling verbatim. Older non-ESP HW,
// where P16 really is SD_nEN, uses sd_nen_state as the real variable (#else).
bool esp_boot_state = 1;
#define sd_nen_state esp_boot_state
#else
bool sd_nen_state = 1;
#endif
bool accessory_ncs_state = 0;

// MARK: - IOX REGS
#define IOX_I2C_ADDR 0x20
const uint8_t IOX_INPUT_0_REG = 0x00;
const uint8_t IOX_INPUT_1_REG = 0x01;
const uint8_t IOX_OUTPUT_0_REG = 0x02;
const uint8_t IOX_OUTPUT_1_REG = 0x03;
const uint8_t IOX_POLARITY_0_REG = 0x04;
const uint8_t IOX_POLARITY_1_REG = 0x05;
const uint8_t IOX_CONFIG_0_REG = 0x06;
const uint8_t IOX_CONFIG_1_REG = 0x07;

// MARK: - Function declarations
void config_iox_port(bool port, uint8_t config_data);
void config_iox_ports();
void read_io_expander_states(int8_t port);
void write_io_polarity(bool port, uint8_t polarity_data);
void write_io_expander_states(bool port, uint8_t data);
void write_iox_port1(int8_t new_sd_cs_state, int8_t new_lcd_ncs_state, int8_t new_esp_ncs_state, int8_t new_lcd_rst_state, int8_t new_esp_en_state, int8_t new_audio_en_state, int8_t new_sd_nen_state, int8_t new_accessory_ncs_state);
bool gpio_read(uint8_t gpio_num);
bool iox_state_lookup(uint8_t gpio_num);
void iox_state_set(uint8_t gpio_num, bool value);
uint8_t get_iox_port_states(bool port);

// One TCA9535 register write, retried once: a failed transfer has already had
// the bus cleared and the controller restarted by i2c_bounded_write(), so the
// second try is on a fresh bus. Dropping it instead would leave a rail or chip
// select where it was while the shadow says otherwise.
static bool iox_write_reg(uint8_t reg, uint8_t value) {
    const uint8_t buf[2] = {reg, value};
    for (int attempt = 0; attempt < 2; attempt++)
        if (i2c_write_blocking(IOX_I2C_PORT, IOX_I2C_ADDR, buf, 2, false) == 2) return true;
    return false;
}

void config_iox_port(bool port, uint8_t config_data) {
    iox_write_reg((port == 0) ? IOX_CONFIG_0_REG : IOX_CONFIG_1_REG, config_data);
}

// Configures pins as I/O and sets default values.
void config_iox_ports() {
    gpio_init(GPIO_IOX_nINT);
    gpio_set_dir(GPIO_IOX_nINT, GPIO_IN);

    // Port 0: all inputs (buttons and DVI detect)
    config_iox_port(0, 0b11111111);
    // Port 1: outputs (SD, LCD, ESP, Audio control signals); P17 direction is
    // board-dependent (see IOX_PORT1_CONFIG / BOARD_HAS_ACCESSORY).
    config_iox_port(1, IOX_PORT1_CONFIG);

    // Initialize IOX outputs to defaults. The P17 value here is ignored by the
    // IOX unless BOARD_HAS_ACCESSORY made it an output — writing the output
    // register of an input pin is harmless.
    write_iox_port1(0, 1, 1, 0, 0, 0, 1, 1);

    sleep_ms(1);
    // clear any interrupt states
    read_io_expander_states(2);
}

// port: 0 or 1, or 2 for both
void read_io_expander_states(int8_t port) {
    if (port > 2 || port < 0) return;
    if (port == 2) {
        read_io_expander_states(0);
        read_io_expander_states(1);
        return;
    }

    uint8_t read_buffer = 0;
    uint8_t reg = (port == 0) ? IOX_INPUT_0_REG : IOX_INPUT_1_REG;

    // A failed read keeps the last good states. Decoding the untouched 0 instead
    // reads as every button held (active-low) on Port0, and on Port1 zeroes every
    // output shadow, so the next Port1 write would pull LCD_nRST low, drop
    // AUDIO_EN and power the SD card.
    if (i2c_write_blocking(IOX_I2C_PORT, IOX_I2C_ADDR, &reg, 1, true) != 1 ||
        i2c_read_blocking(IOX_I2C_PORT, IOX_I2C_ADDR, &read_buffer, 1, false) != 1)
        return;

    if (port == 0) {
        b_a_state        = read_buffer & (1 << (IOX_B_A - 48));
        b_b_state        = read_buffer & (1 << (IOX_B_B - 48));
        b_up_state       = read_buffer & (1 << (IOX_B_UP - 48));
        b_down_state     = read_buffer & (1 << (IOX_B_DOWN - 48));
        b_left_state     = read_buffer & (1 << (IOX_B_LEFT - 48));
        b_right_state    = read_buffer & (1 << (IOX_B_RIGHT - 48));
        b_start_state    = read_buffer & (1 << (IOX_B_START - 48));
        dvi_detect_state = read_buffer & (1 << (IOX_DVI_DETECT - 48));
    } else {
        // Port1 register bit = pin offset above Port1's lowest pin (IOX_SD_CS),
        // matching get_iox_port_states(1)'s packing. (Using `IOX_x - 48` here is
        // wrong: those are 10..17, and read_buffer is a uint8_t, so `1<<10`+ is
        // always masked to 0 — every Port1 read silently returned 0.)
        // Back to the logical "1 = selected" on a board with SD_nCS (board_rev.h).
        sd_cs_state      = ((read_buffer & (1 << (IOX_SD_CS    - IOX_SD_CS))) != 0) ^ BOARD_SD_nCS;
        lcd_ncs_state    = read_buffer & (1 << (IOX_LCD_nCS    - IOX_SD_CS));
        esp_ncs_state    = read_buffer & (1 << (IOX_ESP_nCS    - IOX_SD_CS));
        lcd_rst_state    = read_buffer & (1 << (IOX_LCD_nRST   - IOX_SD_CS));
        esp_en_state     = read_buffer & (1 << (IOX_ESP_EN     - IOX_SD_CS));
        audio_en_state   = read_buffer & (1 << (IOX_AUDIO_EN   - IOX_SD_CS));
        sd_nen_state     = read_buffer & (1 << (IOX_SD_nEN     - IOX_SD_CS));
        accessory_ncs_state = read_buffer & (1 << (IOX_ACCESSORY_nCS - IOX_SD_CS));
    }
}

// Clear a Port1-SOURCED nINT latch.
//
// The IOX only deasserts nINT when the port that CHANGED is read, so a Port1
// input transition that nobody reads latches the line low FOREVER. P17 is an
// input on boards without an accessory (see IOX_PORT1_CONFIG), and with
// ENABLE_ESP off no app-loop code reads Port1 at all — so one transition on it
// (floating pin, card-detect switch, IMU INT) permanently pins nINT. That in
// turn permanently bypasses the music loop's 10ms controls guard, which starves
// lv_tick_inc() of whole milliseconds and halves the UI refresh rate. This never
// showed up on the ESP board because esp_event_poll() reads Port1 on every
// button press and clears the latch as a side effect.
//
// Deliberately does NOT go through read_io_expander_states(1): that assigns the
// Port1 OUTPUT shadows (SD/LCD/audio enables, chip selects) from read-back pin
// levels, and a loaded or contended pin would then corrupt the next composed
// Port1 write. We only need the register READ itself to clear the latch, so the
// value is discarded.
void iox_clear_port1_latch(void) {
    uint8_t reg = IOX_INPUT_1_REG, discard = 0;
    i2c_write_blocking(IOX_I2C_PORT, IOX_I2C_ADDR, &reg, 1, true);
    i2c_read_blocking(IOX_I2C_PORT, IOX_I2C_ADDR, &discard, 1, false);
    (void)discard;
}

#if ENABLE_ESP
// MARK: - ESP event line (Phase A doorbell)
// The ESP drives its GPIO0 (wired to IOX P16 == IOX_ESP_BOOT, Port1 bit6). After
// ESP bring-up/flashing is done we flip that pin from OUTPUT (its boot strap) to
// INPUT so the ESP can use it as an ESP->RP2350 event line. A toggle on the pin
// trips the IOX nINT; servicing it requires READING the IOX (the only thing that
// clears nINT), specifically Port1 for this pin. We edge-detect P16 as "the ESP
// wants attention" and (later) query the detail over the UART link.
bool          g_esp_event_line_enabled = false;
bool          g_esp_event_last         = true;   // last-seen P16 level (idle high)
volatile bool g_esp_event_pending      = false;  // set on an edge; consumer clears

// Flip IOX P16 to INPUT so the ESP can drive it as the event line. Call ONCE,
// only after all ESP strap/flashing use of P16 is finished.
void esp_event_line_enable(void) {
    // Port1: bit6 (P16) input for the event line, on top of the board's base
    // config so P17's direction is preserved rather than reset to output.
    config_iox_port(1, IOX_PORT1_CONFIG | 0b01000000);
    read_io_expander_states(1);               // baseline read + clear Port1 nINT
    g_esp_event_last = esp_boot_state;         // P16 level (== sd_nen_state alias)
    g_esp_event_line_enabled = true;
}

// Service the ESP event line: read Port1 (clears a Port1-sourced nINT, since the
// nINT only clears by reading the IOX) and edge-detect P16. Returns true (and
// sets g_esp_event_pending) on a NEW edge. Cheap (one I2C read); safe to call
// from any app loop, ideally only when nINT is asserted.
bool esp_event_poll(void) {
    if (!g_esp_event_line_enabled) return false;
    read_io_expander_states(1);               // updates the Port1 shadows
    bool now = esp_boot_state;                 // P16 level (== sd_nen_state alias)
    if (now != g_esp_event_last) {
        g_esp_event_last    = now;
        g_esp_event_pending = true;
        return true;
    }
    return false;
}
#endif // ENABLE_ESP

void write_io_polarity(bool port, uint8_t polarity_data) {
    iox_write_reg((port == 0) ? IOX_POLARITY_0_REG : IOX_POLARITY_1_REG, polarity_data);
}

// Writes are always the whole port from the shadows, so if even the retry fails
// the next successful write of that port still lands every pin where it belongs.
void write_io_expander_states(bool port, uint8_t data) {
    iox_write_reg((port == 0) ? IOX_OUTPUT_0_REG : IOX_OUTPUT_1_REG, data);
}

#define NO_UPDATE -1
void write_iox_port0(int8_t new_dvi_detect_state, int8_t new_b_start_state, int8_t new_b_right_state, int8_t new_b_left_state, int8_t new_b_down_state, int8_t new_b_up_state, int8_t new_b_b_state, int8_t new_b_a_state) {
    if (new_dvi_detect_state != NO_UPDATE) dvi_detect_state = new_dvi_detect_state;
    if (new_b_start_state != NO_UPDATE) b_start_state = new_b_start_state;
    if (new_b_right_state != NO_UPDATE) b_right_state = new_b_right_state;
    if (new_b_left_state != NO_UPDATE) b_left_state = new_b_left_state;
    if (new_b_down_state != NO_UPDATE) b_down_state = new_b_down_state;
    if (new_b_up_state != NO_UPDATE) b_up_state = new_b_up_state;
    if (new_b_b_state != NO_UPDATE) b_b_state = new_b_b_state;
    if (new_b_a_state != NO_UPDATE) b_a_state = new_b_a_state;

    uint8_t states = get_iox_port_states(0);
    write_io_expander_states(0, states);
}

// When IOX_AUDIO_EN last went 0 -> 1. The DAC's RESET is released by that rail's
// LDO power-good (plus an RC), so setup_dac() waits out DAC_POWERUP_MS from here
// before its first write. Kept here rather than at each caller so every path
// that brings the rail up is covered.
uint64_t g_audio_en_rise_us = 0;

static inline void note_audio_en(bool value) {
    if (value && !audio_en_state) g_audio_en_rise_us = time_us_64();
}

void write_iox_port1(int8_t new_sd_cs_state, int8_t new_lcd_ncs_state, int8_t new_esp_ncs_state, int8_t new_lcd_rst_state, int8_t new_esp_en_state, int8_t new_audio_en_state, int8_t new_sd_nen_state, int8_t new_accessory_ncs_state) {
    if (new_audio_en_state != NO_UPDATE) note_audio_en(new_audio_en_state);
    if (new_sd_cs_state != NO_UPDATE) sd_cs_state = new_sd_cs_state;
    if (new_lcd_ncs_state != NO_UPDATE) lcd_ncs_state = new_lcd_ncs_state;
    if (new_esp_ncs_state != NO_UPDATE) esp_ncs_state = new_esp_ncs_state;
    if (new_lcd_rst_state != NO_UPDATE) lcd_rst_state = new_lcd_rst_state;
    if (new_esp_en_state != NO_UPDATE) esp_en_state = new_esp_en_state;
    if (new_audio_en_state != NO_UPDATE) audio_en_state = new_audio_en_state;
    if (new_sd_nen_state != NO_UPDATE) sd_nen_state = new_sd_nen_state;
    if (new_accessory_ncs_state != NO_UPDATE) accessory_ncs_state = new_accessory_ncs_state;

    uint8_t states = get_iox_port_states(1);
    write_io_expander_states(1, states);
}

bool gpio_read(uint8_t gpio_num) {
    if (gpio_num < 48) {
        return gpio_get(gpio_num);
    } else {
        return iox_state_lookup(gpio_num);
    }
}

void gpio_write(uint8_t gpio_num, bool value) {
    if (gpio_num < 48) {
        gpio_put(gpio_num, value);
    } else {
        if (gpio_num == IOX_AUDIO_EN) note_audio_en(value);
        iox_state_set(gpio_num, value);
        uint8_t pin = gpio_num - 48;
        bool port = (pin >= 10);  // pins 48-57 port0, 58+ port1
        uint8_t states = get_iox_port_states(port);
        write_io_expander_states(port, states);
    }
}

bool iox_state_lookup(uint8_t gpio_num) {
    switch (gpio_num) {
        case IOX_B_A:        return b_a_state;
        case IOX_B_B:        return b_b_state;
        case IOX_B_UP:       return b_up_state;
        case IOX_B_DOWN:     return b_down_state;
        case IOX_B_LEFT:     return b_left_state;
        case IOX_B_RIGHT:    return b_right_state;
        case IOX_B_START:    return b_start_state;
        case IOX_DVI_DETECT: return dvi_detect_state;

        case IOX_SD_CS:     return sd_cs_state;
        case IOX_LCD_nCS:    return lcd_ncs_state;
        case IOX_ESP_nCS:    return esp_ncs_state;
        case IOX_LCD_nRST:   return lcd_rst_state;
        case IOX_ESP_EN:     return esp_en_state;
        case IOX_AUDIO_EN:   return audio_en_state;
        case IOX_SD_nEN:     return sd_nen_state;
        case IOX_ACCESSORY_nCS: return accessory_ncs_state;

        default:
            printf("Invalid GPIO pin\n");
            return false;
    }
}

void iox_state_set(uint8_t gpio_num, bool value) {
    switch (gpio_num) {
        case IOX_B_A:        b_a_state = value; break;
        case IOX_B_B:        b_b_state = value; break;
        case IOX_B_UP:       b_up_state = value; break;
        case IOX_B_DOWN:     b_down_state = value; break;
        case IOX_B_LEFT:     b_left_state = value; break;
        case IOX_B_RIGHT:    b_right_state = value; break;
        case IOX_B_START:    b_start_state = value; break;
        case IOX_DVI_DETECT: dvi_detect_state = value; break;

        case IOX_SD_CS:     sd_cs_state = value; break;
        case IOX_LCD_nCS:    lcd_ncs_state = value; break;
        case IOX_ESP_nCS:    esp_ncs_state = value; break;
        case IOX_LCD_nRST:   lcd_rst_state = value; break;
        case IOX_ESP_EN:     esp_en_state = value; break;
        case IOX_AUDIO_EN:   audio_en_state = value; break;
        case IOX_SD_nEN:     sd_nen_state = value; break;
        case IOX_ACCESSORY_nCS: accessory_ncs_state = value; break;

        default:
            printf("Invalid GPIO pin\n");
            break;
    }
}

uint8_t get_iox_port_states(bool port) {
    if (port == 0) {
        return (dvi_detect_state << 7) |
               (b_start_state << 6) |
               (b_right_state << 5) |
               (b_left_state << 4) |
               (b_down_state << 3) |
               (b_up_state << 2) |
               (b_b_state << 1) |
               (b_a_state << 0);
    } else {
        return (accessory_ncs_state << 7) |
               (sd_nen_state << 6) |
               (audio_en_state << 5) |
               (esp_en_state << 4) |
               (lcd_rst_state << 3) |
               (esp_ncs_state << 2) |
               (lcd_ncs_state << 1) |
               // sd_cs_state is logical "1 = selected"; on a board with SD_nCS
               // (board_rev.h) the pin itself is the card's active-low nCS.
               ((sd_cs_state ^ BOARD_SD_nCS) << 0);
    }
}

// MARK: - ADC
// Function to initialize the ADC
void init_adc(uint8_t adc_gpio) {
    // Initialize ADC hardware
    adc_init();

    // Map GPIO 40-47 to ADC inputs 0-7
    switch (adc_gpio) {
        case 40: adc_gpio_init(adc_gpio); adc_select_input(0); break;  // GPIO 40 corresponds to ADC0
        case 41: adc_gpio_init(adc_gpio); adc_select_input(1); break;  // GPIO 41 corresponds to ADC1
        case 42: adc_gpio_init(adc_gpio); adc_select_input(2); break;  // GPIO 42 corresponds to ADC2
        case 43: adc_gpio_init(adc_gpio); adc_select_input(3); break;  // GPIO 43 corresponds to ADC3
        case 44: adc_gpio_init(adc_gpio); adc_select_input(4); break;  // GPIO 44 corresponds to ADC4
        case 45: adc_gpio_init(adc_gpio); adc_select_input(5); break;  // GPIO 45 corresponds to ADC5
        case 46: adc_gpio_init(adc_gpio); adc_select_input(6); break;  // GPIO 46 corresponds to ADC6
        case 47: adc_gpio_init(adc_gpio); adc_select_input(7); break;  // GPIO 47 corresponds to ADC7
        default:
            printf("Invalid ADC GPIO. Supported GPIOs: 40, 41, 42, 43, 44, 45, 46, 47\n");
            return;
    }
}

// Function to read ADC value
uint16_t read_adc() {
    return adc_read(); // Reads raw 12-bit ADC value (0-4095)
}

// Build a bitmask of "pressed" buttons on the IO expander.
// Assumes your IOX buttons are active-low and readable via gpio_read(IOX_B_...).
// Add/remove buttons to match your design.
static inline uint32_t iox_pressed_mask_now(void) {
    uint32_t m = 0;

    // Example mapping (edit to your actual IOX button defines)
    // "pressed" = !gpio_read(...)
    if (!gpio_read(IOX_B_A))        m |= (1u << 0);
    if (!gpio_read(IOX_B_B))        m |= (1u << 1);
    if (!gpio_read(IOX_B_UP))       m |= (1u << 2);
    if (!gpio_read(IOX_B_DOWN))     m |= (1u << 3);
    if (!gpio_read(IOX_B_LEFT))     m |= (1u << 4);
    if (!gpio_read(IOX_B_RIGHT))    m |= (1u << 5);
    if (!gpio_read(IOX_B_START))    m |= (1u << 6);
    if (!gpio_read(IOX_DVI_DETECT)) m |= (1u << 7);

    return m;
}

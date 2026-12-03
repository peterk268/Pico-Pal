// MARK: - Monitor

#define BAT_MONITOR_I2C_ADDR 0b1010101

void sleep_device();


// Address in SRAM to store a flag
#define REBOOT_FLAG_ADDRESS ((uint32_t *)0x20041FFC) // Last SRAM address

// Function to read a 16-bit register
uint16_t read_register(uint8_t reg) {
    uint8_t buffer[2] = {0};
    
    // Write the register address
    i2c_write_blocking(BAT_MONITOR_I2C_PORT, BAT_MONITOR_I2C_ADDR, &reg, 1, true);
    
    // Read 2 bytes from the register
    i2c_read_blocking(BAT_MONITOR_I2C_PORT, BAT_MONITOR_I2C_ADDR, buffer, 2, false);
    
    // Combine high and low bytes into a 16-bit value
    return (buffer[1] << 8) | buffer[0];
}

uint8_t read_register_8(uint8_t reg) {
    uint8_t val;

    // Write the register address (no stop)
    i2c_write_blocking(BAT_MONITOR_I2C_PORT, BAT_MONITOR_I2C_ADDR, &reg, 1, true);

    // Read 1 byte from the register
    i2c_read_blocking(BAT_MONITOR_I2C_PORT, BAT_MONITOR_I2C_ADDR, &val, 1, false);

    return val;
}


uint16_t read_voltage_mV() {
    return read_register(0x04);
}

uint16_t get_remaining_bat_capacity_mAh() {
    return read_register(0x0C);
}

uint16_t get_full_bat_capacity_mAh() {
    return read_register(0x0E);
}

int16_t get_average_current_mA() {
    return read_register(0x10);
}

// --- Rolling current-draw average ---------------------------------------
// The gauge's AverageCurrent register swings hard on whatever the board happened
// to be doing during that one read (an SD burst, a scanline DMA, an LED ramp), so
// the Time & Battery page averages the last CURRENT_HIST_LEN DISCHARGE samples
// instead of showing whichever single sample it caught. Fed from
// process_bat_percent, i.e. one sample per BATTERY_TIMER_INTERVAL_MS, so the ring
// is a window over real elapsed time -- what the board has actually been drawing
// for the last ~100s, whatever it was doing during them.
//
// Used once CURRENT_HIST_MIN samples exist; before that -- and any time we are
// CHARGING -- the live reading is shown instead, since while plugged in you want
// to watch the charge current react, not a smoothed version of it lagging behind.
// Plugging in also CLEARS the ring, so positive charge current can never mix into
// a discharge average and read wildly optimistic for the first minute after you
// unplug. Whole feature compiles out when AVG_CURRENT_DRAW is 0.
#if AVG_CURRENT_DRAW
#define CURRENT_HIST_LEN 10   // ~100s of wall clock at a 10s sample interval
#define CURRENT_HIST_MIN  5   // samples needed before the average is trusted

static int16_t g_current_hist[CURRENT_HIST_LEN];
static uint8_t g_current_hist_count = 0;
static uint8_t g_current_hist_head  = 0;

void record_current_sample(int16_t mA) {
    if (mA >= 0) {   // charging (see is_charging) -- drop the discharge history
        g_current_hist_count = g_current_hist_head = 0;
        return;
    }
    g_current_hist[g_current_hist_head] = mA;
    g_current_hist_head = (g_current_hist_head + 1) % CURRENT_HIST_LEN;
    if (g_current_hist_count < CURRENT_HIST_LEN) g_current_hist_count++;
}
#endif

// Average of the recorded DISCHARGE samples once CURRENT_HIST_MIN of them exist;
// the live instantaneous reading while charging or while the ring is still filling.
int16_t get_smoothed_current_mA() {
#if AVG_CURRENT_DRAW
    int16_t live = get_average_current_mA();
    if (live >= 0) return live;                        // charging -> instantaneous
    if (g_current_hist_count < CURRENT_HIST_MIN) return live;
    int32_t sum = 0;
    for (uint8_t i = 0; i < g_current_hist_count; i++) sum += g_current_hist[i];
    return (int16_t)(sum / g_current_hist_count);
#else
    return get_average_current_mA();
#endif
}

uint16_t get_bat_charge_percent() {
    return read_register(0x1C);
}

// bool is_charging() {
//     get_average_current_mA() < 0;
// }

bool is_charging(int16_t current_mA) {
    return current_mA >= 0;
}
void shutdown_peripherals(bool keep_i2c);

// --- Configurable parameters ---
// Warning threshold. Was 20, but 20->10% is ~2.5h of play on this pack, so the
// flash ran for hours while there was plenty left.
#define LOW_POWER_THRESHOLD      10

// Shut down at the gauge's OWN 0%, not at a percentage above it. Verified against
// the BQ27427 TRM (SLUUCD5B, rev June 2026) -- section refs below are to it.
//
// The part is Impedance Track: StateOfCharge (0x1C) is RemainingCapacity over
// FullChargeCapacity, and RemainingCapacity is the charge it predicts can still
// be drawn BEFORE the pack reaches Terminate Voltage at the present load and
// temperature (7.4.2.3.6). Its 0% therefore already means "about to reach the
// configured floor", not "cell is flat" -- the protective reserve lives inside
// the gauge. Cutting at 5% stacked a second reserve on the first and gave away
// ~75mAh of the 1500mAh pack for margin that already existed.
//
// Three TRM facts this rests on:
//  - Terminate Voltage is State subclass 82, offset 10, default 3200mV. Block 0
//    covers offsets 0..31, so it reads at 0x4A(MSB)/0x4B(LSB) -- same window
//    set_design_capacity() already uses for offset 6. config_battery_monitor()
//    never writes it, so 3200mV is what we are actually running.
//  - SoC hits 0% at Terminate Voltage + Delta Voltage, where Delta Voltage
//    (offset 29 -> 0x5D/0x5E) is the load-spike margin the gauge LEARNS from this
//    board and adds automatically (7.4.2.3.15). That is what covers the save-state
//    SD burst on the shutdown path. Caveat: it defaults to 1mV and only updates
//    after a >=500s discharge ends, capped at Max Delta Voltage (200mV) -- so on a
//    freshly configured gauge the spike margin is not there yet, it accrues.
//  - TermV Valid t (IT Cfg, offset 78, default 2s): a dip below Terminate Voltage
//    lasting 2s FORCES SoC to zero regardless of the prediction. So 0% already
//    means "predicted terminate, or actually sagged to 3200mV" -- the gauge is not
//    purely trusting its own model here.
//
// Reserve Cap-mAh (offset 3) defaults to 0 and is ignored anyway at the default
// Load Mode, so there is no hidden post-zero buffer to lean on.
#define CRITICAL_SHUTDOWN_THRESH 0   // Shutdown threshold (gauge 0% == terminate voltage)
#define RECOVERY_THRESHOLD       3   // Recovery threshold

// Hard brownout backstop, OR'd with the percent rule -- it used to be AND'ed,
// where it could never actually bind: a pack at 5% SoC is far below 3700mV
// anyway, so the old rule was a pure percent cut with a dead voltage term. Now
// that the percent side trusts the gauge completely, this is the one check that
// does NOT, and it is what catches a gauge that has lost its learning and is
// still reporting charge into a collapsing pack.
//
// Sits just below the gauge's 3200mV terminate so it is never the first to fire
// on a pack that is merely sagging. It is nowhere near a hardware limit: the
// TLV62595 runs to a 2.2V UVLO and goes 100% duty below roughly VOUT + IOUT *
// (26mR + inductor DCR), i.e. ~3.35V in, so under that the 3.3V rail simply
// tracks the pack down -- and every load on it is specced to 2.7V (DAC3101 AVDD
// 2.7V min, SD, PSRAM). The real hardware floor is the BQ25616 dropping BATFET at
// V_BAT_DPL, 2.18-2.62V. So if this ever false-trips there is room to lower it.
#define BATTERY_VOLTAGE_SHUTDOWN_mV 3150 // Voltage threshold for shutdown
#define BATTERY_VOLTAGE_RECOVER_mV  3300 // Hysteresis before the above un-latches

void write_cart_ram_file(struct gb_s *gb, bool hold_sd_busy);

// Estimate SoC from voltage (1S LiPo)
static uint16_t estimate_soc_from_voltage(uint16_t mV) {
    if (mV >= 4200) return 100;
    if (mV >= 4100) return 95;
    if (mV >= 4000) return 90;
    if (mV >= 3900) return 80;
    if (mV >= 3800) return 70;
    if (mV >= 3700) return 60;
    if (mV >= 3600) return 50;
    if (mV >= 3500) return 40;
    if (mV >= 3400) return 30;
    if (mV >= 3300) return 20;
    if (mV >= 3200) return 10;
    return 0;
}

bool gauge_is_learning(uint16_t voltage_mV, uint16_t reported_percent) {
    const uint16_t learning_voltage_threshold = 4100; // e.g., 4.1V
    const uint16_t zero_learning_voltage_threshold = 3100; // e.g., 3.1V

    // If gauge reports 100% but voltage is below threshold, it's likely still learning
    return (reported_percent == 100 && voltage_mV < learning_voltage_threshold) ||
           (reported_percent == 0 && voltage_mV > zero_learning_voltage_threshold);
}

uint16_t get_bat_charge_percent_with_learning(uint16_t voltage_mV, uint16_t reported_percent) {
    // Now that we fixed the cc gain issue, the battery monitor has gotten very accurate with percentages and has no need for this
#if BAT_HAS_PERCENT_ISSUES
    if (gauge_is_learning(voltage_mV, reported_percent)) {
        uint16_t percent = estimate_soc_from_voltage(voltage_mV);
        printf("Gauge learning detected. Estimated SoC: %d%%\n", percent);
        return percent;
    }
    return reported_percent;
#else
    return reported_percent;
#endif
}

// Does the status bar show its charging "+"? Not is_charging(), for two reasons.
//
// A 0mA reading never earns it. 0 normally means nothing is being drawn out of the
// pack, but the gauge's AverageCurrent register ALSO reads exactly 0 for the first
// seconds after boot, before it has accumulated any samples -- and that zero means
// "no data". One read cannot tell them apart, and the boot one was painting a "+"
// on an unplugged board at any charge level (seen at 91%). So the "+" takes real
// current going IN, nothing less.
//
// And 100% never shows it, at any current. A full pack is precisely where the two
// zeros are impossible to separate: "plugged in, charge finished" and "booted off
// the charger at full" both sit at 0mA at 100%, so any rule generous enough to
// light the "+" for the first would light it for the second. It is also the level
// where the "+" says least -- the percent already says the pack is done.
//
// is_charging() itself is left alone: the shutdown/recovery paths still treat 0 as
// charging, which is the conservative answer for them.
static bool bat_show_charging(int16_t current_mA, uint16_t percent) {
    return current_mA > 0 && percent < 100;
}

void dump_gauge_learning();

void process_bat_percent() {
    uint16_t percent = get_bat_charge_percent();
    int16_t current_mA = get_average_current_mA();
    uint16_t voltage_mV = read_voltage_mV();

#if BAT_GAUGE_LEARN_DUMP
    // Hold SELECT through a battery tick (up to BATTERY_TIMER_INTERVAL_MS) to
    // print the [GAUGE] dump. Fires once per hold. It runs here, not at boot,
    // because USB serial reconnects too late to catch boot output.
    static bool s_gauge_dump_held = false;
    bool sel_down = !gpio_get(GPIO_B_SELECT);   // direct GPIO, active-low
    if (sel_down && !s_gauge_dump_held) dump_gauge_learning();
    s_gauge_dump_held = sel_down;
#endif

#if AVG_CURRENT_DRAW
    record_current_sample(current_mA);
#endif

    printf("Battery Percent: %d, rem_cap: %d, full_cap: %d, current: %d, voltage: %d\n",
           percent, get_remaining_bat_capacity_mAh(), get_full_bat_capacity_mAh(), current_mA, voltage_mV);

    percent = get_bat_charge_percent_with_learning(voltage_mV, percent);

    // Publish the plug state for the status bar's "+" (see g_bat_charging). Keyed
    // to the post-learning percent, i.e. the number the bar actually prints.
    g_bat_charging = bat_show_charging(current_mA, percent);

    // --- Low-power warning ---
    if (percent <= LOW_POWER_THRESHOLD) {
        // step = flash phase advance per tick (see pwr_led_timer_callback):
        // higher = faster breathe. PWR_FLASH_PHASE_MAX(24) ticks at step=1.
        // Two gentle tiers only -- the old 0.16s strobe tier is gone.
        if (percent <= LOW_POWER_THRESHOLD / 2) {
            // 5% and below: quicker breathe (~0.48s per half-breathe)
            step = 2;
        } else {
            // 10-6%: slow breathe (~0.96s)
            step = 1;
        }
        if (!low_power) {
            low_power = true;
            if (!g_suppress_pwr_led_flash) {
                remove_pwr_led_flash();
                setup_pwr_led_flash(40); // Slow pulse for warning
            }
        }

    } else {
        // Battery above low-power warning
        if (low_power) {
            low_power = false;
            if (!g_suppress_pwr_led_flash) remove_pwr_led_flash();
        }
    }

    // --- Critical shutdown ---
    // Hoisted OUT of the low-power branch on purpose. The voltage term exists for
    // a gauge reporting a percent it has not earned, so it cannot sit inside a
    // branch gated on that same percent -- a gauge stuck at 40% while the pack
    // collapses would never have reached the old nested check.
    if (!is_charging(current_mA) &&
        (percent <= CRITICAL_SHUTDOWN_THRESH || voltage_mV <= BATTERY_VOLTAGE_SHUTDOWN_mV)) {
        if (!low_power_shutdown) {
            low_power_shutdown = true;
            // main loop handles saving
            // faster pulse seems to mess up w timings
            // remove_pwr_led_flash();
            // setup_pwr_led_flash(15); // Fast pulse for critical.. has watchdog
        }
    }

    // Battery recovering after critical shutdown.
    // Un-latching now needs the VOLTAGE back as well, not just the percent: a
    // latch caused by the backstop above happens during a current burst, and the
    // rail rebounds the moment that load goes away. Percent alone would clear the
    // latch, watchdog_reboot, draw hard again, sag again -- a boot loop on a pack
    // that really is empty. Charging still clears it immediately, as before.
    if (low_power_shutdown &&
        (is_charging(current_mA) ||
         (percent > RECOVERY_THRESHOLD && voltage_mV > BATTERY_VOLTAGE_RECOVER_mV))) {
        low_power_shutdown = false;
        watchdog_reboot(0, 0, 0); // Safe reset
    }

}

// Timer callback function
bool battery_timer_callback(repeating_timer_t *rt) {
    battery_task_flag = true;
    return true; // Return true to keep the timer running
}

void subcommand_control(uint16_t subcommand) {
    // Write two bytes (LSB first) to Control() register 0x00
    uint8_t data[3] = {0x00, (uint8_t)(subcommand & 0xFF), (uint8_t)(subcommand >> 8)};
    i2c_write_blocking(BAT_MONITOR_I2C_PORT, BAT_MONITOR_I2C_ADDR, data, 3, false);
}

void enable_bat_monitor_shutdown() {
    subcommand_control(0x001B);
}
void disable_bat_monitor_shutdown() {
    // needs to set GPOUT pin from low to high for 200µs to exit shutdown
    // no way of disabling shutdown after enabling it...

    // Unless if we hard reset?
}

void reset_bat_monitor() {
    subcommand_control(0x0041);
}
void soft_reset_bat_monitor() {
    subcommand_control(0x0042);
}

bool bq_is_sealed = false; 
void bq_unseal() {
    bq_is_sealed = false;
    if (!bq_is_sealed) {
        printf("Device already unsealed.\n");
        return;
    }
    subcommand_control(0x8000);
    subcommand_control(0x8000);
    printf("Device unsealed.\n");
    sleep_ms(5);

    subcommand_control(0xFFFF);
    subcommand_control(0xFFFF);
    sleep_ms(5);
    printf("Device in FULL ACCESS.\n");
}

void bq_seal() {
    bq_is_sealed = true;
    if (bq_is_sealed) {
        printf("Device already sealed.\n");
        return;
    }
    // === Seal the device ===
    subcommand_control(0x0020); // SEAL
    printf("Device sealed.\n");
    sleep_ms(10);
}

bool in_config = false; 
void enter_config() {
    if (in_config) {
        printf("Already in CONFIG UPDATE mode.\n");
        return;
    }
    watchdog_disable();

    // 0. UNSEAL + FULL ACCESS REQUIRED
    bq_unseal();

    // 1. SET_CFGUPDATE
    subcommand_control(0x0013);
    printf("SET_CFGUPDATE sent.\n");

    // 2. Poll Flags() until CFGUPMODE is active (bit4)
    sleep_ms(50);
    for (int i = 0; i < 50; i++) {
        uint16_t flags = read_register(0x06); // Flags()
        if (flags & (1 << 4)) {               // CFGUPMODE = bit 4
            printf("CFGUPMODE active.\n");
            in_config = true;
            break;
        }
        sleep_ms(20);
    }

    watchdog_enable(WATCHDOG_STARTUP_TIMEOUT_MS, true);

    return;
}

bool bq_needs_to_save = false;
void save_config() {
    if (!in_config) {
        printf("Not in CONFIG UPDATE mode. Cannot save config.\n");
        return;
    }

    sleep_ms(100);

    // SOFT RESET
    soft_reset_bat_monitor();
    printf("Soft reset sent.\n");

    // Poll Flags() until CFGUPMODE is inactive (bit4)
    sleep_ms(50);
    for (int i = 0; i < 50; i++) {
        uint16_t flags = read_register(0x06); // Flags()
        if (!(flags & (1 << 4))) {               // CFGUPMODE = bit 4
            printf("CFGUPMODE inactive.\n");
            in_config = false;
            break;
        }
        sleep_ms(20);
    }

    bq_seal();

    bq_needs_to_save = false;
}

void fix_cc_gain_sign_positive(void) {
    printf("\n--- Fixing CC_Gain Sign Bit (TI Direct Method) ---\n");

    // 3. Select Calibration subclass
    i2c_write_blocking(
        BAT_MONITOR_I2C_PORT, BAT_MONITOR_I2C_ADDR,
        (uint8_t[]){0x3E, 0x69, 0x00}, 3, false
    );
    printf("Calibration subclass 0x69 selected.\n");

    // 4. Read CC_Gain sign byte (direct)
    uint8_t sign = read_register_8(0x45);
    printf("Current sign: 0x%02X\n", sign);

    // 5. Read checksum (direct)
    uint8_t csum = read_register_8(0x60);
    printf("Current checksum: 0x%02X\n", csum);

    if ((sign & 0x80) == 0) {
        printf("Sign already positive.\n");
        return;
    }

    enter_config();

    uint8_t new_sign = sign & 0x7F;
    uint8_t new_csum = csum ^ 0x80;

    // 6. Write new sign (direct)
    i2c_write_blocking(
        BAT_MONITOR_I2C_PORT, BAT_MONITOR_I2C_ADDR,
        (uint8_t[]){0x45, new_sign}, 2, false
    );
    printf("Wrote new sign byte: 0x%02X\n", new_sign);

    // 7. Write new checksum (direct)
    i2c_write_blocking(
        BAT_MONITOR_I2C_PORT, BAT_MONITOR_I2C_ADDR,
        (uint8_t[]){0x60, new_csum}, 2, false
    );
    printf("Wrote new checksum: 0x%02X\n", new_csum);

    sleep_ms(10);

    bq_needs_to_save = true; 
}

void verify_cc_gain_sign() {
    // Verify
    uint8_t verify = read_register_8(0x45);
    printf("Verify sign byte: 0x%02X\n", verify);

    if ((verify & 0x80) == 0)
        printf("✅ CC_Gain sign fixed.\n");
    else
        printf("❌ CC_Gain sign still negative.\n");
}

const uint16_t new_chem_id = 0x1202; // ChemID 1202 (LiPo)
void change_bat_chem_to_lipo() {
    printf("\n--- Changing Chemistry to ChemID 0x%04X ---\n", new_chem_id);

    // === Step 1: Read current ChemID ===
    subcommand_control(0x0008);  // Read ChemID
    sleep_ms(10);
    uint16_t current_chem = read_register(0x00);
    printf("Current ChemID: 0x%04X\n", current_chem);

    if (current_chem == new_chem_id) {
        printf("Already set. Skipping chemistry update.\n");
        return;
    }

    enter_config();

    // === Step 4: Set CHEM ID to 0x1202 LiPo ===
    subcommand_control(0x0031); // SET_CHEM_ID

    sleep_ms(10);

    bq_needs_to_save = true; 
}

void verify_chem() {
    // === Step 6: Verify new ChemID ===
    subcommand_control(0x0008);
    sleep_ms(500);
    uint16_t verify = read_register(0x00);
    printf("New ChemID readback: 0x%04X\n", verify);

    if (verify == new_chem_id) {
        printf("Chemistry successfully changed to 0x%04X.\n", verify);
    } else {
        printf("ChemID mismatch. Expected 0x%04X but got 0x%04X.\n", new_chem_id, verify);
    }

}

void set_design_capacity(uint16_t cap_mah) {
    printf("\n--- Setting Design Capacity ---\n");

    // --- Step 1: Enable Block Data Control ---
    i2c_write_blocking(BAT_MONITOR_I2C_PORT, BAT_MONITOR_I2C_ADDR,
                       (uint8_t[]){0x61, 0x00}, 2, false);
    printf("Block data control enabled.\n");

    // --- Step 2: Select State subclass (0x52) ---
    i2c_write_blocking(BAT_MONITOR_I2C_PORT, BAT_MONITOR_I2C_ADDR,
                       (uint8_t[]){0x3E, 0x52}, 2, false);
    printf("Selected subclass 0x52.\n");

    // --- Step 3: Select block 0 ---
    i2c_write_blocking(BAT_MONITOR_I2C_PORT, BAT_MONITOR_I2C_ADDR,
                       (uint8_t[]){0x3F, 0x00}, 2, false);
    printf("Block 0 selected.\n");

    // --- Step 4: Read CURRENT values NOW (correct window) ---
    uint8_t cur_cap_msb    = read_register_8(0x46);
    uint8_t cur_cap_lsb    = read_register_8(0x47);
    uint8_t cur_energy_msb = read_register_8(0x48);
    uint8_t cur_energy_lsb = read_register_8(0x49);
    uint8_t cur_csum       = read_register_8(0x60);

    printf("Current Capacity: MSB=%02X LSB=%02X\n", cur_cap_msb, cur_cap_lsb);
    printf("Current Energy:   MSB=%02X LSB=%02X\n", cur_energy_msb, cur_energy_lsb);
    printf("Current checksum: 0x%02X\n", cur_csum);

    // --- Step 5: Compute new target values ---
    uint8_t new_cap_msb = (cap_mah >> 8) & 0xFF;
    uint8_t new_cap_lsb = cap_mah & 0xFF;

    uint16_t design_energy = (uint16_t)(cap_mah * 37 / 10);
    uint8_t new_eng_msb = (design_energy >> 8) & 0xFF;
    uint8_t new_eng_lsb = design_energy & 0xFF;

    // --- Step 6: Compute what checksum SHOULD BE ---
    uint16_t sum_old = cur_cap_msb + cur_cap_lsb + cur_energy_msb + cur_energy_lsb;
    uint16_t sum_new = new_cap_msb + new_cap_lsb + new_eng_msb + new_eng_lsb;

    uint8_t expected_csum =
        255 - ((255 - cur_csum - sum_old + sum_new) & 0xFF);

    // ✅ --- Step 7: Skip check — NOW it finally works ---
    if (cur_cap_msb == new_cap_msb &&
        cur_cap_lsb == new_cap_lsb &&
        cur_energy_msb == new_eng_msb &&
        cur_energy_lsb == new_eng_lsb &&
        cur_csum == expected_csum)
    {
        printf("Design capacity and energy already set. Skipping write.\n");
        return;
    }

    enter_config();

    printf("Updating capacity/energy values...\n");

    // --- Step 8: Write NEW capacity ---
    i2c_write_blocking(BAT_MONITOR_I2C_PORT, BAT_MONITOR_I2C_ADDR,
                       (uint8_t[]){0x46, new_cap_msb}, 2, false);
    i2c_write_blocking(BAT_MONITOR_I2C_PORT, BAT_MONITOR_I2C_ADDR,
                       (uint8_t[]){0x47, new_cap_lsb}, 2, false);

    printf("Wrote Capacity: MSB=%02X LSB=%02X\n", new_cap_msb, new_cap_lsb);

    // --- Step 9: Write NEW energy ---
    i2c_write_blocking(BAT_MONITOR_I2C_PORT, BAT_MONITOR_I2C_ADDR,
                       (uint8_t[]){0x48, new_eng_msb}, 2, false);
    i2c_write_blocking(BAT_MONITOR_I2C_PORT, BAT_MONITOR_I2C_ADDR,
                       (uint8_t[]){0x49, new_eng_lsb}, 2, false);

    printf("Wrote Energy:   MSB=%02X LSB=%02X\n", new_eng_msb, new_eng_lsb);

    // --- Step 10: Compute NEW checksum (TI incremental method) ---
    uint8_t new_csum =
        255 - ((255 - cur_csum - sum_old + sum_new) & 0xFF);

    // --- Step 11: Write NEW checksum ---
    i2c_write_blocking(BAT_MONITOR_I2C_PORT, BAT_MONITOR_I2C_ADDR,
                       (uint8_t[]){0x60, new_csum}, 2, false);

    printf("Wrote new checksum: 0x%02X\n", new_csum);

    printf("Design capacity update staged (waiting for finalize).\n");

    sleep_ms(10);

    bq_needs_to_save = true; 
}

void verify_design_capacity() {
    // --- Step 12: Confirm values ---
    uint8_t check_cap_msb = read_register_8(0x46);
    uint8_t check_cap_lsb = read_register_8(0x47);
    uint8_t check_energy_msb = read_register_8(0x48);
    uint8_t check_energy_lsb = read_register_8(0x49);
    uint8_t check_csum = read_register_8(0x60);

    printf("Confirm Capacity: MSB=0x%02X LSB=0x%02X\n", check_cap_msb, check_cap_lsb);
    printf("Confirm Energy: MSB=0x%02X LSB=0x%02X\n", check_energy_msb, check_energy_lsb);
    printf("Confirm Checksum: 0x%02X\n", check_csum);
}

// Terminate Voltage -- State subclass (0x52), offset 10, I2, mV. Offset 10 is inside
// block 0 (offsets 0..31), so the bytes sit at 0x40 + 10 = 0x4A (MSB) and 0x4B (LSB):
// the same window set_design_capacity() drives for offset 6, and big-endian like it.
// TRM range is 2500..3700 with a 3200 default (SLUUCD5B table 7-2).
//
// WHY WE OVERRIDE THE 3200 DEFAULT. The TRM's own rule (7.4.2.3.6) is to set this to
// "the lowest possible value at which the system will operate" -- and on this board
// that floor is set by the REGULATOR, not by the cell. The TLV62595 is a BUCK, not a
// buck-boost. Per its datasheet 7.3.3 eq. 3, once
//
//     V_IN < V_OUT + I_OUT,MAX * (RDS(on) + R_L)        RDS(on) = 26mR high-side
//
// it enters 100% mode: high-side FET permanently on, no regulation left, and the 3V3
// rail simply TRACKS THE PACK DOWN. Nothing brown-outs -- every load is specced to
// 2.7V -- but the display LEDs visibly dim, because brightness follows the rail.
//
// The aggressor is the speaker, and it is not even on this rail: speaker VDD goes
// straight to VBAT. A bass transient pulls a few hundred mA out of the pack, that
// current crosses every series resistance between cell and buck input, and the
// resulting VBAT sag lands on the BUCK'S INPUT. Audio dips the rail the LEDs are on
// without ever touching it. The full series budget:
//
//     cell internal R at low SoC   ~80-200mR   dominant, and the reason this is a
//                                              near-empty-only symptom
//     BQ27427 sense resistor          7mR      integrated, BAT-to-SRX (TRM 2.2)
//     BQ25616 BATFET RON_BATFET    19.5mR      typ; 26mR max @85C, 30mR @125C
//     trace + connector            ~10-30mR
//
// The silicon totals ~27-60mR, but the CELL outweighs all of it by 3-5x, and cell IR
// roughly doubles from mid-SoC to the knee while the silicon stays flat. That ratio
// is the whole explanation for "only near empty": the same transient that costs
// ~30mV at 3.9V costs enough at 3.3V to cross the dropout point.
//
// VSYS_MIN IS NOT A FLOOR HERE, despite being 3.5V typ / 3.65V max in the BQ25616
// table. It is an ADAPTER-PRESENT feature -- datasheet 9.3.6.1 regulates SYS to
// ~180mV above it by running the input buck, and figure 9-2 is drawn with VBUS
// applied. On battery, 9.3.2 applies instead: "the BATFET turns on and connects the
// battery to the system. The REGN stays off." It is a plain switch, SYS = VBAT -
// I*RON_BATFET, no regulation, nothing held up -- a switch cannot make 3.5V out of a
// 3.3V cell. Useful corollary for bench work: the flicker CANNOT reproduce while
// plugged in at any SoC, because then SYS really is held at ~3.68V. If it ever does
// reproduce on the charger, the cause is not this one.
//
// The flicker is itself the proof: a 2.2MHz buck with headroom swallows a 60Hz load
// step without visible output motion, its loop being three decades faster. Flicker
// locked to the audio envelope means the loop is out of the picture. Nor is it a
// decoupling problem -- Q = C*dV makes the 600uF on the audio rail worth ~60uC, i.e.
// a couple hundred microseconds at these currents, against an envelope lasting tens
// of milliseconds. No practical capacitance fixes an envelope-rate droop; only
// headroom does.
//
// WHY 3300 AND NOT 3400. 3400 is where the rail stays regulated through the worst
// transient, but it throws away the whole knee (~15-20 min) to prevent an artifact
// the user would rather tolerate than be shut down for -- and during MP3 playback,
// where the bass lives, the panel is torn down on idle by default anyway
// (g_mp3_always_on defaults to 0 = sleep on idle, sd.h). 3300 keeps the rail in
// regulation for the STEADY-STATE
// load all the way to 0%, so brightness is correct except on peaks in the last
// stretch, and the percent scale stops lying: the old 1% plateau existed because
// SoC hit bottom against a 3200mV floor the board could not actually hold.
//
// Two things that make 3300 safe to pick:
//  - It needs no change to BATTERY_VOLTAGE_SHUTDOWN_mV (3150) or
//    BATTERY_VOLTAGE_RECOVER_mV (3300). 3150 stays 150mV below the new 0% point, so
//    it remains what it was built to be -- a distant catch for a gauge that has lost
//    its learning -- rather than becoming the rule that actually fires.
//  - A bass transient dipping under 3300 cannot spuriously zero the gauge: TermV
//    Valid t (IT Cfg 80 / offset 78) defaults to 2s, and the TRM (7.4.2.1.19)
//    requires the voltage to stay below Terminate for that long before
//    RemainingCapacity() and StateOfCharge() are forced to zero.
//
// Raise this to 3400 if the flicker ever turns out to be objectionable; that is the
// only knob involved, and 3400 is still inside the TRM's range.
#define BQ_TERMINATE_VOLTAGE_mV 3300

void set_terminate_voltage(uint16_t mV) {
    if (mV < 2500) mV = 2500;   // TRM table 7-2 range
    if (mV > 3700) mV = 3700;

    printf("\n--- Setting Terminate Voltage to %dmV ---\n", mV);

    // --- Step 1: Enable Block Data Control ---
    i2c_write_blocking(BAT_MONITOR_I2C_PORT, BAT_MONITOR_I2C_ADDR,
                       (uint8_t[]){0x61, 0x00}, 2, false);

    // --- Step 2: Select State subclass (0x52) ---
    i2c_write_blocking(BAT_MONITOR_I2C_PORT, BAT_MONITOR_I2C_ADDR,
                       (uint8_t[]){0x3E, 0x52}, 2, false);

    // --- Step 3: Select block 0 (offsets 0..31) ---
    i2c_write_blocking(BAT_MONITOR_I2C_PORT, BAT_MONITOR_I2C_ADDR,
                       (uint8_t[]){0x3F, 0x00}, 2, false);

    // --- Step 4: Read the CURRENT value and checksum in that window ---
    // Must run AFTER set_design_capacity() staged its write, so the checksum read
    // here is the one that write already left behind and the two edits chain.
    uint8_t cur_msb  = read_register_8(0x4A);
    uint8_t cur_lsb  = read_register_8(0x4B);
    uint8_t cur_csum = read_register_8(0x60);

    printf("Current Terminate Voltage: %dmV (MSB=%02X LSB=%02X)\n",
           (cur_msb << 8) | cur_lsb, cur_msb, cur_lsb);
    printf("Current checksum: 0x%02X\n", cur_csum);

    uint8_t new_msb = (mV >> 8) & 0xFF;
    uint8_t new_lsb = mV & 0xFF;

    if (cur_msb == new_msb && cur_lsb == new_lsb) {
        printf("Terminate Voltage already set. Skipping write.\n");
        return;
    }

    enter_config();

    i2c_write_blocking(BAT_MONITOR_I2C_PORT, BAT_MONITOR_I2C_ADDR,
                       (uint8_t[]){0x4A, new_msb}, 2, false);
    i2c_write_blocking(BAT_MONITOR_I2C_PORT, BAT_MONITOR_I2C_ADDR,
                       (uint8_t[]){0x4B, new_lsb}, 2, false);

    // --- Incremental checksum (same TI method as set_design_capacity) ---
    uint8_t new_csum =
        255 - ((255 - cur_csum - cur_msb - cur_lsb + new_msb + new_lsb) & 0xFF);

    i2c_write_blocking(BAT_MONITOR_I2C_PORT, BAT_MONITOR_I2C_ADDR,
                       (uint8_t[]){0x60, new_csum}, 2, false);

    printf("Wrote Terminate Voltage: %dmV (MSB=%02X LSB=%02X)\n", mV, new_msb, new_lsb);
    printf("Wrote new checksum: 0x%02X\n", new_csum);

    sleep_ms(10);
    bq_needs_to_save = true;
}

void verify_terminate_voltage() {
    uint8_t check_msb  = read_register_8(0x4A);
    uint8_t check_lsb  = read_register_8(0x4B);
    uint8_t check_csum = read_register_8(0x60);

    printf("Confirm Terminate Voltage: %dmV (MSB=0x%02X LSB=0x%02X)\n",
           (check_msb << 8) | check_lsb, check_msb, check_lsb);
    printf("Confirm Checksum: 0x%02X\n", check_csum);
}

// Sleep Current is in Data Memory: State subclass (0x52), offset 23, type I2 (signed
// 16-bit), units mA. TRM 7.4.2.3.11: range 0..1000, DEFAULT 10mA. It is the threshold
// the gauge compares |AverageCurrent()| against to drop into SLEEP mode (2.4.5, only
// if OpConfig [SLEEP] is set).
//
// DON'T LOWER IT TO KEEP THE GAUGE OUT OF SLEEP DURING OUR SLEEP STATES. The 10mA
// default sits above the 6mA step-app sleep floor, so the gauge does drop into SLEEP
// there -- and that is correct and wanted. SLEEP is the gauge's INTENDED steady state,
// not a degraded one: 2.4.4 says outright that "the Impedance Track algorithm minimizes
// the time the fuel gauge remains in [NORMAL]". It keeps measuring, just every ~48s
// instead of every 1s, charge integration is unaffected, and an internal hardware
// comparator wakes it early on any instantaneous current past ~+/-30mA, so no real load
// burst is ever missed. It also costs 9uA instead of NORMAL's 50uA.
//
// The one visible side effect: process_bat_percent() samples every
// BATTERY_TIMER_INTERVAL_MS, faster than a sleeping gauge updates, so
// CURRENT_HIST_LEN slots fill with duplicate gauge values and the rolling average's
// "~100s window" is really only ~2 distinct updates. Harmless -- the screen is off in
// every state where this happens.
//
// (Note 2.4.5 says "wakes up briefly every 48seconds" and then "after taking the
// measurements on the 20-second interval" two paragraphs later. That inconsistency is
// TI's, not a typo here.)
//
// Offset 23 is inside block 0 (offsets 0..31), so the bytes live at 0x40 + 23 = 0x57
// and 0x58. BYTE ORDER: TI block data is big-endian -- MSB at the LISTED offset, LSB
// at offset+1 -- so 0x57 is the MSB and 0x58 is the LSB, matching how
// set_design_capacity() drives offset 6 as 0x46(MSB)/0x47(LSB). These two constants
// were previously swapped, which would have written 10mA as 0x0A00 = 2560 (clamped to
// the 1000 max) and misprinted every readback. Never fired, because nothing calls this.

void set_sleep_current_mA(int16_t sleep_current_mA) {
    if (sleep_current_mA < 0) sleep_current_mA = -sleep_current_mA; // parameter is magnitude threshold
    if (sleep_current_mA > 1000) sleep_current_mA = 1000;

    printf("\n--- Setting BQ27427 Sleep Current to %dmA ---\n", sleep_current_mA);

    // --- Step 1: Enable Block Data Control ---
    i2c_write_blocking(BAT_MONITOR_I2C_PORT, BAT_MONITOR_I2C_ADDR,
                       (uint8_t[]){0x61, 0x00}, 2, false);

    // --- Step 2: Select State subclass (0x52) ---
    i2c_write_blocking(BAT_MONITOR_I2C_PORT, BAT_MONITOR_I2C_ADDR,
                       (uint8_t[]){0x3E, 0x52}, 2, false);

    // --- Step 3: Select block 0 (offsets 0..31) ---
    i2c_write_blocking(BAT_MONITOR_I2C_PORT, BAT_MONITOR_I2C_ADDR,
                       (uint8_t[]){0x3F, 0x00}, 2, false);

    // Sleep Current @ offset 23 => 0x57/0x58
    const uint8_t REG_MSB = 0x57;   // offset 23 -- big-endian, see note above
    const uint8_t REG_LSB = 0x58;   // offset 24

    uint8_t old_lsb  = read_register_8(REG_LSB);
    uint8_t old_msb  = read_register_8(REG_MSB);
    uint8_t old_csum = read_register_8(0x60);

    int16_t old_val = (int16_t)((old_msb << 8) | old_lsb);
    printf("Current Sleep Current: %dmA (raw 0x%04X)\n", old_val, (uint16_t)old_val);
    printf("Current checksum: 0x%02X\n", old_csum);

    uint8_t new_lsb = (uint8_t)(sleep_current_mA & 0xFF);
    uint8_t new_msb = (uint8_t)((sleep_current_mA >> 8) & 0xFF);

    // If already set, skip
    if (old_lsb == new_lsb && old_msb == new_msb) {
        printf("Sleep Current already set. Skipping write.\n");
        return;
    }

    // You already manage unseal + cfgupdate inside enter_config()
    enter_config();

    // --- Write new value ---
    i2c_write_blocking(BAT_MONITOR_I2C_PORT, BAT_MONITOR_I2C_ADDR,
                       (uint8_t[]){REG_LSB, new_lsb}, 2, false);
    i2c_write_blocking(BAT_MONITOR_I2C_PORT, BAT_MONITOR_I2C_ADDR,
                       (uint8_t[]){REG_MSB, new_msb}, 2, false);

    // --- Incremental checksum update (same method you used) ---
    uint8_t new_csum =
        255 - ((255 - old_csum - old_lsb - old_msb + new_lsb + new_msb) & 0xFF);

    i2c_write_blocking(BAT_MONITOR_I2C_PORT, BAT_MONITOR_I2C_ADDR,
                       (uint8_t[]){0x60, new_csum}, 2, false);

    printf("Wrote Sleep Current: %dmA (LSB=0x%02X MSB=0x%02X)\n", sleep_current_mA, new_lsb, new_msb);
    printf("Wrote new checksum: 0x%02X\n", new_csum);

    sleep_ms(10);
    bq_needs_to_save = true;
}

// --- Learned-state dump (READ-ONLY) -------------------------------------------
// Prints what Impedance Track has learned, to diagnose an optimistic capacity. A
// 0%->FC charge on 2026-10-13 counted only ~1.3Ah into the cell, but FCC claimed
// ~1.66Ah. Section refs are to the TRM (SLUUCD5B).
//  - Qmax Cell 0 (State 82, off 0) is chemical capacity, scaled so that
//    mAh = raw * DesignCapacity / 2^14 (7.4.2.3.1). It can learn up to
//    Max % Default Qmax = 120% of DC, i.e. 1800mAh on this pack.
//  - CONTROL_STATUS QMAX_UP / RES_UP: has the gauge updated Qmax / Ra since POR?
//    RUP_DIS means Ra updates were disabled.
//  - Ra table (subclass 89) is the learned cell impedance per DOD grid point,
//    from full (index 0) to empty (14). The fresh CHEM_B (1202) table, read right
//    after a POR on 2026-10-13, is 50,30,34,46,38,32,37,31,32,35,39,39,61,115,200.
//    The TRM's 78,35,39,... is the default CHEM_A table, so don't compare with it.
//    RUP_DIS=1 straight after a POR is expected: Ra only learns once Qmax has.
// It is read-only, so there is no data-flash commit and no clock-stretch window
// ([[project_bq_i2c_boot_loop]]). The cost is about 40 short reads plus 2x2ms.
static void bq_df_select(uint8_t subclass, uint8_t block) {
    i2c_write_blocking(BAT_MONITOR_I2C_PORT, BAT_MONITOR_I2C_ADDR, (uint8_t[]){0x61, 0x00}, 2, false);
    i2c_write_blocking(BAT_MONITOR_I2C_PORT, BAT_MONITOR_I2C_ADDR, (uint8_t[]){0x3E, subclass}, 2, false);
    i2c_write_blocking(BAT_MONITOR_I2C_PORT, BAT_MONITOR_I2C_ADDR, (uint8_t[]){0x3F, block}, 2, false);
}

static uint8_t bq_df_csum(const uint8_t buf[32]) {
    uint8_t sum = 0;
    for (int i = 0; i < 32; i++) sum += buf[i];
    return 255 - sum;
}

// Select a 32-byte data-memory block and burst-read it, keeping it only if it
// matches the gauge's own BlockDataChecksum (0x60) AND isn't all zero. Returns
// false after 4 bad tries. While the gauge is in SLEEP (CONTROL_STATUS 0x10, i.e.
// charge done and battery current 0) it often serves an EMPTY block: all zeros,
// sometimes with a stray 1 in byte 0, checksum 0xFF. All-zero plus 0xFF passes
// the checksum, so it's rejected separately. No real block here is all zero.
// FCC/NAC stayed put through those reads, so the RAM data itself was intact.
static uint8_t g_bq_last_csum_gauge, g_bq_last_csum_calc;   // last attempt, for the dump

static bool bq_df_read_block(uint8_t subclass, uint8_t block, uint8_t buf[32]) {
    for (int attempt = 0; attempt < 4; attempt++) {
        bq_df_select(subclass, block);
        sleep_ms(attempt == 0 ? 5 : 25);
        uint8_t reg = 0x40;
        i2c_write_blocking(BAT_MONITOR_I2C_PORT, BAT_MONITOR_I2C_ADDR, &reg, 1, true);
        i2c_read_blocking(BAT_MONITOR_I2C_PORT, BAT_MONITOR_I2C_ADDR, buf, 32, false);
        g_bq_last_csum_gauge = read_register_8(0x60);
        g_bq_last_csum_calc  = bq_df_csum(buf);
        bool nonzero = false;
        for (int i = 0; i < 32; i++) nonzero |= (buf[i] != 0);
        if (nonzero && g_bq_last_csum_gauge == g_bq_last_csum_calc) return true;
    }
    return false;
}

// Data memory is big-endian (MSB at the listed offset).
static int16_t bq_buf_i2(const uint8_t buf[32], uint8_t off) {
    return (int16_t)((buf[off] << 8) | buf[off + 1]);
}

void dump_gauge_learning() {
    subcommand_control(0x0008); // CHEM_ID -- 0x1202 = CHEM_B (4.2V), what config sets
    sleep_ms(2);
    uint16_t chem  = read_register(0x00);
    subcommand_control(0x0000); // CONTROL_STATUS
    sleep_ms(2);
    uint16_t ctrl  = read_register(0x00);
    uint16_t flags = read_register(0x06);

    printf("[GAUGE] chem=0x%04X ctrl=0x%04X SLEEP=%d QMAX_UP=%d RES_UP=%d RUP_DIS=%d VOK=%d SEALED=%d | flags=0x%04X FC=%d OCVTAKEN=%d ITPOR=%d\n",
           chem, ctrl, (ctrl >> 4) & 1, (ctrl >> 9) & 1, (ctrl >> 8) & 1, (ctrl >> 2) & 1, (ctrl >> 1) & 1, (ctrl >> 13) & 1,
           flags, (flags >> 9) & 1, (flags >> 7) & 1, (flags >> 5) & 1);

    printf("[GAUGE] NAC=%u FAC=%u RM=%u FCC=%u RMunf=%u FCCunf=%u SOCunf=%u T=%dC\n",
           read_register(0x08), read_register(0x0A), read_register(0x0C), read_register(0x0E),
           read_register(0x28), read_register(0x2C), read_register(0x30),
           ((int)read_register(0x02) - 2732) / 10);

    uint8_t blk[32];
    bool ok = bq_df_read_block(0x52, 0, blk); // State
    int16_t  qmax_raw = bq_buf_i2(blk, 0);
    int16_t  dcap     = bq_buf_i2(blk, 6);
    uint32_t qmax_mAh = (uint32_t)qmax_raw * (uint16_t)dcap / 16384u;
    printf("[GAUGE] %sQmax raw=%d -> %lu mAh (DC=%d, %lu%% of DC) UpdStatus=0x%02X TermV=%d TaperRate=%d\n",
           ok ? "" : "(BAD READ) ", qmax_raw, (unsigned long)qmax_mAh, dcap,
           dcap ? (unsigned long)(qmax_mAh * 100u / (uint16_t)dcap) : 0ul,
           blk[2], bq_buf_i2(blk, 10), bq_buf_i2(blk, 21));

    ok = bq_df_read_block(89, 0, blk); // Ra0 RAM
    printf("[GAUGE] %sRa:", ok ? "" : "(BAD READ) ");
    for (uint8_t i = 0; i < 15; i++) printf(" %d", bq_buf_i2(blk, i * 2));
    printf("\n");

    // IT Cfg (80) block 1 = offsets 32..63. The Qmax limits sit at 43..46: Max
    // Qmax Change 20 / Qmax Max Delta % 10 / Max % Default Qmax (ROM 120, we
    // write BQ_MAX_DEFAULT_QMAX_PCT) / Qmax Filter 96.
    ok = bq_df_read_block(80, 1, blk);
    printf("[GAUGE] %sITCfg[32..63]:", ok ? "" : "(BAD READ) ");
    for (uint8_t i = 0; i < 32; i++) printf(" %u", blk[i]);
    printf("  -> MaxDefQmax%%=%u csum gauge=0x%02X calc=0x%02X\n",
           blk[45 - 32], g_bq_last_csum_gauge, g_bq_last_csum_calc);
}

// Max % Default Qmax: IT Cfg (80), offset 45, U1, %DCap. It caps how high learned
// Qmax may go. The ROM default is 120 (1800mAh on this pack). Located from silicon:
// the TRM's summary table puts it at 45, while its detail section wrongly says 47.
// A raw block-1 dump read 20/10/120/96 at offsets 43..46. Block 1 covers offsets
// 32..63, so it sits at 0x40 + 13 = 0x4D.
//
// WHY CLAMP. Before the 2026-10-13 reset the gauge had learned Qmax = 1775mAh
// (118%) and an Ra table ~3-4x the CHEM_B baseline. A 0%->full charge put
// only ~1.31Ah into the cell. The likely loop: Fast Qmax runs at the end of EVERY
// discharge here (V < TermV+125mV, I < C/4), an inflated Qmax makes the gauge
// blame the end-of-discharge collapse on Ra, and that inflates the next Qmax. 100%
// means Qmax can never exceed the 1500mAh rating; it can still learn DOWN freely.
//
// Like every gauge setting it lives in RAM and is lost on a gauge POR (battery
// disconnect). So this re-applies after a POR and is skipped while it holds.
#define BQ_MAX_DEFAULT_QMAX_PCT 100

void set_max_default_qmax_pct(uint8_t pct) {
    // A helper that ran earlier this boot may have just committed a block.
    // Reading during that commit's clock-stretch is what boot-looped
    // set_terminate_voltage() ([[project_bq_i2c_boot_loop]]), so let it settle first.
    if (bq_needs_to_save) {
        sleep_ms(100);
        watchdog_update();
    }

    const uint8_t OFF = 45 - 32;   // index within block 1
    uint8_t blk[32];
    // A SLEEPing gauge (plugged in, charge done, I=0) serves empty blocks, so the
    // pre-check can fail at boot. If an earlier helper already put us in CONFIG
    // UPDATE, fall through and read in there. Otherwise try again next boot. We
    // don't enter CFGUPDATE just to look: that would cost every plugged-in boot.
    bool known = bq_df_read_block(80, 1, blk);
    if (!known && !bq_needs_to_save) {
        printf("Max %% Default Qmax: IT Cfg unreadable (gauge asleep?). Retry next boot.\n");
        return;
    }
    if (known && blk[OFF] == pct) {
        printf("Max %% Default Qmax already %u. Skipping write.\n", pct);
        return;
    }

    enter_config();

    // Re-read inside CONFIG UPDATE. The new checksum is computed from the whole
    // validated block, so a bad read can never yield a commit the gauge accepts.
    bq_needs_to_save = true;   // we're in CFGUPDATE now, so save_config() must exit it
    if (!bq_df_read_block(80, 1, blk)) {
        printf("Max %% Default Qmax: IT Cfg re-read failed checksum. Not writing.\n");
        return;
    }
    uint8_t old_val = blk[OFF];
    blk[OFF] = pct;
    uint8_t new_csum = bq_df_csum(blk);

    i2c_write_blocking(BAT_MONITOR_I2C_PORT, BAT_MONITOR_I2C_ADDR,
                       (uint8_t[]){(uint8_t)(0x40 + OFF), pct}, 2, false);
    i2c_write_blocking(BAT_MONITOR_I2C_PORT, BAT_MONITOR_I2C_ADDR,
                       (uint8_t[]){0x60, new_csum}, 2, false);
    printf("Wrote Max %% Default Qmax: %u -> %u (csum 0x%02X)\n", old_val, pct, new_csum);

    sleep_ms(100);
}

void config_battery_monitor() {
#if ENABLE_BAT_MONITORING
    printf("Configuring Battery Monitor...\n");

    // You must unseal in order to read values:
    bq_unseal();


    set_design_capacity(1500);
    watchdog_update();
    // DISABLED 2026-09-22: this hung boot (reboot loop, PWR LED never lit) and
    // even once that was worked around it cost ~2s of boot in a CFGUPDATE cycle
    // every time. The 3300mV rationale above still stands if anyone revisits it.
    // set_terminate_voltage(BQ_TERMINATE_VOLTAGE_mV);
    // watchdog_update();
    change_bat_chem_to_lipo();
    watchdog_update();
    fix_cc_gain_sign_positive();
    watchdog_update();
#if BAT_GAUGE_QMAX_CEILING
    // Last, so a chemistry change (which reloads that chem's tables) can't undo it.
    set_max_default_qmax_pct(BQ_MAX_DEFAULT_QMAX_PCT);
    watchdog_update();
#endif

    if (bq_needs_to_save) {
        watchdog_disable();
        save_config();
#if BAT_MONITOR_DEBUG
        verify_cc_gain_sign();
        verify_chem();
        verify_design_capacity();
        verify_terminate_voltage();
#endif
        watchdog_enable(WATCHDOG_STARTUP_TIMEOUT_MS, true);
    }

    bq_seal();
#endif
}

// MARK: - Sleep
static powman_power_state off_state;
static powman_power_state on_state;

// Initialise everything
void powman_example_init(uint64_t abs_time_ms) {
    // start powman and set the time if not already.
    initialize_rtc(abs_time_ms);

    // Allow power down when debugger connected
    powman_set_debug_power_request_ignored(true);

    // Power states
    powman_power_state P1_7 = POWMAN_POWER_STATE_NONE;

    powman_power_state P0_3 = POWMAN_POWER_STATE_NONE;
    P0_3 = powman_power_state_with_domain_on(P0_3, POWMAN_POWER_DOMAIN_SWITCHED_CORE);
    P0_3 = powman_power_state_with_domain_on(P0_3, POWMAN_POWER_DOMAIN_XIP_CACHE);

    off_state = P1_7;
    on_state = P0_3;
}

// Initiate power off
static int powman_example_off(void) {
    // Get ready to power off
    stdio_flush();

    // Set power states
    bool valid_state = powman_configure_wakeup_state(off_state, on_state);
    if (!valid_state) {
        return PICO_ERROR_INVALID_STATE;
    }

    // reboot to main
    powman_hw->boot[0] = 0;
    powman_hw->boot[1] = 0;
    powman_hw->boot[2] = 0;
    powman_hw->boot[3] = 0;

    uart_default_tx_wait_blocking();
    sleep_run_from_lposc();
    uart_default_tx_wait_blocking();

    // sleep_us(10);

    // Switch to required power state
    int rc = powman_set_power_state(off_state);
    if (rc != PICO_OK) {
        return rc;
    }

    // Power down
    while (true) __wfi();
}

void shutdown_peripherals(bool keep_i2c) {
    if (!keep_i2c) decrease_pwr_brightness(MAX_BRIGHTNESS);
    sleep_ms(1);
    decrease_lcd_brightness(MAX_BRIGHTNESS);
    sleep_ms(1);
    decrease_button_brightness(MAX_BRIGHTNESS);
    sleep_ms(1);
    deconfig_leds(keep_i2c);

    sleep_ms(1);                            // Allow PWM/LED/LCD registers to settle

    config_iox_ports();

    if (!keep_i2c) {
        cancel_repeating_timer(&pwr_led_timer); // stop the flash only; remove_pwr_led_flash() would relight it
        cancel_repeating_timer(&battery_timer);
        enable_bat_monitor_shutdown();
        i2c_deinit(IOX_I2C_PORT);
    }

    sd_card_t *pSD=sd_get_by_num(0);
    f_unmount(pSD->pcName);

    spi_deinit(LCD_SPI);
    if (LCD_SPI != SD_SPI)
        spi_deinit(SD_SPI);

    pio_sm_set_enabled(I2S_PIO, 0, false);
    pio_sm_set_enabled(pio0, 0, false);
    for (uint dma_channel = 0; dma_channel < NUM_DMA_CHANNELS; dma_channel++) dma_channel_abort(dma_channel); // Reset DMA

    for (uint8_t i = 0; i<48; i++) {
        if (i != GPIO_SW_OUT && 
            (!keep_i2c || (i != GPIO_I2C1_SCL && i != GPIO_I2C1_SDA && i != GPIO_PWR_LED)))
            gpio_deinit(i);
    }
}

// "sleep device currently unstable, this is deprecated and instead we have light sleep"
// void sleep_device() {
//     // #if ENABLE_SDCARD				
//     // write_cart_ram_file(gbc);
//     // in_game_save_auto_state();
//     // #endif	

//     // sleep_ms(1);

//     // Check if we're rebooting and executing specific code
//     if (*REBOOT_FLAG_ADDRESS == 0xDEADBEEF) {
//         *REBOOT_FLAG_ADDRESS = 0; // Clear the flag
//         //and proceed to sleep
//     } else {
//         // Normal execution
//         shutdown_peripherals(false);
//         *REBOOT_FLAG_ADDRESS = 0xDEADBEEF; // Set the flag
//         watchdog_reboot(0, SRAM_END, 0);  // Trigger the reboot
//     }

//     // sleep_ms(500);
//     // // Check switch state
//     // if (gpio_read(GPIO_SW_OUT)) {
//     //     watchdog_reboot(0, 0, 0); // Reboot if switch toggled
//     // }

//     // sleep_us(10);
//     powman_example_init(RTC_DEFAULT_VALUE);

//     powman_enable_gpio_wakeup(0, GPIO_SW_OUT, false, true);
//     // sleep_us(10);
//     powman_example_off();
// }

// // Function to execute on interrupt
// void gpio_callback(uint gpio, uint32_t events) {
//     if (events & GPIO_IRQ_LEVEL_LOW) {
//         // Handle the falling edge interrupt
//         // printf("GPIO %d went LOW\n", gpio);
//         // Sleep device
//         sleep_device();
//     }
// }

// void setup_switch_sleep() {
//     gpio_init(GPIO_SW_OUT);
//     gpio_set_dir(GPIO_SW_OUT, GPIO_IN);
//     sleep_us(10);
//     // Set up the interrupt
//     gpio_set_irq_enabled_with_callback(GPIO_SW_OUT, GPIO_IRQ_LEVEL_LOW, true, &gpio_callback);
// }

void shutdown_screen(uint32_t duration_ms) {
    watchdog_update();

    lv_deinit();
#if UI_HIRES
    // Reached from the 320x288 home screen / Photos too (low battery): back to
    // the 160x144 surfaces this screen draws on. No-op anywhere else.
    ui_hires_end();
#endif

    if (lvgl_fb) memset(lvgl_fb, 0, lvgl_fb_bytes);

    lv_init();

    static lv_disp_draw_buf_t draw_buf;
    lv_disp_draw_buf_init(&draw_buf, lv_buf1, NULL, DISP_HOR_RES * LV_BUF_LINES);

    lv_disp_drv_init(&disp_drv);
    disp_drv.hor_res = DISP_HOR_RES;
    disp_drv.ver_res = DISP_VER_RES;
    disp_drv.flush_cb = lvgl_flush_cb;
    disp_drv.draw_buf = &draw_buf;

    lv_disp_t *disp = lv_disp_drv_register(&disp_drv);
    (void)disp;

    // Create a container to hold UI
    lv_obj_t *cont = lv_obj_create(lv_scr_act());
    lv_obj_set_size(cont, DISP_HOR_RES, DISP_VER_RES);
    lv_obj_center(cont);
    lv_obj_set_style_bg_color(cont, lv_color_hex(0), 0);
    lv_obj_set_scrollbar_mode(cont, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_bg_color(lv_scr_act(), lv_color_hex(0), 0);

    lv_obj_t *title = lv_label_create(cont);
	lv_label_set_text(title, "Battery low\nPico Pal shutting down...");
	lv_obj_set_style_text_font(title, LV_FONT_DEFAULT, 0);
    lv_obj_set_style_text_color(title, lv_color_white(), 0);
	lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 5);

    lv_tick_inc(1);
    lv_timer_handler();

    __atomic_store_n(&show_gui, true, __ATOMIC_RELEASE);

    watchdog_update();
    sleep_ms(duration_ms);
    watchdog_update();
}


#define USE_IOX_TO_WAKEUP 1

static volatile bool g_wake_button = false;
#if USE_IOX_TO_WAKEUP
static volatile bool g_wake_iox    = false;
#endif
static volatile bool g_wake_swlow  = false;
static volatile bool g_wake_tick   = false;

// One callback for GPIO_B_SELECT, GPIO_SW_OUT, and IOX nINT
static void gpio_wake_cb(uint gpio, uint32_t events) {
    (void)events;

    if (gpio == GPIO_B_SELECT) {
        g_wake_button = true;   // active-low press -> falling edge
    } else if (gpio == GPIO_SW_OUT) {
        g_wake_swlow  = true;   // falling edge means switch went low
    } 
#if USE_IOX_TO_WAKEUP
    else if (gpio == GPIO_IOX_nINT) {
        g_wake_iox    = true;   // IO expander interrupt asserted (active-low)
    }
#endif
}

// Maintenance-tick reload interval (us). Default 50s; the pocket sleep loop
// uses a much shorter interval so it can re-check the IMU orientation.
static volatile uint32_t g_tick_reload_us = 50u * 1000u * 1000u;

// TIMER alarm 0 IRQ: fires every g_tick_reload_us
static void __isr alarm0_irq(void) {
    // clear alarm0 interrupt
    hw_clear_bits(&timer_hw->intr, 1u << 0);

    g_wake_tick = true;

    // re-arm for +reload
    uint32_t now = timer_hw->timerawl;
    timer_hw->alarm[0] = now + g_tick_reload_us;
}

static void tick_timer_start_us(uint32_t reload_us) {
    g_tick_reload_us = reload_us;
    uint32_t now = timer_hw->timerawl;
    timer_hw->alarm[0] = now + reload_us;

    hw_set_bits(&timer_hw->inte, 1u << 0);
    irq_set_exclusive_handler(TIMER0_IRQ_0, alarm0_irq);
    irq_set_enabled(TIMER0_IRQ_0, true);
}

static void tick_timer_start_50s(void) {
    tick_timer_start_us(50u * 1000u * 1000u);
}

static void tick_timer_stop(void) {
    irq_set_enabled(TIMER0_IRQ_0, false);
    hw_clear_bits(&timer_hw->inte, 1u << 0);
    hw_clear_bits(&timer_hw->intr, 1u << 0);
}


// Dead-battery park. Every path that can latch low_power_shutdown ends here, after
// it has saved and called shutdown_peripherals(true).
//
// There is no way to actually power the board off from in here, and that is a
// hardware fact rather than a missing feature: the rail is held by an OR of
// GPIO_PWR_HOLD and the physical switch (see setup_hold_power). release_power()
// drops the firmware half; with the switch still on, the other half keeps the rail
// up and nothing firmware does can cut it. Only the user moving the switch is off.
// So the job here is not to shut down -- it is to draw as close to nothing as
// possible until either the switch moves or a charger appears.
//
// This used to be `while (low_power_shutdown) { process_bat_percent();
// sleep_ms(10000); }`, which leaves the core clocked at full speed the whole time.
// That was affordable while the cutoff was 5% and had ~75mAh of reserve under it.
// At the gauge's 0% there is no reserve left, so that loop would coast the pack
// down to the BQ25616's BATFET cutoff (V_BAT_DPL, 2.18-2.62V) in about an hour and
// leave the cell parked well below its storage floor.
//
// So park in __wfi() between samples instead, reusing light_sleep_loop()'s tick
// timer rather than inventing a second sleep mechanism. By this point
// shutdown_peripherals(true) has deinit'd every GPIO except GPIO_SW_OUT, the I2C1
// pair and the power LED, so the only things that can wake us are the switch edge
// and the 50s tick -- exactly the set we want. I2C1 surviving is what lets the
// tick keep polling the gauge, so plugging in still recovers: process_bat_percent()
// clears the latch and watchdog_reboot()s on is_charging().
//
// Callers have already disabled the watchdog, which is what makes a 50s __wfi safe.
//
// Clock/voltage come down first, the same way sleep_and_shutdown_peripherals() does
// it before light_sleep_loop(): hyper_underclock_cpu(true) is 20MHz plus
// VREG_VOLTAGE_1_00 (or, under USE_XOSC_FOR_UNDERCLOCK, 12MHz off XOSC with
// pll_deinit(pll_sys)). __wfi alone only halts the core -- it leaves it clocked at
// whatever the app was running, up to 340MHz, which is the wrong thing to idle a
// dead pack at. Safe to do here for the same reasons it is safe there: the TIMER
// block ticks off clk_ref, not clk_sys, so the 50s alarm keeps its period, and the
// gauge I2C simply clocks slower -- light_sleep_loop() already calls
// process_bat_percent() at this speed every 50s in the live sleep path.
//
// Nothing restores the clock on the way out, deliberately. Both exits are terminal:
// the switch going low drops the rail in hardware, and the charger path reboots
// (process_bat_percent -> watchdog_reboot). The reboot call returns before the
// watchdog actually fires, so we do fall out of the loop and return normally for a
// few microseconds at 20MHz -- harmless, the reset lands immediately after.
void battery_dead_park(void) {
    if (!low_power_shutdown) return;

    hyper_underclock_cpu(true);

    g_wake_swlow = false;
    g_wake_tick  = false;

    // Switch-low is the real exit -- the rail drops in hardware a moment later.
    gpio_set_irq_enabled_with_callback(GPIO_SW_OUT, GPIO_IRQ_EDGE_FALL, true, &gpio_wake_cb);

    tick_timer_start_50s();

    while (low_power_shutdown && gpio_read(GPIO_SW_OUT) && !g_wake_swlow) {
        __wfi();
        tight_loop_contents();

        if (g_wake_tick) {
            g_wake_tick = false;
            process_bat_percent();   // reboots itself if a charger turned up
        }
    }

    tick_timer_stop();
    gpio_set_irq_enabled(GPIO_SW_OUT, GPIO_IRQ_EDGE_FALL, false);
}


void light_sleep_loop(void) {
    g_wake_button = false;
#if USE_IOX_TO_WAKEUP
    g_wake_iox    = false;
#endif
    g_wake_swlow  = false;
    g_wake_tick   = true;   // run maintenance once immediately (optional)

    // remove power hold since we already saved everything prior to going to bed
    release_power();

    // Disable watchdog because max timer is 16.7s
    watchdog_disable();

    // Enable button wake (active-low)
    gpio_set_irq_enabled_with_callback(GPIO_B_SELECT,
                                       GPIO_IRQ_EDGE_FALL,
                                       true,
                                       &gpio_wake_cb);

    // Enable switch wake ONLY on going low
    gpio_set_irq_enabled(GPIO_SW_OUT, GPIO_IRQ_EDGE_FALL, true);

#if USE_IOX_TO_WAKEUP
    // Enable IO expander interrupt wake (active-low nINT)
    gpio_set_irq_enabled(GPIO_IOX_nINT, GPIO_IRQ_EDGE_FALL, true);

    // ------------------------------------------------------------
    // IMPORTANT: snapshot currently-held IOX buttons BEFORE sleeping
    // so that RELEASE events don't wake us up.
    //
    // Also ACK/refresh once here so nINT isn't already low when we
    // go into __wfi().
    // ------------------------------------------------------------
    read_io_expander_states(0);
    uint32_t held_at_sleep = iox_pressed_mask_now();
#endif

    tick_timer_start_50s();

    // Sleep as long as switch is high and we’re not shutting down and button not pressed
    while (gpio_read(GPIO_SW_OUT) && !low_power_shutdown && !g_wake_button) {

        // If switch went low, break (while condition will also fail on next iteration)
        if (g_wake_swlow) {
            break;
        }

#if USE_IOX_TO_WAKEUP
        // If IOX interrupt fired, ACK it by reading the expander to release nINT
        if (g_wake_iox) {
            // This should clear the expander's interrupt latch / deassert nINT
            read_io_expander_states(0);

            // ------------------------------------------------------------
            // Only wake if a *new press* happened.
            // - If user was holding A at sleep entry, then letting go causes
            //   an interrupt edge -> we do NOT want to wake.
            //
            // "pressed mask" is ACTIVE-LOW (pressed = 1 in the bitmask).
            // new_presses = pressed_now AND NOT held_before
            // ------------------------------------------------------------
            uint32_t pressed_now = iox_pressed_mask_now();
            uint32_t new_presses = pressed_now & ~held_at_sleep;

            // Update baseline so future interrupts behave correctly
            held_at_sleep = pressed_now;

            // Clear flag AFTER ACK+read to avoid missing back-to-back events
            g_wake_iox = false;

            // If a new press occurred, wake the system
            if (new_presses) {
                break;
            }

            // Otherwise ignore (it was a release or already-held button activity)
        }
#endif

        // 50s maintenance tick to check on battery for shutdown (monitor updates every 48s in sleep)
        if (g_wake_tick) {
            g_wake_tick = false;

            watchdog_update();

#if ENABLE_BAT_MONITORING
            // If you're chasing low current, consider a quiet version here (no printf)
            process_bat_percent();
#endif
        }

        // Wait for interrupt: button, iox nINT, switch-low, or timer tick
        __wfi();
        tight_loop_contents();
    }

    // Restore your normal watchdog timeout
    watchdog_enable(WATCHDOG_TIMEOUT_MS, true);

    // Restore power hold now that we have watchdog back
    hold_power();

    tick_timer_stop();

    // Disable IRQs
    gpio_set_irq_enabled(GPIO_B_SELECT, GPIO_IRQ_EDGE_FALL, false);
#if USE_IOX_TO_WAKEUP
    gpio_set_irq_enabled(GPIO_IOX_nINT, GPIO_IRQ_EDGE_FALL, false);
#endif
    gpio_set_irq_enabled(GPIO_SW_OUT,   GPIO_IRQ_EDGE_FALL, false);
}

// How often the pocket sleep loop wakes to re-check IMU orientation.
#define POCKET_SLEEP_TICK_US   (1500u * 1000u)   // ~1.5s

// Pocket variant of light_sleep_loop(): mirrors the normal sleep, but instead of
// waking on a button press it wakes only when the device LEAVES the pocket
// (IMU orientation no longer "pointing down"). Uses a short (~1.5s) maintenance
// tick to re-poll the IMU; button/IOX presses are intentionally ignored so the
// device can ride out accidental in-pocket presses. Power switch + low battery
// still break out. Battery maintenance still runs about every 50s.
void light_sleep_loop_pocket(void) {
    g_wake_button = false;
#if USE_IOX_TO_WAKEUP
    g_wake_iox    = false;
#endif
    g_wake_swlow  = false;
    g_wake_tick   = true;   // run first IMU/maintenance check immediately

    // Make sure the accel's 6D engine is configured before we rely on it.
    imu_pocket_ensure_ready();

    release_power();
    watchdog_disable();

    // We still enable the switch IRQ (power-off) and IOX IRQ (only to ACK/clear
    // nINT so it doesn't hold the line low), but NOT to wake on button.
    gpio_set_irq_enabled(GPIO_SW_OUT, GPIO_IRQ_EDGE_FALL, true);
#if USE_IOX_TO_WAKEUP
    gpio_set_irq_enabled_with_callback(GPIO_IOX_nINT, GPIO_IRQ_EDGE_FALL, true, &gpio_wake_cb);
#endif

    // Battery is sampled roughly every 50s even though we tick ~1.5s.
    const uint32_t bat_every = (50u * 1000u * 1000u) / POCKET_SLEEP_TICK_US;
    uint32_t ticks_since_bat = 0;
    bool left_pocket = false;

    tick_timer_start_us(POCKET_SLEEP_TICK_US);

    while (gpio_read(GPIO_SW_OUT) && !low_power_shutdown && !left_pocket) {
        if (g_wake_swlow) break;

#if USE_IOX_TO_WAKEUP
        // ACK the IOX interrupt so nINT deasserts, but do NOT wake on it.
        if (g_wake_iox) {
            read_io_expander_states(0);
            g_wake_iox = false;
        }
#endif

        if (g_wake_tick) {
            g_wake_tick = false;

            watchdog_update();

            // Re-check orientation: wake once it's neither pointing down (pocket)
            // nor lying face down (table). Turning it back over is the wake.
            if (!imu_in_pocket() && !imu_is_face_down()) {
                left_pocket = true;
            }

#if ENABLE_BAT_MONITORING
            if (++ticks_since_bat >= bat_every) {
                ticks_since_bat = 0;
                process_bat_percent();
            }
#endif
        }

        if (left_pocket) break;

        __wfi();
        tight_loop_contents();
    }

    watchdog_enable(WATCHDOG_TIMEOUT_MS, true);
    hold_power();
    tick_timer_stop();

#if USE_IOX_TO_WAKEUP
    gpio_set_irq_enabled(GPIO_IOX_nINT, GPIO_IRQ_EDGE_FALL, false);
#endif
    gpio_set_irq_enabled(GPIO_SW_OUT, GPIO_IRQ_EDGE_FALL, false);
}

uint16_t saved_button_brightness = 0;

bool lcd_is_on() {
    return iox_state_lookup(IOX_LCD_nRST) != 0;
}

// adding a bool for shutdown core1 because when doing mp3 we get some issues shutting down core1 
// that I haven't fully investigated yet, so this allows us to skip that step for now when doing mp3
// shutdowns until I can figure out the root cause.
// SHOULD ALWAYS BE THE FIRST STEP BEFORE DOING A SD READ/WRITE AND THE LAST STEP AFTER DOING A SD READ/WRITE to avoid resource contention.
void shutdown_lcd(bool button_leds_off, bool shutdown_core1) {
    bool was_on = lcd_is_on();

    // Keep core1 parked while SD is active even if LCD is already off.
    set_sd_busy(true);

    // For an image-holding freeze, leave the panel powered + configured (no hardware reset)
    // so it keeps self-refreshing its GRAM (DM=0). Otherwise reset it as usual.
    if (was_on && !lcd_keep_alive) {
        gpio_write(IOX_LCD_nRST, 0);
    }
    // Turn the button LEDs off whenever asked — independent of the LCD's
    // on/off state. An SD write earlier in a sleep sequence may have already
    // powered the panel down with button_leds_off=false (leaving the LEDs lit),
    // so gating on was_on here would leave them on through sleep. Capture the
    // current value even when it's 0 so the wake-restore in start_lcd reflects
    // the real pre-sleep state (a user who set the LEDs to 0 stays at 0 on wake,
    // instead of a stale non-zero value turning them back on). No re-entrant
    // clobber to worry about: every button_leds_off=true caller is a one-shot
    // sleep/inactive entry; SD reads/writes pass button_leds_off=false.
    if (button_leds_off) {
        saved_button_brightness = button_led_duty_cycle;
        if (button_led_duty_cycle > 0) {
            decrease_button_brightness(MAX_BRIGHTNESS);
        }
    }

    // Always confirm the park before a core1 RESET, even when the panel is already
    // off. On the sleep path the SD saves run with hold_sd_busy=true, so by the time
    // we get here nRST is already low and was_on is false -- which used to skip this
    // wait entirely and fire multicore_reset_core1() with no synchronization at all.
    // (SD reads/writes pass shutdown_core1=false and keep the old was_on-only
    // behaviour: core1 is already parked by the outer call, and at boot -- before
    // multicore_launch_core1() -- core1_parked is still false, so an unconditional
    // wait there would burn the full timeout on every early SD op.)
    bool parked = true;
    if (was_on || shutdown_core1) {
        parked = wait_for_core1_parked(50 * 1000);
        if (!parked) {
            printf("W core1 park timeout in shutdown_lcd\n");
        }
    }

    scanvideo_timing_enable(false);

    // Only reset core1 once it's confirmed parked. Unparked means it's live inside
    // scanvideo_begin_scanline_generation(), holding the video spinlock that core0's
    // feed IRQ needs -- killing it there is the same class of permanently-locked
    // spinlock the park loop was just fixed for. Sleeping with core1 merely parked
    // costs some power for one cycle; a stuck spinlock costs the whole session.
    if (shutdown_core1 && parked) {
        uint32_t ints = save_and_disable_interrupts();
        core1_doorbell_free();
        multicore_fifo_drain();
        multicore_reset_core1();
        core1_needs_launch = true;
        restore_interrupts(ints);
    }
}

void start_lcd(bool button_leds_restore, bool start_core1) {
    // For an image-holding freeze the panel was never powered off, so skip the early-out and
    // the power-on-reset/reconfig (which would blank + re-init it); just restart the video
    // engine and unpark core1 below.
    if (!lcd_keep_alive) {
        if (lcd_is_on()) {
            // Panel is already up, so skip the power-on-reset/reconfig (it would blank
            // and re-init a live panel). But do NOT bail out before the core1 relaunch
            // below: if shutdown_lcd() reset core1 while the panel stayed on, returning
            // here leaves core1 dead for the rest of the session (no scanout, nothing
            // ever relaunches it). Fall through in that one case to bring core1 back.
            if (!(start_core1 && core1_needs_launch)) return;
        } else {
            // start up core1 and lcd
            lcd_power_on_reset();
            init_spi_lcd();
            gpio_write(IOX_LCD_nCS, 0);
            lcd_config();
            gpio_write(IOX_LCD_nCS, 1);

            sleep_ms(1);
            // Give SPI pins back to SPI controller
            gpio_set_function(GPIO_SPI0_SCK, GPIO_FUNC_SPI);
            gpio_set_function(GPIO_SPI0_MOSI, GPIO_FUNC_SPI);
            gpio_set_function(GPIO_SPI0_MISO, GPIO_FUNC_SPI);
        }
    }

    __atomic_store_n(&core1_parked, false, __ATOMIC_RELEASE);

    // Relaunch only if shutdown_lcd() actually reset core1. If it declined to (park
    // timeout), core1 is still alive and merely parked on sd_busy -- the
    // set_sd_busy(false) below is all it needs, and handshaking with a running core1
    // would hang core0 in multicore_launch_core1().
    bool will_launch = start_core1 && core1_needs_launch;

#if SCANVIDEO_FEED_IRQ_ON_CORE1
    // core1 owns the feed IRQ. If we're relaunching core1 it restarts the engine
    // itself in main_core1; only restart it from here when core1 stays alive
    // (parked, e.g. display freeze/resume). This timing_enable won't touch the NVIC
    // (the fork's guard hands NVIC ownership to core1), it just restarts the engine.
    if (!will_launch) scanvideo_timing_enable(true);
#else
    scanvideo_timing_enable(true);
#endif

    // LEDs
    set_sd_busy(false);
    if (button_leds_restore) increase_button_brightness(saved_button_brightness);

    if (will_launch) {
        core1_needs_launch = false;
        multicore_launch_core1(main_core1);
    }
}

static inline void imu_sleep(void);
static inline void imu_wake(void);

void sleep_and_shutdown_peripherals() {
    // lcd nrst going low
    // audio en going low
    // sd nen going high
    // core1 shutdown
    // wfi on core0 for iox or select button

#if ENABLE_ESP
    // BT first, before core1 is reset and the CPU drops to 20MHz: this does UART
    // round trips to the ESP and can block a few hundred ms, which belongs at the
    // top of the teardown rather than in the middle of it. Disconnects the sink,
    // stops the tee and cuts the ESP's power for the duration -- asleep we produce
    // no audio, so a live A2DP link is a radio burning current to carry silence.
    // Remembered and reconnected by wakeup_and_start_peripherals().
    bt_link_suspend();
#endif

    shutdown_lcd(true, true);

    gpio_write(IOX_AUDIO_EN, 0);

    // imu_sleep();

    hyper_underclock_cpu(true); // goes to 20MHz

    sleep_ms(100);

    light_sleep_loop();
}

// Pocket variant: same teardown as sleep_and_shutdown_peripherals(), but sleeps
// in the pocket loop (wakes on leaving the pocket, not on a button press).
void sleep_and_shutdown_peripherals_pocket() {
#if ENABLE_ESP
    bt_link_suspend();   // see sleep_and_shutdown_peripherals()
#endif
    shutdown_lcd(true, true);
    gpio_write(IOX_AUDIO_EN, 0);
    hyper_underclock_cpu(true); // goes to 20MHz
    sleep_ms(100);
    light_sleep_loop_pocket();
}

// force_audio_off: caller guarantees audio is meant to stay down across the wake
// (e.g. the Steps app never uses audio) — skip the DAC/amp bring-up entirely.
void wakeup_and_start_peripherals(bool force_audio_off) {
    // clear iox int
    read_io_expander_states(0);

    // imu_wake();

    // In extreme battery save + power-save the audio amp is deliberately kept
    // powered down (extreme_powersave_enter cut IOX_AUDIO_EN). Don't spin the DAC
    // back up on wake — it wastes ~100ms+ and power, and every audio call below
    // would I2C a DAC that's meant to stay off. The mode setters own the amp's
    // power state; leave it untouched here. (Alarm wakes run MODE_NORMAL, so they
    // still bring audio up normally.)
#if ENABLE_EXTREME_BATTERY_SAVE
    bool keep_audio_off = force_audio_off || (run_mode == MODE_POWERSAVE);
#else
    bool keep_audio_off = force_audio_off;
#endif

    // DAC powered back on (needs time since LDO starts up too)
    if (!keep_audio_off) gpio_write(IOX_AUDIO_EN, 1);

    // CPU Clock
    underclock_cpu(false); // takes us back to 300MHz and steps voltage back up properly.
    if (run_mode == MODE_POWERSAVE) underclock_cpu(true); // will take us to 180MHz

    start_lcd(true, true);

#if ENABLE_POWERSAVE_GRAM_HOLD
    // start_lcd reconfigures the panel (B6h back to DM=1 live DOTCLK). If we woke
    // back into power-save the glass is again driven by the slow 180MHz refresh and
    // flickers, so re-latch the internal-oscillator GRAM self-refresh hold that
    // ig_set_mode_powersave applied. (See lcd_hold_from_gram in gpu.h. Off by
    // default — the hold trades flicker for scroll tearing.)
    if (run_mode == MODE_POWERSAVE) lcd_hold_from_gram(true);
#endif

    if (!keep_audio_off) {
        // Audio again (the rail came back up at the top of the wake)
        setup_dac_after_rail_up();

        // setup_dac() unconditionally powers the speaker amp back on. The auto
        // headphone routing (in read_volume) only switches the speaker off on the
        // *edge* of headphones being inserted — but across sleep prev_headphones_present
        // still equals the current state, so that edge never fires and the speaker
        // plays alongside the headphones. Force a fresh re-evaluation like a cold
        // boot: detect now, then invert prev so the next read_volume re-applies the
        // correct routing for whichever way the jack is. (No-op in SPK+HP mode,
        // where both outputs are meant to stay on.)
        detect_headphones();
        prev_headphones_present = !headphones_present;

        // The re-init wiped the DAC's volume: set volume + mute state from the
        // knob once it has settled (the pot is on the rail we just raised --
        // audio.h audio_volume_resync), then read_volume() settles routing.
        audio_volume_resync();
        read_volume();
    }

    // The clock may have crossed the day/night boundary while asleep — apply the
    // correct profile now (instant, no fade, since the screen just came back).
    night_profile_tick(false);

#if ENABLE_ESP
    // Re-power the ESP and start trying to get the pre-sleep sink back. Returns
    // immediately (a cold ESP needs ~500ms before it can answer, and a sink can
    // take seconds to accept): bt_link_service(), called from the app loops, does
    // the waiting. Until it lands, audio plays through the DAC we just re-inited
    // above — which is also where it stays if the sink never returns. No-op if
    // nothing was suspended.
#if ENABLE_EXTREME_BATTERY_SAVE && ESP_BT_OFF_IN_POWERSAVE
    // ...unless we are waking straight back INTO extreme battery save (the in-game
    // menu lets you sleep from it). That mode produces no audio at all, so there
    // would be nothing for a reconnected sink to play — and its own suspend is
    // what put the link down. Leave it down; extreme_powersave_exit() resumes it
    // when the mode really ends.
    if (run_mode != MODE_POWERSAVE)
#endif
        bt_link_resume();
#endif
}

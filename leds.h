// Brightness is a 16-bit duty on a 0..6400 (= LED_PWM_WRAP+1) scale, so the PWM
// period has 6400 counts and the dimmest non-zero step is 1/6400 (~16x lower than
// the old 1/256). This is a straight 25x widening of the historical 0..255 scale
// (LED_SCALE below), so any constant that used to be expressed against 255/256 is
// just multiplied by 25. See reconfigure_led_pwm_for_underclock() / LED_PWM_WRAP.
#define LED_SCALE 25                 // 0..255 (old) -> 0..6375; full = 6400
#define MAX_BRIGHTNESS 6400          // full-on duty (= LED_PWM_WRAP + 1)
#define MIN_BRIGHTNESS 0

#define HIGHEST_BRIGHTNESS_LEVEL 5760  // top menu level (~90%, was 230/256)
#define LOWEST_BRIGHTNESS_LEVEL 0

#define DEFAULT_LED_DC 650           // ~10% (brightness_levels[6]); was 26/256

// Duty Cycle Values (0..MAX_BRIGHTNESS)
uint16_t lcd_led_duty_cycle = DEFAULT_LED_DC;
uint16_t pwr_led_duty_cycle = DEFAULT_LED_DC;
uint16_t button_led_duty_cycle = DEFAULT_LED_DC;

// ============================================================
// Night profile (auto day/night brightness) — runtime state.
// Declared here (before sd.h) so persistence in sd.h can read it.
// The *active* profile's live values live in the duty-cycle vars above;
// these arrays hold the *inactive* profile's last-known values so we can
// swap back without a save. Index 0=lcd, 1=button, 2=power.
// Loaded from /settings/system.bin at boot (see read_system_settings).
// ============================================================
typedef enum {
    NIGHT_MODE_AUTO = 0,   // follow the clock
    NIGHT_MODE_ON   = 1,   // force night profile (lets you tune it any time)
    NIGHT_MODE_OFF  = 2,   // disabled, always day profile
    NIGHT_MODE_COUNT = 3
} night_mode_t;

#define NIGHT_PROFILE_DAY   0
#define NIGHT_PROFILE_NIGHT 1

// Night-profile factory defaults: L4 display, L2 buttons.
// (L4 = brightness_levels[3] = 120 on the 16-step display curve;
//  L2 = button_brightness_levels[1] = 40 on the 6-step button curve.)
#define NIGHT_DEFAULT_LCD_DC  120  // L4 display
#define NIGHT_DEFAULT_BTN_DC  40   // L2 buttons

uint16_t g_day_brightness[3]   = { DEFAULT_LED_DC, DEFAULT_LED_DC, DEFAULT_LED_DC };
uint16_t g_night_brightness[3] = { NIGHT_DEFAULT_LCD_DC, NIGHT_DEFAULT_BTN_DC, NIGHT_DEFAULT_LCD_DC };
uint8_t g_active_profile      = NIGHT_PROFILE_DAY;  // which profile the live LEDs reflect
uint8_t g_night_mode          = NIGHT_MODE_AUTO;
uint8_t g_night_start_hour    = 19;  // 7 PM
uint8_t g_night_end_hour      = 7;   // 7 AM

// Perceptual DISPLAY-backlight curve in 16-bit duty (0..MAX_BRIGHTNESS), 6400-count period @ 25kHz.
// HW-tuned. L1 (idx0) is a true 0 = off; idx1 (~0.14%) sits at the backlight driver's minimum-pulse
// floor so L2 is the dimmest visible glow, then the low/mid steps spread out so each is distinct.
// Going denser at the very bottom (e.g. 1,3,8) fails — those sub-floor pulses all collapse into one
// faint level that never looks off. Tweak display levels here only (buttons are separate, below).
static const uint16_t brightness_levels[16] = {
    LOWEST_BRIGHTNESS_LEVEL,  9,   25,  120,  260,  420, DEFAULT_LED_DC,  920,
    1270, 1700, 2220, 2850, 3550, 4300, 5050, HIGHEST_BRIGHTNESS_LEVEL
};

// Generalized LED Configuration Function
void config_led(uint8_t gpio_num, uint16_t duty_cycle, bool is_active_low) {
    gpio_set_function(gpio_num, GPIO_FUNC_PWM);
    uint slice_num = pwm_gpio_to_slice_num(gpio_num);
    uint channel = pwm_gpio_to_channel(gpio_num);
    pwm_set_wrap(slice_num, LED_PWM_WRAP);
    uint16_t actual_duty_cycle = is_active_low ? (uint16_t)(LED_PWM_WRAP - duty_cycle) : duty_cycle;
    pwm_set_chan_level(slice_num, channel, actual_duty_cycle);
    pwm_set_enabled(slice_num, true);
}

#if FAULT_LED_BEACON
// Proof-of-life for the hard-fault handler. Declared in settings.h (which is
// included before gpio.h/global.h, so it can't see these constants) and called
// as the very first thing hardfault_handler_c does. Raw PWM register writes:
// no stdio, no UART, no clock changes, nothing that can block. If a forced
// crash does NOT light this, the handler was never entered and the problem is
// upstream of every line in it.
// Two independent, opposite-direction signals so neither can be mistaken for
// the LED's normal state: the LCD backlight goes OFF (screen goes dark — the
// most obvious thing on the device) and the power LED goes to FULL. Only
// meaningful when the handler then parks (HARDFAULT_HOLD=1); if it reboots
// straight after, both are undone within ~15ms and you will see nothing.
void fault_led_beacon(void) {
    uint s_pwr = pwm_gpio_to_slice_num(GPIO_PWR_LED);
    uint c_pwr = pwm_gpio_to_channel(GPIO_PWR_LED);
    pwm_set_wrap(s_pwr, LED_PWM_WRAP);
    pwm_set_chan_level(s_pwr, c_pwr, LED_PWM_WRAP);   // power LED -> full
    pwm_set_enabled(s_pwr, true);

    uint s_lcd = pwm_gpio_to_slice_num(GPIO_LCD_LED);
    uint c_lcd = pwm_gpio_to_channel(GPIO_LCD_LED);
    pwm_set_chan_level(s_lcd, c_lcd, 0);              // backlight -> off
    pwm_set_enabled(s_lcd, true);
}
#endif

void deconfig_led(uint8_t gpio_num) {
    uint slice_num = pwm_gpio_to_slice_num(gpio_num);
    pwm_set_enabled(slice_num, false);
}
void deconfig_leds(bool keep_pwr) {
    deconfig_led(GPIO_BUTTON_LED);
    deconfig_led(GPIO_LCD_LED);
    if (!keep_pwr) deconfig_led(GPIO_PWR_LED);
}

// Function to set up a fast blinking LED with PWM
void setup_fast_blink(uint8_t gpio_num, uint16_t blink_period_ms, bool is_active_low) {
    // Configure the GPIO for PWM
    gpio_set_function(gpio_num, GPIO_FUNC_PWM);
    uint slice_num = pwm_gpio_to_slice_num(gpio_num);
    uint channel = pwm_gpio_to_channel(gpio_num);

    // Set PWM wrap for smooth transitions
    uint16_t wrap = 255; // Max value for 8-bit resolution
    pwm_set_wrap(slice_num, wrap);

    // Calculate duty cycles
    uint8_t on_duty_cycle = is_active_low ? 0 : wrap;
    uint8_t off_duty_cycle = is_active_low ? wrap : 0;

    // Set PWM configuration
    pwm_set_chan_level(slice_num, channel, on_duty_cycle);
    pwm_set_enabled(slice_num, true);

    // Configure the PWM frequency to achieve the desired blink period
    uint32_t clock_divider = (125000000 * blink_period_ms) / (wrap * 1000);
    pwm_set_clkdiv(slice_num, clock_divider);
}

uint16_t increase_clamp(uint16_t val, uint16_t step) {
    if (val > MAX_BRIGHTNESS - step) return MAX_BRIGHTNESS;
    return val + step;
}

uint16_t decrease_clamp(uint16_t val, uint16_t step) {
    if (val < step) return 0;
    return val - step;
}

// Function to Adjust Brightness
void adjust_brightness(uint8_t gpio_num, uint16_t *current_duty_cycle, uint16_t step, bool increase, bool is_active_low) {
    uint16_t new_duty_cycle = increase
                             ? (*current_duty_cycle + step > MAX_BRIGHTNESS ? MAX_BRIGHTNESS : *current_duty_cycle + step)
                             : (*current_duty_cycle < step ? MIN_BRIGHTNESS : *current_duty_cycle - step);

    uint slice_num = pwm_gpio_to_slice_num(gpio_num);
    uint channel = pwm_gpio_to_channel(gpio_num);
    uint16_t actual_duty_cycle = is_active_low ? (uint16_t)(LED_PWM_WRAP - new_duty_cycle) : new_duty_cycle;
    pwm_set_chan_level(slice_num, channel, actual_duty_cycle);

    *current_duty_cycle = new_duty_cycle;
}

// LED Configuration Wrapper
void config_leds() {
    reconfigure_led_pwm_for_underclock(false);

    config_led(GPIO_LCD_LED, lcd_led_duty_cycle, false);    // Active High
    config_led(GPIO_PWR_LED, pwr_led_duty_cycle, false);    // Active High
    config_led(GPIO_BUTTON_LED, button_led_duty_cycle, false); // Active High
}

void increase_lcd_brightness(uint16_t step) {
    adjust_brightness(GPIO_LCD_LED, &lcd_led_duty_cycle, step, true, false);
}
void decrease_lcd_brightness(uint16_t step) {
    adjust_brightness(GPIO_LCD_LED, &lcd_led_duty_cycle, step, false, false);
}

// Set the LCD backlight PWM directly without modifying lcd_led_duty_cycle.
// Use this for BFI strobe so the saved brightness value stays correct.
static inline void lcd_set_pwm_direct(uint16_t level) {
    pwm_set_chan_level(pwm_gpio_to_slice_num(GPIO_LCD_LED),
                      pwm_gpio_to_channel(GPIO_LCD_LED), level);
}

void increase_pwr_brightness(uint16_t step) {
    adjust_brightness(GPIO_PWR_LED, &pwr_led_duty_cycle, step, true, false);
}
void decrease_pwr_brightness(uint16_t step) {
    adjust_brightness(GPIO_PWR_LED, &pwr_led_duty_cycle, step, false, false);
}

void increase_button_brightness(uint16_t step) {
    adjust_brightness(GPIO_BUTTON_LED, &button_led_duty_cycle, step, true, false);
}
void decrease_button_brightness(uint16_t step) {
    adjust_brightness(GPIO_BUTTON_LED, &button_led_duty_cycle, step, false, false);
}

uint16_t get_next_brightness_level(uint16_t current, bool increase) {
    int idx = 0;

    // Find the nearest lower/equal level
    for (int i = 0; i < 16; i++) {
        if (current <= brightness_levels[i]) {
            idx = i;
            break;
        }
        idx = 15; // default to top if above all
    }

    if (increase) {
        if (idx < 15) idx++;
    } else {
        if (idx > 0) idx--;
    }

    return brightness_levels[idx];
}

// Generic helper for any LED
void step_brightness(uint8_t gpio, uint16_t *duty, bool increase, bool is_active_low) {
    uint16_t target = get_next_brightness_level(*duty, increase);
    *duty = target;
    uint slice = pwm_gpio_to_slice_num(gpio);
    uint channel = pwm_gpio_to_channel(gpio);
    uint16_t actual = is_active_low ? (uint16_t)(LED_PWM_WRAP - target) : target;
    pwm_set_chan_level(slice, channel, actual);
}

void step_lcd_brightness(bool increase) {
    step_brightness(GPIO_LCD_LED, &lcd_led_duty_cycle, increase, false);
}

void step_pwr_brightness(bool increase) {
    step_brightness(GPIO_PWR_LED, &pwr_led_duty_cycle, increase, false);
}


// 6-step button curve in 16-bit duty (0..MAX_BRIGHTNESS); idx2 = DEFAULT_LED_DC so the boot default
// lands on a level, idx1 is the new low floor (well under the old 1/256).
static const uint16_t button_brightness_levels[6] = {LOWEST_BRIGHTNESS_LEVEL, 40, DEFAULT_LED_DC, 1800, 3500, HIGHEST_BRIGHTNESS_LEVEL};

// Map a live duty <-> its curve level index. Used by persistence (sd.h) to store a
// resolution-independent level index instead of the raw 16-bit duty. Nearest-lower match.
static int brightness_to_index(uint16_t duty) {
    for (int i = 15; i >= 0; i--) if (duty >= brightness_levels[i]) return i;
    return 0;
}
static uint16_t index_to_brightness(int idx) {
    if (idx < 0) idx = 0; if (idx > 15) idx = 15;
    return brightness_levels[idx];
}
static int button_brightness_to_index(uint16_t duty) {
    for (int i = 5; i >= 0; i--) if (duty >= button_brightness_levels[i]) return i;
    return 0;
}
static uint16_t index_to_button_brightness(int idx) {
    if (idx < 0) idx = 0; if (idx > 5) idx = 5;
    return button_brightness_levels[idx];
}

uint16_t get_next_button_brightness(uint16_t current, bool increase) {
    int idx = 0;

    // Find the closest brightness level
    for (int i = 0; i < 6; i++) {
        if (current <= button_brightness_levels[i]) {
            idx = i;
            break;
        }
        idx = 5; // max level
    }

    // Step up or down
    if (increase) {
        if (idx < 5) idx++;
    } else {
        if (idx > 0) idx--;
    }

    return button_brightness_levels[idx];
}

void step_button_brightness(bool increase) {
    uint16_t target = get_next_button_brightness(button_led_duty_cycle, increase);
    button_led_duty_cycle = target;

    uint slice = pwm_gpio_to_slice_num(GPIO_BUTTON_LED);
    uint channel = pwm_gpio_to_channel(GPIO_BUTTON_LED);
    pwm_set_chan_level(slice, channel, target);
}


// Globals
bool increasing = true;
// Low-power flash SPEED: phase units advanced per 40ms tick. Bigger = faster
// breathe (fewer ticks per half-cycle). Set by battery level in battery.h
// (see LOW_POWER_THRESHOLD tiers). Default = slow warning speed.
uint16_t step = 1;

// Low-power breathe: ramp in PERCEPTUAL (gamma) space, not linear duty.
// At the 25kHz carrier the LED's light output is ~linear with duty, but the eye
// is logarithmic, so a constant additive duty step snaps to near-full and holds
// ("stuck at a single level"). Squaring a linear phase (gamma ~2.0) spreads the
// visible breathe across the whole cycle, the way the old 625kHz sub-driver-min
// low end used to for free. See project_led_pwm_carrier.
// PHASE_MAX = ramp resolution/base length; `step` = phase advance/tick = speed.
// @16: step=1 -> 16 ticks -> ~0.64s half-breathe; step=2 -> ~0.32s; step=4 -> ~0.16s.
#define PWR_FLASH_PHASE_MAX 16
int pwr_flash_phase = 0;

bool pwr_led_timer_callback(repeating_timer_t *rt) {
    if (increasing) {
        pwr_flash_phase += step;
        if (pwr_flash_phase >= PWR_FLASH_PHASE_MAX) {
            pwr_flash_phase = PWR_FLASH_PHASE_MAX;
            increasing = false;
        }
    } else {
        pwr_flash_phase -= step;
        if (pwr_flash_phase <= 0) {
            pwr_flash_phase = 0;
            increasing = true;
        }
    }

    // duty = (phase / PHASE_MAX)^2 * MAX_BRIGHTNESS  (gamma ~2.0)
    uint32_t p = (uint32_t)pwr_flash_phase;
    uint16_t duty = (uint16_t)((p * p * (uint32_t)MAX_BRIGHTNESS) /
                               (PWR_FLASH_PHASE_MAX * PWR_FLASH_PHASE_MAX));
    pwr_led_duty_cycle = duty;
    pwm_set_chan_level(pwm_gpio_to_slice_num(GPIO_PWR_LED),
                       pwm_gpio_to_channel(GPIO_PWR_LED), duty);

    // watchdog_update();
    return true; // keep running
}

uint16_t prev_pwr_led_duty_cycle;

void setup_pwr_led_flash(uint32_t interval_ms) {
#if !TIE_PWR_LED_TO_LCD
    prev_pwr_led_duty_cycle = pwr_led_duty_cycle; // Save current brightness
#endif
    pwr_flash_phase = 0;   // always start the breathe from the bottom
    increasing = true;
    if (!add_repeating_timer_ms(interval_ms, pwr_led_timer_callback, NULL, &pwr_led_timer)) {
        printf("Failed to add repeating timer\n");
    }
}

void remove_pwr_led_flash() {
    cancel_repeating_timer(&pwr_led_timer);
    decrease_pwr_brightness(MAX_BRIGHTNESS); // Turn off LED
    pwr_led_duty_cycle = TIE_PWR_LED_TO_LCD ? lcd_led_duty_cycle : prev_pwr_led_duty_cycle; // Restore brightness
    increase_pwr_brightness(pwr_led_duty_cycle); // Apply restored brightness
}

// ================================================================
// Heartbeat pulse animation for PWR LED (two quick beats + pause)
// Uses the same style: increase_pwr_brightness(), decrease_pwr_brightness(),
// pwr_led_duty_cycle, MIN_BRIGHTNESS, MAX_BRIGHTNESS, step, repeating_timer_t.
// ================================================================

// This one is really nice for low power

// Heartbeat state machine
typedef enum {
    HB_RISE_1,
    HB_FALL_1,
    HB_GAP_1,     // short gap after first beat
    HB_RISE_2,
    HB_FALL_2,
    HB_PAUSE      // longer pause before repeating
} hb_state_t;

static hb_state_t hb_state = HB_RISE_1;

// Counters for timing gaps/pauses (measured in timer ticks)
static uint16_t hb_ticks_left = 0;

// Tuning knobs (in ticks). With interval_ms=10:
//  HB_GAP_1=6  -> 60ms
//  HB_PAUSE=40 -> 400ms
static uint16_t hb_gap1_ticks   = 6;
static uint16_t hb_pause_ticks  = 40;

// Beat amplitudes (duty targets)
static uint16_t hb_peak1 = 0;  // set on start
static uint16_t hb_peak2 = 0;  // set on start
static uint16_t hb_base  = 0;  // MIN_BRIGHTNESS typically

// Speed per phase (duty delta per tick) — ×LED_SCALE off the old 0..255 values
static uint16_t hb_step_rise1 = 10 * LED_SCALE;
static uint16_t hb_step_fall1 = 14 * LED_SCALE;
static uint16_t hb_step_rise2 = 18 * LED_SCALE; // second beat is snappier
static uint16_t hb_step_fall2 = 16 * LED_SCALE;

// Optional: independent direction flag (kept similar to your style)
static bool hb_increasing = true;

bool pwr_led_heartbeat_timer_callback(repeating_timer_t *rt) {
    // Handle "wait" phases (gap/pause) without touching brightness
    if (hb_state == HB_GAP_1 || hb_state == HB_PAUSE) {
        if (hb_ticks_left > 0) hb_ticks_left--;
        if (hb_ticks_left == 0) {
            hb_state = (hb_state == HB_GAP_1) ? HB_RISE_2 : HB_RISE_1;
            hb_increasing = true;
        }
        return true;
    }

    switch (hb_state) {
        case HB_RISE_1:
            hb_increasing = true;
            increase_pwr_brightness(hb_step_rise1);
            if (pwr_led_duty_cycle >= hb_peak1) {
                pwr_led_duty_cycle = hb_peak1;
                hb_state = HB_FALL_1;
                hb_increasing = false;
            }
            break;

        case HB_FALL_1:
            hb_increasing = false;
            decrease_pwr_brightness(hb_step_fall1);
            if (pwr_led_duty_cycle <= hb_base) {
                pwr_led_duty_cycle = hb_base;
                hb_state = HB_GAP_1;
                hb_ticks_left = hb_gap1_ticks;
            }
            break;

        case HB_RISE_2:
            hb_increasing = true;
            increase_pwr_brightness(hb_step_rise2);
            if (pwr_led_duty_cycle >= hb_peak2) {
                pwr_led_duty_cycle = hb_peak2;
                hb_state = HB_FALL_2;
                hb_increasing = false;
            }
            break;

        case HB_FALL_2:
            hb_increasing = false;
            decrease_pwr_brightness(hb_step_fall2);
            if (pwr_led_duty_cycle <= hb_base) {
                pwr_led_duty_cycle = hb_base;
                hb_state = HB_PAUSE;
                hb_ticks_left = hb_pause_ticks;
            }
            break;

        default:
            hb_state = HB_RISE_1;
            hb_increasing = true;
            break;
    }

    return true;
}

// You can reuse your existing prev_pwr_led_duty_cycle and timer handle.
// Use either 10ms, 12ms (slow), or 5ms (fast)
void setup_pwr_led_heartbeat(uint32_t interval_ms) {
#if !TIE_PWR_LED_TO_LCD
    prev_pwr_led_duty_cycle = pwr_led_duty_cycle; // Save current brightness
#endif

    // Base is your minimum (or you can set it to current brightness if you want)
    hb_base = MIN_BRIGHTNESS;

    // Two peaks: first is stronger, second is a bit smaller (classic heartbeat feel)
    hb_peak1 = (uint16_t)(MAX_BRIGHTNESS);
    hb_peak2 = (uint16_t)((uint32_t)MAX_BRIGHTNESS * 70 / 100); // ~70% of max

    // Reset state machine
    hb_state = HB_RISE_1;
    hb_increasing = true;
    hb_ticks_left = 0;

    // Force starting point at base (optional)
    if (pwr_led_duty_cycle > hb_base) {
        decrease_pwr_brightness(MAX_BRIGHTNESS);
        pwr_led_duty_cycle = hb_base;
        increase_pwr_brightness(pwr_led_duty_cycle);
    }

    if (!add_repeating_timer_ms(interval_ms, pwr_led_heartbeat_timer_callback, NULL, &pwr_led_timer)) {
        printf("Failed to add repeating timer\n");
    }
}

// ================================================================
// Simple "double pulse": bright -> dim -> bright quickly -> dim (repeat)
// interval_ms controls the feel (10ms is a good default)
// ================================================================
// Faster pulse than the heartbeat.. could be used for critical low power

typedef enum {
    PULSE_RISE1,
    PULSE_FALL1,
    PULSE_RISE2,
    PULSE_FALL2,
    PULSE_PAUSE
} pulse_state_t;

static pulse_state_t pulse_state = PULSE_RISE1;
static uint16_t pulse_wait_ticks = 0;

// Tuning (in timer ticks)
static uint16_t pulse_pause_ticks = 20;   // pause after the double pulse
static uint8_t  pulse_peak1_pct   = 100;  // first peak strength (% of MAX)
static uint8_t  pulse_peak2_pct   = 70;   // second peak strength (% of MAX)

// Speeds (duty per tick) — ×LED_SCALE off the old 0..255 values
static uint16_t pulse_step1_up   = 10 * LED_SCALE;
static uint16_t pulse_step1_down = 14 * LED_SCALE;
static uint16_t pulse_step2_up   = 18 * LED_SCALE;     // quicker second pulse up
static uint16_t pulse_step2_down = 16 * LED_SCALE;

static uint16_t pulse_base;   // usually MIN_BRIGHTNESS
static uint16_t pulse_peak1;  // computed
static uint16_t pulse_peak2;  // computed

bool pwr_led_simple_pulse_timer_callback(repeating_timer_t *rt) {
    if (pulse_state == PULSE_PAUSE) {
        if (pulse_wait_ticks) pulse_wait_ticks--;
        if (!pulse_wait_ticks) pulse_state = PULSE_RISE1;
        return true;
    }

    switch (pulse_state) {
        case PULSE_RISE1:
            increase_pwr_brightness(pulse_step1_up);
            if (pwr_led_duty_cycle >= pulse_peak1) {
                pwr_led_duty_cycle = pulse_peak1;
                pulse_state = PULSE_FALL1;
            }
            break;

        case PULSE_FALL1:
            decrease_pwr_brightness(pulse_step1_down);
            if (pwr_led_duty_cycle <= pulse_base) {
                pwr_led_duty_cycle = pulse_base;
                pulse_state = PULSE_RISE2;
            }
            break;

        case PULSE_RISE2:
            increase_pwr_brightness(pulse_step2_up);
            if (pwr_led_duty_cycle >= pulse_peak2) {
                pwr_led_duty_cycle = pulse_peak2;
                pulse_state = PULSE_FALL2;
            }
            break;

        case PULSE_FALL2:
            decrease_pwr_brightness(pulse_step2_down);
            if (pwr_led_duty_cycle <= pulse_base) {
                pwr_led_duty_cycle = pulse_base;
                pulse_state = PULSE_PAUSE;
                pulse_wait_ticks = pulse_pause_ticks;
            }
            break;

        default:
            pulse_state = PULSE_RISE1;
            break;
    }

    return true;
}

void setup_pwr_led_simple_pulse(uint32_t interval_ms) {
#if !TIE_PWR_LED_TO_LCD
    prev_pwr_led_duty_cycle = pwr_led_duty_cycle; // Save current brightness
#endif

    pulse_base  = MIN_BRIGHTNESS;
    pulse_peak1 = (uint16_t)((uint32_t)MAX_BRIGHTNESS * pulse_peak1_pct / 100);
    pulse_peak2 = (uint16_t)((uint32_t)MAX_BRIGHTNESS * pulse_peak2_pct / 100);

    // Start from base (optional but makes it consistent)
    decrease_pwr_brightness(MAX_BRIGHTNESS);
    pwr_led_duty_cycle = pulse_base;
    increase_pwr_brightness(pwr_led_duty_cycle);

    pulse_state = PULSE_RISE1;
    pulse_wait_ticks = 0;

    if (!add_repeating_timer_ms(interval_ms, pwr_led_simple_pulse_timer_callback, NULL, &pwr_led_timer)) {
        printf("Failed to add repeating timer\n");
    }
}

// Bright -> Dim -> (quick) Bright -> Dim, repeat.
// Never turns fully off (dim is clamped above MIN_BRIGHTNESS).
// This ones mid.. not as complex as the other 2
bool pwr_led_double_pulse_timer_callback(repeating_timer_t *rt) {
    // 0: rise1->bright, 1: fall1->dim, 2: rise2 quick->bright, 3: fall2->dim
    static uint8_t phase = 0;

    // Pick your two levels (edit these 2 numbers only)
    const uint16_t BRIGHT = MAX_BRIGHTNESS/2;            // peak level
    const uint16_t DIM    = 15 * LED_SCALE;             // never off

    // Step sizes (second rise is quicker)
    const uint16_t STEP_SLOW = step;                    // use your global step
    const uint16_t STEP_FAST = (uint16_t)(step * 2);    // quick pulse

    switch (phase) {
        case 0: // up to BRIGHT
            increase_pwr_brightness(STEP_SLOW);
            if (pwr_led_duty_cycle >= BRIGHT) {
                pwr_led_duty_cycle = BRIGHT;
                phase = 1;
            }
            break;

        case 1: // down to DIM
            decrease_pwr_brightness(STEP_SLOW);
            if (pwr_led_duty_cycle <= DIM) {
                pwr_led_duty_cycle = DIM;
                phase = 2;
            }
            break;

        case 2: // quick up to BRIGHT
            increase_pwr_brightness(STEP_FAST);
            if (pwr_led_duty_cycle >= BRIGHT) {
                pwr_led_duty_cycle = BRIGHT;
                phase = 3;
            }
            break;

        default: // 3: down to DIM
            decrease_pwr_brightness(STEP_SLOW);
            if (pwr_led_duty_cycle <= DIM) {
                pwr_led_duty_cycle = DIM;
                phase = 0;
            }
            break;
    }

    return true;
}

void setup_pwr_led_double_pulse(uint32_t interval_ms) {
#if !TIE_PWR_LED_TO_LCD
    prev_pwr_led_duty_cycle = pwr_led_duty_cycle;
#endif
    if (!add_repeating_timer_ms(interval_ms, pwr_led_double_pulse_timer_callback, NULL, &pwr_led_timer)) {
        printf("Failed to add repeating timer\n");
    }
}

// LED Fade in on start up here
// Target brightness for each LED at startup
uint16_t lcd_target_brightness    = DEFAULT_LED_DC;
uint16_t pwr_target_brightness    = DEFAULT_LED_DC;
uint16_t button_target_brightness = DEFAULT_LED_DC;

static repeating_timer_t led_ramp_timer;
volatile bool led_ramp_done = false; // flag you can check in main()

#define BRIGHTNESS_STEP  1
#define RAMP_INTERVAL_MS 25

typedef struct {
    uint gpio;
    uint16_t *duty;
    uint16_t *target;
    bool is_active_low;
} led_ramp_t;

static led_ramp_t led_ramps[] = {
    { GPIO_LCD_LED,    &lcd_led_duty_cycle,    &lcd_target_brightness,    false },
    { GPIO_PWR_LED,    &pwr_led_duty_cycle,    &pwr_target_brightness,    false },
    { GPIO_BUTTON_LED, &button_led_duty_cycle, &button_target_brightness, false },
};

bool led_ramp_timer_callback(repeating_timer_t *rt) {
    bool all_done = true;

    for (size_t i = 0; i < count_of(led_ramps); ++i) {
        led_ramp_t *l = &led_ramps[i];
        uint16_t duty   = *(l->duty);
        uint16_t target = *(l->target);

        if (duty < target) {
            // Progress of current fade (0–1)
            float progress = (float)duty / (float)target;

            // Desired total fade duration scales slightly with brightness
            // Lower brightness = shorter fade, but never instant
            float min_fade_ms = 300.0f;  // fade time for very dim targets
            float max_fade_ms = 900.0f;  // fade time for max brightness
            float fade_time_ms = min_fade_ms + (max_fade_ms - min_fade_ms) * (target / (float)MAX_BRIGHTNESS);

            // Calculate how many timer ticks we’ll run in total
            float total_ticks = fade_time_ms / (float)RAMP_INTERVAL_MS;

            // Smooth easing function: starts slow, speeds up, then slows near the end
            float eased = progress * progress * (3 - 2 * progress); // smoothstep(0,1,progress)

            // Dynamic step size so that we finish near target within fade_time_ms
            float step_f = ((float)target / total_ticks) * (0.6f + 0.8f * eased);

            uint16_t step = (uint16_t)(step_f < 1 ? 1 : step_f);

            uint16_t remaining = (uint16_t)(target - duty);
            if (step > remaining) step = remaining;   // prevents overshoot

            adjust_brightness(l->gpio, l->duty, step, true, l->is_active_low);

            if (*(l->duty) < target) all_done = false;
            else *(l->duty) = target; // hard clamp
        }
    }

    if (all_done) {
        led_ramp_done = true;
        return false;
    }

    return true;
}

void fade_in_leds_startup(void) {
    // start from zero
    lcd_led_duty_cycle = MIN_BRIGHTNESS;
    pwr_led_duty_cycle = MIN_BRIGHTNESS;
    button_led_duty_cycle = MIN_BRIGHTNESS;

    config_leds(); // configure PWM channels at 0

    if (!add_repeating_timer_ms(RAMP_INTERVAL_MS, led_ramp_timer_callback, NULL, &led_ramp_timer)) {
        printf("Failed to add led ramp timer\n");
    }
}

#define BRIGHTNESS_STEP_DOWN  (5 * LED_SCALE)
#define FADE_INTERVAL_MS 1
// Power-down fade uses the same ramp structure, just decreases
bool led_fadeout_timer_callback(repeating_timer_t *rt) {
    bool all_done = true;
    for (size_t i = 0; i < sizeof(led_ramps)/sizeof(led_ramps[0]); ++i) {
        led_ramp_t *l = &led_ramps[i];
        if (*(l->duty) > MIN_BRIGHTNESS) {
            adjust_brightness(l->gpio, l->duty, BRIGHTNESS_STEP_DOWN, false, l->is_active_low); // decrease
            if (*(l->duty) > MIN_BRIGHTNESS) all_done = false;
        }
    }

    if (all_done) {
        led_ramp_done = true;       // reuse the same flag
        deconfig_leds(false);       // optional: turn off LEDs
        return false;               // stop timer
    }
    return true; // keep running
}

void fade_out_leds_powerdown(void) {
    led_ramp_done = false;          // reuse flag

    if (!add_repeating_timer_ms(FADE_INTERVAL_MS, led_fadeout_timer_callback, NULL, &led_ramp_timer)) {
        printf("Failed to add led fadeout timer\n");
    }
}

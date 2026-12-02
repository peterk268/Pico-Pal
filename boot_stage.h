#ifndef BOOT_STAGE_H
#define BOOT_STAGE_H
/* ===========================================================================
 * Boot stage marks + "how did the last run end" record
 *
 * Built for the rare cold-boot hang (PWR LED blinks, goes dark, nothing fades
 * in -- project notes). Since the boot tail is watched, that hang would now be
 * a silent 750ms watchdog reboot, and the "=== BOOT (wdt_reboot=1)" print that
 * says so is lost on USB CDC. So this keeps the evidence in watchdog scratch,
 * which survives a watchdog reset and is wiped by real power loss, and the next
 * boot appends ONE line to SETTINGS_DIR "/boot_log.txt" (boot_log_flush() in
 * sd.h). Nothing is written on a clean boot, so normally the file never exists.
 *
 *   scratch[0]  MAGIC | stage           the boot step that was RUNNING
 *   scratch[1]  (rtc.h's RTC-latch boot counter -- not ours)
 *   scratch[2]  faulting PC             set by the hardfault handler
 *   scratch[3]  FAULT_MAGIC | core      set by the hardfault handler
 *   scratch[4..7] the SDK's -- [4] tells a watchdog TIMEOUT from a
 *               watchdog_reboot() (watchdog_enable_caused_reboot()).
 *
 * Scratch dies with power, and the real symptom is a hang that NEVER reboots and
 * needs the switch toggled -- which wipes it. So each mark is also copied to
 * the RTC's battery-backed SRAM (boot_stage_persist() in rtc.h, once I2C is
 * up). The next boot finds a mark that never reached BS_DISPATCH and logs it as
 * CUT: boot stopped there and power went away. That is a toggled hang, but also
 * a switch-off or a dead battery mid-boot, or a deliberate reboot during boot
 * (an ESP flash, the SD gate) -- read CUT with that in mind. Marks before
 * BS_RTC_WAKE (no I2C yet) only exist in scratch.
 *
 * The scratch half is register-only: safe from the hardfault handler and before
 * stdio. The hardfault handler never calls BOOT_STAGE().
 * =========================================================================== */
#include "hardware/watchdog.h"
#include "hardware/structs/watchdog.h"

#define BOOT_STAGE_SCRATCH  0
#define BOOT_FAULT_PC       2
#define BOOT_FAULT_MARK     3
#define BOOT_STAGE_MAGIC    0xB5700000u   /* low byte = stage */
#define BOOT_FAULT_MAGIC    0xFA170000u   /* low byte = core */

/* Each mark goes right BEFORE the step it names, so the last mark seen is the
 * step that never finished. Append only: the log prints names, but keep the
 * numbers stable anyway so old logs still read. */
enum {
	BS_NONE = 0,
	BS_CLOCK,        /* overclock_cpu() */
	BS_STDIO,        /* setup_default_uart() + stdio_init_all() */
	BS_I2C,          /* init_i2c() */
	BS_RTC_WAKE,     /* rtc_wake_boot_check() + initialize_rtc() */
	BS_BATTERY,      /* config_battery_monitor() */
	BS_IOX,          /* config_iox_ports() + battery check + ADC */
	BS_LCD,          /* LCD reset + config + DPI */
	BS_CORE1,        /* multicore_launch_core1() */
	BS_ESP,          /* ESP link bring-up */
	BS_AUDIO_EN,     /* SD/audio enables */
	BS_SETTINGS,     /* read_system_settings() -- the first SD mount */
	BS_RTC_SET,      /* RTC set-if-unset + AON sync + night profile */
	BS_STEPS,        /* step_counter_load() */
	BS_DAC,          /* setup_dac() */
	BS_I2S,          /* i2s_init() */
	BS_LED_PWM,      /* fade_in_leds_startup(): config_leds() -- LEDs go dark */
	BS_LED_TIMER,    /* fade_in_leds_startup(): add_repeating_timer_ms() */
	BS_SD_GATE,      /* sd_boot_gate() */
	BS_BOOT_LOG,     /* boot_log_flush() itself */
	BS_ESP_SPI,      /* ESP SPI + BT bring-up */
	BS_DISPATCH,     /* boot done: alarm resume, shortcuts, launcher, apps */
	BS_SLEEP_NAP,    /* sleep_nap_adopt() -- runs right after BS_SETTINGS */
	BS_COUNT
};

static const char *const boot_stage_names[BS_COUNT] = {
	"NONE", "CLOCK", "STDIO", "I2C", "RTC_WAKE", "BATTERY", "IOX", "LCD",
	"CORE1", "ESP", "AUDIO_EN", "SETTINGS", "RTC_SET", "STEPS", "DAC", "I2S",
	"LED_PWM", "LED_TIMER", "SD_GATE", "BOOT_LOG", "ESP_SPI", "DISPATCH",
	"SLEEP_NAP",
};

void boot_stage_persist(uint8_t stage);   /* rtc.h; a no-op until I2C is up */

static inline void boot_stage_set(uint8_t s) {
	watchdog_hw->scratch[BOOT_STAGE_SCRATCH] = BOOT_STAGE_MAGIC | s;
	boot_stage_persist(s);
}

#define BOOT_STAGE(s) boot_stage_set((uint8_t)(s))

/* The step running right now (BS_NONE before the first mark). */
static inline uint8_t boot_stage_current(void) {
	const uint32_t st = watchdog_hw->scratch[BOOT_STAGE_SCRATCH];
	return ((st & 0xFFFFFF00u) == BOOT_STAGE_MAGIC) ? (uint8_t)st : BS_NONE;
}

typedef enum { BOOT_PREV_CLEAN = 0, BOOT_PREV_HANG, BOOT_PREV_FAULT, BOOT_PREV_CUT } boot_prev_kind_t;

typedef struct {
	boot_prev_kind_t kind;
	uint8_t  stage;   /* BS_*, or BS_NONE if no mark survived */
	uint8_t  core;    /* FAULT only */
	uint32_t pc;      /* FAULT only */
} boot_prev_t;

boot_prev_t g_boot_prev;

static inline const char *boot_stage_name(uint8_t s) {
	return s < BS_COUNT ? boot_stage_names[s] : "?";
}

static inline const char *boot_prev_kind_name(boot_prev_kind_t k) {
	switch (k) {
	case BOOT_PREV_HANG:  return "HANG";    /* watchdog timeout, rebooted itself */
	case BOOT_PREV_FAULT: return "FAULT";   /* hardfault, rebooted itself */
	case BOOT_PREV_CUT:   return "CUT";     /* boot never finished, power went away */
	default:              return "CLEAN";
	}
}

/* The hardfault handler, just before its watchdog_reboot(). */
static inline void boot_stage_note_fault(uint32_t pc, uint32_t core) {
	watchdog_hw->scratch[BOOT_FAULT_PC]   = pc;
	watchdog_hw->scratch[BOOT_FAULT_MARK] = BOOT_FAULT_MAGIC | (core & 0xFFu);
}

/* FIRST thing in main(): before any watchdog_enable(), which rewrites the
 * scratch[4] magic that tells a timeout from a deliberate reboot. Consumes the
 * record so it is reported once. */
static void boot_stage_capture(void) {
	const uint32_t st = watchdog_hw->scratch[BOOT_STAGE_SCRATCH];
	const uint32_t fm = watchdog_hw->scratch[BOOT_FAULT_MARK];
	g_boot_prev = (boot_prev_t){0};
	g_boot_prev.stage = ((st & 0xFFFFFF00u) == BOOT_STAGE_MAGIC) ? (uint8_t)st : BS_NONE;
	if (watchdog_hw->reason && (fm & 0xFFFF0000u) == BOOT_FAULT_MAGIC) {
		g_boot_prev.kind = BOOT_PREV_FAULT;
		g_boot_prev.core = (uint8_t)fm;
		g_boot_prev.pc   = watchdog_hw->scratch[BOOT_FAULT_PC];
	} else if (watchdog_enable_caused_reboot()) {
		g_boot_prev.kind = BOOT_PREV_HANG;
	}
	watchdog_hw->scratch[BOOT_STAGE_SCRATCH] = 0;
	watchdog_hw->scratch[BOOT_FAULT_PC]      = 0;
	watchdog_hw->scratch[BOOT_FAULT_MARK]    = 0;
}

#endif /* BOOT_STAGE_H */

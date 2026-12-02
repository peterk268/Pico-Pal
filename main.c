/* C Headers */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* RP2350 Headers */
#include <hardware/pio.h>
#include <hardware/clocks.h>
#include <hardware/dma.h>
#include "hardware/spi.h"
#include "hardware/i2c.h"
#include <hardware/sync.h>
#include <hardware/flash.h>
#include <hardware/timer.h>
#include <hardware/vreg.h>
#include <pico/bootrom.h>
#include <pico/stdio.h>
#include <pico/stdlib.h>
#include <pico/multicore.h>
#include <sys/unistd.h>
#include <hardware/irq.h>
#include "hardware/pwm.h"
#include "hardware/powman.h"
#include "pico/sleep.h"
#include "hardware/adc.h"
#include "hardware/watchdog.h"
#include "pico/scanvideo.h"
#include "pico/scanvideo/composable_scanline.h"
#if ENABLE_PSRAM
#include "sparkfun_pico/sfe_pico.h"
#endif

// Essential headers
#include "settings.h"
#include "gpio.h"
#include "esp_link.h"
#include "esp_link_spi.h"

/* Project headers */
#include "hedley.h"
#include "minigb_apu.h"
#include "mystery_gift.h" /* virtual Gen-2 Mystery Gift IR partner; must precede walnut_cgb.h */
#include "walnut_cgb.h"
#include "sdcard.h"
#include "i2s.h"
#include "gbcolors.h"
#include "lvgl.h"
#define DR_MP3_IMPLEMENTATION
#include "dr_mp3.h"
#define DR_WAV_IMPLEMENTATION
#include "dr_wav.h"
#define DR_FLAC_IMPLEMENTATION
#include "dr_flac.h"

/* Main Modularization */
#include "emu_core.h" /* emulator-core interface; gb_core.h implements it for GB */
#include "prototypes.h"
#include "global.h"
// Reusable stack high-water probe (no-op unless built with STACK_PROBE_DEBUG=1).
// stack_probe_paint() once early, stack_probe_report("tag") anywhere.
#include "stack_probe.h"
#include "leds.h"
#include "gpu.h"
#include "gb.h"
#if ENABLE_PSRAM
#include "psram.h"
#endif
#include "jpeg.h"  /* baseline JPEG -> RGB565 (TJpgDec); used by sd.h + photo_viewer.h */
#include "sd.h"
#include "audio.h"
#include "rtc.h"
#include "gen2_clock.h" /* Gen 2 in-game clock sync; needs gb_rtc_wall_now() from rtc.h */
#include "gb_core.h"    /* GB core adapter (g_core); needs rtc.h + gen2_clock.h */
#include "gg_core.h"    /* Game Gear core, front-end side (cores/gg) */
#include "nes_core.h"   /* NES core, front-end side (cores/nes); after gg_core.h */
#include "gba_core.h"   /* GBA core (Emerald), front-end side (cores/gba); after gg_core.h */
#include "night_profile.h"
#include "imu.h"
#include "step_counter.h"
#include "battery.h"
#include "mp3.h"
#include "imu_dash.h"
#include "in_game_menu.h"
#include "gg_bench.h"   /* GG_BENCH: hold SELECT at power-on (settings.h) */
#include "gba_bench.h"  /* GBA_BENCH: hold LEFT at power-on (settings.h) */
// After in_game_menu.h (shared menu model + draw_options_list), sd.h (settings
// dir + bars) and audio.h (the BT connect engine): the Bluetooth device screen.
#include "bluetooth.h"
#include "alarm.h"
#include "mp3_menu.h"
// After sd.h (bars + settings screen), in_game_menu.h + mp3_menu.h (shared menu
// builders) and mp3.h (audio-settings persistence): the home-screen Settings app.
#include "settings_app.h"
// After settings_app.h (run_prefs_submenu + the forward declaration it calls):
// Settings > Archive.
#include "archive.h"
#include "alarm_sounds.h"   /* alarm Sound / Sleep Sound picker; needs archive.h's arc_scan */
// After sd.h (PNG decoder, bars, launcher enum) + in_game_menu.h (pressed_edge):
// the home-screen Photo Viewer app.
#include "photo_viewer.h"
// After sd.h (bars/launcher), step_counter.h (daily total), battery.h (pocket
// sleep) and imu.h (pocket detect): the home-screen Steps / pedometer app.
#include "step_app.h"
// After sd.h (bars, launcher, mount retry) + battery.h: the home-screen Notes
// app. Before sd_gate.h, whose fresh-card setup pre-creates NOTES_ROOT.
#include "notes_app.h"
// After alarm.h so the format flow can pre-create ALARM_AUDIO_DIR too.
#include "sd_gate.h"
#include "sd_handover.h"   /* SD bus lease phase-0 proof; needs sd.h's mount retry */
// After sd.h (raw block API via the SD driver): USB mass storage -- the whole
// USB descriptor set plus the SCSI callbacks behind File Transfer's USB mode.
#include "usb_msc.h"
// After sd.h + usb_msc.h + esp_link.h + battery.h: the File Transfer app
// (APP_TRANSFER) -- USB mass storage, and Wi-Fi when there is an ESP to host it.
#include "file_transfer.h"
// After sd.h + esp_link.h + sd_handover.h + audio.h: the Cart app (APP_CART) --
// dump a real cartridge to the card, and write a save back onto it. It reuses
// sd_handover.h's job poller and ROM verify, so it must follow that include.
#include "cart_app.h"
// After gpu.h + esp_link.h: the "Updating Co-Processor" flash screen callback.
#include "esp_link_ui.h"
// After esp_link.h: the Pokewalker packet layer (framing, checksum, 0xAA
// whitening) and the Phase 1 probes. SHELVED 2026-08-27 -- IR/Pokewalker is
// deferred to a future external accessory (docs/pokewalker-handoff.md), so the
// header is only pulled in when a probe is actually enabled. The file stays in
// the tree; flipping PW_PROBE_TEST / PW_PROBE_TEST_B back on restores it.
//
// BOARD_HAS_IR_LED gates it as well now: v6 removed the emitter and receiver
// outright, so on that board these probes would drive an ESP pin that is wired
// to the cart port instead and fail with nothing to show for it. The #error is
// deliberate -- silently compiling out a test someone just switched ON is worse
// than refusing to build. The IR accessory (docs/cart-dumping.md N4) is how IR
// comes back on v6, and it will not use this path.
#if ENABLE_ESP && BOARD_HAS_IR_LED && (PW_PROBE_TEST || PW_PROBE_TEST_B)
#include "pokewalker.h"
#endif

// The game-only RAM block (linker_custom.ld): shared games-path code
// (GAME_RAM_FUNC: the ROM loader), then the running core's hot code (GB:
// PGB_HOT) and its static state (gb, the APU write queue) -- the core parts
// overlaid with every other core's. crt0 neither copies nor zeroes it, so its
// contents are undefined until one of the two functions below claims it --
// exactly one runs per boot.
extern char __game_ram_start__[], __game_ram_end__[];
extern char __game_code_start__[], __game_code_end__[], __game_code_source__[];
extern char __game_core_start__[], __game_core_end__[];
extern char __game_bss_start__[], __game_bss_end__[];

// Games path: copy the code in from flash and zero the state, as crt0 would
// have. Must run before the first emulator call, and is the reason the code and
// state stay at fixed SRAM addresses -- nothing here is malloc'd, so no heap
// state can ever push them into PSRAM.
//
// The shared part is loaded here, once, before the ROM picker -- the picker
// runs the ROM loader from it. A core's slice is made resident when a ROM of
// its system is about to start (emu_select_core); GB's is loaded up front too,
// as before.
static const emu_core_t *g_core_resident = NULL;   // whose slice is in SRAM now

#if USE_I2S_32BIT
// The 32-bit I2S copy of a frame's sound (the games loop's DAC path, ~5.8 KB),
// made on a session's first frame and freed when the session ends: a GBA
// session after a GB one needs that SRAM for its machine.
static int32_t *gb_stream_int32 = NULL;
#endif

static void load_core_slice(const emu_core_t *core) {
	memcpy(core->ram_code_start, core->ram_code_source,
	       (size_t)(core->ram_code_end - core->ram_code_start));
	memset(core->ram_bss_start, 0,
	       (size_t)(core->ram_bss_end - core->ram_bss_start));
	__dsb();
	__isb();   // the copied code is executed next; don't run ahead of the writes
	g_core_resident = core;
}

static void load_game_ram(void) {
	memcpy(__game_code_start__, __game_code_source__,
	       (size_t)(__game_code_end__ - __game_code_start__));
	load_core_slice(&gb_core);
}

// Point g_core at the core for the ROM just loaded (load_cart_rom_file set
// g_emu_sys from its name) and make that core's slice the resident one. A
// switch overwrites the other core's code and state, which is fine: nothing
// of a core outlives its game (its state is zeroed and re-initialised), and
// NOCROSSREFS (linker_custom.ld) keeps either from calling into the other.
static void emu_select_core(void) {
	g_core = (g_emu_sys == EMU_SYS_GG)  ? &gg_core :
	         (g_emu_sys == EMU_SYS_SMS) ? &sms_core :
#if ENABLE_GBA
	         (g_emu_sys == EMU_SYS_GBA) ? &gba_core :
#endif
	         (g_emu_sys == EMU_SYS_NES) ? &nes_core : &gb_core;
	if (g_core_resident != g_core) {
		printf("I core: %s slice resident\n", g_core->name);
		load_core_slice(g_core);
	}
}

// Every other app: hand the whole block to the SRAM heap as one contiguous run.
// Apps never return (every switch is a reboot), so once a non-game app is chosen
// nothing reaches the emulator again this boot: everything that does (gb_init,
// audio_init, audio_callback, save states, ROM loading, the FULL-scope in-game
// menu rows) is on the games path only. Call it right before the app's run_*(),
// never on a path that can fall through to the games loop.
static void donate_game_ram_to_heap(void) {
	size_t len = (size_t)(__game_ram_end__ - __game_ram_start__);
	bool ok = sfe_mem_sram_add_region(__game_ram_start__, len);
	printf("[MEM] game-only RAM -> heap: %u B (shared code %u + core code %u + core state %u) %s\n",
	       (unsigned)len,
	       (unsigned)(__game_code_end__ - __game_code_start__),
	       (unsigned)(__game_core_end__ - __game_core_start__),
	       (unsigned)(__game_bss_end__ - __game_bss_start__),
	       ok ? "ok" : "FAILED");
}

int main(void)
{
	// Before ANY watchdog_enable(): it overwrites what says the last run timed out.
	boot_stage_capture();
	set_up_select();
	BOOT_STAGE(BS_CLOCK);
	overclock_cpu(UNDERCLOCK_CPU_IN_NORMAL_EMULATION);

	watchdog_enable(WATCHDOG_STARTUP_TIMEOUT_MS, true);

	/* Initialise USB serial connection for debugging. */
	BOOT_STAGE(BS_STDIO);
	setup_default_uart();
	stdio_init_all();

	watchdog_update();
#if ENABLE_PSRAM
	enable_psram_cs1();
#endif

    setup_hold_power();
	watchdog_update();

#if I2C_HAS_TROUBLES
	sleep_ms(100); // this helps i2c to get things in order and prevent hangs
#endif
	// MARK: - I2C INIT
	BOOT_STAGE(BS_I2C);
	init_i2c();
	// Reads how the last boot ended in the RTC's battery-backed SRAM, then lets
	// every mark from here on be copied there.
	boot_stage_load_persisted();

	BOOT_STAGE(BS_RTC_WAKE);
#if BOARD_HAS_RTC_WAKE
	// Did the RTC alarm power us up? Recorded this early because the switch is
	// OFF on such a boot; the RTC itself keeps the rail up until the alarm
	// session is done, so nothing below needs to race to raise PWR_HOLD.
	rtc_wake_boot_check();
#endif

#if ENABLE_RTC
	initialize_rtc(RTC_DEFAULT_VALUE);
#endif

#if I2C_HAS_TROUBLES
	// this is needed a lot more than you'd think.. not really bro
	i2c_wait_ready(BAT_MONITOR_I2C_PORT, BAT_MONITOR_I2C_ADDR, 100);
#endif

	watchdog_update();

	// MARK: - Battery Monitor Config
	BOOT_STAGE(BS_BATTERY);
	config_battery_monitor();

	// Makes LED blink on power up with the phase in, I like it.
	// (Not on an RTC alarm wake: that boot happens in the dark.)
	config_led(GPIO_PWR_LED, g_rtc_woke ? 0 : MAX_BRIGHTNESS / 2, false);

	// Boot cause: wdt_reboot=1 => the previous run died on a WATCHDOG timeout (a
	// silent HANG/deadlock — no fault taken). =0 is a clean power-on/reset. Pairs
	// with the [HARDFAULT] dump: a fault prints its PC; a hang prints nothing and
	// just shows up here as wdt_reboot=1 on the next boot.
	printf("\n=== BOOT (wdt_reboot=%d) ===\n", (int)watchdog_caused_reboot());
	if (g_boot_prev.kind != BOOT_PREV_CLEAN)
		printf("=== last run: %s at stage %s ===\n",
		       boot_prev_kind_name(g_boot_prev.kind), boot_stage_name(g_boot_prev.stage));

    // MARK: - Initialise GPIO
	BOOT_STAGE(BS_IOX);
	config_iox_ports();
	// Set up sleep interrupt asap.
	// #warning "We'll come back to this at some point... well not really cause now we got power hold"
	// setup_switch_sleep();

	watchdog_update();

#if ENABLE_BAT_MONITORING && BAT_IMMEDIATE_CHECK
	// Trigger the battery check immediately
    process_bat_percent();
#endif
	// Set up a repeating timer for periodic tasks (RTC sync + battery monitoring)
    if (!add_repeating_timer_ms(BATTERY_TIMER_INTERVAL_MS, battery_timer_callback, NULL, &battery_timer)) {
        printf("Failed to add repeating timer\n");
    }
	// Initialize the ADC for GPIO_AUD_POT_ADC and nHP_DETECT
    init_adc(GPIO_AUD_POT_ADC);

	watchdog_update();

#if ENABLE_LCD && USE_IPS_LCD
	// Bring the LCD + core1/DPI up BEFORE the ESP link so the co-processor flash
	// can show an "Updating Co-Processor" screen. LCD config uses SPI0 then frees
	// it (setup_dpi deinits the SPI0 pins); the ESP link only uses uart1 + the
	// I2C IO-expander, so there is no bus conflict.
	BOOT_STAGE(BS_LCD);
	lcd_power_on_reset();
	init_spi_lcd();
	gpio_write(IOX_LCD_nCS, 0);
	lcd_config();
	gpio_write(IOX_LCD_nCS, 1);

	sleep_ms(1);
	gpio_deinit(GPIO_SPI0_SCK);
	gpio_deinit(GPIO_SPI0_MOSI);
	gpio_deinit(GPIO_SPI0_MISO);
	setup_dpi();

	/* Start Core1, which processes requests to the LCD. */
	putstdio("CORE1 ");
	BOOT_STAGE(BS_CORE1);
	multicore_launch_core1(main_core1);
	putstdio("LCD ");
#endif

	watchdog_update();

#if ESP_LINK_ENABLE
	// ESP32 co-processor link bring-up. Runs after LCD/core1 so a flash can draw
	// the "Updating Co-Processor" screen, and after the battery monitor (armed
	// above, priority) so a low-power board never begins a long flash.
	//
	// hold_power() latches PWR_HOLD high — it is OR'd with the physical power
	// switch into the 3V3 source-enable, so WHILE FLASHING the user CANNOT cut
	// power by flipping the switch off. That matters: a mid-write power loss could
	// brick the ESP (half-written bootloader). The only thing that can reset us
	// here is the startup watchdog (kept fed by the esp-serial-flasher port), and
	// only if we actually crash. On a successful flash esp_link reboots to verify
	// (power stays held across the reboot); release_power() below drops the latch
	// on the no-flash / up-to-date / fail paths so a switched-off board can still
	// shut down. The battery timer callback only sets a flag (its I2C read runs
	// later in the main loop), so it can't contend with the ESP's IOX strap writes.
	BOOT_STAGE(BS_ESP);
	hold_power();
	esp_link_set_ui_cb(esp_link_ui_event);
	esp_link_bringup_test();
	watchdog_update();
	release_power();
#endif

	// Enable Audio and SD Card -- ONE rail at a time, each switched on once.
	// This used to turn SD and audio on in a single IOX write, then cycle audio
	// off and on again: three inrush hits in 20ms, the first one doubled. A cold
	// boot on a low (3.52V), cold battery browned out right here and sat dark until
	// the switch was toggled (boot_log.txt 2026-10-27: CUT at AUDIO_EN). The off/on
	// cycle bought nothing: config_iox_ports() has held both rails off since
	// BS_IOX, on a warm reboot too, and setup_dac() soft-resets the codec anyway.
	BOOT_STAGE(BS_AUDIO_EN);
#if ENABLE_SDCARD || ENABLE_SOUND
	printf("Enabling Audio and SD Card\n");
#if !ENABLE_ESP
	// SD power first, on its own. (New HW, ENABLE_ESP: SD is hardwired-enabled
	// and IOX P16 is the ESP32 boot strap, so that bit is left alone -- driving it
	// low would force ESP download.)
	write_iox_port1(NO_UPDATE, NO_UPDATE, NO_UPDATE, NO_UPDATE, NO_UPDATE, NO_UPDATE, 0, NO_UPDATE);
	sleep_ms(10);   // let the card's inrush finish before the next load lands
#endif
# if ENABLE_SOUND
	gpio_write(IOX_AUDIO_EN, 1);   // DAC LDO + amp
	sleep_ms(10); // this is needed or audio won't work sometimes (LDO settle)
# endif
	// The DAC's I2C pins are on IOVDD (3V3, always up) but its RESET is tied to
	// this same LDO enable, so it leaves reset while DVDD is still ramping. A
	// core that wakes up scrambled can hold SDA, and since the IOX is on the same
	// bus, AUDIO_EN can then never be dropped again. Look at the bus right here so
	// the boot log names this step if that happens.
	i2c1_check_idle();
#endif

	last_filename_init();
	watchdog_update();
	BOOT_STAGE(BS_SETTINGS);
	const bool system_settings_ok = read_system_settings(&lcd_target_brightness, &button_target_brightness, &pwr_target_brightness, &manual_palette_selected, &wash_out_level, last_filename_raw, &auto_load_state, &crt_mode, &battery_resume_pending, &last_used_app);
	// Switched off while a game slept: that nap becomes the resume game (sd.h).
	BOOT_STAGE(BS_SLEEP_NAP);
	sleep_nap_adopt(system_settings_ok);
#if TIE_PWR_LED_TO_LCD
	pwr_target_brightness = lcd_target_brightness;
#endif
	// mcp7940n_init(RTC_I2C_PORT);
	// Doesn't work :P will crash.. sike changing i2c pull up to 1k from 5.1k fixed it :)
	BOOT_STAGE(BS_RTC_SET);
	printf("Setting RTC\n");
	mcp7940n_set_time_if_unset(RTC_I2C_PORT, &default_rtc);
	sync_aon_from_mcp7940n();  // FatFs reads aon_timer for SD file timestamps

	// Pick the day/night brightness profile from the wall clock so the startup
	// LED fade ramps straight to the correct profile (no double fade).
	night_profile_init_from_clock();

	// Start the hardware pedometer counting and resume today's step total from
	// SD (RTC is set + SD is usable by here). Best-effort: no-op if IMU/SD absent.
	BOOT_STAGE(BS_STEPS);
	step_counter_load();

	watchdog_update();
	// SD WILL HANDLE SPI INIT
	// gpio_set_function(GPIO_SPI0_SCK, GPIO_FUNC_SPI);
	// gpio_set_function(GPIO_SPI0_MOSI, GPIO_FUNC_SPI);
	// gpio_set_function(GPIO_SPI0_MISO, GPIO_FUNC_SPI);

	// gpio_set_slew_rate(GPIO_SPI0_SCK, GPIO_SLEW_RATE_FAST);
	// gpio_set_slew_rate(GPIO_SPI0_MOSI, GPIO_SLEW_RATE_FAST);
	// gpio_set_slew_rate(GPIO_SPI0_MISO, GPIO_SLEW_RATE_FAST);

    // MARK: - LCD SPI Config
	/* Set SPI clock to use high frequency. */
	// clock_configure(clk_peri, 0,
	// 		CLOCKS_CLK_PERI_CTRL_AUXSRC_VALUE_CLK_SYS,
	// 		125 * 1000 * 1000, 125 * 1000 * 1000);
	// spi_init(LCD_SPI, 30*1000*1000);
	// spi_set_format(LCD_SPI, 16, SPI_CPOL_0, SPI_CPHA_0, SPI_MSB_FIRST);

    // MARK: - I2S Config
#if ENABLE_SOUND
	// Allocate memory for the stream buffer
	stream=malloc(AUDIO_BUFFER_SIZE_BYTES);
    assert(stream!=NULL);
    memset(stream,0,AUDIO_BUFFER_SIZE_BYTES);  // Zero out the stream buffer
	
	BOOT_STAGE(BS_DAC);
	setup_dac();

	// If the mp3 application is selected we need to switch dma_trans_count to 2048.
	read_io_expander_states(0);

	// Buttons are active-low (held = 0), so "B held" is !gpio_read(IOX_B_B).
	// Without the '!', is_mp3_app was true on a normal boot (B released) and
	// the device jumped straight into MP3, only reaching the launcher when B
	// was held. GBC_MAIN_APP still flips the default if MP3 is the main app.
	is_mp3_app = (!gpio_read(IOX_B_B)) ^ GBC_MAIN_APP;

	// Initialize I2S sound driver
	i2s_config = i2s_get_default_config();
	i2s_config.sample_freq=AUDIO_SAMPLE_RATE;
#if ENABLE_STARTUP_SOUND
	// The power-on chime is fired as ONE DMA transfer out of dma_buf (chunked
	// streaming gaps audibly -- a single buffer has no refill slack, and nothing
	// can be allocated at the homescreen, where SRAM has ~8KB largest hole). So
	// size dma_buf for the chime HERE, at boot, while SRAM is still empty enough
	// to serve it -- this is an allocation size, not a realloc. It is the same
	// PCM_FRAME_COUNT the MP3/alarm paths use, so those cost nothing extra;
	// startup_chime_finish() drops it back to the gameplay size afterwards.
	i2s_config.dma_trans_count = PCM_FRAME_COUNT * I2S_DMA_WORDS_PER_FRAME;
#else
	i2s_config.dma_trans_count = (is_mp3_app ? PCM_FRAME_COUNT : AUDIO_SAMPLES) * I2S_DMA_WORDS_PER_FRAME;
#endif
	i2s_config.mclk_enabled = (USE_MCLK != 0);
	// Keep MCLK aligned with codec clock tree in setup_dac().
	i2s_config.mclk_mult = DAC_MCLK_FS_RATIO;

	i2s_volume(&i2s_config,0);
	BOOT_STAGE(BS_I2S);
	i2s_init(&i2s_config);

	volume_lut_init();	

	#warning "I should really have diagnostics for all my peripherals on start up"
	// sleep_ms(10);
	// check_dac();
#endif
	// This used to be a bare watchdog_disable(), which left the whole tail of boot
	// -- the LED fade, the SD gate, the ESP link -- with nothing watching it. A
	// hang anywhere in there was PERMANENT: the board sat lit up forever and had
	// to be power-cycled by hand. The disable now lives further down, just before
	// app dispatch, so a stall in the tail reboots on the same 750ms timeout as
	// the rest of boot. Just a pet: the dog is already armed at that timeout, and
	// the tail needs the counter reset because the last pet was before
	// setup_dac()/i2s_init() and nothing from here to app dispatch pets at all.
	watchdog_update();
	// CPU Starts overclocked then goes back to normal after initializing DPI
	// This is to prevent a bug where overclocking messes DPI timings.
#if UNDERCLOCK_CPU_IN_NORMAL_EMULATION
	overclock_cpu(false);
#endif

    // MARK: - PWM Set up
#if BOARD_HAS_RTC_WAKE
	if (g_rtc_woke) {
		// Woken for an alarm, most likely in a dark bedroom a minute before
		// the dawn window: configure the PWM but don't ramp anything up. The
		// sunrise drives every LED itself.
		lcd_led_duty_cycle = MIN_BRIGHTNESS;
		pwr_led_duty_cycle = MIN_BRIGHTNESS;
		button_led_duty_cycle = MIN_BRIGHTNESS;
		config_leds();
	} else
#endif
	fade_in_leds_startup();

#if ENABLE_SDCARD
	// SD card is required hardware. Before dispatching ANY app, make sure a
	// usable FAT32 card is present: a missing card used to crash through into an
	// app and boot-loop, and a non-FAT32 card had no recovery path. With a good
	// card this returns instantly and draws nothing; otherwise it blocks on an
	// on-screen prompt (insert/re-check, or erase+format to FAT32) until the card
	// is usable. Runs before alarm-resume and the held-button shortcuts so every
	// path is gated. (LCD, core1 and the LVGL buffers are all up by now.)
	BOOT_STAGE(BS_SD_GATE);
	sd_boot_gate();
	// sd_probe() owns the watchdog for the duration of the mount and DISABLES it
	// on the way out (deliberately -- the gate's on-screen prompts block on user
	// input and must not be watched). This one IS a real enable: without it the
	// rest of the tail runs unwatched again.
	//
	// NOTE if ENABLE_ESP is ever turned on: the ESP bring-up below sits inside
	// this 750ms window, and its longest unpetted gaps are esp_link_spi_init()
	// and the bt_devices_load() + bt_get_status() round trip. If either can
	// exceed 750ms this will reboot on a healthy board -- add a watchdog_update()
	// between them rather than widening the window.
	watchdog_enable(WATCHDOG_STARTUP_TIMEOUT_MS, true);

	// The card is proven: write down how the last run ended, if it ended badly.
	BOOT_STAGE(BS_BOOT_LOG);
	boot_log_flush();
#endif

#if ESP_LINK_ENABLE
	// --- Production init for the fat pipe (NOT a self-test) ---
	// Runs AFTER sd_boot_gate() so the shared spi0 peripheral is already
	// spi_init()'d by the SD driver (we only re-set baud/format + toggle
	// IOX_ESP_nCS per transaction). The ESP stays powered from the UART bring-up
	// above, and its SPI slave task is already armed.
	BOOT_STAGE(BS_ESP_SPI);
	esp_link_spi_init();

#if ESP_SPI_BRINGUP_TEST
	// Proves the framed ECHO loopback round-trips over the ~10MHz bus.
	esp_link_spi_bringup_test();
	// Ask the ESP (over the UART link) what its SPI slave actually saw — the
	// ESP console is disabled, so this is our only window into the slave side.
	esp_link_dump_spi_stats();
	watchdog_update();
#endif

	// Hand IOX P16 over from "ESP GPIO0 boot strap" to "runtime event line": ESP
	// bring-up/flashing is done by now, and every async BT event arrives as a
	// pulse on it (cleared by reading the IOX). Required in production, not a test.
	esp_event_line_enable();
	read_io_expander_states(0);          // drain any pending Port0 nINT source
	g_esp_event_pending = false;

#if ESP_SPI_BRINGUP_TEST
	// Phase A closed-loop check of that doorbell: ask the ESP to pulse GPIO0 and
	// confirm the edge arrives as an IOX nINT we can clear by reading the IOX.
	bool esp_evt_ok = false;
	if (esp_link_test_event()) {         // ESP toggles GPIO0, then ACKs
		for (int i = 0; i < 100; ++i) {  // up to ~100ms for the edge
			if (!gpio_read(GPIO_IOX_nINT)) {   // doorbell rang
				esp_evt_ok = esp_event_poll(); // read IOX Port1, confirm P16 edge, clear nINT
				break;
			}
			sleep_ms(1);
		}
	}
	printf("[esp_link] ESP event line %s\n", esp_evt_ok ? "OK" : "FAIL");
	g_esp_event_pending = false;         // consume the test edge
	watchdog_update();

	// Phase 0 RAM gate readout: how much ESP internal heap survives the BT stack
	// running alongside the SPI slave (one cheap query).
	uint8_t bt = esp_link_dump_heap();
	(void)bt;
#endif /* ESP_SPI_BRINGUP_TEST */

#if ENABLE_ESP && ESP_SD_BRINGUP_TEST
	// SD bus lease phase 0 (docs/esp-sd-handover.md): hand the shared spi0 bus to
	// the ESP as master and have it read sector 0 with the card's chip select held
	// low, then take the bus back. Groundwork for cart dumping. Runs here because
	// the card must be initialized (sd_boot_gate, above) and the ESP link must be
	// up — and before any app can touch the bus. Manages its own watchdog window:
	// the ESP's card init is far longer than the 750ms startup timeout.
	esp_link_sd_bringup_test();
	watchdog_update();
#endif

#if ENABLE_ESP && ESP_SD_FS_BRINGUP_TEST
	// SD lease phase 1 (docs/esp-sd-handover.md): the same lease, but the ESP
	// mounts FatFs on the card and writes a file we then verify byte-for-byte
	// from our own filesystem. Prerequisite for the WiFi File Transfer app.
	// Same placement reasoning as the phase-0 test above.
	esp_link_sd_fs_test();
	watchdog_update();
#endif

#if ENABLE_CART_PORT && ESP_CART_BRINGUP_TEST
	// Cart dumper ladder steps A/B/C (docs/cart-dumping.md §9.2): walk the rail
	// so it can be metered, loopback the shift registers with an EMPTY SLOT,
	// and — behind ESP_CART_PROBE_TEST — probe a real cartridge. Runs here for
	// the same reason the SD lease tests do: the ESP link must be up and no app
	// may be touching the bus yet. Unlike those, it needs no SD card at all.
	//
	// Blocking and human-driven when ESP_CART_RAIL_DWELL_MS is set (you are
	// holding a multimeter), so it feeds the watchdog itself.
	esp_link_cart_bringup_test();
	watchdog_update();
#endif

#if ENABLE_CART_PORT && ESP_ACC_PORT_TEST
	// Accessory-port pin check (docs/accessory-port.md): 3.3 V + ACC_EN, live
	// ACC_nINT/IN0/IN1, an I2C scan and SPI levels + loopback, dwelling on each
	// so the cart-edge pins can be metered. Same placement as the cart ladder:
	// link up, spi0 initialised by the SD driver, no app on the bus yet.
	esp_link_acc_port_test();
	watchdog_update();
#endif

#if ENABLE_CART_PORT && ESP_ACC_OLED_TEST
	// Accessory I2C demo: SSD1306 OLED on D2/D3. Same placement and reason as
	// the port test above.
	esp_link_acc_oled_test();
	watchdog_update();
#endif

#if ENABLE_CART_PORT && ESP_CART_FLASH_ID_TEST
	// Flashing step 1 (docs/cart-flashing.md §4): JEDEC software-ID + CFI query
	// against the cartridge's flash chip. Read-only with respect to the flash
	// array — no erase, no program — but it writes to the ROM window, which is
	// how the MBC is addressed, so it powers the slot down on the way out to
	// re-disable cartridge SRAM.
	//
	// Runs after the A/B/C ladder above because it only means anything once the
	// address bus and nRD are proven; it needs no SD card, so it sits here
	// rather than in sd_handover.h.
	esp_link_cart_flash_id_test();
	watchdog_update();
#endif

#if ENABLE_CART_PORT && ESP_CART_FLASH_REPAIR
	// Flashing step 2 (docs/cart-flashing.md): put erased boot sectors back from
	// a ROM on the card. Programs into already-blank flash, so NO erase is
	// involved and nothing here can widen the damage.
	//
	// IMMEDIATELY after the ID probe, and that ordering is required rather than
	// tidy: the probe is what discovers this die's command addressing (x16 in
	// BYTE mode, so every command address doubles) and what sets s_flash_known.
	// The repair refuses to run without it.
	//
	// BEFORE the dump test, because a cart with an erased sector 0 has no
	// Nintendo logo, and the logo IS the cart-detect on this connector -- so the
	// dump cannot even see the cartridge until this has run.
	esp_link_cart_flash_repair_test();
	watchdog_update();
#endif

#if ENABLE_CART_PORT && ESP_CART_DUMP_TEST
	// Cart ladder steps D/E (docs/cart-dumping.md §9.2): a REAL dump written by
	// the ESP straight onto the leased SD card, then verified from our own
	// filesystem after the bus comes back. Lives in sd_handover.h rather than
	// esp_link.c because, unlike A/B/C, it needs FatFs and the SD driver.
	//
	// Must run AFTER the A/B/C test above and after the card is mounted, and
	// before any app touches the bus. Manages its own watchdog window: it polls
	// the job and feeds the dog on every poll, so the window covers one round
	// trip rather than the whole multi-minute dump.
	esp_link_cart_dump_test();
	watchdog_update();
#endif

#if ENABLE_CART_PORT && ESP_CART_FLASH_WRITE_TEST
	// Flashing step 1b: prove a program cycle actually changes the array, not
	// just that the chip answers autoselect. Writes 4 bytes into already-blank
	// flash the game does not use; no erase, and it blank-checks the target
	// first and refuses if it is not 0xFF.
	//
	// Runs AFTER the dump above, not before it, and the order is deliberate:
	// this is the first thing in the whole ladder that leaves the cartridge
	// changed, so any backup has to already be on the card. Those 4 bytes land
	// in erased padding, but if the scratch bank aliases down into the banks a
	// dump actually reads, a later dump's CRC32 will differ from an earlier
	// one — and on a repro that CRC is the only identity the cart has.
	//
	// It consumes the unlock addressing the ID probe discovered, and refuses
	// to run if the chip was never identified.
	esp_link_cart_flash_write_test();
	watchdog_update();
#endif

#if ENABLE_CART_PORT && ESP_CART_FLASH_ERASE_TEST
	// Flashing step 1c: prove a sector erase takes. Erases the same 64 KB
	// sector step 1b wrote into, so a pass also undoes that write and leaves
	// the cartridge byte-identical to how it started.
	//
	// Manages its own watchdog window: one sector erase is ~900 ms typical and
	// up to ~3.6 s worst case, comparable to the whole 8 s window, so it feeds
	// the dog inside the completion poll rather than around it.
	esp_link_cart_flash_erase_test();
	watchdog_update();
#endif

#if ENABLE_CART_PORT && ESP_CART_FLASH_PROTECT_SCAN
	// Flashing step 1d: map which sectors are write protected. READ-ONLY —
	// autoselect's sector-protect-verify bit, no erase and no program. Runs
	// after the ID probe because it uses the addressing that probe discovers.
	esp_link_cart_flash_protect_scan();
	watchdog_update();
#endif

#if ENABLE_CART_PORT && ESP_CART_FLASH_ERASE_DIAG
	// Flashing step 1e: bisect the sector-0 erase failure. DESTRUCTIVE — erases
	// an 8 KB sector in bank 3 and then sector 0, so the header goes with it.
	// Runs from the console over peek/poke, the path step 1c already proved, so
	// a pass here localises the fault to the ESP-side job.
	esp_link_cart_flash_erase_diag();
	watchdog_update();
#endif


#if ENABLE_CART_PORT && ESP_CART_RESTORE_TEST
	// Cart ladder step F/G: RESTORE — this WRITES TO THE CARTRIDGE. Double
	// gated (see ESP_CART_RESTORE_I_HAVE_A_JUNK_CART in settings_esp_link.h);
	// it backs the cart's existing save up before writing and verifies by
	// reading back.
	esp_link_cart_restore_test();
	watchdog_update();
#endif

#if ENABLE_CART_PORT && ESP_CART_FLASH_TEST
	// Flashing steps 4-6 (docs/cart-flashing.md): ERASE THE CARTRIDGE AND WRITE
	// A NEW ROM ONTO IT from a file on the SD card, then verify by re-reading
	// the array and comparing CRC32 against the source.
	//
	// The most destructive thing in this boot sequence. Double-gated in
	// settings_esp_link.h; runs last of the cart tests so everything that only
	// READS has already had its say about whether the hardware is healthy.
	esp_link_cart_flash_test();
	watchdog_update();
#endif

#if ENABLE_ESP && BOARD_HAS_IR_LED && ESP_IR_BRINGUP_TEST
	// IR (docs/ir-and-pokewalker.md §7 Phase 0): configure the ESP's hardware
	// IrDA SIR encoder on the IR LED and push a known byte pattern through it.
	// Proves the command path and that UART2 accepted the IrDA config; it does
	// NOT prove light left the emitter -- this board has no receiver that can
	// hear SIR. That comes from Phase 1 Test A against the real Pokewalker.
	esp_link_ir_bringup_test();
	watchdog_update();
#endif

#if ENABLE_ESP && PW_PROBE_TEST
	// Pokewalker Phase 1 Test A (docs/ir-and-pokewalker.md §7 Phase 1): blast
	// well-formed 0xFA session-start packets at a real walker and watch ITS
	// screen -- an early error means it heard us, a late one means it did not.
	// Blocking and human-driven (~20 s of boot, with a countdown on serial), so
	// it stays behind PW_PROBE_TEST and goes back to 0 once it has been run.
	pokewalker_probe_test_a();
	watchdog_update();
#endif

#if ENABLE_ESP && PW_PROBE_TEST_B
	// Test B (docs/ir-and-pokewalker.md §7 Phase 1): does a TX-only device get
	// past the session ID? Read-only -- the only session-carrying packet it
	// sends is 0xF4 (disconnect), which is session-checked but writes nothing.
	pokewalker_probe_test_b();
	watchdog_update();
#endif

#if ENABLE_ESP
	// --- Bluetooth: pairing store + auto-connect ---------------------------
	// Replaces the Phase-0/1 serial bring-up tests (scan-and-connect-the-first,
	// and the hardcoded ESP_BT_AUTO_CONNECT_MAC): pairing now lives in
	// bt_devices.bin and is driven from the "Bluetooth ->" menu (bluetooth.h).
	//
	// The sweep is ASYNCHRONOUS -- it hands each candidate to the same connect
	// engine the sleep/power-save wake uses, and the app loops step it via
	// bt_audio_service(). Boot is never blocked waiting for headphones that may
	// be in a case on the other side of the room.
	bt_devices_load();

	// Only sweep if the ESP actually has a BT stack. Without this a non-BT ESP
	// image would burn the full per-candidate window on every paired device
	// before giving up. It WAITS for the stack (bounded) rather than asking once:
	// since ESP fw 1.43 the link answers ~0.8 s before Bluetooth is up -- the
	// ESP brings it up in the background -- so a single early ask reads OFF on a
	// perfectly good image. The boot work above has usually covered most of
	// that already. Only when there is a sweep to run, so a boot with
	// auto-connect off or nothing paired never waits at all.
	bool bt_stack_up = false;
	if (bt_auto_connect_enabled() && bt_slot_count_used() > 0)
		bt_stack_up = bt_esp_wait_stack(ESP_BT_STACK_READY_MS);
	if (bt_stack_up) bt_auto_connect_start();

	// THE INVARIANT: the ESP is powered only while it has something to do. If no
	// sweep started (auto-connect off, nothing paired, no BT stack) the radio goes
	// straight back down and only a menu action brings it up again.
	if (!bt_link_busy()) bt_link_power_down();
	watchdog_update();
#endif
#endif

	// End of the watched tail. Everything past this point blocks on the user --
	// alarm-resume shows a cancel prompt, the launcher waits for a button, the
	// apps run their own loops -- and none of them pet the dog, so it cannot stay
	// armed any further than here.
	BOOT_STAGE(BS_DISPATCH);
	//
	// Except on an RTC wake: that path never waits on the user (both prompts are
	// skipped for it) and goes straight into the sleep loop / sunrise, which arm
	// their own. A hang in between with the latch up would never end.
#if BOARD_HAS_RTC_WAKE
	if (g_rtc_woke) watchdog_enable(ALARM_WDT_TIMEOUT_MS, true);
	else
#endif
	watchdog_disable();

	// Crash/brownout resume: if an alarm was armed and we lost power UNEXPECTEDLY
	// (a clean switch-off disarms it), pick up where we left off — gated by the
	// wall clock and an on-screen cancel prompt. Never returns if it resumes.
	// With BOARD_HAS_RTC_WAKE this is also where an RTC power-up becomes the
	// sunrise, and where an early switch-on is offered the chance to cancel.
	alarm_resume_if_pending();
#if BOARD_HAS_RTC_WAKE
	// Back here = a normal boot: a wake it discarded with the switch ON (the
	// switch-off case powers down inside). Don't take the dog into the launcher.
	watchdog_disable();
#endif

#if GG_BENCH
	// Game Gear benchmark (gg_bench.h): RIGHT held at power-on. Never returns.
	// (Not SELECT: holding it at power-on enters the bootloader.)
	if (!gpio_read(IOX_B_RIGHT)) {
#if ENABLE_SOUND && ENABLE_STARTUP_SOUND
		startup_chime_finish();   // no chime on a bypass; reclaim the chime-sized dma_buf
#endif
#if ENABLE_ESP
		bt_app_release_esp();
#endif
		gg_bench_run();
	}
#endif
#if GBA_BENCH
	// Emerald benchmark (gba_bench.h): LEFT held at power-on. Never returns.
	if (!gpio_read(IOX_B_LEFT)) {
#if ENABLE_SOUND && ENABLE_STARTUP_SOUND
		startup_chime_finish();
#endif
#if ENABLE_ESP
		bt_app_release_esp();
#endif
		gba_bench_run();
	}
#endif

	// Held-button fast-boot shortcuts BYPASS the home screen entirely:
	//   UP = Alarm, DOWN = G-Meter, B = Music, A = Games, START = resume state.
	// Each path updates last_used_app so the app's save-on-shutdown persists it
	// (the launcher uses it to pre-select and drive the boot-time auto-launch).
	if (!gpio_read(IOX_B_UP)) {
		last_used_app = APP_ALARM;
		// Alarm sleep sound decodes PCM_FRAME_COUNT frames/chunk; the boot-time
		// I2S DMA was sized for GBC, so give it the larger MP3-sized buffer.
#if ENABLE_SOUND
		i2s_resize_dma(&i2s_config, PCM_FRAME_COUNT * I2S_DMA_WORDS_PER_FRAME);
#endif
#if ENABLE_ESP
		// These shortcuts BYPASS the launcher, so its "no audio for BT here ->
		// drop the radio" dispatch never runs. Do it by hand for the two non-audio
		// apps, or a boot auto-connect sweep would keep the ESP up — and the alarm
		// sound goes through the DAC, which a BT hand-over parks in reset.
		bt_app_release_esp();
#endif
		donate_game_ram_to_heap(); run_alarm_clock();
		while (1) { tight_loop_contents(); }
	}
	if (!gpio_read(IOX_B_DOWN)) {
		last_used_app = APP_GMETER;
#if ENABLE_SOUND && ENABLE_STARTUP_SOUND
		startup_chime_finish();   // no chime on a bypass; reclaim the chime-sized dma_buf
#endif
		underclock_cpu(true); // 10mA saved
#if ENABLE_ESP
		bt_app_release_esp();   // no audio here either — see the Alarm path above
#endif
		donate_game_ram_to_heap(); run_gmeter_dashboard();
		while (1) { tight_loop_contents(); }
	}
	if (is_mp3_app) {
		last_used_app = APP_MUSIC;
		// hyper_underclock_cpu(true); // ~52mA consumed, 62mA with regular underclock, 75mA with overclock
		donate_game_ram_to_heap(); play_mp3_stream(NULL);
		while (1) { tight_loop_contents(); }
	}

	bool hold_games = !gpio_read(IOX_B_A);     // A held -> straight to ROM picker
	bool hold_start = !gpio_read(IOX_B_START); // START held -> resume saved game state
	if (hold_games || hold_start || battery_resume_pending) {
		last_used_app = APP_GAMES;
	}

	// No bypass shortcut held: show the 320x288 home / launcher screen.
	if (!(hold_games || hold_start || battery_resume_pending)) {
		launcher_app_t chosen = run_launcher();
#if ENABLE_SOUND && ENABLE_STARTUP_SOUND
		// Backstop join for the power-on chime the launcher started. Its own loop
		// normally finishes the chime long before this, but every dispatch
		// path below can i2s_resize_dma(), which assumes nothing is in flight on
		// the shared audio DMA channel -- so guarantee it rather than assume it.
		// Almost always already done, in which case this costs nothing.
		startup_chime_finish();
#endif

		sleep_ms(10); // let the launcher clean up
		if (chosen == APP_ALARM)  {
#if ENABLE_SOUND
			i2s_resize_dma(&i2s_config, PCM_FRAME_COUNT * I2S_DMA_WORDS_PER_FRAME);
#endif
			donate_game_ram_to_heap(); run_alarm_clock();
			while (1) { tight_loop_contents(); }
		}
		if (chosen == APP_MUSIC)  {
			// Boot-time I2S DMA was sized for GBC; MP3 needs the larger buffer.
			is_mp3_app = true;
#if ENABLE_SOUND
			i2s_resize_dma(&i2s_config, PCM_FRAME_COUNT * I2S_DMA_WORDS_PER_FRAME);
#endif
			donate_game_ram_to_heap(); play_mp3_stream(NULL);
			while (1) { tight_loop_contents(); }
		}
		if (chosen == APP_GMETER) { underclock_cpu(true); donate_game_ram_to_heap(); run_gmeter_dashboard(); while (1) { tight_loop_contents(); } }
		// Photos: full-screen SD screenshot/picture browser (B/Exit reboots home).
		if (chosen == APP_PHOTOS) { donate_game_ram_to_heap(); run_photo_viewer(); while (1) { tight_loop_contents(); } }
		// Notes: plain-text notes in /notes (B reboots home). docs/notes-app.md.
		if (chosen == APP_NOTES)  { donate_game_ram_to_heap(); run_notes_app(); while (1) { tight_loop_contents(); } }
		// Steps: pedometer dashboard (big daily total; sleeps in-pocket; B reboots home).
		if (chosen == APP_STEPS)  { donate_game_ram_to_heap(); run_step_app(); while (1) { tight_loop_contents(); } }
		// Settings: edit prefs, then B saves (system.bin + mp3.bin) and reboots.
		// Transfer: USB mass storage, plus Wi-Fi file drop where there is
		// an ESP. USB needs no co-processor, so this is no longer ESP-gated.
		if (chosen == APP_TRANSFER) { donate_game_ram_to_heap(); run_file_transfer_app(); while (1) { tight_loop_contents(); } }
		if (chosen == APP_SETTINGS) { donate_game_ram_to_heap(); run_settings_app(); while (1) { tight_loop_contents(); } }
#if ENABLE_CART_PORT
		// Cart: dump the cartridge in the slot / write a save back (B reboots home).
		if (chosen == APP_CART) { donate_game_ram_to_heap(); run_cart_app(); while (1) { tight_loop_contents(); } }
#endif
		// APP_GAMES -> fall through to the games loop below (normal ROM picker).
	}

#if ENABLE_SOUND && ENABLE_STARTUP_SOUND
	// Games is reachable WITHOUT the launcher (A / START held, or a battery
	// resume), so those paths never hit the join after run_launcher(). Do it here:
	// gameplay's i2s_dma_write() copies dma_trans_count words out of the much
	// smaller gb_stream_int32, so a still-chime-sized dma_buf would read off the
	// end of it. Idempotent -- normally already done.
	startup_chime_finish();
#endif

// Every path that reaches the games loop passes here exactly once, before the
// ROM picker, the battery resume or anything else can call into the emulator.
load_game_ram();

// MARK: - Infinite Loop
while(true)
{
	read_io_expander_states(0);
	force_auto_load = !gpio_read(IOX_B_START) || battery_resume_pending;
	// MARK: - ROM File selector
#if ENABLE_SDCARD && ENABLE_ROM_SELECTOR
	if (battery_resume_pending && last_filename_raw[0] != '\0') {
		// Battery died mid-game then recharged: bypass picker, jump straight back in.
		// If the ROM doesn't fully load, fall back to the picker instead of running
		// a truncated buffer -- this path has no UI of its own to report into, and
		// load_cart_rom_file has already freed `rom` and re-inited the card.
		if (!load_cart_rom_file(last_filename_raw, true)) {
			printf("W battery-resume load failed -- falling back to the ROM picker\n");
			force_auto_load = false;
			if (g_rom_load_missing) rom_resume_forget();
			rom_file_selector();
		}
	} else {
		// Picker may set force_auto_load = true if the user presses START there.
		rom_file_selector();
	}
	// Consume the one-shot flag; next save persists it cleared.
	battery_resume_pending = false;
#endif

	// Set by the in-game menu's "Restart Game" row (see restart_rom below).
	// A restart re-enters the init block WITHOUT going back through the picker,
	// so the ROM already in PSRAM is reused as-is.
	bool rom_restarting = false;
restart_rom:
    __atomic_store_n(&show_gui, false, __ATOMIC_RELEASE);
    __atomic_store_n(&emu_active, true, __ATOMIC_RELEASE);


	// MARK: - Core for this ROM
	// load_cart_rom_file() set g_emu_sys from the ROM's name; make that core
	// the running one (and its RAM slice resident) before anything calls it.
	emu_select_core();

#if ENABLE_GBA
	if (g_emu_sys == EMU_SYS_GBA) {
	// MARK: - Initialise GBA context
	// Fresh ROM: the session loads the recompiled image, the ROM's chunks and
	// the machine itself (gba_core.h; load_cart_rom_file only checked the
	// file). Restart Game: a console reset, then the .sav the menu just wrote.
	if (!gba_session_start(rom_restarting)) goto out;
	emu_btn = 0;
	emu_btn_prev = 0;
	putstdio("GBA ");
	if (rom_restarting && run_mode != MODE_NORMAL)
		g_core->set_frame_skip(true);
	} else
#endif
	if (g_emu_sys == EMU_SYS_NES) {
	// MARK: - Initialise NES context
	// Fresh ROM: the core takes the iNES image in `rom`. Restart Game: a
	// console reset that keeps the battery RAM (nes_core.h nes_session_start).
	if (!nes_session_start(rom_restarting)) goto out;
	emu_btn = 0;
	emu_btn_prev = 0;
	putstdio("NES ");
	if (rom_restarting && run_mode != MODE_NORMAL)
		g_core->set_frame_skip(true);
	} else if (g_emu_sys == EMU_SYS_GG || g_emu_sys == EMU_SYS_SMS) {
	// MARK: - Initialise GG / SMS context
	// Fresh ROM: the core takes the image in `rom`. Restart Game: a console
	// reset that keeps the cart RAM (gg_core.h gg_session_start). The Master
	// System also switches core1 to indexed frames.
	if (!gg_session_start(rom_restarting, g_emu_sys == EMU_SYS_GG)) goto out;
	emu_btn = 0;
	emu_btn_prev = 0;
	putstdio(g_emu_sys == EMU_SYS_GG ? "GG " : "SMS ");
	// As on the GB path: a restart while Turbo / Battery Saving is on must
	// keep skipping frames (a fresh load always starts in MODE_NORMAL).
	if (rom_restarting && run_mode != MODE_NORMAL)
		g_core->set_frame_skip(true);
	} else {
	// MARK: - Initialise GB context
	// (Unchanged GB setup; kept unindented inside the else.)
	// On a restart the existing cart-RAM block is kept: it holds the live
	// battery save (a power cycle doesn't clear cart RAM on real hardware).
	// Sized from the header -- 32KB SRAM normally, 64/128KB in PSRAM for the
	// carts that ask for it (global.h).
	if (!rom_restarting)
		gb_alloc_ram(gb_cart_ram_need(rom));
	else {
		// Restart = cold boot: wipe the console's own memories so a game that
		// sniffs stale WRAM can't take this for a soft reset. gb_reset() only
		// clears VRAM, and only on the no-bootrom path. Cart RAM is NOT touched.
		memset(gb.wram, 0, sizeof(gb.wram));
		memset(gb.vram, 0, sizeof(gb.vram));
		memset(gb.oam,  0, sizeof(gb.oam));
	}
	ret = gb_init(&gb, &gb_rom_read, &gb_rom_read16, &gb_rom_read32,
		      &gb_cart_ram_read, &gb_cart_ram_write, &gb_error, NULL);
	// gb_init() released every button inside the core (joypad = 0xFF); start the
	// front-end button state the same way. Buttons still held come back on the
	// next IOX nINT read, exactly as they did when the core's byte was the state.
	emu_btn = 0;
	emu_btn_prev = 0;

	// Enable the opcode-fetch fast path (WGB_ROM_FETCH_FAST in __gb_step_cpu). Valid
	// only because `rom` is ONE flat malloc'd image, so gb_rom_read(gb, addr) is exactly
	// rom[addr] -- which lets the hot loop skip the veneer into XIP flash and the
	// gb_rom_read_16bit function-pointer call on every single instruction.
	// MUST be re-assigned here on every load: `rom` is freed and re-malloc'd per ROM, so
	// a stale pointer would fetch from a dead buffer. gb_init() defaults it to NULL, and
	// NULL simply falls back to __gb_read16 for everything.
	gb.rom_base = rom;
#if ENABLE_BOOTROM
	printf("Setting Boorom");
	gb_set_bootrom(&gb, dmg_bootrom_read); // attach boot ROM
	gb_reset(&gb); // apply boot ROM
	printf("Resetting GB");
#endif
	putstdio("GB ");

	if(ret != GB_INIT_NO_ERROR)
	{
		printf("Error: %d\n", ret);
		goto out;
	}

	// MARK: - Cartridge clock (MBC3 + TIMER carts)
	// Make the hardware RTC the cart clock's metronome instead of emulated
	// cycles: one real second = one cart second, so the in-game clock cannot
	// drift in turbo, in menus or through SD reads. gb_rtc_wall_apply() below
	// feeds it. The game still owns the register VALUES (Gen 2 rewrites them).
	// The readability check is the fallback path: with a dead or never-set
	// MCP7940N there is nothing to drive the clock from, so leave the core's
	// cycle tick in charge rather than freezing the cart clock outright.
	gb.rtc_external = gb_cart_has_rtc(&gb) && (sd_wall_clock_unix() != 0);
	printf("Cart RTC: %s\n", gb.rtc_external ? "wall clock" : "emulated");

	// Locate a Gen 2 game's clock offset block once, so gen2_clock_poll() in
	// the frame loop can keep the in-game clock on the system clock by itself.
	gen2_clock_init(&gb);

	// MARK: - MBC7 accelerometer (Kirby Tilt 'n' Tumble, Command Master, ...)
	// A blank 93LC56 EEPROM reads 0xFF; pre-fill the 256-byte cart RAM backing
	// store so a save-less cart matches real hardware. read_cart_ram_file()
	// (called later) overwrites this if a save file exists.
	// (Skipped on a restart — the EEPROM contents are the live save.)
	if (gb.mbc == 7 && ram && !rom_restarting)
		memset(ram, 0xFF, 0x100);

	// Only MBC7 carts touch the IMU. Configure the accel at 104 Hz, +/-4g and
	// register the tilt callback; if the IMU is missing, report flat instead.
	if (gb.mbc == 7 && imu_init())
	{
		imu_set_accel(IMU_ODR_104_HZ, IMU_ACCEL_SCALE_4G);
		gb_init_mbc7_accel(&gb, &mbc7_get_accel);
		printf("MBC7 accelerometer enabled: %s (%s)\n", imu_accel_part_name(),
		       imu_accel_part_measured() ? "measured" : "board flag");
	}
	else
	{
		gb_init_mbc7_accel(&gb, NULL);   // non-MBC7 cart or no IMU -> flat
		if (gb.mbc == 7)
			printf("MBC7 cart but IMU not found; tilt reads flat\n");
	}

	// MARK: - Auto Assign Palette
	if (!palette) {
		if (!palette_heap_init()) {
			printf("E: palette malloc failed\n");
		}
	}

	char rom_title[16];
	auto_assign_palette(*palette, gb_colour_hash(&gb),gb_get_rom_name(&gb,rom_title));
	
    // MARK: - GPU Init
#if ENABLE_LCD
	gb_init_lcd(&gb, &lcd_draw_line);
	if (manual_palette_selected != -1) {
		manual_assign_palette(*palette, manual_palette_selected);
	}
	// gb_init_lcd() clears frame_skip. Restarting while Turbo / Battery Saving
	// is on would leave run_mode saying "skipping" and the emulator not doing
	// it, so re-assert it here (a fresh ROM load always starts in MODE_NORMAL).
	if (rom_restarting && run_mode != MODE_NORMAL)
		g_core->set_frame_skip(true);
#endif
	} // GB context

    // MARK: - Audio Init
#if ENABLE_SOUND
	// Initialize audio emulation
	g_core->audio_init();

	putstdio("AUDIO ");
#endif

#if ENABLE_SRAM_AUTOSAVE && ENABLE_SDCARD
	// New ROM session: drop the previous game's cached .sav path and invalidate
	// the shadow copy. Must run BEFORE the loads below, because loading a .sav
	// re-validates the shadow (cart RAM then provably matches the file) — doing
	// this afterwards would throw that away and force a needless full rewrite.
	// Loading a save state instead leaves the shadow invalid on purpose: cart
	// RAM no longer matches the .sav, so the first flush rewrites it in full.
	sram_autosave_reset();
#endif

#if ENABLE_SDCARD
	// MARK: - Load Auto State
	// A restart deliberately loads NEITHER: restoring the auto-state would put
	// the game straight back where it was (the opposite of restarting), and the
	// battery save on the card is older than the cart RAM we just kept.
	if (!rom_restarting) {
		// Tilt D-Pad is for the game it was switched on in: a fresh launch
		// starts with it off, Restart Game keeps it, and resuming the state0
		// the resume pointer names brings back what that state was saved with.
		g_tilt_dpad = TILT_OFF;
#if ENABLE_CART_PORT
		// Play Cartridge resolved which save this session plays before we got
		// here. Its auto-state is resumed like any other -- but only when the
		// state carries that same save (see save_state_matches_sav): after
		// "Keep cartridge save" the state beside it is still the SD playthrough.
		const bool cart_session = cart_play_session_active();
#else
		const bool cart_session = false;
#endif
		if (auto_load_state || force_auto_load) {
			bool load_success = false;
			if (!cart_session || save_state_matches_sav(&gb, 0))
				load_success = g_core->load_state(0, false);

			if (load_success && g_resume_tilt != TILT_OFF && active_rom_filename &&
			    strncmp(active_rom_filename, last_filename_raw, FILENAME_MAX_LEN) == 0)
				g_tilt_dpad = g_resume_tilt;

			// If auto-load fails, fall back to battery save
			if (!load_success) {
				printf("Auto load state failed.\n");
				g_core->load_battery(false);
			}
		} else {
			// MARK: - Load Save File
			// Auto-load disabled -> battery save only
			g_core->load_battery(false);
		}
#if ENABLE_CART_PORT
		// Clock carts: whichever of the two just loaded, its clock registers
		// are only as fresh as when that file was written. The cartridge's own
		// clock kept running, so the session starts from that.
		if (cart_session) cart_play_apply_clock(&gb);
#endif
	}
#if ENABLE_SRAM_AUTOSAVE
	// Resolve the .sav path now (~41ms of flash read + f_mkdir walks) so the
	// first in-game flush doesn't pay it as an extra frame drop.
	sram_autosave_prepare();
#endif
#endif

	putstdio("\n> ");
	// resetting led timer because of bug
#if ENABLE_BAT_MONITORING
	// Stop a flash the launcher started before forgetting it: with low_power
	// cleared, a battery that recovers never reaches the remove path, so the
	// orphaned timer kept driving the PWR LED. Still low -> next check restarts it.
	if (low_power) remove_pwr_led_flash();
	low_power = false;
	low_power_shutdown = false;
	// Re-evaluate NOW rather than on the first in-game battery tick: that tick
	// alternates with the RTC sync, so a still-low pack sat SOLID for 20-40s of
	// gameplay before the flash came back.
	process_bat_percent();
#endif
	cancel_repeating_timer(&battery_timer);
	// Set up a repeating timer for periodic tasks (RTC sync + battery monitoring)
    if (!add_repeating_timer_ms(BATTERY_TIMER_INTERVAL_MS, battery_timer_callback, NULL, &battery_timer)) {
        printf("Failed to add repeating timer\n");
    }

	watchdog_enable(WATCHDOG_TIMEOUT_MS, true); // 2 second timeout, pause-on-debug = true
#if ENABLE_SAVE_ON_POWER_OFF
	hold_power(); // keep power on for gameplay
#endif
#if ENABLE_AUTO_SAVE
	uint8_t save_wait_counter = 0;
#endif
	if (g_core->clock_sync) g_core->clock_sync();   // GB: cart RTC / Gen 2 clock
	// Tilt D-Pad presses for the game's NEXT frame (EMU_BTN_* mask). Never stored
	// in emu_btn, so nothing but the core ever sees them; cleared every frame.
	uint8_t tilt_btn = 0;
	imu_tilt_t tilt = { 0 };
	float tilt_pwm_acc = 1.0f;
	bool tilt_recenter = false;
	uint64_t last_tilt_poll_us = 0;
    // MARK: - Game Play
	while(1)
	{
	
#if ENABLE_SAVE_ON_POWER_OFF
		// power switch off
		if (!gpio_read(GPIO_SW_OUT)) {
			// LED Phase out on power down didn't make any sense with how fast the shutdown is..
			// Suffering from success I guess but it's fine..
			// I don't think anyone will miss their Pico Pal taking longer to turn off just for the LEDs to fade out lol.
			// Power on made sense because that takes like a second to init everything but power off is instant.

			uint16_t temp_lcd_led = lcd_led_duty_cycle;
#if ENABLE_EXTREME_BATTERY_SAVE
			uint16_t temp_button_led = (run_mode == MODE_POWERSAVE) ? powersave_saved_button_brightness : button_led_duty_cycle;
#else
			uint16_t temp_button_led = button_led_duty_cycle;
#endif
			decrease_button_brightness(MAX_BRIGHTNESS);
			// sd busy handles lcd led turn off
#if LED_PHASE_OUT_PWR_DOWN
			uint16_t temp_button_led = button_led_duty_cycle;
			uint16_t temp_pwr_led = pwr_led_duty_cycle;
			fade_out_leds_powerdown();
#endif

#if ENABLE_SDCARD
			// save to sd card
			in_game_save_game(true);        // the core's battery save (.sav)
			in_game_save_auto_state(true);
#endif			
#if LED_PHASE_OUT_PWR_DOWN
			save_system_settings_if_changed(temp_lcd_led, temp_button_led, temp_pwr_led, manual_palette_selected, wash_out_level, last_filename_raw, auto_load_state, crt_mode, battery_resume_pending, last_used_app, );
#else
# if TIE_PWR_LED_TO_LCD
			pwr_led_duty_cycle = temp_lcd_led;
# endif
			save_system_settings_if_changed(temp_lcd_led, temp_button_led, low_power ? prev_pwr_led_duty_cycle : pwr_led_duty_cycle, manual_palette_selected, wash_out_level, last_filename_raw, auto_load_state, crt_mode, battery_resume_pending, last_used_app, true);
#endif
			printf("Done");

#if ENABLE_SDCARD
			// Final pedometer read + persist so today's step total is exact at
			// power-off (panel is already down, so the SD write is glitch-safe).
			step_counter_sample();
			step_counter_save();
#if ENABLE_ESP
			bt_devices_save_if_dirty();   // pairings/auto-connect edited this session
#endif
			sd_settle_for_power_off(); // let the card finish committing before Vcc drops
#endif
			release_power(); // turn power off

			// if we reach here, something went wrong
			sleep_ms(100);
			watchdog_reboot(0, 0, 0); // Force reboot
		}
#endif

		// Periodic task: RTC sync always runs; battery check only when enabled
		if (battery_task_flag) {
			battery_task_flag = false;
			print_mem_stats();

			// best to not have too much i2c bus contention in the same frame cycle
			// so we alternate between rtc and battery checks (each every 20s when both enabled)
#if ENABLE_BAT_MONITORING
			if (do_rtc_update) {
				if (g_core->clock_sync) g_core->clock_sync();
				night_profile_tick(true); // auto day/night brightness (shares RTC tick)
			} else {
				process_bat_percent();
			}
			do_rtc_update = !do_rtc_update; // toggle for next round
#else
			if (g_core->clock_sync) g_core->clock_sync();
			night_profile_tick(true); // auto day/night brightness (shares RTC tick)
#endif
        }
#if ENABLE_BAT_MONITORING
		if (low_power_shutdown) {
			// need this before everything else because sd busy will shut off lcd
			if (g_core->ui_begin) g_core->ui_begin();   // GBA: the screen's buffers (emu_core.h)
			shutdown_screen(1500);

			uint16_t temp_lcd_led = lcd_led_duty_cycle;
#if ENABLE_EXTREME_BATTERY_SAVE
			uint16_t temp_button_led = (run_mode == MODE_POWERSAVE) ? powersave_saved_button_brightness : button_led_duty_cycle;
#else
			uint16_t temp_button_led = button_led_duty_cycle;
#endif
			decrease_button_brightness(MAX_BRIGHTNESS);
			// sd busy handles lcd led turn off
#if ENABLE_SDCARD
			in_game_save_game(true);        // the core's battery save (.sav)
			in_game_save_auto_state(true);
			// Mark that we died mid-game so next boot auto-resumes the previous ROM + state.
			battery_resume_pending = true;
# if TIE_PWR_LED_TO_LCD
			pwr_led_duty_cycle = temp_lcd_led;
# endif
			save_system_settings_if_changed(temp_lcd_led, temp_button_led, low_power ? prev_pwr_led_duty_cycle : pwr_led_duty_cycle, manual_palette_selected, wash_out_level, last_filename_raw, auto_load_state, crt_mode, battery_resume_pending, last_used_app, true);
			// Persist today's step total on battery-die too (panel already down).
			step_counter_sample();
			step_counter_save();
#if ENABLE_ESP
			bt_devices_save_if_dirty();   // pairings/auto-connect edited this session
#endif
			sd_settle_for_power_off(); // let the card finish committing before Vcc drops
#endif
			release_power(); // Cut power hold
			sleep_ms(1);
			watchdog_disable();
			shutdown_peripherals(true);
			sleep_ms(10);
			// powman_example_init(0);
			// powman_example_off();
		}
		battery_dead_park();
#endif

		int input;

        // Stepping cpu instructions for frame (see gb_core.h for the GB core's
		// frame_begin / run_frame).
		g_core->frame_begin();

		// What the game sees this frame: the real buttons as of the end of last
		// iteration (after any menu/gesture swallow) plus last iteration's Tilt
		// D-Pad presses.
		g_core->set_input(emu_btn | tilt_btn);

		g_core->run_frame();

#if ENABLE_ESP
		// Event-driven (ESP doorbell): on a BT streaming edge, flip the DAC power
		// and drive g_bt_streaming for the tee. Cheap no-op unless the doorbell fired.
		bt_audio_service();
#endif

#if ENABLE_ESP
		// Did this iteration hand a buffer to the BT ring? Only then is the
		// ring-derived deadline this frame's metronome — frames that emit no audio
		// (turbo's skip frames, battery-save) must fall through to the timer.
		bool bt_audio_pushed = false;
#endif
#if ENABLE_SOUND
#if ENABLE_EXTREME_BATTERY_SAVE
		// Battery save emits no audio, but the APU still has to be advanced:
		// audio_callback() is the only thing that applies the emulated CPU's
		// sound-register writes to the live synthesis state, so skipping it
		// outright freezes that state for the whole mode and throws away every
		// write made while it was on. Leaving the mode then resumes from a stale
		// snapshot -- silent until the game happens to rewrite NR50/NR51/NR52,
		// which is why it came back "sometimes, eventually". This is the same
		// bookkeeping minus the per-sample synthesis, which is the part battery
		// save is actually trying to skip. See audio_drain_frame() (the GB
		// core's audio_drain).
		if (run_mode == MODE_POWERSAVE) {
			g_core->audio_drain();
		} else
#endif
		{
			// if its not frame skip and not skipping audio frame and not enabling skipping then play audio
			// (Frame skip is on exactly when run_mode != MODE_NORMAL: the mode
			// setters in in_game_menu.h are the only writers of either.)
			if (!should_skip_audio_frame || run_mode == MODE_NORMAL || !SKIP_AUDIO_FRAMES_IN_FRAME_SKIP) {
				read_volume(&i2s_config);
#if ENABLE_ESP
				const bool bt_now = g_bt_streaming;
#else
				const bool bt_now = false;
#endif
				if (g_core->audio_play && !bt_now) {
					// The core plays it on the DAC itself (GBA: its own DMA queue,
					// emu_core.h audio_play).
					g_core->audio_play();
				} else {
				g_core->audio_render((int16_t *)stream);
#if ENABLE_ESP
				if (g_bt_streaming) {
					// BT owns the audio: tee this frame's 16-bit PCM to the ESP and
					// SKIP the DAC path entirely (DAC is powered down, so the 32-bit
					// widen + i2s DMA would just burn cycles). The send reads the
					// ESP ring's free space back off MISO and sets the deadline the
					// metronome at the bottom of the loop sleeps to -- the ESP's
					// A2DP drain is the clock, exactly as the I2S DREQ is on the DAC
					// path. See gb_bt_audio_push() in audio.h.
					gb_bt_audio_push((const int16_t *)stream, AUDIO_SAMPLES);
					bt_audio_pushed = true;
				} else
#endif
				{
#if USE_I2S_32BIT
				// (gb_stream_int32: file scope, freed when the session ends)
				// GB_AUDIO_FORCE_PSRAM=0 (default): SRAM via plain malloc (SRAM-first).
				// This ~5.8KB buffer is widened here then copied by i2s_dma_write into the
				// SRAM dma_buf, so keeping it in PSRAM was a pointless round-trip that added
				// QMI traffic competing with the ROM-in-PSRAM fetches; SRAM makes both copies
				// SRAM-fast. =1: force PSRAM to reclaim ~5.8KB SRAM (see settings.h).
				if (!gb_stream_int32) {
#if GB_AUDIO_FORCE_PSRAM
					gb_stream_int32 = (int32_t *)psram_malloc(AUDIO_SAMPLES * 2 * sizeof(int32_t));
#else
					gb_stream_int32 = (int32_t *)malloc(AUDIO_SAMPLES * 2 * sizeof(int32_t));
#endif
				}
				if (gb_stream_int32) {
					const int16_t *src = (const int16_t *)stream;
					for (uint32_t i = 0; i < AUDIO_SAMPLES * 2; i++)
						gb_stream_int32[i] = (int32_t)src[i] << 16;
					i2s_dma_write(&i2s_config, gb_stream_int32);
				}
#else
				i2s_dma_write(&i2s_config, (const int16_t *)stream);
#endif
				}
				}
			} else if (run_mode == MODE_TURBO) {
				// Turbo skips audio output on alternate frames to keep the
				// 44.1kHz rate. Instead of dropping the skipped frame's APU
				// events, extend the merge window so the next rendered buffer
				// folds both frames in -> continuous (pitched-up) fast-forward
				// audio rather than every-other-frame dropouts.
				g_core->audio_extend_window();
			}
# if SKIP_AUDIO_FRAMES_IN_FRAME_SKIP
			should_skip_audio_frame = !should_skip_audio_frame;
# endif
		}
#endif

#if AUDIO_EXIT_DIAG
		audio_path_dump_tick();   // delayed snapshots after leaving Battery Saving
#endif

#if ENABLE_SRAM_AUTOSAVE && ENABLE_SDCARD
		// MARK: - Battery-save auto-flush
		// Placed immediately after i2s_dma_write handed the DAC this frame's
		// buffer: that is the point of maximum slack in the frame (a whole
		// buffer period before the audio can underrun), so a short SD write
		// lands in time the loop would otherwise spend blocked in the next
		// i2s_dma_write's drain-wait. Cheap no-op on frames with nothing dirty.
		// Skipped while the in-game menu is up so we can't collide with the
		// menu's own SD operations.
		if (g_emu_sys == EMU_SYS_GB) sram_autosave_tick(&gb, !g_in_game_menu);   // GB's .sav shadow
#endif

		// MARK: - Update buttons state
		// Last frame's Tilt D-Pad presses are spent (they were handed to the core
		// above and never touched emu_btn), so the edges and hotkeys below only
		// ever see the real buttons.
		tilt_btn = 0;
		emu_btn_prev = emu_btn;

		// SELECT is a direct GPIO (active-low), read every frame.
		if (!gpio_read(GPIO_B_SELECT)) emu_btn |=  EMU_BTN_SELECT;
		else                           emu_btn &= (uint8_t)~EMU_BTN_SELECT;

		bool iox_nint = gpio_read(GPIO_IOX_nINT);
		if (!iox_nint) {
			// Read IOX port 0
			read_io_expander_states(0);

			// The rest live on the IOX and are only re-read when it raises nINT;
			// between interrupts they keep their last state. (IOX lines are
			// active-low too.)
			uint8_t b = emu_btn & EMU_BTN_SELECT;
			if (!gpio_read(IOX_B_UP))    b |= EMU_BTN_UP;
			if (!gpio_read(IOX_B_DOWN))  b |= EMU_BTN_DOWN;
			if (!gpio_read(IOX_B_LEFT))  b |= EMU_BTN_LEFT;
			if (!gpio_read(IOX_B_RIGHT)) b |= EMU_BTN_RIGHT;
			if (!gpio_read(IOX_B_A))     b |= EMU_BTN_A;
			if (!gpio_read(IOX_B_B))     b |= EMU_BTN_B;
			if (!gpio_read(IOX_B_START)) b |= EMU_BTN_START;
			emu_btn = b;

#if ENABLE_ESP
			// nINT is shared across both IOX ports: a Port1-sourced ESP event
			// won't be cleared by the Port0 button read above, so also service
			// the ESP event line here (reads Port1, edge-detects P16, clears it).
			esp_event_poll();
#endif
		}

		const bool tilt_active = g_tilt_dpad != TILT_OFF && !g_core->uses_motion();

		// MARK: - Idle check-in ("Still playing?")
		// After GAME_CHECKIN_TIMEOUT_US with no button input, prompt the user;
		// any button resumes, otherwise the device auto-sleeps. (Real buttons
		// only -- a Tilt D-Pad press is not the player touching the device.)
		{
			static uint64_t last_input_us = 0;
			uint64_t ig_now = time_us_64();
			if (last_input_us == 0) last_input_us = ig_now;
			bool any_btn = emu_btn != 0;
			if (any_btn) {
				last_input_us = ig_now;
			} else if (g_idle_checkin &&
			           (ig_now - last_input_us >= GAME_CHECKIN_TIMEOUT_US)) {
				ig_idle_checkin();           // blocks: dismiss resumes, else sleeps
				last_input_us = time_us_64(); // re-arm after dismiss / wake
			}

			// MARK: - Pocket auto-sleep
			// If the device sits in a pocket (pointing down) with no button input
			// for GAME_POCKET_SLEEP_US, sleep and only wake when taken back out of
			// the pocket. Poll the IMU ~1s (cached between polls) so we don't hammer
			// the shared I2C bus; the pocket-idle window resets on any button press
			// or as soon as the device is no longer pointing down.
			if (g_pocket_detect) {
				static uint64_t last_pocket_poll_us = 0;
				static uint64_t pocket_idle_since   = 0;
				static bool     in_pocket           = false;
				static bool     facedown_settling   = false;
				if (pocket_idle_since == 0) pocket_idle_since = ig_now;

				// Face down on a table counts as pocketed once it has sat
				// still for IMU_FACEDOWN_STILL_US; sampled faster while it
				// might be settling so a hand's wobble is seen.
				if (ig_now - last_pocket_poll_us >=
				    (facedown_settling ? IMU_FACEDOWN_POLL_US : 1000000ULL)) {
					last_pocket_poll_us = ig_now;
					in_pocket = false;
					facedown_settling = false;
					if (imu_pocket_ensure_ready()) {
						in_pocket = imu_in_pocket();
						if (!in_pocket) {
							imu_facedown_t fd = imu_facedown_poll();
							in_pocket = fd == IMU_FACEDOWN_STILL;
							facedown_settling = fd == IMU_FACEDOWN_SETTLING;
						}
					}
				}

				if (any_btn || !in_pocket) {
					pocket_idle_since = ig_now;     // reset unless idle AND pocketed
				} else if (ig_now - pocket_idle_since >= GAME_POCKET_SLEEP_US) {
					ig_enter_sleep_pocket();        // wakes only on leaving the pocket
					last_input_us     = time_us_64();
					pocket_idle_since = last_input_us;
					last_pocket_poll_us = 0;        // force a fresh IMU read next tick
				}
			}

			// MARK: - Twist-flick menu gesture
			// When enabled, a quick wrist-twist of the device opens the in-game
			// menu (alternative to SELECT+START). Polled ~40ms so the short gyro
			// twist peak isn't missed.
			// Off while steering by tilt: a sharp flick of the wheel is
			// the same gyro-Z roll. SELECT+START still opens the menu.
			if (g_imu_menu_gesture && !tilt_active) {
				static uint64_t last_twist_poll_us = 0;
				if (ig_now - last_twist_poll_us >= IMU_MENU_GESTURE_POLL_US) {
					last_twist_poll_us = ig_now;
					if (imu_twist_ensure_ready() && imu_poll_menu_gesture()) {
						in_game_menu();
						// Invalidate button edges like the SELECT+START path so
						// stale combos don't fire on return from the menu.
						emu_btn_swallow(EMU_BTN_START | EMU_BTN_SELECT |
						                EMU_BTN_B | EMU_BTN_A);
						last_input_us = time_us_64();  // menu counts as activity
						if (g_request_exit_to_rom_selector) {
							g_request_exit_to_rom_selector = false;
							goto out;
						}
						if (g_request_restart_rom) {
							g_request_restart_rom = false;
							rom_restarting = true;
							// Blank the frame so the old game's last frame
							// doesn't flash before the boot ROM draws.
							fb_clear_front();
							goto restart_rom;
						}
					}
				}
			}

#if ENABLE_CAMERA_GESTURE
			// MARK: - Camera screenshot gesture
			// Portrait -> landscape turn opens a 1s shutter; a bare A press in it
			// takes one screenshot. The A is swallowed so the game never sees it
			// (same edge invalidation as the menu paths). Off while steering
			// by tilt, where a hard left turn + A for gas would trip it.
			// A-mash guard: A must have been untouched for IMU_CAM_A_QUIET_US
			// before the shutter opened. Mashing A through text while settling
			// onto the couch spoils the shutter and the A goes to the game.
			if (g_cam_screenshot && !tilt_active) {
				static uint64_t last_cam_poll_us = 0;
				static uint64_t last_a_us = 0;   // last A press / hold, 0 = never
				if (ig_now - last_cam_poll_us >= IMU_MENU_GESTURE_POLL_US) {
					last_cam_poll_us = ig_now;
					if (imu_cam_ensure_ready()) imu_cam_poll();
				}
				if (emu_pressed(EMU_BTN_A) &&
				    !emu_held(EMU_BTN_SELECT | EMU_BTN_START) &&
				    imu_cam_shutter_open()) {
					uint64_t opened = imu_cam_shutter_opened_at();
					imu_cam_shutter_used();      // one try per turn, hit or spoiled
					if (last_a_us && last_a_us + IMU_CAM_A_QUIET_US > opened) {
						// Mashing: leave the A for the game.
					} else {
						in_game_screenshot();
						emu_btn_swallow(EMU_BTN_A);
						last_input_us = time_us_64();
					}
				}
				if (emu_held(EMU_BTN_A)) last_a_us = ig_now;
			}
#endif
		}

		// MARK: - Hotkeys
		// (select + * combo)
		if (emu_held(EMU_BTN_SELECT)) {
#if ENABLE_SOUND
			if(emu_pressed(EMU_BTN_UP)) {
				/* select + up: increase sound volume */
				// i2s_increase_volume(&i2s_config);
				in_game_increase_lcd_brightness();
			}
			if(emu_pressed(EMU_BTN_DOWN)) {
				/* select + down: decrease sound volume */
				// i2s_decrease_volume(&i2s_config);
				in_game_decrease_lcd_brightness();
			}
#endif
			if(emu_pressed(EMU_BTN_RIGHT)) {
				/* select + right: increase button led brightness */
				in_game_increase_button_brightness();
			}
			if(emu_pressed(EMU_BTN_LEFT)) {
				/* select + left: decrease button led brightness */
				in_game_decrease_button_brightness();
			}

			// in game menu
			if(emu_pressed(EMU_BTN_START)) {
				in_game_menu();
				// we need to invalidate the previous button press of start + select and now b and now a with load state
				emu_btn_swallow(EMU_BTN_START | EMU_BTN_SELECT |
				                EMU_BTN_B | EMU_BTN_A);

				// Check if we need to exit to ROM selector
				if (g_request_exit_to_rom_selector) {
					g_request_exit_to_rom_selector = false;
					goto out;
				}
				// Restart Game: re-init on the ROM already in PSRAM.
				if (g_request_restart_rom) {
					g_request_restart_rom = false;
					rom_restarting = true;
					fb_clear_front();
					goto restart_rom;
				}
			}

			if(emu_pressed(EMU_BTN_A)) {
				/* select + A: enable/disable frame-skip => fast-forward */
				ig_toggle_fast_forward();
			}
			if (emu_pressed(EMU_BTN_B)) {
				/* select + B: Save game ram*/
				in_game_save_game(false);
			}
		}
		// Start + combo
		if (emu_held(EMU_BTN_START)) {
			// Step up wash out
			if (emu_pressed(EMU_BTN_UP)) {
				in_game_increase_washout();
			}
			// Step down wash out 
			if (emu_pressed(EMU_BTN_DOWN)) {
				in_game_decrease_washout();
			}
			
			// Save State
			if (emu_pressed(EMU_BTN_LEFT)) {
				in_game_save_state();
			}
			// Load State 
			if (emu_pressed(EMU_BTN_RIGHT)) {
				in_game_load_state();
			}

			// But currently getting like 125mW down from 195mW so it's a good start.
			if (emu_pressed(EMU_BTN_A)) {
				/* start + A: Battery Saving Mode*/
				ig_toggle_battery_save();
			}

			// Screenshot
			if (emu_pressed(EMU_BTN_B)) {
				in_game_screenshot();
			}
		}

		// MARK: - Tilt D-Pad
		// Rolling the device steers LEFT/RIGHT for the game (and tipping it
		// presses UP/DOWN in L/R+U/D). Applied after the hotkeys so no SELECT/START
		// combo sees a tilt; tilt_btn goes to the core with the next frame only.
		// A real D-pad press on the same axis wins outright.
		if (tilt_active) {
			// A real UP/DOWN press re-centres tilt UP/DOWN on the current grip.
			// Latched: the press may land between two IMU polls.
			if (emu_pressed(EMU_BTN_UP) || emu_pressed(EMU_BTN_DOWN))
				tilt_recenter = true;
			uint64_t tilt_now = time_us_64();
			if (tilt_now - last_tilt_poll_us >= IMU_TILT_POLL_US) {
				last_tilt_poll_us = tilt_now;
				if (imu_cam_ensure_ready())
					imu_tilt_poll(&tilt, g_tilt_dpad == TILT_STEER_UD, tilt_recenter);
				else
					tilt = (imu_tilt_t){ 0 };
				tilt_recenter = false;
			}
			// Proportional steering: press on `duty` of the frames, spread
			// evenly (accumulate, press on each whole one). Starts full so the
			// first frame of a turn always presses.
			bool steer_press = false;
			if (tilt.steer) {
				tilt_pwm_acc += tilt.duty;
				if (tilt_pwm_acc >= 1.0f) {
					tilt_pwm_acc -= 1.0f;
					steer_press = true;
				}
			} else {
				tilt_pwm_acc = 1.0f;
			}
			bool real_lr = emu_held(EMU_BTN_LEFT | EMU_BTN_RIGHT);
			bool real_ud = emu_held(EMU_BTN_UP   | EMU_BTN_DOWN);
			if (steer_press && !real_lr)
				tilt_btn |= (tilt.steer < 0) ? EMU_BTN_LEFT : EMU_BTN_RIGHT;
			if (tilt.pitch && !real_ud)
				tilt_btn |= (tilt.pitch > 0) ? EMU_BTN_UP : EMU_BTN_DOWN;
		}

#if ENABLE_FRAME_DEBUGGING
		static uint32_t last_ts = 0;
		uint32_t now = time_us_32();
		if (last_ts != 0) {
			printf("frame time us: %u\n", now - last_ts);
		}
		last_ts = now;
#endif

		static uint32_t fps_counter = 0;
		static uint32_t fps_last_time = 0;

		fps_counter++;
		uint32_t now = time_us_32();
		if (now - fps_last_time >= 1000000) { // 1 second
			watchdog_update();
#if ENABLE_AUTO_SAVE
			save_wait_counter++;
			// Auto-save every 30 seconds if there is a change in RAM
			if (save_wait_counter >= 30) {
				save_wait_counter = 0;
				if (ram_changed) {
					printf("RAM changed, saving...\n");
					ram_changed = false;
					// save to sd card
#if ENABLE_SDCARD				
					in_game_save_game(false);
					in_game_save_auto_state(false);
#endif
				}
			}
#endif


#if ENABLE_FPS_MONITORING
			printf("FPS: %lu\n", fps_counter);
#endif
			fps_counter = 0;
			fps_last_time = now;
		}

#if FPS_LIMITER_ENABLED || ENABLE_ESP
		// --- Dynamic FPS control / loop metronome ---
		// Paces the loop when nothing else does:
		//   - POWERSAVE mode (the original FPS limiter), and
		//   - BT audio streaming, where the DAC/I2S is powered off so i2s_dma_write
		//     no longer provides the real-time pacing. (Same job the audio DMA
		//     drain-wait used to do — one metronome, not two.)
		bool bt_pacing = false;
		bool ps_pacing = false;
#if ENABLE_ESP
		bt_pacing = g_bt_streaming;
#endif
#if FPS_LIMITER_ENABLED
		ps_pacing = (run_mode == MODE_POWERSAVE);
#endif
		static uint32_t next_us = 0;

#if ENABLE_ESP
		// BT: sleep to the deadline gb_bt_audio_push() derived from the ESP ring's
		// MEASURED level, not from an RP-side period. The ring is the feedback the
		// I2S DREQ gives us on the DAC path: too full and this sleeps longer, too
		// empty and the deadline is already past so the loop free-runs to catch up.
		// A fixed period can't do that — two crystals with no feedback drift until
		// the ring pins full (dropped tails) or empty (silence pads), which is what
		// the old target_us metronome did.
		//
		// The test is "streaming audio RECENTLY", not "pushed this frame": turbo's
		// skip frames emit no audio and must add no wait of their own, because the
		// audio frame's deadline already covers the whole pair — a second timer
		// there would stretch the pair past the buffer period and starve the ring.
		// A path that stops pushing entirely (POWERSAVE, ENABLE_SOUND off) falls
		// back to the timer so it still gets an FPS cap.
		static uint32_t bt_last_push_us = 0;
		if (bt_audio_pushed) bt_last_push_us = time_us_32();
		bool bt_ring_metronome = bt_pacing && !ps_pacing && g_bt_ring_paced &&
		                         bt_last_push_us != 0 &&
		                         (time_us_32() - bt_last_push_us) < 100000u;
		if (bt_ring_metronome) {
			next_us = 0;                       // re-seed the timer paths on hand-back
			if (bt_audio_pushed) {
				if (g_core->idle_until) {
					g_core->idle_until(g_bt_pace_until_us, true);   // GBA: smoothed, fills scanlines
				} else {
					int32_t delta = (int32_t)(g_bt_pace_until_us - time_us_32());
					if (delta > 0) sleep_us((uint32_t)delta);
				}
			}
		} else
#endif
		if (ps_pacing || bt_pacing) {
			// Fixed-period fallback: POWERSAVE (no audio at all), and the first few
			// BT frames before the ring has answered once.
			uint32_t now = time_us_32();

			uint32_t target_us;
			if (bt_pacing) {
				// Nominal real-time audio period. Only a holdover until the ring
				// reports in — it cannot hold sync on its own.
				uint32_t frame_us =
					(uint32_t)(1000000ULL * AUDIO_SAMPLES / AUDIO_SAMPLE_RATE);
				target_us = (run_mode == MODE_TURBO) ? frame_us / 2 : frame_us;
			} else {
				target_us = (run_mode == MODE_TURBO) ? 16666 / 2 : 16666;
			}

			// Monotonic deadline (advance by target_us each frame), NOT reset-to-now.
			// In turbo the two frames per audio buffer are lopsided: the audio-output
			// frame also carries the ~3ms SPI send while the skip frame is cheap. A
			// reset-to-now limiter can't push the heavy frame below its work time, so
			// its overshoot is lost and drags the pair slow (~119 -> ~100 fps). With a
			// running deadline the heavy frame simply doesn't sleep, then the next
			// light frame sleeps less, so the AVERAGE holds at target_us.
			if (next_us == 0) next_us = now;
			next_us += target_us;

			int32_t delta = (int32_t)(next_us - now);
			if (delta > 0) {
				if (g_core->idle_until) g_core->idle_until(next_us, false);   // GBA: fills scanlines
				else sleep_us((uint32_t)delta);
			} else if (delta < -(int32_t)(target_us * 4u)) {
				// Fell far behind (pause / SD stall) — resync so we don't then burn
				// a burst of un-paced catch-up frames.
				next_us = now;
			}
		}
#endif

		sleep_us(10); // small delay for timers
        tight_loop_contents();
    }
    // MARK: - Ending Emulation
    out:
        printf("\nEmulation Ended");

#if ENABLE_CART_PORT
		// Back to the picker: whatever this game saved from here on is not a
		// cartridge session's any more (its exit save already went to the cart).
		cart_play_session_end();
#endif

		// reset emulation mode back to normal
		if (run_mode == MODE_POWERSAVE) ig_toggle_battery_save();
		if (run_mode == MODE_TURBO) ig_toggle_fast_forward();
		
		// To prevent the flicker of a game frame when exiting to rom selector
		fb_clear_front();

		// Clean up for the ROM selector
		if (rom) {
			free(rom);
			rom = NULL;
		}
		g_core->session_end();   // GB: cart RAM block; GG: core buffers
#if USE_I2S_32BIT
		if (gb_stream_int32) {
#if GB_AUDIO_FORCE_PSRAM
			psram_free(gb_stream_int32);
#else
			free(gb_stream_int32);
#endif
			gb_stream_int32 = NULL;
		}
#endif
		if (filename) {
			free(filename);
			filename = NULL;
		}

		memory_stats();
		release_power(); // release power hold
		watchdog_disable();
		sleep_ms(100);
    }

}

/*
 * settings_esp_link.h - compile-time knobs for the ESP32 co-processor link.
 *
 * Header-guarded on purpose: it is included BOTH by settings.h (for the
 * main.c translation unit) and directly by esp_link.c.
 */

#ifndef SETTINGS_ESP_LINK_H
#define SETTINGS_ESP_LINK_H

/* Which board -- and so whether the ESP32 and the cart port physically exist.
 * Pulled in HERE rather than left to the includer because esp_link.c includes
 * this file directly and never sees settings.h; without it, ENABLE_CART_PORT
 * would read 0 in esp_link.c while reading 1 in main.c. Header-guarded, so the
 * settings.h path that already included it pays nothing. */
#include "board_rev.h"

/* Master enable for the ESP link feature. Derived from the board: settings.h
 * also sets it before including this file, which is now redundant but harmless
 * (identical value, and the #ifndef below means the first definition wins). */
#if ENABLE_ESP && !defined(ESP_LINK_ENABLE)
#define ESP_LINK_ENABLE 1
#endif
#ifndef ESP_LINK_ENABLE
#define ESP_LINK_ENABLE 0
#endif

/* Run the guarded end-to-end bring-up test from main() after I2C/IOX init.
 *
 * DO NOT SET THIS TO 0. Despite the name it is not optional: esp_link_init() --
 * which raises IOX_ESP_EN, initialises uart1 and sets the GPIO0 strap -- is
 * called from exactly ONE place, inside this flag's body. Turning it off leaves
 * the ESP unpowered and the UART uninitialised, so every link feature (BT,
 * WiFi transfer, the cart port) silently talks to nothing. See the guard block
 * below, which now refuses to build the other tests without it. */
#ifndef ESP_LINK_BRINGUP_TEST
#define ESP_LINK_BRINGUP_TEST 1
#endif

/* Baud for the ESP FIRMWARE-FLASH download session ONLY (the runtime protocol
 * link stays at ESP_LINK_BAUD_HINT = 115200). The classic-ESP32 ROM loader
 * connects at 115200 then renegotiates: over the short on-PCB RP2350<->ESP link
 * 921600 is comfortable, ~8x faster reflash (923 KB app: ~80 s -> ~10 s). If a
 * board proves flaky, drop to 460800. Set == 115200 to disable the speed-up.
 * On any renegotiation failure the code falls back to the connect baud. */
#ifndef ESP_LINK_FLASH_BAUD
#define ESP_LINK_FLASH_BAUD 921600u
#endif

/* ---- High-speed SPI link (the FAT PIPE: audio/IR/cart data) ----
 * Second channel to the ESP32: RP2350 = master, ESP32 = slave, ~10 MHz on the
 * shared SPI0 bus. Framing lives in esp_link_spi_proto.h; RP2350 side in
 * esp_link_spi.c, ESP side in esp32/components/esp_link_device/esp_link_spi.c.
 * Run the framed ECHO loopback self-test + the Phase-A event-line (nINT
 * doorbell) closed-loop check from main() at boot. Both are pure diagnostics:
 * esp_link_spi_init() and esp_event_line_enable() are production init and run
 * either way. Off now that both have been HW-validated -- set to 1 to bisect a
 * suspected link problem. (ESP_LINK_BRINGUP_TEST above is NOT a test flag in the
 * same sense: it also carries esp_link_init() and the version-gated firmware
 * update, so leave that one on.) */
#ifndef ESP_SPI_BRINGUP_TEST
#define ESP_SPI_BRINGUP_TEST 0
#endif

/* (The Phase-0/1 Bluetooth serial self-tests -- scan-and-connect-the-first, and
 * the hardcoded ESP_BT_AUTO_CONNECT_MAC reconnect -- are GONE. Pairing lives in
 * bt_devices.bin and is driven from the "Bluetooth ->" menu; the boot-time
 * auto-connect sweep in main.c replaces both, asynchronously. Scanning is the
 * "Add New Device" screen. See bluetooth.h + [[project_bt_audio_plan]] P4.) */

/* Music-over-BT refill diagnostics: one line per second on the serial console with
 * frames/s actually delivered to the ESP ring, transactions used, and the ring
 * free-space + BT state read back off MISO. Healthy == frames/s tracking the
 * track's sample rate (~44100). Set 0 once the path is trusted. */
#ifndef MP3_BT_REFILL_DEBUG
#define MP3_BT_REFILL_DEBUG 0
#endif

/* ---- BT across sleep / power-save (bt_link_suspend/resume in audio.h) ----
 * Sleep (in-game menu, pocket, idle check-in, alarm) and extreme battery save
 * both used to leave the ESP32 powered and BT connected: the radio kept burning
 * power for a stream that had no audio to carry (the sleep loops and power-save
 * mode generate none), and the sink sat "connected" to a device that had gone
 * quiet. Both now disconnect BT and cut IOX_ESP_EN on the way down, then re-power
 * the ESP and reconnect the SAME sink on the way back up.
 *
 * 0 = leave the ESP powered across sleep/power-save (BT is still disconnected;
 * only the power-down and the re-boot wait are skipped). */
#ifndef ESP_SLEEP_POWER_DOWN
#define ESP_SLEEP_POWER_DOWN 1
#endif

/* Suspend BT when EXTREME battery save engages, restore when it exits. Only
 * meaningful with ENABLE_EXTREME_BATTERY_SAVE, which is what actually stops the
 * emulator producing audio (main.c skips the whole audio block in MODE_POWERSAVE)
 * and cuts the audio rail — so the BT link there is a radio streaming silence. */
#ifndef ESP_BT_OFF_IN_POWERSAVE
#define ESP_BT_OFF_IN_POWERSAVE 1
#endif

/* How long to let the ESP finish tearing the A2DP link down before we cut its
 * power. Bounded: a sink that never acknowledges must not stall the sleep. */
#ifndef ESP_BT_SUSPEND_WAIT_MS
#define ESP_BT_SUSPEND_WAIT_MS 400u
#endif

/* Cold-boot time for the ESP app after IOX_ESP_EN rises (matches the settle in
 * esp_link_init()). Nothing may talk UART, and P16 may not be handed back as the
 * event line, before this elapses. Waited out ASYNCHRONOUSLY by bt_link_service()
 * — the wake itself never blocks on it. */
#ifndef ESP_BT_BOOT_MS
#define ESP_BT_BOOT_MS 500u
#endif

/* Ceiling on bt_esp_power_up_link_blocking()'s wait for a cold ESP to answer the
 * link (esp_link_wait_ready). NOT a delay: it PINGs from the moment EN rises and
 * returns on the first answer, ~0.5 s after power-up since fw 1.43 (the app no
 * longer finishes Bluetooth before it opens the UART). 3 s also covers a pre-1.43
 * ESP, whose link came up only after its stack, ~1.3 s. */
#ifndef ESP_LINK_READY_MS
#define ESP_LINK_READY_MS 3000u
#endif

/* Extra wait, AFTER the link is up, for the ESP's BT stack (controller +
 * Bluedroid + A2DP) to leave ESP_LINK_BT_OFF. Since fw 1.43 the stack comes up
 * in the background and the link answers ~0.8 s before it, so anything that
 * needs Bluetooth itself waits here: the scan (a BT_INQUIRY sent too early is
 * dropped and the screen just shows nothing found) and the boot auto-connect
 * check in main.c (which reads OFF as "this ESP has no Bluetooth"). Polled, so a
 * stack that is already up costs one round trip. */
#ifndef ESP_BT_STACK_READY_MS
#define ESP_BT_STACK_READY_MS 4000u
#endif

/* Reply timeout for the wake path's "is the ESP ready for a connect yet?" probe.
 *
 * ESP_BT_BOOT_MS is an estimate, and when it is even slightly short the first
 * thing we send lands in a UART nobody is reading and blocks for its whole
 * timeout -- INSIDE the game loop. Measured on hardware: firing the connect
 * straight into that showed up as one second at FPS 32 on the "[bt] wake:
 * reconnecting" line. A healthy round trip at 115200 is ~2ms, so 100ms is ample
 * headroom for the ESP's link task to be scheduled while costing a fifth of what
 * a blown connect timeout does.
 *
 * The probe is BT_GET_STATUS and nothing else, deliberately. It is answered
 * from the link task with no Bluedroid call behind it, so a timeout can only
 * mean "not answering". Probing with the connect itself does not have that
 * property: esp_link_bt_connect() runs esp_bt_gap_cancel_discovery() +
 * esp_a2d_source_connect() first, so a slow reply is indistinguishable from a
 * dead ESP -- and re-sending on that false negative RESTARTS a page that was
 * already in flight, which is exactly what audio.h's poll loop is careful not to
 * do. */
#ifndef ESP_BT_COLD_PROBE_MS
#define ESP_BT_COLD_PROBE_MS 100u
#endif

/* Wake-side reconnect: how long to keep trying the remembered sink, how often to
 * poll its status, and the gap between re-issued connect attempts. Headphones
 * that went back in a case/out of range simply time out, and audio stays on the
 * speaker. */
#ifndef ESP_BT_RESUME_WINDOW_MS
#define ESP_BT_RESUME_WINDOW_MS 20000u
#endif
#ifndef ESP_BT_RESUME_POLL_MS
#define ESP_BT_RESUME_POLL_MS 1000u
#endif
#ifndef ESP_BT_RESUME_RETRY_MS
#define ESP_BT_RESUME_RETRY_MS 5000u
#endif

/* Grace beyond the window above for a connect the ESP says is STILL IN PROGRESS.
 * Without it the deadline cancels attempts that were about to succeed: a sink
 * that was asleep (AirPods in a case) can take well over ten seconds to answer a
 * page, and the auto-connect sweep's per-device window is deliberately short.
 * The extension only applies while the ESP reports CONNECTING/CONNECTED, and
 * this caps it so a half-open link can never hold the radio up indefinitely. */
#ifndef ESP_BT_CONNECT_GRACE_MS
#define ESP_BT_CONNECT_GRACE_MS 12000u
#endif

/* ---- Bluetooth menu / auto-connect timings (bluetooth.h) ----
 * The boot sweep tries each paired device in turn, preferred slot first, and
 * powers the ESP back down if none of them answers -- so the per-candidate
 * window is a power budget, not just a UX delay: three unreachable sinks at the
 * full ESP_BT_RESUME_WINDOW_MS would keep the radio up for a minute every boot.
 * A sink that is awake and in range answers a page in a couple of seconds.
 *
 * A connect the USER asked for by name gets longer (they are watching it, and
 * headphones coming out of a case take a moment to start answering). */
#ifndef ESP_BT_AUTO_TRY_MS
#define ESP_BT_AUTO_TRY_MS   8000u
#endif
#ifndef ESP_BT_MENU_TRY_MS
#define ESP_BT_MENU_TRY_MS   15000u
#endif
/* Inquiry window for "Add New Device" before the scan stops on its own. */
#ifndef ESP_BT_SCAN_MS
#define ESP_BT_SCAN_MS       20000u
#endif

/* When a sink disappears on its own (headphones into a case, out of range) the
 * link is given ONE sweep to get it back before the ESP is powered down -- brief
 * drops self-heal, and a reconnect is cheaper than making the user go to the
 * menu. This is the floor between two such recovery attempts: without it a sink
 * that connects and drops in a loop would keep the radio hot indefinitely
 * through the one door that is supposed to turn it off. Past the limit a drop
 * powers the ESP down instead of retrying. */
#ifndef ESP_BT_RECOVER_MIN_GAP_MS
#define ESP_BT_RECOVER_MIN_GAP_MS 15000u
#endif

/* ---- IR (docs/ir-and-pokewalker.md) ----
 * SHELVED 2026-08-27: IR + Pokewalker is deferred to a future EXTERNAL ACCESSORY
 * (see docs/pokewalker-handoff.md "DECISION" and [[project_ir_pokewalker]]). All
 * the IR flags below are OFF, so no IR/probe code compiles into the firmware.
 * The code is KEPT for the future: pokewalker.h stays in the tree (its include in
 * main.c is gated on the probe flags), and the ESP-side SIR modem + MAX_PAYLOAD
 * 128 + fw 1.21 are left in place, inert until something sends IR_ENABLE. Flip
 * any flag back to 1 to bring the probe back exactly as it was.
 *
 * Transmit-only SIR on the board's IR LED (ESP GPIO32). There is deliberately
 * NO matching ESP-side build flag: the ESP's IR code is small and inert until
 * the RP2350 sends IR_ENABLE, and every ESP feature flag added so far has at
 * some point been left stuck in CMakeCache.txt and silently shipped the wrong
 * image (project_esp_spi_link). One less flag is one less lost day.
 *
 * Boot-time IR bring-up test (enable the encoder, emit a known byte pattern,
 * read the counters back). Proves the command path only -- with no receiver on
 * this board it CANNOT prove light left the LED. Off while IR is shelved. */
#ifndef ESP_IR_BRINGUP_TEST
#define ESP_IR_BRINGUP_TEST 0
#endif

/* Same reasoning as the cart guards further down: at the main.c call site this
 * would sit inside `#if ESP_LINK_ENABLE` and be skipped when it matters most. */
#if ESP_IR_BRINGUP_TEST && !BOARD_HAS_IR_LED
#error "ESP_IR_BRINGUP_TEST needs the on-board IR emitter, which BOARD_REV_6 removed (docs/cart-dumping.md N4)"
#endif

/* ANSWERED 2026-08-26 on hardware: beacon 2 (invert=0) was dim and beacon 3
 * (invert=1) was bright, so the ESP's SIR encoder idles LOW and pulses HIGH for
 * a zero bit -- which is what this board wants. ESP_IR_INVERT below is 0 and
 * there is no reason to change it. Left in place as a bench tool.
 *
 * Sustained camera-visible IR bursts at the end of the bring-up test, in ms per
 * step (three steps). 0 = off (the polarity answer is already known). There is no receiver on this board, so a phone
 * FRONT camera pointed at the emitter is the only way to confirm light actually
 * leaves it — and comparing the three steps' brightness settles the SIR line
 * polarity, which otherwise needs a scope. Costs 3x this in boot time, so set
 * back to 0 once the answer is known. See esp_link_ir_bringup_test(). */
#ifndef ESP_IR_BEACON_MS
#define ESP_IR_BEACON_MS 0u
#endif

/* ---- Cartridge dumper bring-up (docs/cart-dumping.md 9.2) ----
 * Ladder steps A, B and C from the serial console, before any UI exists. This
 * is the ONLY way to run them: steps A and B happen with a meter and an empty
 * slot, which is not a thing a confirm screen can help with.
 *
 * Step A walks the rail through OFF / ACCESSORY / CART so you can meter
 * TP3V3 / TP5V1 / TPGND1 (expect 0 V / 3.3 V / 5.0 V). Step B loopbacks the
 * shift-register path with NO CARTRIDGE INSERTED -- it runs in ACCESSORY mode,
 * where the mux points the connector's data pins at the RP2350 side, so the
 * data-out register never reaches the cart edge.
 *
 * *** UNPLUG ANY ACCESSORY BEFORE RUNNING THIS. *** Step A drives the slot to
 * CART mode, which is 5 V on CART_VCC -- and the accessory port is the SAME
 * PHYSICAL CONNECTOR (cart-dumping.md 3), specified to third parties as a 3.3 V
 * port (accessory-port.md). This warning is on the PARENT flag, not just on the
 * probe below, because step A energises the connector on its own.
 *
 * Needs ENABLE_CART_PORT, i.e. a v6 board (board_rev.h). */
/* OFF since cart_app.h landed (P2). A/B/C all PASSED on hardware 2026-09-17 and
 * the ladder has nothing left to prove on this board -- but it runs BEFORE the
 * launcher, energises the slot to 5 V and blocks for seconds on every boot, so
 * leaving it on makes the app it was a stepping stone to unpleasant to use.
 * Turn it back on for a NEW board, where steps A and B (meter the rails, loopback
 * an empty slot) are still the only way in. */
#ifndef ESP_CART_BRINGUP_TEST
#define ESP_CART_BRINGUP_TEST 0
#endif

/* How long to DWELL in each rail mode during step A, so there is time to get a
 * probe onto a test point. 0 = walk the modes without stopping (still proves
 * the ESP accepts them; proves nothing about the rail). 3000-5000 is a sane
 * bench value. Costs 3x this in boot time -- set back to 0 once metered. */
/* Rails METERED AND PASSED on hardware 2026-09-17 (0 V / 3.3 V / 5.0 V, and
 * 0 V with the ESP held in reset), so the dwell is back to 0 -- it was only
 * ever there to give a human time to get probes onto the test points, and it
 * costs 3x this in boot time on every flash. */
#ifndef ESP_CART_RAIL_DWELL_MS
#define ESP_CART_RAIL_DWELL_MS 0u
#endif

/* Step C: additionally probe a REAL CARTRIDGE (header, Nintendo logo, both
 * checksums) and peek the first header bytes. Separate flag because it is the
 * first step that needs a cart in the slot -- leave it 0 while bringing up an
 * empty board, or a missing cart reads as a failure of everything above it.
 *
 * This powers the slot at 5 V. Do not run it with an accessory plugged in. */
/* OFF with its parent (see above). The Cart app probes on entry and puts the
 * same header, both checksums and the decoded sizes on the screen, so a probe
 * at boot is now a slower duplicate of a thing you can do with a button. */
#ifndef ESP_CART_PROBE_TEST
#define ESP_CART_PROBE_TEST 0
#endif

/* ---- Bus cycle shaping for the bring-up run ----
 * These are the knobs 4.5 tells you to walk, and CART_POWER carries them at
 * RUNTIME precisely so that finding a cartridge's floor does not cost a
 * lockstep firmware bump on both chips. Without them reachable from here the
 * only caller passes 0/0/0 forever, the ESP defaults always win, and step C's
 * "raise settle_us/access_us" advice has nowhere to go.
 *
 * 0 = let the ESP choose (2 us / 2 us / 8 MHz). settle_us and access_us are
 * paid ONCE PER BYTE, so they are most of a dump's wall-clock time; raise them
 * when reads are unreliable, lower them when you are chasing throughput, and
 * re-run ladder step D after each change with the global checksum as pass/fail.
 * Both are uint8_t on the wire -- 255 us is the ceiling.
 *
 * 1 / 1 (2026-09-24, with ESP fw 1.43): walked down from the ESP's 2 / 2 once
 * 1.42 took the SPI driver out of the per-byte path and left these two delays as
 * most of what a byte costs. Still several times over what the parts need -- a
 * mask ROM's address-to-data is a few hundred ns, a GB's own bus cycle is under
 * 1 us, and the '595s settle in tens of ns -- and 1 is the floor: 0 on the wire
 * means "ESP default", so going lower needs cycle counting on the ESP instead.
 * Covers every bus cycle, reads AND writes (save restore, MBC registers, flash
 * programming); MBC3 clock accesses keep their own 4 us gap regardless.
 * VALIDATE with a re-dump of the Red repro: crc32 must still be 709214AE. If it
 * is not, set these back to 0 -- no ESP rebuild either way.
 *
 * ESP fw 1.46+: a ROM DUMP no longer pays these at all -- the access is hidden
 * inside the next transfer (cart_read_rom_stream). They still shape every SRAM
 * read, every write and every single-byte read. */
#ifndef ESP_CART_SETTLE_US
#define ESP_CART_SETTLE_US 1u   /* address latched -> strobe asserted         */
#endif
#ifndef ESP_CART_ACCESS_US
#define ESP_CART_ACCESS_US 1u   /* strobe asserted -> data latched            */
#endif
/* A CEILING, not a clock (ESP fw 1.49+). At every cart power-up the ESP walks
 * the clock up from 10 MHz -- 11.43, 13.33, 16, 20 (80 MHz / 7..4) -- reading
 * the Nintendo logo at each step, and keeps ONE STEP BELOW the fastest that
 * read cleanly (bus_tune in esp_link_cart.c). The Cart app prints what it
 * settled on ("ESP bus:"). 10 MHz is the floor and the fallback.
 *
 * History: 13.33 MHz as a FIXED clock failed on 2026-09-25 (the probe could
 * not read the header). The cause was the IDF driver, not the '165 alone: at
 * <= ~13 MHz it samples MISO half a clock late, above that it stops, and the
 * read-back round trip is > 75 ns. fw 1.49 forces the late sample at every
 * clock (CART_MISO_HALFCLK), which accepts a round trip of 1.5 bit times.
 * 0 = the ESP's 8 MHz default with no ladder. Rides in CART_POWER. */
#ifndef ESP_CART_CLOCK_HZ
#define ESP_CART_CLOCK_HZ 20000000u /* shift-register SPI clock CEILING       */
#endif

/* The SD card's clock while the ESP holds it for a cart job (Cart app, Play
 * Cartridge). 0 = the ESP's 8 MHz default. 16 MHz is what the WiFi app's lease
 * runs at (FT_SESSION_HZ, HW-validated 2026-09-01) and it is the ceiling: the
 * ESP clamps anything faster (docs/wifi-file-transfer.md 8c). Rides in SD_TAKE,
 * so no ESP rebuild. It does NOT speed a ROM dump's reading -- 1.44's stall
 * counter showed the card writes already hidden behind the cartridge -- only
 * the card work around it: the ESP's mount, a restore's .sav read, the close. */
#ifndef ESP_CART_SD_HZ
#define ESP_CART_SD_HZ 16000000u
#endif
#if ESP_CART_SETTLE_US > 255 || ESP_CART_ACCESS_US > 255
#error "ESP_CART_SETTLE_US / ESP_CART_ACCESS_US are uint8_t on the wire (max 255)"
#endif

/* Probe ladder step 2 (docs/accessory-port.md 3.3.1, rail-split boards only):
 * the camera accessory's 7-bit I2C address on the shared system bus. UNDEFINED
 * until the camera's sensor is chosen, and then the step is skipped entirely --
 * the slot is not even powered for it. Must not be one of the console's own
 * (0x18 DAC, 0x20 IOX, 0x55 gauge, 0x6B IMU, 0x6F RTC; accessory-port.md 4.2).
 *   #define ACC_CAMERA_I2C_ADDR 0x??
 * ACC_CAMERA_SETTLE_MS: ACC_EN high -> the ID read, for a sensor that comes out
 * of reset on the enable. */
#ifndef ACC_CAMERA_SETTLE_MS
#define ACC_CAMERA_SETTLE_MS 20u
#endif

/* The preconditions live HERE, next to the flags, and not at the call site in
 * main.c: that call site sits inside `#if ESP_LINK_ENABLE`, so an #error there
 * is skipped on exactly the build that needs it most -- someone flipping a cart
 * test on while ENABLE_ESP is still 0 gets silence, not a diagnostic. A guard is
 * only worth having where nothing can conditionally skip it. */
#if ESP_CART_BRINGUP_TEST && !ENABLE_CART_PORT
#error "ESP_CART_BRINGUP_TEST needs ENABLE_CART_PORT (a v6 board) - see board_rev.h"
#endif
/* ---- Accessory-port pin check (docs/accessory-port.md) ----
 * Interactive boot-time bench test for metering the accessory lines on an EMPTY
 * slot (or a bare breakout), driven from the serial console: each step prints
 * what to meter, by GB cart pin name and number, and waits for p (q quits
 * and powers down). Never goes to 5 V: ACCESSORY mode only, then OFF.
 * Steps: rail-off ID read (PHI/AUD), 3.3 V + ACC_EN, D0..D5 static levels with
 * D1/PHI/AUD printed live, I2C scan, SPI nCS/MOSI held at 0x00 then 0xFF, a
 * D6->D7 jumper loopback, ACC_EN back low, OFF. On v6 (BOARD_CART_RAIL_SPLIT)
 * the enable is pin 30, active low, and D0 is ACC_GPIO, a console input, so
 * step 3 meters pin 30 and checks pin 22 reads back 0/1.
 *
 * It only runs if p arrives within ESP_ACC_PORT_START_WAIT_MS of the
 * prompt -- with no terminal attached it costs that much boot time and nothing
 * else. Needs ESP fw 1.57 for ACC_EN and the live input levels. */
/* OFF: PASSED on hardware 2026-10-02 (ESP fw 1.57). ACC_EN high/low, PHI/AUD
 * live, I2C bus healthy (0x55 absent = this board's dead gauge), SPI levels and
 * the D6->D7 loopback all good. Two findings, both HARDWARE: D1/ACC_nINT never
 * returned high after being grounded (pull-up missing or a pull-down -- check
 * R14/R15), and the slot read 5.1 V in step 13: OFF after ACCESSORY leaves
 * MODE low + PR1 low, which the TPS2116 treats as "pass the higher input"
 * (datasheet 7.6.1). Turn back on for a new board or after that rework. */
#ifndef ESP_ACC_PORT_TEST
#define ESP_ACC_PORT_TEST 0
#endif
#ifndef ESP_ACC_PORT_START_WAIT_MS
#define ESP_ACC_PORT_START_WAIT_MS 10000u
#endif
#if ESP_ACC_PORT_TEST && !ENABLE_CART_PORT
#error "ESP_ACC_PORT_TEST needs ENABLE_CART_PORT (a v6 board) - see board_rev.h"
#endif

/* Accessory I2C demo: drive a 0.96" SSD1306 OLED module wired to the cart
 * edge (VCC->pin 1, GND->32, SCL->D2 pin 24, SDA->D3 pin 25). Runs at boot
 * after ESP_ACC_PORT_TEST, behind the same p-within-10s gate. HEIGHT is 64 for
 * the common 128x64 module, 32 for the 128x32 strip.
 * OFF: PASSED on hardware 2026-10-07 -- 128x64 module at 0x3C, card + all
 * five animations + all-pixels-on clean. */
#ifndef ESP_ACC_OLED_TEST
#define ESP_ACC_OLED_TEST 0
#endif
#ifndef ESP_ACC_OLED_HEIGHT
#define ESP_ACC_OLED_HEIGHT 64
#endif
#if ESP_ACC_OLED_TEST && !ENABLE_CART_PORT
#error "ESP_ACC_OLED_TEST needs ENABLE_CART_PORT (a v6 board) - see board_rev.h"
#endif

#if ESP_CART_PROBE_TEST && !ESP_CART_BRINGUP_TEST
#error "ESP_CART_PROBE_TEST is ladder step C and runs inside ESP_CART_BRINGUP_TEST - turn that on too"
#endif

/* ---- Flashing step 1: the JEDEC software-ID probe (docs/cart-flashing.md 4) --
 *
 * Asks the cartridge's flash chip what it is. It issues the JEDEC/CFI QUERY
 * sequences ONLY -- there is no erase and no program command anywhere in it, so
 * the flash contents cannot change. It is the gate everything else in
 * cart-flashing.md sits behind: without a chip ID there is no erase
 * granularity, no command set and no way to know whether 5 V programming is
 * even safe, so guessing means erasing a cartridge that cannot be re-downloaded.
 *
 * It is NOT free of side effects on the MBC, which is the whole difficulty
 * (cart-flashing.md 3): the unlock addresses land in the ROM window, so the
 * same writes reach the mapper. The probe walks four address variants
 * deliberately chosen to hit DIFFERENT mapper registers, and puts each one back
 * afterwards. The worst case is a stale bank/RAM-bank select, which the
 * cart_power(OFF) on the way out clears anyway.
 *
 * Writes to 0x0000-0x1FFF are how cartridge SRAM gets enabled, and two of the
 * four variants write there -- so this test ends in cart_power(OFF) on EVERY
 * path, same rule as the bring-up ladder (cart-dumping.md 5.2).
 *
 * Needs a cart in the slot, and puts 5 V on the connector. Do not run it with
 * an accessory plugged in. */
#ifndef ESP_CART_FLASH_ID_TEST
#define ESP_CART_FLASH_ID_TEST 0
#endif
#if ESP_CART_FLASH_ID_TEST && !ENABLE_CART_PORT
#error "ESP_CART_FLASH_ID_TEST needs ENABLE_CART_PORT (a v6 board) - see board_rev.h"
#endif

/* ---- Flashing step 1b: does a PROGRAM cycle actually take? ----------------
 *
 * The step-1 ID probe proves the flash LISTENS. It does not prove the array
 * will CHANGE -- a board can ground WP# and still answer autoselect
 * (cart-flashing.md 7, question 4), and a 3 V die on a 5 V slot could in
 * principle read fine and program badly (question 5).
 *
 * This answers both, without a multimeter and without erasing anything, by
 * programming four bytes into flash that is ALREADY BLANK and that the game
 * never uses. A NOR program cycle only clears bits (1 -> 0), so writing into
 * 0xFF space needs no erase -- which is what makes this the cheapest possible
 * real test of the write path.
 *
 * Target is the top of the MBC-reachable window (bank 0x7F). The game is 1 MB
 * on a 4 MB die, and the dumps already showed the upper banks reading as
 * erased 0xFF. If the cart board never wired the top address line, bank 0x7F
 * aliases down to bank 0x3F -- which the dump ALSO showed as blank, so both
 * cases land on unused space.
 *
 * THE REAL SAFETY INTERLOCK IS THE BLANK CHECK, NOT THIS FLAG. The test reads
 * its target first and refuses to program unless every byte is 0xFF. That is
 * strictly stronger than a compile-time gate: a mis-addressed write cannot
 * land on anything that holds data, because anything holding data is not
 * blank.
 *
 * It DOES leave four bytes programmed in an unused sector. They can only be
 * put back by a sector erase, which is step 4. */
#ifndef ESP_CART_FLASH_WRITE_TEST
#define ESP_CART_FLASH_WRITE_TEST 0
#endif
#if ESP_CART_FLASH_WRITE_TEST && !ESP_CART_FLASH_ID_TEST
/* Not a convenience: the write test takes its unlock addresses AND its byte-vs-
 * word stride from whichever variant the ID probe won with. Programming a part
 * whose command addressing has not been established is how you write garbage
 * into a mapper register and call it a flash failure. */
#error "ESP_CART_FLASH_WRITE_TEST needs ESP_CART_FLASH_ID_TEST=1 - it uses the addressing that probe discovered, and must never run on an unidentified chip"
#endif

/* ---- Flashing step 1c: does a SECTOR ERASE take? -------------------------
 *
 * Erase is a different internal algorithm from program, an order of magnitude
 * slower (0.9 s typical against 16 us), and the first genuinely destructive
 * operation in the ladder. Proving it on one worthless sector is much cheaper
 * than discovering it half-works during a real 1 MB reflash.
 *
 * It erases THE SECTOR STEP 1b JUST WROTE INTO, which makes it self-cleaning:
 * a pass returns those four bytes to 0xFF and leaves the cartridge exactly as
 * it was before the write test. That is why the two are a matched pair and why
 * this one requires the other.
 *
 * The target is a 64 KB sector of erased padding in both the aliased and
 * non-aliased banking cases (see ESP_CART_FLASH_WRITE_TEST). As there, the
 * blank check is the real interlock: the test samples the whole sector and
 * refuses unless everything is 0xFF apart from step 1b's own four bytes.
 *
 * It costs ~1 s of erase plus the poll traffic, so it is cheap to leave on. */
#ifndef ESP_CART_FLASH_ERASE_TEST
#define ESP_CART_FLASH_ERASE_TEST 0
#endif
#if ESP_CART_FLASH_ERASE_TEST && !ESP_CART_FLASH_WRITE_TEST
#error "ESP_CART_FLASH_ERASE_TEST erases the sector ESP_CART_FLASH_WRITE_TEST writes, and shares its target. Turn that on too (it is also what proves the write path before anything destructive runs)."
#endif

/* ---- Flashing step 2: REPAIR a cartridge whose boot sectors were erased ----
 *
 * Step 1e erased two 8 KB sectors of the Pokemon Red repro to prove where the
 * flash fault was: 0x000000 (header, Nintendo logo, entry point, the bootleg's
 * trampoline) and 0x00E000. It answered its question and left the cartridge
 * unbootable -- and, because the logo at 0x0104 IS the cart-detect on this
 * connector, INVISIBLE: every ladder step now reports "no cartridge detected"
 * on a cart that is sitting in the slot and answering perfectly.
 *
 * This puts those bytes back from a ROM on the card.
 *
 * NO ERASE IS INVOLVED, and that is what makes this safe rather than merely
 * likely to work. The damaged sectors are already 0xFF, and a NOR program cycle
 * only clears bits, so blank space takes a write directly -- the same reasoning
 * that made step 1b cheap. Nothing here can widen the damage.
 *
 * Every byte is blank-checked before it is written. A target that is neither
 * 0xFF nor already the wanted value ABORTS the repair rather than programming
 * over it: that is not a sector this was meant to touch.
 *
 * It needs the ID probe, which is what discovers the command addressing -- and
 * on this die the addressing is not guessable (x16 in BYTE mode, so every
 * command address doubles). Never program on guessed addressing. */
/* PASSED ON HARDWARE 2026-09-19, and the proof is exact rather than merely
 * plausible: sectors 0 and 7 were repaired (8108 + 8080 bytes), the verify
 * passed byte for byte, the cartridge came back as logo=OK "POKEMON RED", and a
 * fresh full dump read **crc32=709214AE** -- the SAME CRC32 the cart had before
 * step 1e erased it. The cartridge is byte-identical to how it started.
 *
 * Back to 0: this was a one-off repair of self-inflicted damage. The code stays
 * because the capability it proves is not a one-off -- WE CAN WRITE DATA BACK
 * TO A CARTRIDGE, verified end to end, which is the foundation for restoring a
 * save into a cart's flash. Turn it on when something needs putting back. */
#ifndef ESP_CART_FLASH_REPAIR
#define ESP_CART_FLASH_REPAIR 0
#endif
/* The ROM to repair FROM, in /GBC or the card root, without the extension.
 * MUST be a dump of THIS cartridge -- a clean No-Intro ROM is NOT the same
 * bytes as a repro and would write the wrong entry point and trampoline. */
#ifndef ESP_CART_FLASH_REPAIR_ROM_NAME
#define ESP_CART_FLASH_REPAIR_ROM_NAME "POKEMON_RED"
#endif
#if ESP_CART_FLASH_REPAIR && !ESP_CART_FLASH_ID_TEST
#error "ESP_CART_FLASH_REPAIR needs ESP_CART_FLASH_ID_TEST=1: the probe is what discovers the command addressing (this die is x16 in BYTE mode, so every command address doubles) and what sets s_flash_known. Never program on guessed addressing."
#endif
#if ESP_CART_FLASH_REPAIR && !ENABLE_CART_PORT
#error "ESP_CART_FLASH_REPAIR needs ENABLE_CART_PORT (a v6 board) - see board_rev.h"
#endif

/* ---- Cart ladder steps D-G: real dumps over the SD lease (sd_handover.h) ----
 *
 * These live in sd_handover.h, NOT esp_link.c, because unlike A/B/C they need
 * FatFs and the SD driver: the whole point is that the ESP writes the dump
 * STRAIGHT to the card over the lease, and then we reclaim the bus and verify
 * the file through our own filesystem. Same argument as the phase-1 FS test.
 *
 * ORDER MATTERS: do not turn these on until A/B/C pass. A dump reads over the
 * exact registers step B proves, and it takes minutes rather than seconds, so a
 * bus fault found here costs far more to diagnose than the same fault found
 * there.
 *
 * Steps D (ROM) and E (save) are READ-ONLY with respect to the cartridge and
 * are safe on any cart you care about. */
/* PASSED ON HARDWARE 2026-09-18: a Pokemon Red repro dumped to
 * GBC/POKEMON_RED.gb + Saves/POKEMON_RED/save.sav, and the emulator then played
 * that ROM at 60 fps off the dumped save -- which is stronger proof than any
 * checksum in this file. Back to 0 because the ESP's uniquifier never
 * overwrites, so leaving it on means every boot leaves another <NAME>_2, _3 on
 * the card. Turn it back on for a new cartridge. */
/* ON for ONE BOOT alongside P1 (see the restore flags below), and the pairing is
 * deliberate rather than convenient. main.c runs the dump test BEFORE the
 * restore test, so this boot captures the cart's PRISTINE ROM and save in the
 * moments before P1 mutates the SRAM -- and re-dumping the ROM re-checks its
 * CRC32 against 709214AE, which is a free regression statement that P0's writes
 * went nowhere near flash.
 *
 * ONE boot. The uniquifier never overwrites, so a second boot leaves a
 * POKEMON_RED_2 -- and worse, after P1 that second dump would capture the
 * MUTATED save under a name that looks pristine. */
#ifndef ESP_CART_DUMP_TEST
#define ESP_CART_DUMP_TEST 0
#endif

/* How often to poll CART_STATUS while a job runs. The dump is on its own ESP
 * task so status stays answerable throughout; each poll also feeds the
 * watchdog, which is why the dog window only has to cover ONE round trip
 * instead of the whole multi-minute dump. */
#ifndef ESP_CART_DUMP_POLL_MS
#define ESP_CART_DUMP_POLL_MS 250u
#endif

/* Give up when `done` has not advanced for this long. A STALL timeout rather
 * than a total one: it scales itself to the cartridge (a 2 MB ROM legitimately
 * takes many times longer than a 32 KB save) while still catching a wedged job
 * in seconds instead of minutes. */
#ifndef ESP_CART_DUMP_STALL_S
#define ESP_CART_DUMP_STALL_S 20u
#endif

/* Dump the ROM TWICE and compare the two CRC32s.
 *
 * This is the only proof of a good dump available for a cartridge no database
 * knows -- which, on a shelf of repros, is all of them. The header's global
 * checksum is routinely patched to a constant by repro flashing tools (two
 * different carts here both reported 0x04C7), and a patched header also means
 * the CRC32 matches nothing in cart_name_db.h. With both of those useless, what
 * is left is repeatability: a flaky bus reads differently each time, a good one
 * does not. Costs a second full dump, so it is off by default.
 */
/* OFF by default, and that is the settled policy rather than a placeholder.
 * Repro carts are a small minority of what anyone dumps, and on one the header
 * checksum and the No-Intro table BOTH legitimately disagree with a perfectly
 * good dump -- so the normal outcome is "no independent confirmation", and
 * making every such user pay a second full dump to learn nothing new is the
 * wrong default. The dump is TRUSTED and reported as a repro instead.
 * Turn this on when a specific cart is actually suspected of reading badly. */
#ifndef ESP_CART_DUMP_REPEAT
#define ESP_CART_DUMP_REPEAT 0
#endif

/* ---- Ladder steps F/G: RESTORE. THIS WRITES TO THE CARTRIDGE. ----
 *
 * Every other test in this file is read-only. This one drives the cart's data
 * bus and /WR with SRAM unlocked, which is exactly how a real save dies. It is
 * gated on a SECOND flag that has to be set by hand, and that flag's name is
 * the whole warning: there is no way to turn this on while thinking it is safe.
 *
 * The harness still backs the cartridge's existing save up first and verifies
 * the write by reading it back, but a backup written to a card you then pull is
 * no backup at all. Use a cart whose save you are willing to lose. */
/* PASSED ON HARDWARE 2026-09-21, both phases, on the Pokemon Red repro, and
 * back to 0 because this writes to the cartridge on EVERY boot:
 *   P0 (round trip, ESP_CART_RESTORE_SRC "")          -- two boots, both PASS.
 *   P1 (different content, SRC "POKEMON_RED_MUT")     -- PASS, which is the one
 *      that proves the write path WRITES rather than merely completing.
 * Cart restored from POKEMON_RED_ORIG afterwards and verified byte-identical.
 * Timing knobs were untouched throughout (SETTLE_US/ACCESS_US/CLOCK_HZ all 0).
 *
 * To run it again: the cart must be the RED repro -- genuine 32 KB battery SRAM
 * and expendable. NOT the Yellow repro, which is batteryless and re-copies SRAM
 * from ROM banks 0x44-0x47 at every power-up, so a perfectly good write reads
 * back as a failure (docs/cart-batteryless-saves.md).
 *
 * DO NOT RE-RUN BLIND AFTER A FAILURE. The backup is a save-only dump, so the
 * ESP takes the name VERBATIM -- the uniquifier only runs for ROMs. A second
 * boot therefore overwrites Saves/POKEMON_RED_BAK with whatever the cart holds
 * *now*, which after a failed write is the damaged save, and the good backup is
 * gone. Keep the pristine copy in a folder this harness never writes. */
#ifndef ESP_CART_RESTORE_TEST
#define ESP_CART_RESTORE_TEST 0
#endif
#ifndef ESP_CART_RESTORE_I_HAVE_A_JUNK_CART
#define ESP_CART_RESTORE_I_HAVE_A_JUNK_CART 0
#endif

/* Which folder under GBC/Saves the restore reads from. "" is the round trip
 * (restore the cart's own backup), which is P0 and is now PASSED.
 *
 * P1: point it at a copy of that verified save with bytes flipped across all
 * four 8 KB banks. This is the phase P0 structurally CANNOT replace -- a round
 * trip writes the bytes already on the cart, so a /WR that never asserts reads
 * back identical and PASSES having written nothing. With a different-content
 * source the harness compares the SOURCE against the read-back, so a no-op
 * write path finally fails with a first_diff.
 *
 * PUT THE CART BACK with "POKEMON_RED_ORIG" on the following boot -- NOT with
 * "" and NOT with _BAK. The harness re-dumps the cart over Saves/<N>_BAK before
 * every restore, so by then _BAK holds the MUTATED save; restoring from it
 * would write the mutations straight back and report PASS. _ORIG is a folder
 * the harness never writes, which is the whole reason it exists.
 *
 * Both folders are generated in cart_p1/ -- see cart_p1/MUTATIONS.txt for the
 * 16 planted offsets. */
/* BACK TO "" ON PURPOSE. This is inert while ESP_CART_RESTORE_TEST is 0, but it
 * is the value whoever turns that flag back on inherits -- and "" is the round
 * trip, the only setting that cannot write foreign bytes onto a cartridge. A
 * leftover folder name here would silently make someone's first re-run a
 * destructive restore from a folder they have forgotten the contents of. */
#ifndef ESP_CART_RESTORE_SRC
#define ESP_CART_RESTORE_SRC ""
#endif

#if ESP_CART_DUMP_TEST && !ENABLE_CART_PORT
#error "ESP_CART_DUMP_TEST needs ENABLE_CART_PORT (a v6 board) - see board_rev.h"
#endif
/* The dump harness leases the SD bus, so the lease has to exist. It does not
 * require the lease TESTS to be on -- only that this is an ESP build. */
#if ESP_CART_DUMP_TEST && !ENABLE_ESP
#error "ESP_CART_DUMP_TEST needs ENABLE_ESP: the dump is written by the ESP over the SD lease"
#endif
/* NOT an error: the restore test stands alone. The two share only the watchdog
 * window and the job poller, and sd_handover.h guards those on EITHER flag.
 * Requiring the dump test here would re-dump the whole cartridge on every boot
 * of a restore session -- and the uniquifier never overwrites, so each boot
 * would leave another <NAME>_2, _3, _4 on the card. */
#if ESP_CART_RESTORE_TEST && !ENABLE_CART_PORT
#error "ESP_CART_RESTORE_TEST needs ENABLE_CART_PORT (a v6 board) - see board_rev.h"
#endif
#if ESP_CART_RESTORE_TEST && !ESP_CART_RESTORE_I_HAVE_A_JUNK_CART
#error "ESP_CART_RESTORE_TEST WRITES TO THE CARTRIDGE and can destroy a real save. Set ESP_CART_RESTORE_I_HAVE_A_JUNK_CART=1 to confirm the cart in the slot is expendable (docs/cart-dumping.md 9.2 step F)"
#endif

/* ---- Flashing step 1d: WHICH SECTORS ARE WRITE-PROTECTED? ----------------
 *
 * READ-ONLY. Runs the JEDEC autoselect "sector protect verify" over every
 * sector and prints a map. Nothing is erased, programmed or otherwise changed.
 *
 * Exists because the first real flash attempt failed with ERR_ERASE on sector 0
 * while step 1c had already erased a 64 KB sector at the top of the die without
 * trouble. The MX29LV320C datasheet's pin-table note 2 says "the two outmost
 * boot sectors are protected if WP#/ACC=Vil" -- on a BOTTOM-boot part those are
 * the first two 8 KB sectors, which is bank 0: the header, the entry point and
 * the injected trampoline. Repro boards routinely tie WP# low.
 *
 * That is a hypothesis. This flag turns it into a measurement, and it is the
 * difference between "this cartridge cannot be reflashed" and "we erased the
 * wrong thing" -- worth one boot before writing any more code around it. */
#ifndef ESP_CART_FLASH_PROTECT_SCAN
#define ESP_CART_FLASH_PROTECT_SCAN 0
#endif
#if ESP_CART_FLASH_PROTECT_SCAN && !ESP_CART_FLASH_ID_TEST
#error "ESP_CART_FLASH_PROTECT_SCAN uses the addressing the ID probe discovers - turn ESP_CART_FLASH_ID_TEST on too"
#endif

/* ---- Flashing step 1e: WHY does the sector-0 erase not complete? ---------
 *
 * *** DESTRUCTIVE: erases two sectors of the game, one of them the header. ***
 * Gated on ESP_CART_FLASH_I_WILL_DESTROY_THIS_GAME, same as the real flash.
 *
 * Step 1d ruled out write protection (15 sectors scanned, none protected), so
 * the erase command is reaching a writable sector and still not finishing. The
 * two known data points differ in more than one way at once:
 *
 *   step 1c  64 KB sector, confirm cycle to cart 0x7FF0 (upper window)  PASS
 *   the job   8 KB sector, confirm cycle to cart 0x0000 (low window)    TIMEOUT
 *
 * So this erases TWO sectors to separate those variables:
 *   1. 0x00E000 -- an 8 KB boot sector reached through the UPPER window
 *      (bank 3). If this passes, the 8 KB sector class is fine and the problem
 *      is specific to address 0. If it fails, the whole 8 KB region is.
 *   2. 0x000000 -- sector 0 itself, the exact case that failed.
 *
 * Both run from the CONSOLE over peek/poke, which is the path step 1c already
 * proved works -- so a pass here would mean the fault is in the ESP-side job
 * rather than in the chip or the addressing.
 *
 * And unlike the job, it decodes the chip's actual status: Q7 data# polling,
 * Q6 toggle, and Q5 -- the datasheet's explicit "internal algorithm gave up"
 * flag, which is the difference between "still busy" and "refused". */
#ifndef ESP_CART_FLASH_ERASE_DIAG
#define ESP_CART_FLASH_ERASE_DIAG 0
#endif
#if ESP_CART_FLASH_ERASE_DIAG && !ESP_CART_FLASH_ID_TEST
#error "ESP_CART_FLASH_ERASE_DIAG uses the addressing the ID probe discovers - turn ESP_CART_FLASH_ID_TEST on too"
#endif

/* ---- Flashing steps 4-6: WRITE A ROM ONTO THE CARTRIDGE ------------------
 *
 * The real thing (docs/cart-flashing.md). Erases every sector the new ROM will
 * occupy, programs it from a file on the SD card, then re-reads the array and
 * compares CRC32 against the source.
 *
 * *** THIS IS THE MOST DESTRUCTIVE FLAG IN THIS FILE. *** Every other test
 * either reads, or writes somewhere provably blank, or writes back bytes that
 * were already there. This one DELETES THE GAME. From the moment the first
 * sector is erased the cartridge's previous contents are gone, and on a repro
 * that is the only copy that ever existed -- the content matches nothing in
 * cart_name_db.h, so it cannot be re-downloaded.
 *
 * BACK THE CARTRIDGE UP FIRST (ESP_CART_DUMP_TEST, one boot). That is step 3
 * and it is not optional.
 *
 * ESP_CART_FLASH_ROM_NAME is the SOURCE ROM's base name in /GBC on the card --
 * no directory, no extension; both .gb and .gbc are tried. It must already be
 * on the card. The size must be a whole number of 16 KB banks and must fit both
 * the flash die AND what the cartridge's mapper can address, which are
 * different limits (this cart is a 4 MB die behind an MBC3 that reaches 2 MB).
 *
 * Double-gated, and the second flag's name is the warning. */
#ifndef ESP_CART_FLASH_TEST
#define ESP_CART_FLASH_TEST 0
#endif
#ifndef ESP_CART_FLASH_I_WILL_DESTROY_THIS_GAME
#define ESP_CART_FLASH_I_WILL_DESTROY_THIS_GAME 0
#endif
#ifndef ESP_CART_FLASH_ROM_NAME
#define ESP_CART_FLASH_ROM_NAME "Pokemon Red"
#endif

#if ESP_CART_FLASH_TEST && !ENABLE_CART_PORT
#error "ESP_CART_FLASH_TEST needs ENABLE_CART_PORT (a v6 board) - see board_rev.h"
#endif
#if ESP_CART_FLASH_TEST && !ENABLE_ESP
#error "ESP_CART_FLASH_TEST needs ENABLE_ESP: the ROM is read from the card by the ESP over the SD lease"
#endif
/* Step 1e's confirm-flag guard lives HERE, not up beside the flag itself: the
 * flag it tests is defined further down this file, so up there it read as 0 and
 * the #error fired on exactly the configuration it exists to allow. Same trap
 * the combined guard at the end of this file was written to avoid -- a guard is
 * only meaningful once everything it names has been defined. */
#if ESP_CART_FLASH_ERASE_DIAG && !ESP_CART_FLASH_I_WILL_DESTROY_THIS_GAME
#error "ESP_CART_FLASH_ERASE_DIAG ERASES TWO SECTORS OF THE GAME, INCLUDING THE HEADER. Set ESP_CART_FLASH_I_WILL_DESTROY_THIS_GAME=1 to confirm."
#endif
#if ESP_CART_FLASH_TEST && !ESP_CART_FLASH_I_WILL_DESTROY_THIS_GAME
#error "ESP_CART_FLASH_TEST ERASES THE CARTRIDGE AND OVERWRITES THE GAME. On a repro the old contents are the only copy that will ever exist and cannot be re-downloaded. Dump the cart first (ESP_CART_DUMP_TEST), then set ESP_CART_FLASH_I_WILL_DESTROY_THIS_GAME=1 to confirm."
#endif
/* Not an #error, because the backup is a ONE-BOOT thing and leaving the dump
 * test on would re-dump on every boot -- and the uniquifier never overwrites,
 * so each boot would leave another <NAME>_2, _3, _4 on the card. Requiring it
 * here would therefore force the exact mess it is meant to prevent. */

/* ---- SD bus lease: Phase-0 handover proof (sd_handover.h) ----
 * Boot-time and blocking (~1-2 s). Hands the shared spi0 bus to the ESP as SPI
 * master, has it read sector 0 with the card's chip select held low the whole
 * session, then reclaims. PASSES only if the RP2350's fingerprint of sector 0
 * before the lease, the ESP's fingerprint during it, and the RP2350's again
 * after all match -- so it proves the pads released and re-attached, that the
 * ESP really clocked THIS card, and that the card survived.
 *
 * PASSED ON HARDWARE 2026-08-28 (ESP fw 1.24): all three fingerprints agreed at
 * crc32=A115AC13 and the card identified itself as SanDisk SC16G, so this is 0.
 * Turn it back to 1 to re-check the lease after touching esp_link_sd.c, the SPI
 * slave park/resume, or anything that moves the shared-bus wiring.
 *
 * Groundwork for cart dumping (docs/esp-sd-handover.md). Nothing else in the
 * firmware leases the bus yet, so at 0 the whole feature is dormant — the ESP
 * still carries the code, it is simply never commanded. */
#ifndef ESP_SD_BRINGUP_TEST
#define ESP_SD_BRINGUP_TEST 0
#endif

/* ---- SD bus lease: Phase-1 filesystem proof (sd_handover.h) ----
 * Boot-time and blocking. Takes the lease in MOUNT mode, has the ESP create a
 * 1 MiB file on the card through its own FatFs, then reclaims the bus and
 * verifies the identical bytes through OURS (size + CRC32). Also prints the
 * write/read throughput, which is how the session clock gets tuned -- the clock
 * rides in SD_TAKE, so sweeping ESP_SD_FS_TEST_HZ needs no ESP reflash.
 *
 * This is the prerequisite for the WiFi File Transfer app: the ESP cannot serve
 * files it cannot mount. Leave at 1 until it passes on hardware, then set it
 * back to 0 like ESP_SD_BRINGUP_TEST.
 *
 * NOTE: it leaves esptest.bin (1 MiB) on the card root. Delete it afterwards --
 * or from the File Transfer app itself, which is a fair first thing to try. */
#ifndef ESP_SD_FS_BRINGUP_TEST
#define ESP_SD_FS_BRINGUP_TEST 0
#endif

/* ---- Phase 1 Test A: the Pokewalker TX-only probe (pokewalker.h) ----
 * Boot-time, blocking, serial-narrated. Puts a countdown on the console, then
 * blasts well-formed 0xFA session-start packets while you press CONNECT on a
 * real Pokewalker -- once per checksum byte order, because a wrong byte order
 * is indistinguishable from "the walker cannot hear us" (see pokewalker.h).
 *
 * The walker's own LCD is the oracle, and the signal is WHICH MESSAGE it shows:
 * "No trainer found" is reached only after 20 advertisements with ZERO bytes
 * received, so anything else means it heard us. PASSED ON HARDWARE 2026-08-26
 * at the full 115200, so this is now 0 -- turn it back on only to re-measure
 * the link after an optical or emitter change. See docs/ir-and-pokewalker.md. */
#ifndef PW_PROBE_TEST
#define PW_PROBE_TEST 0
#endif

/* ---- Phase 1 Test B: can a TX-ONLY device get past the session ID? ----
 * Read-only: the only session-carrying command it sends is 0xF4 (disconnect),
 * which is session-checked but writes NOTHING. Needs a walker battery pull
 * first -- see the ROM citations in pokewalker.h. Off by default: Test A must
 * pass before Test B means anything.
 *
 * v2 (2026-08-27) runs in two stages. Stage 1 qualifies the optical link
 * against the walker's 20-strike CUMULATIVE CRC limit; stage 2 only sweeps if
 * stage 1 passes. Run 1 skipped that and reported a false hit, because an
 * abort and a real hit both leave the comms screen -- the difference is
 * whether an ERROR MESSAGE appears.
 *
 * Off while IR is shelved (2026-08-27). Flip back to 1 to resume Test B. */
#ifndef PW_PROBE_TEST_B
#define PW_PROBE_TEST_B 0
#endif

/* Same reasoning again. v6 removed the emitter and receiver outright, so these
 * probes would drive an ESP pin that is wired to the cart port instead. */
#if (PW_PROBE_TEST || PW_PROBE_TEST_B) && !BOARD_HAS_IR_LED
#error "PW_PROBE_TEST needs the on-board IR emitter, which BOARD_REV_6 removed (docs/pokewalker-handoff.md)"
#endif

/* SIR line polarity, HW-VALIDATED 2026-08-26 as 0 (see ESP_IR_BEACON_MS above).
 * Every IR call passes this rather than a bare `false`, so if a board revision
 * ever inverts the drive there is exactly one place to change. */
#ifndef ESP_IR_INVERT
#define ESP_IR_INVERT 0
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

/* Version of the esp-link firmware embedded in THIS Pico build. Must match the
 * esp32/esp-link build compiled into esp_link_testapp_image.h (the ESP sets its
 * own version with idf.py -DESP_LINK_FW_MAJOR=/-DESP_LINK_FW_MINOR= and reports
 * it over GET_INFO). At boot the link reads the running ESP version and reflashes
 * ONLY when the ESP is older than this - so bump these in lockstep whenever you
 * embed a newer esp-link.bin. Also overridable via CMake -D. */
#ifndef ESP_LINK_FW_EXPECTED_MAJOR
#define ESP_LINK_FW_EXPECTED_MAJOR 1
#endif
#ifndef ESP_LINK_FW_EXPECTED_MINOR
#define ESP_LINK_FW_EXPECTED_MINOR 62   /* 1.62: the File Transfer page has a NAME, http://picopal.local (esp_link_names.c, ESP_LINK_AP_HOSTNAME in esp_link_proto.h). Two raw-lwIP UDP responders, no socket and no task: mDNS on 5353 answers picopal.local (A, plus NSEC for AAAA), plain DNS on 53 answers picopal / picopal.local and NXDOMAINs everything else -- the IDF DHCP server already offers 192.168.4.1 as DNS, so DHCP is unchanged. Started on the first IP_EVENT_AP_STAIPASSIGNED, stopped in esp_link_wifi_ap_stop(). Nothing changes on the wire. NOT HW-tested: VALIDATE iPhone Safari + a laptop open http://picopal.local, and the IP still works. Build with the 1.61 line below with -DESP_LINK_FW_MINOR=62.
                                         * 1.61: the real v6 GBA rail split (docs/cart-dumping.md 7.6, accessory-port.md 3.3.1). New ESP build flag CART_RAIL_SPLIT (idf.py -DCART_RAIL_SPLIT=1 for the real v6, 0 or unset for the mockup and earlier): RAIL_SELECT on GPIO13 drives PR1, MODE_SELECT only the mux, ADD_OE on GPIO15, CART_EN on GPIO12, nCS_SRAM2 (active low, via U4D) on GPIO32, DATA_OE (U6's enable, no U23 gate) on GPIO27, the accessory enable moves to cart pin 30 (nACC_EN, ACTIVE LOW, the nCS_SRAM2 line) and pin 22 becomes ACC_GPIO on GPIO22 shared with LATCH_OUT, and the fat-pipe CS moves from GPIO27 to GPIO38. New wire flag ESP_LINK_CART_PWRF_RAIL_SPLIT (0x08, board_rev.h BOARD_CART_RAIL_SPLIT, every CART_POWER): an ESP whose build disagrees refuses with ESP_LINK_CART_ERR_BOARD before touching a pin, and the console build #errors if the embedded image disagrees. New mode ESP_LINK_CART_PWR_GBA (3.3 V + shift registers) and command CART_GBA_PROBE (0x25 -> esp_link_cart_gba_info_t, 28 bytes). On the console, every CART-mode CART_POWER on a rail-split board runs the probe ladder first (esp_link_cart_identify) and never sends 5 V unless it clears. Nothing changes on the wire for the mockup. VALIDATE on the real v6: GBA cart -> "GBA: OK" with its title; GB cart -> ladder clears and the Red repro dumps crc32 709214AE; empty -> straps 11, no GBA header, 5 V probe finds no logo. Build with `idf.py -DESP_LINK_FW_MAJOR=1 -DESP_LINK_FW_MINOR=61 -DESP_LINK_SPI_SLAVE_ENABLE=1 -DESP_LINK_BT_ENABLE=1 -DESP_LINK_IR_ENABLE=0 -DCART_SPLIT_MISO=1 -DCART_RAIL_SPLIT=<0|1> build`.
                                         * 1.60: the BQ25616J OTG boost powers the cart slot (docs/usb-c-otg.md). board_rev.h BOARD_CART_NRD_GPIO5 is now BOARD_HAS_OTG and the wire flag ESP_LINK_CART_PWRF_OTG -- same bit 0x04, so nothing on the wire moved. With it set, esp_link_cart_power() latches GPIO4 as an output (low before direction, never gpio_reset_pin) and, for CART mode only, raises OTG and waits CART_BOOST_SETTLE_MS (100 ms: the BQ's own 30 ms enable delay, SLUSDF7A 9.3.4, plus an unmeasured soft-start) BEFORE CART_EN; on the way back to OFF it drops OTG AFTER CART_EN + the rail settle. Every cart operation goes through that one function, so dump, save backup/restore, flash and Play Cartridge are all covered. Without the flag GPIO4 is nRD and nothing changes: the slot's 5 V is USB VBUS, as before. The console also refuses to put the slot at 5 V on an OTG board below CART_OTG_MIN_mV unless the gauge reads charge current (cart_app.h cart_5v_ok). No struct changed. VALIDATE on v6 with BOARD_HAS_OTG=1, on battery with nothing plugged in: scope VBUS + OTG through a dump (OTG high ~100 ms before CART_EN, low after it), re-dump the Red repro, crc32 709214AE; then repeat with a charger attached. On the test board (flag 0) re-dump once to prove nothing moved. Build with `idf.py -DESP_LINK_FW_MAJOR=1 -DESP_LINK_FW_MINOR=60 -DESP_LINK_SPI_SLAVE_ENABLE=1 -DESP_LINK_BT_ENABLE=1 -DESP_LINK_IR_ENABLE=0 -DCART_SPLIT_MISO=1 build`.
                                         * 1.59: nRD's ESP pin comes from the board. v6 swaps GPIO4 and GPIO5 (docs/usb-c-otg.md, "Pin swap"): nRD moves to GPIO5, whose reset pull-up is the strobe's idle level, and GPIO4, whose reset pull-down is "boost off", becomes the BQ25616J's OTG enable. The console sends board_rev.h BOARD_CART_NRD_GPIO5 as ESP_LINK_CART_PWRF_NRD_GPIO5 on every CART_POWER, exactly like PR1_INV. The ESP no longer drives nRD from pins_init() (CART_STATUS runs that before the board is known, and on v6 "nRD high" on GPIO4 is the boost switched on), and latches the pin on the first CART_POWER instead. Until then the board's 10k pull-up holds nRD deasserted. The hot loop strobes it through a RAM mask (NRD_HI/NRD_LO) instead of a literal shift. No struct changed. VALIDATE on the reworked-v5 board (flag 0, nRD still GPIO4): re-dump the Red repro, crc32 709214AE, and check the dump rate hasn't moved. Build with `idf.py -DESP_LINK_FW_MAJOR=1 -DESP_LINK_FW_MINOR=59 -DESP_LINK_SPI_SLAVE_ENABLE=1 -DESP_LINK_BT_ENABLE=1 -DESP_LINK_IR_ENABLE=0 -DCART_SPLIT_MISO=1 build`.
                                         * 1.58: the slot is OFF after every mode, not just some. OFF used to drop CART_EN only and leave MODE_SELECT where the last mode put it, and MODE low + PR1 low is the TPS2116's "higher input wins" corner -- 5.1 V measured on the slot after ACCESSORY mode (acc test step 13, 2026-10-02). Power-down now also parks MODE_SELECT at the board's OFF level, CART_EN first so a cart stays at 5 V until shutdown. That level FLIPS with the PR1 inverter rework (board_rev.h BOARD_CART_PR1_INVERTED), so the console sends it as ESP_LINK_CART_PWRF_PR1_INV on every CART_POWER and the ESP no longer drives MODE_SELECT at all until the first one arrives -- the board's pull holds the rail off meanwhile. No struct changed. VALIDATE: meter TP CART_VCC = 0 V after the Cart app exits AND after the accessory test (re-enable ESP_ACC_PORT_TEST, step 13), on whichever board revision BOARD_CART_PR1_INVERTED describes. Build with `idf.py -DESP_LINK_FW_MAJOR=1 -DESP_LINK_FW_MINOR=58 -DESP_LINK_SPI_SLAVE_ENABLE=1 -DESP_LINK_BT_ENABLE=1 -DESP_LINK_IR_ENABLE=0 -DCART_SPLIT_MISO=1 build`.
                                         * 1.57: accessory-port control. CART_POWER's reserved `flags` byte carries ESP_LINK_CART_PWRF_ACC_EN: in ACCESSORY mode the ESP raises ACC_EN (GPIO13 -> cart pin 22) once the rail has settled, and drops it BEFORE the rail on any transition. esp_link_cart_status_t's `reserved2` is now `acc_pins` (ACC_EN as driven, live ACC_nINT / IN0 / IN1, plus a VALID bit a 1.56 ESP leaves clear); CART_STATUS runs pins_init() so IN0/IN1 read correctly with the rail OFF. No struct changed size. Used by ESP_ACC_PORT_TEST. VALIDATE: the boot log shows ACC_EN=HIGH in step 1 and low in step 4, and grounding cart pin 23 during a dwell prints ACC_nINT=LOW. Build with `idf.py -DESP_LINK_FW_MAJOR=1 -DESP_LINK_FW_MINOR=57 -DESP_LINK_SPI_SLAVE_ENABLE=1 -DESP_LINK_BT_ENABLE=1 -DESP_LINK_IR_ENABLE=0 -DCART_SPLIT_MISO=1 build`.
                                         * 1.56: MBC7 saves, and the MBC3 clock becomes READ ONLY. MBC7 (Kirby Tilt 'n' Tumble, cart type 0x22) is ESP_LINK_CART_MBC_MBC7 instead of UNKNOWN: ROM bank at 0x2000, a second RAM gate (0x4000 <- 0x40), and the save is the 93LC56 EEPROM (93LC66 on Command Master, 512 bytes) bit-banged through the 0xA080 register -- no PHI needed, only the accelerometer uses it. The probe reports ram_bytes 256/512 so every console save path works unchanged. Dumps read the EEPROM twice and compare; restores program only the words that differ and read each back. .sav layout = the emulator's, big-endian words. The clock: a restore no longer writes the MBC3/MBC30 clock at all (mbc3_rtc_write is gone, a .sav's clock block is ignored). Its clock-domain crossing is clocked by PHI (MBC3 pin 29 = cart pin 2), which this board does not drive -- 1.51-1.55 were the clock-write lab that established it (parked in git stash "rtc-lab 1.51-1.55"); one of those runs left the Crystal JP clock HALTED. Dumps still read the clock (the first read after power-up is reliable). VALIDATE: Kirby -- sheet reads "MBC7 ... 256 B save"; Dump Save gives a 256-byte save.sav that plays with its calibration intact; Write Save of a changed save verifies. Crystal -- Write Save / Play Cartridge write-back leave the cart clock untouched (next dump reads it ticking on). Build with `idf.py -DESP_LINK_FW_MAJOR=1 -DESP_LINK_FW_MINOR=56 -DESP_LINK_SPI_SLAVE_ENABLE=1 -DESP_LINK_BT_ENABLE=1 -DESP_LINK_IR_ENABLE=0 -DCART_SPLIT_MISO=1 build`.
                                         * 1.50: CART_PROBE sends the header bytes the console needs to NAME a cartridge before it is dumped. esp_link_cart_info_t GREW AT THE TAIL, 40 -> 48 bytes: code[4] = 0x013F-0x0142 raw (the CGB product code, "BXTJ" = Pocket Monsters Crystal JP -- the title field stops short of it on purpose) and dest = 0x014A as ESP_LINK_CART_DEST_* (0 = unknown, so an older ESP reads as "either region"). The console looks the code up in cart_code_index, else matches the title against cart_title_list (cart_name_db.h). VALIDATE: the probe line prints code="BXTJ" dest=Japan for Crystal JP, and the sheet reads "Pocket Monsters - Crystal Version (Japan)" on a card that has never seen it. Build with `idf.py -DESP_LINK_FW_MAJOR=1 -DESP_LINK_FW_MINOR=50 -DESP_LINK_SPI_SLAVE_ENABLE=1 -DESP_LINK_BT_ENABLE=1 -DESP_LINK_IR_ENABLE=0 -DCART_SPLIT_MISO=1 build`.
                                         * 1.49: the shift-register clock is MEASURED at cart power-up. bus_word_prime() forces the late (half-clock) MISO sample at every clock -- the IDF driver drops it above ~13 MHz, which is why a fixed 13.33 MHz failed -- and bus_tune() walks 10 -> 11.43 -> 13.33 -> 16 -> 20 MHz reading the Nintendo logo 4x at each step, keeping one step below the fastest that passed (10 MHz if nothing passes). clock_hz in CART_POWER is now a ceiling. It then times an 8-bit and a 32-bit transfer and an SPI register read, to split a transfer's clocks from its fixed cost. esp_link_cart_status_t GREW AT THE TAIL, 32 -> 44 bytes (clk_khz, tune_pass, tune_flags, xfer8_ns, xfer32_ns, reg_ns); the bump forces the reflash. CART_MISO_HALFCLK 0 / CART_BUS_TUNE 0 in esp_link_cart.c put back 1.48's bus. VALIDATE: re-dump the Red repro, crc32 709214AE. Build with `idf.py -DESP_LINK_FW_MAJOR=1 -DESP_LINK_FW_MINOR=49 -DESP_LINK_SPI_SLAVE_ENABLE=1 -DESP_LINK_BT_ENABLE=1 -DESP_LINK_IR_ENABLE=0 -DCART_SPLIT_MISO=1 build`.
                                         * 1.48: a ROM dump's global checksum + CRC32 move off the cartridge reader's core. The 1.47 profile put them at 191 ms/MB on core 1 between blocks while the card writer on core 0 waited on the card with time to spare (8 ms of reader stall per MB), so wr_task() now digests each block before it fwrite()s it (wr_digest; in order, because the writer takes blocks in order) and publishes checksum_calc/crc32 itself. The inline path (CART_OVERLAP_WRITES 0, or no writer) digests in wr_submit() as before. No struct or command changed. VALIDATE: re-dump the Red repro, crc32 709214AE, running_cksum C086. Build with `idf.py -DESP_LINK_FW_MAJOR=1 -DESP_LINK_FW_MINOR=48 -DESP_LINK_SPI_SLAVE_ENABLE=1 -DESP_LINK_BT_ENABLE=1 -DESP_LINK_IR_ENABLE=0 -DCART_SPLIT_MISO=1 build`.
                                         * 1.47: diagnostics only. esp_link_cart_status_t GREW AT THE TAIL, 24 -> 32 bytes: rd_xfer_ms / rd_other_ms / sum_ms / yield_ms split a ROM dump's cartridge reader (SPI transfers vs the rest of the read loop vs the ESP's CRC+checksum vs the per-bank yield), which the Cart app prints after "Dumping timing". The bump forces the reflash -- a 1.46 ESP answers 24 bytes and the console now demands 32. VALIDATE: re-dump the Red repro, crc32 709214AE. Build with `idf.py -DESP_LINK_FW_MAJOR=1 -DESP_LINK_FW_MINOR=47 -DESP_LINK_SPI_SLAVE_ENABLE=1 -DESP_LINK_BT_ENABLE=1 -DESP_LINK_IR_ENABLE=0 -DCART_SPLIT_MISO=1 build`.
                                         * 1.46: ROM block reads hide the cartridge's access time inside the transfer. cart_read_rom_stream() holds nRD low for the whole block (as a real DMG does on every non-write cycle) and runs one address AHEAD: capture byte i, latch addr i+1, then one 16-bit transfer shifts byte i out and addr i+2 in -- so the ROM answers for addr i+1 during the transfer instead of during the 1+1 us settle/access wait that 1.45 paid after it. Those two knobs no longer apply to ROM block reads; SRAM, writes and single reads keep them. CART_ROM_STREAM 0 in esp_link_cart.c puts back the 1.45 loop. Ships with ESP_CART_CLOCK_HZ 10 MHz (console side). No struct or command changed. VALIDATE: re-dump the Red repro, crc32 709214AE. Build with `idf.py -DESP_LINK_FW_MAJOR=1 -DESP_LINK_FW_MINOR=46 -DESP_LINK_SPI_SLAVE_ENABLE=1 -DESP_LINK_BT_ENABLE=1 -DESP_LINK_IR_ENABLE=0 -DCART_SPLIT_MISO=1 build`.
                                         * 1.45: the per-byte bus path stops reading SPI registers. 1.44's timing line showed the dump bound by the cartridge bus (133 KB/s, only 229 ms of the 7.7 s waiting on the card), and the dump and restore rates solved together put a transfer at ~4.7 us against 2 us of clocks -- the spi_ll_* bitfield read-modify-writes. bus_word() now writes the bit lengths only when they change, starts with a whole-register write of SPI_USR and polls SPI_USR clearing (as IDF's flash LL does) instead of clearing and polling trans_done; CART_BUS_LEAN 0 puts the 1.43 sequence back. The two per-byte delays are the same cycle-counter wait inlined (bus_delay_us). No struct or command changed. VALIDATE: re-dump the Red repro, crc32 709214AE. Build with `idf.py -DESP_LINK_FW_MAJOR=1 -DESP_LINK_FW_MINOR=45 -DESP_LINK_SPI_SLAVE_ENABLE=1 -DESP_LINK_BT_ENABLE=1 -DESP_LINK_IR_ENABLE=0 -DCART_SPLIT_MISO=1 build`.
                                         * 1.44: diagnostics only. esp_link_cart_status_t's unused `reserved` half-word is now `wr_stall_ms`: how long a ROM dump's cartridge reader sat waiting on the card writer. Same size, so no protocol break (a 1.43 ESP reports 0). With the console's new per-phase timing line in cart_run_job it says whether a dump is bound by the cartridge bus (stall ~0) or by the SD card. Build with `idf.py -DESP_LINK_FW_MAJOR=1 -DESP_LINK_FW_MINOR=44 -DESP_LINK_SPI_SLAVE_ENABLE=1 -DESP_LINK_BT_ENABLE=1 -DESP_LINK_IR_ENABLE=0 -DCART_SPLIT_MISO=1 build`.
                                         * 1.43: two speed-ups, no struct or command changed. (1) A ROM dump overlaps its card writes with its cartridge reads: dump_rom() hands each 4 KB block to a writer task on core 0 (double-buffered, at the LINK task's priority so a long fwrite can never hold off a CART_STATUS reply past the console's 500 ms) and reads the next block on core 1 meanwhile, hiding the ~1.5-2 s/MB the ESP spent writing the card at 8 MHz. CART_OVERLAP_WRITES 0 in esp_link_cart.c, or a writer that cannot be created, is the old inline fwrite. (2) Bluetooth comes up in the BACKGROUND: app_main used to run the whole ~0.8 s BT bring-up before it opened the UART, so every cold wake waited for it -- including the cart port's, which never uses BT. Now the link answers as soon as the app is up (esp_link_bt_start_async), BT reads OFF until it is fully up, start/stop are serialised by a lock (XFER_WIFI_START can arrive mid-start), and a second start on a live stack is a no-op instead of marking it OFF. The console waits for the link alone on cart paths (bt_esp_power_up_link_blocking) and for the stack where it needs it (bt_esp_wait_stack: the scan, and main.c's auto-connect check). VALIDATE: re-dump the Red repro, crc32 must still be 709214AE; then check BT audio still auto-connects at boot. Build with `idf.py -DESP_LINK_FW_MAJOR=1 -DESP_LINK_FW_MINOR=43 -DESP_LINK_SPI_SLAVE_ENABLE=1 -DESP_LINK_BT_ENABLE=1 -DESP_LINK_IR_ENABLE=0 -DCART_SPLIT_MISO=1 build`.
                                         * 1.42: the cart bus takes the IDF SPI driver out of its per-byte path. spi_device_polling_transmit() measured ~21 us a call around a 2-3 us transfer, and the bus made one call per byte on a dump (1 MB = 30 s) and four per byte on a save restore (32 KB = ~2 s of the 3.5 s write-back). bus_word() in esp_link_cart.c now runs each transfer on the SPI3 registers with the driver's own spi_ll_* calls, after ONE driver transaction per bus_up() has loaded the validated configuration -- so the waveform on the pins is unchanged and only the dead time between transfers is gone. The pipelined block read also drops from 24 to 16 clocks a byte (the '165's 8 data clocks double as the first 8 clocks of the next address; CART_PIPE_BITS 24 restores the old framing), and MBC3 clock accesses get the explicit 4 us gap Pan Docs recommends, which the driver overhead used to provide by accident. Timing knobs unchanged (2/2 us, 8 MHz). No struct or command changed. VALIDATE by re-dumping the Red repro: crc32 must still be 709214AE. Build with `idf.py -DESP_LINK_FW_MAJOR=1 -DESP_LINK_FW_MINOR=42 -DESP_LINK_SPI_SLAVE_ENABLE=1 -DESP_LINK_BT_ENABLE=1 -DCART_SPLIT_MISO=1 build`.\n                                         * 1.41: the timed retention check (1.39/1.40) is REMOVED and a restore is fast again. It power-cycled the slot and re-read the save to find out whether the cart keeps it, but the decay cannot be watched -- reading the sample means powering the rail back up, which stops it -- so it was one shot at a duration guessed in advance. 500 ms reported HELD on a cart whose save was gone 15 s later, and the only way to make it honest was to wait longer, which is seconds added to EVERY restore for an answer that still proves nothing. esp_link_cart_status_t's `retention` byte reverts to `reserved`; the struct never changed size through any of this. The deterministic replacement is to detect the batteryless machinery in the ROM. Build with `idf.py -DESP_LINK_FW_MAJOR=1 -DESP_LINK_FW_MINOR=41 -DESP_LINK_SPI_SLAVE_ENABLE=1 -DCART_SPLIT_MISO=1 build`.\n                                         * 1.40: CART_RETAIN_OFF_MS 500 ms -> 3 s. The first hardware run of the 1.39 retention check reported HELD on the Red repro and the save was gone by the next session ~15 s later -- the cart's bulk capacitance carried its SRAM through half a second, which the 'tens of milliseconds' estimate behind 500 ms did not allow for. 3 s is a longer guess and cannot be made into a proof: the decay cannot be watched, because reading the sample means powering the rail back up, which stops it. So the CONSOLE side changed too -- HELD is no longer reported to the user at all and only LOST is acted on, making the check one-way. No struct or command changed. Build with `idf.py -DESP_LINK_FW_MAJOR=1 -DESP_LINK_FW_MINOR=40 -DESP_LINK_SPI_SLAVE_ENABLE=1 -DCART_SPLIT_MISO=1 build`.\n                                         * 1.39: a RESTORE now measures whether the cartridge KEEPS the save. restore_sav()'s read-back runs with the rail up, so it only ever proved the SRAM cells took the bytes -- on a batteryless repro they are gone the moment power drops, and the console reported \"Save restored -- the cart verified every byte\" over a cart that had already forgotten it. retain_check() samples 256 bytes per RAM bank, drops the rail for 500 ms (CART_RETAIN_OFF_MS -- CART_RAIL_SETTLE_MS's 10 ms is sized to settle a rail, not to erase a memory), brings it back and re-reads. The verdict rides in esp_link_cart_status_t's old `reserved` half-word as ESP_LINK_CART_RET_*, so THE STRUCT DID NOT CHANGE SIZE and a 1.38 ESP simply answers 0 = NOTRUN, which the console shows as the old wording rather than as a failure. Build with `idf.py -DESP_LINK_FW_MAJOR=1 -DESP_LINK_FW_MINOR=39 -DESP_LINK_SPI_SLAVE_ENABLE=1 -DCART_SPLIT_MISO=1 build`.\n                                         * 1.38: CART_PROBE now answers "mask ROM or NOR flash". esp_link_cart_probe() runs the flasher's own flash_probe() once the logo has matched, and reports is_flash / flash_mfr / flash_dev -- which is the only genuine-vs-reproduction test available BEFORE a dump (the CRC32 verdict costs the whole read first). esp_link_cart_info_t GREW AT THE TAIL, 36 -> 40 bytes, and the console deliberately accepts the old 36-byte answer and zeroes the rest (FL_UNKNOWN), so a 1.37 ESP still talks to this build for everything else and only loses the pip. The bump is what forces the reflash: a same-version image is never flashed, so without it the new probe would be embedded and never running. Build with `idf.py -DESP_LINK_FW_MAJOR=1 -DESP_LINK_FW_MINOR=38 -DESP_LINK_SPI_SLAVE_ENABLE=1 -DCART_SPLIT_MISO=1 build`.\n                                         * 1.37: measure the erase instead of guessing at it. Erase timeout 10 s -> 60 s (the 10 s limit only ever proved 'longer than 10 s', which fits a slow sector, a mis-queued CHIP erase at 35 s typical, and a stuck one equally well); a 200 us settle after the confirm cycle clears the ~50 us SECTOR ERASE TIME-OUT WINDOW that the ESP's first poll was landing inside and the console's link-paced poll never got near; and the first sector's elapsed time is reported via checksum_calc on success. No struct or command changed.\n                                         * 1.36: erase-path fixes + diagnostics. flash_wait() now YIELDS while polling (a multi-second tight loop on core 1 starved the idle task AND hammered the cart bus back-to-back, the one behavioural difference from the console-driven erase that works); an explicit flash_reset() runs before the erase loop so a stale autoselect/CFI mode cannot make a successful erase look like a timeout; and an erase failure now carries the failing sector + two status reads back in crc32/checksum_calc for the console to decode. No struct or command changed.\n                                         * 1.35: a FLASH job no longer requires a readable cartridge header. Once bank 0 is erased the cart has no Nintendo logo, so the probe that job_task runs first rejected it -- stranding the exact half-written cartridge that a re-run exists to recover. The mapper now comes from the SOURCE ROM's header instead, which is also simply more correct. No struct or command changed.
                                         * 1.34: flash_open_src() searches the CARD ROOT as well as /GBC. A source ROM is not a dump: dumps land in /GBC because that is where the emulator looks, but a ROM a human copied on to flash is wherever they put it. No struct or command changed.
                                         * 1.33: adds CART_FLASH_START (0x24) -- the ESP-side job that erases a repro cartridge and programs a ROM onto it from the SD lease, plus the F_ERASED / F_VERIFIED stage flags and the NO_FLASH/ERASE/PROGRAM/TOO_BIG error codes. NO EXISTING STRUCT CHANGED, so a 1.32 ESP still talks to this build correctly for everything else -- it simply NACKs the new command, which reads as "flash refused" rather than as a broken link. The bump is what forces the reflash: a same-version image is never flashed, so without it the new job would be embedded and never running. Build with `idf.py -DESP_LINK_FW_MAJOR=1 -DESP_LINK_FW_MINOR=33 -DESP_LINK_SPI_SLAVE_ENABLE=1 -DCART_SPLIT_MISO=1 build`.
                                         * 1.32: SRAM_OFF false alarm -- job_start() masked stage_flags down to POWERED|PROBED, clearing F_SRAM_OFF, and nothing re-set it for a ROM-only job. Reporting bug only; no struct changed.
                                         * 1.31: CART protocol grew -- esp_link_cart_dump_t carries the console-chosen name, esp_link_cart_status_t carries crc32. BOTH STRUCTS CHANGED SIZE, so a 1.30 ESP answers CART_STATUS with 20 bytes where this side now requires 24 and every status poll fails. Also: CGB 11-byte title fix, paired ROM/save-folder uniquifier, CRC32 */
#endif

/* 0 (production) = only reflash when the ESP is OLDER than the embedded image
 *   (>= is "up to date"); never downgrades, never re-flashes the same version.
 * 1 (dev/reset) = reflash on ANY version mismatch, including a DOWNGRADE. This is
 *   self-terminating (after the flash the versions match), so it does NOT loop -
 *   set it, drop ESP_LINK_FW_EXPECTED_* (and the ESP build) to the version you
 *   want, boot once to reset the ESP to it (e.g. back to 1.0), then set back to 0. */
#ifndef ESP_LINK_ALLOW_DOWNGRADE
#define ESP_LINK_ALLOW_DOWNGRADE 0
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

/* Bootloader + partition-table offsets (standard ESP-IDF single-app layout).
 * Used only for a FULL first-install over the strap when the ESP flash is blank
 * (app-only won't boot without these). Match esp32/esp-link/build/flash_args. */
#ifndef ESP_LINK_BOOTLOADER_FLASH_OFFSET
#define ESP_LINK_BOOTLOADER_FLASH_OFFSET 0x1000u
#endif
#ifndef ESP_LINK_PARTTABLE_FLASH_OFFSET
#define ESP_LINK_PARTTABLE_FLASH_OFFSET  0x8000u
#endif

/* ---- Every test above needs the link to have been BROUGHT UP ----
 * Placed at the very end so all the flags it names are already defined.
 *
 * esp_link_init() -- IOX_ESP_EN high, uart1 configured, GPIO0 strap set -- runs
 * in exactly one place: inside esp_link_bringup_test(), under
 * ESP_LINK_BRINGUP_TEST. So with that flag off, every one of these tests
 * transmits into an unpowered ESP on an uninitialised UART and reports "no
 * response" at each step, which reads exactly like a wiring fault. That is a
 * whole wasted bench session, and it is the kind of thing you only ever do
 * while chasing something else. Fail the build instead. */
#if !ESP_LINK_BRINGUP_TEST && (ESP_SPI_BRINGUP_TEST || ESP_IR_BRINGUP_TEST || \
                               ESP_CART_BRINGUP_TEST || ESP_SD_BRINGUP_TEST || \
                               ESP_SD_FS_BRINGUP_TEST || PW_PROBE_TEST ||      \
                               PW_PROBE_TEST_B || ESP_CART_FLASH_ID_TEST)
#error "These tests need ESP_LINK_BRINGUP_TEST=1: it is what calls esp_link_init() (power + uart1 + GPIO0 strap). Without it the ESP is never enabled and every step reports 'no response'."
#endif

#endif /* SETTINGS_ESP_LINK_H */

/*
 * board_rev.h - which physical board this firmware is being built for.
 *
 * Header-guarded and dependency-free ON PURPOSE: it is included both by
 * settings.h (for the big main.c translation unit) and by settings_esp_link.h,
 * which esp_link.c pulls in directly. Those are two separate translation units
 * and esp_link.c deliberately does NOT include settings.h, so a board flag that
 * lived only in settings.h would be 1 in main.c and 0 in esp_link.c with no
 * warning. Every board-dependent switch belongs here for that reason.
 *
 * BOARD_REV_6 is the master. Everything below it is DERIVED, and every derived
 * flag is #ifndef-wrapped so an explicit -DFLAG=x on the compiler line still
 * wins -- that is what keeps the bodged v5 prototype (ESP fitted by hand, no
 * cart port) buildable as -DENABLE_ESP=1 with BOARD_REV_6 left at 0.
 */

#ifndef BOARD_REV_H
#define BOARD_REV_H

/* ---------------------------------------------------------------- the board
 *
 * 0 = v5 and earlier: no ESP32 populated, IR emitter/receiver on board, no
 *     cart/accessory port, IOX P17 wired to the SD socket's card-detect.
 * 1 = v6: ESP32-MINI-1 populated, the IR parts REMOVED, and the cartridge slot
 *     fitted as a combined cart dumper + 3.3 V accessory port
 *     (docs/cart-dumping.md, docs/accessory-port.md).
 */
#ifndef BOARD_REV_6
#define BOARD_REV_6 1
#endif

/* ------------------------------------------------------- derived, rev 6 on */
#if BOARD_REV_6

/* The co-processor is fitted, so the link feature exists. */
#ifndef ENABLE_ESP
#define ENABLE_ESP 1
#endif

/* IOX P17 is the accessory port's SPI chip select on this board -- see the
 * warning on BOARD_HAS_ACCESSORY below for why this must NOT be guessed. */
#ifndef BOARD_HAS_ACCESSORY
#define BOARD_HAS_ACCESSORY 1
#endif

/* The IR emitter and receiver came OFF the board. IR becomes a cart-slot
 * accessory instead, driven from the ESP's own pins through the port's
 * buffered outputs (docs/cart-dumping.md N4). */
#ifndef BOARD_HAS_IR_LED
#define BOARD_HAS_IR_LED 0
#endif

/* The cart dumper exists. */
#ifndef ENABLE_CART_PORT
#define ENABLE_CART_PORT 1
#endif

/* The RTC's MFP pin powers the board up for alarms (see below). A v6 board
 * built before the MFP rework must override this with -DBOARD_HAS_RTC_WAKE=0. */
#ifndef BOARD_HAS_RTC_WAKE
#define BOARD_HAS_RTC_WAKE 1
#endif

/* The cart-slot power mux as v6 is designed (docs/cart-dumping.md 3.1.1): an
 * NMOS inverter between MODE_SELECT and the TPS2116's PR1 (PR1 pulled to VBAT,
 * MODE_SELECT pulled DOWN), with VIN1/VIN2 swapped so MODE_SELECT keeps its
 * meaning (low = 3.3 V accessory, high = 5 V cart). The one thing that flips is
 * the level that parks the rail OFF: MODE_SELECT HIGH without the inverter, LOW
 * with it.
 * Getting this wrong leaves 5 V on the slot whenever it is "off", so it is sent
 * to the ESP with every CART_POWER rather than guessed there.
 * 1 = v6 as designed. The reworked-v5 board that stood in for v6 never had the
 * inverter fitted; it is retired, and would need -DBOARD_CART_PR1_INVERTED=0. */
#ifndef BOARD_CART_PR1_INVERTED
#define BOARD_CART_PR1_INVERTED 1
#endif

/* Which ESP pin drives the cart's read strobe (nRD -> U4A -> cart pin 4). v6 as
 * designed swaps GPIO4 and GPIO5 (docs/usb-c-otg.md, "Pin swap"): nRD moves to
 * GPIO5, whose reset pull-UP is the strobe's idle level, and GPIO4, whose reset
 * pull-DOWN is "boost off", becomes the BQ25616J's OTG enable. Neither pin
 * fights its own reset pull any more.
 * Getting this wrong on a v6 board strobes the BOOST instead of the cart, so it
 * is sent to the ESP with every CART_POWER, like the PR1 flag above, and the
 * ESP drives neither pin until it arrives.
 * 1 = v6 as designed. 0 = nRD on GPIO4: the reworked-v5 test board, and every
 * board before the swap. Left at 0 while that board is the one on the bench. */
#ifndef BOARD_CART_NRD_GPIO5
#define BOARD_CART_NRD_GPIO5 1
#endif

#endif /* BOARD_REV_6 */

/* ---------------------------------------------------- defaults, every board
 * Reached when BOARD_REV_6 is 0, or when the block above skipped a flag
 * because the command line had already defined it.
 */

/* Master for the ESP32 co-processor. Also selects the IOX P16 meaning: on an
 * ESP board P16 is the ESP's boot-mode strap and the SD card is hardwired
 * enabled; on a legacy board P16 is SD_nEN (active-low SD enable). */
#ifndef ENABLE_ESP
#define ENABLE_ESP 0
#endif

/* 1 = this board has an accessory on IOX P17, so that pin is a real chip-select
 * OUTPUT (IOX_ACCESSORY_nCS). 0 = no accessory, and P17 must stay an INPUT.
 *
 * P17 was originally SD card detect and on every board before v6 it is still
 * wired to the socket's CD pin -- a mechanical switch to GND that is closed
 * whenever a card is seated. Configuring it as an output then drives the IOX
 * high into that short, sinking current continuously for no reason. It has also
 * turned up wired to the IMU's INT pin on at least one board, where driving it
 * fights the LSM6DSO's own output and knocks the IMU off I2C entirely (WHO_AM_I
 * fails -> g_step_ready never set -> no step count and no step flash in the top
 * bar, silently). Input is the safe default on every board built before v6. */
#ifndef BOARD_HAS_ACCESSORY
#define BOARD_HAS_ACCESSORY 0
#endif

/* 1 = the IR emitter/receiver are populated (v5 and earlier). The console-side
 * IR code -- pokewalker.h and the PW_PROBE_* paths -- needs this. */
#ifndef BOARD_HAS_IR_LED
#define BOARD_HAS_IR_LED 1
#endif

/* 1 = the cartridge slot and its shift-register bus are fitted, so the cart
 * dumper's link wrappers and UI are built. */
#ifndef ENABLE_CART_PORT
#define ENABLE_CART_PORT 0
#endif

/* 1 = the MCP7940N's MFP pin is wired into the 3V3-enable OR gate (through the
 * NMOS inverter) alongside PWR_HOLD and the power switch, so an RTC alarm can
 * power the board up from fully off. The alarm app then hands an armed alarm to
 * the RTC on switch-off and sleeps at the ~20 uA off floor instead of ~13 mA.
 * On a board WITHOUT the wire this must be 0: a switch-off would hand the alarm
 * to an RTC that cannot power anything up, and the alarm would never ring. */
#ifndef BOARD_HAS_RTC_WAKE
#define BOARD_HAS_RTC_WAKE 0
#endif

/* No cart slot, so no power mux to describe. */
#ifndef BOARD_CART_PR1_INVERTED
#define BOARD_CART_PR1_INVERTED 0
#endif

/* No cart slot either, so no read strobe to place. */
#ifndef BOARD_CART_NRD_GPIO5
#define BOARD_CART_NRD_GPIO5 0
#endif

/* ------------------------------------------------------------ sanity checks
 * Combinations that describe no board that exists. Caught here rather than as
 * a link error or, worse, a runtime failure on a pin that is not connected.
 */

/* The cart bus is driven ENTIRELY by the ESP32 (four shift registers on its
 * SPI3). There is no RP2350 path to the cartridge at all, so a cart port
 * without the co-processor cannot do anything. */
#if ENABLE_CART_PORT && !ENABLE_ESP
#error "ENABLE_CART_PORT needs ENABLE_ESP: the cart bus is driven by the ESP32 (docs/cart-dumping.md)"
#endif

/* MODE_SELECT welds the rail select to the data-bus mux, so the cart port and
 * the accessory port are two modes of ONE piece of hardware -- a board with the
 * cart bus fitted always has the accessory chip select on IOX P17 too. */
#if ENABLE_CART_PORT && !BOARD_HAS_ACCESSORY
#error "ENABLE_CART_PORT implies BOARD_HAS_ACCESSORY: the cart and accessory ports are the same connector (docs/cart-dumping.md 3)"
#endif

/* The IR parts were removed to free GPIO32/35 for CART_EN and cart pin 31. A
 * build claiming both is claiming two different uses of the same ESP pins. */
#if ENABLE_CART_PORT && BOARD_HAS_IR_LED
#error "The IR emitter was removed to give the cart port ESP GPIO32/35 - set BOARD_HAS_IR_LED=0 (docs/cart-dumping.md N4)"
#endif

#endif /* BOARD_REV_H */

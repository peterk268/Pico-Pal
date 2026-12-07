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
 * BOARD_REV_6 is the master, and BOARD_V6_MOCKUP picks which v6 under it.
 * Everything below them is DERIVED, and every derived flag is #ifndef-wrapped
 * so an explicit -DFLAG=x on the compiler line still wins.
 *
 *   v5 and earlier          BOARD_REV_6 0
 *   v6 mockup (bodged v5)   BOARD_REV_6 1, BOARD_V6_MOCKUP 1
 *   real v6                 BOARD_REV_6 1, BOARD_V6_MOCKUP 0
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

/* ------------------------------------------------- which v6 (rev 6 only)
 *
 * 1 = the MOCKUP: the bodged v5 standing in for v6 on the bench. It has the
 *     ESP, cart port and accessory port, but not every v6 rework.
 * 0 = the REAL v6 board, every rework fitted as designed.
 * This only picks the reworks marked "mockup:" below (PR1 inverter, OTG
 * boost, SD_nCS, RTC wake, GBA rail split, DPI sync order, USB keyboard's
 * 5 V), each mockup value
 * written next to its flag. A one-off -DFLAG=x still beats it. Ignored when
 * BOARD_REV_6 is 0.
 */
#ifndef BOARD_V6_MOCKUP
#define BOARD_V6_MOCKUP 0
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

/* The RTC's MFP pin powers the board up for alarms (see below).
 * mockup: 0 -- the bench board is without the MFP wire, so a switched-off
 * alarm handed to the RTC would never ring. */
#ifndef BOARD_HAS_RTC_WAKE
#if BOARD_V6_MOCKUP
#define BOARD_HAS_RTC_WAKE 0
#else
#define BOARD_HAS_RTC_WAKE 1
#endif
#endif

/* The cart-slot power mux as v6 is designed (docs/cart-dumping.md 3.1.1): an
 * NMOS inverter between MODE_SELECT and the TPS2116's PR1 (PR1 pulled to VBAT,
 * MODE_SELECT pulled DOWN), with VIN1/VIN2 swapped so MODE_SELECT keeps its
 * meaning (low = 3.3 V accessory, high = 5 V cart). The one thing that flips is
 * the level that parks the rail OFF: MODE_SELECT HIGH without the inverter, LOW
 * with it.
 * Getting this wrong leaves 5 V on the slot whenever it is "off", so it is sent
 * to the ESP with every CART_POWER rather than guessed there.
 * 1 = v6 as designed.
 * mockup: 0 -- the bench board never had the inverter fitted. */
#ifndef BOARD_CART_PR1_INVERTED
#if BOARD_V6_MOCKUP
#define BOARD_CART_PR1_INVERTED 0
#else
#define BOARD_CART_PR1_INVERTED 1
#endif
#endif

/* 1 = the BQ25616J's own OTG boost is wired up as the cart slot's 5 V source
 * (docs/usb-c-otg.md). ESP GPIO4 drives its OTG pin, so the cart's read strobe
 * (nRD -> U4A -> cart pin 4) moved to GPIO5 ("Pin swap"): each pin's reset pull
 * is now its signal's safe level -- GPIO4 pull-DOWN = boost off, GPIO5 pull-UP
 * = strobe idle. The ESP raises the boost before the slot goes to 5 V and drops
 * it after, inside CART_POWER (fw 1.60), so every cart operation is powered
 * from the battery.
 * 0 = no boost: nRD on GPIO4, and the slot's 5 V is whatever is on USB VBUS --
 * the console has to be plugged in to touch a cartridge at all. The reworked-v5
 * test board, and every board before the swap.
 * This ONE flag carries both facts because they are one wire: on a board
 * without the swap GPIO4 IS nRD, so "boost on" there would be a stuck read
 * strobe, and on a board with it "nRD high" on GPIO4 is the boost switched on.
 * Sent to the ESP with every CART_POWER, like the PR1 flag above, and the ESP
 * drives neither pin until it arrives.
 * 1 = v6 as designed.
 * mockup: 0 -- no pin swap, nRD is still on GPIO4. */
#ifndef BOARD_HAS_OTG
#if BOARD_V6_MOCKUP
#define BOARD_HAS_OTG 0
#else
#define BOARD_HAS_OTG 1
#endif
#endif

/* 1 = IOX P10 drives the SD card's nCS DIRECTLY (active-LOW, SD_nCS). v6 drops
 * the inverter that every earlier board has between P10 and the card, which is
 * why sd_spi_select() and the ESP SD lease write a 1 to select.
 * Callers do NOT change: IOX_SD_CS stays a logical "1 = selected" everywhere,
 * and gpio.h flips the bit only where Port1 is packed for the IOX and unpacked
 * from it. Getting this wrong leaves the card selected while it is idle and
 * deselected while it is being talked to: no SD at all (sd_boot_gate), and a
 * card driving MISO under every LCD/ESP transfer on the shared spi0.
 * 1 = v6 as designed.
 * mockup: 0 -- the bench board still has the inverter. */
#ifndef BOARD_SD_nCS
#if BOARD_V6_MOCKUP
#define BOARD_SD_nCS 0
#else
#define BOARD_SD_nCS 1
#endif
#endif

/* 1 = the GBA rail split (docs/cart-dumping.md 7.6): RAIL_SELECT on ESP GPIO13
 * picks the slot's rail through the PR1 inverter and MODE_SELECT only steers the
 * data mux, so the slot can sit at 3.3 V with the shift registers on it -- the
 * GBA bus. Comes with ADD_OE (GPIO15) on the address drivers, CART_EN moved to
 * GPIO12, nCS_SRAM2 (GPIO32, via U4D) on cart pin 30 -- also the accessory
 * enable, active low -- DATA_OE (GPIO27) on U6 in place of a gate, cart pin 22
 * freed as ACC_GPIO (GPIO22, shared with LATCH_OUT), the AD0-AD15 read chain
 * into U5, and the ESP's fat-pipe CS moved from GPIO27 to GPIO38.
 * With it, nothing puts 5 V on the slot until the probe ladder in
 * esp_link_cart_identify() has looked at 3.3 V first (docs/accessory-port.md
 * 3.3.1). Sent to the ESP with every CART_POWER, AND compiled into the ESP image:
 * the ESP build reads it from this file, and the build fails if the embedded
 * image still disagrees.
 * 1 = v6 as designed.
 * mockup: 0 -- the bench board has none of it. */
#ifndef BOARD_CART_RAIL_SPLIT
#if BOARD_V6_MOCKUP
#define BOARD_CART_RAIL_SPLIT 0
#else
#define BOARD_CART_RAIL_SPLIT 1
#endif
#endif

/* 1 = the DPI sync pins are routed in the order VSYNC, HSYNC, PCLK, DEN on
 * GPIO41-44 instead of HSYNC, VSYNC, DEN, PCLK. Drives pico-extras'
 * PICO_SCANVIDEO_ALT_SYNC_PIN_ORDER (below) and the GPIO_DPI_* numbers in
 * gpio.h. Getting this wrong puts VSYNC on HSYNC and the pixel clock on DEN:
 * a blank or rolling panel, nothing worse.
 * 1 = v6 as designed.
 * mockup: 0 -- the bench board is a v5, routed in the old order. */
#ifndef BOARD_DPI_ALT_SYNC_ORDER
#if BOARD_V6_MOCKUP
#define BOARD_DPI_ALT_SYNC_ORDER 0
#else
#define BOARD_DPI_ALT_SYNC_ORDER 1
#endif
#endif

/* Bluetooth keyboards in Notes (docs/notes-app.md §9): the ESP's Classic HID
 * host (fw 1.63), nothing on the board beyond the ESP itself, so both v6
 * variants have it. */
#ifndef ENABLE_BT_KEYBOARD
#define ENABLE_BT_KEYBOARD 1
#endif

/* USB keyboards in Notes: the RP2350's USB port turns HOST for the session
 * (TinyUSB, ext_keyboard.h). The keyboard needs 5 V on VBUS, which on v6 is
 * the BQ25616J's OTG boost raised by the ESP (docs/usb-c-otg.md, the USB_5V
 * command) -- not written yet.
 * 1 = 5 V is on VBUS some other way.
 * mockup: 1 -- the bench board has 5 V injected on VBUS by hand, standing in
 * for the boost.
 * real v6: 0 until USB_5V exists; without it the keyboard stays unpowered. */
#ifndef ENABLE_USB_KEYBOARD
#if BOARD_V6_MOCKUP
#define ENABLE_USB_KEYBOARD 1
#else
#define ENABLE_USB_KEYBOARD 0
#endif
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

/* No co-processor to drive a boost, and no read strobe to place. */
#ifndef BOARD_HAS_OTG
#define BOARD_HAS_OTG 0
#endif

/* The inverter is on the board: IOX P10 high = card selected. */
#ifndef BOARD_SD_nCS
#define BOARD_SD_nCS 0
#endif

/* No rail split: MODE_SELECT is the rail and the mux at once. */
#ifndef BOARD_CART_RAIL_SPLIT
#define BOARD_CART_RAIL_SPLIT 0
#endif

/* HSYNC, VSYNC, DEN, PCLK on GPIO41-44, as every board before v6. */
#ifndef BOARD_DPI_ALT_SYNC_ORDER
#define BOARD_DPI_ALT_SYNC_ORDER 0
#endif

/* No ESP, no Bluetooth keyboard; no 5 V source for a USB one. */
#ifndef ENABLE_BT_KEYBOARD
#define ENABLE_BT_KEYBOARD 0
#endif
#ifndef ENABLE_USB_KEYBOARD
#define ENABLE_USB_KEYBOARD 0
#endif

/* 1 = the accelerometer fitted is the +/-16 g LSM6DSO (or LSM6DSOX).
 * 0 = the +/-32 g LSM6DSO32, which every board so far carries.
 * Both answer WHO_AM_I 0x6C and share one register map, but each FS_XL code
 * is TWICE the range on the DSO32. With the wrong part every reading in g
 * comes out at half or double size: MBC7 tilt and the G-meter. Pocket, tilt
 * D-pad, camera and twist only use ratios or the gyro, so they work either way.
 * imu.h also measures gravity to pick the part (IMU_PART_AUTODETECT, on): once
 * per power-on, ~40 ms at the first MBC7 launch or G-meter open, never at boot.
 * This flag is what everything runs on until then, and the answer whenever the
 * device was moving too much to tell (or with IMU_PART_AUTODETECT 0). */
#ifndef BOARD_IMU_16G
#define BOARD_IMU_16G 0
#endif

/* pico-extras' scanvideo.c is its own translation unit and never includes this
 * file directly; it sees this through pico/config.h, which CMakeLists.txt makes
 * include board_rev.h (PICO_CONFIG_HEADER_FILES). That is what keeps the PIO
 * program and gpio.h agreeing on the pin order. */
#ifndef PICO_SCANVIDEO_ALT_SYNC_PIN_ORDER
#define PICO_SCANVIDEO_ALT_SYNC_PIN_ORDER BOARD_DPI_ALT_SYNC_ORDER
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

/* OTG is GPIO4 on the ESP, and only the ESP's CART_POWER ever raises it. */
#if BOARD_HAS_OTG && !ENABLE_ESP
#error "BOARD_HAS_OTG needs ENABLE_ESP: the boost's OTG pin is ESP GPIO4 (docs/usb-c-otg.md)"
#endif

/* The rail split is part of the cart port, and its RAIL_SELECT reaches PR1
 * through the inverter: without it, RAIL_SELECT's OFF level is the 5 V one. */
#if BOARD_CART_RAIL_SPLIT && !ENABLE_CART_PORT
#error "BOARD_CART_RAIL_SPLIT needs ENABLE_CART_PORT (docs/cart-dumping.md 7.6)"
#endif
#if BOARD_CART_RAIL_SPLIT && !BOARD_CART_PR1_INVERTED
#error "BOARD_CART_RAIL_SPLIT needs BOARD_CART_PR1_INVERTED: RAIL_SELECT drives PR1 through the inverter (docs/cart-dumping.md 7.6)"
#endif

/* The Bluetooth keyboard IS the ESP's HID host. */
#if ENABLE_BT_KEYBOARD && !ENABLE_ESP
#error "ENABLE_BT_KEYBOARD needs ENABLE_ESP: the keyboard's HID host runs on the ESP32"
#endif

/* A -DPICO_SCANVIDEO_ALT_SYNC_PIN_ORDER=x on its own would move the PIO
 * program's pins without moving gpio.h's. */
#if PICO_SCANVIDEO_ALT_SYNC_PIN_ORDER != BOARD_DPI_ALT_SYNC_ORDER
#error "PICO_SCANVIDEO_ALT_SYNC_PIN_ORDER must match BOARD_DPI_ALT_SYNC_ORDER - set the BOARD_ flag instead"
#endif

#endif /* BOARD_REV_H */

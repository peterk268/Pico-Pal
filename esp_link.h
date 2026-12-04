/*
 * esp_link.h - RP2350 side of the ESP32 co-processor link.
 *
 * Step 1 scope:
 *   - bring up the uart1 link to the ESP32 (GPIO8 TX / GPIO9 RX -> ESP UART0)
 *   - runtime ping / info
 *   - software-triggered ROM download entry (no GPIO0 strap pin wired)
 *   - reflash the ESP32 over UART via esp-serial-flasher
 *
 * SPI high-speed path and SD-bus handoff are intentionally out of scope here.
 */

#ifndef ESP_LINK_H
#define ESP_LINK_H

#include <stdint.h>
#include <stdbool.h>
#include "hardware/uart.h"
#include "esp_loader.h"
#include "esp_link_proto.h"
/* ENABLE_CART_PORT / ENABLE_ESP (via board_rev.h) and the ESP_CART_* bring-up
 * switches. Pulled in HERE rather than relying on the includer: esp_link.c
 * includes this header BEFORE settings_esp_link.h, so without it the guards
 * below would test undefined macros -- which is not an error in C, just a
 * silently missing declaration. This header is included from both the main.c
 * translation unit and esp_link.c and the cart section must be present or
 * absent identically in the two. */
#include "settings_esp_link.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Hardware wiring (mirrors gpio.h; kept here so esp_link.c need not
 *      include the non-header-guarded gpio.h translation unit) ---- */
#define ESP_LINK_UART          uart1
#define ESP_LINK_UART_TX_PIN   8     /* RP2350 GPIO8  -> ESP UART0 RX (GPIO3) */
#define ESP_LINK_UART_RX_PIN   9     /* RP2350 GPIO9  <- ESP UART0 TX (GPIO1) */
#define ESP_LINK_BAUD          ESP_LINK_BAUD_HINT /* shared, see esp_link_proto.h */

/* IO-expander pins, value-identical to gpio.h IOX_ESP_EN / IOX_ESP_nCS. */
#define ESP_LINK_IOX_ESP_EN    (14 + 48)  /* 62 - active-high ESP enable/reset */
#define ESP_LINK_IOX_ESP_nCS   (12 + 48)  /* 60 - ESP SPI CS (unused in step 1) */

/* Shared SPI0 pins + the SD card's chip select, mirrored from gpio.h for the
 * bus lease (see esp_link_sd_take). NOTE the polarity: gpio_write() on
 * IOX_SD_CS is a LOGICAL select, 1 = selected, on every board -- the same 1
 * the SD driver's sd_spi_select() writes. Before v6 the board inverts the pin
 * to the card's nCS; on v6 the pin IS the card's nCS and gpio.h inverts it
 * instead (BOARD_SD_nCS, board_rev.h). Getting this backwards makes every
 * command the ESP sends time out, so it is spelled out here. */
#define ESP_LINK_SPI0_SCK_PIN  2
#define ESP_LINK_SPI0_MOSI_PIN 3
#define ESP_LINK_SPI0_MISO_PIN 4
#define ESP_LINK_IOX_SD_CS     (10 + 48)  /* 58 - SD card select, 1 = selected */

typedef struct {
    uint8_t proto_ver;
    uint8_t running_part;   /* ESP_LINK_PART_FACTORY / ESP_LINK_PART_OTA0 */
    uint8_t fw_major;
    uint8_t fw_minor;
    uint8_t ota_pending;
    uint8_t reset_reason;   /* esp_reset_reason() of the ESP's current boot */
    uint8_t mac[6];
} esp_link_info_t;

/* Decodes esp_link_info_t.reset_reason. The ESP's console is disabled (UART0
 * carries this protocol), so this is the only way a panic, brownout or watchdog
 * on that chip is ever visible from here. */
const char *esp_link_reset_reason_name(uint8_t r);

/* Power the ESP32 (IOX_ESP_EN high), bring up uart1, wait for ESP boot.
 * Safe to call once after init_i2c()/config_iox_ports(). */
void esp_link_init(void);

/* Runtime link checks against the resident comms-stub / app. */
bool esp_link_ping(void);

/* After raising IOX_ESP_EN: PING until the ESP answers or `budget_ms` runs out.
 * True = the link is up. Says nothing about Bluetooth, which (fw 1.43+) is
 * still coming up on the ESP when this returns. */
bool esp_link_wait_ready(uint32_t budget_ms);
bool esp_link_get_info(esp_link_info_t *out);

/* Ask the running ESP firmware to reboot into ROM UART download mode by
 * setting RTC_CNTL_FORCE_DOWNLOAD_BOOT (no GPIO0 strap needed).
 * Returns true if the stub ACK'd before resetting. */
bool esp_link_request_download(void);

/* Full reflash: connect (triggers download entry) -> erase -> write ->
 * MD5 verify -> reset to run. `offset` must match the ESP partition table.
 * The image is a zlib stream (z, z_len) the ESP ROM inflates as it writes;
 * raw_len / raw_md5 describe the uncompressed image (tools/embed_esp_images.py).
 * Returns ESP_LOADER_SUCCESS on success. */
esp_loader_error_t esp_link_flash_image(const uint8_t *z, uint32_t z_len, uint32_t raw_len,
                                        const uint8_t raw_md5[16], uint32_t offset);

/* Guarded end-to-end bring-up test (see ESP_LINK_BRINGUP_TEST in settings.h). */
void esp_link_bringup_test(void);

/* Debug: query the ESP's high-speed SPI slave counters over the UART link and
 * print them. Used to diagnose the SPI echo path since the ESP console is off. */
void esp_link_dump_spi_stats(void);

/* Phase A: ask the ESP to pulse its GPIO0 event line (the ESP->RP2350 doorbell,
 * wired to IOX P16). The ESP toggles the pin then ACKs. The RP2350 detects the
 * edge via the IOX nINT + an IOX read (see esp_event_poll() in gpio.h). Returns
 * true if the ESP ACK'd the request. */
bool esp_link_test_event(void);

/* Phase 0: query the ESP's free internal heap + BT state and print them. This is
 * the RAM feasibility gate — how much heap survives the A2DP source running
 * alongside the SPI slave. Returns the BT state (0=off..5=streaming, 0xFF if the
 * query failed) so the caller can watch the connection progress. */
uint8_t esp_link_dump_heap(void);

/* ---- Phase 1: Bluetooth control over the UART link ----
 * All are simple request/response round-trips. Connect/disconnect are
 * fire-and-forget: the ACK means the ESP accepted the command; the real result
 * is observed by polling esp_link_bt_get_status() (state -> CONNECTED/STREAMING
 * or back to READY). States are ESP_LINK_BT_* (esp_link_proto.h). */
bool    esp_link_bt_inquiry(bool start);                       /* start/stop scan */
uint8_t esp_link_bt_found_count(void);                         /* sinks found     */
bool    esp_link_bt_get_found(uint8_t idx, esp_link_bt_dev_t *out);
bool    esp_link_bt_connect(const uint8_t mac[6]);
bool    esp_link_bt_disconnect(void);
bool    esp_link_bt_forget(const uint8_t mac[6]);
bool    esp_link_bt_get_status(esp_link_bt_status_t *out);
/* Same, with the reply timeout spelled out. This is the ONLY BT command that is
 * safe to aim at an ESP which may not be up yet: it is answered straight from
 * the link task with no Bluedroid call behind it, so a short timeout means "not
 * answering", never "busy starting a connect". Used as the wake path's probe --
 * see the BOOTING phase in audio.h. */
bool    esp_link_bt_get_status_ex(esp_link_bt_status_t *out, uint32_t timeout_ms);

/* ---- Bluetooth keyboard (ESP fw 1.63+) ----
 * Scan with esp_link_bt_inquiry_kind(start, ESP_LINK_BT_SCAN_KEYBOARD) and read
 * the list with the found-list calls above. Connect is fire-and-forget like the
 * audio one; esp_link_bt_kb_poll() then reports the state, a passkey to show,
 * and drains up to ESP_LINK_KB_POLL_MAX queued 8-byte boot reports into
 * `reports` (ESP_LINK_KB_POLL_MAX * ESP_LINK_KB_REPORT_LEN bytes). */
bool    esp_link_bt_inquiry_kind(bool start, uint8_t kind);
bool    esp_link_bt_kb_connect(const uint8_t mac[6]);
bool    esp_link_bt_kb_disconnect(void);
bool    esp_link_bt_kb_poll(esp_link_bt_kb_poll_t *hdr, uint8_t *reports);

/* Bound every round trip until esp_link_cap_end() to ONE shared deadline,
 * `budget_us` from now: a reply still outstanding at it is abandoned, and a
 * call made after it has passed fails without being sent. For a caller that
 * blocks on the link from inside a hard real-time window -- the BT service in
 * the Music pump (mp3.h), which must be back before the next I2S DMA
 * hand-off. A call the cap ended
 * logs "cut short"; to the caller it is an ordinary no-reply. Not nestable. */
void    esp_link_cap_begin_us(uint32_t budget_us);
void    esp_link_cap_end(void);

/* ---- IR: transmit-only SIR path over the ESP's IR LED (GPIO32) ----
 * docs/ir-and-pokewalker.md §7 Phase 0. Transmit only: the board's TSOP77438
 * is a 38 kHz demodulator and cannot decode SIR, so there is no RX half yet.
 *
 * esp_link_ir_enable() must be called before any transmit. `invert` flips the
 * SIR line polarity at the ESP's GPIO matrix — a RUNTIME knob because the LED
 * lights on a HIGH pin, so guessing wrong is the difference between a working
 * link and the emitter sitting on at 35 mA. `baud` 0 means 115200 (the
 * Pokéwalker's rate). Between transmits the ESP parks the pad low, so an
 * enabled-but-idle IR path draws nothing.
 *
 * esp_link_ir_tx() blocks on the ESP until the last pulse has left the pin, so
 * a true return means the bytes are actually in the air — which matters for the
 * Phase 1 probe, where the only other feedback is the walker's own screen.
 * `len` is capped at ESP_LINK_MAX_PAYLOAD (128), enough for one 112-byte
 * Pokéwalker packet in a single frame.
 *
 * IR state lives on the ESP, so it does NOT survive an ESP power cycle — and
 * the ESP is powered down on sleep and in extreme battery save
 * (ESP_SLEEP_POWER_DOWN / ESP_BT_OFF_IN_POWERSAVE). Anything holding an IR
 * session open across those must re-enable afterwards, the same way BT
 * reconnects in bt_link_resume(). */
bool esp_link_ir_enable(bool on, bool invert, uint32_t baud);
bool esp_link_ir_tx(const uint8_t *data, uint8_t len);
bool esp_link_ir_get_stats(esp_link_ir_stats_t *out);

/* Print the IR counters + live config (the ESP has no console of its own). */
void esp_link_dump_ir_stats(void);

/* Guarded bring-up test (ESP_IR_BRINGUP_TEST): enable the SIR encoder, emit a
 * known byte pattern, and read the counters back. Proves the command path and
 * that the encoder accepted the config; it CANNOT prove light left the LED —
 * that is what Phase 1 Test A against the real walker is for. */
void esp_link_ir_bringup_test(void);

/* Blast `fill` bytes as SIR for `ms` so the emitter can be seen with a phone
 * camera. `fill` picks the pulse density: 0x00 is ~17% duty (brightest), 0xFF
 * is ~1.9% (nearly dark) — inverting swaps each for its complement, which is
 * what makes a camera able to settle the line polarity. Blocking, feeds the
 * watchdog, and leaves IR disabled on return. Bench tool, not for production. */
void esp_link_ir_beacon(uint32_t ms, bool invert, uint8_t fill);

/* ---- SD bus lease (docs/esp-sd-handover.md) --------------------------------
 * Hand the shared spi0 bus to the ESP as MASTER so it can reach the SD card
 * directly -- the groundwork for cart dumping, and later a WiFi file drop.
 *
 * CALLER CONTRACT for esp_link_sd_take(): the SD card must already be FLUSHED
 * and f_unmount()ed, and nothing may touch spi0 (no LCD writes, no SD, no game
 * or music) until esp_link_sd_give() returns. Exactly one FatFs owner at a
 * time. The panel keeps showing whatever is in its GRAM, so a static session
 * screen survives with no bus traffic at all.
 *
 * take() Hi-Zs the RP2350's SPI pads, asserts the card's chip select and holds
 * it for the whole session, then tells the ESP to go. give() reverses that. On
 * ANY failure -- including the ESP never answering -- give() still performs the
 * full reclaim, because the alternative is a board with no SD card until it is
 * power-cycled. Both return true on a clean round trip.
 *
 * `clock_hz` of 0 uses the ESP's default session clock. */
bool esp_link_sd_take(uint32_t clock_hz);   /* PROBE mode (handover proof)     */

/* Same lease, with a mode: ESP_LINK_SD_MODE_PROBE reads sector 0 and stops,
 * ESP_LINK_SD_MODE_MOUNT additionally mounts FatFs on the ESP and -- if the AP
 * is already up -- starts the web file manager on it. Returns false if the ESP
 * refused, having already put our pads and the card's chip select back. */
bool esp_link_sd_take_mode(uint8_t mode, uint32_t clock_hz);
bool esp_link_sd_give(void);

/* Read the ESP's view of the lease (state, card type, stage flags, the sector-0
 * fingerprint). Valid after a take, and after a give until the next take. */
bool esp_link_sd_get_status(esp_link_sd_status_t *out);

/* Phase-1 proof: inside a MOUNT-mode lease, have the ESP write a file of `kib`
 * KiB, read it back and report timings plus its CRC32, which this side then
 * verifies from its own FatFs after the lease. Blocking for the whole write --
 * widen the watchdog around it. */
bool esp_link_sd_selftest(uint32_t kib, uint32_t chunk_kib,
                          esp_link_sd_selftest_t *out);

/* ---- WiFi file transfer (docs/wifi-file-transfer.md) ----------------------
 * The handheld hosts its own network rather than joining one -- there is no
 * keyboard to type a WiFi password on, and the phone that joins the AP has one.
 *
 * Order for a session: wifi_start -> draw the static session screen -> unmount
 * -> esp_link_sd_take_mode(MOUNT) -> poll status while the user transfers ->
 * esp_link_sd_give() -> remount -> wifi_stop.
 *
 * wifi_start stops Bluetooth on the ESP (the two stacks cannot share its RAM)
 * and wifi_stop starts it again, so both calls take seconds, not milliseconds. */
bool esp_link_xfer_wifi_start(const char *ssid, const char *pass, uint8_t channel);
bool esp_link_xfer_wifi_stop(void);
bool esp_link_xfer_get_status(esp_link_xfer_status_t *out);

/* Print that status, decoded. The ESP has no console of its own. */
void esp_link_dump_sd_status(void);

#if ENABLE_CART_PORT
/* ---- Cartridge dumper (docs/cart-dumping.md) -------------------------------
 * A real DMG/CGB cartridge on the v6 slot, driven by the ESP through four
 * shift registers on its SPI3. The RP2350 never sees ROM data: the ESP writes
 * the dump to the SD card itself over the lease above. These wrappers only
 * orchestrate and report.
 *
 * SESSION ORDER, and it is not optional:
 *
 *   flush + f_unmount  ->  esp_link_sd_take_mode(MOUNT)  ->  cart_power(CART)
 *   ->  cart_probe  ->  cart_dump_start  ->  poll cart_status  ->
 *   cart_power(OFF)  ->  esp_link_sd_give()  ->  remount
 *
 * THE RULE THAT DESTROYS SAVES: cartridge SRAM must be disabled before the rail
 * drops, on EVERY path including aborts and errors (cart-dumping.md 5.2). The
 * ESP does that inside cart_power(OFF), which is why OFF is the only correct
 * way to end a session -- never just walk away from a powered cart, and never
 * rely on the board losing power to end one.
 *
 * Every call returns false only for a LINK failure (no answer, short frame).
 * A cart-layer failure comes back as true with a negative code in *err or in
 * status.last_err -- ESP_LINK_CART_ERR_* in esp_link_proto.h. The two are
 * different problems and the UI must not conflate them: one is a dead ESP, the
 * other is "no cartridge in the slot". */

/* Rail + data-bus mux. ONE pin drives both on this hardware, so the three
 * ESP_LINK_CART_PWR_* modes are the only reachable states -- there is no cart
 * at 3.3 V and no powered-but-isolated (cart-dumping.md 3).
 *
 * `clock_hz`/`settle_us`/`access_us` are 0 for the ESP's defaults. They are
 * runtime knobs on purpose: they are paid once per BYTE and finding how low a
 * given cartridge tolerates them is a bench exercise (cart-dumping.md 4.5), not
 * a lockstep firmware bump on both chips. */
bool esp_link_cart_power(uint8_t mode, uint32_t clock_hz,
                         uint8_t settle_us, uint8_t access_us, int32_t *err);
/* Same, with ESP_LINK_CART_PWRF_* flags (fw 1.57+; an older ESP ignores them).
 *
 * On a rail-split board (board_rev.h BOARD_CART_RAIL_SPLIT, the real v6) a
 * request for CART mode first runs esp_link_cart_identify() and only sends the
 * CART_POWER if the slot came back SLOT_GB_CLEARED. Otherwise it returns true
 * with *err = ESP_LINK_CART_ERR_NOT_GB and the slot never sees 5 V;
 * esp_link_cart_slot_last() says what was there. */
bool esp_link_cart_power_ex(uint8_t mode, uint8_t flags, uint32_t clock_hz,
                            uint8_t settle_us, uint8_t access_us, int32_t *err);

#if BOARD_CART_RAIL_SPLIT
/* What the probe ladder found (docs/accessory-port.md 3.3.1). */
enum {
    ESP_LINK_SLOT_UNKNOWN = 0,  /* a step was refused: could not look        */
    ESP_LINK_SLOT_GB_CLEARED,   /* nothing answered at 3.3 V: 5 V may go on  */
    ESP_LINK_SLOT_GBA,          /* a GBA header read at 3.3 V                */
    ESP_LINK_SLOT_GBA_HINT,     /* strap code 10, no header: never 5 V       */
    ESP_LINK_SLOT_CAMERA,       /* ACKed the accessory ID probe              */
    ESP_LINK_SLOT_IR,           /* strap code 01                             */
    ESP_LINK_SLOT_BATTERY,      /* strap code 00                             */
};

typedef struct {
    uint8_t kind;               /* ESP_LINK_SLOT_*                           */
    uint8_t straps;             /* bit1 = ACC_ID1 (pin 2), bit0 = ACC_ID0 (pin 31) */
    esp_link_cart_gba_info_t gba;  /* step 1's read; hdr_ok iff kind == GBA  */
} esp_link_cart_slot_t;

/* Run the ladder: straps with the rail off, GBA header at 3.3 V, accessory ID
 * at 3.3 V (only with ACC_CAMERA_I2C_ADDR defined). Leaves the slot OFF. False
 * only if the LINK failed. Does not itself apply 5 V: that is the CART_POWER
 * the result clears. Called by esp_link_cart_power_ex(); callable alone to ask
 * what is in the slot. */
bool esp_link_cart_identify(esp_link_cart_slot_t *out);

/* The most recent ladder's result (all-zero = SLOT_UNKNOWN before the first). */
const esp_link_cart_slot_t *esp_link_cart_slot_last(void);

/* Read the GBA header. Needs ESP_LINK_CART_PWR_GBA. hdr_ok IS the detect. */
bool esp_link_cart_gba_probe(esp_link_cart_gba_info_t *out);
void esp_link_dump_cart_gba_info(const esp_link_cart_gba_info_t *g);
#endif

/* Loopback the shift-register path with NO CARTRIDGE INSERTED. Run it in
 * ACCESSORY mode: the mux then points the connector's data pins at the RP2350
 * side, so the data-out register's drivers never reach the cart edge. A pass
 * proves SPI, the shared clock, both latch strobes and both data registers --
 * ladder step B, and the only test that needs neither a cart nor a good bus
 * (cart-dumping.md 9.2). */
bool esp_link_cart_selftest(esp_link_cart_selftest_t *out);

/* Read the header. `logo_ok` IS the cart-detect -- this connector has no detect
 * pin, so presence is "the 48 bytes at 0x0104 are the Nintendo logo", which in
 * passing also proves the address bus, nRD, the mux B path and the 5 V
 * translation (ladder step C). Needs CART power mode. */
bool esp_link_cart_probe(esp_link_cart_info_t *out);

/* Start the dump or the restore, then poll status. `what` is a bitmask of
 * ESP_LINK_CART_WHAT_ROM / _SAV, so "both" is one job and one progress bar.
 *
 * `unix_time` feeds the timestamp in an MBC3 RTC block: the ESP has no clock
 * and no network in this mode, and the RP2350 owns the MCP7940N, so the time
 * has to come down with the request. 0 writes zero, which emulators read as
 * "no elapsed-time correction".
 *
 * `name` is the destination base name -- no directory, no extension. NULL or ""
 * lets the ESP derive one from the header title, which is the fallback for a
 * cartridge nothing recognises. The CONSOLE owns this choice because the
 * console derives a ROM's save folder from the ROM's filename, so the side that
 * knows that rule must be the side that picks the name (esp_link_proto.h).
 *
 * RESTORE WRITES TO THE CARTRIDGE. It is the one call here that can lose a real
 * save, so confirm it against the probed title before sending it. */
bool esp_link_cart_dump_start(uint8_t what, uint32_t unix_time,
                              const char *name, int32_t *err);
bool esp_link_cart_restore(uint8_t what, uint32_t unix_time,
                           const char *name, int32_t *err);
bool esp_link_cart_abort(int32_t *err);

/* Write a ROM from the SD card ONTO the cartridge's flash (repro carts only).
 * `name` is the SOURCE ROM's base name in /GBC — no directory, no extension;
 * both .gb and .gbc are tried. Async like the dump: returns once the ESP has
 * accepted the job, then poll esp_link_cart_get_status().
 *
 * THIS IS THE MOST DESTRUCTIVE CALL IN THIS HEADER. It erases the cartridge
 * before it writes, so the game that was on it is gone from the moment the
 * first sector goes — and on a repro that is the only copy that ever existed.
 * Back the cartridge up first.
 *
 * Progress is in the stage flags: F_ERASED, then F_ROM_DONE (programmed), then
 * F_VERIFIED (re-read and CRC32-matched against the source). ERASED without
 * ROM_DONE is the state that means the cartridge is currently blank. */
bool esp_link_cart_flash_rom(const char *name, int32_t *err);

/* Poll ~4x/second while a job runs. Short timeout: the dump is on its own ESP
 * task precisely so this stays answerable throughout. */
bool esp_link_cart_get_status(esp_link_cart_status_t *out);

/* The debug window (cart-dumping.md 8.3). On a chip with no console these are
 * the only way to interrogate an MBC by hand, and they are how every "why is
 * bank 0x20 wrong" question gets answered. `len` is capped at
 * ESP_LINK_CART_PEEK_MAX; `flags` takes ESP_LINK_CART_ACC_SRAM to reach cart
 * SRAM at 0xA000 rather than ROM.
 *
 * POKE IS THE SHARPEST EDGE IN THE SET: a write into 0x0000-0x1FFF enables
 * cartridge SRAM, and a rail that drops while SRAM is enabled is how real save
 * files die. Follow one with cart_power(OFF), never with a power cut. */
bool esp_link_cart_peek(uint16_t addr, uint8_t len, uint8_t flags, uint8_t *out);
bool esp_link_cart_poke(uint16_t addr, const uint8_t *data, uint8_t len,
                        uint8_t flags, int32_t *err);

/* Print a decoded probe / status line. Same reason as esp_link_dump_sd_status:
 * during bring-up this side's serial console is the only console there is. */
void esp_link_dump_cart_info(const esp_link_cart_info_t *info);
void esp_link_dump_cart_status(void);

#if ESP_CART_BRINGUP_TEST
/* Ladder steps A/B/C from the serial console (cart-dumping.md 9.2), called from
 * main() once the link is up. A walks the rail so it can be metered, B
 * loopbacks the shift registers with an EMPTY SLOT, and C (behind
 * ESP_CART_PROBE_TEST) probes a real cartridge. Blocking, feeds the watchdog,
 * and always powers the slot back down on the way out -- including on every
 * failure path, because that is what disables cartridge SRAM first. */
void esp_link_cart_bringup_test(void);
#endif

#if ESP_ACC_PORT_TEST
/* Accessory-port pin check (docs/accessory-port.md), for a multimeter on an
 * EMPTY slot. Interactive over the serial console: runs only if p arrives
 * within ESP_ACC_PORT_START_WAIT_MS, then each step names the GB cart pins to
 * meter and waits for p (q quits). D1/PHI/AUD are printed live, the I2C
 * bus is scanned, the SPI lines are held at known averages and then looped
 * back (jumper D6 -> D7). Feeds the watchdog, and always powers the slot back
 * down. */
void esp_link_acc_port_test(void);
#endif

#if ESP_ACC_OLED_TEST
/* Accessory I2C demo: a 0.96" SSD1306 OLED on D2/SCL (pin 24) + D3/SDA
 * (pin 25), powered from VDD (pin 1) in ACCESSORY mode. Same p-to-start gate
 * as the port test; animates a test card until p, shows all-pixels-on until
 * p again, then powers the slot down. */
void esp_link_acc_oled_test(void);
#endif

#if ESP_CART_FLASH_ID_TEST
/* Flashing step 1 (docs/cart-flashing.md §4): ask the cartridge's flash chip
 * what it is, using the JEDEC software-ID and CFI query sequences.
 *
 * READ-ONLY with respect to the flash array -- 0x90 / 0x98 / 0xF0 only, never
 * an erase or a program opcode. It is the gate the rest of cart-flashing.md
 * sits behind: without an ID the erase granularity, the command set and the
 * 5 V-programming question are all guesses.
 *
 * It DOES write to the ROM window, which is how you talk to the MBC, so it
 * leaves cartridge SRAM enabled partway through and powers the slot down on
 * every exit path to disable it again. Blocking, feeds the watchdog, needs a
 * cart in the slot and puts 5 V on the connector. */
void esp_link_cart_flash_id_test(void);
#endif

#if ESP_CART_FLASH_WRITE_TEST
/* Flashing step 1b (docs/cart-flashing.md §4): prove a PROGRAM cycle actually
 * changes the array, not just that the chip answers autoselect.
 *
 * Programs four bytes into already-blank flash the game does not use. NO ERASE
 * — a NOR program only clears bits, so 0xFF space takes a write directly — and
 * it blank-checks the target first and refuses if it is not 0xFF.
 *
 * MUST run after esp_link_cart_flash_id_test(), which is what establishes this
 * cartridge's unlock addressing; it refuses to run otherwise. Leaves four bytes
 * programmed in an unused sector, recoverable only by a sector erase. */
void esp_link_cart_flash_write_test(void);
#endif

#if ESP_CART_FLASH_ERASE_TEST
/* Flashing step 1c (docs/cart-flashing.md §4): prove a SECTOR ERASE takes.
 *
 * Erases the one 64 KB sector step 1b programmed, so a pass also puts those
 * bytes back to 0xFF and leaves the cartridge byte-identical to how it started.
 * Blank-checks all four banks of the sector first and refuses otherwise —
 * erase granularity is 64 KB, so the blast radius is wider than the write's.
 *
 * Polls for completion rather than delaying (~900 ms typical), feeding the
 * watchdog throughout: one erase is comparable to the whole 8 s window. */
void esp_link_cart_flash_erase_test(void);
#endif

#if ESP_CART_FLASH_PROTECT_SCAN
/* Flashing step 1d (docs/cart-flashing.md §4): map which sectors are write
 * protected, using the JEDEC autoselect sector-protect-verify bit.
 *
 * READ-ONLY — no erase, no program, nothing in the array changes. Diagnoses an
 * ERR_ERASE that hits some sectors and not others; in particular whether the
 * boot block is locked by WP#, which would make bank 0 unrewritable. */
void esp_link_cart_flash_protect_scan(void);
#endif

#if ESP_CART_FLASH_ERASE_DIAG
/* Flashing step 1e: bisect a sector erase that does not complete.
 *
 * DESTRUCTIVE — erases an 8 KB sector in bank 3 and then sector 0 itself, so
 * the cartridge's header is gone afterwards. Separates "8 KB sector class" from
 * "address 0 specifically", and decodes the chip's Q7/Q6/Q5 status rather than
 * only reporting a timeout. Q5 set while Q6 still toggles is the chip saying
 * the erase FAILED, which a timeout alone cannot distinguish from slow. */
void esp_link_cart_flash_erase_diag(void);
#endif

#if ESP_CART_FLASH_REPAIR
/* Program a run of bytes into flash expected to be BLANK, from a caller that
 * has the data (sd_handover.h reads it off the card). Every byte is
 * blank-checked first and a non-blank, non-matching target aborts the region --
 * a NOR program only clears bits, so writing over live data would produce the
 * AND of the two rather than what was asked for.
 *
 * Requires esp_link_cart_flash_id_test() to have run: it is what discovers the
 * command addressing. Returns false and programs nothing otherwise. */
bool esp_link_cart_flash_program_region(uint8_t bank, uint16_t addr,
                                        const uint8_t *data, uint32_t len,
                                        uint32_t *programmed_out);
#endif
#endif /* ENABLE_CART_PORT */

/* The Phase-0 handover proof lives in sd_handover.h, not here: it has to mount
 * and read the card, and this translation unit deliberately stays clear of
 * FatFs and the gpio.h/settings.h units that main.c owns. */

/* Optional on-screen progress hook. When a flash (first-install or update) is
 * about to run, esp_link fires BEGIN; on success it fires DONE just before it
 * reboots the whole device to verify; on failure it fires FAIL. Register a
 * callback (from the main.c translation unit, where the display lives) to draw
 * an "Updating Co-Processor" screen. NULL (default) = serial-log only. The
 * up-to-date path fires nothing, so normal boots stay silent. */
typedef enum {
    ESP_LINK_UI_BEGIN,   /* flash starting - show "Updating Co-Processor" */
    ESP_LINK_UI_DONE,    /* flash OK - show "Restarting"; a reboot follows */
    ESP_LINK_UI_FAIL,    /* flash failed - show an error; no reboot        */
} esp_link_ui_evt_t;
typedef void (*esp_link_ui_cb_t)(esp_link_ui_evt_t evt);
void esp_link_set_ui_cb(esp_link_ui_cb_t cb);

/* ---- Hooks called by esp_serial_flasher_port.c (the esp-serial-flasher
 *      USER_DEFINED port). Not intended for general use. ---- */
void esp_link_port_enter_bootloader(void);  /* -> loader_port_enter_bootloader */
void esp_link_port_reset_target(void);      /* -> loader_port_reset_target    */

#ifdef __cplusplus
}
#endif

#endif /* ESP_LINK_H */

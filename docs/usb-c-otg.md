# Pico Pal USB-C OTG and cart 5V plan

Oct 9, 2026 · @Peter Khouly

## Overview

The BQ25616J's own OTG boost supplies 5V. It runs only when the user is in a context that needs 5V: a cart dump or save write, USB keyboard mode, or USB audio output. Nothing is auto-detected. There's no CC controller; CC1/CC2 keep plain 5.1k Rd, exactly as today. ESP32 GPIO4 drives the BQ's OTG pin directly (active high). GPIO4 has an internal pull-down at reset, so the boost is off until firmware says otherwise. No inverter. This takes GPIO4 from `nRD`, which moves to GPIO5; see Pin swap.

The boost reuses the inductor the charger already has. That's the whole point: cart dumping without a second 5V boost and its big inductor, plus USB host peripherals for free.

| Context | Who asks | 5V comes from | RP2350 USB |
| --- | --- | --- | --- |
| Idle | — | Nothing (or external charger) | Off |
| Charger or PC attached | — | External VBUS | Device only inside Transfer (unchanged) |
| Cart dump / save write | ESP32, for the whole session | Boost | Off |
| USB keyboard (notes app) | RP2350 → ESP32 | Battery-pack accessory if fitted, else boost | Host |
| Audio output = USB | RP2350 → ESP32 | Battery-pack accessory if fitted, else boost | Host |
| System off (3V3 off) | — | Nothing | Off; charger still charges via Rd |

## What's out, and why

- **No FUSB303B / CC controller.** There's no room for it near the USB-C port with the HDMI traces running past. Peripherals don't need it either: a keyboard, a USB-C DAC or an A-to-C OTG adapter only has 5.1k Rd, and it just takes whatever VBUS it gets. Once the boost is on and TinyUSB is a host, the D+/D− pull-ups already report attach and detach.
- **No CC sense on an ADC.** No pins, and nothing needs it (see Edge cases).
- **No USB flash drives.** Files go on the SD card through USB or WiFi File Transfer. Browsing a flash drive on this screen isn't worth it.
- **No USB controllers** until there's a dock with HDMI out and wall 5V.
- **No auto host/device switching.** The context decides the role.

## Hardware

| Net / pin | Connects to | Notes |
| --- | --- | --- |
| USB-C CC1, CC2 | 5.1k to GND each | Unchanged. Sink-only; charging works with the system off. |
| USB-C VBUS | BQ VBUS + VAC, cart 5V rail, back-feed TPS2116 VOUT | TVS at the connector. |
| USB-C D+, D− | RP2350 USB DP/DM | Series resistors per the RP2350 hardware guide. |
| BQ D+, D− | No connect | BC1.2 times out to "unknown", so ILIM sets the input limit. |
| BQ ILIM | 330 Ω to GND | 478/330 ≈ 1.45 A. |
| BQ OTG | R3 from GPIO4, C1 to GND, R4 to GND | High = boost. |
| ESP32 GPIO4 | R3 to OTG | High = boost on. Same polarity as GPIO2 (BACK_FEED). |
| ESP32 GPIO5 | `nRD` → U4A → cart pin 4, 10k to 3V3 | Moved from GPIO4. |

| Ref | Part | Value / notes |
| --- | --- | --- |
| R4 | 100k | OTG to GND. Holds the boost off while the ESP is held in reset (CHIP_PU low, pads hi-Z). It agrees with GPIO4's internal pull-down, so it doesn't fight anything and costs ~33 µA only while the boost runs. |
| R3 | 0 Ω (or 1k) | Series, GPIO4 to OTG. Footprint for the optional glitch filter. |
| C1 | DNP (or 10 µF) | OTG to GND. GPIO4 isn't a strap pin and isn't known to glitch at boot, so expect to leave it off. If the scope shows pulses, fit R3 = 1k and C1 = 10 µF (≈ 10 ms). |

Logic: OTG = GPIO4. Off is the default in every state where firmware isn't driving the pin:

- **3V3 off:** everything sits at 0 V.
- **ESP held in reset (CHIP_PU low):** pads are hi-Z, and R4 holds OTG low.
- **ESP booting:** GPIO4's internal pull-down plus R4 hold OTG low.
- **ESP crash:** the chip goes back through reset, so the boost drops immediately.

### Pin swap: GPIO4 ↔ GPIO5

Each signal moves to the pin whose reset state is already its safe state, so neither one fights its pin any more.

| Signal | Safe state | Was | Now | Reset pull on the new pin |
| --- | --- | --- | --- | --- |
| OTG enable | Low (boost off) | — | GPIO4 | Internal pull-down: agrees |
| `nRD` | High (strobe off) | GPIO4: the internal pull-down asserted the strobe at reset, and a 10k pull-up had to beat it | GPIO5 | Internal pull-up: agrees |

- **`nRD` on GPIO5:** keep the 10k pull-up. It now agrees with the internal pull-up, and it still holds `nRD` high while the ESP is held in reset. It also holds the GPIO5 strap (SDIO-slave timing, unused anyway) at its default level.
- **Boot glitches on GPIO5 don't matter for `nRD`.** The cart rail is off during boot (`CART_EN` is pulled down), and a read strobe is harmless anyway.
- **GPIO15 stays free** as the last spare output.
- **Firmware (done, ESP fw 1.59):** `BOARD_CART_NRD_GPIO5` in `board_rev.h` is the board constant (0 today, because the reworked-v5 test board still has `nRD` on GPIO4; flip it to 1 for v6, along with `BOARD_CART_PR1_INVERTED`). The console sends it on every `CART_POWER` as `ESP_LINK_CART_PWRF_NRD_GPIO5`, the same way as the PR1 flag.
  - The ESP no longer drives `nRD` from `pins_init()`. CART_STATUS runs that before the board is known, and on v6 "park nRD high" on GPIO4 would have switched the boost on.
  - `nrd_init()` latches the pin on the first `CART_POWER` and never touches the other one.
  - The hot loop strobes through a RAM mask (`NRD_HI()` / `NRD_LO()`).
  - `CART_PIN_OTG` (4) is defined in `esp_link_cart.h` but nothing drives it yet.

Other ESP outputs considered: GPIO12 (MTDI) picks the flash voltage at boot, so it's unusable. GPIO37/38 are input-only. Driving OTG straight from GPIO5 would need a ~4.7k pull-down to beat its reset pull-up. Doing it through an NMOS inverter would cost a SOT-23 near the crowded USB-C port. The swap avoids both.

## Interlock: boost vs. back-feed

**Rule: the boost (GPIO4) and the back-feed TPS2116 (GPIO2) are never on at the same time.** Both drive the same 5V bus. The ESP32 owns both pins, so it enforces this in one place.

- **Cart dump vs. battery pack can't collide physically.** Both live in the cart slot, so during a dump no pack is present and back-feed is off.
- **Keyboard and USB audio** are long sessions, so they prefer the pack when one is in (accessory ID strap 00). The pack powers the peripheral through the 5V bus. The boost runs only when there's no pack.
- **Switching sources:** release the active one, wait for the bus to drop, then enable the other. Never make-before-break.

```c
typedef enum { V5_OFF, V5_BOOST, V5_PACK } v5_src_t;
static v5_src_t v5_cur = V5_OFF;

void v5_set(v5_src_t want) {
    if (want == v5_cur) return;
    gpio_set_level(PIN_OTG, 0);          // boost off
    gpio_set_level(PIN_BACK_FEED, 0);    // back-feed off
    if (v5_cur != V5_OFF) vTaskDelay(pdMS_TO_TICKS(50));   // break before make
    if (want == V5_BOOST) gpio_set_level(PIN_OTG, 1);
    if (want == V5_PACK)  gpio_set_level(PIN_BACK_FEED, 1);
    v5_cur = want;
}
```

`PIN_OTG` (GPIO4) is a plain push-pull output. Set the level to 0 before enabling the output, so it never drives high on the way out of reset.

## ESP32 firmware

- **Cart session:** `v5_set(V5_BOOST)` at the start of `CART_DUMP` / `CART_RESTORE`. Wait for the boost to come up (BQ soft-start, plus R3·C1 if fitted; measure it, and budget ~100 ms until you have), then run the job. Call `v5_set(V5_OFF)` at the end, after the existing gate sequence (RAM disable, bus to inputs, rail off). The boost stays asserted for the whole session whether or not a charger is plugged in, so plugging or unplugging a charger mid-dump doesn't change the firmware path.
- **Brownout safety is already there.** Dumps are CRC-checked, and save writes are read back and verified. A sag shows up as a mismatch, and the job retries. No pause/resume state machine.
- **New command `USB_5V(on/off)`** from the RP2350. On picks `V5_PACK` if a battery pack is detected, else `V5_BOOST`. The reply carries the source used, or a failure.
- **If the RP2350 resets,** it pulses CHIP_PU during link init, so GPIO4 returns to its reset state and the boost turns off. No heartbeat needed.

## RP2350 firmware

- **Before any boost request** (a cart job or `USB_5V(on)`), require a battery of ≥ 3.4 V from the gauge; otherwise refuse with a message. The BQ won't boost below about 2.9–3.15 V, and the RP2350 is the side that can read the battery.
- **USB keyboard context** (notes app: "Connect USB keyboard" next to "Connect BT keyboard"): send `USB_5V(on)`, start TinyUSB in host mode with HID. On leaving: stop the stack, then `USB_5V(off)`.
- **Audio output = USB** (an output option alongside Auto / HP / Spk): same as the keyboard, with a UAC1 host driver. TinyUSB has none, so this is the expensive part.
- **Switch roles only through a stopped stack.** Device mode stays exactly as today, inside Transfer only, with MSC on interface 3. Check that the SDK's TinyUSB supports deinit; otherwise reset the USB block between roles.
- **"Is a charger plugged in?"** isn't needed for correctness. If you want it for UI, gauge current > 0 means a charger. At 100% it reads 0 either way, so it can't distinguish "plugged in and full" from "unplugged" (see `bat_show_charging()` in battery.h).

## Notes for wiring OTG into firmware

What has to be true when the boost actually gets driven. None of this is written yet; `CART_PIN_OTG` only reserves the pin.

- **Check the board before touching GPIO4.** Drive `CART_PIN_OTG` only on a board with `ESP_LINK_CART_PWRF_NRD_GPIO5`. On every older board GPIO4 *is* `nRD`, and "boost on" there would just be a stuck read strobe. The ESP only learns the flag from `CART_POWER`. Either have `USB_5V` carry the same board flags, or refuse `USB_5V` until a `CART_POWER` has arrived. Carrying the flags is simpler.
- **Set the level before the direction, low first,** like `nrd_init()` and `mode_sel_init()`. Never call `gpio_reset_pin()` on GPIO4: it enables the internal pull-*up*, which against the 100k pull-down leaves OTG at about 2.3 V, i.e. half on.
- **The ESP must stay powered for the whole boost session.** The RP2350 cuts it with `IOX_ESP_EN` low in `bt_esp_power_down()`, called from `bt_link_suspend_full()` (sleep, battery-save, alarm) and from the Play Cartridge path in `cart_app.h`. Each one drops the boost, and the keyboard or DAC with it.
  - A boost context needs a hold that `bt_esp_power_down()` respects, the way Play Cartridge tracks `esp_was_on`.
  - Sleep and battery-save must end the USB context (stop the host stack, `USB_5V(off)`) *before* they cut the ESP, not find out afterwards.
- **ESP light sleep keeps GPIO levels; deep sleep doesn't.** If the ESP ever deep-sleeps during a boost session, GPIO4 is an RTC pad (RTC_GPIO10), so `rtc_gpio_hold_en()` can hold it. Easier: don't deep-sleep while a boost source is selected.
- **BACK_FEED (GPIO2) isn't in the firmware yet either.** When it lands, it goes into the same `v5_set()` as the boost, so the never-both rule lives in one function on one chip. Its pin also wants level-before-direction, low first.
- **Use the same version-bump pattern:** `ESP_LINK_FW_EXPECTED_MINOR` in `settings_esp_link.h`, plus the matching `idf.py -DESP_LINK_FW_MINOR=` build, so the console reflashes the ESP before anything sends `USB_5V`.
- **Cart sessions:** assert the boost inside the ESP's own cart job (`CART_POWER` to CART mode), not as a separate console command, so the boost and the cart rail can't get out of step. Release it on the way back to OFF, after `mbc_ram_enable(false)` and `bus_park()`. That's the same ordering the TPS2116 already follows.
- **The cart rail switch (TPS2116, `CART_EN`) is downstream of the boost.** Sequence: boost on → wait for VBUS (budget ~100 ms until measured) → `CART_EN` high → `CART_RAIL_SETTLE_MS`. Coming down, reverse it: `CART_EN` low first, then the boost.

## Edge cases

| Case | What happens | Handling |
| --- | --- | --- |
| C-to-C charger plugged in mid-dump | A compliant source sees VBUS already high and waits for vSafe0V before turning on. The dump keeps running on boost, uninterrupted. | After the dump, the boost releases, VBUS decays and the charger turns on. Bench-test that VBUS actually falls below 0.8 V; add a bleed resistor on VBUS if it lingers. |
| Charger already attached when a dump starts | GPIO4 asserts anyway. | Check the BQ datasheet for what OTG does with VBUS already valid. Either it boosts in parallel (harmless overlap) or it ignores OTG and boosts on unplug (a short gap). The CRC/verify catches either. |
| Non-compliant source, VBUS always on | Brief parallel 5V. | Treated as harmless; no handling. |
| Charger plugged in during keyboard/audio mode | The charger waits for vSafe0V, so it doesn't charge until you leave the context. | Acceptable. Optionally show "leave USB mode to charge". |
| PC plugged in during keyboard mode | Both ends are hosts, so nothing enumerates. | Harmless. |
| Phone plugged in during keyboard mode | Some phones may draw from our VBUS. | Only possible inside the context; accept it. |
| ESP32 reset or crash mid-session | GPIO4 returns to reset, the boost turns off, and the cart loses power. | MBC RAM is only enabled during a write block, so saves are protected; the job reports failure. |
| ESP32 boot glitch on GPIO4 | Not expected (not a strap pin). | Scope it; fit R3/C1 only if needed. |
| Boost doesn't come up | Low battery, TS out of range, or a latched boost fault. | Release for 50 ms (toggling OTG clears boost faults), retry once, then abort with a message. |
| Battery pack inserted during keyboard mode on boost | Two sources would meet. | On a pack ID change, the ESP goes `v5_set(V5_OFF)` → `v5_set(V5_PACK)`. |

## To verify before layout

- [ ] BQ25616J: OTG-pin behaviour with VBUS already valid (it boosts, it's ignored, or it faults).
- [ ] BQ25616J: OTG VIL/VIH, and whether it has an internal pull-down (if it does, R4 is optional).
- [ ] BQ25616J: boost output current limit vs. a cart plus the worst-case peripheral.
- [ ] ESP32 GPIO4 boot waveform: confirm it stays low, so C1 can stay DNP.

## Bring-up checklist

- [ ] 3V3 off, C-to-C charger: battery charges; OTG at 0 V.
- [ ] 3V3 power-up, scoped: OTG stays below VIH; no boost blip.
- [ ] ESP reset and strap install, scoped: OTG stays below VIH.
- [ ] Cart dump on battery, with `nRD` on GPIO5: VBUS at 5 V; Red repro crc32 709214AE.
- [ ] Charger plugged in mid-dump: dump completes; charging starts after the release.
- [ ] Charger unplugged mid-dump (if the BQ ignores OTG while VBUS is valid): dump verifies or retries cleanly.
- [ ] Save write with forced power loss: the save is intact.
- [ ] Keyboard via an A-to-C OTG adapter and directly via C-to-C: enumerates as HID host.
- [ ] Battery pack in, keyboard mode: 5V from the pack, GPIO4 never high (scope both).

Related: [cart-dumping.md](cart-dumping.md) · [accessory-port.md](accessory-port.md) · [usb-file-transfer.md](usb-file-transfer.md) · superseded CC-controller version: [usb-c-otg-fusb303b.md](usb-c-otg-fusb303b.md)

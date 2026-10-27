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
- **Firmware (done, ESP fw 1.59 + 1.60):** `BOARD_HAS_OTG` in `board_rev.h` is the board constant (called `BOARD_CART_NRD_GPIO5` until 1.60). It's 0 today, because the reworked-v5 test board still has `nRD` on GPIO4 and no boost; flip it to 1 for v6, along with `BOARD_CART_PR1_INVERTED`. One flag carries both facts, because they're one wire. The console sends it on every `CART_POWER` as `ESP_LINK_CART_PWRF_OTG` (same bit 0x04 as the old `_NRD_GPIO5`), the same way as the PR1 flag.
  - The ESP no longer drives `nRD` from `pins_init()`. CART_STATUS runs that before the board is known, and on v6 "park nRD high" on GPIO4 would have switched the boost on.
  - `nrd_init()` latches the pin on the first `CART_POWER` and never touches the other one.
  - The hot loop strobes through a RAM mask (`NRD_HI()` / `NRD_LO()`).
  - 1.60: `otg_init()` latches `CART_PIN_OTG` (4) as an output, low first, only with the flag. `esp_link_cart_power()` drives it; see "Cart sessions" below.
  - With the flag at 0, nothing changes: the slot's 5V is USB VBUS, so the console has to be plugged in to touch a cart, exactly as before.

Other ESP outputs considered: GPIO12 (MTDI) picks the flash voltage at boot, so it can only carry a net that idles low with no pull-up on it; v6 spends it on `CART_EN` (cart-dumping.md §7.6.1). GPIO37/38 are input-only. Driving OTG straight from GPIO5 would need a ~4.7k pull-down to beat its reset pull-up. Doing it through an NMOS inverter would cost a SOT-23 near the crowded USB-C port. The swap avoids both.

## Interlock: boost vs. back-feed

**Rule: the boost (GPIO4) and the back-feed TPS2116 (GPIO2) are never on at the same time.** Both drive the same 5V bus. The ESP32 owns both pins, so it enforces this in one place.

- **Cart dump vs. battery pack can't collide physically.** Both live in the cart slot, so during a dump no pack is present and back-feed is off. This also makes the dump the only *volatile* 5V user, and it always runs on the boost. Every pack switchover and its brief 5V drop happens in keyboard or audio sessions, where a re-enumeration is harmless.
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

- **Cart session (done, fw 1.60):** `esp_link_cart_power()` raises OTG for CART mode, waits `CART_BOOST_SETTLE_MS` (100 ms), and only then raises `CART_EN`. On the way back to OFF it drops OTG last, after the existing gate sequence (RAM disable, bus park, `CART_EN` low, rail settle). Every cart operation powers the slot through that one function: probe, dump, save backup/restore, flash, Play Cartridge and the bring-up tests. ACCESSORY mode (3.3V) never boosts. The boost stays asserted for the whole session whether or not a charger is plugged in, so plugging or unplugging a charger mid-dump doesn't change the firmware path. It drives GPIO4 directly; once `v5_set()` exists (with BACK_FEED), the cart path should call it instead.
  - **Why 100 ms:** the BQ waits 30 ms from OTG high before it even starts the converter (SLUSDF7A §9.3.4, condition 4). The soft-start ramp after that isn't specified, so 100 ms is the budget until VBUS is scoped. It's paid once per session, and too short fails as "No cartridge" (the logo doesn't read), never as a bad dump.
  - **Boost faults clear themselves.** OTG is always low between sessions, so every session starts on a fresh rising edge, and toggling OTG is what clears a latched boost fault (§9.3.5).
- **Brownout safety is already there.** Dumps are CRC-checked, and save writes are read back and verified. A sag shows up as a mismatch, and the job retries. No pause/resume state machine.
- **New command `USB_5V(on/off)`** from the RP2350. On picks `V5_PACK` if a battery pack is detected, else `V5_BOOST`. The reply carries the source used, or a failure.
- **If the RP2350 resets,** it pulses CHIP_PU during link init, so GPIO4 returns to its reset state and the boost turns off. No heartbeat needed.

## RP2350 firmware

- **Before any boost request** (a cart job or `USB_5V(on)`), require a battery of ≥ 3.4 V from the gauge; otherwise refuse with a message. The BQ won't start the boost below VBATLOWV_OTG (3.0–3.15 V rising, SLUSDF7A §8.5), and the RP2350 is the side that can read the battery. **Done for carts:** `cart_5v_ok()` in cart_app.h (only with `BOARD_HAS_OTG`) runs before every Cart app session and before Play Cartridge's probe, and shows "Battery too low". Charge current > 0 waives it, because a charger on VBUS powers the slot itself (the boost doesn't start over a live VBUS, §9.3.4).
- **USB keyboard context** (notes app: "Connect USB keyboard" next to "Connect BT keyboard"): send `USB_5V(on)`, start TinyUSB in host mode with HID. On leaving: stop the stack, then `USB_5V(off)`.
- **Audio output = USB** (an output option alongside Auto / HP / Spk): same as the keyboard, with a UAC1 host driver. TinyUSB has none, so this is the expensive part.
- **Switch roles only through a stopped stack.** Device mode stays exactly as today, inside Transfer only, with MSC on interface 3. Check that the SDK's TinyUSB supports deinit; otherwise reset the USB block between roles.
- **"Is a charger plugged in?"** isn't needed for correctness. If you want it for UI, gauge current > 0 means a charger. At 100% it reads 0 either way, so it can't distinguish "plugged in and full" from "unplugged" (see `bat_show_charging()` in battery.h).

## Notes for wiring OTG into firmware

What has to be true when the boost actually gets driven. The cart path is written (fw 1.60). `USB_5V`, the hold/deep-sleep lifecycle and BACK_FEED aren't yet.

- **Check the board before touching GPIO4.** Drive `CART_PIN_OTG` only on a board with `ESP_LINK_CART_PWRF_OTG` (the cart path's `otg_init()` does this). On every older board GPIO4 *is* `nRD`, and "boost on" there would just be a stuck read strobe. The ESP only learns the flag from `CART_POWER`. Either have `USB_5V` carry the same board flags, or refuse `USB_5V` until a `CART_POWER` has arrived. Carrying the flags is simpler.
- **Set the level before the direction, low first,** like `nrd_init()` and `mode_sel_init()`. Never call `gpio_reset_pin()` on GPIO4: it enables the internal pull-*up*, which against the 100k pull-down leaves OTG at about 2.3 V, i.e. half on.
- **Hold the pin, then deep-sleep the ESP.** Same lifecycle as BT audio: the ESP is powered only while a context needs it (the notes app's USB keyboard, Audio output = USB), and off otherwise. Inside a session it doesn't need to stay awake:
  1. Session start: the RP2350 powers the ESP and sends `USB_5V(on)`. The ESP runs `v5_set()`, drives GPIO4 high (or GPIO2 for the pack), then `gpio_hold_en()` on that pin and `esp_deep_sleep_start()`.
  2. GPIO4 (OTG) and GPIO2 (BACK_FEED) are both RTC pads (RTC_GPIO10 / RTC_GPIO12), so either one's hold survives deep sleep. The ESP draws µA while the boost **or the battery pack** keeps 5V up. The pack is held on exactly like the boost: `v5_set(V5_PACK)`, `gpio_hold_en(GPIO2)`, deep sleep. GPIO5 couldn't do this, which is one more reason the swap was right.
  3. Session end: the RP2350 pulls `IOX_ESP_EN` low, exactly as today (`bt_esp_power_down()`). CHIP_PU low powers the chip down, the hold is lost, and GPIO4 falls to its pull-downs: boost off. No wake-up or command is needed to turn it off.
- **Unplugging the peripheral ends the boost.** There's one USB-C port, so a charger can only go in after the keyboard or DAC comes out. TinyUSB on the RP2350 sees that detach (`tuh_umount_cb` / the HID or audio unmount callback). After a ~3 s grace period, which covers a re-seat, the console ends the session the normal way: `IOX_ESP_EN` low → boost off. It shows "USB keyboard unplugged · A to reconnect". A charger plugged in after that sees VBUS fall to vSafe0V and starts charging. Reconnecting needs the user to press A, because with no VBUS a re-plugged keyboard is unpowered and invisible.
- **Sleep, battery-save, alarm and Play Cartridge cutting the ESP is correct** (all via `bt_esp_power_down()`). USB keyboard and USB audio aren't wanted in any of them, so dropping the boost there is the right outcome. It mirrors BT, whose link already ends on those paths. The context still has to stop the TinyUSB host stack before or as the ESP goes down. Otherwise the stack sees a surprise detach, which it survives, but it's untidy.
- **Pack in/out mid-session: wake on the ID straps, don't poll.** Waking every second on a timer would mean a full ESP reboot each second, averaging milliamps. Instead the ESP's ext1 wake-up watches the ID pins themselves. GPIO36 (`ACC_ID1`, pin 2) and GPIO35 (`ACC_ID0`, pin 31) are RTC pads, and their pull-ups are external, so they read correctly in deep sleep.
  - **On boost:** sleep with `esp_sleep_enable_ext1_wakeup(BIT(35) | BIT(36), ESP_EXT1_WAKEUP_ALL_LOW)`. Both low is exactly the battery pack's code (00), so the ESP wakes only when a pack goes in. Empty/cart/camera reads 11; IR reads 01 and a GBA cart may read 10, and neither wakes it.
  - **On pack:** sleep with `ESP_EXT1_WAKEUP_ANY_HIGH` on the same two pins, so it wakes when the pack comes out.
  - **On wake:** a deep-sleep wake reboots the app, but held pins stay held until `gpio_hold_dis()`. So `app_main` checks `esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_EXT1` first. It takes a fast path: no BT, no link bring-up, and nothing touching GPIO2/GPIO4 except `v5_set()`. Debounce by re-reading the straps a few times over ~50 ms (a pack slides in slowly), switch the source break-before-make, re-hold the new pin, and arm the opposite wake. ext1 is **level**-triggered, not edge-triggered: re-arming the same condition while the pack is still in would wake the ESP again immediately, in a loop.
  - **Pack pulled out:** the 5V is gone instantly, before the ESP can react, so the keyboard or DAC browns out and re-enumerates on the boost ~100 ms later. **Accepted (2026-10-09):** a keyboard or DAC re-enumerating loses nothing. The only 5V load that can't take a drop is a cart dump, and that can never meet a pack: both use the one cart slot (see Interlock).
  - **The console can't talk to a sleeping ESP.** While a session is held, the RP2350 must not poll it over the link (a sleeping ESP would look like a dead one). To show "powered by battery pack" in the UI, the ESP can ring the existing event doorbell before it goes back to sleep.
- **BACK_FEED (GPIO2) isn't in the firmware yet either.** When it lands, it goes into the same `v5_set()` as the boost, so the never-both rule lives in one function on one chip. Its pin also wants level-before-direction, low first.
- **Use the same version-bump pattern:** `ESP_LINK_FW_EXPECTED_MINOR` in `settings_esp_link.h`, plus the matching `idf.py -DESP_LINK_FW_MINOR=` build, so the console reflashes the ESP before anything sends `USB_5V`.
- **Cart sessions (done, fw 1.60):** the boost is asserted inside the ESP's own `CART_POWER` to CART mode, not as a separate console command, so the boost and the cart rail can't get out of step. It's released on the way back to OFF, after `mbc_ram_enable(false)` and `bus_park()`. That's the same ordering the TPS2116 already follows.
- **The cart rail switch (TPS2116, `CART_EN`) is downstream of the boost.** Sequence (as built): boost on → `CART_BOOST_SETTLE_MS` → `CART_EN` high → `CART_RAIL_SETTLE_MS`. Coming down, reversed: `CART_EN` low → `CART_RAIL_SETTLE_MS` → boost off.

## Edge cases

| Case | What happens | Handling |
| --- | --- | --- |
| C-to-C charger plugged in mid-dump | A compliant source sees VBUS already high and waits for vSafe0V before turning on. The dump keeps running on boost, uninterrupted. | After the dump, the boost releases, VBUS decays and the charger turns on. Bench-test that VBUS actually falls below 0.8 V; add a bleed resistor on VBUS if it lingers. |
| Charger already attached when a dump starts | GPIO4 asserts anyway. The BQ won't start the converter while VBUS ≥ VBAT + VSLEEP (SLUSDF7A §9.3.4, condition 2), so the charger powers the slot and there's no parallel 5V. | Nothing to do. If the charger is pulled mid-dump, VBUS drops and the slot browns out until (if) the boost starts. Whether it starts with OTG still held high is bench-checked below. The CRC/verify catches the gap either way. |
| Non-compliant source, VBUS always on | Brief parallel 5V. | Treated as harmless; no handling. |
| Charger plugged in during keyboard/audio mode | Only possible after unplugging the peripheral (one port). That detach ends the session after ~3 s, VBUS falls, and a C-to-C charger then starts normally. Inside the 3 s window it waits for vSafe0V; an A-to-C cable overlaps briefly. | Detach → grace → `IOX_ESP_EN` low. |
| PC plugged in during keyboard mode | Both ends are hosts, so nothing enumerates. | Harmless. |
| Phone plugged in during keyboard mode | Some phones may draw from our VBUS. | Only possible inside the context; accept it. |
| ESP32 reset or crash mid-session | GPIO4 returns to reset, the boost turns off, and the cart loses power. | MBC RAM is only enabled during a write block, so saves are protected; the job reports failure. |
| ESP32 boot glitch on GPIO4 | Not expected (not a strap pin). | Scope it; fit R3/C1 only if needed. |
| Boost doesn't come up | Low battery, TS out of range, or a latched boost fault. | Low battery is refused up front (`cart_5v_ok()`, "Battery too low"). Otherwise the probe fails as "No cartridge" and the user retries. The next session's OTG rising edge clears any latched fault (§9.3.5), so no in-session retry. |
| Battery pack inserted / removed during keyboard mode | Insert: the straps read 00 and ext1 ALL_LOW wakes the ESP. Remove: ANY_HIGH wakes it, after the 5V has already gone. | Fast-path boot → debounce → `v5_set()` break-before-make → re-hold → re-arm the opposite wake. |
| USB-C hub with PD pass-through | The hub wants to power the console, while we're forcing 5V onto VBUS. | Unsupported. Plug the peripheral in directly or through a plain OTG adapter. |

## To verify before layout

- [x] BQ25616J: OTG-pin behaviour with VBUS already valid. **Ignored:** the converter starts only if VBUS < VBAT + VSLEEP, after a 30 ms delay from OTG high (SLUSDF7A §9.3.4). Still open: whether it then starts by itself when VBUS goes away with OTG held high (bench it; see the bring-up checklist).
- [x] BQ25616J: OTG VIL/VIH and pull-down. The datasheet gives thresholds only for /CE (VIH 1.3 V min, VIL 0.4 V max, §8.5), and says "OTG pin cannot be floating" (pin table). So there's no internal pull: **R4 is required**, not optional.
- [x] BQ25616J: boost current limit. IBST_ACC 1.2 / 1.4 / 1.6 A (min/typ/max), constant-current. That's plenty for a cart (tens of mA) plus a keyboard or DAC.
- [ ] ESP32 GPIO4 boot waveform: confirm it stays low, so C1 can stay DNP.

## Bring-up checklist

- [ ] 3V3 off, C-to-C charger: battery charges; OTG at 0 V.
- [ ] 3V3 power-up, scoped: OTG stays below VIH; no boost blip.
- [ ] ESP reset and strap install, scoped: OTG stays below VIH.
- [ ] Cart dump on battery, with `nRD` on GPIO5 (`BOARD_HAS_OTG` 1): VBUS at 5 V; Red repro crc32 709214AE. Scope OTG, VBUS and `CART_EN` together: OTG leads `CART_EN` by ~100 ms and VBUS is flat at 5 V before `CART_EN` rises; OTG falls only after `CART_EN`. Then trim `CART_BOOST_SETTLE_MS` to the measured ramp plus margin.
- [ ] Below 3.4 V on battery, nothing plugged in: Cart app and Play Cartridge show "Battery too low", and OTG never rises.
- [ ] Charger plugged in mid-dump: dump completes; charging starts after the release.
- [ ] Charger unplugged mid-dump (the BQ ignored OTG while VBUS was valid, §9.3.4): note whether the boost picks up by itself with OTG still high; either way the dump verifies or retries cleanly.
- [ ] Save write with forced power loss: the save is intact.
- [ ] Keyboard via an A-to-C OTG adapter and directly via C-to-C: enumerates as HID host.
- [ ] Battery pack in, keyboard mode: 5V from the pack, GPIO4 never high (scope both).

Related: [cart-dumping.md](cart-dumping.md) · [accessory-port.md](accessory-port.md) · [usb-file-transfer.md](usb-file-transfer.md) · superseded CC-controller version: [usb-c-otg-fusb303b.md](usb-c-otg-fusb303b.md)

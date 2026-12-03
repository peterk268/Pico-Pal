# Hardware note: ESP32 GPIO0 control line (next board rev)

## Why

Today the RP2350 can reset the ESP32 (via `IOX_ESP_EN`, IO-expander Port 1
bit 14) but **cannot drive ESP GPIO0**. The ESP32 mask ROM only enters UART
download mode when, at reset, either:

1. **GPIO0 is low** (the strap), or
2. `RTC_CNTL_FORCE_DOWNLOAD_BOOT` is set and an RTC-preserving system reset
   occurs.

Step 1 uses path (2): the RP2350 asks the resident `esp-link` firmware to set
that bit and reset itself. That works only while the ESP firmware is healthy
enough to receive the command. **If a bad flash leaves the ESP unable to
boot, software recovery is impossible** and a manual GPIO0→GND jumper is the
only way back.

A dedicated GPIO0 control line removes that failure mode entirely: the
RP2350 can force ROM download mode **independent of ESP firmware state** —
the true brick-proof recovery path.

## Recommended change

Route **ESP GPIO0** to a **spare, direct RP2350 GPIO** (not through the I²C
IO-expander). Strapping is sampled within microseconds of reset release; the
~100 µs+ latency and lack of deterministic timing of an I²C expander write
make it unsuitable for the GPIO0 strap. `IOX_ESP_EN` (reset) over the
expander is fine because its exact timing does not matter.

- IO-expander Port 1 is fully allocated (8/8), so GPIO0 cannot reuse it.
- Pick any free RP2350 GPIO. Idle state must be **high / released** (the ESP
  has an internal pull-up; do not fight it during normal boot). Drive low
  only during a deliberate download-entry sequence, then return to
  input/high.
- Series ~470 Ω and keeping the RP2350 pin tristate (input) except during
  the sequence protects the strap and any other GPIO0 user.

## Firmware: classic auto-reset-into-bootloader

Once wired, set in `settings_esp_link.h`:

```c
#define ESP_LINK_HAVE_GPIO0 1
#define ESP_LINK_GPIO0_PIN  <free RP2350 GPIO number>
```

`esp_link.c :: esp_link_port_enter_bootloader()` already contains the
firmware-independent path guarded by `ESP_LINK_HAVE_GPIO0`:

```
GPIO0 = 0  (output low)            ; strap = download
pulse IOX_ESP_EN  (reset)          ; ROM samples GPIO0 low on release
hold ~50 ms
GPIO0 = released (input, pulled high)
```

No protocol change is needed — `esp-serial-flasher` then SYNCs normally.
This also makes the one-time bench bootstrap unnecessary: the RP2350 can
install the first `esp-link` image itself.

## Summary

| Signal | Path today | Recommended |
|--------|------------|-------------|
| ESP reset/enable | `IOX_ESP_EN` (I²C expander) — OK | keep |
| ESP GPIO0 strap | **not connected** | **direct RP2350 GPIO, idle-high, series R** |

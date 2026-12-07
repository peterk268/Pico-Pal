# ESP32 co-processor firmware (`esp-link`) — step 1

Resident firmware on the ESP32, talking to the RP2350 over **UART0**
(ESP GPIO1 TX / GPIO3 RX  ↔  RP2350 GPIO9 RX / GPIO8 TX, `uart1`, 115200 8N1).

Step-1 scope: prove the link and prove the RP2350 can reflash the ESP32 over
UART, including **software-triggered ROM download mode without the GPIO0
strap pin**. SPI / IR / wireless / SD-bus handoff come later.

## Layout

```
esp32/
  components/
    esp_link_proto/      header-only; points at repo-root esp_link_proto.h
                         (the SINGLE shared protocol definition)
    esp_link_device/     UART0 framing + command handling + RTC download reset
  esp-link/              the IDF application (single app slot @ 0x10000)
```

The protocol header is **not duplicated** — `esp_link_proto/CMakeLists.txt`
exposes the repo-root `esp_link_proto.h` so the ESP and RP2350 builds can
never drift.

## Prerequisites

- ESP-IDF **v5.x** installed and exported (`. $IDF_PATH/export.sh`), so
  `idf.py` is on `PATH`.
- Target: classic **ESP32**. The board's module is an **ESP32-MINI-1
  (ESP32-U4WDH)** — classic ESP32, **dual-core** LX6, 4 MB in-package
  flash. Standard dual-core IDF config; `sdkconfig.defaults` only sets the
  4 MB flash size. First build picks it up, or run `idf.py set-target esp32`.

Key config (in `esp-link/sdkconfig.defaults`):
- `CONFIG_ESP_CONSOLE_UART_NONE=y` — **mandatory**. UART0 carries the binary
  protocol; IDF log text on UART0 would corrupt framing.
- `CONFIG_PARTITION_TABLE_SINGLE_APP=y` — app at `0x10000`.

## Build

The RP2350 build builds this project for you before embedding it (see the
top-level README). To build it on its own:

```bash
cd esp32/esp-link
idf.py -DESP_LINK_BT_ENABLE=1 build    # -> build/esp-link.bin
```

The committed `sdkconfig` already targets the ESP32, so there's no
`idf.py set-target` step (it would regenerate `sdkconfig`). The board is not a
flag: `components/esp_link_device/CMakeLists.txt` reads
`BOARD_CART_RAIL_SPLIT` from the repo-root `board_rev.h`, the header the
RP2350 build uses, so the two can't be built for different boards. The old
`-DCART_RAIL_SPLIT` is ignored, with a warning.

The firmware **version** is set in `esp_link_version.h` in the repo root, and
nowhere else. Bump `ESP_LINK_FW_VERSION_MINOR` there for any ESP change: the
ESP build compiles it in and stamps it into `esp-link.bin`, and the RP2350
build reads it back from the image to decide whether the device should
install it.

## First-time install (one-time, ROM bootloader)

GPIO0 is not wired yet, so the very first install needs the ESP mask ROM in
download mode the classic way:

1. Power off the ESP (RP2350 holds `IOX_ESP_EN` low at boot anyway).
2. Temporarily jumper **ESP GPIO0 → GND**.
3. Power/enable the ESP (EN high) → it boots into UART download mode.
4. Flash over that UART (USB-serial on a bench rig, or let the RP2350 do it):
   ```bash
   idf.py -p <port> flash      # writes bootloader@0x1000, parttable@0x8000, app@0x10000
   ```
5. Remove the jumper.

After this, the resident `esp-link` answers `REBOOT_TO_DOWNLOAD` and **all
further flashing is software-only** — the RP2350 never needs the strap again.
The planned GPIO0 hardware line (`docs/esp-gpio0-hw-note.md`) removes even
this one-time manual step and is the firmware-independent brick-proof path.

## Embedding the image into the RP2350 build

The RP2350 bring-up test flashes an embedded copy of `build/esp-link.bin`:

```bash
cd esp32/esp-link && idf.py build
cd ../.. && cmake --build build   # re-runs cmake when esp-link.bin changes, regenerating the C array
```

If the bin is absent the RP2350 still builds; the bring-up test just verifies
the link and skips the reflash step.

## Runtime protocol (see `esp_link_proto.h`)

`0xA5 0x5A | CMD | LEN | PAYLOAD | CRC8`

| CMD                       | Response  | Meaning |
|---------------------------|-----------|---------|
| `PING` (0x01)             | `PONG`    | magic + proto version |
| `GET_INFO` (0x02)         | `INFO`    | proto, fw version, MAC |
| `REBOOT_TO_DOWNLOAD` (0x03) | `ACK`   | ACK, then set `RTC_CNTL_FORCE_DOWNLOAD_BOOT` + RTC system reset → ROM UART download (no GPIO0) |

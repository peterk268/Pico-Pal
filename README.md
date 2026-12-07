<h1>
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/brand/pico-pal-logo-white.svg">
    <img alt="Pico Pal" src="docs/brand/pico-pal-logo-black.svg" width="320">
  </picture>
</h1>

A pocket handheld for games and music, built on the RP2350.

**[Back Pico Pal on Crowd Supply](https://www.crowdsupply.com/khouly-computers/pico-pal)**

Pico Pal is for two simple pleasures: playing games and listening to music.
There's no feed, no notifications and no account to sign into. Switch it on
and it's ready in about a second. Switch it off when you're done, and that's
the end of it.

This repository holds Pico Pal's firmware, released under the GPLv3.

## What it does

**Play**
- Game Boy and Game Boy Color games, from cartridges or microSD
- NES, Game Gear and Master System games from microSD
- Back up your own cartridges and saves to microSD, including Game Boy Advance
  cartridges, and write saves back to the original cartridge
- Switch off mid-game, then pick up where you left off
- Save states, fast-forward, screenshots, color palettes and CRT effects
- Motion controls for games with tilt sensors, and Tilt D-Pad: steer any game
  by tilting

Pico Pal doesn't come with any games. Play your own cartridges, or back them
up to microSD.

**Listen**
- FLAC, ALAC, WAV, MP3 and AAC-LC
- Browse by song, album or artist, with a play-next queue and shuffle
- Up to 20,000 songs
- Bluetooth headphones, 3.5 mm wired headphones or the stereo speakers

**Everything else**
- Sunrise alarm clock and sleep sounds
- Step counter, notes and a photo viewer
- File transfer over USB, or over Wi-Fi from any browser

## Hardware

| | |
|---|---|
| Processor | Raspberry Pi RP2350B, dual-core Arm Cortex-M33 at 340 MHz, 16 MB flash, 8 MB PSRAM |
| Wireless | ESP32 co-processor with Wi-Fi and Bluetooth |
| Display | 2.6-inch 320 × 320 IPS LCD |
| Audio | Texas Instruments DAC, stereo speakers, 3.5 mm headphone jack |
| Sensors | 6-axis IMU with hardware step counting; real-time clock with alarm wake |
| Storage | microSD, up to 2 TB |
| Cartridge slot | Game Boy, Game Boy Color and Game Boy Advance cartridges, plus accessories |
| Battery | 1500 mAh, user-replaceable; up to 20 hours of play |
| Size | 134 × 78 × 27 mm, 160 g |

The schematic and bill of materials are in [hardware/](hardware/). PCB
layout files are not open source.

## What's in this repository

| Path | What it is |
|---|---|
| `main.c` and the headers beside it | The RP2350 firmware: system, interface, Game Boy core, music player and apps |
| `cores/` | The other game cores |
| `esp32/` | Firmware for the ESP32 co-processor: Wi-Fi, Bluetooth audio and the cartridge bus |
| `ext/` | Third-party libraries, each under its own license |
| `assets/`, `images/` | Sounds and artwork built into the firmware |
| `docs/` | Design notes and hardware investigations |
| `tools/` | Host test harnesses and asset generators |
| `hardware/` | Schematic and bill of materials |

## Building

You need:
- the Raspberry Pi Pico SDK 2.2.0 and the Arm GNU Toolchain 13.3.Rel1 (the
  Raspberry Pi Pico extension for VS Code installs both; without it, set
  `PICO_SDK_PATH`);
- ESP-IDF 5.4, for the co-processor firmware;
- CMake, Ninja and Python 3.

Build from the repository root:

```bash
cmake -B build -G Ninja
cmake --build build
```

This writes `build/RP2350_GBC.uf2`. The RP2350 firmware embeds the ESP32
firmware and installs it on the co-processor, so the build builds that too:

- Both halves take the board from [board_rev.h](board_rev.h). Change the board
  there and the next build rebuilds the ESP32 firmware to match.
- The ESP32 firmware is rebuilt whenever one of its sources changes, before
  it is embedded. ESP-IDF is found at `$IDF_PATH`, else `~/esp/esp-idf`; set
  `-DESP_IDF_PATH=...` if yours is elsewhere. Its build log is
  `build/esp_link_idf_build.log`.
- `-DESP_LINK_AUTOBUILD=OFF` skips that and embeds whatever is already in
  `esp32/esp-link/build`. The build then stops if that image was built for a
  different board.
- The firmware version comes from [esp_link_version.h](esp_link_version.h),
  which both builds read. Bump it there whenever the ESP32 firmware changes.

See [esp32/README.md](esp32/README.md) for more on the co-processor. To install it, hold SELECT while you
switch Pico Pal on. It starts in USB boot mode and shows up as a drive on your
computer. Copy the `.uf2` file onto that drive.

## Writing your own firmware

**Keep the SELECT check.** Pico Pal has no BOOTSEL button. Its firmware
enters USB boot mode itself when SELECT is held at power-on: that's
`set_up_select()` in [gpio.h](gpio.h), one of the first things `main()` does.

If your firmware leaves this out, you can't get back into USB boot mode from
the buttons. The only ways back are a test point on the board, or USB support
in your firmware that lets `picotool` reboot it into boot mode. Put the check
at the very start of `main()`, before anything that could hang:

```c
#include "pico/stdlib.h"
#include "pico/bootrom.h"

#define GPIO_B_SELECT 10   // the SELECT button

int main(void) {
    // First thing: SELECT held at power-on means start in USB boot mode
    gpio_init(GPIO_B_SELECT);
    gpio_set_dir(GPIO_B_SELECT, GPIO_IN);
    gpio_pull_up(GPIO_B_SELECT);
    sleep_ms(1);
    if (!gpio_get(GPIO_B_SELECT))
        reset_usb_boot(0, 0);

    // ... the rest of your firmware
}
```

## License

The firmware is released under the GNU General Public License, version 3: see
[LICENSE](LICENSE). Third-party components keep their own licenses, listed in
[NOTICE.md](NOTICE.md).

## Community

- [Pico Pal on Crowd Supply](https://www.crowdsupply.com/khouly-computers/pico-pal)
- [Discord](https://discord.gg/7KA3QqSU36)
- [Instagram](https://www.instagram.com/pico.pal_/)

---

Game Boy, Game Boy Color and Game Boy Advance are trademarks of Nintendo. NES
is a trademark of Nintendo. Game Gear and Master System are trademarks of
Sega. Pico Pal is not affiliated with or endorsed by Nintendo or Sega.

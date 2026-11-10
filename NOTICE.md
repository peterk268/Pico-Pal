# Third-party licenses & notices

This firmware is the author's own work, distributed under the **GNU General
Public License, version 3** (or, at your option, any later version). GPLv3 is
required, not just chosen: the Apache-2.0 components below are compatible with
GPLv3 but not with GPLv2. It bundles several third-party components under their
own licenses, listed below.

> This file is informational. It is **not legal advice** — get a lawyer's review
> before commercial distribution, especially regarding the AAC patent note.

## GPL linking exception (required for the AAC decoder)

The Helix AAC decoder under `ext/aac/` is licensed under the **RealNetworks
Public Source License (RPSL)**, which the FSF considers GPL-*incompatible*.
Because the author holds copyright on the GPL-licensed portions of this project,
the author grants the following additional permission so the combined work can
be distributed. Add this clause alongside the project's GPL grant:

> **Linking exception.** As a special exception, the copyright holder of this
> program gives permission to link this program with the RealNetworks Public
> Source License (RPSL) / RealNetworks Community Source License (RCSL) licensed
> "Helix" AAC decoder (the files under `ext/aac/`), and to copy and distribute
> the resulting executable under terms of your choice for the GPL-licensed
> portions, provided that you also meet the terms and conditions of the licenses
> of those Helix files. If you modify this program, you may extend this
> exception to your version of the program, but you are not obligated to do so.

This keeps your code GPL and open for users to tinker with, while letting the
firmware ship with the RPSL decoder. There are no third-party *pure*-GPL
libraries in this tree that would block it (see inventory below).

## Bundled components

| Component | Path | License |
|---|---|---|
| Helix AAC decoder (AAC-LC, **no SBR**) | `ext/aac/` | RealNetworks RPSL/RCSL |
| Apple ALAC decoder | `ext/alac/` | Apache-2.0 |
| dr_libs (dr_mp3/dr_wav/dr_flac) | `inc/dr_*.h` | public domain / MIT-0 |
| Peanut-GB / walnut CGB core | `inc/walnut_cgb.h`, `gb.h` | MIT |
| minigb_apu | `ext/minigb_apu/` | MIT |
| SMS Plus (Charles MacDonald), via pico-smsplus (Frank Hoedemakers) | `ext/smsplus/` | GPL-2.0-or-later (SMS Plus) + GPLv3 (pico-smsplus changes) |
| superzazu/z80 (Nicolas Allemand), modified | `ext/z80/` | MIT |
| agnes (Krzysztof Gabis) — NES CPU semantics, mappers, master palette | `ext/agnes/` (pristine), derived code in `cores/nes/` | MIT |
| LVGL | `ext/lvgl/` | MIT |
| FatFs / FatFs_SPI | `ext/FatFs_SPI/` | BSD-style (ChaN) / Apache-2.0 |
| TJpgDec (baseline JPEG decoder) | `ext/tjpgd/` | free/permissive (ChaN) |
| esp-serial-flasher | `ext/esp-serial-flasher/` | Apache-2.0 |
| pico_hdmi | `ext/pico_hdmi/` | public domain (Unlicense) |
| Raspberry Pi Pico SDK | (external) | BSD-3-Clause |

(`ext/smsplus/` is the Master System / Game Gear video and system hardware from
SMS Plus as modified in pico-smsplus, commit 5697fe6; see its README.md for the
provenance and our changes. pico-smsplus's Z80 core (old MAME licence:
"freeware for non-commercial purposes") and SN76496 sound core (MAME-derived)
were deliberately NOT taken: the CPU is `ext/z80/` and the PSG is our own,
`cores/gg/gg_psg.c`.)

(`ext/agnes/` is agnes 0.2.0, https://github.com/kgabis/agnes, commit 0e4220b,
kept unmodified as the reference the NES core is tested against. `cores/nes/`
derives its 6502 instruction semantics, its NROM / MMC1 / UxROM / MMC3 mapper
behaviour and its master palette from it (MIT notice kept in each file); the
scanline PPU renderer, the APU and the glue are our own. See its README.md.)

(`ext/tjpgd/` is TJpgDec R0.03 by ChaN, vendored from LVGL's bundled copy with
its `LV_USE_SJPG` gate removed and a local `tjpgdcnf.h`; its licence allows use,
modification and redistribution provided the copyright notice at the top of
`tjpgd.c` is retained, which it is.)

(`ext/FatFs_SPI/sd_driver/demo_logging.c` carries a FreeRTOS-style GPL **with a
linking exception**, which does not impose GPL on the rest of the firmware.)

## AAC patent note

This build decodes **AAC-LC only**. AAC-LC's patents expired in 2017, so AAC-LC
decoding is royalty-free. The patented AAC extensions (HE-AAC / SBR / PS,
xHE-AAC) are **not** compiled in — the `ext/aac/sbr*.c` files are excluded and
`HELIX_FEATURE_AUDIO_CODEC_AAC_SBR` is left undefined. Verify current patent
status with counsel before shipping a commercial product.

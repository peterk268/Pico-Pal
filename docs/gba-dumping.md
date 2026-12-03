# GBA cartridges and the v6 slot: phased plan

Written 2026-10-27. This is a self-contained handoff in the same style as
`docs/cart-saves-rtc.md` and `docs/cart-flashing.md`. Each phase names what it
proves and the gate it has to pass before the next phase starts.

**Order matters.** Nothing past P0 gets written until the real v6 board has
passed P0. The probe ladder, the GBA bus and the moved ESP pins are the
foundation everything else stands on. They are written but have not run on
silicon. A GBA dumper built on a ladder that hasn't been proven would make both
harder to debug.

Electrical design: `docs/cart-dumping.md` §7.6 and §7.6.1. Probe ladder and the
accessory contract: `docs/accessory-port.md` §3.3.1.

---

## 0. Where we are

**Written, built, never run (ESP fw 1.61, `BOARD_CART_RAIL_SPLIT`):**

- The ESP image is built per board: `idf.py -DCART_RAIL_SPLIT=1` moves the
  fat-pipe CS to GPIO38 and enables the v6 cart pin map. The console build fails
  if the embedded image is for the other board, and the ESP refuses any
  CART_POWER whose board flag disagrees with its build.
- `ESP_LINK_CART_PWR_GBA`: 3.3 V with the shift registers on the slot.
  `DATA_OE` (U6's own enable, GPIO27) is low only for a burst, so U6 only
  drives pins 22–29 during a read. `nCS_SRAM2` stays high (pin 30 deasserted).
- `CART_GBA_PROBE` reads the first 0xC0 bytes. It checks the first 8 logo
  bytes, the fixed 0x96 at 0xB2 and the header complement.
- `esp_link_cart_identify()` runs in front of every 5 V request: straps, then
  GBA, then the camera, then 5 V. Code `1 0` never gets 5 V. Any step the ESP
  refuses keeps 5 V off.
- The Cart app and Play Cartridge say what the ladder found.

**Confirmed on the v6 schematic (2026-10-27):** pull-ups on both ID pins, a
pull-down on `RAIL_SELECT` (IO13).

**Assumed, not seen:** each AD-chain '165 shifts its highest bit out first, as
U5 does (`esp_link_cart.c` `gba_read_rom`). P0.6 checks this.

**Not designed yet:** the camera accessory. Ladder step 2 stays skipped until
`ACC_CAMERA_I2C_ADDR` is set.

---

## P0. Foundation bring-up on the real v6 (the gate for everything below)

Build: ESP `idf.py -DESP_LINK_SPI_SLAVE_ENABLE=1 -DESP_LINK_BT_ENABLE=1
-DESP_LINK_IR_ENABLE=0 -DCART_SPLIT_MISO=1 -DCART_RAIL_SPLIT=1 build` (the
version comes from `esp_link_version.h`), then the console with
`BOARD_REV_6 1`, `BOARD_V6_MOCKUP 0`. The console's cmake must print
`embedded app built for CART_RAIL_SPLIT=1`.

| Step | What | Pass |
|---|---|---|
| P0.1 | Boot. The ESP reflashes to 1.61. Use BT or WiFi transfer so the fat pipe runs, and use the SD card while the ESP is powered | The CS on GPIO38 works: SPI stats count CS edges. SD works with the ESP up, so MISO isn't fighting the bus |
| P0.2 | Meter the slot in each mode (OFF / ACCESSORY / GBA / CART), and with the ESP held in reset. Scope `CART_EN`, `RAIL_SELECT`, `ADD_OE`, `nCS_SRAM2` and `DATA_OE` from power-up | 0 / 3.3 / 3.3 / 5.0 V, and 0 V in reset. Pins sit at their pull levels until the first CART_POWER. `CART_EN` is the GPIO12 (MTDI) strap: it must read low at every ESP reset, or the ESP boot-loops on 1.8 V flash. Watch it through a few ESP resets with the slot powered |
| P0.3 | Straps: empty slot, then a jig with 10 k to GND on pin 31, pin 2, and both | `11`, `10`, `01`, `00` in the `ladder: straps` log line. `00` and `01` never power the slot |
| P0.4 | Step B self-test in ACCESSORY mode, accessory disabled | 16 patterns, 0 mismatches. U6 drives only while `WR_LO()` holds nWR and `DATA_OE` low, as on v5. Pin 22 pulses during the test and is an input again after |
| P0.5 | GB regression: Red repro dump, save round trip (step F), Play Cartridge, on battery (OTG) and on a charger | `crc32=709214AE`, F passes, the game plays. The ladder logs `straps 11` and no GBA header before every 5 V session |
| P0.6 | A real GBA cart in the slot, probed 20 times | `[esp_link] GBA: OK` with the right title and code every time. `word0` is the ARM branch at 0x00. If it comes back byte-swapped or bit-mirrored, fix the unpack in `gba_read_rom()`, not the hardware |
| P0.7 | A GB cart with a save in the slot: dump the save, run the ladder 50 times, dump again. Scope A15 and pins 22–29 during step 1 | The save CRC is identical. A15 crosses VIH well inside 10 µs, and pins 22–29 show no mid-rail fighting |
| P0.8 | Meter pin 31 to GND on every GBA cart you own | Write down which read `10` and which `11`. Only then does the `1 0` hint count for anything |
| P0.9 | Accessory regression: `ESP_ACC_PORT_TEST`, `ESP_ACC_OLED_TEST` | Both pass. A0–A15 read 0 V while enabled (accessory-port.md §4.5). The enable is now pin 30: 0 V enabled, 3.3 V released. Pin 22 (`ACC_GPIO`) reads 0 V, and the log flips `D0/ACC_GPIO(22)` to 1 with pin 22 tied to pin 1. A Step B self-test sent with the accessory enabled is refused |
| P0.10 | Empty slot through the Cart app | "Reinsert the cartridge". The only 5 V exposure is the step 3 header read, and then OFF |

**Gate:** P0.1–P0.7 and P0.9 must pass. P0.8 is information. If P0.6 is unreliable
(misses on a seated cart), turn on the fallback in F2 before going further.

---

## Small foundation items (any time after P0)

- **F1. Strap gate on ACCESSORY power.** Today only CART mode is guarded. A
  battery pack (`00`) must never get the console's 3.3 V either. The guard goes
  in `esp_link_cart_power_ex()` beside the 5 V one: refuse ACCESSORY on `00`.
  The IR board (`01`) is allowed. This needs to land before the battery pack
  is built.
- **F2. "Game Boy or GBA?" prompt, only if P0.6 needs it.** When step 1 doesn't
  answer, the Cart app asks before step 3 rather than going to 5 V on its own.
  Wire it as a flag on the CART_POWER request ("the user confirmed GB"). Don't
  bypass the ladder to do it.
- **F3. Camera ID (ladder step 2).** Set `ACC_CAMERA_I2C_ADDR` once the sensor
  is chosen. Read a real ID register, not just an ACK. Check the address
  against accessory-port.md §4.2's taken list.
- **F4. `ACC_A0–A15` output command.** This is the v6 accessory word
  (accessory-port.md §4.5): `addr_set()` plus `LATCH_ADD` with `ADD_OE` low.
  It needs a small link command and has no dependency on the GBA work.

---

## P1. GBA ROM dump

**What it proves:** a full `.gba` image comes off the cartridge byte-exact.

**Bus:** `gba_read_rom()` already does the burst. A dump is a loop of 128 KB
bursts (64 Ki halfwords each), because the cartridge's counter wraps inside a
block and does not carry into A16. Reuse the GB dump's job and writer pipeline
(`job_task`, `wr_*`, CRC32 on the writer core), with a new job kind. Don't build
a second writer.

**Size detection (unknown, measure it first).** The GBA header has no size
field. A real GBA reads unmapped ROM as open bus, where each halfword equals its
own low 16 address bits. On this board AD0–AD15 are released with only A15
pulled up, so whether that signature survives here is unknown. Plan:

1. P1.1 measures it: read 256 halfwords at 4 MB past the end of a known 4 MB or
   8 MB cart, and log what comes back.
2. If the open-bus pattern shows up, use it. Otherwise detect **mirroring**:
   the block at 2^k equals the block at 0. Sizes are 1, 2, 4, 8, 16 or 32 MB.
3. Either way, check the result against a No-Intro GBA DAT keyed by the
   4-character game code at 0xAC. Generate it the way
   `tools/gen_cart_name_db.py` does, as a separate table.

**Verify:** CRC32 against the No-Intro DAT (this also names the dump), plus the
header complement. `ESP_CART_DUMP_REPEAT` covers carts that read badly.

**Speed estimate:** each halfword costs one 24-bit transfer plus `access_us`,
so roughly 0.5–1 MB/s, or about a minute for 32 MB. Measure it in P1. The
GB-side streaming trick can't be used here because /RD has to pulse per
halfword. That cost is fixed.

**Protocol:** reuse `esp_link_cart_dump_t` with a new `what` bit
(`ESP_LINK_CART_WHAT_GBA_ROM`) and require `PWR_GBA`. Add the size and the
detection method to the status block's spare stage flags, not new fields
(the reason is in esp_link_proto.h, `ESP_LINK_CART_F_ERASED`).

**UI:** when the ladder reports `SLOT_GBA`, the Cart app shows the GBA title
and code with a **Dump ROM** row only. Play Cartridge stays GB-only.

**Decided 2026-10-27:**
- `.gba` files go in `/GBA/<name>.gba`, outside `/GBC`, so the ROM picker never
  lists a file it can't run. Saves go beside them as `/GBA/<name>.sav` (P2).
- The GBA name table ships: about 2,700 No-Intro entries keyed by game code,
  generated like `inc/cart_name_db.h`. The CRC32 match names the dump and also
  proves it is byte-exact.

**Gate:** one cart dumps twice with the same CRC32, and that CRC32 matches
No-Intro.

---

## P2. GBA saves (read first, write later)

**What it proves:** a save comes off in the raw layout mGBA and other
emulators load.

**Save type.** Nothing in the header says what the save is. Find it in two
passes:

1. **During the P1 dump:** scan the ROM bytes as they pass for Nintendo's
   library tags: `SRAM_V`, `SRAM_F_V`, `FLASH_V`, `FLASH512_V`, `FLASH1M_V`,
   `EEPROM_V`. This costs nothing extra.
2. **On the cart:** for Flash, read the JEDEC ID (0x5555/0x2AAA unlock, 0x90).
   For EEPROM, tell 512 B from 8 KB by address width, checked against the DAT.

**Access, by type. Every one of these runs at 3.3 V in GBA mode:**

| Type | Size | How on this bus |
|---|---|---|
| SRAM / FRAM | 32 KB (64 KB rare) | `nCS_SRAM2` low (pin 30 = /CS2 low), address on AD0–AD15 with `ADD_OE` low, data on pins 22–29 through U5, /RD strobe. `DATA_OE` stays high so U6 is off pins 22–29; a save write drives them through U6 with `DATA_OE` and nWR low together (`WR_LO()`) |
| Flash | 64 KB, 128 KB banked | Reads like SRAM. A 128 KB part switches banks with 0x5555=AA, 0x2AAA=55, 0x5555=B0, 0x0000=bank. Known IDs: Atmel 1F3D, Macronix C21C / C209, Panasonic 321B, SST BFD4, Sanyo 6213 |
| EEPROM | 512 B / 8 KB | A bit-serial protocol on AD0 over the **ROM** bus. It's selected by a high ROM address: A23 on carts up to 16 MB, the last 256 bytes on 32 MB carts (GBATEK). Read: request `11` + address + `0`, then 68 bits, of which the first 4 are ignored. This needs ROM-bus WRITES with data on AD0, i.e. `ADD_OE` low during /WR |

**File:** raw `.sav` beside the ROM, `/GBA/<name>.sav`. Check the EEPROM byte
order against mGBA before calling it done.

**Write side (restore) is a later sub-phase, P2b.** It copies the GB §5.2
discipline: Flash is never left in command mode, and `nCS_SRAM2` is raised
before the rail goes. It starts with a round trip on a cart you don't care
about, as GB step F did.

**Gate:** a dumped save loads in mGBA with the same progress the cart shows.

---

## P3. GBA cartridge clock (Pokémon Ruby/Sapphire/Emerald), read-only

The S-3511 RTC sits behind the GPIO port in ROM space (0xC4 data, 0xC6
direction, 0xC8 enable). Reading it needs ROM-bus writes, the same capability
P2's EEPROM work needs. **Read-only, as on GB**: the console doesn't write cart
clocks (`docs/cart-saves-rtc.md`). Decide the on-card format against what mGBA
accepts before writing it. Low priority.

---

## Out of scope for now

- Writing GBA ROMs (repro flashing). That would need its own document, like
  `docs/cart-flashing.md`.
- Playing GBA games. The console emulates GB/GBC only.

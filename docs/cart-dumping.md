# Game Boy cartridge dumping + the accessory port

The cart slot on the next board revision is **two features sharing one
connector**:

1. **Cart dumper/writer** — the ESP32 drives a real DMG/CGB cartridge through
   shift registers: dump the ROM, read the battery SRAM into a `.sav` the
   emulator can use, and write a `.sav` back to the cart.
2. **Accessory port** — the same connector, re-muxed, becomes a 3.3 V expansion
   header carrying the RP2350's SPI and I²C plus a handful of GPIO.

A **single pin (`MODE_SELECT`) chooses between them**, because it drives both
the power mux's rail select *and* the data-bus mux's channel select. That
coupling is the most important thing to understand about this design and it is
spelled out in §3.

Companion docs:
[`cart-schematic-notes.txt`](cart-schematic-notes.txt) (**the same interconnect
as a plain-ASCII block to paste into the KiCad sheet** — net-to-pin map for both
chips, the mandatory static ties and the bias resistors, all ≤80 columns),
[`accessory-port.md`](accessory-port.md) (the third-party-facing subset),
[`esp-sd-handover.md`](esp-sd-handover.md) (how the dump reaches the SD card —
this feature is the reason that lease exists),
[`esp-spi-link.md`](esp-spi-link.md) (the fat pipe this has to coexist with).

**Status: DESIGN / PRE-SILICON.** Nothing here has touched hardware. The
expansion board that bodges this onto the current prototype is on order. Every
"validated" claim in this doc is a claim about a *datasheet*, not about a board.

---

## 0. TL;DR for the impatient

- The circuit is **sound**. The thing that looks most wrong — a 3.3 V-powered
  mux passing 5 V — is fine by design (§6 N1), and the one real electrical
  problem was bus contention on the shared data wire (§6 F1), fixed by splitting
  onto its own pin.
- **Dumping is 5 V only**, deliberately: that is the rail a Game Boy uses, repro
  carts are built to take it, and `MODE_SELECT` welds the rail to the data-bus
  routing anyway (§3).
- **Still to fix on the board**: the split-MISO wire (§6 F1), the pins that look
  like no-connects (§6 F2), and the bias resistors in §6.1 — of which the
  TPS2116 `MODE` pull-down is the one that decides whether an unpowered ESP can
  energise the connector.
- The dump path is **ESP → SD directly** over the existing SD lease. Files land
  where the emulator already looks, so a finished dump is a playable game with
  its real save (§8.2).
- **Accessories get** power, SPI, I²C, three buffered outputs, reset/interrupt
  and two inputs — plus, on v6, **A0–A15 as sixteen latched outputs** (§6 F3).
  On v5 the address bus is not part of the accessory port.

---

## 1. What the hardware is

```
                    ESP32-MINI-1
                         |
   +---------------------+------------------------+
   |            |                |                |
 SPI3 bus    3 latches      3 ctrl lines     2 rail pins
 CLK/DATA    ADD/OUT/IN     nRD/nWR/CS       CART_EN/MODE_SELECT
   |            |                |                |
   |            |                |          +-----+------+
   |            |                |          | TPS2116    |  5V or 3V3
   |            |                |          | power mux  |----> CART_VCC
   |            |                |          +------------+       |
   |            |          +-----v------+                        |
   |            |          | LV4T125    |  3.3V in, CART_VCC out |
   |            |          | x3 buffers |------------------------+--> cart
   |            |          +------------+                            nRD/nWR/CS
   |            |
   +--> SHF_MOSI / SHF_MISO / SHF_CLK
            |
            +--> LV8T595 U7 --QH'--> LV8T595 U8  ==> CART_A0..A15 (16 bit)
            |
            +--> LV8T595 U6  --(OE tied to nWR)--+
            |                                      |
            +<-- 74LVC165  U5  <-------------------+== SHIFT_D0..D7
                                                          |
                                                   +------v------+
                                                   | TMUX1574 x2 |  SEL =
                                                   | 4ch 2:1 mux |  MODE_SELECT
                                                   +------+------+
                                                          |
                                        A side <----------+----------> B side
                                  RP2350 SPI + I2C                 SHIFT_D0..7
                                  + ACC_EN/ACC_nINT               (cart mode)
                                  (accessory mode)
                                                          |
                                                   CART_D0..D7
```

| Ref | Part | Role | VCC |
|-----|------|------|-----|
| U1 | TMUX1574 | muxes `CART_D0..D3` ↔ {ACC_EN, ACC_nINT, I2C_SCL, I2C_SDA} / `SHIFT_D0..D3` | 3V3 |
| U2 | TMUX1574 | muxes `CART_D4..D7` ↔ {SPI_nCS, SPI_CLK, SPI_MOSI, SPI_MISO} / `SHIFT_D4..D7` | 3V3 |
| U3 | TPS2116 | 2:1 power mux, VIN1=5 V VIN2=3V3 → `CART_VCC` | — |
| U4 | SN74LV4T125 (v6; v5 = 74AHCT125) | 3 buffers: `nRD`, `nWR`, `CS_SRAM` → cart (3.3 V in → CART_VCC out) | CART_VCC |
| U5 | 74LVC165 | parallel-in/serial-out: reads `SHIFT_D0..D7` | **3V3** |
| U6 | SN74LV8T595 (v6; v5 = 74AHCT595) | serial-in/parallel-out: drives `SHIFT_D0..D7`, `OE` tied to `nWR` | CART_VCC |
| U7 | SN74LV8T595 (v6; v5 = 74AHCT595) | address low, `CART_A0..A7` | CART_VCC |
| U8 | SN74LV8T595 (v6; v5 = 74AHCT595) | address high, `CART_A8..A15`, fed from U7's `QH'` | CART_VCC |
| Q1 | Si2302 | inverter: `CART_EN` → mux `EN` (active low), R1 100 k pull-up, R4 100 k gate pull-down | — |

Three details in that table are load-bearing and easy to miss:

- **U6's `OE` is wired to `nWR`, not to a GPIO.** The data-out register drives
  the bus *only* while a write is in progress, so the cart owns the data bus at
  every other instant. This is what makes an 8-bit bidirectional bus work with
  no direction pin. Cost: data appears and disappears with the write strobe (see
  §5.3 for why the hold time is still fine).
- **U5 is on 3V3, everything else cart-facing is on `CART_VCC`.** LVC inputs are
  5 V-tolerant, so U5 can watch a 5 V bus from a 3.3 V rail. That is why it is
  LVC and not AHCT/LVxT.
- **The mux is powered from 3V3 but passes 5 V.** In spec — see §6 N1.

---

## 2. Pin map

### 2.1 ESP32 (ESP32-MINI-1 / ESP32-U4WDH)

| ESP pin | Signal | Dir | Notes |
|---------|--------|-----|-------|
| 18 | `SHF_CLK` | out | SPI3 (VSPI) native IOMUX SCLK — fast pad |
| 23 | `SHF_MOSI` | out | SPI3 native IOMUX MOSI → the '595 `SER` inputs (U6, U7) |
| 39 | `SHF_MISO` | in | U5's `QH`. **Input-only pad** — see below |
| 19 | `LATCH_IN` | out | U5 `PL` (active low, 10 k pull-up R3) |
| 21 | `LATCH_ADD` | out | U7+U8 `RCLK` |
| 22 | `LATCH_OUT` | out | U6 `RCLK` |
| 4 (v6: **5**) | `nRD` | out | → U4A → cart pin 4. v6 moves it to GPIO5 and gives GPIO4 to the USB-C boost's OTG enable — see below |
| 9 | `nWR` | out | → U4B → cart pin 3, **and directly to U6 `OE`** |
| 10 | `CS_SRAM` | out | → U4C → cart pin 5 |
| 32 | `CART_EN` | out | TPS2116 `MODE` + (inverted) mux `EN` |
| 33 | `MODE_SELECT` | out | TPS2116 `PR1` (through an inverter after the §3.1 rework) + mux `SEL` |
| 13 | `ACC_EN` | out | **active high** → mux U1 S1A → `CART_D0` (accessory mode only) |
| 34 | `ACC_nINT` | in | **active low** ← mux U1 S2A ← `CART_D1` (accessory mode only) |
| 36 | `ACC_ID1` | in | cart pin 2 (PHI). Input-only pad |
| 35 | `ACC_ID0` | in | cart pin 31 (VIN/audio). Input-only pad |

The **real v6** board moves several of these. GPIO13 becomes `RAIL_SELECT`,
GPIO15 becomes `ADD_OE`, `CART_EN` moves to GPIO12, GPIO32 becomes `nCS_SRAM2`
(cart pin 30, which is also the accessory enable `nACC_EN`, active low), cart
pin 22 becomes the bidirectional accessory line `ACC_GPIO` on GPIO22 beside `LATCH_OUT`, and
GPIO27 becomes `DATA_OE` (U6's enable), which moves the fat-pipe CS to GPIO38. The table above is v5 and the mockup; §7.6.1
has the v6 map.

**GPIO39 for MISO is the good kind of accident.** It is input-only, which is
exactly what a master's MISO is, and it means no firmware bug, no strap and no
reset state can ever make this board drive that wire — the pad physically
cannot. It is also the last input-only pad, and nothing else wanted it.

Already spoken for and **not** available: 0 (ESP boot strap / event doorbell),
1+3 (UART0 protocol link), 14/25/26/27 (fat-pipe SPI slave), 6/7/8/11/16/17
(in-package flash). GPIO9 and GPIO10 **are** free on ESP32-MINI-1 — the U4WDH's
embedded flash is wired DIO, so only 6/7/8/11/16/17 are consumed.

**v6 swaps GPIO4 and GPIO5** ([usb-c-otg.md](usb-c-otg.md), "Pin swap"): `nRD`
moves to GPIO5, whose reset pull-up is the strobe's idle level, and GPIO4, whose
reset pull-down is "boost off", becomes the BQ25616J's `OTG` enable. The pin is a
board constant, `BOARD_HAS_OTG` in `board_rev.h`, sent to the ESP on every
`CART_POWER` as `ESP_LINK_CART_PWRF_OTG` (fw 1.59+), exactly like the PR1
flag (§3.1). The ESP drives neither pin until it arrives. From fw 1.60 the same
flag makes CART mode raise the boost first, so the slot's 5 V comes from the
battery (§5.1). Without it, the slot's 5 V is USB VBUS and the console has to be
plugged in.

That leaves **15** free as an output (GPIO2 was free too, but it is now the
`BACK_FEED` enable of the second TPS2116 for the battery accessory; GPIO5 is
`nRD` on v6), plus **GPIO37 and GPIO38** free as inputs. GPIO12 is MTDI: it
selects `VDD_SDIO` at reset, and high there runs the in-package flash at 1.8 V,
which boot-loops the ESP until it is repowered. So it can carry an **output whose
safe idle is low, with no pull-up anywhere on its net**. The internal pull-down
then sets the strap. v6 spends it on `CART_EN` (§7.6.1), whose net carries only
pull-downs. The datasheet (v5.3, IO_MUX table) has MTDI at `oe=0, ie=1, wpd`
both during and right after reset, so the ESP itself never drives it before
firmware does. ESP32-MINI-1 does break 37/38 out, unlike WROOM-32; they are
input-only ADC1 pads with no internal pulls, same as 34–36 and 39.

Nothing on the cart port needs them, and they are not routed to the connector —
the only signals that reach a cartridge are the eight muxed data lines, the
address bus, the three buffered strobes and the two dedicated inputs. The
obvious future uses are a **cartridge/accessory detect** (a leaf switch in the
connector, if a later revision fits one) or a **second accessory interrupt** for
something that needs its own line rather than sharing `ACC_nINT`.

**GPIO32 and GPIO33 have no internal pull at reset** (they are RTC pads, not
strapping pins), so `CART_EN` floats from power-on until firmware runs. That is
safe only because of the `MODE` pull-down in §6.1. Without it, the rail state
during ESP reset, flashing or power-down is undefined.

### 2.2 Cart slot (32-pin DMG/CGB)

| Cart pin | Name | Cart mode | Accessory mode |
|----------|------|-----------|----------------|
| 1 | VCC | 5 V from TPS2116 | 3.3 V from TPS2116 |
| 2 | PHI (clock) | **not driven** — so no MBC3 clock writes and no MBC7 accelerometer (§7.4) | ESP GPIO36 input |
| 3 | /WR | write strobe | ESP GPIO9 out, buffered |
| 4 | /RD | read strobe | ESP GPIO4 (v6: GPIO5) out, buffered |
| 5 | /CS | SRAM chip select | ESP GPIO10 out, buffered |
| 6–21 | A0–A15 | address bus | 16 static outputs (see accessory-port.md) |
| 22–29 | D0–D7 | data bus | ACC_EN, ACC_nINT, I2C_SCL, I2C_SDA, SPI_nCS, SPI_CLK, SPI_MOSI, SPI_MISO |
| 30 | /RES | tied high through R2 10 k to `CART_VCC` (v6: driven high by U4D, §7.6.1) | same |
| 31 | VIN (audio) | unused | ESP GPIO39 input |
| 32 | GND | GND | GND |

---

## 3. The two modes, and why they are welded together

`MODE_SELECT` goes to **two** places: the TPS2116 `PR1` pin (which rail) and
both TMUX1574 `SEL` pins (which data-bus source). One pin, two jobs, and they
cannot be separated in firmware:

| `CART_EN` | `MODE_SELECT` | `CART_VCC` | `CART_D0..D7` connect to | Mode |
|-----------|---------------|-----------|--------------------------|------|
| 0 | the OFF level (§3.1) | **Hi-Z (off)** | nothing (mux disabled) | **OFF** |
| 1 | 0 | 3.3 V | RP2350 I²C + SPI, ACC_EN/nINT | **ACCESSORY** |
| 1 | 1 | 5.0 V | shift registers U5/U6 | **CART** |

Consequences worth internalising:

- **There is no "cart at 3.3 V" state, and that is the decision, not a
  limitation.** A Game Boy runs its cartridge bus at 5 V, the target here is
  original cartridges, and 5 V is what they were designed and tested at.
  Dumping at 3.3 V is a hedge for clone hardware that is already out of spec on
  a real console — not a target. Splitting `PR1` onto its own GPIO to allow it
  was considered and dropped.
- **There is no "powered but isolated" state.** `CART_EN` enables the rail and
  the mux together, so the moment a cart has power its data pins are on
  *something*. That is safe (§5.1 parks everything first) but it removes the
  option of powering a cart with the bus floating.
- **Never insert or remove a cart outside OFF.** Hot-swapping with the rail up
  puts a cart's D0–D7 straight onto the live system I²C bus in accessory mode.

### 3.1 The power mux, verified

From the TPS2116 datasheet (SLVSFG1A) Table 7-1 and §7.6.1, quoting the part
that matters: *"When MODE is pulled low and PR1 is pulled high, the device
enters shutdown. Both channels are turned off and the output is high
impedance."*

| `MODE` (=`CART_EN`) | `PR1` (=`MODE_SELECT`) | Result |
|---------------------|------------------------|--------|
| ≥ 1 V | high | VIN1 → 5 V |
| ≥ 1 V | low | VIN2 → 3.3 V |
| ≤ 0.35 V | high | **shutdown, VOUT Hi-Z** |
| ≤ 0.35 V | low | auto: *higher* input wins → **5 V** ⚠ |

So the safe idle state is `CART_EN=0, PR1=1` — **`MODE_SELECT` is not a don't-care
when the rail is off.** Firmware before ESP 1.58 dropped only `CART_EN` and left
`MODE_SELECT` low after accessory mode, and the slot measured **5.1 V "off"**
(2026-10-02). And the dangerous corner
is `MODE_SELECT` floating low while `CART_EN` is low — that silently selects
auto mode and puts **5 V on the connector**. Which leads to:

> **Both bias resistors are load-bearing.** `MODE` needs a **pull-down** and
> `PR1` needs a **pull-up** (10–100 k either way, see §6.1), so that an ESP held
> in reset or mid-flash cannot energise the connector. Neither was visible on
> the first sheet; both are going in on the respin. Pull `PR1` up to
> **3V3, not 5 V**: a 5 V pull-up would sit 5 V on GPIO33 any time the ESP is not
> actively pulling it low, and no ESP32 pad is 5 V tolerant — absolute max is
> VDD + 0.3 V, in reset or not.

#### 3.1.1 The PR1 inverter (v6 design, 2026-10-02)

Designed into v6. The reworked-v5 board that stood in for v6 during bring-up
never had it fitted.

It makes leaving accessory mode a ONE-pin change (`CART_EN` low) that
lands directly on shutdown:

- an NMOS between `MODE_SELECT` (gate, **100 k pull-down**) and `PR1` (drain,
  **100 k pull-up to VBAT**; source to GND), so `PR1 = NOT MODE_SELECT`. The old
  `PR1`/`MODE_SELECT` pull-up R5 comes off;
- **VIN1 ↔ VIN2 swapped** (VIN1 = 3V3, VIN2 = 5 V), so `MODE_SELECT` keeps its
  meaning: low = 3.3 V accessory, high = 5 V cart;
- **the mux `SEL` pins stay on the ESP side of the inverter** (the gate net).
  Only `PR1` moves to the drain. If `SEL` followed `PR1`, cart mode would route
  the 5 V cartridge data bus onto the RP2350's I²C and SPI.

| `MODE` (=`CART_EN`) | `MODE_SELECT` | `PR1` | Result |
|---|---|---|---|
| 1 | 0 | high | VIN1 = **3.3 V** (accessory) |
| 1 | 1 | low | VIN2 = **5 V** (cart) |
| 0 | 0 | high | **shutdown** — the OFF state, and the reset state via the pulls |
| 0 | 1 | low | higher input = **5 V** ⚠ |

The OFF level of `MODE_SELECT` therefore flips: high before the rework, low
after. It is a board constant, `BOARD_CART_PR1_INVERTED` in `board_rev.h`, sent
to the ESP with every `CART_POWER` (`ESP_LINK_CART_PWRF_PR1_INV`, fw 1.58). The
ESP leaves `MODE_SELECT` undriven until it has heard it, so the pulls hold the
rail off in the meantime on either revision. `PR1` at VBAT is within spec: the
control pins are rated 6 V absolute, 5.5 V recommended, independent of VIN.

Switchover is **break-before-make** with a ~1.3 ms soft start, so changing
`MODE_SELECT` while the rail is live browns out the cart. Firmware never does
this: rail changes always go through OFF (§5.1).

---

## 4. How the bus is clocked

All four shift registers hang off **one SPI clock** and **one data wire**. That
is the whole trick and it is also the source of every subtlety below.

```
SHF_CLK  ->  U7.SRCLK  U8.SRCLK  U6.SRCLK  U5.CP        (all four, always)
SHF_MOSI ->  U7.SER    U6.SER                           (ESP drives)
SHF_MISO <-  U5.QH                                      (its own net now)
U7.QH'   ->  U8.SER                                     (address daisy chain)
```

### 4.1 Bit order falls out correctly — do not "fix" it

A 595 shifts `SER → QA → … → QH → QH'`. After 16 clocks into the U7→U8 chain,
the **first** bit sent has walked 16 stages and sits in U8's `QH` = `A15`; the
last bit sent sits in U7's `QA` = `A0`. So an ordinary **MSB-first 16-bit SPI
write of the address value** lands every bit where its name says. Same for the
data-out byte into U6 (first bit → `QH` → `SHIFT_D7`).

The '165 reads back the same way: its `H` input (`SHIFT_D7`) is the first bit
out of `QH`, so an ordinary MSB-first 8-bit read returns the byte upright. Note
`QH` presents the `H` bit *asynchronously* the instant `PL` goes low, before any
clock — which is exactly what SPI mode 0 expects to sample on its first rising
edge. No dummy bit, no rotation.

### 4.2 Every read clock corrupts the address chain

The '165 shares `SHF_CLK` with the '595s, so the 8 clocks that pull a data byte
out also push 8 junk bits into the address chain. The **storage** registers are
unaffected (`RCLK` isn't pulsed), so `CART_A0..A15` hold steady — but the
*shift* register is now garbage, which means:

> **Every byte read costs a fresh full 16-bit address write.** There is no
> "increment the address" shortcut. 24 clocks per byte if the read and the
> address write are done one after the other; 16 if they overlap, which the
> pipelined read in §4.5 does.

### 4.3 The three primitives

**Set address** — 16-bit MSB-first write, then pulse `LATCH_ADD` low→high→low.

**Read a byte** at an address:
```
1. set address (above)
2. CS_SRAM low if this is a RAM access, else leave high
3. nRD low                     ; cart drives D0..D7
4. wait tACC                   ; see 4.4
5. pulse LATCH_IN high->low->high   ; snapshot the bus into U5
6. nRD high, CS_SRAM high
7. clock 8 bits in             ; byte arrives MSB first
```
Note step 5 happens **while `nRD` is still low**. The bus is only valid during
the read strobe; latching after `nRD` rises captures a floating bus.

**Write a byte**:
```
1. set address
2. clock the byte out (8 bits MSB first)
3. pulse LATCH_OUT low->high->low   ; byte now on U6's pins, still Hi-Z
4. CS_SRAM low if RAM
5. nWR low                     ; U6's OE follows -> data appears; cart latches
6. wait tWR
7. nWR high                    ; U6 goes Hi-Z again
8. CS_SRAM high
```

### 4.4 Timing

A real Game Boy runs this bus at ~1 MHz with ~120 ns of address setup. Every
number we can produce in software is orders of magnitude slower, so **no
minimum timing is at risk** — mask ROMs and MBCs have no minimum cycle time.
Only two edges deserve thought:

- **Data setup on a write.** `nWR` reaches U6's `OE` directly but reaches the
  cart through U4B (~5 ns for the v5 AHCT125 — re-check against the v6
  LV4T125's datasheet tpd; see F3), so data goes valid ~6 ns *after* the cart sees `WR`
  fall. Irrelevant against a strobe hundreds of ns wide — SRAM latches on the
  rising edge.
- **Data hold on a write.** Same asymmetry, now working for us: U6's
  `OE`-to-Hi-Z (~12 ns at 5 V) starts *before* the cart sees `WR` rise (~5 ns of
  buffer delay), leaving roughly +7 ns of hold. **v6:** the LV8T595 disables in ~3.5 ns
  typical, so this can shrink to ~0 — see F3; one real SRAM save on v6 settles it. Thin, but SRAMs of this era
  specify 0 ns. If SRAM writes ever come back corrupted, this is suspect #2
  (after "did you enable the SRAM").

Start the SPI clock at **4 MHz** on bodge wiring; it is a runtime field
(`clock_hz`) in the link command precisely so it can be tuned without a
firmware version bump on both chips.

### 4.5 Expected throughput

With split MISO (§6 F1) a sequential read is **one full-duplex 16-bit
transaction per byte** (24 until ESP fw 1.42). The first eight bits coming back
are the byte U5 captured for the current address, and the same eight clocks
carry the *next* address's high byte into the '595 chain; the second eight
carry its low byte while U5 shifts out DS junk. After 16 clocks the 16-stage
chain holds exactly the address sent. (The 24-bit framing sent a junk byte
first; `CART_PIPE_BITS 24` in esp_link_cart.c restores it.)

Per byte, then: one SPI transaction, one `RCLK` pulse, one read strobe, and the
two software delays. Those delays dominate and are the only real knob:

| `settle_us` + `access_us` | delay cost, 2 MB ROM |
|---------------------------|----------------------|
| 4 + 4 | ~17 s |
| 2 + 2 (default) | ~8 s |
| 1 + 1 | ~4 s |

Add roughly 2–4 µs/byte of SPI driver and GPIO overhead and a 2 MB dump should
land around **20–25 s at the defaults**, under 15 s once the delays are walked
down. Both are runtime fields in `CART_POWER` so they can be tuned on the bench
without a firmware version bump on either chip — with the header's global
checksum as the pass/fail.

If that is still not enough, in order of payoff: drop the IDF transaction
machinery and drive the SPI registers directly in the block loop (~1–2 µs/byte),
then shorten the delays below 1 µs, which needs cycle counting rather than
`esp_rom_delay_us()`. Neither is worth doing before the first real measurement.

**Measured, and the first step taken (ESP fw 1.42, 2026-09-24).** The estimate
above was wrong by 5x on the overhead: a 1 MB dump took ~30 s, 28.6 µs/byte,
of which ~20 µs was `spi_device_polling_transmit()` itself (160 MHz, `-Os`,
driver in flash). A save restore paid it four times a byte (address + data on
the write, address + data on the verify), so 32 KB took ~2–3 s. 1.42's
`bus_word()` runs each transfer on the SPI3 registers with the driver's own
`spi_ll_*` calls, after one driver transaction per `bus_up()` has loaded the
configuration, so the pin waveform is the validated one and only the dead time
between transfers is gone. Estimated ~7 µs/byte for a read (2 µs of clocks, 4 µs
of settle/access, ~1 µs of register and GPIO work) and ~18 µs/byte for a
write + verify. The settle/access delays are now most of what is left, and
they are still the runtime knobs above.

**Measured 1.42 on hardware: ~9 s per MB**, as estimated. **ESP fw 1.43 +
console, same day, not yet on hardware:**

- **Delays 1/1 µs** (`ESP_CART_SETTLE_US`/`ACCESS_US` in `settings_esp_link.h`,
  console-side). 1 is the floor: 0 on the wire means "ESP default".
- **Card writes overlap cartridge reads.** `dump_rom()` hands each 4 KB block
  to a writer task on core 0 and reads the next on core 1 meanwhile, so the
  ~1.5–2 s/MB the ESP spent writing the card at 8 MHz is hidden behind the
  (slower) cartridge side. The writer runs at the *link task's* priority, not
  the job's: the console fails a dump on one CART_STATUS poll unanswered for
  500 ms, and an fwrite that walks the FAT can run longer than that without
  blocking. `CART_OVERLAP_WRITES 0` (or no heap for the writer) is the old
  inline path. Save dumps and restores are 32 KB and stay inline.
- **The link answers before Bluetooth is up.** The ESP used to finish its
  ~0.8 s BT bring-up before opening the UART, so every cold wake paid it. BT
  now starts on a background task and reads OFF until it is ready; cart paths
  wait for the link only (`bt_esp_power_up_link_blocking()`), BT paths wait for
  the stack as well (`bt_esp_wait_stack()`).
- **The first CMD0 after every lease is no longer lost** (console SD driver):
  `sd_spi_send_initializing_sequence()` restored the chip select with the SDK's
  `gpio_get()`, but `IOX_SD_CS` is an IO-expander pin, so it read the QSPI
  clock bit, got 0, and left the card deselected until `sd_go_idle_state()`'s
  100 ms retry re-selected it. It now uses `gpio_read()`. This saves 100 ms on
  every SD init, boot included.

Estimated: ~5–6 s per MB (≈5 µs/byte of cartridge time, SD hidden). A 32 KB
restore is ~0.4 s of cartridge time. A write-back is ~1.2 s with the ESP
already on and ~1.7 s with it asleep. **Gate:** re-dump the Red repro and check crc32 is still 709214AE. The
next knob, if more is wanted, is `ESP_CART_CLOCK_HZ`: 16 clocks a byte at 8 MHz
is 2 µs of the ~5.

**Measured 1.45: ~7 s per MB** (~6.7 µs/byte: 2 µs of clocks, 2 µs of
settle/access, ~2.7 µs of register, GPIO and checksum work). **ESP fw 1.46,
2026-09-25 — measured on hardware: 3.58 s per MB (286 KB/s, 3.4 µs/byte),
Red repro crc32 709214AE:**

- **The ROM's access time is hidden inside the transfer.** The '595 storage
  register holds its outputs while the shift stages fill, so each transfer can
  carry the address *after next*: capture byte *i* → latch addr *i+1* →
  transfer (byte *i* out, addr *i+2* in). The cartridge answers for addr *i+1*
  during those 16 clocks (≥1.6 µs, against ~200 ns needed), so ROM block reads
  stop paying `settle_us`/`access_us`. `nRD` stays low for the whole block, as
  a real DMG holds it on every non-write cycle. SRAM reads, writes and single
  reads keep the per-byte strobe. `CART_ROM_STREAM 0` restores the 1.45 loop.
- **SPI clock 8 → 10 MHz** (`ESP_CART_CLOCK_HZ`, console-side). The ceiling is
  the '165 read-back: MISO (GPIO39) goes through the GPIO matrix and is sampled
  on the edge that shifts the '165, so the whole round trip must fit in one
  period. **10 MHz is the ceiling:** 13.33 MHz failed on hardware (the probe
  could not read the header), so the round trip is between 75 and 100 ns.

Estimated ~4.5 s per MB (1.6 µs of clocks + the same ~2.7 µs of overhead). The
overhead is the next target — measure it with the cycle counter before
touching it (IRAM for the loop, 240 MHz CPU are the candidates). **Gate:** Red
repro crc32 709214AE, at each clock step.

**Where it ended up (ESP fw 1.49, 2026-09-25, measured on hardware): Dump ROM
3.66 s per MB in all — ESP job 2.47 s (414 KB/s), console check 0.94 s.**
Red repro crc32 709214AE throughout. The steps after 1.46, each measured:

- **1.47–1.48:** a profile in `CART_STATUS` (`rd_xfer_ms`/`rd_other_ms`/
  `sum_ms`/`yield_ms`), then the ROM checksum + CRC32 moved onto the card
  writer's core (−190 ms/MB off the reader). The Cart app also polls every
  frame once a job is 90% done; the 250 ms cadence noticed the finish up to
  250 ms late and hid ESP-side gains from the `job` timing.
- **1.49: the clock limit was the IDF driver, not the '165.** At ≤ ~13 MHz the
  driver samples MISO half a clock late (`spi_hal_cal_timing` assumes a 25 ns
  input path); above that it stops, and the read-back round trip is > 75 ns. So
  `bus_word_prime()` now forces the late sample at every clock, and
  `bus_tune()` walks 10 → 11.43 → 13.33 → 16 → 20 MHz at each cart power-up,
  reading the logo 4× per step, keeping **one step below** the fastest that
  passed. On this board all five pass → 16 MHz.
- **The per-transfer floor, measured by the 1.49 microbenchmark:** 8-bit
  transfer 1416 ns, 32-bit 2940 ns → 63.5 ns/bit (the clock is real) and
  **~0.92 µs fixed per transfer**. One SPI register read is 162 ns, so the
  done-poll + data read explain ~0.4 µs of it; the rest is the peripheral's own
  start/finish (it runs a 1-clock cs_hold phase). Waiting a computed time
  instead of polling, and dropping cs_hold, might recover 0.2–0.3 s/MB. That
  was judged not worth it: the bus is at its design floor, and the next real
  step is fewer transfers per byte, which is a board change.

Console side: `repro_scan_patches()` became one fused sweep (429 → 274 ms incl.
writes; diff-tested identical to the 4-sweep engine on 3000 synthetic images),
and `cart_rom_load()` checksums each 16 KB chunk in SRAM (132 → 64 ms). The
remaining 544 ms is reading 1 MB back at the video-live SD rate; the ROM
loader's direct-to-PSRAM DMA is not usable under the live Cart UI.

---

## 5. Rules the firmware must never break

### 5.1 Power sequencing

```
power-up:   park every bus pin  ->  [OTG board, CART mode: raise OTG, wait 100 ms]
                                ->  set MODE_SELECT  ->  raise CART_EN
                                                          -> wait 5 ms (soft start)
power-down: [if SRAM was enabled: write 0x00 to 0x0000]  ->  park every bus pin
                                                          ->  drop CART_EN
                                ->  [OTG board: drop OTG, after the rail settle]
```

The boost (`BOARD_HAS_OTG`, fw 1.60) is upstream of the TPS2116, so it comes up
first and goes down last: the cart only ever sees a settled 5 V or none. See
[usb-c-otg.md](usb-c-otg.md), "Cart session".

"Park" = `nRD`, `nWR`, `CS_SRAM` **high** (deasserted), all three latches
**low**, `SHF_CLK` low. Two reasons, both real:

- `nRD` on GPIO4 (pre-v6 boards) has an **internal pull-down at reset**, i.e.
  the ESP wakes up with the read strobe *asserted*. Harmless only because the
  rail is off. Never let the rail come up before the pins are set. On v6 `nRD`
  is GPIO5, whose reset pull-up agrees with it. Since fw 1.59 the ESP drives
  `nRD` only after the first `CART_POWER` names its pin, because on v6 GPIO4
  is the boost's `OTG` enable.
- The '595s and '125 are powered from `CART_VCC`. Driving their inputs while
  their VCC is off is the classic back-powering path. AHCT and LVxT tolerate
  it (no input diode to VCC), but
  parking costs nothing and removes the question. (With the split wiring the
  ESP's MOSI is parked like everything else; `SHF_MISO` is an input, so U5
  driving it while `CART_VCC` is off is U5's business and it is on the always-on
  3V3 rail anyway.)

### 5.2 Always disable cart SRAM before dropping power

An MBC leaves its SRAM write-enabled until told otherwise, and a rail collapsing
under a write-enabled SRAM is exactly how real saves get corrupted. Any code
path that touched `0x0000–0x1FFF` with `0x0A` **must** write `0x00` back before
`CART_EN` goes low — including the abort and error paths. This is the single
easiest way to destroy a user's save file with this feature.

`CART_STATUS`'s `SRAM_OFF` flag is how you check this from the console, and it
reports the **invariant** "SRAM is not write-enabled" — not "a disable write was
issued". The difference matters because it is the field a human reads before
touching the slot: when it only tracked the write, a session that never unlocked
SRAM (a probe, or the whole A/B/C bring-up ladder) reported `SRAM_OFF=0`, which
is indistinguishable from having left a save unlocked. "Never needed locking"
and "forgot to lock" must not look the same. It is kept in step with
`s_sram_enabled` at every site that changes it, including `CART_POKE`'s
assume-the-worst path.

### 5.3 One FatFs owner

Dumps are written by the ESP through the SD lease
([`esp-sd-handover.md`](esp-sd-handover.md)). The RP2350 unmounts before
`SD_TAKE` and the ESP unmounts before ACKing `SD_GIVE`. Both mounted at once is
silent corruption.

---

## 6. Electrical review of the sheet

**F** = fix on the board, **N** = note, no action.

### F1 — the data line was shared, and the '165 fights the ESP on it — **FIXED**

`U5.QH` (pin 9) is tied to the same net the ESP drives as MOSI. **A '165 has no
output enable** — `CE`/`CLK INH` (pin 15, tied low here) inhibits the *clock*,
not the output. `QH` drives that net continuously, forever.

So every time the ESP shifts out an address, two push-pull CMOS drivers are
wired together, disagreeing about half the bits: roughly
3.3 V / (≈30 Ω + ≈40 Ω) ≈ **45 mA of shoot-through**, sustained for the whole
transaction, millions of times per dump. 74LVC's absolute maximum output current
is ±50 mA and the ESP32's pad limit is 40 mA. It is *over* spec, not near it.

**Three-wire SPI does not fix this**, which is the part worth being clear about.
The ESP's 3-wire (sio) mode controls when the ESP *releases* its pad for the
read phase — it works, and it is the right mode for a one-wire bus. But the
contention happens during the **write** phase, while the ESP is legitimately
driving and the '165 is also driving because it has no way not to. No SPI mode
on either side can change that; only the wiring or a series resistor can. The
latch does not help either: `PL` decides when the '165 *captures*, not when it
*drives*.

**Fix taken: split the line**, and it is on the sheet — `SHF_MOSI` goes only to
U6 and U7's `SER`, `SHF_MISO` goes only from `U5.QH` to **ESP GPIO39**. That
gives:

- no contention at all, and no series resistor in the data path;
- ordinary full duplex, no 3-wire mode;
- the pipelined read in §4.5 — one transaction per byte instead of two;
- a MISO on an **input-only pad**, so no firmware bug can ever drive it.

The alternative (330–470 Ω in series with `U5.QH`, keeping the shared wire and
running 3-wire) is still supported by the firmware via `CART_SPLIT_MISO 0`, for
bring-up on an unmodified board. It is slower and it still burns ~8 mA of
shoot-through. The split is what the next revision should route.

### F2 — pins that looked unconnected — **FIXED**

All now tied on the sheet. Kept with the reasoning because the *why* is the part
worth not relearning.

| Pin | Must be | If left floating | Status |
|-----|---------|------------------|--------|
| `U4A` pin 1, `U4B` pin 4, `U4C` pin 10 (`OE`) | **low** (GND) | the buffers never reliably enable — `nRD`/`nWR`/`CS` never reach the cart | tied |
| `U6/U7/U8` pin 10 `SRCLR` | **high** (`CART_VCC`) | shift registers clear at random; address glitches that read like flaky ROM | tied |
| `U5` pin 10 `DS` | either rail | floating CMOS input: excess supply current, occasional oscillation | tied |
| `U4D` pin 12 (`A`) | GND (v6: `nCS_SRAM2`) | unused gate, floating input, same | tied |
| `U4D` pin 13 (`OE`) | `CART_VCC` (v6: GND) | keeps the unused output off | tied |

The reason this was worth raising despite the '125 enables being drawn as
active-low `nOE`: active-low means the
buffer enables when the pin is **driven low**, not that the pin *defaults* to
low. A floating CMOS input sits wherever leakage and coupling put it, usually
near mid-rail, where the input stage is neither a one nor a zero — it can drift,
oscillate, and burn supply current doing it. An unconnected active-low enable is
an *undefined* enable, not an asserted one.

`SRCLR` is the same argument mirrored: it clears the shift register when **low**,
so it has to be tied **high**. That one is still open.

**Why those ties go to `CART_VCC` and not to 3V3:** the rule for a static tie is
the rail that powers *that chip*. U4 and the '595s all run from `CART_VCC`, so
tying one of their inputs to the always-on 3V3 rail would leave it biased at
3.3 V while its own VCC sat at 0 V every time the port is off — exactly the
condition §5.1 parks every other input to avoid, except permanent and beyond
firmware's reach. It would also give less noise margin at 5 V (3.3 V over a
2.0 V threshold, versus the full rail). It works; it just buys nothing.

That is a different case from `SER`/`SRCLK`/`RCLK`/`nRD`/`nWR`, which *must*
cross rails — they arrive at 3.3 V from the ESP into a part running at 5 V, and
handling that is the entire reason these are AHCT on v5 / LVxT on v6 (both
with TTL-level thresholds at 5 V) rather than AHC. Unavoidable cross-rail signals are why the part was chosen; avoidable ones
are worth not creating.

### F3 — the cart-facing logic must be in spec at 3.3 V too

**v5 (history).** `U4`, `U6`, `U7` and `U8` are **AHCT, a 4.5 V–5.5 V family**
(its 2 V–5.5 V sibling AHC has CMOS input thresholds and could not accept 3.3 V
drive at 5 V VCC). Running them from `CART_VCC` means that in accessory mode they
sit at 3.3 V, about 1.2 V below their spec floor. They very probably work — the
die is CMOS and functions down to ~2 V — but it is **unguaranteed silicon
behaviour**, so on v5 A0–A15 were dropped from the accessory port and only the
three '125 buffers were offered.

**v6 decision (2026-10-13): every cart-facing chip on `CART_VCC` becomes TI
LVxT.** LVxT is a single-supply 1.65/1.8 V–5.5 V family whose input thresholds
are lowered for up-translation (VIH = 2.0 V at 5 V, TTL-equivalent; 1.45 V at
3.3 V) and whose inputs tolerate 5.5 V with **only a ground clamp** — no diode
to VCC. That makes the parts in spec at *both* `CART_VCC` levels, and keeps the
property that matters when the port is off: the 3V3 pull-ups on
`nRD`/`nWR`/`CS_SRAM` and anything the ESP leaves high cannot back-power
`CART_VCC` through their inputs (HC/HCT would, via their input clamp diodes —
never substitute those). No firmware change for cart mode. U5 stays a 74LVC165
on 3V3.

| Ref | v5 | v6 | Package |
|-----|----|----|---------|
| U4 | 74AHCT125 | **SN74LV4T125** | PW, TSSOP-14 (RGY VQFN-14 3.5 × 3.5 mm only if tight; no SOIC) |
| U6, U7, U8 | 74AHCT595 | **SN74LV8T595** | PW, TSSOP-16, 5 × 6.4 mm (BQB WQFN 3.5 × 2.5 mm only if tight) |

TSSOP over QFN because these chips are on the circuit most likely to be bodged
again; QFN pads cannot be lifted or tacked.

SN74LV8T595 numbers that matter here (datasheet SCAS994, Mar 2024):

- **Pinout is the standard '595** (QB–QH 1–7, GND 8, QH' 9, SRCLR 10, SRCLK 11,
  RCLK 12, OE 13, SER 14, QA 15, VCC 16) — the static ties in §6 are unchanged.
  The LV4T125's pin table still needs checking against the '125 symbol.
- **fmax 95 MHz worst case at 5 V / 50 pF** (66.5 MHz at 3.3 V). SER setup
  1.8 ns, hold 0. The 20 MHz `SHF_CLK` ceiling has no margin problem.
- **Schmitt-trigger inputs**, and a **power-on reset** that puts the registers
  in a known state *if* VCC starts below 0.3 V and ramps no faster than
  6 µs/V. Firmware still latches `0x0000` after the rail comes up; the POR is
  a bonus, not relied on.
- **RCLK → Q rising edge is slow: tPLH up to 46 ns** at 50 pF (falling 9 ns).
  Irrelevant to dumping — the streamed read spends a whole 16-bit transfer
  (> 800 ns) between `LATCH_ADD` and the next `LATCH_IN` — but it is skew an
  accessory reading A0–A15 must allow for (`accessory-port.md` §4.5).
- **±25 mA recommended per output, ±75 mA absolute max through VCC/GND per
  chip.** Faster, stronger edges than AHCT; the datasheet warns about ringing
  into light loads. Footprints for 22–33 Ω series resistors on A0–A15 are cheap
  insurance if the layout has room.
- **Write-hold (§4.4) needs re-checking.** U6's OE-to-Hi-Z is ~3.5 ns typical
  (9.8/11.9 ns max) versus the ~12 ns assumed for AHCT, so on paper the +7 ns
  of hold can shrink to ~0 once the LV4T125's delay is subtracted. The data
  bus has no other driver during a write, so its capacitance holds the level
  well past the strobe — but do one real SRAM save on v6 before trusting it.

**A0–A15 become 16 accessory outputs on v6** (`accessory-port.md` §4.5). With
U7/U8 in spec at 3.3 V there is no reason left to hide them. What they are and
are not:

- **Output-only, always driven.** U7/U8 `OE` (pin 13) is tied to GND, so an
  accessory must never drive these pins.
- **Updated as one 16-bit word**: the ESP shifts it over SPI3 (the same
  `addr_set()` path dumping uses) and pulses `LATCH_ADD`; all sixteen change on
  that edge, within the tPLH/tPHL skew above. They are static between updates.
  Shifting also clocks U6 and U5, which is harmless: U6 only latches on
  `LATCH_OUT` and its outputs sit on the mux's B side, disconnected in
  accessory mode.
- **ESP-owned**, like `ACC_OUT0/1/2`: the ESP must be awake, and the RP2350
  reaches them over the link (~1 ms).
- **Defined at 0 V** from the moment the port is enabled — firmware latches
  `0x0000` right after the rail comes up.
- **Firmware: not built.** Needs an esp_link command (write the 16-bit word,
  optionally a mask) and a v6 board gate — v5's AHCT parts stay unofficial.

#### Which rail the address drivers sit on: keep them on `CART_VCC`

The alternative — a fixed 5 V supply for U6/U7/U8 so they are always in spec —
is worse, for exactly the reason that they could then never be turned off:

- **In accessory mode they would drive 5 V into a 3.3 V accessory's pins.** The
  only way out is gating their `OE`, which means inverting `MODE_SELECT` into
  another signal (a second Q1) and adding a part to solve a problem that does
  not otherwise exist.
- **With the cart rail off they would drive 5 V into an unpowered cartridge**,
  back-powering it through its input protection diodes. `CART_EN` would stop
  meaning "the connector is dead".

On `CART_VCC` all three states are clean: 5 V while dumping, 3.3 V in
accessory mode, and genuinely unpowered when the port is off. On v5 that cost
a below-spec corner in accessory mode; on v6's LVxT parts it is in spec, which
is what lets A0–A15 become accessory outputs.

Firmware latches `0x0000` immediately after the rail comes up, so the sixteen
pins sit at a defined 0 V rather than at whatever the '595s' storage registers
happened to power up holding.

### 6.1 Bias resistors — the ones that are load-bearing

Some of these already exist; the table is the complete set so the next revision
can be checked against one list.

**On values.** `IOX_ESP_EN` drives the ESP's `EN`/`CHIP_PU`, not a power rail, so
the ESP's pads are always powered and these pull-ups always land on live silicon.
That makes the resistors a leakage-and-noise question, not a back-powering one,
and **100 k works everywhere except where it has to beat an internal pull**:

- The TPS2116's `MODE` and `PR1` leakages are 0.1 µA max, so 100 k develops
  10 mV against thresholds of 0.35 V and 1 V. Either value is fine, and 100 k on
  `PR1` saves ~300 µA whenever the ESP holds it low for accessory mode.
- **`nRD` on GPIO4 is the exception: keep it at 10 k.** GPIO4 resets with an
  internal weak pull-*down* of about 45 k, so the external pull-up fights a
  divider — 10 k gives 2.7 V (a valid AHCT high), 100 k gives 1.0 V, which is
  *below* the 1.6 V threshold and would leave the read strobe asserted. On v6,
  `nRD` is on GPIO5, whose pull-up agrees. Keep the 10 k there anyway: it holds
  the strobe deasserted until fw 1.59 starts driving it.
- `nWR` (GPIO9) and `CS_SRAM` (GPIO10) reset with internal pull-*ups*, which
  agree with the external ones, so 100 k is fine there.
- The two 100 k accessory pulls want to stay weak so an accessory can override
  them through the mux.

| Net | Resistor | Why |
|-----|----------|-----|
| TPS2116 `MODE` (`CART_EN`) | **10–100 k to GND** (R4's 100 k is already on this net) | **The critical one.** GPIO32 has no reset pull, so without this the rail state is undefined whenever the ESP is unpowered, in reset, or being flashed. `MODE` low is shutdown. On v6 `CART_EN` is GPIO12, the MTDI strap: this pull-down also sets the 3.3 V flash, so **nothing on this net may pull up** |
| TPS2116 `PR1` (`MODE_SELECT`) | **10–100 k to 3V3** | `MODE` low + `PR1` low is *auto* mode = **whichever input is higher = 5 V**. The pull-up keeps the shutdown corner. **To 3V3, not 5 V**: a 5 V pull-up sits 5 V on GPIO33 whenever the ESP is not driving it low, and no ESP32 pad is 5 V tolerant — its absolute max is VDD+0.3 |
| `LATCH_ADD`, `LATCH_OUT` | 10 k to GND | idle low = no spurious `RCLK` edge latching garbage onto the address bus before firmware runs. On v6 `LATCH_OUT`'s is **required**: the same net is `ACC_GPIO`, an ESP input all through accessory mode |
| `LATCH_IN` | 10 k to 3V3 (**R3, exists**) | `PL` is active low; high = "not loading" |
| `SHF_CLK` | 10 k to GND | matches SPI mode 0's idle level |
| `nRD`, `nWR`, `CS_SRAM` | **10 k** (`nRD`) / 10–100 k to 3V3 | deasserted by default. `nRD` on GPIO4 (pre-v6) resets with an internal *pull-down*, i.e. the read strobe asserted; the external 10 k beats the ~45 k internal comfortably. On v6 (GPIO5) it agrees with the internal pull-up. `nWR`'s pull-up also holds U6's `OE` high, keeping the data-out register off the bus (v6: `DATA_OE`'s own pull-up does, row below) |
| mux `EN` | 100 k to 3V3 (**R1, exists**) | muxes disabled until `CART_EN` says otherwise |
| `ACC_nINT` (ESP side, GPIO34) | 100 k to 3V3 (**R14/R15 — confirm polarity**) | GPIO34 has **no internal pull available at all**. Put it on the ESP side of the mux, not the connector side: then the pin is defined even with the port disabled, the accessory still gets its pull-up through the mux's 2 Ω, and the cart data bus is unloaded in cart mode. **Active low** |
| `ACC_EN` (ESP side, GPIO13) | 100 k to GND (**R14/R15 — confirm polarity**) | GPIO13 floats until firmware drives it. **Active high**, so low = not enabled, which is where it must sit before firmware runs. v5/mockup only: on v6 this net is `ACC_GPIO`, covered by `LATCH_OUT`'s 10 k |
| v6: `nCS_SRAM2` = `nACC_EN` (GPIO32) | **10 k to 3V3, required** | GPIO32 has no reset pull. High through U4D = GBA /CS2 deselected, GB /RES released, accessory not enabled |
| v6: `DATA_OE` (GPIO27) | **10 k to 3V3, required** | U6 `OE`, active low. High = data-out register off pins 22–29 whenever the ESP is in reset or being flashed |
| `ACC_ID1`/`ACC_ID0` (GPIO36/35) | 100 k to GND — **planned: 100 k to 3V3** | see below |

One caveat on that last row: **GPIO39 is now MISO**, so only GPIO36 (cart pin 2)
and GPIO35 (cart pin 31) are accessory inputs, and both are input-only pads with
no internal pulls. Give each a 100 k pull-down so an absent or half-inserted
accessory reads as a stable zero rather than as noise.

**Planned change: make both pull-UPS.** The two pins become accessory ID straps
read with the rail off (accessory-port.md §3.3): an unpowered accessory can only
strap a pin to GND, which a pull-down cannot tell apart from an empty slot.
**The v6 firmware assumes the pull-ups**, and the v6 schematic has them
(confirmed 2026-10-27). On a board with pull-downs still fitted, every slot
would read `0 0`, the battery pack, and the console would never power the slot.

### N1 — the 3.3 V mux passing 5 V is fine (do not "fix" this)

TMUX1574 explicitly supports **beyond-supply operation**: powered at 1.5–5.5 V,
the valid signal range is **0 V to VDD × 2, capped at 5.5 V** (datasheet
SCDS391C §8.3.2). At VDD = 3.3 V that is 0–5.5 V, and `RON` (2 Ω typ / 4.5 Ω
max) is specified across the whole of it. The part also has fail-safe logic
(`SEL`/`EN` drivable regardless of VDD) and powered-off protection to 3.6 V,
which covers the only signals live while the board is off — the 3.3 V I²C bus on
the A side.

It looks wrong. It is right, and it is why this specific part was chosen. Noted
here so nobody "corrects" it in the next revision.

### N2 — mux truth table, for the record

`EN` is active-low (driven by Q1 inverting `CART_EN`), and **`SEL` low = A
side**, `SEL` high = B side. So `MODE_SELECT` high → B → `SHIFT_D*` → cart mode,
which matches §3. `EN` high → all four channels Hi-Z. R4's 100 k gate pull-down
means the muxes are disabled by default at power-on.

### N3 — there is no cart-detect pin, and none is needed

Nothing to add to the board. "Is a cartridge present" is answered by powering up
and **comparing bytes `0x0104–0x0133` against the Nintendo logo**. That is not a
workaround, it is the better test: a detect switch would only tell you something
is mechanically in the slot, whereas the logo check simultaneously proves the
address bus, `nRD`, the mux B path and the 5 V translation. It is bring-up step
C in §9.2 for exactly that reason.

The only thing it cannot distinguish is "no cartridge" from "cartridge that
reads as garbage", and the UI answer to both is the same sentence: *"No
cartridge detected — reseat it and try again."*

### N4 — GPIO32 and GPIO35 are free because the IR hardware came off the board

They were the IR emitter (FET-driven LED, pin high = lit) and the TSOP77438
receiver. With IR moving to a future accessory, both pads are free and the cart
port takes them: `CART_EN` on 32, cart pin 31 on 35.

`esp_link_ir.c` is now **retired but kept** (`ESP_LINK_IR_ENABLE`, default 0):
it compiles to stubs that touch no pins, and re-enabling it fails the build
while its pins still collide with the cart port. The implementation stays in the
tree because everything it learned — the SIR polarity unknown, the parked-low
invariant, the GPIO-matrix reroute — is still true of any UART-driven emitter.

**Correcting something I said earlier: an IR accessory *can* use the ESP's
hardware SIR encoder.** The port's three buffered outputs are plain ESP GPIOs
sitting behind a '125 — the buffer only level-shifts, it does not change where
the signal comes from. So `UART_MODE_IRDA` routed through the GPIO matrix onto
GPIO4/9/10 (GPIO5/9/10 on v6) arrives at cart pins 4/3/5 as a proper SIR waveform, and cart pin 2
(GPIO36) can be that UART's RX — though cart pin 31 (GPIO35) is the better
choice, because GPIO36 has the ESP32 ~80 ns pull-down glitch erratum
(accessory-port.md §4.3). The '125's ~5 ns propagation is nothing against
115200 SIR's ~1.6 µs pulses. One buffered output and one input is exactly the
shape you described, and no bridge chip is needed.

A UART bridge (NXP `SC16IS740/750`, which has an IrDA SIR encoder built in) is
still worth knowing about, but for a different reason: it hangs off the RP2350's
SPI or I²C on the accessory port, so an accessory using one needs **no ESP at
all** and therefore does not hold the co-processor awake. That is a battery
argument, not a capability one.

---

## 7. Talking to a cartridge

### 7.1 Identifying it

Everything comes from the 80-byte header at `0x0100`, read straight out of bank
0 with `CS_SRAM` high:

| Offset | Meaning |
|--------|---------|
| `0x0104–0x0133` | Nintendo logo — 48 fixed bytes. **The presence/sanity test** |
| `0x0134–0x0143` | title (later carts steal `0x013F–0x0142` for a manufacturer code and `0x0143` for the CGB flag) |
| `0x0143` | CGB flag: `0x80` CGB-enhanced, `0xC0` CGB-only → dump as `.gbc` |
| `0x0147` | cartridge type → which MBC |
| `0x0148` | ROM size: `32 KB << n` |
| `0x0149` | RAM size: 0 none, 2 = 8 KB, 3 = 32 KB, 4 = 128 KB, 5 = 64 KB (1 is unused) |
| `0x014D` | header checksum: `x = 0; for b in 0x134..0x14C: x = x - b - 1` |
| `0x014E–0x014F` | global checksum, big-endian, sum of every ROM byte except these two |

The global checksum is what turns "I dumped 2 MB" into "I dumped 2 MB
**correctly**" without a PC in the loop. Compute it while dumping and report it
in `CART_STATUS`; a mismatch means retry, not "your cart is dying".

MBC2 is the annoying exception: its RAM size byte reads 0 but it has 512×4 bits
of internal RAM at `0xA000–0xA1FF`. Special-case it.

### 7.2 Reading the ROM

Bank 0 is `0x0000–0x3FFF` with no setup at all. Every other bank is "write the
bank number to the MBC, then read `0x4000–0x7FFF`". The write differs per MBC
and getting it wrong produces a dump that is *plausible but wrong*, so:

| MBC | Select bank *n* | Notes |
|-----|------------------|-------|
| none | — | 32 KB flat |
| MBC1 | `n & 0x1F` → `0x2000`; `(n >> 5) & 3` → `0x4000`; `0` → `0x6000` | see the hole below |
| MBC2 | `n & 0x0F` → any address in `0x2000–0x3FFF` **with A8 = 1** (use `0x2100`) | A8 low means "RAM enable" instead |
| MBC3 | `n & 0x7F` → `0x2000` | `n = 0` reads as bank 1 |
| MBC5 | `n & 0xFF` → `0x2000`; `(n >> 8) & 1` → `0x3000` | only MBC where bank 0 is selectable at `0x4000` |

**The MBC1 hole.** Writing 0 to the low bank register gives you bank 1, so banks
`0x00/0x20/0x40/0x60` can never appear at `0x4000`. Naively dumping large MBC1
carts silently duplicates bank 0x21 into 0x20's slot and so on. The fix is to
read those four banks from the **`0x0000–0x3FFF`** window in **mode 1**, where
`BANK2` banks the low region: write `1` → `0x6000`, `(n >> 5) & 3` → `0x4000`,
read `0x0000–0x3FFF`, then put mode back to 0.

### 7.3 Reading and writing the save

```
enable :  write 0x0A to 0x0000        (MBC2: A8 must be 0)
bank   :  write bank to 0x4000        (MBC1: mode 1 first, or you only see bank 0)
access :  address 0xA000+offset, CS_SRAM LOW, then the read/write primitive
disable:  write 0x00 to 0x0000        <-- NOT optional, see 5.2
```

`CS_SRAM` low **and** an address in `0xA000–0xBFFF` are both required — the MBC
decodes the address lines too.

### 7.3.1 The MBC3 clock — in v1

Pokémon Gold/Silver/Crystal and friends carry a real-time clock, and a dump
without it plays fine but restarts the in-game clock. That is a subtle enough
failure that people ship it by accident, so it is in v1.

The five registers (seconds, minutes, hours, days-low, days-high) sit behind
**bank selects `0x08–0x0C`**, i.e. they are read and written exactly like SRAM
once selected, behind the same `0x0A` unlock. Two rules:

- **Latch before reading.** The counter free-runs; writing `0x00` then `0x01` to
  `0x6000` copies it into the readable set, so a read cannot catch the seconds
  rolling over halfway through.
- **Halt before writing.** Set bit 6 of the days-high register, write all five,
  then clear it. An un-halted counter can tick between the seconds write and the
  minutes write, which is how a restore lands a minute — or at a rollover, an
  hour — off.

On the card it becomes a **48-byte tail after the RAM**, in the layout every
desktop emulator agrees on: ten 32-bit little-endian registers (the current
five, then the latched five, each value in the word's low byte) followed by a
64-bit unix timestamp. Cartridge type `0x0F` is MBC3+TIMER+BATTERY with **no RAM
at all** — its save is nothing but the clock, which the code handles as a
zero-bank case rather than as "no save".

The timestamp comes down from the RP2350 in the `CART_DUMP_START` payload: the
ESP has no clock of its own and no network in this mode, while the RP2350 owns
the MCP7940N.

**Two consequences on the console side, both dealt with:**

1. `read_cart_ram_file()` in `sd.h` read `f_size(&fil)` bytes into `ram`, which
   is one fixed 32 KB block. A 32 KB save with a 48-byte RTC tail would have
   written 48 bytes past it — a heap smash. It now clamps to the cart's save
   size and to the buffer. (This also protects against any oversized `.sav` from
   any other tool, so it was worth doing regardless.)
2. ~~The emulator never persists the clock.~~ **Fixed 2026-09-11.** It models
   the MBC3 clock (`rtc_real`/`rtc_latched` in `walnut_cgb.h`) and save *states*
   always carried it, but the `.sav` did not: `gb_get_save_size_s()` returns the
   RAM size only and `write_cart_ram_file()` opens `FA_CREATE_ALWAYS`, so the
   first console save truncated any tail away. `sd.h` now reads and writes the
   48-byte tail on cartridge types `0x0F`/`0x10`, in all three save paths
   (load, full write, and the incremental auto-save). Two things that were easy
   to get wrong:

   - The predicate is the **cartridge type**, not `gb->mbc == 3`. The emulator
     ticks `rtc_real` for any MBC3, so keying off that would have appended a
     tail to every ordinary MBC3 save, which desktop emulators read as trailing
     garbage.
   - Type `0x0F` has **no cart RAM at all**, so `save_size == 0` — and all three
     paths took that as "nothing to save" and returned early. Those carts would
     have kept losing their clock even with the tail code in place.

   Loading also adds the real time that passed while the console was off
   (`GB_RTC_APPLY_ELAPSED`, default on), forward only and only when both the
   console RTC and the save's timestamp are known — Gold/Silver punish a clock
   that moves backwards, so an unset RTC skips the correction rather than
   guessing.

### 7.4 What this hardware cannot do

- **Write the MBC3/MBC30 clock.** Its clock-domain crossing is clocked by PHI
  (MBC3 pin 29 = cart pin 2), which is not driven here. ESP fw 1.51-1.55 tried
  every timing and ordering on a Crystal JP: writes landed late, in the wrong
  registers or not at all, and one left the clock halted. FlashGBX refuses clock
  access on these carts without PHI for the same reason. Dumps still READ it —
  the first read after power-up is reliable — and restores leave it alone; the
  console's clock is the game's clock (`cart_app.h`, OUR RTC IS THE CLOCK).
- **MBC7's accelerometer** — it samples on PHI. The console emulates tilt with
  its own IMU, so this costs nothing. The ROM and the EEPROM save do NOT need
  PHI (the EEPROM is bit-banged through the `0xA080` register on the data
  bus), and are supported from ESP fw 1.56.
- **Cameras / TAMA5 / HuC3 exotica** — possible in principle, not planned.
- **GBA cartridges** — not even with the shell off. Needs a board revision;
  §7.6 lists exactly what. **Do not put a bare GBA board in this slot.**
Flashing is **not in this version** but is wanted later — see §7.5 for what it
needs and what already exists.

### 7.5 Flashing cartridges (planned, not v1)

The hardware needs nothing added. A flash cart is programmed through the same
three primitives already implemented — set address, write byte, read byte — plus
the flash chip's own command sequences, which are just writes to ROM space:

- **Unlock/command cycles.** The usual AMD/Fujitsu-style set (`0xAA` → `0xAAA`,
  `0x55` → `0x555`, then the command) reaching the flash through whatever MBC
  the cart uses, so bank switching and flash commands interleave.
- **A target to test against.** Scope note: the priority everywhere else in this
  document is *original* cartridges, and flashing by definition is not — the
  work is only as well-defined as the specific flash cart you pick, since the
  command set, the MBC in front of it and the write-enable routing all vary.
- **Erase, then program.** Sector or chip erase takes hundreds of milliseconds
  to tens of seconds, so the job task needs a poll loop on DQ7/DQ6 toggle rather
  than a fixed delay, and the RP2350 needs a progress state that says "erasing"
  rather than sitting at 0%.
- **Verify.** Non-negotiable: read back and compare, the same way
  `CART_RESTORE` already does for saves.

Two things to watch, both already visible in this design:

- **Data hold on the `WR` rising edge is thin (~7 ns, §4.4)**, because U6's `OE`
  is `nWR`. Save SRAMs specify 0 ns hold and will not care; flash devices are
  the more demanding case, and this is the first thing to suspect if programming
  is flaky when reads are perfect.
- **Some flash carts route write-enable to cart pin 31** (the audio pin) rather
  than pin 3. That pin is an ESP **input** here, so those specific carts cannot
  be programmed without a wiring change. Worth checking against whichever cart
  you intend to support before committing.

Deliberately out of scope even then: anything that writes a cartridge the user
did not ask to be written. `CART_POKE` is a debug tool and must not grow into a
flasher.

### 7.6 GBA cartridges (v5 and the mockup: no; real v6: detection built, dumping not yet)

Assessed 2026-10-02 on the question "can we dump GBA games by just taking the
shell off?". **The shell is the easy part; the bus is the problem.** Nothing
here is a firmware or pin-remap fix on v5 or the mockup. The real v6 board
fixes all five blockers below; §7.6.1 describes how.

**What already lines up.** The GBA edge is the same 32-pin, 1.5 mm pitch as
DMG/CGB (that is how a GBA takes GB carts), so a shell-less GBA PCB makes
contact. With no shell to key it, alignment is by hand — insert only with the
rail off. Pins 3/4/5 are /WR, /RD, /CS on both; on GBA pin 5 is the **ROM**
chip select.

**Pin meanings that change on GBA:**

| Cart pin | DMG/CGB (this board) | GBA |
|----------|----------------------|-----|
| 1 | VCC 5 V | VCC **3.3 V** |
| 5 | /CS (SRAM) | /CS (**ROM**) |
| 6–21 | A0–A15, host drives | **AD0–AD15**: host drives the address, then the cart drives 16-bit data back on the same pins |
| 22–29 | D0–D7, bidirectional | **A16–A23**, host drives for the whole read burst (also D0–D7 for SRAM/Flash saves) |
| 30 | /RES, tied high via R2 | **/CS2** — SRAM/Flash save chip select |
| 31 | VIN (audio) | IRQ |

A GBA ROM read is: put the halfword address on AD0–AD15 + A16–A23, drop /CS
(the ROM latches it), **release AD0–AD15**, then pulse /RD — each pulse returns
the next 16-bit halfword, auto-incrementing within a 128 KB block.

**What blocks it on this board:**

1. **Voltage.** GBA carts are 3.3 V parts; 5 V is out of spec and widely
   reported to kill them. Cart mode is 5 V only, and because `MODE_SELECT` is
   both `PR1` and the mux `SEL` (§3), 3.3 V always comes with the data bus routed
   to the RP2350 rather than the shift registers. A "3.3 V + dumper" state needs
   the rail select split onto its own GPIO. On v5 the AHCT '595s/'125 would then
   run at 3.3 V below spec (F3); v6's LVxT parts are in spec at 3.3 V.
2. **AD0–AD15 must be bidirectional; here they are output-only.** U7/U8 pin 13
   (`OE`) is tied to GND, so the address drivers never let go — when the ROM
   drives data back, all 16 lines are in contention (F1, sixteen bits wide).
   And there is no read path: U5 only sees D0–D7. Fix: put U7/U8 `OE` on a
   control line, and add two 74LVC165s on AD0–AD15 chained into U5's `DS`
   (pin 10, currently tied to GND) so one 24-bit read returns everything.
3. **Pins 22–29 must be driven continuously.** U6's `OE` is `nWR` (§1), so it
   only drives during a write strobe. It needs its own enable.
4. **Pin 30 (/CS2) is tied high through R2.** Fine for ROM dumps and for EEPROM
   saves (those go over the ROM bus). SRAM and Flash saves need it driven — the
   unused U4D gate is the obvious buffer. (v6: done that way, §7.6.1.)
5. **GPIO budget.** That is ~4 new control lines (rail select, U7/U8 `OE`, U6
   `OE`, /CS2) against one free output (GPIO15 — §2.1; GPIO5 is `nRD` on v6). The enables
   only change once per 128 KB block, so a control '595 or an I/O expander is
   fast enough for them. The rail select cannot go there: a shift register on
   `CART_VCC` cannot pick its own rail, so that one must be a real GPIO.

**Why not to experiment on the current board.** Beyond the 5 V rail: any
SRAM-path access asserts pin 5, which on a GBA cart is ROM /CS. The ROM then
drives AD0–AD15 into the always-enabled '595s.

**Dump speed:** auto-increment makes GBA reads cheap. Each halfword is one /RD
pulse and one 24-bit read, with no address re-shift. At roughly today's
~414 KB/s a 32 MB cart is on the order of 80 s. The console emulates GB/GBC
only, so a `.gba` dump is for a PC or another device.

#### 7.6.1 The v6 rail split (as drawn 2026-10-26)

| ESP pin | Net | Does |
|---------|-----|------|
| 13 | `RAIL_SELECT` | → Q4 → TPS2116 `PR1` (R93 pull-up). High = 5 V, low = 3.3 V; OFF = low with `CART_EN` low. Took `ACC_EN`'s pin |
| 33 | `MODE_SELECT` | mux `SEL` **only** now: high = shift registers, low = RP2350 buses |
| 15 | `ADD_OE` | U7/U8 `OE`, **active low**. The strap pull-up idles it **high = address bus released**, so firmware drives it low for every GB access and for the accessory's A0–A15 (R61 removed) |
| 12 | `CART_EN` | moved off GPIO32. TPS2116 `MODE` + Q1 gate, unchanged: **active high**, 10 k pull-down on `MODE`, R4 100 k on Q1's gate. GPIO12 is the MTDI strap, and "rail off" and "3.3 V flash" are the same level, so they agree. `MODE` leaks ≤ 0.1 µA (SLVSFG1A), so nothing on the net pulls up. **Never put a pull-up on this net** |
| 32 | `nCS_SRAM2` | **active low**, **10 k pull-up** to 3V3 → U4D `A` (pin 12) → U4D `Y` → cart pin 30 (GBA /CS2). U4D `OE` (pin 13) → GND. Q5, its gate pull-down and R2 are **removed**: U4D drives pin 30 at the cart's own level, like the other strobes. Above GPIO31, so `GPIO_OUT1` set/clear, never the hot loop. In ACCESSORY mode the same line is the accessory enable, `nACC_EN` (low = enabled) |
| 27 | `DATA_OE` | U6 `OE`, **active low**, **10 k pull-up** = U6 off the bus whenever the ESP is in reset or not yet driving. Replaces U23 |
| 22 | `ACC_GPIO` + `LATCH_OUT` | one pin: the mux takes each one's target out of reach in the other's mode. `ACC_GPIO` is cart pin 22 in accessory mode, **bidirectional**: GPIO22 is an input for the whole accessory session (LATCH_OUT's 10 k pull-down, **required** on v6, holds it low) and LATCH_OUT, an output, in every other mode. The self-test claims it back for its strobes and refuses while an accessory is enabled. The accessory enable moved to pin 30 (`nACC_EN` = the `nCS_SRAM2` line, active low), which freed it |
| 38 | `SPI_nCS` | the fat-pipe slave's CS, moved off GPIO27. 37 is spare |

- **U6's enable:** its own pin, `DATA_OE` (GPIO27), with no gate. Firmware
  drives it low with `nWR` in ONE register write on both edges (`WR_LO()` /
  `WR_HI()`), so on the GB bus U6 drives exactly while `nWR` is low, as the old
  hardwired `OE = nWR` did. For a GBA ROM read it goes low for the burst
  (A16–A23) and high after. `nCS_SRAM2` doesn't gate anything, so an idle GBA
  slot leaves pin 30 deasserted. The trade: "U6 only drives during a write" at
  5 V is now enforced by firmware, not gates.
- **Reserve: the U23 gate gets back one ESP output.** v6 has no spare outputs.
  If a revision ever needs one, put the gate back and free GPIO27:
  - **Hardware:** U23 (SN74LVC1G3208, SOT-23-6) makes U6 `OE` =
    `(RAIL_SELECT OR NOT nCS_SRAM2) AND nWR`. `nCS_SRAM2` is active low now
    (through U4D), so the gate wants /CS2 *asserted* as its "U6 off" term:
    either an inverter in front of that input or a gate with an inverting
    input. `nWR` goes to U6's OE again through the gate, and the 10 k
    `DATA_OE` pull-up goes away.
  - **Behaviour:** at 5 V it reduces to `OE = nWR`, so the "U6 only drives during
    a write" rule is back in hardware. At 3.3 V with /CS2 deasserted, U6 drives
    pins 22–29 continuously (A16–A23 for a GBA ROM read). /CS2 asserted gates
    U6 off and hands those pins to a GBA save chip.
  - **The cost:** to keep U6 off pins 22–29 while idle, GBA mode has to hold
    pin 30 low (`nCS_SRAM2` low): on a GBA cart, /CS2 is selected with no
    strobe; on a GB cart it's /RES, which only resets the mapper. In ACCESSORY
    mode (3.3 V, /CS2 deasserted) U6 drives into the mux's unselected B side
    the whole session.
  - **Firmware:** this was ESP fw 1.61 as first written (commit `8c041ee`,
    `esp_link_cart.c`), when the signal was active-high `CS_SRAM2` on GPIO27
    through Q5. `gba_read_rom()` dropped `CS_SRAM2` for the burst and raised
    it after. `esp_link_cart_power()` raised `CS_SRAM2` before the rail in
    GBA mode and dropped it only after the rail was down. Writes strobed `nWR`
    alone. To revert, restore those two functions from that commit with the
    polarity flipped for `nCS_SRAM2`, make `WR_MASK` `nWR` only, and delete
    `CART_PIN_DATA_OE`.
  - **Where the freed pin can go:** GPIO27 has no strap, so it takes any
    polarity and any pull.
- **AD0–AD15 read path:** U24 (AD0–7) → U25 (AD8–15) → U5's `DS`. One 24-bit
  read returns D7..D0 (U6's own A16–A23 here), AD15..AD8, AD7..AD0. The firmware
  assumes each '165's H input carries its highest bit, as on U5. A
  byte-swapped or mirrored `word0` in the `[esp_link] GBA:` log line on hardware
  means that assumption is wrong.
- **A15 pull-up (10–22 k to `CART_VCC`):** makes the 3.3 V GBA probe safe with a
  GB cart in the slot (accessory-port.md §3.3.1). It is needed only because
  `ADD_OE` can now release the bus.
- **Firmware guard, no hardware interlock (decided):** RAIL_SELECT is never
  raised outside CART mode and is parked low on OFF. Every CART-mode request
  first runs the probe ladder (accessory-port.md §3.3.1), so 5 V never goes on
  unseen.
- **Build:** the ESP image is board-specific because the fat-pipe CS moved:
  the ESP build takes `BOARD_CART_RAIL_SPLIT` from `board_rev.h` (1 for the
  real v6, 0 for everything else), and the console build rebuilds it whenever
  that changes. The console build fails if the embedded image still disagrees, and the ESP refuses any CART_POWER whose
  `PWRF_RAIL_SPLIT` bit disagrees with its build.
- **Status (fw 1.61):** GBA mode, the GBA header probe and the ladder are
  written. Nothing has run on hardware. GBA ROM dumping, ROM size detection and
  GBA saves are **not** written yet. `docs/gba-dumping.md` has the plan: P0
  validates this foundation on the real v6 before any of the rest is built.

---

## 8. Firmware

### 8.1 Where the bytes go

The ESP writes the dump to the SD card **itself**, over the lease from
[`esp-sd-handover.md`](esp-sd-handover.md) — this feature is the reason that
lease was built. The RP2350 never sees the ROM data; it orchestrates and shows
progress.

```
RP2350                                        ESP32
  |  unmount FatFs, Hi-Z SPI pads, assert SD CS
  |------------- SD_TAKE (mode=MOUNT) ---------->|  SPI2 -> master, mount FatFs
  |------------- CART_POWER (mode=CART) -------->|  park pins, 5 V rail up
  |------------- CART_PROBE -------------------->|  read header, check logo
  |<------------ info: title/type/sizes ---------|
  |  show "Pokemon Yellow, MBC5, 1 MB, 32 KB save. Dump?"
  |------------- CART_DUMP_START (ROM|SAV) ----->|  spawn dump task
  |------------- CART_STATUS (every 250 ms) ---->|  done/total/checksum
  |------------- CART_POWER (mode=OFF) --------->|  SRAM disabled, rail down
  |------------- SD_GIVE ----------------------->|  unmount, release bus
  |------------- SPI_RESUME -------------------->|  slave back up
  |  remount FatFs, refresh the ROM list
```

The dump runs in **its own task**, not in the UART handler, so `CART_STATUS`
stays answerable throughout. Same shape as the WiFi transfer session.

Cart I/O is on **SPI3**; the leased SD is on SPI2-as-master. Different
peripherals, no interaction.

### 8.2 Where it lands on the card

Chosen so a dump is immediately *playable*, with no file management:

| What | Path |
|------|------|
| ROM | `/GBC/<TITLE>.gb` or `.gbc` (CGB flag decides) |
| Save | `/GBC/Saves/<TITLE>/save.sav` |

`<TITLE>` is the header title, trailing NULs/spaces trimmed, then run through
**exactly** the sanitiser in `sd.h` (`build_save_path`): `A–Z a–z 0–9 _ -`
survive, everything else becomes `_`. It has to be exactly that function's rule,
because the emulator derives the save folder from the ROM *filename* — if the
two sanitisers ever disagree, dumped saves land in a folder the emulator never
looks in. If the name is empty it becomes `CART`; if it collides, append `_2`,
`_3`, …

**Verified 2026-09-11, and it found a bug.** The two character rules do match.
But the *collision suffix* did not: `dump_rom()` uniquified the ROM filename
into a local buffer and threw the suffix away, so a second dump of the same
cartridge wrote `FOO_2.gbc` while its save still went to `Saves/FOO`. The
console derives `Saves/FOO_2` from that filename, so the new ROM had **no save
at all** — and worse, it had silently overwritten the *first* dump's save on the
way past. Two carts whose titles sanitise alike (or truncate alike at 16 chars)
hit the same path.

The name is now settled **once**, in `job_task()`, by `unique_name()`, which
bumps the suffix until *both* `/GBC/<NAME>.<ext>` and `/GBC/Saves/<NAME>` are
free — so the pair can never disagree no matter which half already exists. It
runs only when a ROM is being written: a **save-only** dump must land in the
existing folder (that is the point of refreshing a save for a ROM already on the
card), and a **restore** reads an existing file, where a suffix would simply
miss.

### 8.3 Link commands (`esp_link_proto.h`, 0x1B–0x23)

| Cmd | Name | Payload → response |
|-----|------|--------------------|
| `0x1B` | `CART_POWER` | `esp_link_cart_power_t` → `int32` |
| `0x1C` | `CART_SELFTEST` | — → `esp_link_cart_selftest_t` |
| `0x1D` | `CART_PROBE` | — → `esp_link_cart_info_t` |
| `0x1E` | `CART_DUMP_START` | `esp_link_cart_dump_t` → `int32` (carries the unix time for an RTC block) |
| `0x1F` | `CART_STATUS` | — → `esp_link_cart_status_t` |
| `0x20` | `CART_ABORT` | — → `int32` |
| `0x21` | `CART_RESTORE` | `esp_link_cart_dump_t` → `int32` (writes `.sav` back) |
| `0x22` | `CART_PEEK` | `esp_link_cart_peek_t` → up to 128 raw bytes |
| `0x23` | `CART_POKE` | `esp_link_cart_poke_t` → `int32` |

`CART_PEEK`/`CART_POKE` are the debug window. On a chip with no console they are
the only way to interrogate an MBC interactively, and they are how every "why is
bank 0x20 wrong" question gets answered. Same reasoning as the SPI/SD stage
flags: assume you are debugging blind, because you are.

### 8.4 Files

| File | Side | Role |
|------|------|------|
| `esp32/components/esp_link_device/esp_link_cart.c/.h` | ESP | pin map, power mux, bus primitives, MBC logic, dump task |
| `esp_link_proto.h` | shared | commands + payload structs above |
| `esp_link.c/.h` | RP2350 | client wrappers — **not yet written**, §9.3 |
| `cart_app.h` | RP2350 | the UI — **written 2026-09-21**, §9.3 |

### 8.5 Waking a deep-sleeping ESP from `ACC_nINT` — possible, not built

Written down 2026-10-12 so the option isn't lost. There's no accessory that
needs it yet, and none of the code below exists.

**Short answer: the hardware supports it.** `ACC_nINT` lands on **GPIO34**,
which on the original ESP32 (our target) is **RTC_GPIO4**, so it can be a
deep-sleep wake source. Its pull-up is the external 100 k on the ESP side of the
mux (§6.1), so the pin still reads idle-high in deep sleep. GPIO34 has no
internal pull to lose anyway.

Five things have to be true for it to work:

1. **Use ext0, not ext1.** On the original ESP32, ext1 applies one mode
   (`ALL_LOW` or `ANY_HIGH`) to every pin in its mask. The planned
   battery-pack wake in `docs/usb-c-otg.md` already uses ext1 on the ID straps
   (GPIO35/36, `ALL_LOW` while on boost). Adding GPIO34 to that mask would only
   wake the ESP when the pack is in **and** the accessory is asserting. ext0 is
   a separate unit, so arm both:
   `esp_sleep_enable_ext0_wakeup(GPIO_NUM_34, 0)`. Cost: ext0 keeps the RTC
   peripheral power domain on in sleep, which adds a few µA. ext1 doesn't need
   it.
2. **Hold the port in accessory mode through sleep.** `ACC_nINT` only reaches
   GPIO34 through the TMUX1574 in accessory mode. Before
   `esp_deep_sleep_start()`, `gpio_hold_en()` these three (four on v6):

   | Pin | Signal | RTC pad | Held at |
   |-----|--------|---------|---------|
   | GPIO32 (v6: GPIO12) | `CART_EN` | RTC_GPIO9 (v6: RTC_GPIO15) | its accessory-mode level |
   | GPIO33 | `MODE_SEL` | RTC_GPIO8 | its accessory-mode level (mind `ESP_LINK_CART_PWRF_PR1_INV`) |
   | GPIO13 | `ACC_EN` | RTC_GPIO14 | high, so the accessory stays enabled |
   | v6: GPIO32 | `nACC_EN` (pin 30) | RTC_GPIO9 | **low**, so the accessory stays enabled. Replaces the GPIO13 row: v6's enable is no longer on pin 22, whose GPIO22 is not an RTC pad |
   | v6: GPIO13 | `RAIL_SELECT` | RTC_GPIO14 | low (3.3 V) |

   All of them are RTC pads, so the holds survive deep sleep. This is the same
   mechanism the USB-C plan uses for GPIO4/GPIO2.
3. **Deep sleep, not powered off.** If the RP2350 cuts the ESP with
   `IOX_ESP_EN` (CHIP_PU low), the holds are lost and nothing can wake it. The
   ESP has to be put into deep sleep and left powered.
4. **The wake is level-triggered.** `accessory-port.md` §5 tells accessory
   makers to hold `ACC_nINT` low until it's acknowledged. If the ESP re-arms
   ext0 while the line is still low, it wakes again straight away, in a loop.
   This is the same trap as the ext1 strap wake. After an
   `ESP_SLEEP_WAKEUP_EXT0` wake, service the accessory, wait for GPIO34 to read
   high, and only then re-arm and sleep. A deep-sleep wake reboots the app, but
   held pins stay held until `gpio_hold_dis()`. So `app_main` should check the
   wake cause first and take a fast path that doesn't re-initialise the
   held pins.
5. **Tell the RP2350 with the existing doorbell.** After boot, the ESP's GPIO0
   (the boot strap, wired to IOX P16 = `IOX_ESP_BOOT`) is the ESP→RP2350 event
   line. Flashing doesn't need it once the RP2350 has called
   `esp_event_line_enable()`. On the ESP side, `esp_link_event_signal()`
   toggles it. That trips the IOX nINT, the RP2350 latches
   `g_esp_event_pending`, and then it polls the ESP over the link for detail. So
   an accessory wake is: ext0 wakes the ESP → it rings the doorbell → the RP2350
   polls. The doorbell is a generic "go poll", so add an accessory-interrupt
   reason to whatever the RP2350 queries after it rings. Two things to watch
   across deep sleep:
   - **Go to sleep with the line high. No hold is needed.** The line is pulled
     up on the board, so once deep sleep releases the pad it rests high, which
     is also the normal-boot strap level. The catch is the doorbell's toggle
     state. If the ESP's last doorbell left GPIO0 **low**, releasing the pad
     lets it rise, and that edge reads as one more doorbell. Before
     `esp_deep_sleep_start()`, if `s_event_level == 0`, ring once more on
     purpose. The RP2350 polls, finds nothing, and the line is high going into
     sleep. One extra empty poll is harmless.
   - **A wake resets the doorbell's state, and that's fine.** After the reboot,
     `s_event_level` starts at 1 and `s_event_ready` is false. That matches the
     wire as long as the line went to sleep high (above). The lazy init is still
     safe, because the RP2350 left P16 as an input before the sleep.

If this gets built, update `accessory-port.md` §5, which currently says an
accessory that uses `ACC_nINT` keeps the ESP awake.

---

## 9. Plan

### 9.1 Before the boards arrive — done

- [x] This document and `accessory-port.md`
- [x] Link commands + payload structs (`esp_link_proto.h`, 0x1B–0x23)
- [x] ESP-side driver: power mux, bus primitives, pipelined block read,
      self-test, header probe, MBC1/2/3/5 banking, MBC3 clock, dump task,
      save restore with verify, peek/poke
- [x] Console-side: clamp `read_cart_ram_file()` so an RTC tail cannot overrun
      the 32 KB cart-RAM block
- [ ] Board changes: split-MISO wire (F1), the no-connects (F2), the bias
      resistors (§6.1)

### 9.1.1 The board arriving this week is the PRE-respin one

Worth being explicit about, because the schematic and the fabricated board are
now two different revisions. **The respun sheet has every item in §6 and §6.1
built in** — split MISO, all the static ties, and the full bias set. The boards
already in fab were made from the sheet before that, so bring-up on *those*
still needs the bodges below. None are hard; the first two are the ones that
stop it working at all. (If you re-order from the respun sheet, skip this whole
table.)

| # | Bodge | Why |
|---|-------|-----|
| 1 | **`MODE`→GND and `PR1`→3V3, 10–100 k** | §6.1. Without them the rail is undefined whenever the ESP is not driving, and the `PR1`-low corner is *5 V* |
| 2 | **Split MISO**: cut `U5` pin 9 out of the MOSI net, wire it to ESP GPIO39 | F1. *Or* leave the net alone, drop **330–470 Ω** into the same cut, and build with `idf.py -DCART_SPLIT_MISO=0` — slower and still ~8 mA of shoot-through, but no new wire |
| 3 | `SRCLR` (pin 10) on U6/U7/U8 → `CART_VCC`, if not already | F2 — meter first |
| 4 | `U5` pin 10 `DS` → GND; `U4D` pin 12 → GND, pin 13 → `CART_VCC` | F2 — floating inputs, meter first |
| 5 | 10 k pull-downs on `LATCH_ADD`/`LATCH_OUT`/`SHF_CLK`, 10 k pull-ups on `nRD`/`nWR`/`CS_SRAM` | §6.1. Nice-to-have on a bodge board: firmware parks all of these before the rail comes up, so they matter for the window before firmware runs |
| 6 | 100 k on `ACC_nINT` (→3V3) and `ACC_EN` (→GND), ESP side | §6.1. Only needed when there is an accessory to test |

So: yes, bring-up can start the day the boards land, and steps A–E of the ladder
below only need bodges 1–4. The respin is what makes it a product rather than a
prototype.

### 9.1.2 Before you plug anything in: rebuild the ESP

The console embeds the ESP image and flashes it over UART, gated on version. The
cart work changed the **protocol on both sides**, so the two must be rebuilt
together:

```
cd esp32/esp-link
idf.py build
```

then rebuild the RP2350 firmware, which embeds the result. (In the 1.31 days
the version was passed as `-DESP_LINK_FW_MAJOR=1 -DESP_LINK_FW_MINOR=31`; it
now comes from `esp_link_version.h`.)

This is not optional housekeeping. `esp_link_cart_status_t` grew a `crc32`
field, so a **1.30 ESP answers `CART_STATUS` with 20 bytes where this side now
requires 24** — every status poll returns false and a dump looks like a dead
link. The version bump to `ESP_LINK_FW_EXPECTED_MINOR 31` is what forces the
reflash; without it the console sees "1.30 == 1.30, up to date" and happily runs
the old image against the new protocol.

**The failure mode when you skip it used to be a boot loop, and it is now
caught.** The version gate compared the ESP's reported version against
`ESP_LINK_FW_EXPECTED_MINOR` and never against the image it was about to flash,
so a stale embedded image meant: flash 1.30 → reboot to verify (which reboots
the *console*) → read 1.30 → flash again, forever, never reaching the rest of
`main()` where the bring-up tests live. Two changes close it:

- CMake stamps the embedded app's real version into
  `esp_link_testapp_image.h` (since 2026-12-03 read from the image's own app
  description, which the ESP build sets from `esp_link_version.h`; before that
  from the ESP build's `CMakeCache.txt`). `esp_link.c` refuses to
  flash an image older than it requires and prints what to rebuild instead.
  `ESP_LINK_ALLOW_DOWNGRADE` still bypasses this — flashing something older on
  purpose is that flag's entire job.
- The `.bin` files are listed in `CMAKE_CONFIGURE_DEPENDS`, so `ninja` re-runs
  cmake when one changes. Previously the arrays were embedded at **configure
  time only**, so `idf.py build` followed by `ninja` silently re-embedded the
  *old* image — which is exactly how the tree ended up shipping a 1.30 array
  against a 1.31 requirement.

Note also that `idf.py -D<VAR>` writes to the ESP's `CMakeCache.txt` and
**persists across later builds**, so pass every feature flag explicitly each
time (`-DESP_LINK_SPI_SLAVE_ENABLE=1`) rather than trusting a bare
`idf.py build`.

### 9.2 Bring-up ladder, in order

Each step proves one thing and only needs the previous to have passed. Steps A
and B need **no cartridge**; do them with the slot empty.

> **Unplug any accessory first.** Step A drives the slot to CART mode, which is
> 5 V on `CART_VCC`, and the accessory port is the *same physical connector*
> (§3) published to third parties as a 3.3 V port (`accessory-port.md`). This
> applies to the whole of `ESP_CART_BRINGUP_TEST`, not just to the cartridge
> probe in step C.

| # | Test | Proves | How you know |
|---|------|--------|--------------|
| A | `CART_POWER` OFF/ACCESSORY/CART, meter on `TP3V3`/`TP5V1`/`TPGND1` | TPS2116 wiring and the bias resistors | `CART_VCC` reads 0 V / 3.3 V / 5.0 V — **and 0 V with the ESP held in reset**, which is the `MODE` pull-down doing its job |
| B | `CART_SELFTEST` in **accessory** mode | the whole serial path, with nothing plugged in | U6 drives `SHIFT_D*`, U5 reads it back — SPI, clock, both latches, both data registers. Works because the mux is on the A side, so U6's outputs never reach the connector |
| C | `CART_PROBE` with a cart in | address bus, `nRD`, mux B path, 5 V translation | Nintendo logo matches and the header checksum recomputes |
| D | `CART_DUMP_START` ROM | banking (and the MBC1 hole, on a large MBC1 cart) | global checksum equals the header's |
| E | `CART_DUMP_START` SAV | `CS_SRAM`, the SRAM unlock, and the clock | the `.sav` opens in the emulator with your real save; on an MBC3 cart the file is 48 bytes longer than the RAM |
| F | `CART_RESTORE` to a **junk cart** | write path, hold timing (§4.4) | verify pass, byte-identical read-back — **PASSED 2026-09-21**, both as a round trip and with different content |
| G | `CART_RESTORE` of an emulator-written `.sav` | the round trip | a real Game Boy sees the save — blocked on the GBA SP |

Step B is the one worth appreciating: because `MODE_SELECT` routes the data bus
away from the connector in accessory mode, the entire shift-register path can be
loopback-tested **while the cart pins are electrically elsewhere**. The address
is parked at `0x2000` — a bank register — while it runs, so that even with a
cartridge accidentally left in the slot the worst case is a harmless bank
select.

Tuning belongs after D: walk `settle_us`/`access_us` down (§4.5) and re-run D
each time, using the global checksum as pass/fail. Raise `clock_hz` the same way.
All three are reachable from the console build as `ESP_CART_SETTLE_US`,
`ESP_CART_ACCESS_US` and `ESP_CART_CLOCK_HZ` (`settings_esp_link.h`, 0 = let the
ESP choose 2 µs / 2 µs / 8 MHz); the bring-up test passes them on every
`CART_POWER`. They are runtime fields on the wire precisely so that walking them
costs no firmware bump on either chip — which only helps if a caller actually
sends them, so don't hardcode zeros in `cart_app.h` either. (It does not: `cart_sess_open()` passes all three through.)

**The ladder is strictly ordered, and the test enforces it.** Step C is skipped
when step B did not pass: a cartridge read goes over the very data registers
step B just showed to be broken, so it would produce a second, derived failure
that buries the real one — and put 5 V on a cartridge to learn nothing.

**What is automated.** `esp_link_cart_bringup_test()` covers **A, B and C** —
they are pure link commands and need neither FatFs nor the display, which is why
they live in `esp_link.c`. **D through G** are `esp_link_cart_dump_test()` and
`esp_link_cart_restore_test()` in `sd_handover.h`, which is where they belong
because unlike A/B/C they need the SD lease (unmount →
`esp_link_sd_take_mode(MOUNT)` → cart job → `esp_link_sd_give()` → remount) and
therefore FatFs and the SD driver.

> **A, B and C PASSED ON HARDWARE 2026-09-17**, first power-up, on a v5 console
> bodged to look like a v6. Step B: 16 patterns, 0 mismatches. Step C: logo
> byte-perfect, `hdr_cksum 0x96 == calc 0x96`. The rails metered 0 V / 3.3 V /
> 5.0 V, **and 0 V with the ESP held in reset** — so the `MODE` pull-down is
> confirmed and `ESP_CART_RAIL_DWELL_MS` is back to 0.

#### Why D/E verify from *our* filesystem, and why one job

The dump is verified after the lease comes back, by recomputing the CRC32 from
the file on the card — not by trusting the CRC the ESP reports. The ESP's number
only proves it read the cartridge; recomputing it from the card proves the bytes
**landed**, which is what a dump is for. Both are printed, so a disagreement
localises the fault to the write side in one line.

**ROM and save go out as ONE job** (`WHAT_ROM | WHAT_SAV`), and that is
load-bearing rather than tidiness. The ESP settles the unique name once, and
only when a ROM is being written; a separate save-only job takes the name it is
given verbatim, so a ROM that bumped to `FOO_2` would leave its save in
`Saves/FOO`. That is exactly the orphaned-save bug §8.2 already fixed once.

#### Step D's verdict is ordered by evidence strength

Measured on real hardware: **the header's global checksum cannot be trusted on a
repro.** Two different repro carts — Pokémon Red and Pokémon Yellow, different
titles, different header checksums (`0x20` vs `0x96`), different ROM sizes —
both reported `global=0x04C7`, which no two real games would. Repro flashing
tools evidently patch the field to a constant, and the console never checks it,
so nothing catches it. A patched header also changes the ROM's CRC32, so such a
cart matches nothing in `cart_name_db.h` either.

So the test ranks its evidence and only fails on the unambiguous case:

| Order | Evidence | Verdict |
|-------|----------|---------|
| 1 | ESP's CRC32 ≠ the card's | **FAIL** — the write corrupted it; the read was fine |
| 2 | Size ≠ the header's `rom_bytes` | **FAIL** |
| 3 | CRC32 matches No-Intro | **PASS** — byte-identical to the canonical release |
| 4 | Global checksum matches the header | **PASS** |
| 5 | Top half mirrors the bottom | **PASS** — repro on an oversized chip, not a banking fault |
| 6 | none of the above | **PASS (repro)** — trusted and labelled |

Case 6 is the one that matters on a shelf of repros. An earlier draft of this
test called it a read fault, which would have condemned a perfectly good dump of
the Red cart: its size code `0x05` is correct so there is no mirroring to find,
and its header checksum is junk, so every independent check simply has nothing
to say. Reporting a good dump as a bus fault is worse than reporting nothing.

**Settled policy: case 6 is a PASS, and the cart is labelled a repro.** Landing
there is not a symptom, it is a *signature* — repro flashing tools patch the
header, and patching the header invalidates both the global checksum and the
ROM's CRC32 at once, so neither check can confirm a dump that is in fact
perfect. Those two failing *together*, on a cart whose header checksum itself
still validates, is what a reproduction cartridge looks like.

So the dump is trusted. Repros are a small minority of what anyone dumps, and
making that minority pay a second full read to learn nothing new is the wrong
default — while telling them their good dump is "inconclusive" is just alarming.
**`cart_app.h` surfaces this as a quiet `(repro)` tag beside the title,
not as a warning.**

`ESP_CART_DUMP_REPEAT=1` remains available and is off by default. It reads the
ROM a second time inside the same lease and compares CRC32s; two reads agreeing
is the only proof available for a cartridge no database knows. Turn it on when a
*specific* cart is suspected of reading badly, not as routine practice.

#### F/G is a round trip, not a one-way write

> **The phased plan for actually running F/G — and for the clock — is
> `docs/cart-saves-rtc.md`** (2026-09-21). It sequences the write path behind a
> junk cart, keeps the irreplaceable cartridge until last, and names the gate
> for each phase. Written once a Japanese Pokémon Crystal (type `0x10`, the
> first real cart *and* the first with an RTC) and a GBA SP were on the way.

Step F as sketched above ("restore to a junk cart") silently assumed a save file
already existed. The harness instead dumps the cartridge's **current** save and
restores *that same file* back onto it: the write path — SRAM unlock, `/WR`
timing, hold times, the lock again — is exercised in full while the bytes being
written are the bytes already there, so a cart that survives is unchanged by it.
Step G (restoring a save some other machine wrote) is the same path with
`ESP_CART_RESTORE_SRC` pointed elsewhere, and is the genuinely destructive one.

The comparison covers the RAM only. The 48-byte MBC3 RTC tail carries a
timestamp stamped at dump time, so it differs between the backup and the
read-back **by design**; comparing it would fail every MBC3 cart for a reason
that is not a fault.

> **PASSED ON HARDWARE 2026-09-21** on the Pokémon Red repro, at default timing
> (`SETTLE_US`/`ACCESS_US`/`CLOCK_HZ` all still 0). Both halves, because the
> round trip alone is not sufficient:
>
> - **Round trip** (`ESP_CART_RESTORE_SRC ""`), two boots, both `Step F PASS`.
> - **Different content** (`SRC "POKEMON_RED_MUT"`, 16 flips spread across all
>   four 8 KB banks), `Step F PASS` — comparing the *source* against the
>   read-back, so the planted bytes are provably on the cartridge.
>
> **The second one is not redundant, and the reason is structural.** A round
> trip writes the bytes the cart already holds. If `/WR` never asserted — dead
> strobe, mux on the wrong side, hold time too short to latch — the cart still
> holds exactly those bytes, the read-back matches, and **F passes having
> written nothing.** A no-op write path is indistinguishable from a working one
> under a round trip. Only different content can prove causation. Do both, in
> that order: the round trip is the safety net that discovers a catastrophically
> wrong bus while writing bytes that were already there.
>
> Watch the log line, not just the verdict. `Step F/G: restoring Saves/<N>/...`
> carries the suffix `(round trip — same bytes back)` **only** in round-trip
> mode; if it appears when you meant to test different content, the source
> folder did not take and the PASS proves nothing new.
>
> Two ways this leaves a loaded gun on the SD card, both from the same cause —
> a save-only dump takes its name **verbatim**, because the ESP's uniquifier
> only runs for ROMs, so every run re-dumps the cart over the same `<N>_BAK`:
>
> - After a *failed* write, re-running overwrites the good backup with the
>   damaged save — and this harness's own "restore from the backup" advice then
>   names a file that no longer holds the original.
> - After a *successful* different-content write, `<N>_BAK` holds the **mutated**
>   save under a name that reads like a good one. Putting the cart back must
>   therefore restore from a separate untouched folder (`<N>_ORIG`), never from
>   `<N>_BAK` — which would write the mutations straight back and report PASS.

### 9.3 After bring-up

1. ~~RP2350 client wrappers in `esp_link.c` + the `CART_STATUS` poll.~~ **Done**
   — all nine commands wrapped, plus `esp_link_dump_cart_info/status()` for the
   serial console. Gated by `ENABLE_CART_PORT` (see §9.4).
2. ~~A serial bring-up path for ladder steps A/B/C.~~ **Done** —
   `esp_link_cart_bringup_test()` behind `ESP_CART_BRINGUP_TEST`
   (+ `ESP_CART_RAIL_DWELL_MS`, `ESP_CART_PROBE_TEST`). Deliberately ahead of
   the UI: steps A and B happen with a multimeter and an empty slot, which is
   not something a confirm screen can help with. Lives in `esp_link.c`, not
   `sd_handover.h`, because A–C touch neither FatFs nor the display; the dump
   steps D/E do need the SD lease and will join the other handover tests.
   **PASSED ON HARDWARE 2026-09-17.**
3. ~~The D–G lease harness.~~ **Done 2026-09-18** —
   `esp_link_cart_dump_test()` behind `ESP_CART_DUMP_TEST` (D/E, read-only) and
   `esp_link_cart_restore_test()` behind `ESP_CART_RESTORE_TEST` **plus**
   `ESP_CART_RESTORE_I_HAVE_A_JUNK_CART` (F/G, writes to the cartridge), both in
   `sd_handover.h`. See §9.2 for why D/E verify from our own filesystem, why the
   ROM and save go out as one job, and why step D's verdict is ranked rather
   than a single checksum compare. **D/E passed 2026-09-18; F passed
   2026-09-21** (both round trip and different-content — see §9.2). G is blocked
   on the GBA SP.
4. ~~`cart_app.h` — the UI.~~ **Written 2026-09-21**, which closes Track 1 of
   `docs/cart-saves-rtc.md`; not yet exercised on hardware. Probe → confirm
   sheet (title, MBC, sizes) → progress → result, with the canonical rename
   after `sd_give()` + remount. It runs **two sessions per operation** (probe,
   close, sheet, job) so the slot is not left at 5 V and the card is mounted and
   ours while the sheet is up — which is what lets it list restore sources and
   uniquify the backup folder. The full write-up, including where it departs
   from this plan, is in `cart-saves-rtc.md` §P2.

   The persistence change is **two bytes, not a `uint16_t`**: `hidden_apps` sits
   at offset 281, which is odd, so a `uint16_t` there would pad to 282 and every
   existing `system.bin` would stop reading byte 281 as the mask. It is
   `hidden_apps` + `hidden_apps_hi` instead, `sizeof` stays 284, and a
   `_Static_assert` on the offset locks the low byte in place. `APP_CART` is 6
   (beside Transfer), not appended — a deliberate one-boot shift of the saved
   `last_used_app`/hidden bits, taken because nothing has shipped.
5. ~~**Make the emulator round-trip the MBC3 clock** (§7.3.1).~~ **Done
   2026-09-11**, and it needed no `walnut_cgb.h` change at all — `rtc_real`/
   `rtc_latched` are already reachable from `sd.h`, so the whole fix is in the
   three save paths plus a wall-clock hook in `rtc.h`.
6. **Flashing** (§7.5) — planned in **`docs/cart-flashing.md`**, which is a
   self-contained handoff: why, what already works, the JEDEC ID probe to start
   with (read-only, zero risk), the protocol additions needed, and the five open
   questions. Nothing run on hardware.
7. Accessory-side support: nothing exists yet and there is no accessory to test
   against; `accessory-port.md` is the contract we would implement to. The first
   one is likely the IR accessory — see N4 for how it gets a hardware SIR
   encoder over one buffered output and one input.

### 9.3.1 Naming a dump: why CRC32, and not the header

The obvious design is to name a dump from its header, which is readable before
the dump even starts. **It does not work, and this was measured rather than
assumed.** Against a 4350-entry header dump of the No-Intro set, **36% of
releases cannot be told apart by their header at all**: Rev 0 and Rev 1 of a
game normally carry byte-identical headers, and `POKEMON RED` alone maps to two
different releases.

So the key is **CRC32 of the whole ROM**, and the name is therefore not known
until the dump has been read. The flow is: the dumper writes under the
header-derived name, and the console renames afterwards
(`cart_rename_to_canonical()` in `sd.h`) — ROM **and** save folder together, or
the save is orphaned. The compensation is worth having: an exact CRC32 match
also proves the dump is **byte-identical to the canonical release**, which is a
far stronger statement than the header's own checksum, and it tells you which
revision you own.

The table is `inc/cart_name_db.h`, generated by `tools/gen_cart_name_db.py` from
libretro's mirror of the No-Intro DATs: 4820 entries, 207 KB of flash against
13.7 MB free. Names keep region and `(Rev N)` and drop only technical flags
(`(SGB Enhanced)`, `(GB Compatible)`); dropping every parenthetical looked
tidier but collapsed 1382 entries into ambiguity, which for a *dumper* is
exactly backwards. No-Intro is deliberately ASCII, so a short, explicit override
list restores the accents in Pokémon, Astérix and Obélix — both FatFs ends are
configured for UTF-8 filenames, so those survive the round trip. The save folder
is still the sanitised ASCII form, because that is what the console derives from
a ROM's filename.

**Two dead ends, recorded so nobody re-walks them.** `catskull/gb-rom-database`
looks like the header database this would need, but its `header` field was
written with `%X` instead of `%02X` — every byte below `0x10` lost its leading
zero and the field cannot be reparsed — and its `title` splits at 11 characters
even for DMG carts. And there is no name table already in this firmware:
`fixPalette` is the runtime CGB palette array, not a lookup.

### 9.4 The build gate: `BOARD_REV_6`

None of this hardware exists on a v5 board, so it all hangs off one flag in
**`board_rev.h`** — a new header that is dependency-free and included by *both*
`settings.h` and `settings_esp_link.h`. That second include is the point:
`esp_link.c` is its own translation unit and deliberately never includes
`settings.h`, so a board flag defined only there would read 1 in `main.c` and 0
in `esp_link.c` with nothing to warn you. Every board-dependent switch belongs
in `board_rev.h` for that reason.

`BOARD_REV_6` is the master; these are **derived** from it:

| Flag | v5 | v6 | What it controls |
|------|----|----|------------------|
| `ENABLE_ESP` | 0 | 1 | the co-processor link |
| `BOARD_HAS_ACCESSORY` | 0 | 1 | IOX P17 is a chip-select output, not card-detect |
| `BOARD_HAS_IR_LED` | 1 | **0** | the emitter/receiver came off the board |
| `ENABLE_CART_PORT` | 0 | 1 | the cart wrappers, `cart_app.h` and `APP_CART` |

Each derived flag is `#ifndef`-wrapped, so an explicit `-DFLAG=x` still wins.
That is deliberate and load-bearing: it keeps the **bodged v5 prototype** — ESP
fitted by hand, no cart port — buildable as `-DENABLE_ESP=1` with
`BOARD_REV_6` left at 0, which is the board the ESP link was actually validated
on.

Every one of those `#error` guards lives in `settings_esp_link.h` next to the
flag it constrains, **not** at the call site in `main.c`. The call sites sit
inside `#if ESP_LINK_ENABLE`, so a guard placed there is skipped on exactly the
build that needs it most — flipping `ESP_CART_BRINGUP_TEST` on while
`ENABLE_ESP` is still 0 would produce silence rather than a diagnostic. A guard
is only worth having where nothing can conditionally skip it.

One more guard lives at the bottom of that file, and it constrains the tests
rather than the board: **every bring-up test requires `ESP_LINK_BRINGUP_TEST=1`**.
Despite the name that flag is not optional — `esp_link_init()` (IOX_ESP_EN high,
uart1 configured, GPIO0 strap set) is called from exactly one place, inside its
body. With it off the ESP is never powered and the UART never initialised, so
the cart test transmits into nothing and reports "no response" at every step,
which reads exactly like a wiring fault. That is a wasted bench session, so it
fails the build instead.

Three combinations `#error` out, because they describe no board that exists:
cart without ESP (nothing drives the bus), cart without accessory (they are the
same connector — §3), and cart *with* the IR LED (the IR parts were removed to
free GPIO32/35 for `CART_EN` and cart pin 31 — N4). The last one also guards the
console side: `PW_PROBE_TEST` and `ESP_IR_BRINGUP_TEST` now fail the build on a
v6 target rather than silently driving a pin that is wired somewhere else.

### 9.5 Settled

Recorded so they are not relitigated:

- **5 V only for dumping.** That is what a real console does and what repro
  carts are built for; `PR1` keeps sharing `MODE_SELECT`.
- **MBC7: ROM + EEPROM save only** (fw 1.56). Its accelerometer needs cart pin
  2 (PHI), which the accessory port takes; the console's IMU stands in for it.
- **Original cartridges are the target.** Repro/clone tolerance is not a design
  input; flashing (§7.5) is explicitly a later, separate exercise.
- **A0–A15 are accessory outputs on v6 only** (F3, decided 2026-10-13 with the
  LVxT switch). Output-only; v5's AHCT parts keep them unofficial.
- **`ACC_nINT` is active low, `ACC_EN` is active high**, both biased on the ESP
  side so they park inactive before firmware runs (§6.1). On v6 the enable is
  `nACC_EN` on pin 30, active low, parked by `nCS_SRAM2`'s 10 k pull-up, and
  pin 22 is `ACC_GPIO` (§7.6.1).
- **RTC in the `.sav` ships in v1** (§7.3.1).

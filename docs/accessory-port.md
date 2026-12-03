# Accessory port — hardware interface for third-party add-ons

The cartridge slot doubles as a **3.3 V expansion port**. When the console is in
*accessory mode*, the eight data pins are re-muxed away from the cartridge
circuitry and onto the system's SPI and I²C buses, so an accessory plugged into
the game slot can be a real peripheral rather than a fake cartridge.

This document is the contract. If you are building something to plug in here,
everything you are allowed to rely on is below.

> **Status: not yet built or tested.** The port is designed and the firmware
> hooks are being written, but no accessory exists and nothing here has been
> validated on hardware. Numbers marked ⚠ are design intent, not measurements.
> Internal detail lives in [`cart-dumping.md`](cart-dumping.md).
>
> **Planned hardware change (next board revision):** the ID pins (§3.3) move
> from console-side pull-*downs* to pull-*ups*. This document describes the
> pull-up design. On boards still carrying the pull-downs, an open ID pin reads
> 0 and the ID scheme does not work.

---

## 1. The one-paragraph version

You get a **3.3 V rail**, the console's **SPI bus** (with a dedicated chip
select), its **I²C bus**, **3 buffered outputs**, on v6 boards a
**bidirectional GPIO** on pin 22 and **16 latched outputs** on the old address pins,
**2 ID/input pins** that tell the console what you are before it powers
anything, and an **enable out / active-low interrupt in** pair. You do not get a clock, 5 V,
hot-plug, or anything analog. The connector is a standard 32-pin
Game Boy cartridge edge connector, and the console decides — in software —
whether the slot is a cartridge port or an accessory port.

---

## 2. Pinout in accessory mode

| Pin | Cart name | Accessory function | Direction (console's view) | Notes |
|-----|-----------|--------------------|----------------------------|-------|
| 1 | VCC | **+3.3 V** | supply out | switched; off until the console enables the port |
| 2 | PHI | `ACC_ID1` | **in** | ID strap or general input, weak console-side pull-up (§3.3) |
| 3 | /WR | `ACC_OUT1` | out | buffered push-pull |
| 4 | /RD | `ACC_OUT0` | out | buffered push-pull |
| 5 | /CS | `ACC_OUT2` | out | buffered push-pull |
| 6–21 | A0–A15 | `ACC_A0`–`ACC_A15` (**v6 only**) | out | 16 latched push-pull outputs, updated as one word (§4.5). On v5: not part of this interface — do not connect |
| 22 | D0 | `ACC_GPIO` (**v6**) | **bidir** | general-purpose, console input with a 10 kΩ pull-down by default (§4.4). On earlier boards this pin is `ACC_EN`, active high |
| 23 | D1 | `ACC_nINT` | **in** | **active low**, pulled up console-side |
| 24 | D2 | `I2C_SCL` | bidir | system I²C, 400 kHz, **shared** |
| 25 | D3 | `I2C_SDA` | bidir | system I²C, 400 kHz, **shared** |
| 26 | D4 | `SPI_nCS` | out | your chip select, active low |
| 27 | D5 | `SPI_SCK` | out | system SPI, **shared** |
| 28 | D6 | `SPI_MOSI` | out | system SPI, **shared** |
| 29 | D7 | `SPI_MISO` | **in** | system SPI, **shared** — you must Hi-Z it when deselected |
| 30 | /RES | `nACC_EN` (**v6**) | out | **active low** enable, held high (not enabled) until firmware pulls it low (§3.2). Do not drive it. On earlier boards it is pulled up through 10 kΩ and means nothing |
| 31 | VIN | `ACC_ID0` | **in** | ID strap or general input, weak console-side pull-up (§3.3) |
| 32 | GND | GND | — | |

Everything is **3.3 V CMOS**. Nothing on this connector is 5 V tolerant in
accessory mode.

---

## 3. Electrical rules

### 3.1 Power

- Pin 1 is **switched**. It is 0 V (high-impedance, not grounded) until the user
  opens something that enables the port, and it goes back to 0 V afterwards.
  Your accessory must come up cleanly from cold every time and must not latch up
  or back-power the console through any signal pin while pin 1 is at 0 V.
- Rise time is soft-started at roughly 1.3 ms. Do not present more than ~10 µF
  of bulk capacitance or the soft start will look like a fault.
- ⚠ **Current budget: assume 100 mA until we publish a measured figure.** The
  rail is shared with the console's own 3.3 V logic.
- The same pin can be switched to **5 V** — that is what it does for actual
  cartridges. An accessory must be safe if that happens by mistake, or at
  minimum must fail safe rather than fail dangerous. Do not build anything whose
  failure at 5 V is a fire.
- **Recommended (not required) ways to meet that:** parts that are 5 V-tolerant
  on their **supply** pin, not just their I/O — a datasheet's "5 V tolerant"
  almost always means the I/O, and pin 1 is your supply — or feed your board
  from pin 1 through a 3.3 V regulator rated for at least 6 V input, so 5 V by
  mistake never reaches your parts.
  The console probes the slot at **3.3 V** first and identifies accessories
  there (§3.3.1). Pin 1 goes to 5 V only for the last step, a Game Boy header
  read, which an accessory reaches only if it answered neither its ID probe nor
  its straps. The guard is firmware, not hardware, which is why the rule above
  still stands. During that probe pins 3–5 and 6–21 toggle at 3.3 V for a few
  milliseconds before you are enabled (§3.2), so do not treat activity there
  as a command until you are. For the same few milliseconds the console also
  **drives pins 22–29 low** during each read burst, while pin 30 stays high, so
  you stay disabled. Until you are enabled, leave pins 22–29 undriven
  (high-impedance), including `ACC_nINT`.

### 3.2 Inputs, reset and interrupt

`ACC_ID1` (pin 2) and `ACC_ID0` (pin 31) land on input-only pads that have **no
internal pull of any kind**, so the console carries weak (100 kΩ) pull-ups for
them. They do two jobs: before power they are your **ID straps** (§3.3), and
once you are powered either one that you did *not* strap is a general input.
Drive a data input push-pull, or open-drain against the console's pull-up.

**`ACC_nINT` (pin 23) is active low** and weakly pulled up console-side. Pull it
low to get attention and **hold it until you are acknowledged** — see §5 for why
it is not a fast interrupt. Open-drain is the natural fit.

**`nACC_EN` (pin 30) is active LOW and starts high.** The console holds it high
from power-on until firmware deliberately pulls it low, so you are *not* enabled
by default rather than running before the console knows you exist. Treat it as
your enable, your reset-release (it sits where a Game Boy cartridge has /RES, and
low-then-high reads the same way), or ignore it — but never drive it, and do not
come up doing anything irreversible before it goes low. It is driven through a
buffer that runs from pin 1, so it is only defined while pin 1 is powered.

*Earlier boards (v5, and the v6 bench mockup)* put the enable on **pin 22 as
`ACC_EN`, active high**, and leave pin 30 pulled up. An accessory that has to
work on both counts itself enabled when **pin 22 is high OR pin 30 is low**
(and then gives up `ACC_GPIO`); one built for v6 alone needs only pin 30.

If your accessory can leave any input floating — including while it is still in
its own reset — put a pull resistor on your board too. The console's are sized
to be overridden, not to be relied on.

### 3.3 Accessory ID: the straps

The console reads pins 2 and 31 **with the slot unpowered and the mux off**.
They go straight to the co-processor, not through the mux, so this read cannot
energise anything. That is the point: the code decides which power the slot is
allowed to get.

Strap a pin with **10 kΩ to GND (pin 32)**. A strapped pin reads 0; an open pin
reads 1 through the console's pull-up.

| Pin 2 (`ACC_ID1`) | Pin 31 (`ACC_ID0`) | Meaning | Console does |
|---|---|---|---|
| 1 (open) | 1 (open) | Empty slot, a GB/GBC or GBA cartridge, or an accessory identified by probe (the camera) | 3.3 V probe ladder (§3.3.1) |
| 1 | 0 | Probably a GBA cartridge (see the last rule below) | The same ladder, but step 3 (5 V) is skipped |
| 0 | 1 | IR / link-port accessory | 3.3 V, link play and IR features become available |
| 0 | 0 | Battery pack | Never powers the slot; enables the back-feed path |

**The camera has no strap code.** Leave both pins open; the console finds it by
reading the sensor's ID register (§3.3.1). Code `1 0` used to be the camera's
and was given up because a GBA cartridge may read as it.

Rules:

- **Never strap a pin you also use as a data input.** A strap holds the line
  low against the console's pull-up, and a weak driver (an IR receiver
  module's open-collector output, say) cannot lift it back. So an accessory's
  data input goes on whichever ID pin it leaves open. That is the only reason
  the table straps IR on pin 2: it keeps pin 31 free for the receiver (§4.3).
- **A strap is a resistor, not a wire**, so a push-pull output can still drive
  that pin once you are powered if you ever need it to.
- **A strap that does not make contact reads as 1.** Every contact fault moves
  the code toward `1 1`, which is the probe ladder. An accessory with a bad
  strap is still found by its ID probe at 3.3 V if it has one; one with neither
  reaches the ladder's 5 V step.
- **Battery pack: identified by its straps alone (decided — no voltage
  sense).** Losing one of its two straps makes it read as `1 0` or as the IR
  board, and the console would then turn its own 3.3 V rail on into the pack's
  5 V output. That is an accepted risk, so make the pack's straps its most
  reliable contacts. The console's slot power switch (TPS2116) limits the
  damage: its reverse current blocking turns the channel off once the output
  sits 42 mV above the selected input, and in shutdown the output is high
  impedance (datasheet SLVSFG1A §7.3.4, §7.6.1). So a 3.3 V selection into the
  pack's 5 V is blocked rather than fought.
- **Battery pack control line: pin 30 (v6).** The console never powers the
  slot with a pack in, so the data mux stays off and pins 22–29 never reach it.
  Pin 30 does: its buffer runs from pin 1, which the pack itself is driving.
  While the pack outputs, pin 30 is a console-to-pack signal at the **pack's 5 V
  level**, resting high, and the console can hold it through its own deep
  sleep. Two consequences for a pack design:
  - **It must come up outputting by default.** Pin 30 cannot turn it on: with
    the pack's output off, the console's buffer has no power and pin 30 floats.
  - **If pin 30 switches its output off, the pack must latch off** (until it is
    re-inserted or its button is pressed). Its output dropping floats pin 30,
    and a pack that read that as "on" again would cycle.

  What pin 30 low *means* to a pack (stop, change charge current, …) is for the
  pack's design to define; no console firmware drives it yet.
- An unpowered real cartridge sits on the pull-ups too: pin 2 is its PHI input,
  pin 31 is unconnected on almost every GB/GBC cartridge. ~30 µA through a CMOS
  input's protection diode is harmless.
- **On a GBA cartridge pin 31 is /REQ (IRQ), and many carts probably ground
  it.** GBATEK (GBA Cart Backup SRAM/FRAM) says SRAM/FRAM carts make pin 31
  slightly shorter so that pulling the cart fires the Game Pak IRQ first. That
  only works if the cart holds the line low against the GBA's pull-up.
  Homebrew references say it "can be left unconnected or grounded", and a
  ROM-only cart has no need for it. So expect save carts to read `1 0` and
  some carts to read `1 1`. **Not yet measured on our carts.** Nothing depends
  on that: the ladder in §3.3.1 finds a GBA cartridge by its header either way,
  and `1 0` only adds "skip the 5 V step" on top. Meter pin 31 on a real GBA
  cartridge before relying on the hint. A grounded pin 31 draws ~33 µA through
  the console's 100 kΩ pull-up while 3V3 is up.

#### 3.3.1 The probe ladder (codes `1 1` and `1 0`)

The console walks these steps in order and stops at the first one that answers.
The first two run at **3.3 V**:

1. **GBA header (GBA mode, 3.3 V).** Read the first 0xC0 bytes with the GBA
   cartridge protocol. A GBA cartridge needs all three of these: the first 8
   bytes of the Nintendo logo at 0x04, the fixed byte 0x96 at 0xB2, and the
   header complement at 0xBD. The GBA BIOS refuses to boot a cart whose
   complement is wrong. Match → GBA cartridge, stays 3.3 V.
2. **Accessory by ID (accessory mode, 3.3 V).** Power the slot, enable the
   accessory (pin 30 low), and see whether the camera's sensor ACKs its I²C
   address. If a GB cartridge reached this step, pin 30 low is its /RES and only
   resets the mapper; a GBA cartridge that slipped past step 1 sees /CS2 with no
   read or write strobe. Its address must
   not be one in §4.2's taken list. Pins 3, 4 and 5 stay high for the whole
   step, so a cartridge that reaches it sees no read and no write cycle. Its
   ROM never drives the shared I²C or SPI lines, and its mapper never sees I²C
   traffic as a register write that could unlock the save RAM.
3. **GB/GBC header (cart mode, 5 V).** Read 0x0104 for the Nintendo logo.
   Match → GB/GBC cartridge. **Skipped on code `1 0`.**
4. **Nothing answered.** Empty slot. Power off.

**Why the GB read comes last, at 5 V.** A GB cartridge is a 5 V part, so it is
only ever read at 5 V, and an accessory gets a chance to identify itself before
that. On the v6 board the data-out register has its own enable, `DATA_OE` (ESP
GPIO27, cart-dumping.md §7.6.1), so its drive no longer depends on the rail or on
pin 30.

**Step 1 is safe with a GB cartridge inserted** because of a pull-up on
`CART_A15`. While the address bus is released for the GBA read, A15 floats high
and the GB ROM stays deselected, so it never drives pins 22–29 against the
data-out register. Any working GB cartridge must deselect its ROM when A15 is
high, or it would collide with SRAM reads in a real Game Boy. Firmware waits
10 µs after releasing the bus before the first /RD. That is five time constants
of a 47 kΩ pull-up into about 40 pF, so fit **10–22 kΩ** for margin, not 47 kΩ.
Pin 5 also goes low during step 1. On a GB cartridge that is the SRAM select,
but MBC cartridges power up with SRAM disabled.

The data-out register drives pins 22–29 only during the read bursts. Between
them `DATA_OE` is high and pin 30 stays high, so an idle slot has nothing
selected.

**Fallback if GBA detection proves unreliable:** when step 1 does not answer, the
dumping screen asks whether the cartridge is Game Boy / Color or GBA before
running step 3, instead of going to 5 V on its own.

Steps 1 and 3 only read the bus. The flash-chip probe, which writes to it, runs
only after a header matched, so an accessory never receives cartridge write
cycles.

**The ladder needs the v6 GBA rail split** (`RAIL_SELECT`, separate from
`MODE_SELECT`; cart-dumping.md §7.6.1). On a board without it, 3.3 V always
routes the data pins to the console's buses rather than the cartridge logic, so
step 1 cannot run. Such a board reads no straps and keeps the old behaviour:
header probe at 5 V.

**Firmware: written, not yet run on hardware** (ESP fw 1.61, real v6 only:
`BOARD_CART_RAIL_SPLIT`). `esp_link_cart_identify()` in `esp_link.c` runs the
ladder. Every request for 5 V goes through it, from the Cart app, Play
Cartridge, the dump jobs and the bench tests alike. Anything other than "nothing
answered on code `1 1`" keeps 5 V off and reports what it found. Step 2 is
skipped until the camera's address is set (`ACC_CAMERA_I2C_ADDR` in
`settings_esp_link.h`). The strap levels come from `CART_STATUS` as
`ESP_LINK_CART_ACC_PIN_IN0/1`. Those names predate the schematic's: `IN0` is
pin 2 (`ACC_ID1`) and `IN1` is pin 31 (`ACC_ID0`).

**The Camera app is always shown**, not gated on detection. When step 2 does not
find the sensor it says the camera was not detected and asks for it to be
inserted, the same way the alarm reports a missing sound file.

### 3.4 Hot-plug: don't

There is no detect pin and no insertion sequencing. Insert and remove only with
the console powered down or the port disabled. In accessory mode the data pins
are wired to the console's **live I²C bus**; shorting those pins during
insertion can wedge every I²C device on the system, including the IO expander
that reads the buttons.

---

## 4. The shared buses

`SPI_SCK` / `SPI_MOSI` / `SPI_MISO` and `I2C_SCL` / `I2C_SDA` are the console's
own buses, not private links. This is the main constraint on what you can build.

### 4.1 SPI

Shared with the SD card, the display and the ESP32 co-processor.

- Your chip select (pin 26) is asserted only while the console is actually
  talking to you. **Tri-state `SPI_MISO` (pin 29) whenever it is high.** An
  accessory that drives MISO while deselected takes down the SD card, which
  takes down everything.
- You get no say in bus timing. Transfers happen when the console is not busy
  with the display or the card.
- ⚠ Assume ≤ 8 MHz, mode 0, MSB first, until a faster figure is published.

### 4.2 I²C

Shared 400 kHz bus. **These addresses are taken — do not use them:**

| Address | Device |
|---------|--------|
| `0x18` | audio DAC |
| `0x20` | IO expander (buttons, chip selects, power gates) |
| `0x55` | battery monitor |
| `0x6B` | IMU |
| `0x6F` | real-time clock |

Anything else in the 7-bit space is fair game. Prefer a device with selectable
addresses so two accessories can coexist. Do not stretch the clock for long
periods — the console polls its buttons over this bus and a stalled I²C bus is a
frozen console.

### 4.3 Getting a UART (or IR, or anything a peripheral can generate)

`ACC_OUT0/1/2` are not GPIO in the "software toggles a bit" sense. They are
**co-processor pins behind a level-shifting buffer**, which means any peripheral
inside that chip can be routed onto them — a UART, a hardware IrDA SIR encoder,
PWM, a pulse generator — with about 5 ns of buffer delay and no software in the
loop. `ACC_ID1` or `ACC_ID0` (pins 2 / 31) can be that peripheral's input the
same way.

So an accessory needing a serial link, or an IR emitter, does not need to
bit-bang it and does not need a bridge chip: one buffered output plus one input
is a full-duplex UART, IrDA included.

**Use pin 31 (`ACC_ID0`, ESP GPIO35) for that input, not pin 2.** Pin 2 lands on
GPIO36, which an ESP32 hardware erratum pulls low for ~80 ns whenever the ADC
or certain sensor blocks power up, and that has been reported with the radios
active too. A UART receiver can read that as a false start bit. GPIO35 is not
affected. Either pin works electrically; this is the tie-breaker. It does need firmware support on our side,
so talk to us before designing around a specific peripheral.

The alternative worth knowing about is a **SPI/I²C-to-UART bridge** on your own
board (NXP `SC16IS740`/`750` have an IrDA SIR encoder built in). That runs off
the SPI or I²C bus instead, which means it talks to the **main CPU** rather than
the co-processor — so it works without keeping the co-processor awake (§5). For
anything battery-sensitive that is the better trade.

### 4.4 The general-purpose outputs

`ACC_OUT0/1/2` (pins 4, 3, 5) are ordinary buffered push-pull outputs with
individually-timed edges — chip selects, mode straps, an LED, a strobe. They are
driven by the co-processor, so see §5 on latency before designing a protocol
around toggling them.

**`ACC_GPIO` (pin 22, v6 boards only)** is a bidirectional line, freed when the
enable moved to pin 30. It is a co-processor pin reaching the slot through the
data mux (a ~2 Ω analog switch), **not** through the level-shifting buffer, so
it is always 3.3 V and nothing sits between your board and the co-processor.

- **By default the console reads it.** It is an input with a 10 kΩ pull-down for
  the whole accessory session, so it reads 0 until you drive it. Once you are
  enabled you may drive it push-pull, or pull it up open-drain-style (3.3 V
  max). Its level is reported with the other accessory pins (§5 for latency).
- **The console can drive it instead**, as a fourth general-purpose output, but
  only for an accessory that has agreed to that: if both ends drive pin 22, they
  fight. Pick one direction per accessory design.
- **Until you are enabled, leave it undriven** (§3.1). The console's bring-up
  self-test strobes it as a cartridge-register clock, and it refuses to run
  while an accessory is enabled.

> **Status: firmware not built yet** for setting `ACC_OUT0/1/2` or driving
> `ACC_GPIO` from a command; the outputs sit at their parked levels and
> `ACC_GPIO` is input-only for now.

### 4.5 The sixteen latched outputs (v6 boards only)

`ACC_A0`–`ACC_A15` (pins 6–21, the cartridge address lines) are sixteen
**3.3 V push-pull outputs** from a pair of shift registers. Use them for things
that change as a group and not often: an LED bar or matrix row, a parallel
DAC/ladder, mux selects, relay or power-switch enables, mode straps.

- **Output-only, always driven.** Never drive these pins from the accessory —
  that is a short against the console. There is no input path on them.
- **Updated as one 16-bit word.** All sixteen change together on one latch
  edge, then stay static until the next update. Edges are not perfectly
  simultaneous: a rising output can lag a falling one by up to ~45 ns, so if
  you latch them with your own strobe, give them ≥ 1 µs after a change.
- **0 V when the port is enabled**, until the console writes them.
- ⚠ **Drive: ≤ 4 mA per pin, ≤ 30 mA across all sixteen**, and it counts against
  the pin-1 current budget (§3.1). Drive LEDs through resistors, anything bigger
  through a transistor.
- **Latency is the co-processor's** (§5): ~1 ms per update from the main CPU,
  and only while the ESP is awake. Not for bit-banging a bus.
- **v5 boards:** the same pins are electrically there but come from parts
  running below their rated supply in accessory mode (`cart-dumping.md` §6 F3).
  They are not offered; do not connect to them.

> **Status: firmware not built yet.** The hardware is in the v6 design; the
> console-side command to write the word is still to come.

---

## 5. Who is on the other end

Not everything on this connector goes to the same chip, and that changes
latency:

| Signal | Terminates at | Latency |
|--------|---------------|---------|
| `I2C_*`, `SPI_*` | **RP2350** (the main CPU) | direct, microseconds |
| `ACC_OUT0/1/2`, `ACC_GPIO`, `ACC_A0–A15`, `nACC_EN`, `ACC_nINT`, `ACC_ID0/1`, pin 1 | **ESP32 co-processor** | a link round trip, ~1 ms, and only while the ESP is powered |

The ESP32 is **normally powered down** to save battery and is woken only when
something needs it. So:

- An accessory that only speaks SPI or I²C works with the ESP asleep.
- An accessory that needs `ACC_nINT` or the buffered outputs keeps the ESP awake,
  which costs battery life. Design accordingly.
- `ACC_nINT` is **not** a fast interrupt. It is polled/edge-detected on the ESP
  and forwarded over a serial link. Assume milliseconds, not microseconds, and
  hold the line asserted until acknowledged.
- *Possible later, not promised:* the ESP's `ACC_nINT` pin can wake it from
  deep sleep, so a future firmware could let an accessory wake a sleeping ESP
  instead of keeping it awake. Don't design around this yet. See
  [`cart-dumping.md`](cart-dumping.md) §8.5.

---

## 6. What you cannot do

| Not available | Why |
|---------------|-----|
| Cartridge clock (pin 2 as PHI) | reassigned to `ACC_ID1`. This is why the MBC3 cartridge clock is read-only and an MBC7's own accelerometer is unused (its ROM and save still work) |
| The address lines (pins 6–21) on v5 boards, or as **inputs** on any board | §4.5 |
| 5 V | accessory mode selects the 3.3 V rail |
| Analog in/out | no ADC or DAC is routed to this connector |
| Hot-plug | §3.4 |
| Bus mastering | the console is always the SPI and I²C master |
| Being a cartridge *and* an accessory | the mode is chosen in software; a device can only be one at a time |

---

## 7. Checklist before you build

- [ ] ID straps set for your accessory, 10 kΩ to GND, and none on a pin you read data from (§3.3)
- [ ] Recommended: survives 5 V on pin 1 — supply-tolerant parts, or a ≥ 6 V-input 3.3 V regulator (§3.1)
- [ ] Pull resistors on every line you may leave floating (§3.2)
- [ ] `ACC_nINT` treated as **active low**, `nACC_EN` (pin 30) as **active low** — or `ACC_EN` (pin 22) as active high if you also target earlier boards (§3.2)
- [ ] Pin 30 never driven by you (§2); pin 22 driven only once enabled, and only if your design owns its direction (§4.4)
- [ ] Pins 6–21 used only as inputs to your board, v6 only, within the drive limits — or not connected at all (§4.5)
- [ ] `SPI_MISO` tri-states when `SPI_nCS` is high (§4.1)
- [ ] I²C address does not collide (§4.2) and preferably is selectable
- [ ] Cold-start clean, no back-powering while pin 1 is at 0 V (§3.1)
- [ ] Under the current budget (§3.1)
- [ ] Survives 5 V on pin 1 without becoming dangerous (§3.1)
- [ ] Does not need the ESP awake unless it truly does (§5)

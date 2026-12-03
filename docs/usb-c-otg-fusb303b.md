# Pico Pal USB-C OTG and cart 5V plan (FUSB303B version, superseded)

Oct 9, 2026 · @Peter Khouly

> **Superseded by [usb-c-otg.md](usb-c-otg.md).** We dropped the FUSB303B on 2026-10-09: no board space near the HDMI traces, and we don't want automatic CC detection. Kept for the register notes in case a CC controller comes back.

## Overview

The BQ25616J boost turns on when either the FUSB303B ID pin or ESP32 IO5 pulls one shared gate node low. ID covers external USB devices automatically; IO5 covers the cart 5V rail. The RP2350 owns the FUSB303B over I2C, polls it (no INT\_N pin), sets the USB data role, and relays power state to the ESP32.

| Situation | FUSB303B | Boost (OTG pin) | RP2350 USB | 5V comes from |
| --- | --- | --- | --- | --- |
| Idle, nothing attached | Unattached | Off | Off | Nothing |
| Charger or PC attached | Attached.SNK (TYPE.SINK) | Off | Device | External VBUS |
| Keyboard, controller, earbuds (OTG enabled) | Attached.SRC (TYPE.SOURCE), ID low | On via ID | Host | Boost |
| Cart session, nothing attached | Unattached | On via IO5 | Off | Boost |
| Cart session, charger attached | Attached.SNK | Off (IO5 released) | Device | External VBUS |
| System off (3V3 off) | Unpowered, dead-battery Rd | Off | Off | Charger still charges the battery |

Responsibilities:

- **RP2350:** FUSB303B init and polling, the OTG menu setting (port role), USB host/device switching, power-state messages to the ESP32.
- **ESP32:** IO5, the cart bus, the cart-session state machine, gating cart access on power events.
- **BQ25616J:** standalone; charges from VBUS and boosts from the battery when OTG is high.

## Hardware

No external Rd resistors and no PMOS: the FUSB303B provides Rd/Rp on CC, and one NMOS inverts the shared gate node onto OTG.

| Net / pin | Connects to | Notes |
| --- | --- | --- |
| USB-C VBUS | BQ VBUS + VAC (tied), FUSB303B VBUS\_DET, cart 5V rail | VBUS\_DET is 28 V tolerant. TVS on VBUS at the connector. |
| USB-C CC1, CC2 | FUSB303B CC1, CC2 directly | Rd is internal (5.1k), present even unpowered. |
| USB-C D+, D− | RP2350 USB DP/DM | Series resistors per RP2350 hardware guide. |
| BQ D+, D− | No connect | BC1.2 times out to "unknown", so ILIM sets the input limit. |
| BQ ILIM | 330 Ω to GND | 478/330 ≈ 1.45 A (1.39–1.52 A over tolerance). |
| BQ ACDRV | No connect | No external OVP FET. |
| BQ VBUS | 1 µF to GND | Add 10k to GND only if OTG loads ever exceed 700 mA. |
| FUSB303B VDD | 3V3, 0.1 µF to GND | Unpowered when the system is off; that is fine (dead-battery Rd). |
| FUSB303B EN\_N | GND | Absolute max 2.0 V on this pin: never tie it to 3V3. |
| FUSB303B ADDR/ORIENT | 900k to GND | I2C mode, 7-bit address 0x21 (8-bit 0x42). 900k to 3V3 gives 0x31. |
| FUSB303B PORT/DEBUG\_N | 900k to GND | Powers up sink-only; firmware sets DRP over I2C when OTG is enabled. |
| FUSB303B SDA, SCL | RP2350 I2C, 4.7k pull-ups to 3V3 | 400 kHz max. |
| FUSB303B INT\_N | No connect | Firmware polls the latched INTERRUPT registers instead. |
| FUSB303B ID | Gate node | Open-drain; low only when attached as a source. |
| ESP32 IO5 | Gate node | Open-drain in firmware. Strap value high at boot matches its default. |
| Gate node | R1 100k to 3V3; Q1 gate | Idle high. ID or IO5 pulling low enables boost. |
| Q1 source / drain | GND / BQ OTG | Drain pulled up by R2 1M to 3V3. |

Logic: OTG = NOT(gate node), so OTG is high when ID is low or IO5 is low. With 3V3 off, both pull-ups sit at 0 V and OTG stays low. Idle cost is 3.3 µA through R2 while 3V3 is up.

| Ref | Part | Value / notes |
| --- | --- | --- |
| Q1 | 2N7002 or BSS138 | Any logic-level NMOS; drives microamps only. |
| R1 | Resistor | 100k, gate node to 3V3 |
| R2 | Resistor | 1M, OTG to 3V3 |
| R3, R4 | Resistors | 900k, ADDR/ORIENT and PORT/DEBUG\_N to GND |
| R5, R6 | Resistors | 4.7k I2C pull-ups (skip if the bus already has them) |
| R7 | Resistor | 330 Ω, BQ ILIM |

The ID pin's 0.4 V max low level at 4 mA keeps Q1 off. The 3V3 regulator should discharge its output when disabled (or have enough load) so OTG never floats.

## FUSB303B registers

Three writes configure the chip; one 5-byte burst read from 0x11 gets everything the firmware needs. I2C 7-bit address 0x21.

Configuration writes:

| Addr | Register | Value | Bits set |
| --- | --- | --- | --- |
| 0x03 | PORTROLE | 0x42 (OTG off) | ORIENTDEB=1, SNK=1. Sink only. |
| 0x03 | PORTROLE | 0x54 (OTG on) | ORIENTDEB=1, TRY=01 (Try.SNK), DRP=1. Audio accessory off. |
| 0x04 | CONTROL | 0x42 | T\_DRP=01 (70 ms), DRPTOGGLE=00, DCABLE\_EN=0, HOST\_CUR=01 (default USB current), INT\_MASK=0 |
| 0x05 | CONTROL1 | 0x2B | AUTO\_SNK\_TH=01, AUTO\_SNK\_EN=0, ENABLE=1, TCCDEB=011 (150 ms). REMEDY\_EN=0. |

INT\_MASK is cleared even though INT\_N is unconnected, so events latch in INTERRUPT for polling. ENABLE must be set or the chip does nothing in I2C mode. Do not use MANUAL (0x09) FORCE\_SRC or FORCE\_SNK in this design.

Identity check at init:

| Addr | Register | Expect |
| --- | --- | --- |
| 0x01 | DEVICE\_ID | 0x10 |
| 0x02 | DEVICE\_TYPE | 0x03 |

Poll: burst-read 5 bytes from 0x11 (STATUS, STATUS1, TYPE, INTERRUPT, INTERRUPT1). Then write the INTERRUPT and INTERRUPT1 bytes back as read: they are write-1-to-clear, so this clears exactly what was seen.

| Addr | Register | Bit | Name | Use |
| --- | --- | --- | --- | --- |
| 0x11 | STATUS | 6 | VSAFE0V | VBUS\_DET below 0.8 V. Boost or charger is fully off. |
| 0x11 | STATUS | 5:4 | ORIENT | 01 = CC1, 10 = CC2, 11 = fault. Informational. |
| 0x11 | STATUS | 3 | VBUSOK | VBUS valid. Asserts at 3.67–4.48 V after 250–500 µs; drops at 2.9–3.67 V after 10–20 ms. |
| 0x11 | STATUS | 2:1 | BC\_LVL | As sink: 01 default, 10 = 1.5 A, 11 = 3 A advertised. Informational (ILIM is fixed). |
| 0x11 | STATUS | 0 | ATTACH | Something attached; TYPE says what. |
| 0x12 | STATUS1 | 1 | FAULT | CC above the normal Rd range as a sink. Log it. |
| 0x13 | TYPE | 4 | SINK | We are Attached.SNK: external source present. USB device role. |
| 0x13 | TYPE | 3 | SOURCE | We are Attached.SRC: ID is low, boost is on. USB host role. |
| 0x13 | TYPE | 6, 5 | DEBUGSRC, DEBUGSNK | Debug accessory. Treat like SOURCE / SINK respectively. |
| 0x14 | INTERRUPT | 4 | I\_VBUS\_CHG | VBUS crossed a threshold since the last poll. |
| 0x14 | INTERRUPT | 1, 0 | I\_DETACH, I\_ATTACH | Attach events since the last poll, including ones shorter than the poll period. |
| 0x14 | INTERRUPT | 5 | I\_FAULT | CC fault latched. |

Changing PORTROLE sends the chip through ErrorRecovery (25–100 ms), which detaches whatever is attached. Only change it when TYPE is 0 or the user accepts a short charging blip.

## RP2350 firmware

The RP2350 polls the FUSB303B every 50 ms normally and every 10 ms during a cart session, derives power state, switches the USB role, and pushes state to the ESP32.

1. **Init** (after 3V3 is up):
   1. Wait at least 100 ms (tEN) before the first I2C access.
   2. Check DEVICE\_ID = 0x10 and DEVICE\_TYPE = 0x03. On mismatch, log and retry; leave USB off.
   3. Write PORTROLE (0x42 or 0x54 from the saved OTG setting), then CONTROL = 0x42, then CONTROL1 = 0x2B.
   4. Read and write back INTERRUPT and INTERRUPT1 to clear stale flags.
2. **Poll:** burst-read 0x11–0x15, write back 0x14–0x15, update state, act on changes.
3. **Derive state:**
   - `snk_attached` = TYPE.SINK or TYPE.DEBUGSNK
   - `src_attached` = TYPE.SOURCE or TYPE.DEBUGSRC
   - `vbusok` = STATUS.VBUSOK; `vsafe0v` = STATUS.VSAFE0V
   - `ext_vbus` = `snk_attached` or (`vbusok` and not `src_attached` and not `esp_boost`)
   - `esp_boost` comes from the ESP32's BOOST\_ASSERTED / BOOST\_RELEASED messages. The RP2350 cannot see IO5 itself.
   - The `ext_vbus` fallback catches a source with no CC (a broken or non-compliant cable): VBUS present without an attach.
4. **USB role:**
   - `src_attached` rising → start the USB stack in host mode (keyboard, controller, audio).
   - `snk_attached` rising → start it in device mode.
   - Either falling, or I\_DETACH latched → stop the stack.
   - Switch only through a stopped stack. Confirm your TinyUSB version supports deinit; otherwise reset the USB block between roles.
5. **OTG menu setting:** write PORTROLE 0x54 (on) or 0x42 (off) and persist it. Defer the write while a cart session is active.
6. **Messages:** send PWR\_STATE on any change, plus every 20 ms while a cart session is active. Send RELEASE\_NOW immediately when `snk_attached` rises while `esp_boost` is set.

```c
#define FUSB_ADDR   0x21
#define R_PORTROLE  0x03
#define R_CONTROL   0x04
#define R_CONTROL1  0x05
#define R_STATUS    0x11
#define R_INT       0x14

#define PORTROLE_SNK_ONLY   0x42
#define PORTROLE_DRP_TRYSNK 0x54
#define CONTROL_VAL         0x42
#define CONTROL1_VAL        0x2B

typedef struct {
    bool vbusok, vsafe0v, snk_attached, src_attached, fault;
    uint8_t bc_lvl, ints;
} fusb_state_t;

static void fusb_poll(fusb_state_t *s) {
    uint8_t reg = R_STATUS, b[5];
    i2c_write_blocking(i2c0, FUSB_ADDR, &reg, 1, true);
    i2c_read_blocking(i2c0, FUSB_ADDR, b, 5, false);
    uint8_t clr[3] = { R_INT, b[3], b[4] };      // W1C exactly what was seen
    if (b[3] | b[4]) i2c_write_blocking(i2c0, FUSB_ADDR, clr, 3, false);

    s->vsafe0v      = b[0] & 0x40;
    s->vbusok       = b[0] & 0x08;
    s->bc_lvl       = (b[0] >> 1) & 0x03;
    s->fault        = b[1] & 0x02;
    s->snk_attached = b[2] & (0x10 | 0x20);    // SINK | DEBUGSNK
    s->src_attached = b[2] & (0x08 | 0x40);    // SOURCE | DEBUGSRC
    s->ints         = b[3];
}
```

An attach that comes and goes between polls still shows up through I\_ATTACH / I\_DETACH, so treat a latched pair as a detach and re-read state on the next poll.

## ESP32 firmware

The ESP32 holds IO5 low only while a cart session needs boost and no external source is attached, and it never touches the cart bus unless the RP2350 has reported good 5V within the last 100 ms.

IO5 setup (level 0 = boost on):

```c
#define PIN_OTG_N GPIO_NUM_5

void otg_init(void) {
    gpio_set_level(PIN_OTG_N, 1);                 // released before enabling output
    gpio_config_t io = {
        .pin_bit_mask = 1ULL << PIN_OTG_N,
        .mode = GPIO_MODE_INPUT_OUTPUT_OD,        // open-drain, readable
        .pull_up_en = GPIO_PULLUP_DISABLE,        // R1 100k is external
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
    };
    gpio_config(&io);
}
static inline void otg_assert(void)  { gpio_set_level(PIN_OTG_N, 0); }
static inline void otg_release(void) { gpio_set_level(PIN_OTG_N, 1); }
static inline bool node_low(void)    { return gpio_get_level(PIN_OTG_N) == 0; }
```

If `node_low()` reads true while IO5 is released, ID is holding the node: a USB device is attached and boost is already on.

Cart session state machine:

| State | On entry | Leaves when |
| --- | --- | --- |
| IDLE | IO5 released, cart pins high-Z | User starts a dump or save write → REQUEST |
| REQUEST | Send CART\_SESSION\_START | First PWR\_STATE → DECIDE. No reply in 100 ms → abort. |
| DECIDE | Read `ext_vbus` | True → ACTIVE on external 5V. False → `otg_assert()`, send BOOST\_ASSERTED → WAIT\_BOOST. |
| WAIT\_BOOST | Start 300 ms timer | `vbusok` = 1, then 20 ms settle → ACTIVE. Timeout → release 50 ms, retry once, then abort. |
| ACTIVE | Re-init MBC, run one chunk at a time | Chunk done → next chunk. `power_ok` false → PAUSED. All done → END. |
| PAUSED | Gate cart bus (below) | 5V stable 50 ms from either source → ACTIVE, redo the interrupted chunk. 2 s without power → abort. |
| END | RAM disable, gate bus, `otg_release()` | Send BOOST\_RELEASED and CART\_SESSION\_END → IDLE |

`power_ok` goes false on any of: RELEASE\_NOW, PWR\_STATE with `vbusok` = 0, or no PWR\_STATE for 100 ms.

On RELEASE\_NOW, finish the current byte access (microseconds), gate the bus, then `otg_release()` and send BOOST\_RELEASED. A compliant charger waits for VBUS to reach vSafe0V before turning on, so it comes up after the release. When PWR\_STATE later shows `ext_vbus` and `vbusok` for 50 ms, resume on external power. If the charger is unplugged mid-session (`ext_vbus` and `vbusok` fall), go to PAUSED, `otg_assert()`, and resume once boost reports `vbusok`.

Cart bus rules:

- **Gate:** drive /RD, /WR and /CS high, write 0x00 to 0x0000–0x1FFF (MBC RAM disable) while power is still good, then set cart pins to inputs or disable the level-shifter OE so nothing back-powers an unpowered cart.
- **Chunking:** ROM reads in 16 KiB banks (safe to repeat). SRAM writes in 256-byte blocks, each read back and verified; track the last verified block.
- **Resume:** the MBC can lose its bank registers when 5V sags, so rewrite ROM and RAM bank registers and redo the interrupted chunk.
- **RAM enable:** write 0x0A to 0x0000 only for the duration of a save-write block, never across a power transition.

Before asserting boost, require battery voltage of at least 3.4 V if the system reports it. The BQ25616J won't enter boost below 2.9–3.15 V, exits at 2.6–2.9 V, and suspends boost outside about −20 °C to 60 °C on TS.

## Inter-MCU protocol

Six messages over the existing RP2350↔ESP32 link carry everything; the ESP32 fails safe (gate the bus, release IO5) if the RP2350 goes quiet for 100 ms during a session.

| Message | Direction | Payload | When |
| --- | --- | --- | --- |
| CART\_SESSION\_START | ESP32 → RP2350 | none | Start of a dump or save write. RP2350 switches to 10 ms polling and defers PORTROLE changes. |
| BOOST\_ASSERTED | ESP32 → RP2350 | none | Right after IO5 goes low. RP2350 sets `esp_boost`. |
| BOOST\_RELEASED | ESP32 → RP2350 | none | Right after IO5 is released. RP2350 clears `esp_boost`. |
| CART\_SESSION\_END | ESP32 → RP2350 | none | Session finished or aborted. RP2350 returns to 50 ms polling. |
| PWR\_STATE | RP2350 → ESP32 | seq (u8), flags: vbusok, vsafe0v, ext\_vbus, snk\_attached, src\_attached | On any change, and every 20 ms during a session (doubles as heartbeat). |
| RELEASE\_NOW | RP2350 → ESP32 | seq (u8) | `snk_attached` rises while `esp_boost` is set. Send ahead of any queued PWR\_STATE. |

Worst-case reaction to a charger arriving mid-boost is roughly tCCDebounce (150 ms) + one poll (10 ms) + link latency + a byte access. A compliant charger is still waiting for vSafe0V during that time, so the delay costs nothing. Lower TCCDEB to 120 ms (CONTROL1 = 0x28) if you want it shorter.

## Edge cases

Most cases resolve on their own; the two that can briefly put two 5V sources together are a non-compliant charger and a source with no CC, and both are rare.

| Case | What happens | Handling |
| --- | --- | --- |
| Compliant charger plugged in mid-boost | Charger waits for vSafe0V; FUSB303B attaches as sink on our boosted VBUS | RELEASE\_NOW → release → charger turns on → resume on external 5V |
| Non-compliant charger plugged in mid-boost | Charger may turn VBUS on immediately; parallel 5V until release | Same path; overlap ≈ 150–200 ms. BQ boost runs PFM at 50 mA and won't sink much reverse current. Bench-test. |
| Source with no CC (broken cable) arrives mid-boost | No attach, so no RELEASE\_NOW | Undetectable while boosting; accept as rare. Before a session it shows as `vbusok` without attach, so no boost starts. |
| Charger unplugged mid-session | VBUSOK drops after 10–20 ms debounce | PAUSED → `otg_assert()` → resume after boost `vbusok`. Gap ≈ 30 ms enable delay + soft-start. |
| Keyboard attached when a session starts | ID already holds boost on | ESP32 still asserts IO5 (harmless OR), so unplugging the keyboard mid-session doesn't drop 5V. |
| Keyboard plugged in mid-session | FUSB303B may not complete Attached.SRC while VBUS is already high | Expected to attach once the session ends and VBUS decays. Bench-test. |
| ESP32 crash or reset mid-session | IO5 goes high-Z, boost stops unless ID holds it | Cart loses power; MBC RAM was disabled outside write blocks, so saves are protected. |
| ESP32 boot glitches on IO5 | IO5 can toggle during boot | BQ needs OTG held 30 ms before boost starts; short pulses are ignored. Confirm on the scope. |
| System powers off mid-session | 3V3 drops, OTG drops | Same as ESP32 reset. |
| User toggles OTG during a session | PORTROLE change would cause ErrorRecovery | RP2350 defers the write until CART\_SESSION\_END. |
| Boost doesn't come up | Low battery, TS out of range, or a latched boost fault | Release 50 ms (toggling OTG clears boost faults), retry once, then abort with a message. |
| Phone plugged in (dual-role) | Try.SNK makes Pico Pal the sink | Phone charges Pico Pal; RP2350 runs in device mode. |

## Bring-up checklist

Work top to bottom; each step depends on the one above it.

- [ ] With 3V3 off, plug in a C-to-C charger: battery charges (FUSB303B dead-battery Rd), OTG measures 0 V.
- [ ] Power up: after 100 ms, DEVICE\_ID reads 0x10 and DEVICE\_TYPE reads 0x03 at address 0x21.
- [ ] After init, read back PORTROLE 0x42, CONTROL 0x42, CONTROL1 0x2B.
- [ ] Charger attached: TYPE = 0x10 (SINK), STATUS.VBUSOK = 1, BC\_LVL matches the charger, gate node high, OTG low.
- [ ] Laptop C port attached: RP2350 enumerates as a device; charging still works (ILIM 1.45 A, VINDPM backs off on a weak port).
- [ ] OTG on (PORTROLE 0x54), keyboard through an OTG adapter: TYPE.SOURCE = 1, ID low, OTG high, VBUS at 5 V after the \~30 ms enable delay, RP2350 enumerates the keyboard as host.
- [ ] OTG off (PORTROLE 0x42): the same keyboard gets no VBUS.
- [ ] Cart session on battery: IO5 low, OTG high, VBUSOK within the 300 ms window; full ROM dump checksum matches a known-good dump.
- [ ] Scope OTG and VBUS through an ESP32 reset and a 3V3 power-up: no boost start from IO5 boot glitches or the power-up blip.
- [ ] Plug a charger in mid-dump: measure the RELEASE\_NOW-to-release time and any VBUS overlap; dump still verifies.
- [ ] Pull the charger mid-dump: measure the 5V gap; the session pauses, re-inits the MBC, resumes, and verifies.
- [ ] Save write with a forced power interruption: the save is intact and the interrupted block is redone.
- [ ] Idle current with 3V3 up: R2 adds about 3.3 µA; FUSB303B is 5–15 µA depending on sink-only or DRP.
- [ ] Check whether the FUSB303B applies its VBUS discharge path (about 2 kΩ) while our boost drives VBUS; it would add about 2.5 mA.

Sources: [FUSB303B datasheet](https://www.nyang-tech.com/datasheet/1764006964/onsemi/FUSB303TMX.pdf) · [BQ25616/616J datasheet](https://www.ti.com/lit/ds/symlink/bq25616.pdf)

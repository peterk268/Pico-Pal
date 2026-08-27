# Pokéwalker TX-only — handoff brief

Written 2026-08-27. Self-contained: assumes no prior context.

## DECISION 2026-08-27 — SHELVED for a future external accessory

**IR + Pokéwalker is parked.** It will come back as an **external accessory**, not
as anything on the main board, and it will be a while before it is picked up
again. This section is the current truth; everything below it is the research
that stands behind the decision.

**Why an accessory.** Cost and board size, and — the bigger reason — the RX
problem solves itself off-board. Learning the walker's per-device session
constant `V` is what makes TX-only viable (§4), and the honest ways to get `V`
all want a receiver. A receiver on the main board is blocked by an ~0.8 mm height
ceiling and needs an analogue front end; an accessory has no such ceiling. With a
receiver in the accessory the whole fragile TX-only path collapses to "hear one
`0xF8`, decode `V` exactly" — no blind sweep, no unverified 2¹⁶ assumption, no
human-watching-the-LCD oracle, no 20-strike optical tightrope.

**Accessory architecture (decided, for when this resumes):**

- **Smart head.** The hardware IrDA **SIR modem lives inside the accessory**,
  right next to the LED + photodiode. The interconnect (cart slot or a cable)
  carries **only slow, clocked bytes** — I²C or SPI — never the raw 1.6 µs SIR
  pulses. SIR is self-clocked/asynchronous: the pulse *width and position ARE the
  bit*, so connector capacitance/ringing/reflections corrupt it. A clocked bus
  (SPI at 25 MHz already runs on this board's slot) tolerates edge degradation
  because it latches on a clock that travels with the data; async narrow pulses do
  not. Keep the fast, low-margin signal on the accessory PCB.
- **Leading candidate: an I²C→UART bridge with a built-in IrDA SIR
  encoder/decoder** (NXP `SC16IS750`/`SC16IS752` class), driven straight from the
  RP2350 over I²C — no ESP in the IR path at all. The bridge does 3/16-pulse SIR
  both directions in hardware from its own baud clock, so I²C jitter is irrelevant
  (it just shuttles bytes through the 64-byte FIFO). RX comes for free in the same
  chip: photodiode → comparator → bridge UART RX → bytes over I²C, plus one IRQ
  line for "data ready". This also removes the ESP's IR headaches (state lost on
  power-cycle, powered down in sleep/power-save). ⚠️ Verify the exact part has the
  IrDA mode (the 740/750/752 do; cheap bridges often don't), and note NXP supply
  on that family has been spotty. Alternative: a small MCU / second ESP in the
  head — more flexible, more parts.
- **The RP2350's `pokewalker.h` packet stack ports unchanged** onto either
  transport: it already builds framed bytes and hands them to a "dumb modem". Only
  the transmit sink changes from `esp_link_ir_tx()` to an I²C-bridge write.

**On-board IR LED — optional, separate feature.** TV-remote **TX** is pure
transmit, needs no receiver and no accessory, and the existing `IR12-21C` + ESP
RMT (38 kHz carrier) already does it. Range is limited by the ~35 mA drive (near
field fine, across-a-room marginal) and aiming is off the board edge. It was
descoped for focus, not difficulty; it is independent of the walker accessory and
can be re-added cheaply if wanted.

**Code state after shelving (2026-08-27):**
- `pokewalker.h` is **kept in the tree** but no longer compiled: its `main.c`
  include is gated on `ENABLE_ESP && (PW_PROBE_TEST || PW_PROBE_TEST_B)`, and all
  IR flags are 0 (`ESP_IR_BRINGUP_TEST`, `PW_PROBE_TEST`, `PW_PROBE_TEST_B`).
- The ESP-side SIR modem (`esp_link_ir.c`), `ESP_LINK_MAX_PAYLOAD = 128`, and ESP
  fw **1.21** are **left intact and inert** — reverting them would force a needless
  ESP reflash + version churn, and they cost nothing while unused.
- **To resume:** flip a probe flag back to 1 and the whole thing returns exactly
  as it was; or retarget `pw_tx_*` at the accessory's I²C bridge.

---

## 1. The goal and the hard constraint

**Goal:** send a Pokémon *to* a real Pokéwalker from an RP2350 handheld.
Retrieving data *from* the walker is explicitly **out of scope** — the owner
already extracted what they wanted.

**Constraint:** transmit-only. The board has an IR **LED** but no IrDA
receiver, and adding one is the thing we are trying to avoid. Costed options:
`TFBS4650` ≈ $3.50, semi-obsolete, poor availability; a bare photodiode
(`PD12-21B` class) ≈ $0.30. The board's existing `TSOP77438` is a 38 kHz
*remote-control demodulator* and cannot decode IrDA SIR.

## 2. Hardware

| Part | Role | Notes |
|---|---|---|
| `IR12-21C` LED, `DMN2310UW-7` FET, 2×120R ∥ = 60R, ~35 mA, ESP **GPIO32** | TX | Right-angle part — fires out the board **edge**, not its face |
| `TSOP77438` on ESP **GPIO35** | RX (unusable for SIR) | 38 kHz demodulator; min burst 263 µs |

ESP32 co-processor drives the LED via **UART2 in `UART_MODE_IRDA`** (hardware
3/16 SIR pulse shaping). RP2350 builds packets and ships them to the ESP over a
UART link. Measured cost ≈ **3.7 ms per 8-byte packet end-to-end** (≈270/s with
no added gap; 73/s was measured with a deliberate 10 ms gap).

Physical layer is **IrDA SIR, 115200 8N1** — a UART sent as light. Each `0` bit
is a ~1.63 µs optical pulse; `1` is darkness. **No carrier**, which is exactly
why the TSOP cannot demodulate it.

## 3. Protocol (all citations from Dmitry Grinberg's H8 disassembly)

Source: `dmitry.gr/images/pokewalker.zip` → `DISASSEMBLY/DISASSEMBLY.html`, plus
his PalmOS driver `Palm App/Src/comms.c`, which drives a **real** walker.

**Packet:** 8-byte header — `cmd`, `extra`/direction, 2-byte checksum, 4-byte
session id — then optional payload (max 128). **Every byte XOR 0xAA on the
wire.** Checksum is computed over the plaintext packet with the checksum field
zeroed, *before* whitening.

**Checksum** (`commsPrvCrc`): seed `0x0002`; even-index bytes added `<<8`,
odd-index added directly; carries folded end-around; stored **little-endian**
(`crc[0]` = low byte). Our `pw_checksum()` matches this and matches
`picowalker-core` byte-for-byte over 20 000 random packets.

**Connection flow (DS as master, walker as slave):**

1. User presses the walker's button; it emits bare byte `0xFC` ~20× over ~2 s.
2. Master → `0xFA` carrying **its** random 32-bit session half.
3. Walker → `0xF8` carrying **its** half. ← *the byte a TX-only device cannot hear*
4. Both compute `CurrentSessionID = ours XOR theirs` (`ROM:00000C6E‑C7E`).
5. Identity `0x20`→`0x22`, RTC `0x32`/`0x52`, then payload.
6. **There is no "gift Pokémon" command.** A Pokémon is delivered by writing it
   into walker EEPROM with ordinary writes, then sending `0x5A` (walk start).
   `0xC2/0xC4/0xC6` exist in the dispatcher but are *event acknowledgements*
   (`mark_have_event_poke` just sets an EEPROM bit).
7. Disconnect `0x66`/`0xF4`.

**Session enforcement** (`ROM:00000A9A`):
```
cmp.b #0xF8, r3l          ; r3l = command byte
bcc   session_id_checked  ; cmd >= 0xF8 SKIPS the check
cmp.l er1, er0
bne   loc_182E            ; mismatch -> silently ignored
```
Only `0xF8 / 0xFA / 0xFE` bypass it (`0xFC` is not in the dispatcher at all).
Also requires `ourPeerRole >= 3`.

## 4. Why TX-only is *not* obviously hopeless

The walker's session half is **not generated** — it is copied, with no `rand()`
call (`ROM:00000888`):
```
mov.l @RandomSeed, er1
mov.l er1, @SuggestedOurSideSessionId
```
`RandomSeed` is seeded **exactly once, at power-on, from EEPROM `0x153`**
(`ROM:00000378`), and **`0x153` appears once in the entire ROM — nothing ever
writes it.** The LCG is known: `seed = seed*0x19660D + 0x3C6EF35F`
(`ROM:000025D0`).

So the walker's contribution is a **fixed per-device constant `V`**, advanced
only by `rand()` calls since the battery went in. Set our half to 0 and
`CurrentSessionID == V` exactly. **Learn `V` once and every future session is
predictable.**

`rand()` has 18 call sites — wild encounters, item finds, dowsing, PokéRadar —
so `V` only equals the raw EEPROM constant **immediately after a battery
reinsert, before any gameplay**. This is load-bearing.

## 5. Timing rules that govern any blind sweep

TMRW counts phiW = 32.768 kHz → **1 tick = 30.5 µs**.

| Rule | ROM | Value |
|---|---|---|
| Parse gap (silence needed to parse a packet) | `0000093A cmp.w #4,e6` | **122 µs** |
| Give-up timeout (silence ends session) | `00000942 cmp.w #3200,e6` | **97.6 ms** |
| RX overflow → msg 8 | `000008FA cmp.b #0x88,r5l` | 136 unparsed bytes |
| **CRC strikes → abort** | `00000A68 cmp.b #0x14,r0l` | **20, CUMULATIVE** |

**The 20-strike rule is the dominant constraint.** `NumPingsSent` is written in
exactly three places: zeroed at session start (`000008AA`), read (`00000A5E`),
incremented (`00000A64`). **Nothing resets it on a good packet.** Sweeping all
65536 candidates in one session therefore needs **fewer than 20 CRC failures in
65536 packets — a corruption rate under 0.031%.**

**Timeout nuance that is good news:** the timeout is measured from the last byte
*received* and is refreshed **before** validation (`ROM:00000928`), so even an
ignored wrong guess keeps the session alive. **The "walker only stays connected
2 s" worry is wrong** — the 2 s is only the *advertising* window before
connection. Once `role == 3`, the session lives as long as we keep transmitting.
But note the flip side: once `role >= 3`, a **single** 97.6 ms gap ends it
instantly (`ROM:00000958 cmp.b #3,r0l / bcc loc_964`).

## 6. Error message table — the only output channel we have

From Dmitry's header at `ROM:0000728A showCommsErrorMessage`:

```
1 = "No trainer found"                  4 = "No Pokemon held!"
2, 8 = "Cannot connect"                 5 = "Cannot connect to trainer again"
3 = "Cannot complete this Connection"   6 = "Already received this event"
                                        7 = "Could not receive..."
```

**Message 2 is set by BOTH the CRC-strike abort (`00000A6E`) AND the ordinary
end-of-blast timeout (`0000096C`).** Both read "Cannot connect". This ambiguity
caused a false-positive "hit" in our run 1. A genuine `0xF4` session hit exits
via `maybe_shutDownIr_then_performActionAsRequested` with `commsErrorMessageId`
still **0** — i.e. **no error screen at all**.

## 7. What is PROVEN vs ASSUMED

**Proven on hardware:**
- The ESP IR transmit chain emits light (visible on a phone front camera).
- A real walker **receives our bytes** — at 9600/19200/57600, and at 115200 once
  aim/distance were optimised, the walker left "No trainer found".
- Link throughput ≈ 73 packets/s at 10 ms spacing, ≈270/s ungapped.

**NOT proven — and this is the trap we fell into:**
- ⚠️ **That the walker has ever accepted a single CRC-valid packet from us.**
  Test A's oracle is `n_read > 0`, checked *before* the checksum — **garbage
  satisfies it.** "Test A passed, so the transmit chain is validated end to end"
  was too strong a claim and cost several cycles.
- Checksum byte order: two independent implementations agree, but we have never
  confirmed it against real hardware.
- That `V`'s top 16 bits are zero (based on an EEPROM map field at `0x151` we
  could not re-verify; the source 404'd).

**Current status:** a 600-packet / 6 s qualification burst at 10 ms spacing
causes the walker to error out mid-burst. We do **not** know at what packet
count, because the operator answered after the burst ended. That number is the
whole diagnosis:
- abort ≈ **20** → every packet fails CRC → structural bug, optics irrelevant
- abort ≈ **N** → corruption ≈ 20/N → genuinely optical

A control round (deliberately corrupted checksums, must abort at exactly 20) has
been implemented for side-by-side comparison but **not yet run**.

## 8. Open leads, best first

### 8.1 Use the existing TSOP as a bare *activity* detector — free, untested
We do not need to **decode** the walker; we only need to know **whether it
transmitted**. A wrong guess is silently ignored (no emission); a correct
session id + `0x20` makes the walker reply `0x22` with a **104-byte payload =
112 bytes ≈ 10 ms of SIR pulses**.

SIR at 115200 has a bit time of 8.68 µs. A repeating 3-bit pattern produces
pulses every 26 µs = **38.4 kHz — dead centre in the TSOP77438's passband.**
Over a 112-byte reply (1120 bit times) there may well be stretches long enough
to clear the part's 263 µs minimum burst.

**Decisive free experiment:** the walker emits `0xFC` **20 times** whenever the
user presses connect (`ROM:000009B6 jsr irTxByte`) — a guaranteed, repeatable
IR transmission. Point the board at it and watch GPIO35 for *any* edge activity.
If the TSOP produces anything, we have an **automatic, electrical, per-packet
hit detector**, which removes the human oracle, the reaction-time error bars and
the message ambiguity in one move. If it produces nothing, that is a clean
negative and the idea is dead — either way it is cheap and conclusive.

### 8.2 Rule out link stalls before blaming optics — cheap, not yet done
Once `role >= 3`, **one** inter-packet gap over 97.6 ms kills the session, and
that failure is **indistinguishable from a CRC abort**. The RP-side link timeout
on a failed transmit is ~800 ms — a single stall would do it. The probe should
record the **maximum inter-packet gap** and void the round if it exceeds ~90 ms.
Until that instrumentation exists, "the link is too noisy" is not established.

### 8.3 `0xFE` — an unauthenticated EEPROM write primitive
`rxed_0xFE` (`ROM:0000157A`) is **not session-checked** (`0xFE >= 0xF8`). It
requires direction byte 1 and payload length exactly 8, then:
```
jsr get_packet_data_pointer
mov.w e5, r1        ; len = 8
mov.w e5, r0        ; addr = 8      (e5 = 8, set at ROM:000008DE)
jsr eepromWriteData
```
So: **8 bytes written to EEPROM `0x0008` with no session id**, followed by a
`0xFE` reply. Not the seed at `0x153`, so it does not directly break the
session — but it is the only unauthenticated write we have, and what lives at
`0x0008` has not been investigated. Worth a look. **It also requires a valid
CRC**, so a behavioural change from `0xFE` would independently prove our packet
construction is correct.

### 8.4 Link budget — one resistor
Energy per SIR pulse ∝ 1/baud, and the 115200 failure margin was measured at
**under 2×**. The emitter runs ~33 mA through 60R (2×120R ∥) at ~2% duty.
Dropping to ~30R buys 1.5–2× pulse energy, well inside the LED's pulsed rating
and nowhere near the FET's limits. Cheapest possible fix if 8.2 shows the
problem really is optical.

### 8.5 If a receiver becomes unavoidable
A bare photodiode (`PD12-21B`, ≈$0.30, same package family as the fitted LED)
plus a simple front end, **not** the `TFBS4650` at $3.50. But 8.1 should be
tried first — it may make this moot.

## 9. Code map

| File | Contents |
|---|---|
| `pokewalker.h` | Packet layer (`pw_checksum`, `pw_whiten`, `pw_build_packet`, `pw_tx_packet`), EEPROM-write helpers, and the Test A / Test B probes |
| `settings_esp_link.h` | `PW_PROBE_TEST`, `PW_PROBE_TEST_B`, `PW_SWEEP_*`, `PW_LINKCHECK_*`, `ESP_IR_INVERT` (=0, HW-validated) |
| `esp32/components/esp_link_device/esp_link_ir.c` | ESP SIR modem. **Parked-low invariant:** the pad is handed to UART2 only during a transmit and otherwise driven low, via GPIO-matrix rerouting (not OE) — a UART TX idles high and would sit 35 mA through the LED |
| `main.c` ~line 393-420 | Boot-time probe call sites |
| `docs/ir-and-pokewalker.md` | Original plan. ⚠️ Its §0 still claims TX-only is impossible on a 2³² argument — **superseded by §4 above**; that section is stale |

## 10. The single question to answer next

**At what packet count does the walker abort?** Everything else branches off it.
Run the control-vs-real comparison in `pw_probe_b_linkcheck()` with the operator
pressing B *the instant* an error appears — or, better, implement 8.1 first and
delete the human from the loop entirely.

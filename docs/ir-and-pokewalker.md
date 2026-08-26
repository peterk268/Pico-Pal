# GBC Infrared + Pokéwalker

Status: **PLAN ONLY — nothing implemented.** Written 2026-08-26.

Companion to `docs/esp-spi-link.md` (the RP2350↔ESP32 transports) and
`docs/music-navigation.md` (the phased-plan format this follows).

---

## 0. Read this first — the receiver is the whole story

The board has:

| Part | Role | What it can actually do |
|------|------|--------------------------|
| `IR12-21C/TR8` IR LED, FET-driven from ESP **GPIO32**, 2×120R ∥ = 60R, ~35 mA | TX | **Anything.** Bare LED on a GPIO = arbitrary waveform: unmodulated GBC-style pulses, IrDA SIR, 38 kHz remote carrier. |
| `TSOP77438TR` on ESP **GPIO35** (input-only pin) | RX | **38 kHz modulated long-burst remote-control codes only.** |

The TSOP77438 is not a photodiode. Its internal chain is
`PIN diode → AGC → band-pass → demodulator → OUT` (Vishay doc 82466, Rev 2.3,
block diagram p.1). The datasheet numbers that decide this project:

- Series title: *"IR Receiver Modules for **Remote Control** Systems … optimised for **long burst** remote control systems."*
- `TSOP77438W` = 38 kHz, **AGC4**, the column headed *"recommended for long burst codes"*.
- **Minimum input burst `t_pi ≥ 10/f0` = 263 µs** (Fig. 1 test signal).
- Output delay `t_d` = 7/f0 … 13/f0 = **184 – 342 µs**.
- Output width `t_po` = `t_pi ± 4/f0` = **±105 µs of jitter**.
- Fig. 8: for AGC4 the max envelope duty cycle collapses to ~0.1 below 40 cycles/burst.
- Fig. 5: band-pass is ±5 % of f0, 3 dB bandwidth f0/10.

Now compare against what we would need to receive:

| Source | Physical layer | Shortest pulse | TSOP77438 sees it? |
|--------|----------------|----------------|--------------------|
| Real GBC (any IR game) | **Unmodulated** on/off keyed LED | 52 µs | **No.** No carrier at all → band-pass + demodulator reject it outright. |
| Pokéwalker | IrDA **SIR**, 115200 8N1, 3/16 pulses | **1.6 µs** | **No.** 160× under the minimum burst, no carrier. |
| TV remote (NEC/RC5/…) | 38 kHz bursts, 560 µs+ | 560 µs | **Yes.** This is literally the part's job. |
| Another Pico-Pal, if *we* choose the encoding | 38 kHz bursts ≥ 263 µs, low duty | our choice | **Yes**, with a protocol we design around the limits. |

There is no firmware trick around this. AGC + band-pass + demodulator is
silicon; it cannot be bypassed, and "unmodulated" and "1.6 µs" both fail before
the demodulator ever runs.

### Consequences, stated plainly

- **Pokéwalker two-way sessions are blocked on hardware.** The walker must be
  *listened to*, and this receiver physically cannot hear it.
- **Two-way IR with a real GBC is blocked on hardware**, for the same reason.
- **We can still transmit to a real GBC.** The LED path is unrestricted, so we
  can be the "Inactive Object" in Pan Docs' taxonomy — the class that Pokémon
  Pikachu 2, Pocket Sakura and the Mission: Impossible TV-remote trick fall into.
- **TV remote RX and TX both work today**, which is exactly the hardware
  validation Peter proposed — and it validates the LED, the FET drive, the
  TSOP, the ESP pin routing and the whole RP2350↔ESP IR path in one go.
- **Pico-Pal ↔ Pico-Pal works today** if we re-encode (see §4). Both ends are
  ours, so we are free to put a 38 kHz carrier on it and use ≥263 µs symbols.

### The hardware question, with the real height budget (2026-08-26)

**What "IrDA" means here:** it is the old infrared standard laptops, PDAs and
phones used for beaming files. Physically it is just a UART sent as light — each
`0` bit becomes one short optical pulse (3/16 of a bit time, so **1.6 µs** at
115200) and a `1` is darkness. **No 38 kHz carrier anywhere.** The Pokéwalker and
the HeartGold/SoulSilver cartridge talk exactly this way, which is why an IrDA
part is the natural receiver and a remote-control part can never be one.

#### The TX side needs nothing new

Now that GBC game-to-game IR is out of scope, **the only thing we ever have to
transmit is IrDA SIR to the walker**, and the existing circuit already does it:

- `IR12-21C` LED, `DMN2310UW-7` FET, 60R, ~35 mA — switching a 1.6 µs pulse is
  trivial for that FET, and 35 mA at walker-to-cradle range is plenty (the part
  it replaces is rated for a 1 m IrDA link).
- ESP32 UART in `UART_MODE_IRDA` generates the 3/16 pulses **in hardware** and
  can be routed straight to GPIO32. RMT can do it too if we want manual control.

**So the TX schematic is unchanged. No second LED, no extra parts.** This was
only ever needed for GBC-style 126 µs pulses, which we are no longer sending.

#### TX-only is not possible — and the reason is one 32-bit number

Asked directly (2026-08-26): could we skip RX entirely, keep the Pokémon in the
save file, and just *give* the walker a copy blind over the LED we already have?

**No.** The blocker is the session handshake, quoted from Dmitry Grinberg's
writeup:

> "Session ID is initially a random 32-bit value which holds no meaning. The
> slave (walker) will reply with a `0xF8` packet, and the Session ID will be
> another random value generated by the slave. The XOR of the two random values
> becomes the session ID, and **for the rest of the communication, all packets
> not containing this Session ID will be ignored by both sides.**"

So:

- The final session ID is `ours XOR theirs`. **Theirs is a random 32-bit value
  that only ever exists inside the `0xF8` packet we cannot hear.**
- Every packet after the handshake — every EEPROM write, the identity exchange,
  start-walk — is filtered on that value. Blind packets are discarded, silently.
- 2³² is not brute-forceable, and there is no feedback channel to search against.
- Pusty's `pokewalker.py` *looks* permissive (`self.sessionKey = pokePacket.session`,
  replies with `session = 0`, never validates). **That is a simulator standing in
  for the walker, not the walker.** Do not take it as evidence about real
  hardware — Dmitry's line above is about the real firmware.

Two follow-on facts that close the remaining escape routes:

- **A battery pull does not wipe the walker.** The Pokémon lives in EEPROM and
  survives a battery change — widely reported, and obvious from the part (ST
  M95512 non-volatile).
- **The official reset needs the DS game**: Connect to Pokéwalker, hold
  **Down + X + L**, choose "Erase Pokéwalker Records". There is no button combo
  on the walker itself. So "just reset it to clear the old Pokémon" is *also*
  gated behind two-way IR.

There is exactly one theoretical crack — if the walker's RNG were weak enough to
predict — and it is not worth pursuing when the alternative is a sub-dollar
photodiode.

#### "What if we just keep sending random session IDs until one sticks?"

Asked 2026-08-26. Worth doing the arithmetic rather than hand-waving.

We choose our half freely, so the unknown is the walker's random 32-bit half:
**2³² = 4.295 × 10⁹ guesses**, uniformly distributed.

How fast can we guess? A minimal packet is 8 bytes = 80 bit-times at 115200 =
**~695 µs**, so ~1000 guesses/second flat out. But:

- The walker only listens after **the user physically presses its button**, then
  advertises `0xFC` 20 times over ~2 s.
- Once a session goes quiet or wrong it times out in seconds, and the walker
  must be woken by hand again.
- So a realistic session gives **~2000–5000 guesses per button press**.

| Assumption | Time to exhaust |
|---|---|
| 1000 guesses/s, session never times out (fantasy) | **~50 days** continuous |
| ~4000 guesses per button press, 3 s per press | **~1.07 million presses ≈ 37 days** nonstop |

Halve those for the 50 % expected case. It is not a rate problem that better
firmware fixes — it is 32 bits.

**And we could not tell when we hit.** With no receiver the only success
indicator is the walker's own LCD, i.e. a human watching — a 1-bit oracle at
human speed.

**The one honest caveat:** this assumes the walker's 32 bits carry 32 bits of
*entropy*. Nobody has published an analysis of how the walker seeds its RNG. If
it were seeded from something weak — RTC seconds, a counter in EEPROM,
uninitialised RAM — the effective space could be far smaller and a search could
become practical. Answering that means reading the RNG path in Dmitry's H8
disassembly. It is a real research task with an unknown payoff, weighed against
a **$0.30 photodiode that drops into the same package family as the LED already
on the board** (below). The part is the better bet, but the disassembly is the
honest alternative if someone wants to chase it.

#### A wording trap in the sources — do not let it re-open this

Some write-ups say the walker's session ID "doesn't matter, so you can use
whatever values you want." That reads like lax validation. **It is not.** Both
that phrasing and Dmitry's "a random 32-bit value which holds no meaning"
describe how the value is *generated* — it is not derived from anything, so any
random value works when you pick yours. Dmitry's very next clause is the one
about enforcement: *"all packets not containing this Session ID will be ignored
by both sides."* Generation is free; matching afterwards is mandatory. The two
statements agree.

#### The RX side is the whole problem, and 0.8 mm is brutal

The height budget at the IR window is set by `TSOP37438` ("Belobog" package,
**3.95 × 3.95 × 0.8 mm**) — the flat part intended to replace the `TSOP77438`
(2.35 mm), which does not physically fit. So the envelope is **≈0.8 mm**.

**No integrated IrDA transceiver exists near that height.** Surveyed:

| Part | H × L × W | |
|------|-----------|---|
| Vishay `TFBS4650` | **1.6** × 6.8 × 2.8 mm | the flattest current part |
| Agilent `HSDL-3007` | 1.6 × 7.0 × 2.8 mm | "industry's smallest", 2000s-era phone part |
| Zilog `ZHX1403` | 1.9 × 7.3 × 2.8 mm | |
| Vishay `TFBS4711` | 1.9 × 6.0 × 3.1 mm | |
| Zilog `ZHX1810` | 2.75 × 9.1 × 3.4 mm | |

**1.6 mm is the floor, and it is 2× the budget.** These parts are dome-lensed
because they contain a photodiode *and* an IRED *and* a control IC; the domes
are the height.

#### Option A — find 1.6 mm somewhere on the board

`TFBS4650` is 1.6 × 6.8 × 2.8 mm — the same 6.8 mm length as the `TSOP77438`
and slightly narrower, just taller than the flat window allows. **If the 0.8 mm
limit applies to one specific spot and some other location has 1.6 mm of
clearance, this is far and away the simplest path:** one part, fully integrated,
hardware IrDA at both ends, no analogue design. Worth measuring before writing
this off.

#### Option B′ — `PD12-21B/TR8`: the matching receiver to the LED already fitted **(best fit)**

Peter's constraint was "a side-facing flat photodiode similar to the LED I'm
using." That part exists, in the **same Everlight `12-21` right-angle family** as
the `IR12-21C/TR8` already on the board:

**`PD12-21B/TR8` — "Chip Photodiode with Right Angle Lens"** (Everlight
DPD-0000049 Rev. 5):

- **PIN photodiode**, and the datasheet's own headline features are "fast
  response time / high photo sensitivity / **small junction capacitance**" —
  which are exactly the three things a 115200 SIR front end needs.
- Package **3.0 × 1.0 × 2.0 mm**, right-angle (side-view) dome, black epoxy
  (visible-light blocking) — **the same geometry as the `IR12-21C` emitter**, so
  if the LED fits the enclosure, this fits beside it and looks the same way out.
- λp **940 nm**, spectral range 730–1050 nm — spectrally matched to the emitter.
- Reverse light current 1.5 µA typ at 1 mW/cm², VR = 5 V; dark current ≤ 10 nA.
- Stocked at LCSC as `C264384`.
- Sibling `PT12-21C/TR8` is the *phototransistor* in the same package — **do not
  use it here**, phototransistors are far too slow for 1.6 µs SIR pulses.

This sidesteps the whole 0.8 mm argument: the height question was only ever
about integrated transceivers with their tall domes. **A side-view photodiode
matched to your emitter has the same mechanical story as the emitter.**

Behind it, placed anywhere on the board with no height constraint: TIA →
AC coupling → comparator with hysteresis → `RXD`. See the sizing below.

#### Option B — split the function: photodiode at the window, amplifier anywhere

Only the *photodiode* has to sit under the window. The amplifier does not.

- **Vishay `VEMD8080` PIN photodiode: 4.8 × 2.5 × 0.48 mm.** Fits the 0.8 mm
  budget with 0.3 mm to spare, in a footprint (12 mm²) comparable to the
  `TSOP37438`'s (15.6 mm²). 950 nm peak, ±65° half-angle, 4.5 mm² sensitive
  area — the large area is good for sensitivity and bad for capacitance, which
  is the one number the amplifier design has to respect.
- Behind it, off in any convenient spot: **transimpedance amp → AC coupling →
  comparator with hysteresis → clean `RXD` into GPIO35.**
  - Minimum bandwidth ≈ **3 × 115.2 kHz ≈ 350 kHz**.
  - Sanity check with `Rf` = 100 kΩ, `Cin` ≈ 70 pF and a 10 MHz GBW op-amp:
    `f₃dB ≈ √(GBW / (2π·Rf·Cin)) ≈ 476 kHz`. Comfortable.
  - **AC coupling is not optional** — ambient light produces a large DC
    photocurrent that will swamp a DC-coupled TIA outdoors or under a lamp.
- This fits, and it is a completely standard IrDA front end — but it is real
  analogue design and bring-up, and it is the riskiest part of the project.

#### Option C — bodge it on a flying lead, get the Mewtwo, decide later

**Recommended first move.** Rescuing the Mewtwo is a *one-time* operation. A
`TFBS4650` dead-bugged on wires to spare ESP pins, sitting outside the case,
has no mechanical constraint at all. That:

- proves the entire software stack against the real walker,
- gets the Mewtwo safely into a 64 KB EEPROM dump on the SD card,
- and only *then* asks whether a permanent 0.48 mm front end is worth designing.

Committing to Option B before knowing the firmware works would be doing the
hardest work first, for a feature whose value is a single transfer.

#### Option D — an IR accessory in the cartridge slot *(Peter's idea, 2026-08-26)*

If IR ever needs to grow past the walker — real GBC interop, a better antenna,
whatever — **put the optics in a cartridge-slot accessory instead of the
handheld.** A cartridge shell has no 0.8 mm ceiling, so it can carry a
`TFBS4650` (or a full transceiver plus a raw photodiode) comfortably. It would
talk to the RP2350 over SPI, or over any spare bus the slot exposes.

Worth noting now because it changes the calculus: **the main board does not have
to be the place where IR is solved permanently.** The board only needs enough to
be useful today; the accessory is the upgrade path.

#### A note on the height objection

Scrapping RX "because of the height complexities" is worth re-examining — the
height cost is smaller than it looks:

- The **`VEMD8080` photodiode is 0.48 mm — thinner than the `TSOP37438TT1`
  (0.8 mm) already going on the board.** At the window, RX costs *less* height
  than the remote receiver.
- The real cost of Option B is not millimetres, it is the **analogue circuit**:
  a comparator, an AC-coupling cap and a handful of passives, placed anywhere on
  the board with no height constraint at all.
- And the walker sits essentially touching the device, so the link budget is
  generous — this is not a long-range design.

So the honest trade is "≈6 cheap parts and an evening of analogue bring-up",
not "a tall part that will not fit".

#### Not a fix

`TSOP37438TT1` is the right call for *fit* and for TV remotes, but it is the
same demodulating remote-control family as the `TSOP77438` — it changes nothing
about the Pokéwalker. Keep it for the remote feature; it cannot serve the walker.

Nothing below assumes a hardware change until §7 Phase 4 — everything before
that ships on the board as it stands.

---

## 1. Transport: UART, not SPI (answers the "can BT coexist?" question)

**Use the existing UART control link (`esp_link_proto.h`) for IR. Leave the
SPI fat pipe entirely to BT audio.** Reasons, in order of weight:

1. **Bandwidth is a non-issue.** The largest thing IR ever moves is a Pokéwalker
   packet (112 bytes) or a Mystery Gift payload (20 + 38 bytes). A TV remote
   code is ~70 edge timings. There is no streaming case.
2. **The SPI pipe is expensive and shared.** spi0 is SD + LCD + ESP, CS is an
   I2C IO-expander write (~100 µs) plus a mandatory 300 µs `ESP_SPI_CS_SETUP_US`
   plus the two-transaction turnaround. That is the *worst* transport for
   anything latency-shaped, and it is the one BT audio genuinely needs.
3. **BT audio and IR then never contend.** IR traffic is UART bytes; A2DP PCM is
   SPI frames. Both can be live at once. (The ESP32 side is the only shared
   resource, and the IR timing lives in RMT/UART **hardware**, not in a task.)
4. The GPIO0 doorbell (`ESP_LINK_CMD_TEST_EVENT` → IOX P16 → nINT, Phase A of
   the BT plan, already HW-validated) is exactly the right way for the ESP to
   say "an IR frame arrived, come get it."

The one thing to fix: `ESP_LINK_MAX_PAYLOAD` is **64 bytes**. A 112-byte
Pokéwalker packet needs either a bump to 128 or a two-frame chunking command.
Bumping the constant is a shared-header change on both sides — do it once, in
Phase 0, not later.

**Power note:** per the BT plan the ESP is powered only when it has a job. IR is
a job. "IR enabled" therefore implies ESP powered, so it must be an explicit
mode the user enters, not an always-on background service.

---

## 2. The insight that makes emulated IR tractable

**The emulated Game Boy has no wall clock.** It measures time only in its own
cycles. We can freeze the emulator for 200 ms of real time and the game observes
exactly zero elapsed cycles.

So for **Pico-Pal ↔ Pico-Pal**, the IR link may be arbitrarily slow. We do not
need µs-accurate real-time IR at all. We need:

1. Capture the emulated `FF56` bit-0 waveform as `(level, duration_in_gb_cycles)`
   pairs, in **emulated-cycle time**.
2. Ship that list to the peer as *data*, over any encoding we like.
3. Replay it into the peer's emulator at the correct emulated-cycle offsets,
   stalling that emulator for as long as the transfer takes.

Pulse widths are preserved *exactly*, because they were never real-time to begin
with. This dodges the entire class of problem shonumi hit emulating GBC↔GBC over
a network (he needed a 16-cycle hard-sync window between two free-running
emulators; we have no such constraint because we buffer whole messages).

The corollary: **real-time IR is required only when the peer has its own clock**
— a real GBC, or the Pokéwalker. Both of those are RX-blocked today anyway.

### What this costs on the emulator side

Today `gb_run_frame_dualfetch()` runs a whole frame in one burst and the loop is
audio-paced (main.c ~1195). That is fine — the IR hook is not wall-clock bound:

- **TX:** hook the `FF56` write at `inc/walnut_cgb.h:2531`. On a bit-0 change,
  append `(new_level, gb->counter.<a free-running cycle counter>)` to a small
  ring. No timing requirement whatsoever.
- **RX:** hook the `FF56` read at `inc/walnut_cgb.h:1884`. It currently returns
  `gb->hram_io[0x56]` verbatim; instead, when read-enable (bits 6–7) is set,
  return bit 1 from the replay queue evaluated at the current emulated cycle.
- **Stall:** when the game is waiting for the peer and the queue is empty, we
  block inside the frame — i.e. the emulator sits in the IR handler until the
  link delivers. Needs a watchdog-safe wait loop and an abort path (B button).
- Bit 1 must read **1 when read-enable is off**, and unused bits read high, per
  Pan Docs. Get this exactly right — it is the difference between a game seeing
  "no signal" and "signal".

We do **not** need to implement "signal fade" for device↔device, because both
sides are our model. We *would* need it to be faithful to a real GBC.

---

## 3. GBC IR reference (only §3.2 is still in scope — for the emulated partner, §7 Phase 4)

### 3.1 `FF56` / "RP" register (Pan Docs)

| Bit | Meaning | Access |
|-----|---------|--------|
| 0 | IR LED ON (1) / OFF (0) | R/W |
| 1 | Received signal: **0 = light detected**, 1 = none | R |
| 2–5 | unused, read as 1 | — |
| 6–7 | Read enable: both must be set (`$C0`) or bit 1 always reads 1 | R/W |

- Games typically write `$C0` or `$C1`; Pokémon G/S/C writes `$00` once at init.
- **Signal fade:** a sustained signal makes the real sensor re-baseline and bit 1
  returns to 1 after ~3 ms at 3–3.5 in. Distance-dependent (closer = longer).
- **The `$00`→`$C0` quirk:** disabling then re-enabling read makes bit 1 read 0
  in the presence of *any* light, which is how a game can crudely sense ambient
  brightness. Only matters if we chase Chee-Chai Alien-class games.

### 3.2 Gen 2 Mystery Gift protocol (this is fully documented — implement it exactly)

Physical symbols (all times are LED-on/LED-off durations):

```
hello message  : HIGH 126 µs, LOW 537 µs, HIGH 126 µs
data message   : HIGH 126 µs, LOW 725 µs, <bits…>, HIGH 109 µs, LOW 620 µs
bit (MSB first): HIGH 52 µs, then LOW 120 µs = 0
                              LOW 299 µs = 1
```

Block structure — every payload goes as **three messages**:

1. header  : `0x5A`, length
2. data    : payload bytes
3. checksum: low byte, high byte (plain sum of all preceding bytes)

The receiver replies with an acknowledgement data message containing `0x6C`.

Sequencing rules:
- Sender sends hello; receiver answers hello.
- **1–2 ms between receiving a message and sending the next.**
- Roles switch after each ACK; **≥5 ms** between the first and second payload
  exchange.

Payloads:
- **First, 20 bytes:** version, trainer ID (2), name (8), Pokédex count, gift
  type, item, decoration, status, counter.
- **Second, 38 bytes:** six team entries × 6 bytes `{level, species, 4 moves}`,
  terminated by `0xFF`.

Region byte must match: `0x90` USA, `0x96` ESP, `0x99` ITA, `0x9A` FRA,
`0x9F` GER, `0xF3` Pikachu device. Mismatched region = failed exchange.

> Note the ~1–2 ms and ≥5 ms gaps are *emulated-time* gaps as far as our side is
> concerned. Against a real GBC they would be real-time — another reason
> device↔device is the tractable target.

### 3.3 Other IR game classes (for scope, not for Phase 1)

- **1-player init** (most games, incl. Mystery Gift, SMB DX scores): one side
  starts, the other is listening. Easiest.
- **2-player init** (Pokémon TCG 1 & 2, Bomberman Max Red/Blue): both players
  must press at nearly the same time, then alternate send/listen. shonumi never
  got TCG working in GBE+. **Do not promise this.**
- **Object init** (Pikachu 2 → Watts, Pocket Sakura → Points): a fixed recorded
  pulse train, 2007 and 1607 on/off transitions respectively, indexed by
  Watt/Point value. GBE+ ships these as replay databases. **We can emit these
  toward a real GBC** with our unrestricted TX — a genuinely shippable feature
  on current hardware (§7 Phase 3).

---

## 4. Pico-Pal ↔ Pico-Pal over the TSOP: the re-encoded link

> **DESCOPED 2026-08-26 (and the TV remote work with it).** Peter dropped GBC game-to-game IR: the GBC IR port
> never supported Pokémon *trading* — only Mystery Gift — so beaming between two
> handhelds buys almost nothing, and §7 Phase 4 emulates the Mystery Gift
> locally instead. Kept below because the analysis is sound and cheap to revive.


Because §2 removes the timing constraint, the over-the-air layer is ours to
design. Constraints from §0: bursts **≥263 µs**, output jitter **±105 µs**,
AGC4 duty-cycle limit ~0.1–0.3 for short bursts, output delay up to 342 µs.

Proposed symbol set (deliberately far inside the limits):

| Symbol | Carrier burst | Gap |
|--------|---------------|-----|
| `0` | 600 µs @ 38 kHz | 600 µs |
| `1` | 600 µs @ 38 kHz | 1200 µs |
| frame start | 2400 µs | 1200 µs |

≈ 600–800 bit/s. A whole Mystery Gift exchange is 20 + 38 payload bytes plus
framing ≈ 600 bits ≈ **under a second**. Entirely acceptable for a trade UI.

Generated and received by the **ESP32 RMT peripheral**, which does carrier
generation on TX and timestamped edge capture on RX at 1 µs resolution — the
right peripheral for this and for TV remote codes both. Add a CRC and a
sequence number; the AGC4 duty limit means we must also keep inter-frame gaps
generous (≥ 20 ms) so the receiver's AGC recovers.

What crosses this link is **not** the raw FF56 waveform — it is the decoded
Mystery Gift *message* (header/data/checksum block, or ACK). Each side then
regenerates the correct emulated waveform locally. That means:

- Both sides are protocol-aware. We are implementing a **Mystery Gift peer**,
  not a dumb IR tunnel.
- Which is the same code as the virtual partner in §7 Phase 2 — build it once.

---

## 5. Pokéwalker (the research is done; §7 Phase 1 tests whether TX alone can drive it)

### 5.1 Physical + framing

- **IrDA SIR, 115200 8N1.** Every byte is **XOR `0xAA`** on the wire.
- ESP32 UART has hardware IrDA — with an IrDA receiver part this is a plain
  `uart_read_bytes()` after `uart_set_mode(UART_MODE_IRDA)`.
- **8-byte header, then optional payload:**

  | off | size | field |
  |-----|------|-------|
  | 0 | 1 | command |
  | 1 | 1 | argument/flags (`0x01` from the game, `0x02` from the walker) |
  | 2 | 2 | checksum |
  | 4 | 4 | session ID |

- **Checksum** (over the whole packet with the checksum field zeroed), from
  mamba2410's docs — implement verbatim, it is not a normal sum:

  ```c
  uint16_t computeChecksum(const uint8_t p[], size_t n) {
      uint16_t c = 0x0002;
      for (size_t i = 1; i < n; i += 2) c += p[i];
      for (size_t i = 0; i < n; i += 2) {
          if ((p[i] << 8) > UINT16_MAX - c) ++c;
          c += p[i] << 8;
      }
      return ((c << 8) & 0xFF00) | ((c >> 8) & 0xFF);   /* byte-swapped */
  }
  ```

- **Verify three things on every received packet:** command ID, checksum, and
  session ID.

### 5.2 Session

1. Walker advertises a **single byte `0xFC`, every ~100 ms, 20 times**, then
   errors out. (It does this when the user picks Connect on the walker.)
2. Game sends `0xFA` carrying a random 32-bit session ID.
3. Walker replies `0xF8` with its own random session ID.
4. **Final session ID = XOR of the two.** Used for every packet afterwards.
5. Game sends `0x20` (no payload, 8 bytes); walker replies `0x22`
   (104 B payload + 8 B header = 112 B) — the identity/authentication packet.

### 5.3 The packets we care about

| CMD | Dir | Meaning |
|-----|-----|---------|
| `0x00`/`0x80` | game→walker | LZ-compressed EEPROM write, 128 B, to `0xYY00`/`0xYY80` |
| `0x02`/`0x82` | game→walker | **Direct EEPROM write, 128 B** |
| `0x04` | walker→ | ACK for EEPROM writes |
| `0x0C` | game→walker | **EEPROM read** (16-bit address + 8-bit length) |
| `0x0E` | walker→game | EEPROM read reply |
| `0x20` / `0x22` | ↔ | request / reply walker identity (0x68 B) |
| `0x32`/`0x40`/`0x52`/`0x60` | game→walker | game identity (same 0x68 B shape) |
| `0x2A` | ↔ | reset walker + set RTC |
| `0x5A` | game→walker | start walk |
| `0xC2`/`0xC4`/`0xC6` | →walker | gift Pokémon / gift item / award route |

`0x0C`/`0x0E` is the whole ballgame for reading Peter's Mewtwo out.

### 5.4 Identity packet (`0x22`, and `0x32`/`0x40`/`0x52`/`0x60` are the same shape)

| off | len | field |
|-----|-----|-------|
| 0x00 | 8 | header |
| 0x08 | 12 | trainer data (undocumented) |
| 0x14 | 2 | **Trainer ID** |
| 0x16 | 2 | **Secret ID** |
| 0x18 | 56 | walker-unique blob (game side: zeros) |
| 0x50 | 16 | trainer name, `0xFFFF`-terminated |
| 0x60 | 3–8 | zeros |
| 0x63 | 1 | walker status: bit0 = registered, bit1 = has Pokémon |
| 0x68 | 4 | *(game→walker)* seconds since 2001-01-01 — **zero it and the walker won't set its clock** |
| 0x6C | 4 | *(walker→game)* total step count |

**The authentication is weak, and that is what makes this feasible without the
DS cartridge:** the walker only checks **version (HG/SS), region, Trainer ID and
Secret ID**. All four are readable straight out of the walker's own EEPROM over
`0x0C`, so we can impersonate the lost cartridge exactly.

### 5.5 EEPROM map (64 KB, ST M95512) — the regions we need

| Address | Contents |
|---------|----------|
| `0x0000–0x0007` | `"nintendo"` magic |
| `0x0083–0x00AB` | UniqueIdentityData (paired-walker info) |
| `0x00ED–0x0155` | **IdentityData — current session state, incl. the walking Pokémon** |
| `0x0156–0x016E` | HealthData (steps, watts, RTC) |
| `0x016F–0x0171` | CopyMarker — `0xA5` = walk interrupted |
| `0x8F00–0x8FBD` | RouteInfo |
| `0xB800` | special-event bitfield |
| `0xBA44–0xBA53` | Event Pokémon `PokemonSummary` |
| `0xBA54–0xBA7F` | Event Pokémon extra: OT name/IDs, met location, ability, ball |
| `0xCE8A–0xCE8B` | current watts, u16 **big-endian** |
| `0xCE8C–0xCEBB` | **3 × route Pokémon caught, 16 B each** |
| `0xCEBC–0xCEC7` | 3 × route items dowsed (u16 LE id + u16 unused) |
| `0xCEF0–0xCF0B` | 5 days of step history, u32 BE |
| `0xCF0C–0xD47F` | 24-entry circular event log |
| `0xD480–0xD6FF` | staged walk data (copied into the active regions) |

"Reliable data" regions (ADC calibration, UniqueIdentityData, LcdConfigCmds,
IdentityData, HealthData, CopyMarker) are **stored twice plus a one-byte sum**.
Any write we make must update **both copies and both checksums** or the walker
will reject or corrupt itself.

### 5.6 What the walker actually stores about a Pokémon

Only a **summary** — species, level, moves, form/gender, OT name, TID/SID, met
data. The PID that defines IVs/nature/ability lives on the cartridge, not the
walker; a returning Pokémon is re-derived by the DS game from data it kept.

**This is good news for us.** Gen 2 has no natures, no abilities and no PID, so
the thing we cannot recover is the thing Gen 2 does not have. What comes back is
a faithful Gen 2 Mewtwo — right species, level, moves, OT — but it is a
*reconstruction*, not the same object that was in HeartGold. That distinction
should be on screen before the user commits.

---

## 6. Pokéwalker → Pokémon Silver: the transcode

### 6.1 Gen 2 target format

Party entry, 48 bytes (box entry is the same but truncated at 0x20):

| off | size | field | off | size | field |
|-----|------|-------|-----|------|-------|
| 0x00 | 1 | species index | 0x1B | 1 | friendship |
| 0x01 | 1 | held item | 0x1C | 1 | Pokérus |
| 0x02–0x05 | 4 | moves 1–4 | 0x1D | 2 | caught data |
| 0x06 | 2 | OT ID | 0x1F | 1 | **level** |
| 0x08 | 3 | experience | 0x20 | 1 | status |
| 0x0B–0x14 | 10 | HP/Atk/Def/Spd/Spc EVs | 0x22 | 2 | current HP |
| 0x15 | 2 | IVs | 0x24 | 2 | max HP |
| 0x17–0x1A | 4 | move PP | 0x26–0x2E | 10 | Atk/Def/Spd/SpA/SpD |

A party *list* is not just the entries: it is `count`, a species list terminated
by `0xFF`, the entries, then parallel arrays of OT names and nicknames. All of
it must be consistent.

### 6.2 Transcode rules

| Field | Rule |
|-------|------|
| Species | Gen 2 index numbers **are** National Dex numbers for #1–251, so #1–251 map 1:1. **Verify against pret/pokecrystal constants at implementation time — do not trust this from memory.** |
| Species > 251 | Not representable. Substitute per a table, and **show the user what they will actually get before writing**. Peter's suggested default (a Lv. 10 Celebi) is fine as the fallback, but the confirmation screen is not optional. |
| Moves | Gen 2 has 251 moves. Any move ID > 251 must be remapped (same-type filler) or dropped; never write an out-of-range move ID — Gen 2 will glitch. |
| Level | Copy directly. Then **recompute experience** from the species' growth rate so level and EXP agree. |
| IVs / EVs | Not in the walker. Synthesise: IVs from a seeded PRNG (or all-max, user choice), EVs zero. |
| Stats (0x22–0x2E) | **Compute** from species base stats + level + IVs + EVs. Do not leave zeros — zero max HP is a hard crash risk. |
| PP | Set from each move's base PP. |
| OT name / OT ID | From the walker's identity data — keeps it "traded", which is correct and honest. |
| Held item | Gen 4 item IDs ≠ Gen 2 item IDs. **Drop the held item** unless a verified mapping table exists. |
| Caught data (0x1D) | Gen 2 encodes level-met/location/time/OT gender here. Set a sane, legal value. |
| Nickname / names | Gen 2 character encoding is **not ASCII**. Needs the Gen 2 charmap. Terminator `0x50`. |

### 6.3 Writing the `.sav`

Saves are raw cart RAM written by `write_cart_ram_file()` (`sd.h:612`), path via
`build_save_path_from_flash(SAVE_BATTERY, …)`.

**Do the injection from a launcher app, with the game not running.** The
in-game SRAM autosave (`ENABLE_SRAM_AUTOSAVE`, `sd.h`) will happily overwrite
anything we poke while a ROM is loaded.

Gold/Silver checksums:
- primary: sum bytes `0x2009`–`0x2D68`, store at `0x2D69`
- backup : sum `0x0C6B`–`0x17EC` + `0x3D96`–`0x3F3F` + `0x7E39`–`0x7E6C`, store at `0x7E6D`

Crystal: primary `0x2009`–`0x2B82` → `0x2D0D`; backup `0x1209`–`0x1D82` → `0x1F0D`.

Party list: `0x288A` (GS) / `0x2865` (C). Current box: `0x2724` (GS) / `0x2700` (C).

**The backup copy is a mirror of the main block** — for GS, main `0x2009`
corresponds to backup `0x0C6B` (delta `0x139E`), so the party mirror lands near
`0x14EC`. **Verify that delta empirically against a real save before writing
anything** — if the primary block fails its checksum the game falls back to the
backup, so an inconsistent pair is exactly how a save gets silently reverted or
declared corrupt.

Non-negotiable safety rules:
1. **Copy `X.sav` → `X.sav.bak` before the first byte is modified.** Every time.
2. Write to a temp file, verify checksums by re-reading, then rename.
3. Refuse to touch a save whose existing checksums do not already validate.
4. Require a free party slot; never overwrite an occupied one.

---

## 7. Phase plan

**Scope locked 2026-08-26.** Three things are in: the **Pokéwalker**, an
**emulated Mystery Gift** partner, and — first — an **empirical TX-only probe**
to find out whether the walker can be driven blind rather than assuming it
can't. TV remote and real-GBC IR are **out**.

The ordering principle: TX costs nothing (the LED is already on the board), so
we answer the open question with hardware we have before spending a part on it.

### Phase 0 — SIR transmit path *(no new parts)* — **HW-VALIDATED 2026-08-26**

What shipped:

- **Shared** (`esp_link_proto.h`): `ESP_LINK_MAX_PAYLOAD` **64 → 128** so a
  112-byte Pokéwalker packet fits one frame; commands `IR_ENABLE` 0x10 /
  `IR_TX_BYTES` 0x11 / `IR_GET_STATS` 0x12 (responses 0x90/0x91/0x92); types
  `esp_link_ir_cfg_t`, `esp_link_ir_stats_t`, `ESP_LINK_IR_SIR_BAUD` 115200.
  - *Deviation from the plan:* these went into `esp_link_proto.h`, **not** a new
    `esp_link_ir_proto.h`. The SPI header is separate because it is a different
    transport with its own framing; IR rides this UART link's existing framing,
    and the command byte space needs exactly one owner to stay collision-free.
- **ESP** (`esp_link_ir.c` / `include/esp_link_ir.h`, wired into the dispatch in
  `esp_link_device.c` and the component `CMakeLists.txt`): UART2 in
  **`UART_MODE_IRDA`** on GPIO32 — the 3/16 pulse shaping is UART *hardware*, so
  no RMT and no bit-banging. `esp_link_ir_configure/tx/get_stats`.
  - *Deviation from the plan:* **no new ESP build flag.** The code is inert
    until `IR_ENABLE` arrives, and every ESP feature flag so far has at some
    point been left stuck in `CMakeCache.txt` and silently shipped the wrong
    image (`project_esp_spi_link`). One less flag is one less lost day.
- **RP2350** (`esp_link.c/.h`): `esp_link_ir_enable/tx/get_stats`,
  `esp_link_dump_ir_stats()`, `esp_link_ir_bringup_test()`.
- **Settings:** `ESP_IR_BRINGUP_TEST` (default 1); `ESP_LINK_FW_EXPECTED_MINOR`
  **20 → 21** in lockstep with the ESP build
  (`-DESP_LINK_FW_MAJOR=1 -DESP_LINK_FW_MINOR=21`, all other `-D`s passed
  explicitly as always).
- **main.c:** the bring-up test runs after the SPI/event-line block.

**The parked-low invariant — the one real design decision here.** A UART TX line
idles HIGH, and on this board HIGH lights the LED. A configured-but-idle SIR
encoder would therefore sit 35 mA through the emitter continuously and swamp
anything we were trying to talk to. The SIR encoder is *supposed* to idle low,
but that needs a scope to confirm, so the code does not rely on it: the pad is
handed to the UART only for the duration of a transmit and is otherwise driven
low as plain GPIO.

Critically, that is done by **re-routing the GPIO matrix signal**, not by
clearing the pad's output enable — a matrix-routed peripheral output's OE
follows the *peripheral*, not `GPIO_ENABLE`, so `gpio_set_direction()` does
**not** release the pad. That is the same lesson the SPI slave's MISO gating
cost real time to learn (`project_esp_spi_link`). The same reroute carries the
polarity knob for free: `esp_rom_gpio_connect_out_signal()`'s `out_inv`
argument, exposed as a runtime field so both polarities can be tried without
reflashing the ESP.

**What the bring-up test does and does not prove.** It enables the encoder,
pushes `FC 55 AA 00 FF` through it, reads the counters back, then disables
again. A PASS means the command path works and UART2 accepted the IrDA config.
**It cannot prove light left the LED** — this board has no receiver that can
hear SIR. The message says so explicitly, because a PASS here is exactly the
kind of thing that gets mistaken for a working IR link. Proof of emission comes
from Phase 1 Test A, or from looking at the emitter through a phone camera.

**Also note:** IR state lives on the ESP, so it does not survive an ESP power
cycle — and the ESP is powered down on sleep and in extreme battery save
(`ESP_SLEEP_POWER_DOWN` / `ESP_BT_OFF_IN_POWERSAVE`). Anything holding an IR
session open across those must re-enable afterwards, like `bt_link_resume()`.

**HW RESULT (2026-08-26):** ESP reflashed 1.20 -> 1.21 via the version gate,
`PING OK`, `INFO: proto=1 fw=1.21`, then `up to date` on the next boot.
`IR STATS: enabled=1 invert=0 tx_gpio=32 bytes_tx=5 packets_tx=1 last_err=0`,
bring-up PASS. **All three beacons ran and the emitter was visibly glowing on a
phone camera — the LED, the FET, the 60R and GPIO32 are all confirmed good.**
No regressions from the payload change: SD mounts (15193 MB, 24 MHz), the SPI
link inits, and the BT auto-connect sweep runs normally (the sinks simply were
not present).

**POLARITY ANSWERED:** beacon 2 (`0xFF invert=0`) was dim, beacon 3
(`0xFF invert=1`) was bright — so the ESP's SIR encoder idles LOW and pulses
HIGH for a zero bit, which is exactly what this board wants. **`ESP_IR_INVERT`
is 0** (settings_esp_link.h) and every IR call passes it rather than a bare
`false`, so a future board revision that inverts the drive has one place to
change. `ESP_IR_BEACON_MS` is back to 0 now the answer is known.

**MEASURED THROUGHPUT — this changes Phase 1 Test B.** Each beacon moved
20864 bytes in 4000 ms = **163 x 128-byte transactions, ~24.5 ms each**. That
decomposes as ~11.1 ms of SIR air time plus ~12 ms of RP2350<->ESP link frame:
**the link round trip and the air time cost about the same.** So a 112-byte
walker packet costs ~20 ms end to end, i.e. **~50 packets/second, not the
~1000/s that raw air time alone implies.**

Consequence: the §7 Phase 1 Test B sweep gets roughly **100 guesses per walker
session**, not the 2000-5000 estimated in §0. That does not change the
conclusion about 2^32 (which was never close), but it does mean **if the
low-entropy hypothesis is to be tested seriously, the repetition has to move
onto the ESP** — one command carrying a template packet, the session-ID byte
offset, a start value and a count, with the ESP incrementing and re-blasting.
That removes the link frame from the inner loop and roughly doubles the rate.
Decide when building Phase 1.

**Build state:** both sides compile clean; `esp_link_ir_configure/tx/get_stats`
are in the ESP ELF, `uart_set_mode` links, and the rebuilt `esp-link.bin` is
re-embedded in the Pico image. **`ENABLE_ESP` is set to 1 in the working tree**
(committed default stays 0) — leave it there while developing.

### Phase 1 — the TX-only probe *(no new parts)* ← **the experiment**
The walker's own LCD is the oracle. Three tests, in order:

**Test A — does the walker hear us at all?**
Put the walker in Connect mode. It advertises `0xFC` every ~100 ms, **20 times
over ~2 s**, then errors out. We send one well-formed `0xFA`.
- **If it hears us:** it stops advertising the moment our packet lands and moves
  to waiting-for-the-next-packet, then errors **early**.
- **If it doesn't:** it runs all 20 advertisements and errors after the **full
  ~2 s**.
- **Early vs late is the whole signal, and it is unambiguous.** This validates
  the entire TX chain — LED, FET, SIR timing, the `0xAA` XOR, the checksum, the
  packet layout — with no receiver anywhere. Do this first; everything else
  depends on it.

**Test B — is the walker's session entropy actually 32 bits?**
This is *not* an attempt to exhaust 2³² (§0 shows that is hopeless). It is a
test of the one caveat that survives: **nobody has checked how the walker seeds
its RNG.** So we test the low-entropy hypothesis directly.
- Send `0xFA`, then blind-send the next expected packet with a guessed session.
- Guesses worth trying first, in order: **walker half = 0** (final = ours), the
  all-ones half, small counters, and the value from a previous session (does it
  repeat?).
- Then sweep a few thousand guesses per session automatically, and watch the LCD.
- **Decision rule:** if a few thousand structured guesses land, the entropy is
  low and TX-only is viable — build it. If they don't, we have bounded the
  entropy from below and Phase 3 is justified on evidence rather than on a
  quote. Either outcome is worth having.

**Test C — TX envelope.** Distance and angle at which Test A still fires. Tells
us whether 35 mA through the `IR12-21C` is enough, before we design anything
around it.

**In parallel, free and hardware-less:** read the RNG path in Dmitry's H8
disassembly (in `pokewalker.zip`). That answers Test B's question definitively
and costs nothing but reading time.

### Phase 2 — all the Pokéwalker software, still no hardware
Independent of how Phase 1 turns out — every line of this is needed either way.
- **2a. Transcode + `.sav` patching (§6),** driven from a canned EEPROM image.
  Verify by loading the patched save in our own emulator and looking at the
  Pokémon. **Gold/Silver *and* Crystal**, two-column offset table from day one.
- **2b. Species > 251 substitution + confirmation screen** (Lv. 10 Celebi
  fallback, always shown before writing).
- **2c. The walker packet stack (§5)** — header, the `0x0002`-seeded byte-swapped
  checksum, session handling, `0x0C`/`0x0E` EEPROM reads — exercised against a
  simulated walker, with Pusty's `pokewalker.py` as the reference oracle.

### Phase 3 — add `PD12-21B/TR8` *(only if Phase 1 says we must)*
- Photodiode → TIA → AC coupling → comparator → `RXD` (§0 Option B′).
- **3a.** Loopback: transmit SIR, read it back. Then watch the walker's `0xFC`
  advertisement arrive every ~100 ms, 20 times — that one observation validates
  the whole receive chain.
- **3b. READ-ONLY session with the real walker.** Session, `0x20`/`0x22`, then
  `0x0C` reads only. **Write nothing.** Dump all 64 KB to SD.
- **3c.** Transcode the walking Pokémon into the Gen 2 save. Clearing the
  walker's "has Pokémon" state is a separate, individually-confirmed step (§8).
- **3d.** Gen 2 → walker: send a Pokémon out for a stroll. The easy direction —
  Gen 2 species #1–251 are National Dex numbers, nothing needs substituting.

### Phase 4 — emulated Mystery Gift *(no radio, no new parts)*
The GBC half that survives, and the one that never needed light:
- Implement §3.2 as an in-firmware **Mystery Gift peer** driving the emulated
  `FF56` directly (hooks at `inc/walnut_cgb.h:1884` read / `:2531` write, §2).
- Real Gold/Silver/Crystal then completes a Mystery Gift against it in-emulator:
  the daily gift, always available, no second GBC and no second person.
- Fully testable on the device Peter already has, and nothing on the RX side can
  break it.
- 2-player-init games (TCG Card Pop, Bomberman Max) stay out of scope.

### Phase 5 — polish
UI, persistence, ESP powered only during an IR session, abort paths, watchdog
behaviour during an emulator stall, and the "this is a faithful reconstruction,
not the identical Mewtwo" wording on the confirmation screen.

## 8. Risks and rules

1. **The Mewtwo is irreplaceable and the walker has no undo.** Phase 4c dumps
   the EEPROM read-only before anything else. Do not write to the walker until
   a verified dump is on the SD card *and* the user has explicitly approved the
   specific write. `0x06` (direct RAM/MMIO write) exists and is an arbitrary
   code execution primitive — **we will not use it.**
2. **"Reliable data" is dual-stored with checksums.** A partial write to
   IdentityData/HealthData/CopyMarker is how a walker gets bricked. Any write
   touches both copies and both sums, or it does not happen.
3. **`CopyMarker = 0xA5` means "walk interrupted."** Understand this flag before
   ending or starting a walk programmatically.
4. **Save corruption.** `.sav.bak` first, temp-file-then-rename, refuse
   already-invalid saves, verify both checksums after write.
5. **Emulator stalls must be watchdog-safe.** Blocking inside a frame waiting on
   IR needs `watchdog_update()` in the wait loop and a user abort. See
   `project_hardfault_watchdog` and `project_flac_resume_watchdog` for how this
   has bitten before.
6. **Do not promise Pokémon TCG Card Pop or Bomberman Max.** The 2-player-init
   handshake defeated GBE+; it is out of scope.
7. **Do not promise real-GBC two-way IR** on this hardware revision. Say
   "transmit only" and mean it.
8. **ESP feature flags:** always pass every `-D` on every `idf.py build`, and
   bump `ESP_LINK_FW_MINOR` + `ESP_LINK_FW_EXPECTED_MINOR` together, or the
   version gate silently ships stale ESP firmware.
9. **`ENABLE_ESP` stays 1 in the working tree** while developing this. Do not
   revert it (see `project_esp_link`).

---

## 9. Decisions taken (2026-08-26)

1. **Scope is: Pokéwalker + emulated Mystery Gift. Nothing else.**
   **TV remote is out. Real-GBC IR is out. Pico-Pal ↔ Pico-Pal IR is out.**
2. **Build TX first and actually run the probe (Phase 1).** Peter's call, and
   the right one: TX costs nothing because the LED is already fitted, and
   "never knowing" is a worse outcome than a negative result. The walker's LCD
   is a good enough oracle for Test A, and Test B genuinely tests the only
   caveat left standing.
3. **TX hardware needs no changes at all.** `IR12-21C` + `DMN2310UW-7` + 60R
   (~35 mA) does IrDA SIR natively via the ESP32's `UART_MODE_IRDA` on GPIO32.
4. **If RX is needed, the part is `PD12-21B/TR8`** — Everlight's photodiode in
   the *same right-angle 12-21 family* as the emitter already on the board, so
   it is side-facing with the same mechanical story as the LED. Not
   `PT12-21C/TR8` (phototransistor, far too slow).
5. **The 0.8 mm height problem was specific to integrated IrDA transceivers**
   and their domes. It does not apply to a bare side-view photodiode.
6. **`TSOP37438TT1`** remains the right *fit* if a remote receiver is ever
   wanted, but the remote feature is descoped and it can never serve the walker.
7. **Gen 2 targets: Gold/Silver *and* Crystal**, two-column offsets from day one.
8. **Species > 251: substitute (Lv. 10 Celebi default), always confirm on screen.**
9. **Cartridge-slot IR accessory** stays noted as the upgrade path if IR ever
   needs to grow past the walker (§0 Option D).

### Still open
- Phase 1's result — which decides whether Phase 3 happens at all.
- If Phase 3 happens: which ESP input pin takes `RXD`.
- Do we ever want the walker's own step/route/watts features, or strictly
  Pokémon in and out?

## 10. Sources

- Pan Docs — Infrared Communication (RP register, fade, quirks, game taxonomy):
  <https://gbdev.io/pandocs/IR.html>
- shonumi, *Edge of Emulation: Infrared Madness* (GBE+ IR emulation, Pikachu 2 /
  Pocket Sakura pulse counts, sync findings):
  <https://shonumi.github.io/articles/art11.html>
- GBE+ `GBC_IR.txt` technical notes:
  <https://github.com/shonumi/gbe-plus/blob/master/src/docs/technical/GBC_IR.txt>
- Project Pokémon — *Mystery Gift: Reverse Engineering of IR Protocol* (Gen 2
  pulse timings, block format, region bytes):
  <https://projectpokemon.org/home/forums/topic/43930-mystery-gift-reverse-engineering-of-ir-protocol/>
- Dmitry Grinberg — *PokéWalker hacking* (protocol, full EEPROM map, command
  list, LZ format, hardware, WalkéPokér source):
  <https://dmitry.gr/?r=05.Projects&proj=28.+pokewalker>
- mamba2410/reverse-pokewalker — packet format, checksum code, session start,
  per-packet docs: <https://github.com/mamba2410/reverse-pokewalker>
- Pusty/PokewalkerUtils — a working walker simulator + EEPROM offsets, usable as
  the Phase 4b oracle: <https://github.com/Pusty/PokewalkerUtils>
- jpcerrone/pokestroller — Pokéwalker emulator (H8/300, hardware model):
  <https://github.com/jpcerrone/pokestroller>
- Hackaday — *Rescuing a Pokémon off a Pokéwalker after losing the game
  cartridge* (the version/region/TID/SID-only authentication):
  <https://hackaday.com/2026/04/06/rescuing-a-pokemon-off-a-pokewalker-after-losing-the-game-cartridge/>
- Bulbapedia — Save data structure (Gen II) and Pokémon data structure (Gen II)
- Vishay doc 82466 rev 2.3 — `TSOP772..W`, `TSOP774..W` datasheet
- Espressif ESP-IDF — UART `UART_MODE_IRDA`, and the RMT peripheral


---

## 11. RESUME HERE — handoff for the next session (written 2026-08-26)

**Where we are: Phase 0 is done and hardware-validated. Phase 1 has not been
started — not one line.** Read §0 first (it explains why this project is shaped
the way it is), then §7 for the phase plan, then this section.

### State of the working tree

Uncommitted, all of it Phase 0:

```
 M docs/ir-and-pokewalker.md
 M esp32/components/esp_link_device/CMakeLists.txt
 M esp32/components/esp_link_device/esp_link_device.c
 M esp_link.c  esp_link.h  esp_link_proto.h  main.c
 M settings.h  settings_esp_link.h
?? esp32/components/esp_link_device/esp_link_ir.c
?? esp32/components/esp_link_device/include/esp_link_ir.h
```

⚠️ **`ENABLE_ESP` is set to 1 in `settings.h` and must STAY 1 while developing.**
The committed default is 0 for older boards; at 0 none of this code compiles in
and the first build of the session silently produced an ESP-less image. Peter
handles reverting it at commit time — do not revert it, do not add a CMake
option (both were considered and declined).

### Build / flash

```sh
# ESP firmware — pass EVERY flag explicitly, every time (CMakeCache persists them)
cd esp32/esp-link && . ~/esp/esp-idf/export.sh
idf.py -DESP_LINK_SPI_SLAVE_ENABLE=1 -DESP_LINK_BT_ENABLE=1 \
       -DESP_LINK_FW_MAJOR=1 -DESP_LINK_FW_MINOR=<N> build

# re-embed into the Pico image
cd ../../build && cmake .. && ninja
```

Bump the ESP's `-DESP_LINK_FW_MINOR` **and** `ESP_LINK_FW_EXPECTED_MINOR` in
`settings_esp_link.h` together or the version gate will not reflash. **Currently
both are 21.** The gate compares version NUMBERS, not image content — changing
ESP code without bumping will silently ship the old firmware.

### Facts established on hardware — do not re-derive

- **The emitter works.** Camera-visible glow; LED, DMN2310 FET, 60R, GPIO32 all good.
- **Line polarity: `ESP_IR_INVERT = 0`.** Beacon 2 (`0xFF invert=0`) dim, beacon 3
  (`0xFF invert=1`) bright ⇒ the SIR encoder idles low and pulses high for a zero
  bit, matching the board. Every IR call passes `ESP_IR_INVERT`, never a bare
  `false`. `ESP_IR_BEACON_MS` is now 0; set it to 4000 to re-run the bench test.
- **~24.5 ms per 128-byte IR transaction** (~11.1 ms SIR air + ~12 ms link frame).
  A 112-byte walker packet ≈ 20 ms ⇒ **~50 packets/s.**
- **No regressions** from `ESP_LINK_MAX_PAYLOAD` 64→128: SD mounts, SPI link
  inits, BT sweep normal.
- **The parked-low invariant** in `esp_link_ir.c` — read that file's header
  comment before touching it. The pad is released by RE-ROUTING the GPIO matrix
  signal, never by clearing the pad OE.

### What Phase 1 is, with the decisions already made

Goal: **Test A — does the walker hear us at all?** (§7 Phase 1). Build order:

1. **`pokewalker.h`** (repo root, header-with-implementation like `mp3.h`,
   `alarm.h`, `step_app.h`). Needs:
   - `PW_CMD_*` constants (§5.3) and the 8-byte header layout (§5.1).
   - The checksum from §5.1 — **implement it verbatim, it is not a normal sum**
     (seeded `0x0002`, odd bytes added directly, even bytes shifted <<8 with
     carry, then byte-swapped).
   - `0xAA` whitening. **Order matters: build the packet in plaintext, compute
     the checksum over the plaintext with the checksum field zeroed, THEN XOR
     every byte on the way out.** The XOR is a physical-layer thing; the
     checksum is a protocol thing.
   - Transmit via `esp_link_ir_tx()` (already built and working).

2. ⚠️ **KNOWN AMBIGUITY — the checksum byte order.** The documented function
   already byte-swaps its result, and no source states whether the swapped value
   is then stored little- or big-endian into header bytes 2–3. **Getting this
   wrong makes the walker silently ignore our packet, which is indistinguishable
   from "it cannot hear us" — i.e. a false negative on Test A itself.** So build
   BOTH orderings behind a flag and have the probe try each in turn. Do not
   guess one and trust the result.

3. **The Test A probe.** The walker only listens after its Connect button is
   pressed, then advertises `0xFC` 20× over ~2 s. We cannot hear that, so the
   probe should narrate to serial with a countdown ("press CONNECT on the walker
   now"), then send `0xFA` a handful of times spaced ~150 ms, for each checksum
   variant, with a pause between rounds.
   - **The observable is the walker's own LCD**: heard ⇒ it stops advertising
     the moment our packet lands and errors EARLY; not heard ⇒ it runs the full
     ~2 s of advertisements and errors LATE. Early-vs-late is the whole signal.
   - Gate it behind a `PW_PROBE_TEST` flag in `settings_esp_link.h`.

4. **Test B needs the sweep to live on the ESP.** At ~50 packets/s over the link
   a walker session yields only ~100 guesses. Add a command carrying a template
   packet + the session-ID byte offset + a start value + a count, and let the
   ESP increment and re-blast — that takes the link frame out of the inner loop.
   Test B is the low-entropy hypothesis test, NOT an attempt at 2³² (§0).

5. **Free, hardware-less, high-value:** read the RNG seeding path in Dmitry's
   H8 disassembly (`pokewalker.zip`). It answers Test B definitively without
   any of the above.

### Scope reminders

Pokéwalker + emulated Mystery Gift ONLY. TV remote, real-GBC IR and
Pico-Pal↔Pico-Pal IR are all **out** (§9). Gen 2 targets are Gold/Silver **and**
Crystal, two-column offsets from day one. Species > 251 substitutes with a
Lv. 10 Celebi default and **always** confirms on screen first.

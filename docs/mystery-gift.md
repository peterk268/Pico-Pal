# Gen 2 Mystery Gift — virtual IR partner ("Pete")

Emulates the *other* Game Boy in a Pokémon Gold/Silver/Crystal Mystery Gift
exchange, entirely in software. No IR hardware — GSC talks through the CGB's
RP register (0xFF56), and since we are the Game Boy, the peer lives behind
that register. Implementation: [mystery_gift.h](../mystery_gift.h), hooks in
`inc/walnut_cgb.h` (`__gb_read`/`__gb_write` case 0x56), include-order gated
from `main.c` (mystery_gift.h must precede walnut_cgb.h).

## What it does

Every exchange (game allows 5/day, resets daily):

- **Gift item: Rare Candy.** The partner block carries a `which_item` index
  into the ROM's `MysteryGiftItems` table (37 entries). The games' own RNG
  can only roll indices `0x00–0x21`; index `0x22` = RARE_CANDY is a valid
  table entry that is unreachable in normal play — we send it every time.
  Collected from the counter lady at the Goldenrod Pokémon Center the *next
  in-game day*.
- **Trainer House opponent** (Viridian City, B1F): "Pete" with
  Gengar/Suicune/Typhlosion/Ampharos/Lugia/Umbreon (levels 60–66, movesets in
  `mg_party_blk`). The game battles it as trainer class CAL with the partner
  name.
- Pete's trainer ID is randomized per session so the game's
  "one gift per partner per day" list never blocks a retry.

**Limitation:** Gen 2's party block is `{level, species, moves×4}` only — no
DVs. Enemy DVs come from the CAL trainer class table, so the Umbreon cannot
render shiny in battle. Not fixable from the link side.

## How to use

1. Mystery Gift must be unlocked on the save (girl on Goldenrod Dept. Store
   5F; fresh saves start locked, `sMysteryGiftUnlocked = -1`).
2. Main menu → MYSTERY GIFT → "Press A to link IR-Device" → **press A**.
   Pressing A makes the game the IR *sender*; the peer always plays receiver.
3. Game shows "…received a gift" → item next day at Goldenrod PC; Trainer
   House re-arms immediately.

English ROMs only (Japanese carts use 6-byte names → different struct sizes;
the exchange would fail with a checksum/length error, harmlessly).

## Protocol (from pret/pokegold `engine/link/mystery_gift.asm`)

- **Physical layer**: pulse-position coding clocked by the GB timer
  (TAC 65536 Hz). Data bit = spacing between consecutive IR pulses:
  1 timer period (TMA=-12) = 0, two periods = 1; receiver thresholds TIMA
  delta at 0x12 ticks. MSB first. Message = preamble pulse + 8·len data
  pulses + terminator pulse (the terminator doubles as the last bit's timing
  edge).
- **Block** = 3 messages (`{0x5A, len}`, data, 16-bit LE checksum of
  0x5A+len+data) + a 1-byte ack message from the receiver (0x6C = MG_OKAY —
  anything else aborts the session).
- **Hello** = two ~180 µs pulses ~1 ms apart; initiator sends, responder
  echoes the same pair. Runs at session start (role negotiation) and at every
  role switch.
- **Session** = 2 rounds (partner data 20 B, then Trainer-House party 38 B).
  Each round both sides send region prefix 0x96 / region code 0x90 sanity
  blocks plus their payload, with hellos between every role flip — the peer's
  script (`mg_script[]`) is a 20-step mirror of the ROM sender's control
  flow. Crystal uses byte-identical structs, so G/S/C all work.

## Emulator-specific timing (why the constants look odd)

All times are in the core's inst-cycle domain (same accumulation as
DIV/TIMA, so single/double speed both work). The peer's clock is derived
*lazily* from `(DIV<<8)|div_count` on each FF56 access — zero cost in the CPU
hot loop; wrap-safe signed deltas.

- This core reloads TIMA=TMA with no +1 quirk → the ROM's bit spacings come
  out as 768/1536 cycles (12/24 ticks), threshold 1152.
- The core's HALT fast-forwards in LCD-mode-sized chunks (worst 456 cycles,
  VBlank line), so ROM code that sleeps on the timer wakes late by up to
  ~456 cycles. Consequences handled in the peer:
  - **Decode on falling edges**: the ROM's send loop ends each pulse with a
    TIMA-anchored busy-wait, so OFF edges carry ≤ ~290 cycles of jitter —
    inside the ±384 margin. ON edges (halt-timed) can jitter past it.
  - **…except the LAST bit of each message**: its timing edge is the
    terminator pulse, which the ROM holds ON for ~4 timer interrupts, so its
    falling edge is ~512+ cycles late and always misreads as 1 (found on HW
    2026-08-27: every block arrived with only the final bit wrong). The last
    bit is instead classified from the terminator's *rising* edge against the
    reconstructed 768-cycle pulse grid (origin = min over the message's
    falling edges of `off_i − 768·g_i`, +256 rising/falling correction,
    threshold 600): the two hypotheses sit a full 768 apart while halt-wake
    jitter is bounded near ~520, so this is worst-case safe.
  - **Halt-sampled pulses widened**: any pulse of ours the ROM detects via
    halt (hello, preamble, terminator, first data pulse) is ≥ 768 cycles
    wide, since the ROM's worst sampling gap is ~660 cycles.
  - **First-bit spacing stretched**: the ROM anchors its slow timer at its
    (late) detection of our first data pulse, so our first bit uses
    1000/2048 spacing instead of 768/1536 to stay on the right side of the
    1152 threshold for any anchor lateness.

## Recovery / robustness

- Any decode error, checksum failure, or bad ack → peer resets to idle and
  the game shows "Communication error" and returns to the link screen; just
  press A again.
- `EndIRCommunication` writes RP=0x00 (read-enable cleared) → peer resets.
  This fires on every cancel/quit path, so sessions can't wedge the peer.
- Other games touching FF56 can't false-trigger it (needs a clean two-pulse
  hello after ≥ 3000 cycles of quiet), and the read hook now returns proper
  idle IR semantics (bit1=1, no signal) instead of echoing the written byte.

## Config / debug

Top of `mystery_gift.h`: `mg_partner_blk` (name/ID/gift index),
`mg_party_blk` (team). `MG_LOG_ENABLE` (default 1) prints session progress
over UART: hello/session start, per-step resets with reason, the player's
own name+party (fun: the game sends *its* data too), and completion.

## Hardware test checklist

- [ ] Silver: unlock Mystery Gift, run exchange (press A), expect
      "…received a gift" (not "Communication error"); UART shows
      "exchange complete".
- [ ] Next in-game day: Rare Candy from Goldenrod PC counter lady.
- [ ] Viridian Trainer House: fight PETE, verify team/moves.
- [ ] Repeat exchange same day: works (new random ID), up to 5/day, 6th
      politely refused by the game.
- [ ] Cancel with B mid-link, then retry — must recover.
- [ ] Regression: non-Pokémon GBC game + DMG game still boot/play.

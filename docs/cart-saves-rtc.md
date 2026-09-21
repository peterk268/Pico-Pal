# Cart saves and the MBC3 clock — phased validation plan

Written 2026-09-21, **reordered the same day** around what is actually on the
bench. Self-contained handoff, in the same spirit as `docs/cart-flashing.md`:
everything needed to run these phases is here, and each phase names the one
thing it proves and the gate that proves it.

This plan is about the **write** side and the **clock**. The read side is done —
see `docs/cart-dumping.md` §9.2 for the ladder and §9.3 for what remains.

---

## 0. Where we actually are

**Already validated on hardware (do not redo):**

| Step | What | When |
|---|---|---|
| A | Rails: 0 V / 3.3 V / 5.0 V, and 0 V with the ESP in reset | 2026-09-17 |
| B | Shift-register loopback, 16 patterns / 0 mismatches | 2026-09-17 |
| C | Cartridge probe: logo byte-perfect, header checksum recomputes | 2026-09-17 |
| D | ROM dump — Pokémon Red repro, CRC32 stable across two independent reads | 2026-09-18 |
| E | Save dump — `save.sav` written, **and the emulator played the dumped ROM off it at 60 fps** | 2026-09-18 |
| — | Flash repair — two erased sectors reprogrammed, cart back to `crc32=709214AE` | 2026-09-19 |
| **P0** | **Step F round trip — first `/WR` into a cart with SRAM unlocked** | **2026-09-21** |
| **P1** | **Different-content write — the write path provably WRITES** | **2026-09-21** |

**Written but never executed against silicon:**

- ~~`restore_sav()` (`esp_link_cart.c:1370`) — the save write path.~~ **Run and
  passed 2026-09-21**, both round trip (P0) and different content (P1), at
  default timing. Its per-chunk inline read-back verify also works.
- `mbc3_rtc_write()` (`esp_link_cart.c:480`) — the clock write path. Still
  unrun: the Red repro has no RTC, which is exactly why P0/P1 used it. First
  execution is P5, on the Crystal.
- ~~`esp_link_cart_restore_test()` (`sd_handover.h:895`) — the F/G harness.~~
  **Run 2026-09-21**, four times across P0/P1 and the put-the-cart-back boot.
- `cart_rename_to_canonical()` (`sd.h:758`) — it is *called* by the dump test,
  but has never had a CRC32 that actually hits `cart_name_db.h`, so the rename
  has never fired. Re-confirmed 2026-09-21: the Red repro still reports
  `CRC32 matches nothing in the table`.

**Track 1 is now P2 (`cart_app.h`) only.** Everything electrical on the write
side is proven, and none of it needed the timing knobs moved off their defaults.

## 1. Ordering principle

Phases are split into two tracks by what hardware they need. **Everything in
Track 1 can be run today**, on the Pokémon Red repro that step 2's flash repair
restored to byte-identical health. Track 2 is blocked on a Japanese Pokémon
Crystal (ordered 2026-09-21) and a GBA SP.

The Crystal work was originally sequenced first because it unlocks the most.
That was the wrong order for getting anything *done*: it puts every phase behind
a shipping notification, and the single highest-risk operation in the whole
feature — the first `/WR` into a cartridge with SRAM unlocked — is testable now
on a cart we can afford to lose.

**Track 1 → Track 2 is also the right risk order.** By the time Crystal arrives,
the write path will already be proven on a cart whose loss costs nothing, and
the UI will exist to drive it. Crystal's first session then spends its value on
the things only Crystal can prove, rather than on debugging `/WR` timing.

---

# Track 1 — runnable now (Red repro)

## P0 — Step F: the round trip — **PASSED ON HARDWARE 2026-09-21**

**Proves:** the write path — SRAM unlock, `/WR` timing, hold times, lock again —
runs to completion without destroying the cart.

> **Result.** Two consecutive boots, Pokémon Red repro, both `Step F PASS —
> 32768 bytes written to the cart and read back byte-identical`. All three jobs
> reached `state=done(2)` with `last_err=0`, no `first_diff`, and the cart still
> probes `logo=OK  hdr_cksum=0x20 calc=0x20 (MATCH)` afterwards. `SRAM_OFF=1` on
> the post-power-off status, so the invariant held across the write. The restore
> progressed `8192 → 20480 → 32768`, i.e. the bank-select path walked all four
> 8 KB banks. `rtc=0` on this cart, so `mbc3_rtc_write()` remains unrun — as
> intended. **Timing knobs were untouched: `SETTLE_US`/`ACCESS_US`/`CLOCK_HZ`
> all still 0 (defaults), so the write path needs no added hold time.**
>
> **The re-run hazard, found by reading the harness and confirmed by the second
> boot.** The backup is a save-only dump, so the ESP takes the name verbatim —
> the uniquifier only runs for ROMs. Every boot therefore re-dumps the cart over
> the *same* `Saves/<N>_BAK`. After a *failed* write that overwrites the good
> backup with the damaged save, and the harness's own "restore from the backup"
> advice then points at a file that no longer holds the original. Since the test
> fires on every boot, a bare power cycle is enough to do it. **Copy `_BAK` off
> the card before re-running, and keep the pristine save in a folder the harness
> never writes** — which is also what P1 needs (see `_ORIG` below).

```
-DESP_CART_RESTORE_TEST=1 -DESP_CART_RESTORE_I_HAVE_A_JUNK_CART=1
```

**Target: the Pokémon Red repro.** Type `0x13`, genuine 32 KB battery SRAM,
already read from successfully, and expendable. This is the first time `/WR`
ever drives a cartridge with SRAM unlocked, which is exactly how a save dies.

**Do not use the Yellow repro.** It is batteryless — its boot stub copies SRAM in
from ROM banks `0x44-0x47` on every power-up, so anything restored to its SRAM
is overwritten before you see it, and a perfectly good write reads as a failure.
See `docs/cart-batteryless-saves.md`.

The harness dumps the cart's current save to `Saves/<N>_BAK`, restores that same
file, re-dumps to `Saves/<N>_VFY`, and compares. The bytes written are the bytes
already there, so a cart that survives is unchanged.

**Gate:** all three jobs reach `ST_DONE`, and the RAM compares byte-identical
with no `first_diff` reported.

**Note what this deliberately does not test:** the Red repro has no RTC, so
`restore_sav()` skips the 48-byte tail entirely and `mbc3_rtc_write()` still has
never run. That separation is the point — P0 isolates the RAM write path.

> **The Red repro's own game code cannot save** (its SRAM-enable opcode was
> replaced with a call into a bootleg flash handler — see
> `project-repro-cart-patches`). That is irrelevant here: the dumper drives
> `0x0000` itself and never executes cartridge code. It does mean this cart can
> never provide the "a real Game Boy loaded my save" proof, which is why that
> claim lives in Track 2.

## P1 — Different-content write: the phase F cannot replace — **PASSED ON HARDWARE 2026-09-21**

**Proves:** that the write path actually *writes*.

> **Result.** 16 flips planted across all four 8 KB banks (`cart_p1/`, offsets in
> `MUTATIONS.txt`), restored from `Saves/POKEMON_RED_MUT`, read back to `_VFY`:
> `Step F PASS — 32768 bytes ... byte-identical`. The log line reads
> `restoring Saves/POKEMON_RED_MUT/save.sav onto the cart` with **no**
> `(round trip — same bytes back)` suffix, which is how you confirm the
> different-content path actually ran rather than the harness quietly falling
> back to the round trip. The comparison is source-vs-read-back, so PASS here
> means the planted bytes are physically on the cartridge. **The write path
> writes.**
>
> Same boot re-dumped the ROM: `crc32=709214AE`, identical to the value from
> before P0 — so the save writes went nowhere near flash. Step D landed in case
> 6 (`D_REPRO`) as expected for this cart.
>
> Timing knobs were still at their 0 defaults for this too.
>
> **The cart was put back** on the following boot, restoring from
> `POKEMON_RED_ORIG` with the dump test off: `Step F PASS`. The Pokémon Red
> repro is byte-identical to how it started, and all three restore flags are
> back to 0.
>
> **`POKEMON_RED_BAK` on the SD card now holds the MUTATED save**, because the
> put-back boot dumped the cart *before* restoring it and the cart still had the
> flips on it at that moment. The name reads like a good backup and the contents
> are the corrupted version — delete it, or keep that straight. This is the
> `_BAK` trap below, firing on the success path rather than the failure path.
>
> **Reproducing it:** `tools/cart_mutate_save.py <verified.sav> <outdir>` writes
> the `_ORIG`/`_MUT` pair plus a `MUTATIONS.txt` manifest. The pair itself is
> not kept in the repo — it is derived, and it is specific to one cartridge's
> save. What was planted on 2026-09-21 (source `crc32=616AA5D8`, mutated
> `crc32=FC1C5FA8`):
>
> | bank | offset | old → new | | bank | offset | old → new |
> |---|---|---|---|---|---|---|
> | 0 | `0x0001` | `FF` → `A5` | | 2 | `0x4001` | `70` → `2A` |
> | 0 | `0x0ABC` | `FF` → `A5` | | 2 | `0x4ABC` | `00` → `5A` |
> | 0 | `0x1000` | `FE` → `A4` | | 2 | `0x5000` | `10` → `4A` |
> | 0 | `0x1FFF` | `FF` → `A5` | | 2 | `0x5FFF` | `12` → `48` |
> | 1 | `0x2001` | `D7` → `8D` | | 3 | `0x6001` | `00` → `5A` |
> | 1 | `0x2ABC` | `FF` → `A5` | | 3 | `0x6ABC` | `00` → `5A` |
> | 1 | `0x3000` | `FF` → `A5` | | 3 | `0x7000` | `A2` → `F8` |
> | 1 | `0x3FFF` | `FF` → `A5` | | 3 | `0x7FFF` | `01` → `5B` |
>
> **The Red repro's SRAM held no actual save** — banks 0 and 1 read as
> uninitialised noise (no `0x00` bytes at all, ~48% `0xFF`), which is expected:
> this cart's own game code cannot save, its SRAM-enable opcode having been
> replaced by a call into a bootleg flash handler. That does not weaken anything
> here. P0/P1 prove the *transport*, and 32768 bytes surviving a write and a
> read-back prove it whatever the bytes mean. It is in fact mildly useful
> evidence on its own: uninitialised-but-stable content that round-tripped
> identically across power cycles is real battery-backed SRAM, not a floating
> bus.
>
> Three things about that offset choice are deliberate. **Just past each bank
> boundary** (`0x0001`/`0x2001`/`0x4001`/`0x6001`) is what proves the bank
> switch landed rather than every write piling into bank 0. **Each bank's last
> byte** (`0x1FFF`/`0x3FFF`/…) catches a write truncated at the far end. And
> **no new value is `0x00` or `0xFF`** — those are what a dead bus reads, so a
> planted byte that happened to equal one could not be told apart from a
> failure. Offset 0 of the file is skipped for the same reason the method says
> to skip it.

**This is the gap that matters, and it is structural.** Step F restores the
cartridge's own bytes and then reads them back to compare. If `/WR` never
asserted — a dead strobe, a mux stuck on the wrong side, a hold time too short
to latch — the cart still holds those exact bytes, the readback matches, and
**F passes while having written nothing at all.** A no-op write path is
indistinguishable from a working one under a round trip. F proves the sequence
completes and destroys nothing; it cannot prove causation.

**Method,** minimal risk and conclusive:

1. Run P0 first so `Saves/<N>_BAK` exists and is verified. **Done 2026-09-21.**
2. Copy that folder **twice**, to `<N>_ORIG` (untouched) and `<N>_MUT`. Flip a
   handful of bytes in `_MUT` — spread them across all four 8 KB SRAM banks so
   the bank-select path is covered too, and avoid byte 0 of the file so a
   truncated write is not mistaken for a successful one.
3. Restore from `_MUT` via `ESP_CART_RESTORE_SRC`.
4. Read back and confirm the **flipped** bytes are present on the cart.
5. Restore from **`_ORIG`** to put the cart back.

**Why step 5 says `_ORIG` and not `_BAK`, which is a trap rather than a
preference.** The harness backs the cart up *before* every restore, always to
`<N>_BAK`, and save-only dumps take that name verbatim. So the put-it-back run
would first overwrite `_BAK` with the cart's **mutated** contents and then
restore from it — writing the mutations straight back and reporting PASS. The
pristine save has to live somewhere the harness never writes, and `_BAK` is not
that place. (`_ORIG` is also what makes step 3 safe to repeat.)

**The gate reads itself.** With `ESP_CART_RESTORE_SRC` set, the harness compares
`_MUT` against the read-back rather than the cart's own bytes — so `Step F PASS`
*is* the P1 gate, and a no-op `/WR` now fails with a `first_diff` instead of
passing silently. Confirm independently by diffing the `_VFY` folder against
`_ORIG` off the card: it should show exactly the planted flips and nothing else.

**Gate:** the read-back contains the mutations, at the right offsets, in every
bank. Anything less and the write path is not proven regardless of what P0 said.

**Why not just do this first?** P0 is the safety net. If the write path is
catastrophically wrong — stuck bus, wrong chip select — the round trip is the
version that discovers it while writing bytes that were already there. Do the
harmless one first, then the conclusive one.

## P2 — `cart_app.h`: the UI

**Proves:** nothing electrical. It is what turns the feature from compile-time
flags and a serial console into something usable by anyone not rebuilding
firmware — and by P1 both directions of the bus are proven, which is the
precondition for putting a button on it.

Shape: probe → confirm sheet (title, MBC, sizes, `(repro)` tag where it applies)
→ progress → "dumped, added to your library". Needs the SD-busy affordance the
WiFi transfer app already has. It owns the session, and therefore owns calling
`cart_rename_to_canonical()` after `sd_give()` + remount.

**Do the persistence change first and on its own.** `APP_COUNT` is exactly 8 and
`system_settings_t.hidden_apps` is a `uint8_t` (`sd.h:6169`, `sd.h:6246`).
Adding `APP_CART` needs that widened to `uint16_t` — watch the 284-byte
`_Static_assert` — or the Hide Apps row for Cart silently never persists, and
`(1u << APP_COUNT) - 1` truncates to `0xFF` in the sanitiser. It touches
`system.bin`, so land and verify it as a separate change rather than tangled
into the app; a settings-migration bug found alongside new UI is twice the work
to localise.

**The rest of the landmines:**

- Append `APP_CART` **after** `APP_SETTINGS` so persisted `last_used_app` values
  and hidden-apps bit meanings do not shift.
- Pass `ESP_CART_SETTLE_US` / `ESP_CART_ACCESS_US` / `ESP_CART_CLOCK_HZ`
  through. They are runtime wire fields specifically so they can be walked
  without a firmware bump on either chip; hardcoding zeros throws that away.
- Step D case 6 is a quiet `(repro)` tag beside the title, **not** a warning.
- Restore needs a confirm step the dump does not. Dumping is read-only; writing
  is the operation that can destroy a save the user cannot get back.

**Build it against the repro.** Every path except the clock and the canonical
rename can be exercised with what is on the bench, so the UI should be finished
and driving real dumps before Crystal arrives — at which point Crystal's first
session is a *use* of the app rather than a bring-up of it.

---

# Track 2 — blocked on the Japanese Crystal (+ GBA SP)

**What the new hardware unlocks.** Japanese Pokémon Crystal is cart type `0x10`
(MBC3 + TIMER + RAM + BATTERY), 2 MB ROM, 32 KB RAM, CGB-only
(`0x0143 == 0xC0`). It is the first cart here that is simultaneously:

- **Real, not a repro** → the global checksum should match and the CRC32 should
  hit `Pocket Monsters - Crystal Version (Japan)`, already in
  `inc/cart_name_db.h:5926`. First real PASS on evidence case 3/4, and the first
  time the rename path executes. Every repro patches its header, so both checks
  have always had nothing to say.
- **MBC3 with a clock** → first execution of `mbc3_rtc_read()`,
  `rtc_tail_build()` and `mbc3_rtc_write()` on silicon.
- **CGB-only** → exercises the 11-byte title cap (the 16-byte read was fixed
  2026-09-11 for exactly this case; a CGB cart's `0x013F-0x0142` is a printable
  manufacturer code that an uncapped scan walks straight through).

The **GBA SP** is the reference "real Game Boy" — the only thing on the bench
that can make step G's actual claim, that *another machine* accepts the save.

## P3 — First real cartridge (read-only)

**Proves:** steps D and E behave correctly on a cart the database knows, and the
naming contract closes end to end.

```
-DESP_CART_DUMP_TEST=1
```

Set it back to 0 afterwards — the ESP's uniquifier never overwrites, so every
extra boot leaves another `_2`, `_3` on the card.

**Gates:**

1. Probe reports type `0x10`, 2 MB, 32 KB RAM, `has_rtc` true, title capped at
   11 chars.
2. Step D verdict is **PASS via case 3 or 4**, not `D_REPRO`. On a real cart,
   landing in case 6 is a *symptom* — the exact inverse of what it means on a
   repro. If that happens, stop and walk `settle_us`/`access_us`/`clock_hz`
   (`cart-dumping.md` §4.5) before anything else.
3. The rename fires: ROM at `GBC/Pocket Monsters - Crystal Version (Japan).gbc`,
   save folder at `GBC/Saves/Pocket_Monsters___Crystal_Version__Japan_/`. Both
   must move, or the save is orphaned.
4. **`save.sav` is 32816 bytes** (32768 RAM + 48 tail) — the one-line proof that
   `mbc3_rtc_read()` ran and produced something.

If P2 landed, run this *through the app* rather than the test flag. It is the
first end-to-end user-facing dump.

## P4 — Clock read fidelity

**Proves:** the chain `cart registers → rtc_tail_build → sd.h tail read →
gb->rtc_real → in-game clock`.

The comparison needs a reference, so establish one: note Crystal's in-game time
on the SP (and real wall time), dump, load the dump on the console, read the
in-game clock.

**Gate:** console in-game time == SP in-game time + elapsed. `GB_RTC_APPLY_ELAPSED`
(settings.h, default 1) is **forward-only** and needs both timestamps non-zero,
so a fresh dump is the clean case.

**Do not re-derive the clock semantics.** The game reads these registers as a
free-running counter it diffs against *its own baseline in SRAM*. The RAM and
tail must come from the same dump — they do, it is one job. Do not sanity-check
the registers against wall clock; they are not a wall clock, and chasing that
broke Prism and Crystal once already.

## P5 — Step F on Crystal: the clock write, first execution

Same flags as P0, Crystal in the slot. Now the round trip includes the tail, so
halt → write five registers → unhalt → re-latch runs for the first time.

**Gates:**

1. RAM compares byte-identical.
2. **The clock is still running afterwards.** Re-dump the save, wait 60 s, dump
   again, confirm the seconds field advanced.
3. Boot on the SP: in-game time is sane — neither reset to zero nor jumped.

**Gate 2 is the one that matters and it is easy to skip.** If `mbc3_rtc_write()`
leaves `RTC_HALT_BIT` set, the cartridge clock stops dead. Everything looks
perfect that session and the failure surfaces days later as "my berries never
regrow", with no obvious connection to a restore you ran on Tuesday.

**Expected, not a fault:** the restored clock reads a few seconds *behind*,
because real time passes between the dump's latch and the restore's write. The
harness already excludes the tail from its byte comparison for exactly this
reason; do not "fix" that exclusion.

## P6 — Step G: a save from another machine, end to end

**Proves:** the round trip people actually want — play on the console, put it
back on the cart, keep playing on real hardware. P1 already proved the write
path carries foreign content; this proves a *real Game Boy* accepts the result.

```
-DESP_CART_RESTORE_SRC="Pocket_Monsters___Crystal_Version__Japan_"
```

Point it at a folder holding a save the console emulator wrote after real play.
The harness backs up first, but a backup on a card you then reformat is not a
backup.

**Gate:** boot on the GBA SP and the save is there, in-game clock intact. That
is the statement no checksum can make.

**UX finding to capture for the app, not a bug:** restoring a *stale* `.sav`
moves the cart's clock backwards, which stalls Gen 2 daily events — berry
regrowth, the Bug Catching Contest, Kurt's Apricorn balls — until wall time
catches up. It is not damage and not anti-cheat; the stronger claim should not
be repeated. `cart_app.h` should simply note when the tail's timestamp is older
than now.

## P7 — Known limits, to state rather than solve

- **Batteryless repros cannot be restored to** in any meaningful sense. Their
  save lives in flash and is re-copied into SRAM at boot. Detecting this and
  saying so beats writing bytes that vanish. `docs/cart-batteryless-saves.md`
  has the analysis; `tools/repro_analyze.py --extract-save` pulls the save out
  of the ROM image.
- **MBC7 can never be dumped** — it needs cart pin 2, reassigned to the
  accessory port. Accepted up front.
- Multiple save slots per cart are not modelled; the dumper writes `save.sav`
  and the console's slot convention (`save1.sav`…) is unused on this path.

---

## The rule that outranks everything here

**Always write `0x00` to `0x0000` (disable cart SRAM) before the rail drops —
including on abort and error paths.** A rail collapsing under a write-enabled
SRAM corrupts the save. `CART_STATUS`'s `SRAM_OFF` flag is an *invariant*
("SRAM is not write-enabled"), never an event, and it is derived from
`s_sram_enabled` via `sram_flag_sync()`. That bug class has been reintroduced at
a new site once already; if you touch `s_sram_enabled` anywhere, call
`sram_flag_sync()` in the same breath.

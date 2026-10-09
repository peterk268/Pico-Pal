# Cart flashing — writing a ROM back to a cartridge

**Status: steps 1 and 2 DONE. Step 1 PASSED ON HARDWARE 2026-09-18.**

The cartridge's flash chip has been identified: **Macronix `MX29LV320C`/`D`,
bottom boot, 4 MB, x16 die in byte mode**, and ROM-window writes provably reach
it. The command set, sector map and timings are all settled (§4 step 2).

**Step 1b PASSED ON HARDWARE 2026-09-18 — the cartridge is writable.** A program
cycle changed the array and verified (`FF FF FF FF` → `5A A5 3C C3`). That
closes the write-protect and 5 V questions together; **every question this
document opened is now answered.**

**Step 1c PASSED ON HARDWARE 2026-09-18 — erase works too.** Sector erase
completed in **540 ms** and step 1b's four bytes returned to `0xFF`, leaving the
cartridge byte-identical to how it started. **The complete write path, program
and erase, is proven on silicon.**

**Steps 4–6 are implemented (ESP fw 1.33) and awaiting a bench run**:
`esp_link_cart_flash_test()` behind `ESP_CART_FLASH_TEST` +
`ESP_CART_FLASH_I_WILL_DESTROY_THIS_GAME`. See §5.

This is §7.5 / item 6 of `docs/cart-dumping.md` §9.3. Steps 3–6 are still a
plan. Step 1 is `esp_link_cart_flash_id_test()` behind `ESP_CART_FLASH_ID_TEST`.

Read `docs/cart-dumping.md` first for the hardware; this file only covers what
flashing adds on top of it.

---

## 1. Why we want it

The bench cartridge is a **patched bootleg Pokémon Red**. It boots into injected
code and its save routine has the MBC SRAM-enable opcode replaced with a call
into a custom handler that talks to the bootleg's own flash hardware — so it
freezes on save under *any* emulator (confirmed in our emulator and in OpenEmu).
Full diagnosis in `docs/cart-dumping.md` §9.2.

Flashing would let a known-good ROM be written over it, turning a broken repro
into a working cartridge.

**It is not needed to PLAY the game.** A clean ROM already runs on the console.
Flashing only matters for making the physical cartridge itself correct.

## 2. What already works, and what that buys us

Proven on hardware (`docs/cart-dumping.md` §9.2):

| Capability | Status | Where |
|---|---|---|
| Rail + mux (0 / 3.3 / 5 V, and 0 V in ESP reset) | **PASS** | ladder A |
| Shift-register path, both latches, both data regs | **PASS** | ladder B |
| Address bus, `nRD`, mux B path, 5 V translation | **PASS** | ladder C |
| ROM read with banking, ESP → SD over the lease | **PASS** | ladder D |
| Cart SRAM read + `.sav` written | **PASS** | ladder E |
| Cart **write** path (`/WR`, SRAM unlock, hold timing) | written, **NOT RUN** | ladder F/G, `sd_handover.h` |
| Flash **ID probe** (JEDEC `0x90` + CFI `0x98`) | written, **NOT RUN** | step 1 below, `esp_link.c` |

The important one: **`cart_poke()` already drives a full write cycle** —
address latched, data driven, `/WR` strobed with `settle_us`/`access_us` timing.
Flash programming needs no new *electrical* capability, only a new command
sequence layered on top. See `esp_link_cart_poke()` in `esp_link.h` and
`ESP_LINK_CART_ACC_SRAM` for the one flag that picks `CS_SRAM` vs the ROM space.

**Ladder F should be run before any of steps 2–6.** It is the only thing that
proves the write path works at all, and it is written and gated behind
`ESP_CART_RESTORE_TEST` + `ESP_CART_RESTORE_I_HAVE_A_JUNK_CART`. Flashing on an
unproven `/WR` is how you get a half-erased cartridge and no idea why.

**Step 1 is the exception and may be run first.** It cannot lose data — it never
asserts `CS_SRAM` and never issues an erase or program opcode — and if it comes
back with a chip ID then it has *itself* proved `/WR` reaches the cartridge,
which is more than ladder F proves (F only exercises the SRAM path). Run step 1,
then F, then step 2.

## 3. The thing that makes GB flashing awkward

On a Game Boy cartridge the flash chip lives in the **ROM window**
(`0x0000-0x7FFF`), which is *read-only* from the CPU's point of view — writes
there are how you talk to the **MBC**, not the flash. `[0x2000]` selects a ROM
bank, `[0x0000]` enables SRAM, and so on.

On a repro cart the flash chip's `/WE` is typically wired to the cartridge's
`/WR`, so a write to the ROM window reaches **both** the MBC and the flash. That
is what makes flashing possible at all — and also what makes it board-specific:

- The JEDEC unlock addresses are `0xAAA` and `0x555` (or `0x555`/`0x2AA` on some
  parts). Those land inside bank 0 of the ROM window, so they are reachable.
- But the same writes hit the MBC. A write of `0xAA` to `0x0AAA` also lands in
  the MBC's `0x2000-0x3FFF` bank register on some mappers, moving the bank
  underneath you mid-sequence.
- Which of those actually happens depends on the cart's MBC and how its `/WE` is
  wired. **This cannot be reasoned out from the ROM dump; it has to be probed.**

This is why step 1 below is a read-only ID probe and not a write.

## 4. Plan, in strict order

### Step 1 — JEDEC ID probe (READ-ONLY, zero risk) ← start here

**IMPLEMENTED 2026-09-18** as `esp_link_cart_flash_id_test()` in `esp_link.c`,
behind `ESP_CART_FLASH_ID_TEST` (default 1) in `settings_esp_link.h`. It needed
**no ESP firmware change at all** — `cart_peek`/`cart_poke` were already on the
wire, which is exactly what §2 predicted.

It runs from `main()` right after the A/B/C ladder, powers the slot itself and
powers it back down on every exit path. Read the serial log; there is no UI.

**What it issues, and nothing else: `0x90` (software ID), `0x98` (CFI query),
`0xF0` (reset).** No `0x80`/`0x10` chip erase, no `0x30` sector erase, no `0xA0`
program. The flash array cannot change. All pokes go out with `flags = 0`, so
`CS_SRAM` is never asserted and the cartridge's save cannot be touched either.

It walks **four address variants**, and the point of having four is that each
one lands in a *different* MBC register — that is how it distinguishes "the
flash does not answer" from "the mapper ate the write" (open question 1):

| | 0xAA → | 0x55 → | what the MBC sees | undo |
|---|---|---|---|---|
| T1 | `0x0AAA` | `0x0555` | RAM enable (`0xAA` **unlocks SRAM**) | `cart_power(OFF)` |
| T2 | `0x0555` | `0x02AA` | RAM enable | `cart_power(OFF)` |
| T3 | `0x4AAA` | `0x4555` | RAM **bank** select | `0x00 → 0x4000` |
| T4 | `0x5555` | `0x2AAA` | ROM bank + RAM bank select | `0x01 → 0x2000`, `0x00 → 0x4000` |

T3 is the interesting one: a flash part only decodes the low 12 address bits for
command addresses, so `0x4AAA` still reads as `AAA` to the chip while landing in
a completely different mapper register. **If T1 fails and T3 works, the MBC was
the problem** and every later flashing command must use the upper window.

The ID bytes are always read from `0x0000`/`0x0001` — the *fixed* bank-0 window
— so a variant that disturbed the bank register cannot corrupt its own readback.

**Reading the output:**
- The test prints a `reference (normal read)` line first. Every verdict below it
  is a comparison against those four bytes; "no change" means the write did not
  reach the flash.
- `FLASH ID ANSWERED` + a **known** manufacturer name = real. An unknown
  manufacturer byte is printed as **INCONCLUSIVE**, not as an ID, because a
  mapper side effect can also move those bytes.
- If it reaches the CFI section and finds `QRY`, step 2 is answered outright —
  CFI reports device size and erase-block layout directly, with no datasheet
  hunt.
- `*** STILL NOT IN READ MODE after reset` means the chip is stuck in ID mode
  and the whole cartridge now reads as two repeating bytes. Power-cycle before
  believing any later read. This is why the reset is followed by a re-read.

`NO ANSWER from any variant` is the **expected** result if the MBC absorbs
ROM-window writes or the board write-protects the flash (questions 1 and 4).
It is not a bug and it is not a reason to try an erase.

The underlying sequence, for reference — three writes then two reads:

```
write 0xAA -> 0xAAA
write 0x55 -> 0x555
write 0x90 -> 0xAAA        ; enter software ID mode
read  0x0000               ; manufacturer ID
read  0x0001               ; device ID
write 0xF0 -> 0x000        ; exit (reset); some parts want AA/55/F0
```

Everything needed is already on the wire: `esp_link_cart_poke()` for the writes
and `esp_link_cart_peek()` for the reads, both with `flags = 0` so they address
the ROM space rather than SRAM.

Expected manufacturer IDs: `0x01` AMD/Spansion, `0xC2` Macronix, `0x04` Fujitsu,
`0xBF` SST, `0x20` ST/Numonyx, `0x98` Toshiba. Common device IDs on GB repros:
`AM29F016B`, `AM29F032B`, `MX29LV160`, `MBM29F033C`, `S29GL032`.

**Reading back `0x00`/`0xFF`, or the ROM's own first bytes, is the expected
failure** and means the write did not reach the flash — most likely the MBC ate
it. The four variants in the table above are exactly those fallbacks, already
wired up; there is nothing left to try by hand unless all four come back empty.

**Do not proceed past this step until an ID comes back.** Without knowing the
chip there is no way to know the erase granularity or the command set, and
guessing means erasing a cartridge you cannot restore.

### Step 2 — Decide the command set from the ID — **ANSWERED 2026-09-18**

**The probe passed on the first variant.** T1, the textbook `0xAAA`/`0x555`
pair, answered on the bench Pokémon Red repro:

```
reference (normal read) 0x0000: FF 00 00 00
T1 AMD/Macronix standard : AA->0AAA 55->0555 90->0AAA
  in ID mode 0x0000: C2 C2 A8 A8   (normally FF 00 00 00)
```

**Open question 1 is closed: ROM-window writes DO reach the flash on this
cart, through the plain bank-0 window, and the MBC does not absorb them.** That
was the single biggest unknown in this whole document.

**The chip is a Macronix `MX29LV320C`/`D`, BOTTOM boot — 32 Mbit / 4 MB.**

The doubled ID bytes (`C2 C2 A8 A8`, not `C2 A8 …`) are the important detail and
they are not noise. This is a **x16 part strapped into byte mode**: `BYTE#` is
low, so the cartridge's `A0` drives the chip's extra `A-1` input and the chip's
own `A0` comes from cartridge `A1`. Autoselect ignores `A-1`, which is why each
ID byte appears twice.

**Everything downstream doubles.** From the MX29LV320C datasheet (rev 2.2),
byte-mode column:

| | word mode | **byte mode (what this cart needs)** |
|---|---|---|
| unlock 1 / 2 | `0x555` / `0x2AA` | **`0xAAA` / `0x555`** |
| manufacturer ID | `X00` → `C2` | `X00` → `C2` |
| device ID | `X01` → `22A8` | **`X02`** → `A8` |
| CFI query cmd | `0x98` → `0x55` | **`0x98` → `0xAA`** |
| CFI `QRY` | `0x10,0x11,0x12` | **`0x20,0x22,0x24`** |

The first probe run read CFI at the *word*-mode addresses and correctly reported
"no QRY". That was a bug in the probe, not a property of the chip; it is fixed —
the probe now detects the doubling from the ID pattern and strides everything by
2. Re-run it to get the CFI table.

**Command set (byte mode), from the datasheet:**

| operation | sequence |
|---|---|
| reset to read array | `F0` → any |
| autoselect | `AA`→`AAA`, `55`→`555`, `90`→`AAA` |
| CFI query | `98` → `AA` |
| program one byte | `AA`→`AAA`, `55`→`555`, `A0`→`AAA`, `<data>`→`<addr>` |
| sector erase | `AA`→`AAA`, `55`→`555`, `80`→`AAA`, `AA`→`AAA`, `55`→`555`, `30`→`<sector>` |
| chip erase | `AA`→`AAA`, `55`→`555`, `80`→`AAA`, `AA`→`AAA`, `55`→`555`, `10`→`AAA` |

**Sector map — bottom boot, so the small sectors are at address 0:**
eight × 8 KB covering `0x000000-0x00FFFF`, then sixty-three × 64 KB covering the
rest to `0x3FFFFF`. The cartridge header, the entry point and the injected
trampoline documented in `cart-dumping.md` §9.2 all live in the *8 KB* sectors,
which is convenient — the patched bytes can be replaced without erasing the
whole chip.

**Timings:** sector erase 0.9 s typical, chip erase 35 s typical, full chip
program under 36 s typical. Completion is `Q7` data# polling (reads complement
while busy) or `Q6` toggle, with `Q5` as the exceeded-time-limit flag. **Chip
erase alone is 4× the console's 8 s watchdog**, which is why step 4 must run as
an ESP-side job that the console polls, exactly like a dump.

**Only 1 MB of the 4 MB is used.** Pokémon Red is 1 MB and the dump found banks
49-63 erased (`0xFF`), which is consistent: the die is 4 MB, the game uses the
bottom quarter, and the MBC3 can only address 2 MB anyway.

**`MX29LV320C` is nominally a 3 V part** (Vcc 2.7–3.6 V, absolute max 4.0 V) on
a 5 V slot. This is not the blocker it first looks like — see §7 questions 4
and 5, and step 1b below, which settles it by experiment rather than by meter.

### Step 1b — prove a PROGRAM cycle changes the array

**Written 2026-09-18, not yet run.** `esp_link_cart_flash_write_test()` behind
`ESP_CART_FLASH_WRITE_TEST`, in `esp_link.c`.

The ID probe proves the chip *listens*. This proves it *obeys* — a different
question, and the one that decides whether this cartridge can be rewritten at
all. A board that grounds `WP#` answers autoselect perfectly and then silently
ignores every program cycle.

**No erase is involved.** A NOR program cycle only clears bits (1→0), so
programming into already-blank `0xFF` space is legal on its own. That is what
makes this test cheap enough to run before committing to anything destructive.

It programs four bytes (`5A A5 3C C3` — mixed bits, so a partial failure shows
up as a partial pattern rather than as plausible data) at **bank `0x7F`,
`0x7FF0`**: the top of the window an MBC3 can reach, on a 4 MB die holding a
1 MB game. If this board never wired the top address line the select aliases
down to bank `0x3F`, which the dumps also showed blank — both cases land on
unused space.

**The safety interlock is the blank check, not the compile-time flag.** The test
reads its target first and refuses unless every byte is `0xFF`. That is strictly
stronger than a gate: a mis-addressed write cannot land on anything holding
data, because anything holding data is not blank.

Completion uses **`Q7` data# polling** — while the internal algorithm runs,
reads return the complement of `Q7`, and only afterwards the true data — so the
wait is self-terminating and needs no timing constant. In practice it is done
before the first poll: a byte program is ~16 µs typical and each poll here is a
UART round trip.

It **must** run after the ID probe (it consumes the unlock addressing that probe
discovered, and refuses otherwise) and it is placed after `ESP_CART_DUMP_TEST`
in `main()` on purpose: it is the first thing in the ladder that leaves the
cartridge changed, so a backup has to already be on the card.

⚠️ It leaves four bytes programmed in an unused sector, recoverable only by a
sector erase. If the scratch bank aliases into the banks a dump reads, a later
dump's CRC32 will differ from an earlier one — and on a repro that CRC is the
only identity the cart has. Take the backup first.

### Step 3 — Back the cartridge up first, always

A full ROM dump (`ESP_CART_DUMP_TEST`) **and** the save (`ladder E`) before the
first erase. On a repro this is the only copy that will ever exist — the content
matches nothing in `cart_name_db.h`, so it cannot be re-downloaded.

### Step 4 — Erase

Chip erase is one command and slow (tens of seconds). Sector erase is faster and
lets a partial flash be retried. Either way the chip must be **polled for
completion** — `DQ7` toggle or `DQ6` polling per the datasheet — not delayed by a
fixed timeout.

The poll loop is the part most likely to need `cart_job_wait()`-style progress
reporting, since the console watchdog is 8 s and a chip erase is longer. Follow
the pattern already used for dumps: the job runs on its own ESP task and the
console polls `CART_STATUS`, feeding the dog on every poll.

### Step 5 — Program

Byte-at-a-time program is `AA / 55 / A0 / <data>` per byte, each needing its own
completion poll. At ~1 MB that is slow; most parts support a buffered/page write
that is worth using once byte writes are proven.

Banking applies exactly as it does for reading — program bank N by selecting it
through the MBC first.

### Step 6 — Verify

Re-dump and compare CRC32 against the source ROM. This is the one place the
existing machinery already does what is needed: `cart_rom_verify()` in
`sd_handover.h` computes size, CRC32 and the GB global checksum in one pass.

A flash that verifies against a **known-good** ROM is the first cartridge in this
project whose CRC32 will actually match `cart_name_db.h` — which also means the
canonical-name rename path (`cart_rename_to_canonical()`) gets exercised for
real for the first time.

## 4.5 The peek/poke window cannot do the real flash — measured

**This is the finding that shapes all remaining work.**

Steps 1, 1b and 1c all run over `cart_peek`/`cart_poke`, the debug window. That
is correct for them: they touch a handful of bytes and the link round trip is
irrelevant. It does **not** scale to a real reflash.

One byte programmed costs **five link round trips** — `AA`, `55`, `A0`, the data
byte, then at least one poll. At roughly a millisecond each, that is ~5 ms per
byte:

| | via peek/poke | ESP-side job |
|---|---|---|
| one byte | ~5 ms | ~16 µs (datasheet typical) |
| 1 MB ROM | **~85 minutes** | **~30 s** |

The chip is not the bottleneck and never was — the *link* is. The ESP has to run
the program loop locally, reading the source ROM straight off the SD card over
the lease, exactly the way `CART_DUMP` already streams in the other direction.

So the remaining work is **not** more flash bring-up. The electrical questions
are all answered. It is the protocol and job work in §5.

## 4.6 Steps 4–6 as built — IMPLEMENTED 2026-09-18

Everything below §5 described what was *needed*. This is what exists.

**ESP side** (`esp_link_cart.c`): `esp_link_cart_flash_start()` / `JOB_FLASH`,
reached by the new `CART_FLASH_START` (0x24). It re-runs the step-1 variant
ladder locally to establish addressing, reads CFI for the sector map, erases,
programs from the file on the leased card, and verifies.

**Console side**: `esp_link_cart_flash_rom()` in `esp_link.c`, and the harness
`esp_link_cart_flash_test()` in `sd_handover.h` behind `ESP_CART_FLASH_TEST`
**and** `ESP_CART_FLASH_I_WILL_DESTROY_THIS_GAME`. Both default to 0 — this does
not ship armed.

**No existing struct changed.** Progress rides on two new stage-flag bits,
`F_ERASED` (0x40) and `F_VERIFIED` (0x80), exactly as §5 advises: growing
`esp_link_cart_status_t` is a protocol break, spare flag bits are free.

Five decisions that are not arbitrary:

- **Erase everything, then program everything** — not interleaved per sector.
  Interleaving leaves a half-old, half-new ROM that *boots* and misbehaves; this
  leaves a blank cartridge that fails obviously and can simply be re-run. Once
  the first sector goes the old game is unrecoverable either way, so
  obviously-broken beats subtly-broken.
- **Progress is three passes of 0..size** (erase, program, verify), told apart by
  the stage flags, rather than one monotonic count. This is required, not
  cosmetic: `cart_job_wait()` declares a job dead after 20 s without `done`
  moving, and erasing 1 MB is ~23 sector erases at ~0.9 s each. A silent erase
  phase would be declared stalled every single time, on a healthy job.
- **Verify re-reads the array** and compares CRC32 against the source file. The
  per-byte poll during programming reads back through the same command sequence
  that just ran; this is an independent read from the top.
- **Two independent size ceilings**, the flash die *and* what the mapper can
  address. They differ here: a 4 MB die behind an MBC3 that reaches 2 MB, so a
  ROM can fit the chip and still be unreachable.
- **`0xFF` bytes are skipped when programming.** An erased cell already reads
  `0xFF` and a program cycle cannot set bits, so the whole sequence is free to
  omit — and on a padded ROM that is a large fraction of it.

### STATUS: PARKED 2026-09-18 — one unexplained symptom, everything else proven

**Do not restart this by re-reading the datasheet or rewriting the command
sequence. Both are proven correct.** The blocker is a single, sharply-defined
symptom, and the next person should attack *that*, not the parts that work.

**The symptom.** The same sector erase, with byte-identical command cycles:

| driven from | result |
|---|---|
| the console, over `cart_peek`/`cart_poke` (step 1e) | **erases in 601 ms** |
| the ESP-side job (`JOB_FLASH`) | **never completes — 60 s, status `4C,08`** |

`4C,08` decodes as `Q7=0`, `Q6` toggling, `Q5=0`, `Q3=1`, `Q2` toggling — a
textbook *sector-erase-in-progress*. The chip is not refusing (`Q5` would set)
and is not in autoselect. It reports itself as erasing, forever.

**What has been ruled out, with evidence — don't re-test these:**

| ruled out | how |
|---|---|
| Write protection / WP# boot-block lock | step 1d: 15 sectors scanned, **0 protected** |
| The chip, the command set, the addressing | step 1e: both an 8 KB and sector 0 erased from the console |
| `0x0000` colliding with the MBC RAM-enable register | step 1e erased sector 0 through exactly that address |
| Stale autoselect/CFI mode | explicit `flash_reset()` before the erase loop; status is an erase status, not `C2` |
| A slow sector, or a mis-queued chip erase | 60 s timeout: still not done, and a chip erase is 35 s typical |
| Idle-task starvation from tight polling | `flash_wait()` yields; no change |
| Sector-erase time-out window (~50 µs) | 200 µs settle before first poll; no change |
| SPI pin conflict between the SD lease and the cart | SD lease is SPI2 on GPIO 14/25/26/27; cart is SPI3 on 18/23/39 + 4 (5 on v6)/9/10/19/21/22/32/33. **No overlap.** |

**The one hypothesis left, and it is untested: the SD lease is active during the
job and was not during step 1e.** The flash is a 3 V die fed by the cart board's
regulator off the 5 V slot, and CFI reports program/erase wants Vcc 2.7–3.6 V.
An erase charge pump slows sharply near the low limit and can fail to complete
below it. During the job the SD card is powered with CS held low for the whole
lease and the ESP drives two SPI peripherals; during 1e, none of that.

**The experiment that settles it, and the right place to start:** run the step-1e
erase diagnostic **with the SD lease held**. Same proven code, one variable
changed. If it then fails, the fault is electrical and no amount of
command-sequence work will fix it — the answer would be to stage the ROM into
PSRAM or a buffer first and drop the lease before erasing.

### First attempt: FAILED, and what that ruled out

**2026-09-18, `err=-13` (`ERR_ERASE`), `ERASED=0`.** The first sector erase
timed out — ten console progress lines a second apart is exactly one 10 s
`flash_wait` expiring, so the command reached the chip and the array never
returned `0xFF`.

**Step 1d (`ESP_CART_FLASH_PROTECT_SCAN`, read-only) ruled out write
protection.** 15 sectors scanned — all eight 8 KB boot sectors, 64 KB samples
across the 1 MB range, and `0x1F0000` as a known-good control: **0 protected**.

That matters more than a negative result usually does. The hypothesis was the
datasheet's pin-table note 2 — *"the two outmost boot sectors are protected if
WP#/ACC=Vil"* — which on a bottom-boot part means bank 0, the header and entry
point. **That was the one explanation under which this cartridge could never be
fixed.** It is dead; don't revive it.

So the erase reaches a writable sector and still doesn't finish. Two suspects
remain, and the two data points in hand differ in *two* variables at once, which
is why neither explains the other:

| | sector class | confirm cycle via | result |
|---|---|---|---|
| step 1c | 64 KB | cart `0x7FF0` (upper window) | PASS, 540 ms |
| the job | 8 KB | cart `0x0000` (low window) | timeout |

**Step 1e (`ESP_CART_FLASH_ERASE_DIAG`) separates them.** It erases an 8 KB
sector through the *upper* window first (`0x00E000`, bank 3 — the header
survives that one), then sector 0 itself. Both run from the console over
peek/poke, the path 1c already proved, so a double pass localises the fault to
the ESP-side job rather than the chip or the addressing.

It also decodes what the chip is actually saying, which the job did not:
**"timed out" is not a diagnosis; `Q5` is.**

| status | meaning |
|---|---|
| `Q6` quiet | already finished |
| `Q6` toggling, `Q5` low | still working, just slow |
| `Q6` toggling, `Q5` **high** | the internal algorithm **gave up** — a real erase failure |

A bare timeout cannot tell those three apart.

### Running it

1. **Back the cartridge up** — `ESP_CART_DUMP_TEST=1` for **one boot**, then off
   again. The uniquifier never overwrites, so leaving it on accumulates
   `<NAME>_2`, `_3`, `_4` on the card.
2. Set `ESP_CART_FLASH_ROM_NAME` to the source ROM's base name in `/GBC` — no
   directory, no extension. If it does not match, the harness lists the `.gb` and
   `.gbc` files actually on the card and stops without touching the cartridge.
3. Set both `ESP_CART_FLASH_TEST=1` and
   `ESP_CART_FLASH_I_WILL_DESTROY_THIS_GAME=1`, build, flash, boot.
4. **Turn them back off.** It re-erases and re-programs on every boot otherwise —
   a pointless couple of minutes and needless wear.

The one intermediate state worth knowing: **ERASED without ROM_DONE means the
cartridge is currently blank and will not boot.** It is recoverable — fix the
cause and re-run, which erases and programs afresh — and the harness says so
explicitly rather than leaving a bare FAIL.

## 5. Protocol work required

Flashing needs new link commands, or an extension of the existing ones. The
cleanest shape, matching how dump/restore already work:

- `CART_FLASH_ID` — the step-1 probe. Small, synchronous, returns manufacturer
  and device ID plus whatever mode it had to use to get them.
- `CART_FLASH_START` — a long-running job like `CART_DUMP_START`: takes a source
  filename on the SD card (the ESP reads it over the lease, same as a restore),
  reports progress through `CART_STATUS`.

`esp_link_cart_status_t` already carries `done` / `total` / `last_err` /
`stage_flags`, so a flash job can reuse it without a struct change. **Adding a
field to that struct is a protocol break** and costs a lockstep firmware bump on
both chips — see `ESP_LINK_FW_EXPECTED_MINOR` and the stale-image gate in
`esp_link.c`. Prefer new stage-flag bits over new fields.

Version discipline: any ESP change needs `ESP_LINK_FW_MINOR` bumped **and**
`ESP_LINK_FW_EXPECTED_MINOR` raised to match, or the console sees "same version,
up to date" and never flashes the new image. Build with:

```
export PATH=/usr/local/anaconda3/bin:$PATH    # the 3.10 env IDF expects
. ~/esp/esp-idf/export.sh
cd esp32/esp-link && idf.py -DESP_LINK_FW_MAJOR=1 -DESP_LINK_FW_MINOR=<N> \
    -DESP_LINK_SPI_SLAVE_ENABLE=1 -DCART_SPLIT_MISO=1 build
cd ../../build && cmake .. && ninja      # cmake, not ninja alone — see §9.1.2
```

## 6. Safety rules

- **§5.2 still applies.** Cartridge SRAM must be disabled before the rail drops,
  on every path including aborts. `cart_power(OFF)` is what does it.
- **Back up before the first erase** (step 3). Non-negotiable on a repro.
- **Never erase before the ID probe succeeds.** An unknown chip means unknown
  sector layout and unknown completion polling.
- **Poll for completion, never delay.** A fixed timeout that is too short leaves
  a partially programmed sector that reads as garbage.
- Gate the whole feature behind an explicit opt-in flag the way
  `ESP_CART_RESTORE_I_HAVE_A_JUNK_CART` gates restore. Flashing is strictly more
  destructive than restore: restore overwrites a save, flashing overwrites the
  game.

## 7. Open questions for whoever picks this up

**Updated 2026-09-18 after the step-1 probe ran on hardware.**

1. ~~Does a write to the ROM window actually reach the flash on this cart, or
   does the MBC absorb it?~~ **ANSWERED: yes, it reaches the flash.** T1's plain
   `0xAAA`/`0x555` writes into the fixed bank-0 window got an autoselect
   response. The MBC does not absorb them.
2. ~~What chip is it?~~ **ANSWERED: Macronix `MX29LV320C`/`D`, bottom boot,
   32 Mbit / 4 MB, x16 die strapped to byte mode.** See step 2.
3. ~~Does the MBC need a specific bank selected, and does the unlock sequence
   disturb the bank register?~~ **ANSWERED: no, and no.** The unlock addresses
   `0xAAA`/`0x555` both land in the MBC's `0x0000-0x1FFF` RAM-enable window, not
   the bank register, so the bank is never disturbed. They *do* enable
   cartridge SRAM as a side effect — hence the mandatory `cart_power(OFF)`.
4. **OPEN — is there a write-protect on the board?** Unchanged by step 1: an
   autoselect response proves `/WE` toggles and the flash *listens*, but not
   that the array will *change*. Some repros ground `WP#` or tie `RESET#` in a
   way that blocks programming only.
5. **OPEN — 5 V.** The datasheet is unambiguous: `MX29LV320C` runs at **Vcc
   2.7–3.6 V with an absolute maximum of 4.0 V**, and its own CFI table reports
   the same window for program/erase. The slot is 5 V by decision.

**Both are answered by step 1b, and neither needs a multimeter.**

An earlier revision of this section called for metering the flash's Vcc pin
before the first erase. **That was the wrong test and the advice is withdrawn.**
Two reasons:

- These cartridges are *built to run in 5 V Game Boys* and do so for years. A
  die sitting 1 V over its absolute maximum would not survive that, so the board
  is regulating — and a regulator does not care whether the cycle in progress is
  a read or a program.
- More fundamentally, the pin voltage is a **proxy**. It only matters because of
  what it implies about programming. So test programming. A program cycle that
  takes and verifies proves the supply is adequate for programming *by
  definition*, whichever number a meter would have shown.

The one thing normal use genuinely does *not* exercise is program/erase — a Game
Boy only ever reads. That gap is what step 1b closes, by programming four bytes
into flash that is already blank and that the game never uses.

**Step 1b ran on 2026-09-18 and PASSED.** `FF FF FF FF` → `5A A5 3C C3`,
verified. So:

- **Question 4 is closed: there is no board-level write protect**, or it is not
  engaged. The array changes.
- **Question 5 is closed: the supply the die actually sees is adequate for
  programming.** No meter was needed, and none should be reached for again —
  the experiment tested the thing the voltage was only a proxy for.

Had it come back **PARTIAL** — some bits taking, some not — *that* would have
been the marginal-supply signature and the one case where a meter earns its
place. It did not.

---

## Step 2 — REPAIRING a cartridge, and the capability it proves

**PASSED ON HARDWARE 2026-09-19.** `ESP_CART_FLASH_REPAIR` /
`esp_link_cart_flash_repair_test()` (sd_handover.h), driving the new public
`esp_link_cart_flash_program_region()` (esp_link.c).

Step 1e left the Pokémon Red repro with two erased 8 KB sectors — `0x000000`
and `0x00E000`. This put them back from the cart's own dump on the SD card:

```
[cart_rep]   sector 0 @0x000000 (bank 0 $0000): ERASED -- needs repair
[cart_rep]   sector 1..6                       : INTACT (matches the ROM)
[cart_rep]   sector 7 @0x00E000 (bank 3 $6000): ERASED -- needs repair
[cart_rep] 6 intact sector(s) match the ROM -- the file is this cartridge.
[cart_rep]   sector 0: 8108 bytes programmed
[cart_rep]   sector 7: 8080 bytes programmed
[cart_rep] VERIFY PASS -- the repaired sectors match the ROM byte for byte.
```

**The proof is exact, not merely plausible.** The next step in the same boot
probed `logo=OK title="POKEMON RED"` and dumped the whole 1 MB to
**`crc32=709214AE`** — the *same CRC32 the cart had before step 1e erased it*.
The cartridge is byte-identical to how it started. On a repro that CRC32 is the
cart's only identity, so this is the strongest check available.

### Why it was safe

1. **No erase anywhere.** The damaged sectors were already `0xFF`, and a NOR
   program only clears bits, so blank space takes a write directly. Nothing in
   the repair path could widen the damage.
2. **Per-byte blank check.** Already-correct → skip; `0xFF` → program; anything
   else → abort the region.
3. **The source ROM is proven first.** *Every* intact sector must match the file
   before a byte is written. Red's repro differs from a clean No-Intro ROM in
   only two of the eight boot sectors, so a weaker "one sector matches" rule
   would have accepted a clean `Pokemon Red.gb` and written stock bytes into the
   erased sector 0 — a cart with a stock entry point and half a bootleg patch
   set, broken in a way that looks fine until it runs.
4. **No SD lease.** The console reads the file itself and pokes the cart over
   the debug window — the path step 1e's erases succeeded on, not the ESP-side
   job path that still fails `ERR_ERASE`.

### Three bugs it took to get there, all worth remembering

- **`ESP_LINK_CART_PEEK_MAX` is 64.** The first version peeked 128;
  `esp_link_cart_peek()` rejects an over-long length *outright*, which surfaces
  as a bare "read cart FAILED" with no reason attached. **If a cart read fails
  for no visible reason, check the peek length first.**
- **The ID probe's logo gate is circular on a headless cart.** The logo is at
  `0x0104`, *inside* sector 0: erase it and the probe refuses for want of a logo
  → `s_flash_known` stays false → the repair refuses for want of addressing →
  the logo never comes back. The gate is now advisory when
  `ESP_CART_FLASH_REPAIR` is armed, which is safe because the probe's own JEDEC
  answer is a better cart-detect than the logo — an empty slot cannot return a
  manufacturer ID.
- **"No cartridge detected" can BE the damage.** With sector 0 erased, every
  ladder step reports an empty slot on a cart that is seated and answering
  perfectly (`peek 0x0104: FF FF ...`). Recognise it; don't chase a seating or
  bus fault.

### What this unlocks

The repair itself was a one-off, and the flag is back to 0. The **capability**
is not: writing bytes back into a cartridge's flash is now proven end to end —
addressed, programmed, verified, and confirmed by an independent full-dump CRC32.
That is the foundation for writing a save back into a batteryless cart's own
flash save region (the regions `repro_analyze.py` already locates by decoding
the copier). The remaining wrinkle there is the one FlashGBX documents: the save
regions are 8 KB inside 64 KB erase sectors, so writing one means a
read-modify-erase-write of the whole sector — and *that* path does need an
erase, unlike this one.

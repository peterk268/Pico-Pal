# Cart saves and the MBC3 clock — phased validation plan

Written 2026-09-21, **reordered the same day** around what is actually on the
bench. Self-contained handoff, in the same spirit as `docs/cart-flashing.md`:
everything needed to run these phases is here, and each phase names the one
thing it proves and the gate that proves it.

This plan is about the **write** side and the **clock**. The read side is done —
see `docs/cart-dumping.md` §9.2 for the ladder and §9.3 for what remains.

> **2026-09-29 — the clock write is ABANDONED; P5 and P6's clock gate will not
> run.** The MBC3/MBC30 clock-domain crossing is clocked by PHI (MBC3 pin 29 =
> cart pin 2), which this board does not drive. ESP fw 1.51-1.55 were a lab on
> the Crystal JP: writes landed late, scrambled into the wrong registers or not
> at all, latches were never taken inside a session, and one run left the clock
> halted. FlashGBX refuses clock access on MBC3+RAM and MBC30 carts without PHI
> for the same reason. From fw 1.56 `mbc3_rtc_write()` is gone and a restore
> ignores a `.sav`'s clock block; dumps still read the clock (the first read
> after power-up is reliable). The console's clock is the game's clock — see
> `cart_app.h`, OUR RTC IS THE CLOCK. The lab builds are parked in git stash
> "rtc-lab 1.51-1.55".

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

**TRACK 1 IS DONE, and P2 was exercised on hardware 2026-09-22.** Everything
electrical on the write side is proven, none of it needed the timing knobs moved
off their defaults, and the app has now driven a real dump, a real save write and
a real save read end to end. The bugs that run turned up are listed under P2
below; all are fixed and rebuilt.

**One thing Track 1 proves that is easy to misread, so it is stated here.** The
save write path works: `restore_sav()` reads every 4096-byte chunk straight back
and fails on the first mismatch, and P1 planted different content and read it
back against the source. What that does **not** establish is that the cartridge
*keeps* the save — that is a property of the cart, not of the write path, and on
a batteryless repro it is false. Measured on 2026-09-22: a save written to the
Red repro and re-dumped in the next session came back statistically independent
of what went in, i.e. the SRAM's power-on random state. Full evidence in
`docs/cart-batteryless-saves.md` §5e. **A restore that reports success has
written and verified the bytes; whether they survive losing power is a separate
question that Track 1 never asked.**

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

## P2 — `cart_app.h`: the UI  *(LANDED 2026-09-21)*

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

### What actually shipped, and the two places it departs from the plan above

`cart_app.h`, `APP_CART`, a generated `images/cart.png` (rebuild with
`tools/gen_cart_icon.py`), and the Hide Apps row. `ESP_CART_BRINGUP_TEST` and
`ESP_CART_PROBE_TEST` went back to **0**: A/B/C passed on this board in
September and the ladder now runs before the launcher, energises the slot and
blocks for seconds on every boot, which makes the app it was a stepping stone to
unpleasant to use. Turn them back on for a NEW board.

**Departure 1 — the persistence change is two bytes, not a `uint16_t`.**
`hidden_apps` sits at **offset 281**, which is odd, so declaring it `uint16_t`
would have padded it to 282 and every existing `system.bin` would stop reading
byte 281 as the mask — silently resetting everyone's hidden apps. It is now
`hidden_apps` + `hidden_apps_hi`, the low byte stays put, byte 282 was trailing
padding (so it reads back 0 = nothing hidden on an old file), `sizeof` stays 284,
and a `_Static_assert` on the offset locks it. `g_hidden_apps` is `uint16_t` in
RAM. Verified on the host: an old file with `0x21` at byte 281 migrates to
`0x021`.

**Departure 2 — `APP_CART` is 6, not appended after Settings.** It sits beside
Transfer (the other "move data on and off this thing" app), which shifts
`APP_TRANSFER` to 7 and `APP_SETTINGS` to 8. That costs one boot per existing
card, where the saved `last_used_app` and hidden-apps bits name the neighbouring
app before being re-saved. Called deliberately by Peter: four prototypes exist
and nothing has shipped, so carousel order beats a storage format with no
installed base.

**Two sessions per operation, not one.** Probe in a short session, close it, show
the sheet with the card mounted and ours, then open a second session for the job.
A single long session would hold 5 V on the connector and the filesystem away
from us for as long as the user reads the screen — and the app needs a mounted
card at exactly that moment, to list restore sources and to pick a backup folder
name nothing is using. The second session re-probes, which also catches a cart
swapped while the sheet was up (it refuses, rather than writing one game's save
onto another game's cart).

**The `_BAK` clobber trap is closed in the app.** The console uniquifies the
backup folder (`<base>_BAK`, `_BAK2`…`_BAK9`) from the pre-session directory
listing, because the ESP's uniquifier only runs when a ROM is written — a
save-only job takes the name verbatim. All ten taken is a refusal, not a
silent overwrite of the oldest good backup.

**No read-back verify pass in the app, on purpose.** `restore_sav()` on the ESP
reads every byte back as it writes it and fails the job with
`ESP_LINK_CART_ERR_VERIFY` on the first mismatch, so `state == DONE` already
means verified. The harness's extra `_VFY` dump exists to compare against the
SOURCE file, which is a P1 concern, not a user-facing one — and it would litter
the card with a folder per restore.

**Shared code, one copy.** `cart_job_wait()`, `cart_rom_verify()`,
`cart_rom_halves_match()` and `cart_find_dumped()` moved out from behind the test
flags to plain `ENABLE_CART_PORT` in `sd_handover.h`; the app calls them. The
"what actually proves a dump" ranking in particular must not exist twice.
`cart_job_wait()` grew a `tick` callback that OWNS THE DELAY when non-NULL, so
the app runs its own ~33 ms frame loop inside each poll and the clock, battery
and buttons stay alive across a multi-minute dump. Every existing caller passes
`NULL` and behaves exactly as before.

### First hardware run, 2026-09-21 — two bugs, both fixed

**No progress bar during a dump.** `body` is created before the top and bottom
bars, so the bars draw over it, and it carries the default theme padding on top
of that. The bar was aligned at y=108 and landed underneath the bottom bar. The
progress rows now sit at y=52 (text) and y=72 (bar), inside the region the file
transfer app has already proved safe, and the bar is explicitly styled because
the theme's default indicator is nearly the same value as its track.

**"Card copy does not match" on a good dump — it was verifying a STALE FILE.**
`cart_find_dumped()` returned the first candidate name that EXISTS, while the
ESP's `unique_name()` writes to the first that is FREE. On a card that already
held `POKEMON_RED.gb` the app therefore CRC'd the oldest dump of that cart — and
worse, `REPRO_DEPATCH_ON_DUMP` had rewritten that file in place on an earlier
harness run, so it could never match. Fixed by snapshotting the taken names with
`cart_name_taken_mask()` while the card is still ours (the last moment it can be
done) and looking for the candidate that is NEWLY present. The all-nine-taken
case resolves to the last candidate, which is the one `unique_name()` overwrites.
Both CRCs now go to the log on a mismatch, so the next occurrence is one line to
diagnose.

**A successful RESTORE reported a failure — it fell through into the ROM-verify
tail.** `cart_run_job()` returned early for a backup but not for a restore, so
after writing the save it went on to locate a ROM dump, CRC it off the card and
compare against `st.crc32`. A restore writes no ROM, so that field is 0, while
`cart_find_dumped()` cheerfully turned up an earlier dump of the same cart:
`MISMATCH: ESP read crc32=00000000, the file on the card is 709214AE`. The cart
had already verified every byte as it was written. Fixed with an early return,
and the restore result screen now names the folder the previous save was backed
up to — the one thing needed to undo it.

**The Restore row read "none on card" on the first sheet only.**
`cart_scan_saves()` reads the card directly, but it ran at the top of the app
loop BEFORE anything had mounted — the launcher does not guarantee a mounted
card. It then fixed itself on the next pass, because `cart_sess_close()` had
remounted by then, which is the "press it once and it refreshes" symptom. Now
gated on `sd_mount_retry()`.

### Screen wording

**No "Cart" heading anywhere in the app.** `head` holds the SUBJECT on every
screen — the game's title on the sheet, the outcome on the result — so spending
it on the name of the icon the user just pressed was both redundant and the one
place that broke the pattern. The state goes there instead: **"Checking the
slot"** from the moment the app opens — the entry screen and the loop's first
screen deliberately say the SAME thing, because all that sits between them is
the ESP power-up and two different headings just flash past each other. A failed
probe gets an instruction rather than a diagnosis: "Reinsert the cartridge", or
"Reseat the cartridge" + "It didn't read cleanly" when a cart WAS seen but its
header would not read. `detail` stays empty unless it says something the heading
does not — how to put a cartridge in is not that. The top bar still reads
"Pico Pal"; that is the device's name and every app shows it.

**The working dots are driven by real progress, not a timer.** Each blocking
stage of a session (mount, unmount, lease, rail up, probe) steps them on its way
past, so they move because something happened. A timed animation would need a
thread this app does not have, and faking one over a blocking call is precisely
what makes a genuine hang invisible. `s_cart_dots_obj` points at the head on the
probe screen and at the status row during a job, where the head is busy holding
the cart's title.

### Screen geometry — worked out, not eyeballed

Eyeballing it produced a 15 px dead band under the title AND two rows that were
never visible. With `LV_DPI_DEF 130` the default theme's `PAD_DEF` is
`lv_disp_dpx(130,16) = 13` and `BORDER_WIDTH` is 2, so `cont`'s content starts
15 px in — which is exactly what the bars' own ±15 offsets cancel:

```
top bar    TOP_MID    -15, h 20  ->  screen   0..20
bottom bar BOTTOM_MID +15, h 20  ->  screen 124..144
```

The old `body` was 124 tall at +7 and kept the theme's 13 px padding, so its
content began at screen 35 (the dead band) and ran to 146 — under the bottom bar
and off the panel. `msg` at y=92 and the first progress bar at y=108 were both
in that dead zone.

**`body` is now 160x104 with `pad_all` 0, aligned to screen y=20**, so a child's
y is a pixel offset from the bottom of the top bar and the last usable row
starts at `104 - 13 = 91`. Only `body` changed: `cont` keeps the theme padding
the bars are written against, and zeroing THAT is what puts the bars off-screen
(`step_app.h` says the same).

The sheet carries a title, ONE summary line and four action rows. Two header
lines plus four rows does not fit in 104 px, which is why the MBC and the sizes
were merged — `MBC3   1 MB   32 KB save   RTC`. The third line is a CONTEXT line
that describes the selected row, which is a better home for "Writes to the
cartridge" than the footer it used to sit on (where it was invisible anyway).

### The working indicator is a bar, not dots

Dots appended to a CENTRED label change its width, so each step shoved the text
sideways — and since the SD lease takes most of the wait, the text sat still and
then lurched once, which reads as a glitch rather than as progress. A bar moves
without touching a glyph. It is still driven by real progress: each of the five
blocking stages of `cart_sess_open()` steps it. During a job the session owns
the first `CART_OPEN_SPAN`% and the job's own percentage maps into the rest, so
the whole operation is ONE bar that only goes forwards instead of one that
fills, resets and fills again.

### Flash cartridge — placeholder row

`CART_ACT_FLASH` is listed on every cart, greyed even when selected, with the
context line reading "Not available yet"; A swallows the press. The ESP side
(`esp_link_cart_flash_rom`) and the design (`docs/cart-flashing.md`) exist —
nothing here calls them. It is listed now so the sheet's spacing was laid out
for its final row count rather than re-tuned when it lands. It is offered on
every cart because whether a cart is flashable cannot be known without a JEDEC
probe, so a row that appeared and vanished would be worse than one that says so.

### Hot-swapping and batch dumping

**The slot is already dead on every screen the user can act on**, and that falls
out of the two-session design rather than being bolted on: `cart_sess_close()`
runs `cart_power(OFF)` — which is the SRAM disable — before the sheet, the
confirm and the result are drawn. So a cart can be pulled at any of them. What
was missing was saying so, and a way to pick up a swap that happened mid-sheet:

- The sheet's status row reads **"Slot is off - safe to swap"** whenever the
  selected action is not Restore (which keeps its own "Writes to the cartridge"
  warning).
- The result screen says the same and keeps `A: OK`, so a stack of carts is
  **swap → A → A** per cart: A dismisses the result, the loop re-probes, and the
  sheet comes back describing the new cart.
- Swapping while the sheet is already up is no longer an error. `cart_run_job()`
  returns `CART_JOB_SWAPPED` from its re-probe — nothing has been written at
  that point — and the app loops straight back to a fresh probe instead of
  showing "A different cart is in the slot" on a failure screen.

While fixing it: the app now runs `repro_depatch_file()` on a finished dump like
the harness does, **strictly after** `cart_rom_verify()` and after the rename. It
modifies the file, so patching before the compare would manufacture exactly the
mismatch above. A dump that had save patches removed says so on the result
screen.

### On-device checklist

1. Home screen shows Cart between G-Meter and Transfer, with the new icon.
2. Empty slot → "No cartridge in the slot", A retries, B leaves.
3. Red repro → sheet shows the title, `MBC3 + Save`, `ROM 1 MB   Save 32 KB`.
4. Dump → progress bar moves, result names the file, tag reads **(repro)** and
   the ROM lands in `GBC/` with its save in `GBC/Saves/<name>/`. Dump the SAME
   cart twice in a row: the second lands at `_2` and must still verify — that is
   the stale-file regression.
5. B during a dump stops it; B during a restore is ignored (by design).
5b. The result screen offers **A: OK only** and lands back on the sheet. B does
   nothing there: it means "leave the app" on the sheet alone, so it can never
   exit from the screen the user has just finished working on.
6. Back up the save → lands in `_BAK`; do it twice → the second lands in `_BAK2`.
7. Restore → confirm screen appears first; L/R walks the source folders; the
   cart's own folder is offered first; the result reads "Save restored" and
   names the `_BAK` folder (NOT a CRC mismatch — that was the fall-through).
8. Settings → Hide Apps → Cart hides it, and survives a reboot (this is the row
   that proves the two-byte mask migration works end to end).

### Hardware run, 2026-09-22 — what it found

The checklist above was walked on the Red repro. Five defects, all fixed:

1. **"Replace" on a ROM dump deleted the save folder** — `save.sav`, save states
   and screenshots. It was load-bearing, not careless: the ESP's `unique_name()`
   counted a surviving `Saves/<name>` as a taken name, so freeing the index for a
   re-dump meant deleting the folder. Fixed on the other side — `unique_name()`
   and `cart_name_taken_mask()` now test the **ROM file only**. A save folder
   with no ROM is an orphan, not a collision, and re-adopting it on a re-dump is
   the outcome anyone re-dumping a cart they are playing actually wants.
2. **Dumps were named with the folder sanitiser** (`POKEMON_RED.gb`). A ROM
   filename and a save folder are two different rules and are now two different
   functions: `sd_pretty_name()` replaces only what FAT cannot store, so a cart
   dumps as `POKEMON RED.gb`, and the folder stays `sd_sanitise_name()` of that
   — `Saves/POKEMON_RED`. The pair is derived at the point of use on both chips,
   so they cannot drift. `cart_existing_dump()` also checks the old underscored
   name, so a card dumped by an earlier build still gets the "Already dumped"
   prompt.
3. **Checklist item 7 regressed as a consequence of item 2** — the restore source
   list matched folder names against the ROM filename, so the cart's own save
   stopped being offered first. It now matches on `sav_dest`, the same value
   Dump Save writes to. **Anything pairing a ROM with its save must go through
   `sav_dest`, never the base name.**
4. **The progress bar started ~12% full.** `CART_OPEN_SPAN` gave the session open
   the first slice so the whole operation read as one forward-only bar; the cost
   was announcing "Dumping 0%" over a bar already a tenth along. Removed. The
   open phase leaves the bar at zero under the job's own `"<tag>  0%"` label,
   which is the same string `cart_job_tick()` prints — so the first frame reads
   like every later frame instead of being interrupted by "Starting...".
5. **The restore result screen overclaimed.** "Save restored / The cart verified
   every byte" was true and misleading at once — see the note in §0. On a
   cartridge the JEDEC probe identifies as a reproduction, the Write Save confirm
   and the result screen now both carry a grey caveat.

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
- **The MBC3 clock is read-only** (see the note at the top): writing it needs
  PHI on cart pin 2.
- ~~MBC7 can never be dumped~~ — wrong: only its accelerometer needs PHI. ROM
  and EEPROM save are supported from ESP fw 1.56.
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

# Batteryless reproduction cartridges

Why a repro cart's save works on a Game Boy and not in an emulator, what the
patch inside one actually looks like, what this firmware does about it so far,
and what everyone else has already tried.

Status at 2026-09-18: **phase 1 implemented and hardware-tested, phase 2 open.**
The boot-time save destroyer is fixed; saving still freezes.

---

## 1. What a batteryless repro is

A reproduction cartridge has a flash chip instead of mask ROM, and cheap ones
ship with SRAM but **no battery**. SRAM without a battery forgets everything the
moment the slot loses power, so a stock ROM on such a board appears to save and
has lost the file by the next boot.

The workaround the bootleg industry settled on is to patch the game:

- the game still saves to SRAM through its own stock code, then
- injected code **mirrors SRAM into the cartridge's own flash chip**, and
- at boot, injected code **copies it back out of flash into SRAM**.

There is no separate save chip. The same flash die holds the game and the save,
in different sectors. flashcartdb states it plainly: *"the rom is modified to
write the save back to the flash chip when you save your game. When the game
starts, the opposite occurs."*

The mirror routine has to execute from RAM, because a NOR flash part cannot be
read while it is being programmed — so the patch copies a small driver into WRAM
and calls it there. That detail turns out to be the most reliable way to
recognise one of these carts, and it is what the detector in `sd.h` keys on.

On real hardware this is invisible apart from a pause. marcrobledo's patcher
warns: *"When saving, the game might freeze a few frames. This is normal, it's
just the cheap Flash ROM chip doing its magic!"* **Under emulation that pause
becomes permanent** — see §3.

---

## 2. Anatomy of the bench cart (Pokémon Yellow repro)

Measured with `tools/repro_analyze.py` against the dump and a clean
`Pokemon - Yellow Version.gbc`. Header says MBC5+RAM+BATTERY (0x1B), 2 MB ROM,
32 KB RAM; global checksum is the usual patched-constant `0x04C7`.

**This cart is patched differently from the Pokémon Red repro.** Do not assume
one explains the other — see `docs/cart-flashing.md` and the Red notes for that
one, where the MBC SRAM-unlock opcode itself was replaced. Here **all 15 stock
`ld a,$0A / ld [$0000],a` unlocks are intact** and there is not one
`nop / call nn / nop` anywhere.

### 2.1 The boot restore

Entry vector redirected — note the stock vector is `jp $01AB`, **not** `jp $0150`:

```
0x0102   jp $01AB   ->   jp $05FE
```

At `$05FE`:

```
F5           push af
3E 3F        ld a,$3F
E0 B8        ldh [$FFB8],a        ; hLoadedROMBank
EA 00 21     ld [$2100],a         ; ROM bank 63
CD 00 7C     call $7C00           ; installer: copies 512 bytes -> WRAM $C000
CD 00 C0     call $C000           ; THE RESTORE. <-- neutered at load, §4
3E 01        ld a,$01
E0 B8        ldh [$FFB8],a
EA 00 21     ld [$2100],a         ; back to bank 1
F1           pop af
C3 AB 01     jp $01AB             ; the game's real entry
```

The installer at bank 63 `$7C00` is a plain block copy of `$7C80`..`$7E80` into
WRAM `$C000`. The copied routine runs four passes, one per SRAM bank:

```
3E 01 EA 00 60    ld a,$01 ; ld [$6000],a   ; bootleg mapper reg, no-op on stock MBC5
3E 0A EA 00 00    ld a,$0A ; ld [$0000],a   ; SRAM enable (the STOCK idiom)
   ...            ld [$4000],a              ; SRAM bank n
3E 44 ...         ld a,$44+n ; ld [$2000],a ; ROM bank 0x44+n
21 00 60          ld hl,$6000               ; source: the ROM window
11 00 A0          ld de,$A000               ; dest: cart SRAM
01 00 20          ld bc,$2000               ; 8192 bytes
   ... copy loop ...
```

### 2.2 Where the save lives

| SRAM bank | ROM bank | file offset | size |
|---|---|---|---|
| 0 | `0x44` | `0x112000` | 8 KB |
| 1 | `0x45` | `0x116000` | 8 KB |
| 2 | `0x46` | `0x11A000` | 8 KB |
| 3 | `0x47` | `0x11E000` | 8 KB |

So **a full ROM dump of one of these carts already contains the save**.
`repro_analyze.py --extract-save` recovers it by finding the
`ld hl,<src> / ld de,$A000 / ld bc,$2000` copy loop and walking back to the
`ld a,<bank>` that feeds the bank register.

The save *writer* in bank `0x40` confirms the same four banks and carries the
real flash commands: `ld a,$80` (erase setup) at `0x10281B`, `ld a,$30` (sector
erase) at `0x10282D`, `ld a,$A0` (program) at `0x102A39`, `0x102C39`,
`0x102E39`, `0x103039`.

### 2.3 The save mirror

Home-bank routine at `0x0630`, five flash steps:

```
F0 B8        ldh a,[$FFB8]        ; remember current bank
F5           push af
CD 19 00     call $0019           ; injected helper: ld a,$40 ; jp $10F2
CD 00 61     call $6100           ; bank 0x40, flash step 1
CD 20 DF     call $DF20           ; WRAM flash driver  <-- THE HANG, §3
   ... trio repeats for $6200 .. $6500 ...
F1 E0 B8 EA 00 21                 ; restore bank
C3 00 7F     jp $7F00
```

### 2.4 Two things that look like patches and are not

- **The 231 bytes overwritten at `0x0005DB`** are not save code. Bank `0x40`
  `$7E00` holds *that same original function, relocated*, with its relative
  jumps rewritten as absolute ones. The
  patcher needed room in bank 0 and moved the function out.
- **Banks `0x41`–`0x7F` reading as `0xFF`** is erased flash, not a bad dump. 63
  of 128 banks on this cart.

### 2.5 The state of this particular cartridge

- The dumped `save.sav` is **46.3% `0x55` + 46.2% `0xAA`** — unpowered SRAM
  cells settling, not data. Gen 1 checksum invalid.
- The flash save slot is **100% `0xFF`**. A strict whole-dump scan (valid Gen 1
  checksum *and* a plausible player name) found only game text.

There has never been a completed save on this cart. That is consistent with it
only ever having been in the dumper, and it is not evidence that the cart is
broken.

---

## 3. Why it breaks under emulation

Two separate failures, and the destructive one is not the one you notice.

**Failure A — the boot restore eats the save.** The ROM window is decoded as
MBC registers (`__gb_write`, `inc/walnut_cgb.h:1977`), so the cart's flash does
not exist here. The copier reads whatever the ROM image holds at banks
`0x44`–`0x47` — erased `0xFF` on this cart — and writes it over all four SRAM
banks. It runs *after* `read_cart_ram_file()` has loaded the `.sav`, so **every
launch silently destroys the save** and the game reports the file as destroyed.

**Failure B — the mirror never completes.** The save driver writes NOR unlock
cycles into the ROM window, which the MBC decode swallows, then polls for a
Q6-toggle / Q7-complement status that never arrives. The guest spins forever.
FPS keeps counting because the emulator is healthy — it is the Game Boy CPU that
is stuck. Identical signature to the Red cart.

Anything that only tests "does it boot and play" will miss both: the save
routine does not run until you press SAVE.

---

## 4. What this firmware does today

`repro_depatch_batteryless()` in `sd.h`, behind `REPRO_DEPATCH_BATTERYLESS`
(default 1), called at the end of `load_cart_rom_file()`. **Patches the loaded
PSRAM image only — the file on the card is never modified.**

It fixes failure A by NOPing the stub's `call $C000` (3 bytes):

- **Signature** = a ROM-bank select (`ld [$2000|$2100],a`) *followed by* a call
  into `$C000-$DFFF`, scanned forward from the entry target. Either half alone
  is not distinctive enough to patch a ROM on.
- **Why NOP the call and not restore the entry vector** — the rest of the stub
  still runs, so the ROM bank and `hLoadedROMBank` are handed to the game
  exactly as the patcher intended. Restoring `jp $01AB` would mean reproducing
  that setup ourselves. Also, "entry ≠ `$0150`" is *not* a usable repro test:
  real Yellow enters at `$01AB`.
- **The scan stops at the stub's terminating `jp`/`ret`.** Without that bound a
  flat 64-byte window runs past the stub into the save mirror at `0x0630` and
  neuters `call $DF20` by accident. It also makes the patch idempotent.
- **Called after the `DEBUG_PSRAM` verify** on purpose — that compares PSRAM
  against the card, so patching first reports a mismatch on a perfect load.

Validated by an offline harness that compiles the function verbatim out of
`sd.h`: fires on the repro, silent on the clean ROM, ≤3 bytes changed, second
pass is a no-op, plus synthetic negatives. That harness caught the window bug
above. **Keep it and extend it before touching the function.**

Hardware result: the patch fires (`neutered at 0x0609`), the game runs, the
`.sav` survives the launch — and **saving still freezes**, because failure B is
untouched.

---

## 5. Prior art

Worth reading before writing more code — this problem is well-trodden, mostly
on the GBA side.

**FlashGBX (Lesserkuma)** is the closest thing to a reference implementation.
It supports *"Batteryless SRAM save data backup and restore for Game Boy
reproduction cartridges"* from **v4.4 (2025-05-23), GUI-only**, and explicitly
*"mostly requires manual configuration"*; CLI support only landed in **v5.0
(2026-06-06)**. GBA support came earlier (v3.23, 2023-04-06), with a later fix
*"for restoring Batteryless SRAM save data that is smaller than the flash chip's
sector size"* — a real trap for us too, since our four regions are 8 KB inside
64 KB erase sectors. FlashGBX also notes that on such carts *"a full ROM backup
usually includes the save data"*, which matches §2.2 exactly.

**Locating the save region is manual in the documented state of the art.**
flashcartdb's method is: dump the ROM, extract the `.sav` in an emulator, then
hex-search the ROM for matching bytes. It says the save is *"most of the time
near the end"* — which would have **failed on our cart**, where it sits at
`0x112000`, just past the injected firmware and nowhere near the end of the 4 MB
die. Decoding the copier, as `repro_analyze.py` does, is not something these
tools appear to do automatically.

**mGBA PR #2582 (metroid-maniac) — CORRECTION 2026-09-19. It was NOT merged and
it is GBA-only.** An earlier revision of this doc called it "shipped precedent";
that was wrong. The author **closed it himself on 2022-12-09** ("Going back to
the drawing board with this one") after endrift asked for the novel structs to
be folded into the existing savedata structures and reported a crash when the
flashROM save type was selected. The tracking issue **#2517 is still open**,
milestoned 0.12.0, and its author states outright that he is **"ignoring"
GB/GBC bootlegs** because he cannot dump or flash them. The only idea worth
keeping from it is the mechanism: **the ROM overlay lives in the `.sav` file**,
so modified sectors never have to be written back into the `.gb`.

**NO GAME BOY EMULATOR EMULATES THIS HARDWARE. Checked 2026-09-19:**
- **OpenEmu runs GB/GBC on Gambatte**, not mGBA — the mGBA core is not offered
  for GB/GBC there at all (OpenEmu-Silicon #662). Gambatte has no unlicensed or
  flash mapper support whatsoever. So even if mGBA shipped GB flash support
  tomorrow, **OpenEmu would still not run our dump.**
- **SameBoy**: one open issue (#57, "Unsupported mappers"). Not implemented.
- **hhugboy** (tzlion) is the bootleg specialist, but it targets unlicensed
  *mappers* — Sintax, BBD, Li Cheng, Hitek, Vast Fame — not batteryless flash
  save hardware. Windows-only.
- **The GBX footer format cannot describe it either.** GBX 1.0's flag bytes are
  battery / rumble / timer only, and its 25 mapper codes contain nothing for
  flash or rewritable ROM. A metadata-only fix does not exist.

**Consequence: patching the ROM file is not the cheap option, it is the ONLY
portable option.** Option B would make us the first GB emulator to do it, and
it would still only work on our own console.

**flashcartdb independently confirms the SECOND failure mode.** Its guidance for
a dumped batteryless cart is that *"you will not be able to save again and if you
re-load the rom in the emulator, your .sav file will be over written to the
original save that is in the rom."* That is exactly the boot copier from §2 —
so a de-patch must neuter **both** hooks, not just the one that freezes.

**Nobody un-patches.** marcrobledo, metroid-maniac's auto-patcher and
acocalypso's collection all go one way: clean ROM → batteryless ROM. A search
for the reverse turns up nothing but the advice "keep / go back to the clean
dump". The de-patch direction appears to be unexplored.

**Patch families are flash-command-specific.** acocalypso's patch collection
classifies GBC patches by unlock style — `AAA/A9`, `4AAA/A9`, `555/A9`,
`7AAA/A9` — and warns that a patch built for one cart will not work on another:
*"Pokemon Gold en would work on the cartridge Pokemon Gold de would not as the
method is 555/A9."* This is why the Red and Yellow repros are patched
differently, and it is an argument against pattern-matching any single patch
family. marcrobledo's RGBDS patcher is *"only compatible with WR/AAA/A9 cart
types and 64kb flashable sector size"* for the same reason.

**Patch sources:** acocalypso/batteryless-patches (collected from bootlegs, GBC
folder covers Gold/Silver/Crystal and SMB Deluxe), marcrobledo's
game-boy-batteryless-patcher (build-your-own, based on BennVenn's tutorial),
and on the GBA side GBATA, bbsan2k's Flash1M patcher and metroid-maniac's
automatic patcher.

### What the prior art implies for us

1. **Our detection is ahead of the tools.** Nobody auto-locates the save region;
   the documented method is a manual hex search.
2. **Option B is DESELECTED for portability.** It cannot travel — no GB emulator
   implements bootleg flash and none is planning to. It would still be the right
   answer for *our own* console if we wanted the cart's save system to work
   natively, but it does nothing for OpenEmu.
3. **Option A (de-patch the file) is the only thing that makes a dump portable**,
   and the per-patch-family worry is smaller than feared in practice — see the
   measurement below.

**MEASURED ON THE REAL DUMP 2026-09-19 — the de-patch signatures are unique.**
In `POKEMON_YEL.gbc` vs the clean `Pokemon - Yellow Version.gbc`:
- `CD 00 C0` (`call $C000`, the boot restore) — **1 in the dump, 0 in the clean
  ROM.**
- `CD 20 DF` (`call $DF20`, the flash driver) — **7 in the dump, 0 in the clean
  ROM**; 6 of them in bank 0.
So a literal byte match is safe here, and the clean ROM is untouched by it. The
general gate (only sweep once the boot stub has matched) is still right for
other games — a blind sweep for `CD` into `$C000-$DFFF` hits **11 false
positives** in bank 0 of this very ROM, all operand bytes inside real game code.

**A SIXTH CALL SITE, missed by the earlier hand analysis:** there is a *second,
shorter* mirror routine at **`0x0680`** — `ldh a,[$FFB8] / push af /
call $0019 / call $6100 / call $DF20 / pop af / ... / jp $7FC0` — one flash step
instead of five. The five sites at `0x0639/0642/064B/0654/065D` are the long
mirror at `0x0630`. **Patch six sites, not five.**

---

## 5b. `--depatch`, and the two things it taught us (2026-09-19)

`repro_analyze.py --depatch OUT.gbc` writes a portable copy: 8 edits, 23 bytes,
on `POKEMON_YEL.gbc`. Verified — size unchanged, logo and header checksum
intact, nothing touched in `$0100-$014F`, zero `call $DF20` left anywhere, the
clean ROM refused, a second pass a no-op, and no file written on refusal.

**FINDING 1 — bank 0 IS NOT ENOUGH, and this would have shipped broken.**
The plan (here and in `sd.h`) was to neuter the call sites in bank 0. That is
insufficient. Of the five per-step routines the mirror calls in bank 0x40,
`$6200-$6500` are pure installers — push, copy 92 bytes into `$DF20`, pop, ret —
but **`$6100` is not**:
```
$6100  F5 E5 D5 C5     push af/hl/de/bc
       CD 20 61        call $6120      ; install step 1's driver from $6600
       CD 20 DF        call $DF20      ; <-- AND RUN IT, from inside bank 0x40
       21 20 DF ...    ld hl,$DF20 / ld de,$6800 / ld bc,$005C   ; install step 2
```
So `call $6100` from bank 0 still reaches the driver, and the first flash step
still polls a status that never comes. **`0x102107` must be patched too.** Every
call to a proven driver is a flash operation by definition, so `--depatch` now
sweeps the whole ROM, not bank 0. **`repro_depatch_batteryless()` in `sd.h` has
the same gap** — phase 2 there cannot be a bank 0 sweep either.

**FINDING 2 — the discriminator had to be built out of a measurement, because
every cheap rule failed.** Measured on `POKEMON_YEL.gbc` vs clean Yellow:

| candidate rule | repro | clean ROM | verdict |
|---|---|---|---|
| `call` into `$C000-$DFFF`, bank 0 | 17 | **10** | useless |
| prologue `ldh a,[$FFB8] / push af` | 53 | **51** | useless |
| bank carries NOR command addresses | banks 6, 14, 64 | **banks 6, 14** | useless |
| WRAM copy trio `ld hl/ld de/ld bc` | 42 | **36** | useless |
| **trio + copied block drives flash** | **6** | **0** | decisive |

The rule that works does not pattern-match the call site at all; it proves the
**target**. A flash driver must be copied into RAM before it runs (a NOR part
cannot be read while it is being programmed — that is the whole reason these
carts have a WRAM driver), so follow the copy to its source and ask whether the
bytes being installed drive flash. On this cart that yields exactly one target,
`$DF20`, and nothing in the clean ROM.

Family A (Red's overwritten SRAM unlock) is an exact repair — the five original
bytes are known, so no reference ROM is needed. Families B and C are neutered,
not repaired: they were injected into space the original ROM left empty, so
there is nothing to restore to.

## 5c. Both carts done (2026-09-19). Yellow CONFIRMED SAVING in an emulator.

`POKEMON_YEL_portable.gbc` — 8 edits / 23 bytes, crc32 `448C9B1A`. **Saves.**
`POKEMON_RED_portable.gb` — 8 edits / 18 bytes, crc32 `443F7575`. **Saves.**

**BOTH CARTS CONFIRMED SAVING IN AN EMULATOR 2026-09-19.** That is the whole
problem closed: two carts, two different patch families, both portable. Peter
owns no further repro carts, so n=2 is where the sample stops -- see the
compatibility limits below rather than assuming the tool is general.

**The mirror machinery is the SAME PATCHER on both carts, just relocated.** Red
puts the driver at `$DF00` (Yellow `$DF20`), its firmware in bank 0x30 (Yellow
0x40), its mirror at `$3FAF` (Yellow `$0630`) — and it has the identical
`$6100 calls the driver itself` quirk, at `0x0C2107`. The §5b proven-target rule
found all of it with no changes. Red uses `$0AAA` byte-mode unlocks where Yellow
uses `$0555`: different acocalypso patch families, same tool.

**RED ALSO HAS FAMILY A, and it needed a new detector.** The handler at
`0x073D00` scored 1 — its first 256 bytes hold no flash address and no command
byte, because it drives the chip indirectly via the bank 0 mirror:
```
$7D00  di ; push IE/IF/TAC/STAT/NR50 ; halt ; zero them
       call $3FE4        ; the mirror (already dead after the driver patch)
       restore ; ei
       ld a,$0A / ld [$0000],a    ; <-- the SRAM unlock it displaced
       ret
```
**The giveaway is that last part: the handler performs the very unlock it
replaced.** It has to — the patch overwrote the game's copy, so the handler is
the only place left to do it. Measured: 1 hit on the Red repro, 0 on clean Red,
0 on both Yellows. That rule is now worth +4, and it fires where nothing else
does. (Red is therefore ALSO fixed by the driver patch alone — with `$3FE4`
dead the handler is already harmless — but restoring the five bytes is the exact
repair and skips a pointless `di`/`halt` on every save.)

**A BUG THE TOOL FOUND IN ITSELF — re-run any patcher on its own output.**
De-patching writes `00 00 00` over the mirror's calls, and on Red those NOPs sit
next to `CD 19 00 / CD 00 6n`, **manufacturing six `00 CD 00 6n 00` shapes** in
bank 0 that were not in the dump. One, `$6500`, mis-resolved to `0x002500` —
which genuinely holds an SRAM unlock — so a **second pass "restored" 4 bytes
over live game code.** Root cause: `resolve()` maps a banked target using the
call site's own bank, which is meaningless for a call FROM bank 0 INTO
`$4000-$7FFF` (which bank is paged in is a runtime fact). Such sites are now
skipped rather than guessed at. Both portable ROMs are idempotent; both clean
ROMs are still refused.

---

## 5d. On the console: dumps are de-patched on the card (2026-09-19)

**`repro_scan_patches()` in `sd.h` is a straight port of `--depatch`, and it is
proven equal to it**, not just similar: `tools/test_depatch.sh` extracts the
engine verbatim out of `sd.h`, compiles it, applies its patches and requires the
result to be **byte-identical** to `repro_analyze.py --depatch`. Both bench
carts pass, both clean ROMs come back 0, both already-patched ROMs come back 0,
and every case is idempotent. Run it after touching either side.

One engine, two callers:
- **`repro_depatch_batteryless(img, size)`** — load-time, in memory only. The
  safety net for dumps made before this existed. Replaces the old phase-1-only
  version, so the bank-0 gap from §5b is gone from the console too.
- **`repro_depatch_file(path, crc)`** — writes the patch to the card, called
  from the dump flow (`sd_handover.h`, step D2) behind `REPRO_DEPATCH_ON_DUMP`.

**It does not rewrite the ROM.** The patch is ~20 bytes, so it seeks to each
hook and writes 3–5 bytes: milliseconds, no watchdog nursing, no temp file, no
rename dance. A 2 MB rewrite would have needed all three.

**There is no undo file.** Until 2026-09-22 this wrote a `.rpx` sidecar beside
every de-patched dump — the original bytes and the original CRC32, which on a
repro is the cartridge's only identity since the header's global checksum is a
junk constant — and wrote it *before* the patch, so a power cut could at worst
leave a record of a change that had not happened.

It is gone. Nothing ever read it, and the undo it protected is not the one
anyone performs: the patched original is still on the **cartridge**, so
reverting means putting the cart back in with `REPRO_DEPATCH_ON_DUMP` off and
dumping it again. Two files per dump for that is clutter on the card. What moved
is now only in the log:

```
[repro] de-patched GBC/POKEMON_RED_4.gb on the card: 8 hook(s),
        original crc32 709214AE
[repro]   0x003FAF  save mirror neutered  CD..  ->  00..
```

`repro_sidecar_path()` survives for exactly one reason: the cart app unlinks a
stale `.rpx` when it replaces a dump, so cards written by an older build clean
themselves up. The extension was *replaced* rather than appended (`NAME.rpx`,
not `NAME.gbc.rpx`) because the ROM picker globs `*.gb*` — which is why the
stale files are named the way they are.

**Deliberately NOT done at load time on the card.** Patching the card only after
a dump means the console never rewrites a ROM the user put there themselves.

### HARDWARE PASS 2026-09-19 — the whole chain, end to end

A real dump of the Pokémon Red repro, straight off the console:

```
[cart_dump] Step D PASS (REPRO): ... crc32=709214AE
[repro] de-patched GBC/POKEMON_RED_4.gb on the card: 8 hook(s),
        original crc32 709214AE
[repro]   0x003FAF  save mirror neutered          (x6)
[repro]   0x073B6A  SRAM unlock restored
[repro]   0x0C2107  firmware flash step neutered
[cart_dump] Step E PASS — GBC/Saves/POKEMON_RED_4/save.sav is 32768 bytes
```

Eight hooks, exactly as `--depatch` predicted offline, including the
`0x0C2107` site inside bank 0x30 that a bank 0 sweep would have missed. The ROM
then loaded, ran at 60 fps, and **saved**. Both bench carts are done:
dump → de-patch → portable `.sav`, with no desktop step anywhere in it.

**Cart dumps now come off this console already portable.** That was the whole
objective, and it is met.

---

## 6. Open, for the next session

- **Phase 2 in `sd.h`, now with §5b's corrections:** there are **seven** driver
  call sites to neuter, not five — six in bank 0 (`0x0639/0642/064B/0654/065D`
  plus the second short mirror at `0x0689`) and **`0x102107` inside bank 0x40**,
  which a bank 0 sweep cannot see and without which the cart still hangs. Use
  the proven-target rule from §5b rather than a byte sweep; `--depatch` is the
  working reference. Extend the harness first; the clean ROM must still come
  back 0 bytes changed.
- **Reconsider option B** in light of mGBA PR #2582. If the overlay lives in the
  `.sav`, modelling the flash may be both more correct and not much more work
  than chasing patch families — and it would cover the Red cart too.
- **Patching the ROM on the card** (portability to OpenEmu et al.). Sound idea,
  but: do not bake a patch in while the patch set is incomplete; the raw dump is
  the artifact of record and on a repro its CRC32 is the cart's only identity,
  so keep the original or store the original bytes + CRC32 in a reversible
  sidecar; and dump time is the wrong *only* place, since dumps already exist —
  expose it over any ROM from `cart_app.h` / the ROM menu too.
- **`cart_app.h`:** label a batteryless cart. Its dumped save is meaningless and
  a save restore to it will not stick (the boot copier overwrites SRAM from
  flash on the next power-up), while ladder F will still report PASS because it
  reads back what it wrote inside the same power session.

---

## Sources

- [FlashGBX changelog](https://github.com/lesserkuma/FlashGBX/blob/master/CHANGES.md)
- [Clone and Repro Cart Problems — Flash Cart DB](https://www.flashcartdb.com/index.php/Clone_and_Repro_Cart_Problems.html)
- [mGBA PR #2582 — 128kB SRAM and FlashROM saving (bootlegs)](https://github.com/mgba-emu/mgba/pull/2582)
- [acocalypso/batteryless-patches](https://github.com/acocalypso/batteryless-patches)
- [acocalypso GBC patch notes](https://github.com/acocalypso/batteryless-patches/blob/main/patches/GBC/README.md)
- [marcrobledo/game-boy-batteryless-patcher](https://github.com/marcrobledo/game-boy-batteryless-patcher)
- [metroid-maniac/gba-auto-batteryless-patcher](https://github.com/metroid-maniac/gba-auto-batteryless-patcher)

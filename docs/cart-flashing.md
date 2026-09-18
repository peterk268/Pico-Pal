# Cart flashing — writing a ROM back to a cartridge

**Status: NOT STARTED.** This is §7.5 / item 6 of `docs/cart-dumping.md` §9.3,
written up as a self-contained handoff so it can be picked up in a fresh
session. Nothing in this document has been run on hardware.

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

The important one: **`cart_poke()` already drives a full write cycle** —
address latched, data driven, `/WR` strobed with `settle_us`/`access_us` timing.
Flash programming needs no new *electrical* capability, only a new command
sequence layered on top. See `esp_link_cart_poke()` in `esp_link.h` and
`ESP_LINK_CART_ACC_SRAM` for the one flag that picks `CS_SRAM` vs the ROM space.

**Ladder F should be run before any of this.** It is the only thing that proves
the write path works at all, and it is written and gated behind
`ESP_CART_RESTORE_TEST` + `ESP_CART_RESTORE_I_HAVE_A_JUNK_CART`. Flashing on an
unproven `/WR` is how you get a half-erased cartridge and no idea why.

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

Ask the chip what it is. The standard software-ID sequence is three writes then
two reads:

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
it. Then try: bank 0 explicitly selected first; the alternate `0x555`/`0x2AA`
address pair; and `0x4AAA`/`0x4555` (same low bits, upper ROM window).

**Do not proceed past this step until an ID comes back.** Without knowing the
chip there is no way to know the erase granularity or the command set, and
guessing means erasing a cartridge you cannot restore.

### Step 2 — Decide the command set from the ID

Sector size and erase commands differ per family. A `0x016B`-class AMD part is
64 KB uniform sectors; `MX29LV160` is boot-block (mixed 8 KB / 64 KB). Get the
datasheet for the exact ID before writing anything.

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

1. Does a write to the ROM window actually reach the flash on this cart, or does
   the MBC absorb it? Step 1 answers this and everything else depends on it.
2. What chip is it? Unknown until step 1.
3. Does the MBC need a specific bank selected for the unlock addresses to land
   correctly, and does the unlock sequence itself disturb the bank register?
4. Is there a write-protect on the board (some repros ground `/WE` or need a
   jumper)? If step 1 returns an ID but programming never takes, suspect this.
5. Does this cart's flash tolerate 5 V programming? The slot is 5 V by decision
   (`docs/cart-dumping.md` §2); some 3.3 V parts are 5 V-tolerant for reads but
   not for programming. The `MX29LV160` in particular is a 3 V part.

Question 5 is the one that could damage hardware rather than just fail, so
resolve it from the datasheet once the ID is known — before the first erase.

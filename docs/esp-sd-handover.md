# SD bus handover to the ESP32 (cart dumping prep)

Plan for letting the **ESP32 master the shared SPI0 bus and talk to the SD card
directly**, with the RP2350 acting as the **lease manager** over the UART
control link. First consumer: cart dumping (ESP writes the dump to SD without
round-tripping every byte through the RP2350). Later consumer: wireless file
drop ("Transfer Files" app — ESP serves the card over WiFi using the exact same
lease primitive).

Status: **Phase 0 HARDWARE-VALIDATED 2026-08-28**, ESP firmware **1.24**. Full
PASS: stage flags `0xFF`, all three sector-0 fingerprints agreeing at
`A115AC13`, and the card naming itself `mfg=0x03 oem=SD name=SC16G` (a real
SanDisk 16GB, consistent with the 15193 MB the RP2350 reports). The
**active-HIGH `IOX_SD_CS`** assumption was confirmed correct, and re-initialising
an already-initialised card with CS pinned low works exactly as designed — which
is the whole premise of the lease.

`ESP_SD_BRINGUP_TEST` is now **0**; set it to 1 to re-check the lease after
touching `esp_link_sd.c`, the SPI slave park/resume, or the shared-bus wiring.
It is an RP2350-side flag only, so toggling it needs no ESP version bump.
Companion docs:
`esp-spi-link.md` (fat-pipe slave link this has to coexist with),
`ir-and-pokewalker.md` (the phase-0-first pattern this follows).

## 0. Why the handover works electrically

Everything already on the bus is CS-gated, and **every CS is under RP2350
control on the IOX** (`gpio.h`):

| Device | Select | Idle | Notes |
|--------|--------|------|-------|
| SD card | `IOX_SD_CS` (P10) | 0 | **active-HIGH select** — board inverts to the card's nCS (`sd_spi_select()` writes 1) |
| LCD | `IOX_LCD_nCS` (P11) | 1 | active-low, deselected by default |
| ESP SPI slave | `IOX_ESP_nCS` (P12) | 1 | active-low; slave Hi-Zs MISO when deselected (CS-gated reroute, see esp-spi-link.md) |
| Accessory | `IOX_ACCESSORY_nCS` (P17) | input/1 | leave alone |

The ESP's fat-pipe slave pins sit directly on the shared net (SCK=14, MOSI=25,
MISO=26). Nothing stops the ESP from tearing down its **slave** and re-initing
SPI2 as a **master** on those same pins: drive SCK/MOSI, read MISO. Master mode
also doesn't suffer the slave-mode GPIO-matrix clock ceiling — the master can
compensate input delay (`input_delay_ns`), so SD-class clocks (10–20 MHz) are
realistic. (The RP2350's 25 MHz SD hang was an RP2350 PSRAM-DMA problem, not a
card limit — see project_sd_25mhz_hangs.)

The RP2350 releases the bus by detaching its pads: `gpio_set_function(SCK=2,
MOSI=3, GPIO_FUNC_SIO)` + dir input → Hi-Z. MISO (GPIO4) is already an input;
**keep its pull-up** (SD DO wants it). On reclaim, restore `GPIO_FUNC_SPI` +
the driver's fast slew/drive settings (`my_spi_init` in
`ext/FatFs_SPI/sd_driver/spi.c` — mirror what it does).

## 1. CS: assert ONCE per session, hold it low the whole time

The user's instinct is right, and it's even better than "hold it for the
session with some toggles": **zero mid-session CS traffic is needed at all.**

- SD **SPI mode allows CS to stay asserted across any number of commands** —
  CS is not a per-command delimiter. Drivers already hold it low across whole
  multi-block CMD18/CMD25 transfers; a session is just that, longer.
- The only place the spec wants CS *high* is the ≥74 dummy clocks **at
  power-up**, before the card first enters SPI mode. But on this board the
  RP2350 has **always already done full init by the time a session starts**
  (`sd_boot_gate()` refuses to boot without the card), and a card that has
  entered SPI mode **stays in SPI mode until power-cycle — even across CMD0**.
  So the ESP can re-run CMD0/CMD8/ACMD41/CMD58 with CS pinned low and it works;
  no CS choreography, no UART round trips per operation.
- Consequence: the slow path (UART → RP2350 → I²C → IOX, ~ms) runs **exactly
  twice per session**: assert at TAKE, deassert at GIVE. The latency concern
  dissolves.

Holding CS low does mean the SD owns MISO for the whole session — fine, the
whole bus is leased anyway, and LCD/ESP-slave stay deselected.

**ESP-side driver (decided at implementation):** Phase 0 uses a **hand-rolled
raw SD-over-SPI layer** (`esp_link_sd.c`), not IDF's `sdspi`. Phase 0's job is
proving the handover, and a raw driver has no opinions about chip selects, bus
locks or card power to fight us on. It also removed the need for a dummy CS
GPIO entirely: the IDF SPI *device* is configured with `spics_io_num = -1`, so
nothing on the ESP drives any chip select at all. Phase 1 can still adopt
`sdspi` + `esp_vfs_fat` for the filesystem (with `spics_io_num = -1` the same
way) — that decision is now independent of the handover working.

Every ESP transaction is **full duplex with an explicit all-0xFF transmit
buffer**, because an SD card requires MOSI held high while it drives data back;
a NULL tx buffer would not guarantee that. Full duplex also keeps the IDF master
off its dummy-bit compensation path, which it cannot combine with full-duplex
transfers — that costs clock headroom we do not need at 8 MHz.

## 2. Session protocol (RP2350 orchestrates — only it can reach the IOX)

New UART commands in `esp_link_proto.h` (0x13+ free after IR's 0x12):

| Cmd | Dir | Meaning |
|-----|-----|---------|
| `SD_TAKE` | RP→ESP | "bus is yours": ESP tears down SPI slave (CS ISR + task quiesced), inits SPI2 master, ACKs. RP2350 has already unmounted + Hi-Z'd its pads + **asserted SD CS** before sending. |
| `SD_GIVE` | RP→ESP | ESP flushes/unmounts its FS, CMD13-waits card not busy, kills master, restores the SPI slave, ACKs. RP2350 then deasserts CS, re-attaches pads, remounts. |
| `SD_STATUS` | RP→ESP | poll: state machine stage, card OCR/type, sectors read/written, bytes done vs total (progress bar), last esp_err. This is also the debug window (ESP console is UART0 = the link), same pattern as `GET_SPI_STATS`. |

Order matters at TAKE: assert CS **before** the ESP starts clocking (card must
be selected from its first CMD0), and Hi-Z the RP2350 pads **before** the ESP
drives SCK (no drive fight). Both are naturally satisfied by doing all RP2350
steps first, then sending `SD_TAKE`.

RP2350-side sequence (`esp_link_sd_take()` / `esp_link_sd_give()`):

```
TAKE:  finish+flush SD work → f_unmount → UI to static session screen
       → hold_power() → Hi-Z GPIO2/3 → gpio_write(IOX_SD_CS, 1)
       → SD_TAKE → wait ACK
GIVE:  SD_GIVE → wait ACK (long timeout: FS flush)
       → gpio_write(IOX_SD_CS, 0) → re-attach GPIO2/3 (FUNC_SPI + slew/drive)
       → mount_sd() retry loop → refresh UI → release_power()
```

Failure = **force reclaim**: on any UART timeout, run the GIVE tail anyway
(deassert CS, re-attach, remount — mount does a full re-init from CMD0). Card
data risk is the ESP dying mid-multiblock-write; FatFs on the RP2350 already
survives the same class of interruption as a power loss.

## 3. What the RP2350 does during a session

- The bus is gone, so: no LCD writes, no SD, no game/music. Sessions run only
  from a **dedicated blocking screen** (same shape as the "Updating
  Co-Processor" flash UI): draw "Dumping cartridge… / Transfer mode", then stop
  touching SPI. The ILI9488 self-refreshes from GRAM (project_display_freeze_dm)
  so the panel stays lit without traffic.
- Buttons (IOX) and battery monitor are on **I²C1** — unaffected. B = cancel
  (send `SD_GIVE` early). UART is free for `SD_STATUS` progress polls
  (e.g. 4×/s) — after reclaim, redraw isn't possible *during* the session, so
  progress rendering must either (a) pre-draw a coarse bar by briefly
  re-attaching LCD… **no** — keep v1 simple: static screen + LED blink or
  post-hoc result screen. Progress-on-screen can come later by leasing the bus
  back for 20 ms between dump chunks if it's ever worth it.
- **Wrap the session in `hold_power()`** — a switch flip mid-write must not cut
  power under the ESP (same reasoning as ESP flashing; see project_power_hold).
  Check battery level before starting a long dump, like the flasher does.

## 4. Coherence rule

**Exactly one FatFs owner at a time.** RP2350 `f_unmount`s before TAKE and
remounts after GIVE; the ESP mounts only inside the session and unmounts before
ACKing GIVE. Never both. (This is the same rule WiFi transfer will need — the
lease primitive is the deliverable here, cart dumping is just its first user.)

Recovery caveat on ENABLE_ESP boards: **SD power-cycle is impossible** (P16 is
the ESP boot strap; SD is hardwired-enabled), so a wedged card can only be
recovered via CMD0 re-init or a whole-unit power cycle. Don't design anything
that relies on toggling SD power.

## 5. Phases

**Phase 0 — handover proof — DONE, HW-VALIDATED (`ESP_SD_BRINGUP_TEST`, sd_handover.h):**
runs after `sd_boot_gate()` and the ESP link bring-up. Sector 0 is fingerprinted
with CRC32 **three times** — by the RP2350 before the lease, by the ESP during
it, and by the RP2350 again after the reclaim — and the test passes only if all
three agree, plus the CID read back:

| Check | What it rules out |
|-------|-------------------|
| before == esp | the ESP wasn't really clocking this card (and our pads did release, or it would have been fighting us) |
| before == after | the card didn't survive, or the pads didn't re-attach |
| CID present | a floating bus reading back all-0x00/0xFF impersonating success |

The reclaim path forces `sd_mark_uninitialized()` before remounting, so our side
does a full CMD0/CMD8/ACMD41 bring-up rather than trusting cached state — the
ESP ran CMD0 on that card, and this is what production reclaim will do anyway.

Files: `esp_link_proto.h` (commands + `esp_link_sd_status_t` + shared
`esp_link_crc32`), `esp_link.c` (take/give/status + pad Hi-Z/reclaim),
`sd_handover.h` (the test — separate because it needs FatFs, which `esp_link.c`
stays clear of), `esp32/.../esp_link_sd.c` (the ESP master + raw SD layer),
`esp_link_spi.c` (`esp_link_spi_park/resume`).

**First-run bug, fixed in 1.23 — SD commands need a lead-in idle byte.** CMD10
(SEND_CID) came back as `0x3F`. That passed the "bit 7 clear" test for an R1 but
is not a valid one: bits 0–5 all set would mean idle + erase-reset +
illegal-command + CRC-error + erase-sequence + address-error simultaneously.
`0b00111111` — two zero bits then six ones — is the tail of the card's previous
output **sampled off the byte boundary**. A card needs 8 clocks of separation to
finish an operation and realign before the next command, and CMD10 is the only
command in this flow that directly follows a data block; every other command was
preceded by a previous command's 20 trailing `0xFF` bytes and so worked by
accident. Fix: `SD_CMD_LEAD` puts one idle byte before *every* command frame, so
the separation is unconditional rather than incidental, plus one trailing idle
byte after a data block (a multi-block read in Phase 1 is not always followed by
a command). Worth noting the debug channel earned its keep here: `last_cmd` +
`r1_history` in `SD_STATUS` identified this from a single boot log.

Watchdog: the test widens the dog to 8 s for the session and restores
`WATCHDOG_STARTUP_TIMEOUT_MS` after — the ESP's card init alone is allowed 1.5 s,
far past the 750 ms startup window. It also wraps the session in
`hold_power()`.

**Phase 1 — ESP filesystem write — WRITTEN, awaiting hardware.** Done not via
`esp_vfs_fat`'s sdspi host but as a custom `ff_diskio` driver over the Phase-0
block layer (`esp_link_sd_fat.c`): sdspi wants to own the chip select, card
power and card init, and all three belong to the RP2350 here. `SD_TAKE` gained a
real `MOUNT` mode; `esp_link_sd.c` gained CMD9 (capacity from the CSD),
CMD18/CMD25 multi-sector streams and a polled write data-response. `SD_SELFTEST`
writes a 1 MiB file, reads it back and reports timings + CRC32, and the RP2350
verifies the same file through its own FatFs after reclaiming
(`ESP_SD_FS_BRINGUP_TEST`, sd_handover.h). See `docs/wifi-file-transfer.md` §7.

Two things Phase 0 leaves on Phase 1's desk, both already understood:
1. **Close the MISO overlap window** (§6.1) before real writes are in flight —
   split GIVE into "finish + drop the master" and "resume the slave", with the
   RP2350 deasserting the card between the two.
2. **Raise the session clock.** Phase 0 ran at the conservative 8 MHz default and
   never measured throughput. `SD_TAKE` already carries `clock_hz`, so this can
   be swept from the RP2350 with no ESP reflash.

**Phase 2 — cart dump integration:** dump source (accessory-port cart reader)
feeds the ESP; ESP streams to `ROMs/<title>.gb(c)` with the session screen +
cancel + result UI. Details depend on the accessory design — separate plan.

**Phase 3 — File Transfer app (WiFi) — WRITTEN, awaiting hardware.** Done BEFORE
phase 2, at the user's call: cart dumping needs an accessory-port reader that
does not exist yet, and nothing in the WiFi path depends on it. The ESP hosts a
WPA2 SoftAP (no keyboard on this device, so it never joins a network) and serves
the leased card as a web file manager at 192.168.4.1. Full design, the
Bluetooth-vs-WiFi RAM story, and the hardware checklist are in
**`docs/wifi-file-transfer.md`**.

One correction to §3 above that this phase established: the session screen does
NOT have to be static. Pixels reach the panel over the DPI path core1 scans out
of `lvgl_fb`; only ILI9488 *command* writes use the leased SPI bus. An app that
issues none of those can keep its screen fully live for the whole lease, which
is what the File Transfer app does.

## 6. Open questions / risks

1. **ESP slave restore after GIVE** — RESOLVED as planned: `esp_link_spi_park()`
   only masks the CS interrupt and calls `spi_slave_free()`; the slave task is
   left alive (blocked on its notify) and the CS ISR stays installed. Nothing is
   destroyed, so the CS-woken arming and MISO signal-reroute gating cannot be
   regressed by a resume. Safe because the RP2350 keeps `IOX_ESP_nCS`
   **deasserted** for the whole lease, so the CS ISR never fires and the slave
   task can't wake and race the master.
   **Residual — CLOSED (ESP fw 1.28, the split give). HW-validated 2026-09-01.**
   `spi_slave_initialize()` inside resume drives MISO for a few µs before
   `miso_release()` Hi-Zs it. The point this understated: an SD card in SPI mode
   drives DO push-pull for as long as its chip select is asserted — it does
   **not** tristate between commands — so this was not merely an idle-bus data
   hazard, it was **two push-pull outputs on one net**, every session. Nothing
   was clocking SCK, so nothing corrupted; it was still contention on real
   silicon.

   The fix is the split this entry called for. `SD_GIVE` now drops the master
   and leaves the slave **parked**; the RP2350 deasserts the card and re-attaches
   its own pads; only then does a new `SPI_RESUME` (0x1A) command re-arm the
   slave. `session_teardown()` on the ESP no longer resumes, so every exit from a
   lease — clean give, failed take, silent ESP — takes the same ordered path
   (`esp_spi_bus_reclaim()` on the RP2350 side).

   Two consequences of the split that must stay:
   - **The ESP's dispatcher resumes on any other command while parked and not
     leased.** Without it, an RP2350 that resets between the give and the resume
     would strand the fat pipe (so: no BT audio) until the ESP power-cycled.
     The `!esp_link_sd_leased()` half of that condition is load-bearing —
     `SD_STATUS` and `XFER_STATUS` are polled every 500 ms *throughout* a
     session, and resuming on one of those would drive MISO into a transfer in
     progress, i.e. cause the exact fault the split exists to prevent.
   - **A take that times out now sends a give instead of grabbing its pads
     back.** A silent ESP may be part way through card init and still driving
     SCK, so the pads cannot simply be re-attached. The old code returned
     straight out of `esp_link_sd_take_mode()`, leaving our pads Hi-Z and the
     card selected — i.e. no SD card at all until the next boot.
2. ~~**Dummy CS GPIO for sdspi**~~ — MOOT: `spics_io_num = -1` means nothing on
   the ESP drives a chip select, so no pin is needed. Applies to `sdspi` too if
   Phase 1 adopts it.
3. **BT coexistence** — a session steals the fat pipe and the DAC is silent
   anyway (no SD → no music), but if BT audio is *streaming* when a session
   starts, stop it first (ESP can't service the audio slave while mastering SD).
4. **SD CS polarity double-check on HW** — code says IOX P10 high = selected
   (`sd_spi_select()`); verify once with the analyzer before trusting the
   held-low session (a swapped assumption = every command times out).
5. **Throughput expectation** — sdspi @ 16–20 MHz minus FatFs overhead should
   land ≥1 MB/s; a 4 MB cart dump ≈ seconds, an 8 MB flash cart still fine. If
   Phase 1 measures far below that, look at sdspi transaction sizing before
   blaming the clock.

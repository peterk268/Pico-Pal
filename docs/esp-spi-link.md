# High-speed ESP32 SPI link (RP2350 master ↔ ESP32 slave)

The **second** channel to the ESP32 co-processor, alongside the low-speed UART
control link (see `esp_link.h` / `docs/`). This is the **fat pipe** for bulk
data — audio out to Bluetooth, IR capture/replay, cart dumps. RP2350 is the SPI
**master**, the ESP32 is the **slave**, on the **shared SPI0 bus**.

Status: **working / hardware-validated** — framed ECHO round-trips and the SD
card coexists on the same bus. Clock proven at 2 MHz; 10 MHz under test.

## Files

| File | Side | Role |
|------|------|------|
| `esp_link_spi_proto.h` | shared | framing, fixed transaction size, timing constants (repo root; exposed to the ESP build via the `esp_link_proto` component include dir, same as `esp_link_proto.h`) |
| `esp_link_spi.c/.h` | RP2350 | master: bus claim, `esp_link_spi_request()`, ECHO self-test |
| `esp32/components/esp_link_device/esp_link_spi.c/.h` | ESP32 | slave task + CS-gated MISO + CS-woken arming |
| `settings_esp_link.h` | RP2350 | `ESP_SPI_BRINGUP_TEST` gate |

The UART link also carries a debug command `GET_SPI_STATS` (see
`esp_link_proto.h`) so the RP2350 can read the slave's counters — the ESP
console is disabled (UART0 is the protocol link), so this is the only window
into the slave side.

## Wiring (this board)

Shared SPI0 (also SD + LCD). RP2350 side per `gpio.h`, ESP side confirmed
2026-07-21:

| Signal | RP2350 | ESP32 | Notes |
|--------|--------|-------|-------|
| SCK  | GPIO2 | GPIO14 | only ESP pad that is a native HSPI/SPI2 IOMUX pin |
| MOSI | GPIO3 | GPIO25 | GPIO-matrix routed on the ESP |
| MISO | GPIO4 | GPIO26 | GPIO-matrix routed on the ESP |
| CS   | `IOX_ESP_nCS` (IO-expander P12) | GPIO27 | **asserted over I²C**, active-low |

Two facts about this wiring drive the whole design:

1. **CS is on the I²C IO-expander**, so asserting/deasserting it costs a ~100 µs
   I²C write, and CS drops at the *end* of that write — right before clocking.
2. **Only SCK is an IOMUX pad**; MOSI/MISO/CS go through the ESP GPIO matrix,
   which lowers the reliable slave clock ceiling and adds input delay.

There is **no data-ready / handshake GPIO** — the link is master-driven.

## Protocol

Every SPI transaction is a **fixed `ESP_SPI_XFER_LEN` (256) bytes** — the slave
always arms one fixed RX+TX DMA buffer, and the logical frame lives inside it,
zero-padded. Frame layout (reuses `esp_link_crc8` + SYNC bytes from
`esp_link_proto.h`):

```
[A5][5A][CMD][LEN][PAYLOAD..LEN][CRC8][0 pad ... to 256]
```

Commands: `NOP 0x00`, `ECHO 0x10` → `RESP_ECHO 0x90`, `NACK 0xFF`.

### Request / response is TWO transactions (no handshake line)

A slave can't answer inside the same transaction that carries the request, so a
round trip is:

```
txn A:  master clocks the REQUEST; slave captures it and builds its RESPONSE
        into the TX buffer it will present next.
(gap):  master waits ESP_SPI_TURNAROUND_US for the slave to prepare.
txn B:  master clocks NOPs; slave presents the RESPONSE on MISO; master reads it.
```

`esp_link_spi_request()` implements this dance; `esp_link_spi_bringup_test()`
uses it for the ECHO self-test.

## The two hard problems (and their fixes)

### 1. Shared-bus MISO contention — broke the SD card

Turning the slave on killed SD-card init. The ESP32 SPI slave **drives its MISO
pad continuously**, even when deselected, so it fought the SD card's MISO on the
shared line.

**Dead end:** toggling the pad's `GPIO_ENABLE` bit does **not** Hi-Z a pad whose
output is routed to a peripheral through the GPIO matrix — the pad OE follows
the SPI peripheral's OEN, not `GPIO_ENABLE`.

**Fix (works):** a CS-edge ISR **re-routes the MISO pad's output signal**:
- deselect (CS high): point the pad at `SIG_GPIO_OUT_IDX` (plain GPIO) and clear
  OE → **true Hi-Z**, so the SD card owns MISO.
- select (CS low): reconnect the captured SPI Q-out signal and set OE → the SPI
  peripheral drives MISO for the transaction.

`esp_rom_gpio_connect_out_signal()` is a ROM function (safe from an IRAM ISR).
The SPI Q-out signal index is **captured once at init** from
`GPIO_FUNC<MISO>_OUT_SEL_CFG_REG` (don't hard-code `HSPIQ_OUT_IDX`).

### 2. Free-running slave — wasted CPU + spurious transactions

A free-running `spi_slave_transmit` loop stays armed always, so shared-bus clock
activity from SD/LCD completed **thousands** of junk transactions while the ESP
was deselected (burning CPU; risking response-buffer desync).

**Fix:** the slave is **CS-woken**. The CS-edge ISR `vTaskNotifyGiveFromISR()`s
the slave task on select; the task `ulTaskNotifyTake()` sleeps at zero CPU while
deselected and only arms `spi_slave_transmit` inside a `while (CS low)` loop.
Nothing is armed during SD traffic → no spurious completions, no wasted CPU. The
`while (CS low)` loop also future-proofs streaming (hold CS low → one 256-byte
chunk per iteration).

### Consequence: master CS setup delay

Because the slave arms its DMA *after* the CS-assert wakes it (tens of µs), and
CS drops only at the end of the slow I²C write (right before clocking), the
master must **pause after asserting CS before it clocks** — otherwise the first
bytes ship into an unarmed slave and are lost (observed: 8 bytes @ 2 MHz). That
pause is `ESP_SPI_CS_SETUP_US` (300 µs) in `esp_link_spi_xfer()`.

> A future **direct, fast CS line** (not via the I²C expander) would let us drop
> the setup delay and push the clock higher, but would then need hardware CS
> timing or a different arm strategy since the ~100 µs I²C setup window is what
> makes CS-woken arming race-free today.

### Response-buffer hardening

The slave only overwrites its prepared response when it receives a **valid,
recognized, non-NOP** command frame. Junk (partial clocking, all-zero NOP
read-backs, stray bus traffic) leaves the prepared response intact, so the
request→response two-step can't be desynced under load.

## Bus arbitration (single-core-0, no mutex needed)

SPI0 is **shared** with SD and LCD. The master reconfigures baud/format and
toggles `IOX_ESP_nCS` per transaction, and **does not restore** what it found.

> This paragraph used to claim the ESP's per-transaction `spi_set_baudrate`
> "mirrors the SD driver's per-op `spi_set_baudrate`". **That was never true.**
> The SD driver programmed its divider exactly once, in `sd_init()` via
> `sd_spi_go_high_frequency()`, so the first ESP round trip dropped the card from
> 24.3 MHz to `ESP_SPI_BAUD_HINT` (10 MHz) for the rest of the session — and once
> Phase 4 put the BT auto-connect sweep in the ROM picker's browse loop, every
> game launched after browsing read its ROM over a 10 MHz bus. Fixed by making
> the claim real on the SD side: `spi_t.claimed_baud` + `sd_spi_claim_bus()` in
> `sd_spi_acquire()` re-take the divider before every SD transaction. Any new
> bus user (IR, cart dumping) is therefore covered without knowing the SD's rate.
> Format needs no restore today — every user programs 8-bit mode 0 MSB-first —
> but that is a coincidence, not a guarantee; re-claim it here if it changes.

There is **no bus mutex, and none is needed**: every SPI0
user runs on **core0** and they therefore serialize naturally —
- SD reads/writes (FatFs, incl. the Music decoder's continuous reads) — core0,
- LCD commands (`init_spi_lcd`/`lcd_hold_from_gram` in gpu.h, "core0 only") — core0,
- ESP transactions (`esp_link_spi_*`) — core0.

**core1 runs only `render_loop()`** (DPI/scanvideo over the *parallel* bus) and
never touches SPI0. Nothing preempts a transaction mid-flight (no IRQ does SPI),
so back-to-back SD-read → ESP-send calls each complete fully before the next
reconfigures the bus. This is why Music-over-BT (Phase 3) streams SD-decoded PCM
out to the ESP **without** a mutex — exactly like GBC's SD saves interleave with
its audio tee. A mutex would only become necessary if a second core (or an IRQ)
were given SPI0 access.

## Building & versioning

The ESP firmware version is bumped in lockstep with the RP2350's expected
version so a changed slave gets reflashed (see `settings_esp_link.h` and
`project_esp_link` notes). **Always pass ESP feature flags explicitly** —
`idf.py -D` values persist in `build/CMakeCache.txt` across builds:

```bash
cd esp32/esp-link
idf.py -DESP_LINK_SPI_SLAVE_ENABLE=1 build
cd ../../build && cmake .. && ninja        # re-embed + build the RP2350
```

(The version comes from `esp_link_version.h`; bump it there for any ESP change.)

`ESP_LINK_SPI_SLAVE_ENABLE=0` builds a slave-OFF image (isolates the slave from
SD-bus issues). `ESP_SPI_BRINGUP_TEST=0` (RP2350) disables the boot-time ECHO
self-test + stats dump for production.

## Roadmap

Built on this shell, one at a time: **Bluetooth audio out**, **IR**, **cart
dumping**. Each needs the bus mutex before overlapping with SD.

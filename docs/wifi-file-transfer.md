# File Transfer — putting files on the SD card over WiFi

The **File Transfer** app (home screen, between G-Meter and Settings) hands the
SD card to the ESP32 and serves it as a web file manager over a WiFi network the
device hosts itself. You join that network from a phone or laptop, open
`http://192.168.4.1/`, and drag ROMs, music and photos straight onto the card.

Status: **HARDWARE-VALIDATED 2026-08-31** — AP, browser file manager, upload and
delete all work against the leased card. ESP firmware **1.30**
(`ESP_LINK_FW_EXPECTED_MINOR=30`) — **the split give and the 16 MHz session
clock were validated on hardware 2026-09-01**, after 20 MHz panicked the chip
(§8c). Still unconfirmed on 1.30: Bluetooth audio after a session, and any
measured throughput number for 16 vs 8 MHz.

**This is one of the app's two transports.** It opens in USB mode instead —
the card mounts on a computer as a drive, with no co-processor involved — and
`A` switches between the two. See `docs/usb-file-transfer.md`, whose §1 explains
why USB is the default and §2 how the card is handed between them.

Built on the SD bus lease (`docs/esp-sd-handover.md`) — this is that plan's
Phase 1 and Phase 3. Phase 2 (cart dumping) is skipped for now; it needs
hardware that does not exist yet, and nothing here depends on it.

## 1. Why the device hosts the network instead of joining one

There is no keyboard on this handheld. Joining a home network means typing a
WPA2 password, and every way to do that on a D-pad is worse than the problem:

| Approach | Why not |
|---|---|
| On-screen keyboard | Typing a 20-character password on a D-pad, on a 160x144 screen |
| WPS push-button | Deprecated, widely disabled on modern routers, unreliable |
| SmartConfig / ESPTouch | Needs a vendor app installed on the phone |

**SoftAP inverts the problem.** The ESP raises its own WPA2 access point; the
device only has to *display* a password, and it gets typed on the phone — which
has a keyboard. Nothing to configure, works away from home, and works on a
network the device fully controls.

The cost is that a phone joined to the Pal has no internet, and iOS/Android
notice. That is handled: an HTTP 404 handler redirects every unknown URL to the
file manager, so the "Sign in to network" sheet phones pop up after associating
*is* the file manager.

**The escape hatch, if station mode is ever wanted:** add a "connect to home
WiFi" form to the served page. The user picks an SSID from a scan list and types
the password *on their phone*, over the AP. That is the standard provisioning
flow, needs no keyboard on the device either, and is purely additive to what is
here.

## 2. Credentials

- SSID: `PicoPal-XXXX` (last two MAC bytes). A name, not a secret.
- Password: 10 characters drawn from the RP2350's **hardware TRNG**
  (`get_rand_32()`, pico_rand), rolled on the first Wi-Fi session and stored in
  `/settings/wifi.txt`. Stable across sessions (a phone remembers the network);
  deleting the file rolls a new one next time.

The alphabet omits `0 O 1 l I` — this gets read off a 160x144 screen and typed
on a phone, and those are exactly where that goes wrong. 10 of 31 symbols is
~49.5 bits.

**Why not derive it from the MAC (as it was until 2026-11-13):** the password
was FNV-1a over the MAC plus a fixed salt. The SoftAP's BSSID (STA MAC + 1 on
IDF) is in every beacon and the salt is in the firmware, so it was computable
off the air. EN 18031-1 (RED Art. 3.3 cybersecurity, needed for CE) rejects
per-device passwords derived from public information like a MAC. Do not go back.

## 3. Session shape

One lease, start to finish:

```
WiFi up (ESP stops Bluetooth first) 
  -> show SSID/password/URL
  -> f_unmount  
  -> SD_TAKE(MOUNT)      ESP mounts FatFs, starts the HTTP server
  -> [user transfers files; RP2350 polls XFER_STATUS ~2 Hz]
  -> SD_GIVE             HTTP server stopped, ESP's FatFs flushed and unmounted
  -> remount 
  -> WiFi down (ESP restarts Bluetooth)
```

**Exactly one FatFs owner at all times.** The RP2350's filesystem is gone before
the ESP's exists, and back only after the ESP's is unmounted. Two caches over
one card is silent corruption.

### The screen stays live during the lease

The original cart-dump plan said to draw a static screen and stop touching SPI
for the whole session. That is not necessary here, and the reason matters:

**Pixels do not travel over SPI.** `lvgl_flush_cb` (gpu.h) writes into `lvgl_fb`,
and core1 scans that buffer out over the DPI path. The only ILI9488 traffic on
the leased SPI bus is *command* writes — `shutdown_lcd`, `start_lcd`,
`display_freeze`, panel register pokes — and this app issues none for the entire
session. Buttons and the battery monitor are on I2C, and status comes from the
ESP over UART. So the whole screen is updatable throughout, and the app shows
live "N devices connected" and a running file/byte count.

Anything added to this app later must keep that rule: **no LCD commands between
TAKE and GIVE.**

## 4. What the ESP serves

`esp_link_http.c`, one page plus a small JSON API:

| Route | Method | Purpose |
|---|---|---|
| `/` | GET | The file manager (one self-contained HTML/CSS/JS page, embedded in flash) |
| `/api/ls?p=` | GET | Directory listing + free/total space, as JSON |
| `/api/dl?p=` | GET | Download a file |
| `/api/up?p=` | POST | Upload — **raw request body**, not multipart |
| `/api/mkdir?p=` | POST | Create a folder |
| `/api/rm?p=` | POST | Delete a file, or an empty folder |
| `/api/mv?p=&t=` | POST | Rename/move |

Decisions worth keeping:

- **Raw-body uploads, not `multipart/form-data`.** The browser can send a `File`
  as a fetch/XHR body just as easily, and that saves a multipart parser that
  would have to scan for boundaries across 8 KB chunk boundaries on a chip with
  no memory to spare. The filename rides in the query string.
- **`path_resolve()` is the only thing that opens a path**, and it is the single
  place traversal is rejected. `..` is rejected as a whole path component, not as
  a substring, so a file legitimately named `..thing` still works.
- **Recursive delete is not offered.** One mis-tap on a phone should not be able
  to erase a card's worth of ROMs. Folders go only when empty.
- **A failed upload deletes its partial file.** A half-written ROM looks like a
  real one until it fails to boot.
- **No authentication.** The trust boundary is the WPA2 password on the device's
  screen: if you are on this network, you were shown it.
- **Long filenames must match.** The ESP's FatFs is configured `LFN_HEAP`,
  `MAX_LFN=255`, UTF-8 API, code page 437 — identical to the RP2350's
  `ext/FatFs_SPI/ff15/source/ffconf.h`. A mismatch does not fail loudly, it
  silently mangles names written by one side and read by the other.

Server lifetime is what makes this safe without a filesystem mutex: it is
started only after the mount inside a lease, and `httpd_stop()` — which joins
the server task — runs before the unmount. Once it returns, no handler can be
mid-write.

## 5. The RAM problem, and why Bluetooth stops

**The ESP32 cannot hold the Bluetooth stack and the WiFi stack at once.** With
both linked, `dram0_0_seg` overflowed by 9,648 bytes and the image would not
link at all. Two changes fixed it:

1. **The 48 KB BT audio ring moved from `.bss` to the heap** (`esp_link_bt.c`).
   It was the single largest object in the firmware. It is now allocated by
   `esp_link_bt_start()` and freed by `esp_link_bt_stop()`, so the RAM belongs
   to whichever feature is actually running. Every access is NULL-guarded: a
   released ring behaves as permanently empty, which degrades to silence.
2. **WiFi/lwIP buffer pools trimmed** in `sdkconfig.defaults` (static RX pool
   10 -> 4, sockets 10 -> 6). AMPDU stays **enabled** — that is what carries
   throughput; the pools mostly buy burst tolerance.

Even with the link fixed, both stacks resident at runtime would be tight, so
**`XFER_WIFI_START` stops Bluetooth entirely** (`esp_link_bt_stop()`: A2DP
deinit, Bluedroid disable/deinit, controller disable/deinit, ring freed) and
`XFER_WIFI_STOP` starts it again. This costs a couple of seconds at each end of
a session, which is why both commands have multi-second timeouts.

That is not a compromise: a transfer session **cannot** have audio playing,
because the RP2350 has just handed away the card the music lives on.

Post-link figures: DRAM static 85,076 B with 39,504 B of segment headroom; IRAM
93% full (8,585 B left — worth watching). ESP app 1,473,120 B in a 3 MB slot.
The RP2350 embeds that image, so its UF2 grew ~537 KB to 6.6 MB, on 16 MB flash.

## 6. Protocol additions

`esp_link_proto.h`, continuing after the SD lease commands:

| Cmd | Payload | Meaning |
|---|---|---|
| `SD_SELFTEST` 0x16 | `esp_link_sd_selftest_req_t` | Phase-1 proof: write a file, read it back, report timings + CRC32 |
| `XFER_WIFI_START` 0x17 | `esp_link_xfer_wifi_t` | Stop BT, raise the SoftAP |
| `XFER_WIFI_STOP` 0x18 | — | Drop the server and AP, restart BT |
| `XFER_STATUS` 0x19 | — | `esp_link_xfer_status_t`: clients, files, KiB, errors, free heap |
| `SPI_RESUME` 0x1A | — | Re-arm the ESP's SPI slave. Second half of the split give — see below |

`esp_link_sd_status_t` grew three fields at the END (`sector_count`,
`fs_total_kib`, `fs_free_kib`) and reclaimed one padding byte as `flags2`. The
RP2350 rejects a reply shorter than its own `sizeof`, so **this struct only ever
grows at the end, and only in lockstep with `ESP_LINK_FW_EXPECTED_MINOR`.**

`SD_TAKE` gained a real `ESP_LINK_SD_MODE_MOUNT` (it previously refused
anything but `PROBE`). MOUNT initialises the card, reads the CSD for capacity,
fingerprints sector 0, mounts FatFs, and — if the AP is already up — starts the
HTTP server.

**The give is split, and the order is electrical, not stylistic.** `SD_GIVE`
stops the server, flushes and unmounts the ESP's FatFs and drops the SPI master
— and stops there, with the slave still parked. The RP2350 then deasserts the
card, re-attaches its own SCK/MOSI, and only then sends `SPI_RESUME`. The reason
is that `spi_slave_initialize()` drives the MISO pad while a still-selected SD
card is driving the same net push-pull, which is contention, not a data hazard.
`esp-sd-handover.md` §6.1 has the full account, including the two things the
split obliges: the dispatcher's parked-and-not-leased backstop, and a take
timeout recovering via a give instead of grabbing its pads back.

## 7. Block layer (Phase 1)

`esp_link_sd.c` gained what a filesystem needs on top of the Phase-0 read path:

- **CMD9 (SEND_CSD) -> capacity.** FatFs decides what is addressable from this,
  so a CSD that will not read or parse **fails the session** rather than falling
  back to a guess — an over-reported size lets the filesystem address sectors
  that do not exist.
- **CMD18/CMD25 multi-sector streams** with CMD12 / stop-tran termination. Note
  the asymmetry, which is easy to get wrong: a multi-block **read** ends with
  CMD12, a multi-block **write** ends with a stop-tran **token** (0xFD).
- **Data-response polling.** After each written block the response byte is
  scanned for by shape (bit 0 set, bit 4 clear) rather than read at a fixed
  offset — the same lesson as the R1 polling fix in 1.24. Cards disagree about
  whether "immediately after the CRC" means the very next byte.
- **A half-written CMD25 stream is always closed**, even on error. Leaving one
  open is how a card ends up busy forever with the RP2350 waiting to reclaim.

FatFs sits on this through a custom `ff_diskio` driver (`esp_link_sd_fat.c`),
not the IDF's `sdspi` host. sdspi wants to own chip select (on the RP2350's IO
expander), card power (hardwired on) and card initialisation (already done, with
CS pinned low in a way sdspi has no concept of). A raw diskio driver has no such
opinions.

## 8. Hardware validation checklist

Steps 1-5 are the original bring-up, all of them since passed on hardware
(2026-08-31). Step 6 is what 1.28 added and has **not** been run yet.

**Step 1 — Phase 1, the filesystem.** Set `ESP_SD_FS_BRINGUP_TEST 1` in
`settings_esp_link.h`, flash both chips, watch the serial console. It should
print the ESP's write/read throughput and then `[sd_fs] PASS` — meaning the ESP
created a 1 MiB file through its FatFs and the RP2350 reads back byte-identical
content through its own. A CRC mismatch here means the two filesystems disagree
and **nothing further should be trusted**. Set the flag back to 0 afterwards,
and delete `esptest.bin` from the card root (a fair first job for the app).

**Step 2 — throughput.** `FT_SESSION_HZ` is **16 MHz** (was 0, the ESP's 8 MHz
default). 16 is not a cautious choice, it is the ceiling — see §8c. The clock
rides in `SD_TAKE`, so changing it needs **no ESP reflash**, and `bus_up()` on
the ESP clamps anything higher; `SD_STATUS.actual_hz` reports what the session
really ran at. `ESP_SD_FS_TEST_HZ` in `sd_handover.h` is the separate knob for
the bring-up test, and is still 0.

**Step 3 — the app.** Open File Transfer. Note that the app powers the ESP up
itself (`bt_esp_power_up_blocking()`) before its first UART call — the ESP is
normally OFF at the home screen, and skipping that step is what made the screen
report "Co-processor not responding" on the first hardware run. Expect: SSID + password + URL on
screen within a few seconds, the phone joining, the file manager appearing (or
the captive-portal sheet opening it), a file uploading with a progress bar, and
the on-screen count incrementing. Then B, and the card comes back.

**Step 4 — the RAM gate.** `XFER_STATUS` reports the ESP's free heap; check it
while the AP is up. If `XFER_WIFI_START` fails with out-of-memory instead, the
BT teardown is not freeing what it should.

**Step 5 — Bluetooth still works afterwards.** Finish a session, then play music
over BT. This is the most likely regression in the whole change: BT now
allocates its ring on the heap and is stopped and restarted around every
session.

**Step 6 — what 1.28–1.30 changed.** ✅ **PASSED 2026-09-01**: the lease is
taken at 16 MHz, the AP comes up, the file manager serves, and the card comes
back through the split give.

Two items from this step are still open and worth one more session:
- **Bluetooth after a session.** This is the specific regression the split give
  could cause: the ESP's slave now returns on a separate `SPI_RESUME` command,
  so if that command ever fails to land, the fat pipe stays down and BT audio is
  silent while everything else looks fine. The serial log prints
  `[esp_link] SPI resume: no response` when it does not land — and the ESP's
  dispatcher backstop should recover it on the next command either way.
- **A throughput number.** Upload something large (100 MB+) and time it. There
  is still no measured figure for 16 MHz or for the 8 MHz it replaced, so the
  speedup is inferred, not observed. `SD_STATUS.actual_hz` confirms the clock
  that was really used.

## 8c. Why the session clock stops at 16 MHz

The limit is IDF's, and it has nothing to do with the card or the traces — the
RP2350 drives this same card on this same bus at 24.3 MHz.

Every transfer the ESP makes here is **full duplex** on purpose (SD needs MOSI
held high while reading, and full duplex keeps IDF off its dummy-bit path).
IDF refuses a full-duplex device whose clock is fast enough to need dummy
cycles, and the threshold comes from the pin routing. SCK (ESP GPIO14) is the
HSPI IOMUX pin, but **MOSI (25) and MISO (26) are not**, so the bus is
GPIO-matrix routed and pays `GPIO_MATRIX_DELAY_NS` (25 ns) on top of the
device's own `input_delay_ns` (25 ns). `spi_hal_cal_timing()` turns that into
`delay_apb_n = 4` APB clocks and requires `80 MHz / clk > 4`:

| Requested | 80 MHz / clk | Dummy cycles | Verdict |
|---|---|---|---|
| 20 MHz | 4 | 1 | rejected |
| 16 MHz | 5 | 0 | **fastest legal rate** |
| 8 MHz (default) | 10 | 0 | fine |

So `ESP_LINK_SD_DEFAULT_HZ = 8000000` was never an arbitrary cautious value,
and 20 MHz was never on the ladder.

**The failure mode was far worse than a rejected config.** Asking for 20 MHz on
hardware (2026-09-01) **panicked the ESP** mid-take rather than returning
`ESP_ERR_NOT_SUPPORTED` the way the code expects — reaching this side only as an
unexplained `SD_TAKE` timeout, several seconds after the AP had been confirmed
up. The chip has no console, so the panic itself was invisible; what identified
it was `esp_reset_reason()` in GET_INFO (`reset=PANIC`) plus `ap_up` going
1 → 0. `bus_up()` therefore clamps the requested clock to
`spi_get_freq_limit()` **before IDF ever sees it**, so an over-fast request now
costs speed and never a session.

## 8b. Two traps this cost a hardware round to find

**`esp_http_server` needs 3 sockets beyond `max_open_sockets`** (a listener plus
its internal UDP control pair). `CONFIG_LWIP_MAX_SOCKETS` must be at least
`max_open_sockets + 3` or `httpd_start()` returns `ESP_ERR_INVALID_ARG` (258).
Trimming that setting to 6 to save DRAM is what broke it. There is now a
`_Static_assert` in `esp_link_http.c` so this fails the build instead.

**The RP2350 watchdog cannot be armed past ~8.3 s** — a hardware limit on the
counter — so a link call that legitimately blocks longer (SD_GIVE is allowed
10 s; the WiFi start/stop pair 8 s each) cannot be covered by widening it.
`uart_rx_one()` in `esp_link.c`, the single blocking point of every link call,
now feeds the watchdog. It is bounded by the caller's deadline either way, so a
hung ESP postpones the reset by at most that timeout rather than forever.

**The ESP has no console.** `CONFIG_ESP_CONSOLE_UART_NONE` is mandatory (UART0
carries the binary protocol), so every `ESP_LOGE` on that chip is invisible and
this side sees only an integer. `esp_link_err_name()` decodes the common ones —
extend it when adding new failure paths.

## 9. Known gaps

- **No QR code.** A `WIFI:` QR would let a phone join without typing at all, but
  a 29-module code needs ~58x58 px of a 160x144 screen and LVGL's `lv_qrcode`
  is compiled out. Worth revisiting; the password is 8 characters partly because
  of this.
- **No station mode / home WiFi.** Section 1 describes how to add it.
- **No WebDAV.** Mounting the card as a network drive in Finder or Explorer
  would be nicer than a browser for bulk moves, but it is a second protocol and
  macOS's client is fussy. The HTTP path should be solid first.
- **Uploads are serialised** (one at a time, in the page's JS) and the UI is
  locked while one runs. The card is one SPI device and the ESP has ONE server
  task, so a listing request issued mid-upload cannot be answered until the
  upload finishes — which looks exactly like the transfer stalling. Locking the
  UI makes the constraint visible instead of confusing.
- **Never set `Content-Length` on a chunked response.** `httpd_resp_send_chunk()`
  sends `Transfer-Encoding: chunked`, and a response with both is a fatal framing
  error under RFC 7230. Safari rejected every file click with "cannot parse"
  until this was removed. The cost is no download percentage in the browser.
- **No progress on the device screen for an individual file** — only the running
  count. The per-file progress bar is in the browser, where the user is looking.
- ~~**The MISO overlap window**~~ — **closed in 1.28.** `SD_GIVE` now only drops
  the master; a separate `SPI_RESUME` (0x1A) re-arms the ESP's slave once the
  RP2350 has deselected the card and taken its pads back. It mattered more than
  the old wording suggested: a selected SD card drives DO push-pull, so the
  overlap was two outputs on one net rather than a stale-data risk. Full
  reasoning in `esp-sd-handover.md` §6.1.

# File Transfer over USB — the SD card as a drive

The **File Transfer** app (home screen, between G-Meter and Settings) has two
transports. This document covers the USB one; `docs/wifi-file-transfer.md`
covers Wi-Fi. Plug the handheld into a computer, and the SD card mounts as a
drive named **PICOPAL** — no co-processor, no credentials, no network.

Status: **HARDWARE-VALIDATED 2026-09-01** — the card mounts on macOS as
`PICOPAL` and transfers work. §7 is the checklist; §7a is what bring-up cost.

## 1. Why USB is the mode the app opens in

The app used to be Wi-Fi only and asked no question. It still asks none: it
opens straight into USB, and **A** switches to Wi-Fi. USB wins the default
because it is instant, needs no 8-character password read off a 160x144 screen
and typed on a phone, charges the pack while it runs, is several times faster
than the 16 MHz SoftAP path, and works on boards built with `ENABLE_ESP=0`.
Wi-Fi costs real things by comparison — it stops Bluetooth on the ESP, takes
seconds to raise, and drains the battery — so it is the deliberate second
choice rather than a coin flip the user is asked to call on entry.

**The app is therefore no longer ESP-gated.** The launcher slot, the dispatch in
`main.c` and the Settings "Hide Apps" row all used to sit behind `#if ENABLE_ESP`;
they don't now. On a board with no co-processor the app simply never offers `A`.

## 2. Exactly one filesystem owner, always

This is the same invariant the Wi-Fi lease has, and for the same reason: two
FatFs instances over one card is silent corruption. Each transport takes the
card, and gives it back before the other one can have it —

```
USB    unmount -> usb_msc_insert()  -> [host owns the FAT]  -> remove -> mount
Wi-Fi  unmount -> SD_TAKE(MOUNT)    -> [ESP owns the FAT]   -> GIVE   -> mount
```

so switching transports always passes back through a mounted, consistent card
rather than trying to hand a live filesystem sideways. It costs one extra
mount/unmount pair per switch, and buys an invariant that is trivially checkable.

The screen stays live for both, for the reason `wifi-file-transfer.md` §3
establishes: pixels reach the panel over the DPI path core1 scans out of
`lvgl_fb`, and only ILI9488 *command* writes use the shared SPI bus. This app
issues none.

## 3. The medium is gated; the interface is not

The MSC interface is in the USB descriptor from boot, but it answers **medium
not present** until the app calls `usb_msc_insert()`. The device is always a
card reader; the app is what puts a card in it.

That gating is what keeps the invariant in §2 true. Everywhere outside this app
our own FatFs is mounted, so a host that could read sectors at will would be the
second owner. The visible cost is that plugging a Windows PC in at the launcher
shows an empty drive letter, exactly the way a real card reader with no card in
it does; macOS shows nothing at all.

Entering and leaving USB mode does a `tud_disconnect()` / `tud_connect()` cycle
rather than waiting for the host to re-poll TEST UNIT READY. A host that has
already decided the reader is empty can be slow to look again, and a hard
re-enumeration is both faster and unambiguous.

## 4. Descriptors: what had to change, and what must not

`usb_msc.h` supplies the **entire** USB descriptor set, replacing the SDK's
`stdio_usb_descriptors.c`. That is not a choice — linking `tinyusb_device`
defines `LIB_TINYUSB_DEVICE`, which is the SDK's flag for "the application is
driving TinyUSB itself" and turns `PICO_STDIO_USB_USE_DEFAULT_DESCRIPTORS` off.
The same flag also turns off the background `tud_task()` IRQ, `tusb_init()`, the
1200-baud BOOTSEL reset and the vendor reset interface, so `CMakeLists.txt`
re-enables all four explicitly. Only the descriptors are ours.

Two things in that file are load-bearing:

- **MSC is interface 3, appended.** `reset_interface.c` in the SDK hard-codes
  `#define USBD_ITF_RPI_RESET 2` inside its Microsoft OS 2.0 descriptor. Insert
  MSC above it and picotool's driverless BOOTSEL reset breaks on Windows, with
  nothing in the build to tell you.
- **`usb/` must stay ahead of the SDK on the include path.** `usb/tusb_config.h`
  shadows `pico_stdio_usb/include/tusb_config.h`, whose entire body is wrapped in
  `#if !defined(LIB_TINYUSB_HOST) && !defined(LIB_TINYUSB_DEVICE)` and therefore
  compiles to nothing once we link the device library. If the SDK's copy wins the
  lookup, `CFG_TUD_CDC` silently becomes 0 and USB serial disappears.

VID/PID stay at the SDK's `2E8A:0009`. CDC and the reset interface keep their
interface numbers, so a host that has already bound drivers to this VID/PID
stays bound and just picks up the new interface.

## 5. Who calls `tud_task()`

Normally the SDK runs it from a claimed low-priority IRQ every 1 ms. That is the
one context these SCSI callbacks must **not** run in: they block on SPI and take
the SD driver's mutex.

So entering USB mode calls `stdio_usb_deinit()` once per boot, which takes that
background task away, and the app's own loop becomes the only caller of
`tud_task()` — thread context, on core0, next to the watchdog kick. The cost is
that **USB serial logging stops for the rest of the session**; UART logging is
untouched, and the app always leaves through `watchdog_reboot()`, so the next
boot has both back. It is deliberately one-way: unclaiming that IRQ twice panics.

## 6. Details worth keeping

- **`CFG_TUD_MSC_EP_BUFSIZE` is 4 KB**, so `read10`/`write10` get 8 sectors per
  call instead of 1. That is what keeps the transfer near the ~1.1 MB/s
  full-speed bulk ceiling rather than paying SD command overhead every sector.
  It is a static 4 KB in `.bss` (`_mscd_epbuf`) — the one place USB support shows
  up in the memory budget.
  It stays 4 KB on purpose: TinyUSB's buffer is static and present from boot, so
  every KB of it is SRAM lost to every app. Streaming (next item) gets the
  same benefit without it.
- **SD transfers are STREAMED** (2026-11-05). `read10`/`write10` call
  `sd_stream_read`/`sd_stream_write` (`sd_card.c`), which leave the CMD18/CMD25
  open between 4 KB callbacks and continue it when the next call starts at the
  LBA the last ended on. Before this, every 4 KB write was its own ACMD23 +
  CMD25 + Stop Tran + CMD13, and the Stop Tran made the card commit an 8-sector
  fragment — the slowest thing SD flash does. Anything else closes the stream:
  a non-sequential LBA, the other direction, any ordinary `sd_*` call (via
  `sd_acquire`), `sd_init`, SYNCHRONIZE CACHE (now a real barrier: fails with
  WRITE FAULT if the close fails), ALLOW MEDIUM REMOVAL, eject, session end, and
  `usb_msc_service()` after 20 ms of host silence. CS is released between calls
  (SdFat does the same) because spi0 is shared with the LCD and ESP. A stream
  error falls back to the proven `sd_read_blocks`/`sd_write_blocks` once.
- **Write CRCs come from the DMA sniffer** too (`spi.c`), on the TX channel with
  `SNIFF_CTRL_BSWAP` on under 16-bit frames to cancel the channel byteswap. This
  is every SD write in the firmware, not just USB. Wrong = the card answers
  CRC error and the write fails loudly; it cannot corrupt silently.
- **macOS hint files** `/.metadata_never_index` and `/.fseventsd/no_log` are
  created once (if missing) while we own the FS, so Spotlight and fseventsd do
  not compete with the user's copies after mount. Spotlight's honouring of the
  marker has varied across macOS releases; `sudo mdutil -i off` on the mounted
  volume is the sure-fire version.
- **The volume label is forced to `PICOPAL`** by an `f_setlabel()` while we still
  own the filesystem, and only when it differs — so it is a one-time write, not a
  write per session. A failure there is cosmetic.
- **Writes are write-through.** There is no cache of ours to flush, which is why
  `SYNCHRONIZE CACHE (10)` (0x35) can just succeed. The host's own write cache is
  the thing that matters, hence §6's eject warning.
- **Ending a session while the host still has the volume mounted costs a second
  press.** `tud_msc_prevent_allow_medium_removal_cb` and any read/write set the
  "host has it" flags; an explicit eject (`START STOP UNIT` with load_eject) or
  an unlock clears them. Conservative on purpose: over-warning costs a press,
  under-warning costs the user's files.
- **Unsupported SCSI commands return an error, not success.** `tud_msc_scsi_cb`
  answers `ILLEGAL REQUEST / INVALID COMMAND` for everything but 0x35; returning
  0 would tell the host a command it did not understand had worked.

## 7. Hardware validation checklist

1. Boot with no cable — launcher normal, UART log normal.
2. Plug into a computer at the **launcher**: no volume mounts (macOS silent,
   Windows shows an empty drive letter). USB serial still works.
3. Open Transfer. Screen reads "Connect a USB cable" if unplugged; plug in and it
   becomes "PICOPAL / is on your computer" within a second or two.
4. Copy a file **on**, a file **off**, and delete one. Counters on the device
   advance. Eject on the computer -> "Ejected / Safe to unplug".
5. B without ejecting first -> the warning, then B again ends it. Card comes
   back: launcher lists ROMs, music plays.
6. `A` -> Wi-Fi session comes up as before; `A` again -> back to USB. Card
   survives both directions.
7. Power switch flipped mid-session -> clean power-off, card intact.
8. **Regression:** picotool BOOTSEL reset still works, and USB serial still
   works from a cold boot (it will be gone for the rest of a session that entered
   USB mode — that is expected, see §5).
9. `ENABLE_ESP=0` build: app still present, `A` does nothing, USB works.

## 7a. What bring-up actually cost (read this before touching the loop)

Three bugs, none of them in USB. The symptom chain was: the device vanishes off
the bus entirely -> then works but takes about a minute to mount -> then works
fast but the screen shows nothing.

1. **`tud_task()` has to be called flat out.** The service loop was
   `tud_task(); sleep_ms(1);`, which caps TinyUSB at 1 kHz. A bulk transfer needs
   several task passes per 4 KB payload, so that ceiling alone made a 64 GB card
   take most of a minute to mount — and at the original once-per-33 ms-frame
   cadence the host gave up mid-enumeration and never listed the device at all.
   `ft_usb_idle()` now spins for the whole frame.
2. **`lv_tick_inc(1)` in a 33 ms loop runs LVGL's clock 33x slow.** Its refresh
   timer needs a full period of ticks, so the screen repainted about once a
   second and nothing animated. Feed real elapsed milliseconds. And a label set
   immediately before a blocking call never reaches the panel at all —
   `lv_timer_handler()` will not paint it, `lv_refr_now(NULL)` will.
3. **"Enumerated" is not "on the desktop."** The host's first `read10` lands
   within a millisecond of enumeration, so a UI keyed on "has the host read us"
   jumps to READY instantly and then sits there for five seconds looking wrong.
   The gap is the OS walking the FAT — a solid burst of reads — so the screen is
   keyed on I/O *recency* (`usb_msc_ms_since_io()`, 700 ms settle) instead.

The 3-5 s to mount a 64 GB card is inherent: RP2350 USB is full-speed only
(~1 MB/s) and that is a lot of FAT. Show progress rather than chasing it.

`FT_USB_DEBUG` (default 0) restores a six-line on-screen log plus an
`m/r/c/s/t` state line. It is on-screen rather than on a console because this
app hands USB serial away — the one transport that could carry the log is the
one being handed over.

## 8. Known gaps

- **No throughput number yet**, before or after streaming. Measure with `dd`
  (64 MB of `/dev/zero` onto the volume with `bs=1m`, then eject/remount and
  read it back to `/dev/null`).
- **Nothing tells the host the card changed underneath it** if a Wi-Fi session
  writes files and the user switches back to USB. The re-enumeration on entry
  covers it in practice, since the host re-reads the FAT from scratch.
- **Hot-plugging the SD card is still not a thing** anywhere in this firmware,
  and USB mode does not change that.

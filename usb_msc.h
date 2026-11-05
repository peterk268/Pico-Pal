#ifndef USB_MSC_H
#define USB_MSC_H

// ============================================================================
// USB mass storage — the SD card as a drive on a host computer.
//
// This file is two things that have to agree with each other:
//
//   1. The whole USB device descriptor set. It REPLACES the Pico SDK's
//      stdio_usb_descriptors.c (which compiles to nothing once the app links
//      tinyusb_device -- PICO_STDIO_USB_USE_DEFAULT_DESCRIPTORS goes to 0).
//      The CDC interface and the vendor reset interface are reproduced exactly
//      as the SDK had them, at the SAME interface numbers, because
//      reset_interface.c hard-codes `#define USBD_ITF_RPI_RESET 2` inside its
//      Microsoft OS 2.0 descriptor. MSC is therefore APPENDED as interface 3 --
//      never inserted above the reset interface, or picotool's driverless
//      BOOTSEL reset breaks on Windows.
//
//   2. The SCSI callbacks, which sit straight on top of the raw block API
//      (sd_read_blocks / sd_write_blocks) rather than on FatFs. The host owns
//      the filesystem for the length of a session; we only move sectors.
//
// THE MEDIUM IS GATED, THE INTERFACE IS NOT. The MSC interface is present in
// the descriptor from boot, but it reports "medium not present" until the File
// Transfer app calls usb_msc_insert() -- i.e. the device is always a card
// reader and the app is what puts a card in it. That gating is not cosmetic:
// everywhere outside that app our own FatFs is mounted, and two owners on one
// card is the silent-corruption case (docs/wifi-file-transfer.md makes the same
// argument for the ESP lease). The visible cost is that plugging a Windows PC
// in while the launcher is up shows an empty drive letter, the same way a real
// card reader with no card does.
//
// CONCURRENCY. tud_task() must never run these callbacks from the SDK's
// low-priority background IRQ: they block on SPI and take the SD driver's
// mutex, neither of which is safe from an IRQ. usb_msc_insert() is therefore
// only ever called after the app has taken tud_task() over (see
// usb_msc_take_over_task() below), so every callback here runs in thread
// context on core0, inside the app's own loop.
//
// Header-only, included once from main.c after sd.h.
// ============================================================================

#include "tusb.h"
#include "pico/unique_id.h"
#include "pico/stdio_usb.h"
#include "pico/stdio_usb/reset_interface.h"
#include "hardware/watchdog.h"

// ---------------------------------------------------------------- descriptors

#define USBD_VID (0x2E8A)   // Raspberry Pi
#define USBD_PID (0x0009)   // as the SDK's CDC device: CDC + reset keep their
                            // interface numbers, so a host that has already
                            // bound drivers to this VID/PID stays bound and
                            // simply picks up the appended MSC interface.

#define USBD_MANUFACTURER "Khouly Computers"
#define USBD_PRODUCT      "Pico Pal"

#define TUD_RPI_RESET_DESC_LEN  9

#define USBD_ITF_CDC       (0)   // occupies 0 and 1
#define USBD_ITF_RPI_RESET (2)   // MUST stay 2 (reset_interface.c hard-codes it)
#define USBD_ITF_MSC       (3)
#define USBD_ITF_MAX       (4)

#define USBD_DESC_LEN (TUD_CONFIG_DESC_LEN + TUD_CDC_DESC_LEN + \
                       TUD_RPI_RESET_DESC_LEN + TUD_MSC_DESC_LEN)

#define USBD_MAX_POWER_MA (250)

#define USBD_CDC_EP_CMD (0x81)
#define USBD_CDC_EP_OUT (0x02)
#define USBD_CDC_EP_IN  (0x82)
#define USBD_CDC_CMD_MAX_SIZE     (8)
#define USBD_CDC_IN_OUT_MAX_SIZE  (64)

#define USBD_MSC_EP_OUT (0x03)
#define USBD_MSC_EP_IN  (0x83)
#define USBD_MSC_EP_SIZE (64)   // full speed

#define USBD_STR_0         (0x00)
#define USBD_STR_MANUF     (0x01)
#define USBD_STR_PRODUCT   (0x02)
#define USBD_STR_SERIAL    (0x03)
#define USBD_STR_CDC       (0x04)
#define USBD_STR_RPI_RESET (0x05)
#define USBD_STR_MSC       (0x06)

static const tusb_desc_device_t usbd_desc_device = {
    .bLength            = sizeof(tusb_desc_device_t),
    .bDescriptorType    = TUSB_DESC_DEVICE,
    // 0x0210 is required for the Microsoft OS 2.0 descriptor that makes the
    // reset interface driverless; reset_interface.c supplies the matching BOS
    // descriptor, so this must not be lowered while that interface is enabled.
    .bcdUSB             = 0x0210,
    .bDeviceClass       = TUSB_CLASS_MISC,
    .bDeviceSubClass    = MISC_SUBCLASS_COMMON,
    .bDeviceProtocol    = MISC_PROTOCOL_IAD,
    .bMaxPacketSize0    = CFG_TUD_ENDPOINT0_SIZE,
    .idVendor           = USBD_VID,
    .idProduct          = USBD_PID,
    .bcdDevice          = 0x0100,
    .iManufacturer      = USBD_STR_MANUF,
    .iProduct           = USBD_STR_PRODUCT,
    .iSerialNumber      = USBD_STR_SERIAL,
    .bNumConfigurations = 1,
};

#define TUD_RPI_RESET_DESCRIPTOR(_itfnum, _stridx) \
  9, TUSB_DESC_INTERFACE, _itfnum, 0, 0, TUSB_CLASS_VENDOR_SPECIFIC, \
  RESET_INTERFACE_SUBCLASS, RESET_INTERFACE_PROTOCOL, _stridx,

static const uint8_t usbd_desc_cfg[USBD_DESC_LEN] = {
    TUD_CONFIG_DESCRIPTOR(1, USBD_ITF_MAX, USBD_STR_0, USBD_DESC_LEN,
                          0 /* bus powered */, USBD_MAX_POWER_MA),

    TUD_CDC_DESCRIPTOR(USBD_ITF_CDC, USBD_STR_CDC, USBD_CDC_EP_CMD,
                       USBD_CDC_CMD_MAX_SIZE, USBD_CDC_EP_OUT, USBD_CDC_EP_IN,
                       USBD_CDC_IN_OUT_MAX_SIZE),

    TUD_RPI_RESET_DESCRIPTOR(USBD_ITF_RPI_RESET, USBD_STR_RPI_RESET)

    TUD_MSC_DESCRIPTOR(USBD_ITF_MSC, USBD_STR_MSC, USBD_MSC_EP_OUT,
                       USBD_MSC_EP_IN, USBD_MSC_EP_SIZE),
};

static char usbd_serial_str[PICO_UNIQUE_BOARD_ID_SIZE_BYTES * 2 + 1];

static const char *const usbd_desc_str[] = {
    [USBD_STR_MANUF]     = USBD_MANUFACTURER,
    [USBD_STR_PRODUCT]   = USBD_PRODUCT,
    [USBD_STR_SERIAL]    = usbd_serial_str,
    [USBD_STR_CDC]       = "Pico Pal Serial",
    [USBD_STR_RPI_RESET] = "Reset",
    [USBD_STR_MSC]       = "Pico Pal SD Card",
};

const uint8_t *tud_descriptor_device_cb(void) {
    return (const uint8_t *)&usbd_desc_device;
}

const uint8_t *tud_descriptor_configuration_cb(uint8_t index) {
    (void)index;
    return usbd_desc_cfg;
}

const uint16_t *tud_descriptor_string_cb(uint8_t index, uint16_t langid) {
    (void)langid;
    #define USBD_DESC_STR_MAX (24)
    static uint16_t desc_str[USBD_DESC_STR_MAX];

    if (!usbd_serial_str[0]) {
        pico_get_unique_board_id_string(usbd_serial_str, sizeof(usbd_serial_str));
    }

    uint8_t len;
    if (index == 0) {
        desc_str[1] = 0x0409;   // English
        len = 1;
    } else {
        if (index >= sizeof(usbd_desc_str) / sizeof(usbd_desc_str[0])) return NULL;
        const char *str = usbd_desc_str[index];
        if (!str) return NULL;
        for (len = 0; len < USBD_DESC_STR_MAX - 1 && str[len]; ++len) {
            desc_str[1 + len] = str[len];
        }
    }
    desc_str[0] = (uint16_t)((TUSB_DESC_STRING << 8) | (2 * len + 2));
    return desc_str;
}

// ------------------------------------------------------------- session state

#define USB_MSC_BLOCK_SIZE 512u

static sd_card_t     *g_msc_sd       = NULL;   // NULL until a session inserts one
static volatile bool  g_msc_present  = false;  // is there a "card" in the reader?
static volatile bool  g_msc_locked   = false;  // host said PREVENT MEDIUM REMOVAL
static volatile bool  g_msc_touched  = false;  // host has actually read the volume
static volatile bool  g_msc_opened   = false;  // ... and has not ejected since
static volatile bool  g_msc_ejected  = false;  // host ejected it (safe to unplug)
static volatile bool  g_msc_io_error = false;  // an SD read/write failed mid-session
static volatile uint32_t g_msc_kib_read = 0, g_msc_kib_written = 0;
static volatile uint32_t g_msc_last_io_ms = 0;  // when the host last moved data
static volatile uint32_t g_msc_read_frac = 0, g_msc_write_frac = 0;  // sub-KiB carry

// USB_MSC_STATS (default 0): where a transfer's time goes. The File Transfer
// screen samples these once a second and shows rate / SD% / UI% / seeks, so a
// slow copy can be pinned on the card, the screen, or USB itself (the rest).
#ifndef USB_MSC_STATS
#define USB_MSC_STATS 0
#endif
#if USB_MSC_STATS
static uint32_t g_msc_sd_us   = 0;   // time inside the SD calls of read10/write10
static uint32_t g_msc_seeks   = 0;   // callbacks that did NOT continue the last one
static uint64_t g_msc_next_lba = 0;  // where the last callback ended
#define USB_MSC_STAT_BEGIN(lba_) \
    const uint32_t stat_t0_ = time_us_32(); \
    if ((uint64_t)(lba_) != g_msc_next_lba) g_msc_seeks++;
#define USB_MSC_STAT_END(lba_, n_) \
    g_msc_sd_us += time_us_32() - stat_t0_; \
    g_msc_next_lba = (uint64_t)(lba_) + (n_);
#else
#define USB_MSC_STAT_BEGIN(lba_)
#define USB_MSC_STAT_END(lba_, n_)
#endif

// Whether the host is likely to still have the volume mounted, i.e. whether
// ending the session right now risks a half-flushed write cache. Deliberately
// conservative: a host that has read us and neither ejected nor released its
// medium lock counts as mounted.
static inline bool usb_msc_host_has_volume(void) {
    return g_msc_present && !g_msc_ejected && tud_mounted() &&
           (g_msc_locked || g_msc_touched);
}

static inline bool usb_msc_host_connected(void) { return tud_mounted(); }
static inline bool usb_msc_medium_present(void)  { return g_msc_present; }
// "The host has the volume open." Sticky across a medium-lock release, unlike
// g_msc_touched, so the screen does not flip back to "connecting" the moment a
// host stops holding its lock.
static inline bool usb_msc_host_opened(void)     { return g_msc_opened; }

// How long the host has been quiet. The 3-5 seconds between a drive enumerating
// and appearing on the desktop is the OS walking the FAT, which is a solid burst
// of reads -- so "is the host still working?" is a question about I/O recency,
// not about whether it has read us at all.
static inline uint32_t usb_msc_ms_since_io(void) {
    if (!g_msc_last_io_ms) return 0xFFFFFFFFu;
    return to_ms_since_boot(get_absolute_time()) - g_msc_last_io_ms;
}
static inline bool usb_msc_was_ejected(void)    { return g_msc_ejected; }
static inline bool usb_msc_had_io_error(void)   { return g_msc_io_error; }
static inline uint32_t usb_msc_kib_read(void)   { return g_msc_kib_read; }
static inline uint32_t usb_msc_kib_written(void){ return g_msc_kib_written; }

// Finish any open SD stream (see sd_stream_write in sd_card.c). Returns false
// if the card reported an error closing it -- i.e. the last write may not have
// landed -- so the SCSI barrier that asked can fail instead of lying.
static bool usb_msc_flush(void) {
    if (!g_msc_sd || !sd_stream_is_open(g_msc_sd)) return true;
    int rc = sd_stream_close(g_msc_sd);
    if (rc != SD_BLOCK_DEVICE_ERROR_NONE) {
        printf("[usb_msc] stream close -> %d\n", rc);
        g_msc_io_error = true;
        return false;
    }
    return true;
}

// Call from the session loop. A host that has stopped moving data gets its
// stream closed after USB_MSC_STREAM_IDLE_MS, so the card's final commit never
// waits on the next command or the end of the session. Short enough to be
// well inside any "copy finished, now unplug" gap; long enough that the gaps
// between consecutive USB commands of one copy (sub-millisecond) never hit it.
#ifndef USB_MSC_STREAM_IDLE_MS
#define USB_MSC_STREAM_IDLE_MS 20u
#endif
static inline void usb_msc_service(void) {
    if (g_msc_sd && sd_stream_is_open(g_msc_sd) &&
        usb_msc_ms_since_io() >= USB_MSC_STREAM_IDLE_MS) {
        usb_msc_flush();
    }
}

// Put a card in the reader. The caller MUST already have unmounted our own
// FatFs -- from here until usb_msc_remove() the host owns the filesystem.
static void usb_msc_insert(sd_card_t *pSD) {
    g_msc_sd       = pSD;
    g_msc_locked   = false;
    g_msc_touched  = false;
    g_msc_opened   = false;
    g_msc_ejected  = false;
    g_msc_io_error = false;
    g_msc_kib_read = g_msc_kib_written = 0;
    g_msc_read_frac = g_msc_write_frac = 0;
    g_msc_last_io_ms = 0;
    __atomic_store_n(&g_msc_present, true, __ATOMIC_RELEASE);
}

// Take the card back out. Every later SCSI command answers "medium not
// present", so the host's next poll sees an empty reader rather than a drive
// that returns garbage.
static void usb_msc_remove(void) {
    __atomic_store_n(&g_msc_present, false, __ATOMIC_RELEASE);
    if (g_msc_sd) usb_msc_flush();
    g_msc_locked  = false;
    g_msc_touched = false;
    g_msc_sd      = NULL;
}

// ------------------------------------------------------------ SCSI callbacks

void tud_msc_inquiry_cb(uint8_t lun, uint8_t vendor_id[8], uint8_t product_id[16],
                        uint8_t product_rev[4]) {
    (void)lun;
    // Space-padded, NOT NUL-terminated: these are fixed-width SCSI fields.
    memcpy(vendor_id,  "PicoPal ",         8);
    memcpy(product_id, "SD Card         ", 16);
    memcpy(product_rev, "1.0 ",             4);
}

bool tud_msc_test_unit_ready_cb(uint8_t lun) {
    if (!g_msc_present) {
        // NOT READY / MEDIUM NOT PRESENT — the "empty card reader" answer.
        tud_msc_set_sense(lun, SCSI_SENSE_NOT_READY, 0x3A, 0x00);
        return false;
    }
    return true;
}

void tud_msc_capacity_cb(uint8_t lun, uint32_t *block_count, uint16_t *block_size) {
    (void)lun;
    *block_size  = (uint16_t)USB_MSC_BLOCK_SIZE;
    // sd_sectors() reads the driver's cached capacity from the card's CSD, so
    // it stays valid across our f_unmount -- the card itself is still
    // initialised, only FatFs is gone.
    *block_count = (g_msc_present && g_msc_sd) ? (uint32_t)sd_sectors(g_msc_sd) : 0;
}

bool tud_msc_is_writable_cb(uint8_t lun) {
    (void)lun;
    return g_msc_present;
}

// The host locking the medium is the clearest signal it has the volume mounted;
// releasing the lock is most of what an "eject" looks like on macOS and Linux.
bool tud_msc_prevent_allow_medium_removal_cb(uint8_t lun, uint8_t prohibit_removal,
                                             uint8_t control) {
    (void)lun; (void)control;
    g_msc_locked = (prohibit_removal != 0);
    if (!prohibit_removal) {
        g_msc_touched = false;
        usb_msc_flush();
    }
    return true;
}

// START STOP UNIT with load_eject and start=0 is the explicit "eject" the OS
// sends when the user unmounts the drive. Pulling the medium here is what turns
// the screen's status line into "Ejected - safe to unplug".
bool tud_msc_start_stop_cb(uint8_t lun, uint8_t power_condition, bool start,
                           bool load_eject) {
    (void)lun; (void)power_condition;
    if (load_eject && !start) {
        usb_msc_flush();   // before the medium goes: the card is still ours to stop
        __atomic_store_n(&g_msc_present, false, __ATOMIC_RELEASE);
        g_msc_locked  = false;
        g_msc_touched = false;
        g_msc_opened  = false;
        g_msc_ejected = true;
        printf("[usb_msc] host ejected the card\n");
    }
    return true;
}

int32_t tud_msc_read10_cb(uint8_t lun, uint32_t lba, uint32_t offset, void *buffer,
                          uint32_t bufsize) {
    (void)lun;
    if (!g_msc_present || !g_msc_sd) {
        tud_msc_set_sense(lun, SCSI_SENSE_NOT_READY, 0x3A, 0x00);
        return -1;
    }
    // The block size (512) is never larger than CFG_TUD_MSC_EP_BUFSIZE, so
    // TinyUSB always hands us whole sectors starting on a sector boundary. If
    // that ever stops being true, fail loudly rather than misplace data.
    if (offset != 0 || (bufsize % USB_MSC_BLOCK_SIZE) != 0) {
        tud_msc_set_sense(lun, SCSI_SENSE_ILLEGAL_REQUEST, 0x21, 0x00);
        return -1;
    }
    const uint32_t count = bufsize / USB_MSC_BLOCK_SIZE;
    if (count == 0) return 0;

    // Streamed: the CMD18 stays open while the host keeps reading in order (a
    // big file, or the FAT walk at mount). A stream error falls back to the
    // proven sd_read_blocks(), which owns the retries and wedge recovery.
    USB_MSC_STAT_BEGIN(lba)
    int rc = sd_stream_read(g_msc_sd, (uint8_t *)buffer, lba, count);
    if (rc != SD_BLOCK_DEVICE_ERROR_NONE) {
        rc = sd_read_blocks(g_msc_sd, (uint8_t *)buffer, lba, count);
    }
    USB_MSC_STAT_END(lba, count)
    watchdog_update();
    if (rc != SD_BLOCK_DEVICE_ERROR_NONE) {
        printf("[usb_msc] read lba=%lu n=%lu -> %d\n",
               (unsigned long)lba, (unsigned long)count, rc);
        g_msc_io_error = true;
        // MEDIUM ERROR / UNRECOVERED READ ERROR
        tud_msc_set_sense(lun, SCSI_SENSE_MEDIUM_ERROR, 0x11, 0x00);
        return -1;
    }
    g_msc_touched = true;
    g_msc_opened  = true;
    g_msc_last_io_ms = to_ms_since_boot(get_absolute_time());
    g_msc_read_frac += bufsize;
    g_msc_kib_read  += g_msc_read_frac / 1024u;
    g_msc_read_frac %= 1024u;
    return (int32_t)bufsize;
}

int32_t tud_msc_write10_cb(uint8_t lun, uint32_t lba, uint32_t offset,
                           uint8_t *buffer, uint32_t bufsize) {
    (void)lun;
    if (!g_msc_present || !g_msc_sd) {
        tud_msc_set_sense(lun, SCSI_SENSE_NOT_READY, 0x3A, 0x00);
        return -1;
    }
    if (offset != 0 || (bufsize % USB_MSC_BLOCK_SIZE) != 0) {
        tud_msc_set_sense(lun, SCSI_SENSE_ILLEGAL_REQUEST, 0x21, 0x00);
        return -1;
    }
    const uint32_t count = bufsize / USB_MSC_BLOCK_SIZE;
    if (count == 0) return 0;

    // Streamed: the CMD25 stays open while the host keeps writing in order, so
    // a file copy is one long sequential write instead of a commit every 4 KB.
    // A failed stream has already been stopped; retry once the proven way.
    USB_MSC_STAT_BEGIN(lba)
    int rc = sd_stream_write(g_msc_sd, buffer, lba, count);
    if (rc != SD_BLOCK_DEVICE_ERROR_NONE) {
        rc = sd_write_blocks(g_msc_sd, buffer, lba, count);
    }
    USB_MSC_STAT_END(lba, count)
    watchdog_update();
    if (rc != SD_BLOCK_DEVICE_ERROR_NONE) {
        printf("[usb_msc] write lba=%lu n=%lu -> %d\n",
               (unsigned long)lba, (unsigned long)count, rc);
        g_msc_io_error = true;
        // MEDIUM ERROR / WRITE FAULT
        tud_msc_set_sense(lun, SCSI_SENSE_MEDIUM_ERROR, 0x03, 0x00);
        return -1;
    }
    g_msc_touched = true;
    g_msc_opened  = true;
    g_msc_last_io_ms = to_ms_since_boot(get_absolute_time());
    g_msc_write_frac += bufsize;
    g_msc_kib_written += g_msc_write_frac / 1024u;
    g_msc_write_frac %= 1024u;
    return (int32_t)bufsize;
}

// Anything TinyUSB does not implement itself lands here. We support no vendor
// commands, so the honest answer is "invalid command" -- returning 0 instead
// would tell the host the command succeeded.
int32_t tud_msc_scsi_cb(uint8_t lun, uint8_t const scsi_cmd[16], void *buffer,
                        uint16_t bufsize) {
    (void)buffer; (void)bufsize;
    switch (scsi_cmd[0]) {
        case 0x35:  // SYNCHRONIZE CACHE (10) -- no enum for it in this TinyUSB
            // No cache of ours, but a write STREAM may be open: the host uses
            // this as its "are you done?" barrier before it unmounts, so the
            // card's final commit happens here, and a failure is reported.
            if (!usb_msc_flush()) {
                tud_msc_set_sense(lun, SCSI_SENSE_MEDIUM_ERROR, 0x03, 0x00);
                return -1;
            }
            return 0;
        default:
            tud_msc_set_sense(lun, SCSI_SENSE_ILLEGAL_REQUEST, 0x20, 0x00);
            return -1;
    }
}

#endif /* USB_MSC_H */

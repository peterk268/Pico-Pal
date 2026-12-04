#ifndef _RP2350_GBC_TUSB_CONFIG_H_
#define _RP2350_GBC_TUSB_CONFIG_H_

// ============================================================================
// TinyUSB device configuration for the RP2350-GBC.
//
// This file REPLACES the Pico SDK's own pico_stdio_usb/include/tusb_config.h.
// The SDK's copy compiles to nothing once the app links `tinyusb_device`
// (it is wrapped in `#if !defined(LIB_TINYUSB_HOST) && !defined(LIB_TINYUSB_DEVICE)`),
// which is exactly the SDK's hook for "the application is driving TinyUSB
// itself" -- so we must supply the whole configuration here, and `usb/` has to
// stay AHEAD of the SDK's include directory (see target_include_directories
// BEFORE ... in CMakeLists.txt) or the empty SDK copy wins and CFG_TUD_CDC
// silently becomes 0.
//
// What we add to the SDK's stock set is CFG_TUD_MSC: the File Transfer app's
// USB mode exposes the SD card to a host computer as a mass-storage drive
// (usb_msc.h). CDC and the vendor reset interface are kept exactly as the SDK
// had them so USB serial logging and `picotool`-driven BOOTSEL still work.
// ============================================================================

#include "pico/stdio_usb.h"     // PICO_STDIO_USB_* knobs (reset interface, MS OS 2.0)

#ifdef __cplusplus
extern "C" {
#endif

#define CFG_TUSB_RHPORT0_MODE   (OPT_MODE_DEVICE)

#define CFG_TUD_CDC             (1)
#define CFG_TUD_MSC             (1)

// The RP2350's USB controller is full-speed only, so the SDK's
// "high speed ? 512 : 64" ternaries always resolve to 64 here. Spelled out as
// literals because tusb_config.h is included before TUD_OPT_HIGH_SPEED exists.
#ifndef CFG_TUD_CDC_RX_BUFSIZE
#define CFG_TUD_CDC_RX_BUFSIZE  (64)
#endif
#ifndef CFG_TUD_CDC_TX_BUFSIZE
#define CFG_TUD_CDC_TX_BUFSIZE  (64)
#endif
#ifndef CFG_TUD_CDC_EP_BUFSIZE
#define CFG_TUD_CDC_EP_BUFSIZE  (64)
#endif

// MSC transfer buffer, in .bss inside msc_device.c. This is the chunk size the
// read10/write10 callbacks are handed, so it sets how many 512-byte sectors we
// can push through the SD driver per SPI transaction: 4 KB = 8 sectors a go,
// which is what keeps the transfer near the ~1.1 MB/s full-speed bulk ceiling
// instead of paying SD command overhead every single sector. Costs 4 KB of SRAM
// for the life of the firmware -- the one place USB support shows up in the
// memory budget (see project_mem_footprint).
#ifndef CFG_TUD_MSC_EP_BUFSIZE
#define CFG_TUD_MSC_EP_BUFSIZE  (4096)
#endif

// Verbatim from the SDK's config: the vendor class is linked only to carry the
// Microsoft OS 2.0 descriptor that makes the reset interface driverless on
// Windows. reset_interface.c supplies its own class driver either way.
#if !PICO_STDIO_USB_RESET_INTERFACE_SUPPORT_MS_OS_20_DESCRIPTOR
#define CFG_TUD_VENDOR            (0)
#else
#define CFG_TUD_VENDOR            (1)
#define CFG_TUD_VENDOR_RX_BUFSIZE (256)
#define CFG_TUD_VENDOR_TX_BUFSIZE (256)
#endif

// ---------------------------------------------------------------- host role
// Notes' USB keyboard (ext_keyboard.h) turns the same port into a HOST at run
// time: tud_deinit(), then tusb_rhport_init(0, HOST). Port 0 stays DEVICE in
// CFG_TUSB_RHPORT0_MODE, so the SDK's tusb_init() at boot still brings up only
// the device -- the host stack is compiled in (CFG_TUH_ENABLED forced on
// below) but sits idle until Notes asks for it.
//
// The host sources are added to the target by hand in CMakeLists.txt, NOT by
// linking `tinyusb_host`: that library defines LIB_TINYUSB_HOST, which compiles
// pico_stdio_usb (USB serial + the reset interface) out of the whole firmware.
#include "../board_rev.h"   // relative: SDK-compiled TinyUSB files lack the project root on their path
#if ENABLE_USB_KEYBOARD
#define CFG_TUH_ENABLED             (1)
#define CFG_TUH_MAX_SPEED           (OPT_MODE_FULL_SPEED)
#define CFG_TUH_HUB                 (1)     // a keyboard with a built-in hub enumerates behind one
#define CFG_TUH_DEVICE_MAX          (4)
#define CFG_TUH_HID                 (4)     // interfaces: a keyboard is often 2-3 (keys, media, mouse)
#define CFG_TUH_ENUMERATION_BUFSIZE (256)
#define CFG_TUH_HID_EPIN_BUFSIZE    (64)
#define CFG_TUH_HID_EPOUT_BUFSIZE   (64)
#endif

#ifdef __cplusplus
}
#endif

#endif /* _RP2350_GBC_TUSB_CONFIG_H_ */

// ===================================================================
// helix_port.h — bare-metal RP2350 shims for the Helix AAC decoder
// ===================================================================
// The vendored Helix AAC files come from the ESP8266Audio Arduino port,
// which pulls in <Arduino.h>/<pgmspace.h> and stores constant tables in
// flash via PROGMEM / pgm_read_*. The RP2350 has unified memory and no
// Arduino runtime, so PROGMEM is a no-op and pgm_read_* are plain reads.
// aaccommon.h includes this instead of the Arduino headers.
//
// This is the only local addition to the otherwise-unmodified Helix
// sources (plus a one-line ARM branch in assembly.h and dropping the
// SBR enable in aaccommon.h — this is an AAC-LC-only, patent-clean build).
#ifndef HELIX_PORT_H
#define HELIX_PORT_H

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef PROGMEM
#define PROGMEM
#endif
#ifndef PROGMEM32
#define PROGMEM32
#endif
#ifndef pgm_read_byte
#define pgm_read_byte(a)  (*(const unsigned char  *)(a))
#endif
#ifndef pgm_read_word
#define pgm_read_word(a)  (*(const unsigned short *)(a))
#endif
#ifndef pgm_read_dword
#define pgm_read_dword(a) (*(const unsigned long  *)(a))
#endif
#ifndef memcpy_P
#define memcpy_P memcpy
#endif

#endif // HELIX_PORT_H

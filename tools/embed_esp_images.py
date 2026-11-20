#!/usr/bin/env python3
"""Embed the ESP32 images (bootloader, partition table, app) into the RP2350
firmware as zlib-compressed C arrays. Run by CMakeLists.txt at configure time.

usage: embed_esp_images.py OUT.h name=path.bin [name=path.bin ...]

For each image it writes:
  <name>_bin[]           the zlib stream (zlib.compress level 9, header included:
                         what the ESP32 ROM's FLASH_DEFL_* commands inflate)
  <name>_bin_size        its length; 0 = image missing (a 1-byte stub array)
  <name>_bin_raw_size    the uncompressed length, padded with 0xFF to 4 bytes
  <name>_bin_md5[16]     MD5 of <name>_bin as embedded: esp_link_images_intact()
                         checks the bytes in RP2350 flash against it
  <name>_bin_raw_md5[16] MD5 of the padded uncompressed image: what the ESP's
                         flash must hash to after the upload
The app is ~1.46 MB raw, ~0.93 MB compressed.
"""
import hashlib
import os
import sys
import zlib


def c_bytes(data):
    out = []
    for i in range(0, len(data), 24):
        out.append(",".join("0x%02x" % b for b in data[i:i + 24]) + ",")
    return "\n".join(out)


def main():
    out_path = sys.argv[1]
    parts = ["#include <stdint.h>\n"]
    for pair in sys.argv[2:]:
        name, path = pair.split("=", 1)
        if os.path.exists(path):
            raw = open(path, "rb").read()
            raw += b"\xff" * (-len(raw) % 4)
            z = zlib.compress(raw, 9)
            parts.append("const uint8_t  %s_bin[] = {\n%s\n};\n" % (name, c_bytes(z)))
            parts.append("const uint32_t %s_bin_size = sizeof(%s_bin);\n" % (name, name))
            parts.append("const uint32_t %s_bin_raw_size = %d;\n" % (name, len(raw)))
            parts.append("const uint8_t  %s_bin_md5[16] = {%s};\n" % (name, c_bytes(hashlib.md5(z).digest())))
            parts.append("const uint8_t  %s_bin_raw_md5[16] = {%s};\n" % (name, c_bytes(hashlib.md5(raw).digest())))
            print("esp_link: embedded %s (%d -> %d bytes compressed)" % (path, len(raw), len(z)))
        else:
            parts.append("const uint8_t  %s_bin[1] = {0};\n" % name)
            parts.append("const uint32_t %s_bin_size = 0;\n" % name)
            parts.append("const uint32_t %s_bin_raw_size = 0;\n" % name)
            parts.append("const uint8_t  %s_bin_md5[16] = {0};\n" % name)
            parts.append("const uint8_t  %s_bin_raw_md5[16] = {0};\n" % name)
            print("esp_link: MISSING %s (0-size stub; build esp32/esp-link)" % path)
    with open(out_path, "w") as f:
        f.write("".join(parts))


if __name__ == "__main__":
    main()

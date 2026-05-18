# ESP-IDF project: esp-link
#
# The single resident firmware on the ESP32 co-processor. It services the
# RP2350 link (ping / info / reboot-to-download) over UART0.
#
# Build a normal image:        idf.py set-target esp32 && idf.py build
# Build a "v2" proof image:    idf.py -DESP_LINK_FW_MINOR=2 build
#   (the RP2350 bring-up test embeds build/esp-link.bin and flashes it; a
#    bumped version makes the successful reflash visible via GET_INFO.)

cmake_minimum_required(VERSION 3.16)

set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../components")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(esp-link)

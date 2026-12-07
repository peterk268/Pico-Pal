# ESP-IDF project: esp-link
#
# The single resident firmware on the ESP32 co-processor. It services the
# RP2350 link (ping / info / reboot-to-download) over UART0.
#
# Built automatically by the RP2350 build (top-level CMakeLists.txt,
# ESP_LINK_AUTOBUILD), which embeds build/esp-link.bin. By hand:
#   idf.py -DESP_LINK_BT_ENABLE=1 build
# The BOARD is not a flag: it is read from board_rev.h in the repo root.
#
# The firmware VERSION is set in esp_link_version.h in the repo root, and
# nowhere else. The C code compiles it in (GET_INFO reports it), and it is
# stamped into esp-link.bin as the app version (PROJECT_VER), where the RP2350
# build reads it back to tell whether the embedded image is up to date.

cmake_minimum_required(VERSION 3.16)

set(ESP_LINK_VERSION_H "${CMAKE_CURRENT_LIST_DIR}/../../esp_link_version.h")
file(STRINGS "${ESP_LINK_VERSION_H}" _esp_link_ver
     REGEX "^#define ESP_LINK_FW_VERSION_(MAJOR|MINOR) +[0-9]+")
if(NOT _esp_link_ver MATCHES "MAJOR +([0-9]+)")
    message(FATAL_ERROR "esp_link_version.h: no ESP_LINK_FW_VERSION_MAJOR line")
endif()
set(_esp_link_major ${CMAKE_MATCH_1})
if(NOT _esp_link_ver MATCHES "MINOR +([0-9]+)")
    message(FATAL_ERROR "esp_link_version.h: no ESP_LINK_FW_VERSION_MINOR line")
endif()
set(PROJECT_VER "${_esp_link_major}.${CMAKE_MATCH_1}")
# A version bump re-runs this configure, so PROJECT_VER follows it.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${ESP_LINK_VERSION_H}")

# -DESP_LINK_FW_MAJOR / -DESP_LINK_FW_MINOR used to set the version, and stayed
# in the build cache. They are ignored now: drop them, and say so once.
foreach(_old ESP_LINK_FW_MAJOR ESP_LINK_FW_MINOR)
    if(DEFINED ${_old})
        message(WARNING "${_old}=${${_old}} is ignored, and removed from the build "
                        "cache: the version is set in esp_link_version.h "
                        "(now ${PROJECT_VER}).")
        unset(${_old} CACHE)
        unset(${_old})
    endif()
endforeach()

# -DCART_RAIL_SPLIT used to pick the board, and stayed in the build cache. The
# board now comes from board_rev.h (components/esp_link_device/CMakeLists.txt),
# so drop the flag the same way, and re-configure whenever board_rev.h changes.
if(DEFINED CART_RAIL_SPLIT)
    message(WARNING "CART_RAIL_SPLIT=${CART_RAIL_SPLIT} is ignored, and removed from "
                    "the build cache: the board is set in board_rev.h "
                    "(BOARD_REV_6 / BOARD_V6_MOCKUP).")
    unset(CART_RAIL_SPLIT CACHE)
    unset(CART_RAIL_SPLIT)
endif()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
             "${CMAKE_CURRENT_LIST_DIR}/../../board_rev.h")

set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../components")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(esp-link)

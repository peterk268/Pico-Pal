# Generated Cmake Pico project file

cmake_minimum_required(VERSION 3.13)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Initialise pico_sdk from installed location
# (note this can come from environment, CMake cache etc)

# == DO NOT EDIT THE FOLLOWING LINES for the Raspberry Pi Pico VS Code Extension to work ==
if(WIN32)
    set(USERHOME $ENV{USERPROFILE})
else()
    set(USERHOME $ENV{HOME})
endif()
set(sdkVersion 2.2.0)
set(toolchainVersion 13_3_Rel1)
set(picotoolVersion 2.2.0-a4)
set(picoVscode ${USERHOME}/.pico-sdk/cmake/pico-vscode.cmake)
if (EXISTS ${picoVscode})
    include(${picoVscode})
endif()
# ====================================================================================
set(PICO_BOARD solderparty_rp2350_stamp_xl CACHE STRING "Board type")

# the following enables the system malloc/free to be wrapped
set(SKIP_PICO_MALLOC 1)
# the following enables wrapping in sparkfun_pico builds
set(SFE_PICO_ALLOC_WRAP 1)
# the following enables the system malloc/free to be wrapped during compilation
add_definitions(-DSFE_PICO_ALLOC_WRAP)


# board_rev.h rides in pico/config.h so SDK/extras sources see the board too:
# pico-extras' scanvideo.c takes PICO_SCANVIDEO_ALT_SYNC_PIN_ORDER from it.
list(APPEND PICO_CONFIG_HEADER_FILES ${CMAKE_CURRENT_LIST_DIR}/board_rev.h)

# Pull in Raspberry Pi Pico SDK (must be before project)
include(pico_sdk_import.cmake)
# We also need PICO EXTRAS
set(PICO_EXTRAS_FETCH_FROM_GIT 1)
include(pico_extras_import.cmake)


project(RP2350_GBC C CXX ASM)

# Initialise the Raspberry Pi Pico SDK
pico_sdk_init()

# AAC-LC decoder for .m4a: FAAD2 2.11.4 (ext/faad2, GPL-2.0-or-later), float
# build, with Pico Pal's stack + out-of-memory patches; driven by inc/m4a.h
# through inc/aac_shim.h. AAC-LC only: SBR/PS (HE-AAC) are still patented and
# their sources aren't in the tree. See ext/faad2/README.md; test gate
# tools/aac_host/run_tests.sh.
set(AAC_FAAD2_LIB_SOURCES
    ext/faad2/libfaad/bits.c
    ext/faad2/libfaad/cfft.c
    ext/faad2/libfaad/common.c
    ext/faad2/libfaad/decoder.c
    ext/faad2/libfaad/drc.c
    ext/faad2/libfaad/error.c
    ext/faad2/libfaad/filtbank.c
    ext/faad2/libfaad/huffman.c
    ext/faad2/libfaad/is.c
    ext/faad2/libfaad/mdct.c
    ext/faad2/libfaad/mp4.c
    ext/faad2/libfaad/ms.c
    ext/faad2/libfaad/output.c
    ext/faad2/libfaad/pns.c
    ext/faad2/libfaad/pulse.c
    ext/faad2/libfaad/specrec.c
    ext/faad2/libfaad/syntax.c
    ext/faad2/libfaad/tns.c
)

# Add executable. Default name is the project name, version 0.1

set(RP2350_GBC_APP_SOURCES
    main.c
    ext/minigb_apu/minigb_apu.c
    ext/i2s/i2s.c
    esp_link.c
    esp_link_spi.c
    esp_serial_flasher_port.c
    # Apple Lossless (ALAC) decode path — Apache-2.0 reference decoder (decode
    # only) + a C shim. Driven by inc/m4a.h (MP4 demuxer). See inc/alac_shim.h.
    ext/alac/alac_shim.cpp
    ext/alac/ALACDecoder.cpp
    ext/alac/ALACBitUtilities.c
    ext/alac/EndianPortable.c
    ext/alac/ag_dec.c
    ext/alac/dp_dec.c
    ext/alac/matrix_dec.c
    # AAC-LC decode path: FAAD2 + its shim (AAC_FAAD2_LIB_SOURCES, above).
    ext/faad2/aac_shim_faad.c
    ${AAC_FAAD2_LIB_SOURCES}
    # Baseline JPEG decode (photo viewer + .jpg wallpapers) — TJpgDec R0.03,
    # vendored from ext/lvgl/src/extra/libs/sjpg with LVGL's LV_USE_SJPG gate
    # removed and its own tjpgdcnf.h (RGB565 out, descaling on). LVGL's own
    # SJPG decoder stays disabled; jpeg.h drives TJpgDec directly.
    ext/tjpgd/tjpgd.c
    # Game Gear / Master System core (docs/multi-core-roadmap.md Phase 1):
    # SMS Plus video/system hardware (GPL-2+, via pico-smsplus, GPLv3), our Z80
    # (superzazu/z80, MIT, modified) and our own SN76489 PSG + platform glue.
    # Hot code and state go in the GG slice of the game-only RAM region.
    ext/smsplus/sms.c
    ext/smsplus/vdp.c
    ext/smsplus/render.c
    ext/smsplus/loadrom.c
    ext/z80/z80.c
    cores/gg/gg_psg.c
    cores/gg/gg_system.c
    # NES core (docs/multi-core-roadmap.md): CPU semantics + mappers derived
    # from agnes (MIT, ext/agnes); scanline PPU, APU and glue ours. Hot code and
    # state go in the NES slice of the game-only RAM region.
    cores/nes/nes_cpu.c
    cores/nes/nes_ppu.c
    cores/nes/nes_mapper.c
    cores/nes/nes_apu.c
    cores/nes/nes_system.c
    # GBA = Pokemon Emerald via on-device static recompilation (docs/gba-emerald.md):
    # all in-house. Used with ENABLE_GBA (gba_core.h) or GBA_BENCH (gba_bench.h);
    # unreferenced otherwise, so --gc-sections drops it from normal builds.
    # gba_rec.c + gba_recipe.c are the translator (first launch only: flash).
    cores/gba/gba_rec.c
    cores/gba/gba_recipe.c
    cores/gba/gba_cpu.c
    cores/gba/gba_mem.c
    cores/gba/gba_io.c
    cores/gba/gba_bios.c
    cores/gba/gba_ppu.c
    cores/gba/gba_cart.c
    cores/gba/gba_state.c
    cores/gba/gba_apu.c
    cores/gba/gba_rt.c
    cores/gba/gba_pp.c
    cores/gba/gba_mix.c
    cores/gba/gba_rt_m33.S
)

add_executable(RP2350_GBC ${RP2350_GBC_APP_SOURCES})

# FAAD2 reads its build settings from ext/faad2/config.h (AAC-LC only, no SBR)
# via HAVE_CONFIG_H, and includes its headers as "codebook/..." and
# "neaacdec.h": both only for its own sources, not the whole firmware.
set_source_files_properties(${AAC_FAAD2_LIB_SOURCES} PROPERTIES
    COMPILE_DEFINITIONS HAVE_CONFIG_H=1
    INCLUDE_DIRECTORIES "${CMAKE_CURRENT_LIST_DIR}/ext/faad2/include;${CMAKE_CURRENT_LIST_DIR}/ext/faad2/libfaad"
)

# TinyUSB's HOST stack, for Notes' USB keyboard (ext_keyboard.h). Added as
# plain sources, NOT by linking `tinyusb_host`: that library defines
# LIB_TINYUSB_HOST, which compiles pico_stdio_usb -- USB serial and picotool's
# reset interface -- out of the firmware. Each file is wrapped in
# CFG_TUH_ENABLED, which usb/tusb_config.h turns on only with board_rev.h
# ENABLE_USB_KEYBOARD, so on every other board they compile to nothing.
target_sources(RP2350_GBC PRIVATE
    ${PICO_TINYUSB_PATH}/src/host/usbh.c
    ${PICO_TINYUSB_PATH}/src/host/hub.c
    ${PICO_TINYUSB_PATH}/src/class/hid/hid_host.c
    ${PICO_TINYUSB_PATH}/src/portable/raspberrypi/rp2040/hcd_rp2040.c
)

pico_set_linker_script(RP2350_GBC ${CMAKE_CURRENT_LIST_DIR}/linker_custom.ld)

add_subdirectory(ext/FatFs_SPI)
add_subdirectory(ext/lvgl)
add_subdirectory(ext/sparkfun_pico)
set(PICO_HDMI_RUNTIME_MODES ON CACHE BOOL "Use runtime video mode switching" FORCE)
add_subdirectory(ext/pico_hdmi)

# --- ESP32 co-processor link: esp-serial-flasher (UART, MD5, custom port) ---
set(PORT USER_DEFINED)
set(SERIAL_FLASHER_INTERFACE_UART true)
set(MD5_ENABLED 1)
add_subdirectory(ext/esp-serial-flasher)

# Embed the ESP-IDF images (bootloader + partition-table + app) as C arrays so
# the RP2350 can BOTH first-install a blank ESP and update the app over the
# GPIO0 strap. Generated at CONFIGURE time. Any missing .bin emits a 0-size stub
# so the RP2350 still builds (the bring-up test then skips whatever it can't
# flash).
#
# CMAKE_CONFIGURE_DEPENDS below is what makes "configure time" safe: without it
# a plain `ninja` after rebuilding esp32/esp-link silently re-embeds the STALE
# array, and the version gate in esp_link.c then flashes an image older than
# ESP_LINK_FW_EXPECTED_MINOR, reboots to verify, reads the same old version back
# and flashes again -- forever. Listing the .bin files as configure
# dependencies makes ninja re-run cmake whenever one of them changes.
set(ESP_IMG_DIR ${CMAKE_CURRENT_LIST_DIR}/esp32/esp-link/build)
set(ESP_TESTAPP_HDR ${CMAKE_BINARY_DIR}/esp_link_testapp_image.h)

# Build the ESP32 firmware first, so one build makes BOTH halves for the board
# board_rev.h names. The ESP build reads the board from board_rev.h itself
# (esp32/components/esp_link_device/CMakeLists.txt); this only runs idf.py.
# It runs HERE, at configure time, because the embed below happens at configure
# time: a build-time step would embed the previous image and only catch up on
# the next build. So every ESP source, and the repo-root headers the ESP
# compiles (board_rev.h, esp_link_version.h, the two protocol headers), is a
# configure dependency: touch one and the next build re-runs cmake, which runs
# idf.py (incremental), then embeds the fresh image. Nothing ESP-side changed =
# no re-run, no cost.
#   ESP_LINK_AUTOBUILD=OFF  embed whatever is in esp32/esp-link/build, as before.
#   ESP_IDF_PATH            the ESP-IDF checkout (default $IDF_PATH, else ~/esp/esp-idf).
#   ESP_LINK_IDF_ARGS       feature flags for idf.py; NOT the board.
# Skipped when board_rev.h says there is no ESP (v5 and earlier).
option(ESP_LINK_AUTOBUILD "Build esp32/esp-link with idf.py before embedding its image" ON)
set(_esp_idf_default "$ENV{IDF_PATH}")
if(NOT _esp_idf_default)
    set(_esp_idf_default "$ENV{HOME}/esp/esp-idf")
endif()
set(ESP_IDF_PATH "${_esp_idf_default}" CACHE PATH "ESP-IDF checkout used to build esp32/esp-link")
set(ESP_LINK_IDF_ARGS
    "-DESP_LINK_SPI_SLAVE_ENABLE=1;-DESP_LINK_BT_ENABLE=1;-DESP_LINK_IR_ENABLE=0;-DCART_SPLIT_MISO=1"
    CACHE STRING "Feature flags passed to idf.py for the embedded ESP image (the board comes from board_rev.h)")

# Does this board have an ESP at all? board_rev.h through the same compiler the
# firmware uses, so its #if logic is evaluated exactly as main.c sees it.
execute_process(
    COMMAND ${CMAKE_C_COMPILER} -E -dM -x c ${CMAKE_CURRENT_LIST_DIR}/board_rev.h
    OUTPUT_VARIABLE _board_macros
    ERROR_VARIABLE _board_err
    RESULT_VARIABLE _board_rc)
if(NOT _board_rc EQUAL 0)
    message(FATAL_ERROR "board_rev.h did not preprocess:\n${_board_err}")
endif()
set(_board_has_esp 0)
if(_board_macros MATCHES "#define ENABLE_ESP 1\n")
    set(_board_has_esp 1)
endif()

set(_esp_link_dir ${CMAKE_CURRENT_LIST_DIR}/esp32/esp-link)
file(GLOB_RECURSE _esp_srcs CONFIGURE_DEPENDS
     ${CMAKE_CURRENT_LIST_DIR}/esp32/components/*
     ${_esp_link_dir}/main/*)
list(APPEND _esp_srcs
     ${_esp_link_dir}/CMakeLists.txt
     ${_esp_link_dir}/sdkconfig
     ${_esp_link_dir}/sdkconfig.defaults
     ${_esp_link_dir}/partitions.csv
     ${CMAKE_CURRENT_LIST_DIR}/board_rev.h
     ${CMAKE_CURRENT_LIST_DIR}/esp_link_version.h
     ${CMAKE_CURRENT_LIST_DIR}/esp_link_proto.h
     ${CMAKE_CURRENT_LIST_DIR}/esp_link_spi_proto.h)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${_esp_srcs})

if(NOT ESP_LINK_AUTOBUILD)
    message(STATUS "esp_link: ESP_LINK_AUTOBUILD=OFF, embedding esp32/esp-link/build as it stands")
elseif(NOT _board_has_esp)
    message(STATUS "esp_link: board_rev.h has no ESP on this board, not building it")
elseif(CMAKE_HOST_WIN32)
    message(WARNING "esp_link: ESP_LINK_AUTOBUILD runs export.sh, which needs a Unix "
        "host; build esp32/esp-link by hand, or pass -DESP_LINK_AUTOBUILD=OFF.")
elseif(NOT EXISTS ${ESP_IDF_PATH}/export.sh)
    message(FATAL_ERROR "esp_link: no ESP-IDF at ESP_IDF_PATH=${ESP_IDF_PATH} "
        "(no export.sh), so the ESP firmware can't be built to match board_rev.h. "
        "Point -DESP_IDF_PATH=... at your ESP-IDF, or pass -DESP_LINK_AUTOBUILD=OFF "
        "to embed esp32/esp-link/build as it stands.")
else()
    set(_esp_idf_log ${CMAKE_BINARY_DIR}/esp_link_idf_build.log)
    message(STATUS "esp_link: building esp32/esp-link (idf.py, log: ${_esp_idf_log})")
    # $1 = ESP-IDF, $2 = project, the rest = idf.py flags. export.sh puts the
    # IDF python and the xtensa toolchain on PATH for this one shell only.
    execute_process(
        COMMAND bash -c "source \"$1/export.sh\" >/dev/null 2>&1 && idf.py -C \"$2\" \"\${@:3}\" build"
                esp-idf ${ESP_IDF_PATH} ${_esp_link_dir} ${ESP_LINK_IDF_ARGS}
        OUTPUT_FILE ${_esp_idf_log}
        ERROR_FILE ${_esp_idf_log}
        RESULT_VARIABLE _esp_idf_rc)
    if(NOT _esp_idf_rc EQUAL 0)
        file(STRINGS ${_esp_idf_log} _esp_idf_lines)
        list(LENGTH _esp_idf_lines _n)
        if(_n GREATER 40)
            math(EXPR _from "${_n} - 40")
            list(SUBLIST _esp_idf_lines ${_from} 40 _esp_idf_lines)
        endif()
        list(JOIN _esp_idf_lines "\n" _esp_idf_tail)
        message(FATAL_ERROR "esp_link: the ESP firmware build failed (full log: "
            "${_esp_idf_log}). Last lines:\n${_esp_idf_tail}")
    endif()
endif()
# name / path pairs, flashed at their standard single-app offsets.
set(_esp_imgs
    "esp_link_bootloader=${ESP_IMG_DIR}/bootloader/bootloader.bin"
    "esp_link_parttable=${ESP_IMG_DIR}/partition_table/partition-table.bin"
    "esp_link_testapp=${ESP_IMG_DIR}/esp-link.bin")
foreach(_pair IN LISTS _esp_imgs)
    string(REPLACE "=" ";" _kv ${_pair})
    list(GET _kv 1 _file)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${_file})
endforeach()
# Embedded COMPRESSED (zlib): the ESP32 ROM inflates them as it writes
# (FLASH_DEFL_*, esp_link_flash_region), which saves ~530 KB of RP2350 flash on
# the app and sends a third less over the UART. The script also stamps the MD5s
# esp_link.c checks (tools/embed_esp_images.py has the list). CMake can't
# deflate; Python is needed by ESP-IDF anyway.
find_package(Python3 REQUIRED COMPONENTS Interpreter)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${CMAKE_CURRENT_LIST_DIR}/tools/embed_esp_images.py)
execute_process(
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/tools/embed_esp_images.py ${ESP_TESTAPP_HDR} ${_esp_imgs}
    OUTPUT_VARIABLE _esp_embed_out
    RESULT_VARIABLE _esp_embed_rc)
if(NOT _esp_embed_rc EQUAL 0)
    message(FATAL_ERROR "tools/embed_esp_images.py failed (${_esp_embed_rc})")
endif()
message(STATUS "${_esp_embed_out}")

# Cart name database: inc/cart_name_db.h (tools/gen_cart_name_db.py) stays the
# source of truth; the firmware compiles a packed copy made here -- names
# byte-pair encoded, 16-bit offsets, ~104 KB less flash. The packer decodes
# every name back and fails the configure on any difference.
set(CART_DB_PACKED_HDR ${CMAKE_BINARY_DIR}/cart_name_db_packed.h)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    ${CMAKE_CURRENT_LIST_DIR}/inc/cart_name_db.h ${CMAKE_CURRENT_LIST_DIR}/tools/pack_cart_name_db.py)
execute_process(
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/tools/pack_cart_name_db.py
            ${CMAKE_CURRENT_LIST_DIR}/inc/cart_name_db.h ${CART_DB_PACKED_HDR}
    OUTPUT_VARIABLE _cart_db_out
    RESULT_VARIABLE _cart_db_rc)
if(NOT _cart_db_rc EQUAL 0)
    message(FATAL_ERROR "tools/pack_cart_name_db.py failed (${_cart_db_rc})")
endif()
message(STATUS "${_cart_db_out}")

# Emerald's recipe (docs/gba-emerald.md §8, §18): the code addresses the
# on-device translator needs (addresses and flags only, no game bytes), made
# on the PC by tools/gba_recipe/run_gate.sh and committed. Embedded as a C
# array; missing = a 0-size stub, and a build with ENABLE_GBA stops at
# gba_load.h's #error. Rewritten only when it changes (configure_file
# COPYONLY), so a reconfigure doesn't recompile.
set(GBA_RECIPE_FILE ${CMAKE_CURRENT_LIST_DIR}/cores/gba/emerald_usa.recipe)
set(GBA_RECIPE_HDR ${CMAKE_BINARY_DIR}/gba_recipe_data.h)
if(EXISTS ${GBA_RECIPE_FILE})
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${GBA_RECIPE_FILE})
    file(READ ${GBA_RECIPE_FILE} _gba_rc_hex HEX)
    string(LENGTH "${_gba_rc_hex}" _gba_rc_len)
    math(EXPR _gba_rc_len "${_gba_rc_len} / 2")
    string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," _gba_rc_arr "${_gba_rc_hex}")
else()
    set(_gba_rc_len 0)
    set(_gba_rc_arr "0")
endif()
file(WRITE ${GBA_RECIPE_HDR}.tmp
     "// generated by CMakeLists.txt from cores/gba/emerald_usa.recipe\n#define GBA_RECIPE_LEN ${_gba_rc_len}u\nstatic const unsigned char gba_recipe_bin[] = { ${_gba_rc_arr} };\n")
configure_file(${GBA_RECIPE_HDR}.tmp ${GBA_RECIPE_HDR} COPYONLY)
message(STATUS "gba: recipe embedded, ${_gba_rc_len} bytes")

# What VERSION the embedded app actually is, so the version gate can compare
# against the image in its hand instead of against ESP_LINK_FW_EXPECTED_MINOR
# alone. Read from the image itself: an ESP-IDF app starts its first segment
# with esp_app_desc_t at file offset 0x20 (magic 0xABCD5432), whose version
# string at 0x30 the ESP build sets from esp_link_version.h ("1.62"). So this
# is what the .bin was actually built as, stale or not.
# 0.0 means "could not tell" and the gate treats it as "trust the constant",
# i.e. exactly the old behaviour.
set(ESP_IMG_FW_MAJOR 0)
set(ESP_IMG_FW_MINOR 0)
set(_esp_cache ${ESP_IMG_DIR}/CMakeCache.txt)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${_esp_cache})
if(EXISTS ${ESP_IMG_DIR}/esp-link.bin)
    file(READ ${ESP_IMG_DIR}/esp-link.bin _esp_magic OFFSET 32 LIMIT 4 HEX)
    file(READ ${ESP_IMG_DIR}/esp-link.bin _esp_ver OFFSET 48 LIMIT 32 HEX)
    # "<digits>.<digits>\0" in hex: every digit is 0x30-0x39, the dot 0x2e.
    if(_esp_magic STREQUAL "3254cdab" AND
       _esp_ver MATCHES "^((3[0-9])+)2e((3[0-9])+)00")
        # Copy both captures first: string(REGEX ...) resets CMAKE_MATCH_*.
        set(_esp_maj_hex ${CMAKE_MATCH_1})
        set(_esp_min_hex ${CMAKE_MATCH_3})
        string(REGEX REPLACE "3([0-9])" "\\1" ESP_IMG_FW_MAJOR "${_esp_maj_hex}")
        string(REGEX REPLACE "3([0-9])" "\\1" ESP_IMG_FW_MINOR "${_esp_min_hex}")
    endif()
endif()
file(APPEND ${ESP_TESTAPP_HDR}
     "const uint8_t  esp_link_testapp_fw_major = ${ESP_IMG_FW_MAJOR};\n")
file(APPEND ${ESP_TESTAPP_HDR}
     "const uint8_t  esp_link_testapp_fw_minor = ${ESP_IMG_FW_MINOR};\n")
message(STATUS "esp_link: embedded app reports itself as fw ${ESP_IMG_FW_MAJOR}.${ESP_IMG_FW_MINOR}")

# The version this firmware requires: the same esp_link_version.h. Warn here,
# at build time, when the embedded image is older; on the device the version
# gate refuses to install it.
set(_esp_ver_h ${CMAKE_CURRENT_LIST_DIR}/esp_link_version.h)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${_esp_ver_h})
file(STRINGS ${_esp_ver_h} _esp_want REGEX "^#define ESP_LINK_FW_VERSION_(MAJOR|MINOR) +[0-9]+")
if(_esp_want MATCHES "MAJOR +([0-9]+)")
    set(_esp_want_major ${CMAKE_MATCH_1})
    if(_esp_want MATCHES "MINOR +([0-9]+)")
        set(_esp_want_minor ${CMAKE_MATCH_1})
        math(EXPR _esp_img_v "${ESP_IMG_FW_MAJOR} * 256 + ${ESP_IMG_FW_MINOR}")
        math(EXPR _esp_want_v "${_esp_want_major} * 256 + ${_esp_want_minor}")
        if(_esp_img_v GREATER 0 AND _esp_img_v LESS _esp_want_v)
            message(WARNING "esp_link: the embedded ESP image is "
                "${ESP_IMG_FW_MAJOR}.${ESP_IMG_FW_MINOR}, but esp_link_version.h "
                "says ${_esp_want_major}.${_esp_want_minor}. Rebuild esp32/esp-link "
                "(idf.py build); until then the device won't install it.")
        endif()
    endif()
endif()

# Which BOARD the embedded app was built for. CART_RAIL_SPLIT moves the ESP's
# fat-pipe CS and cart pins (esp32/.../esp_link_cart.h), so an image for the
# other board is not just stale but wrong; esp_link.c compares this against
# board_rev.h BOARD_CART_RAIL_SPLIT and fails the build on a mismatch. With
# ESP_LINK_AUTOBUILD the two always agree; the check is for images built by hand
# or with autobuild off. Read from the same CMakeCache as the version: the ESP
# build stores what it took from board_rev.h as ESP_LINK_CART_RAIL_SPLIT. A
# cache from before that (built with the retired idf.py -DCART_RAIL_SPLIT) is
# read the old way; never set there = the old default, 0. No app image at all =
# -1, nothing to compare.
set(ESP_IMG_RAIL_SPLIT 0)
if(NOT EXISTS ${ESP_IMG_DIR}/esp-link.bin)
    set(ESP_IMG_RAIL_SPLIT -1)
elseif(EXISTS ${_esp_cache})
    file(STRINGS ${_esp_cache} _rs REGEX "^ESP_LINK_CART_RAIL_SPLIT:[^=]*=")
    if(NOT _rs)
        file(STRINGS ${_esp_cache} _rs REGEX "^CART_RAIL_SPLIT:[^=]*=")
    endif()
    if(_rs)
        string(REGEX REPLACE "^[^=]*=" "" ESP_IMG_RAIL_SPLIT "${_rs}")
    endif()
endif()
file(APPEND ${ESP_TESTAPP_HDR}
     "#define ESP_LINK_TESTAPP_RAIL_SPLIT ${ESP_IMG_RAIL_SPLIT}\n")
message(STATUS "esp_link: embedded app built for CART_RAIL_SPLIT=${ESP_IMG_RAIL_SPLIT}")

pico_set_program_name(RP2350_GBC "RP2350_GBC")
pico_set_program_version(RP2350_GBC "0.1")

# Generate PIO header
pico_generate_pio_header(RP2350_GBC ${CMAKE_CURRENT_LIST_DIR}/ext/i2s/audio_i2s.pio)

# Modify the below lines to enable/disable output over UART/USB
pico_enable_stdio_uart(RP2350_GBC 1)
pico_enable_stdio_usb(RP2350_GBC 1)

# `usb` MUST stay ahead of the SDK's own include dir: usb/tusb_config.h shadows
# pico_stdio_usb/include/tusb_config.h, which compiles to nothing once we link
# tinyusb_device (see the comment at the top of usb/tusb_config.h).
target_include_directories(RP2350_GBC BEFORE PRIVATE usb inc ext/minigb_apu ext/i2s ext/tjpgd ${CMAKE_BINARY_DIR})

# Embed launcher icons + default background from images/*.png into a generated
# header. Drop PNGs (games.png, music.png, alarm.png, gmeter.png, wallpaper.png)
# into images/ and rebuild — they are baked into the firmware (no SD card
# needed). wallpaper.png is the built-in default background, shown when the SD
# card has neither /homescreen/bg.png (day) nor /homescreen/bg_night.png (night).
# 8-bit RGB or RGBA PNGs; icons ~64x64, bg 160x144.
set(LAUNCHER_ASSETS_H ${CMAKE_BINARY_DIR}/launcher_assets.h)
file(GLOB LAUNCHER_PNGS CONFIGURE_DEPENDS ${CMAKE_CURRENT_LIST_DIR}/images/*.png)
# Generate once at configure time so the header always exists for the first build.
execute_process(COMMAND ${CMAKE_COMMAND}
    -DOUT=${LAUNCHER_ASSETS_H}
    -DIMG_DIR=${CMAKE_CURRENT_LIST_DIR}/images
    -P ${CMAKE_CURRENT_LIST_DIR}/tools/embed_pngs.cmake)
# Regenerate at build time whenever a PNG (or the generator) changes.
add_custom_command(OUTPUT ${LAUNCHER_ASSETS_H}
    COMMAND ${CMAKE_COMMAND}
        -DOUT=${LAUNCHER_ASSETS_H}
        -DIMG_DIR=${CMAKE_CURRENT_LIST_DIR}/images
        -P ${CMAKE_CURRENT_LIST_DIR}/tools/embed_pngs.cmake
    DEPENDS ${LAUNCHER_PNGS} ${CMAKE_CURRENT_LIST_DIR}/tools/embed_pngs.cmake
    COMMENT "Embedding launcher PNGs from images/")
add_custom_target(launcher_assets DEPENDS ${LAUNCHER_ASSETS_H})
add_dependencies(RP2350_GBC launcher_assets)

# Mirror USE_I2S_32BIT from settings.h as a compile definition so i2s.h/c can
# see it without including settings.h (which is not header-guarded and has
# function definitions). Keep these in sync if changing the default.
target_compile_definitions(RP2350_GBC PRIVATE USE_I2S_32BIT=1)

# I2S clock divider mode. 1 = integer-locked (jitter-free MCLK, pitch error +0.39% @44.1k /
# +1.73% @48k with the per-track 300MHz switch). 0 = fractional-divider experiment: ~exact
# pitch (±0.005%) at both rates at a fixed 340MHz, no clock switch, but the sigma-delta
# divider puts ~3ns of jitter on MCLK — listen for a raised noise floor before adopting.
# See the table + notes above I2S_INTEGER_LOCKED_CLOCKS in ext/i2s/i2s.c.
target_compile_definitions(RP2350_GBC PRIVATE I2S_INTEGER_LOCKED_CLOCKS=0)

# 1 = report every allocation that FAILS or that silently spills from SRAM into
# PSRAM (>=16KB), from inside the malloc wrappers in ext/sparkfun_pico. Both are
# invisible otherwise: the allocator is SRAM-first and spills on its own, so the
# caller gets a valid pointer and never learns its buffer went to the slow pool.
# This is what catches the music PCM double-buffer landing half in PSRAM, or the
# screenshot palette/staging buffers failing on a fragmented heap. Costs nothing
# on the success path (the pool walk runs only when a line is printed).
target_compile_definitions(RP2350_GBC PRIVATE SFE_ALLOC_TRACE=1)


# Add the standard library to the build
target_link_libraries(RP2350_GBC
        FatFs_SPI
        lvgl
        flasher
        pico_hdmi
        pico_stdlib pico_stdio pico_bootrom pico_multicore pico_stdio  pico_multicore
        # get_rand_32() (RP2350 TRNG) for the Wi-Fi transfer password.
        pico_rand
        hardware_clocks hardware_pio hardware_vreg hardware_pio hardware_pwm
        hardware_sync hardware_pll hardware_spi hardware_irq hardware_dma hardware_flash hardware_i2c pico_aon_timer hardware_powman
        hardware_sleep hardware_adc
        pico_binary_info
        pico_scanvideo_dpi
        # USB mass storage for the File Transfer app's USB mode (usb_msc.h).
        # Linking this defines LIB_TINYUSB_DEVICE, which flips every
        # PICO_STDIO_USB_* default below to "the app drives TinyUSB itself" --
        # hence the explicit re-enables.
        tinyusb_device
        sparkfun_pico)

target_compile_options(RP2350_GBC PRIVATE
    $<$<CONFIG:Release>:-O3>
    # walnut_cgb.h's dual-fetch / 16-/32-bit DMA fast paths do wide loads/stores
    # by casting uint8_t* buffers to uint16_t*/uint32_t*, which violates strict
    # aliasing. Disable TBAA so these are safe at -O3 + LTO (the RP2350/Cortex-M33
    # handles the unaligned accesses natively). See inc/walnut_cgb.h.
    -fno-strict-aliasing
)

# -g1 = line tables only. addr2line on crash PCs and the .dis source interleave
# still work; what goes is gdb seeing locals/types. Worth ~4 s of main.c's ~18 s
# unity compile (var-tracking + DWARF output). Turn OFF (-DDEBUG_LINE_TABLES_ONLY=OFF)
# for a gdb session. Comes after CMAKE_C_FLAGS_RELEASE's -g, so it wins.
option(DEBUG_LINE_TABLES_ONLY "Release: emit line-table-only debug info (-g1) for faster builds" ON)
if(DEBUG_LINE_TABLES_ONLY)
    target_compile_options(RP2350_GBC PRIVATE $<$<CONFIG:Release>:-g1>)
endif()

option(ENABLE_APP_LTO "Enable app-only link-time optimization in Release builds" ON)
if(ENABLE_APP_LTO)
    set_source_files_properties(${RP2350_GBC_APP_SOURCES} PROPERTIES
        COMPILE_OPTIONS "$<$<CONFIG:Release>:-flto>"
    )
    # -ffunction-sections -fdata-sections HERE too: LTO's final codegen (the
    # ltrans objects) takes its options from the link line, and without these it
    # emits one plain .rodata/.text per partition. Then linker_custom.ld's
    # .flash_assets patterns (.rodata.<exact array name>) match nothing, every
    # big asset lands after the code and moves whenever the code changes, and
    # `picotool load -u` rewrites ~3 MB on every flash. --gc-sections also gets
    # per-function granularity back.
    target_link_options(RP2350_GBC PRIVATE
        $<$<CONFIG:Release>:-flto -ffunction-sections -fdata-sections>
    )
endif()

# Linking tinyusb_device tells pico_stdio_usb that the application is using
# TinyUSB directly, which silently turns OFF everything USB stdio needs. We take
# over exactly one of those things -- the descriptors, so an MSC interface can be
# appended (usb_msc.h) -- and hand the rest straight back, so USB serial and
# picotool's BOOTSEL reset keep working exactly as they did before.
# PICO_STDIO_USB_USE_DEFAULT_DESCRIPTORS is deliberately left at its new default
# of 0: that is what stops stdio_usb_descriptors.c colliding with ours.
target_compile_definitions(RP2350_GBC PRIVATE
        PICO_STDIO_USB_ENABLE_TINYUSB_INIT=1
        PICO_STDIO_USB_ENABLE_IRQ_BACKGROUND_TASK=1
        PICO_STDIO_USB_ENABLE_RESET_VIA_BAUD_RATE=1
        PICO_STDIO_USB_ENABLE_RESET_VIA_VENDOR_INTERFACE=1
)

target_compile_definitions(RP2350_GBC PRIVATE
        PARAM_ASSERTIONS_DISABLE_ALL=1
        PICO_ENTER_USB_BOOT_ON_EXIT=1
        PICO_STDIO_ENABLE_CRLF_SUPPORT=0
        PICO_STDIO_DEFAULT_CRLF=0
        PICO_PRINTF_SUPPORT_FLOAT=1
        PICO_PRINTF_SUPPORT_EXPONENTIAL=0
        PICO_PRINTF_SUPPORT_LONG_LONG=1
        PICO_PRINTF_SUPPORT_PTRDIFF_T=0
        DR_FLAC_NO_PICTURE_METADATA_MALLOC=1

        PICO_STACK_SIZE=0x2000
        PICO_CORE1_STACK_SIZE=0x2000
        PICO_USE_STACK_GUARDS=1
        # SCAN VIDEO
        PICO_SCANVIDEO_ENABLE_DEN_PIN=1

        PICO_SCANVIDEO_ENABLE_CLOCK_PIN=1
        PICO_SCANVIDEO_COLOR_PIN_COUNT=16
        PICO_SCANVIDEO_COLOR_PIN_BASE=25

        PICO_SCANVIDEO_DPI_PIXEL_RCOUNT=5
        PICO_SCANVIDEO_DPI_PIXEL_GCOUNT=6
        PICO_SCANVIDEO_DPI_PIXEL_BCOUNT=5

        PICO_SCANVIDEO_DPI_PIXEL_RSHIFT=0u
        PICO_SCANVIDEO_DPI_PIXEL_GSHIFT=5u
        PICO_SCANVIDEO_DPI_PIXEL_BSHIFT=11u

        PICO_SCANVIDEO_PIXEL_RSHIFT=0u
        PICO_SCANVIDEO_PIXEL_GSHIFT=5u
        PICO_SCANVIDEO_PIXEL_BSHIFT=11u

        PICO_SCANVIDEO_SYNC_PIN_BASE=41
)

function(pico_add_verbose_dis_output TARGET)
    add_custom_command(TARGET ${TARGET} POST_BUILD
        COMMAND ${CMAKE_OBJDUMP} -h $<TARGET_FILE:${TARGET}> >$<IF:$<BOOL:$<TARGET_PROPERTY:${TARGET},OUTPUT_NAME>>,$<TARGET_PROPERTY:${TARGET},OUTPUT_NAME>,$<TARGET_PROPERTY:${TARGET},NAME>>.dis
        COMMAND ${CMAKE_OBJDUMP} -drwCSl $<TARGET_FILE:${TARGET}> >>$<IF:$<BOOL:$<TARGET_PROPERTY:${TARGET},OUTPUT_NAME>>,$<TARGET_PROPERTY:${TARGET},OUTPUT_NAME>,$<TARGET_PROPERTY:${TARGET},NAME>>.dis
        )
endfunction()
    
pico_add_extra_outputs(RP2350_GBC)

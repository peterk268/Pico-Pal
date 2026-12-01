# Embeds launcher PNGs from images/ into a generated C header.
# Invoked by CMake: cmake -DOUT=<header> -DIMG_DIR=<dir> -P tools/embed_pngs.cmake
#
# For each known asset that exists, emits:
#   static const unsigned char <sym>[]   = { 0x.., ... };
#   static const unsigned      <sym>_len = N;
#   #define HAVE_<sym> 1
# Missing files are simply skipped (no HAVE_ macro), and the firmware falls
# back to a colored square for that app.

cmake_minimum_required(VERSION 3.13)

file(WRITE "${OUT}" "// Auto-generated from images/*.png by tools/embed_pngs.cmake. Do not edit.\n")
file(APPEND "${OUT}" "#pragma once\n\n")

function(embed sym path)
    if(EXISTS "${path}")
        file(READ "${path}" hex HEX)
        string(LENGTH "${hex}" hexlen)
        math(EXPR n "${hexlen} / 2")
        string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," bytes "${hex}")
        file(APPEND "${OUT}" "static const unsigned char ${sym}[] = {${bytes}};\n")
        file(APPEND "${OUT}" "static const unsigned ${sym}_len = ${n}u;\n")
        file(APPEND "${OUT}" "#define HAVE_${sym} 1\n\n")
        message(STATUS "embed_pngs: ${path} -> ${sym} (${n} bytes)")
    endif()
endfunction()

# The app icons are embedded. A user-supplied /homescreen/bg.png on the SD card
# still takes priority and stays editable; wallpaper.png is only the built-in
# default used when no SD background is present.
embed(launcher_icon_games_png    "${IMG_DIR}/games.png")
embed(launcher_icon_music_png    "${IMG_DIR}/music.png")
embed(launcher_icon_alarm_png    "${IMG_DIR}/alarm.png")
embed(launcher_icon_gmeter_png   "${IMG_DIR}/gmeter.png")
embed(launcher_icon_photos_png   "${IMG_DIR}/photos.png")
embed(launcher_icon_notes_png    "${IMG_DIR}/notes.png")
embed(launcher_icon_steps_png    "${IMG_DIR}/steps.png")
embed(launcher_icon_transfer_png "${IMG_DIR}/transfer.png")
embed(launcher_icon_settings_png "${IMG_DIR}/settings.png")
embed(launcher_icon_cart_png     "${IMG_DIR}/cart.png")
embed(launcher_bg_default_png    "${IMG_DIR}/wallpaper.png")

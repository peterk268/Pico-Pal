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

# Only the app icons are embedded. The launcher background stays on the SD
# card (/homescreen/bg.png) so it remains user-editable.
embed(launcher_icon_games_png  "${IMG_DIR}/games.png")
embed(launcher_icon_music_png  "${IMG_DIR}/music.png")
embed(launcher_icon_alarm_png  "${IMG_DIR}/alarm.png")
embed(launcher_icon_gmeter_png "${IMG_DIR}/gmeter.png")

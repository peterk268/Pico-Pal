#!/bin/bash
# Build the PP_TRACE-patched mGBA 0.10.5 (Qt app + libmgba) and the headless
# runner, for the Emerald recipe gate (docs/gba-emerald.md E1).
#
# Source and build live in GBA/ref/mgba (gitignored); outputs:
#   GBA/ref/mgba/build/qt/mGBA.app    play it with trace/play_traced.sh
#   tools/gba_recipe/out/pp_trace_run headless scripted runs
#
# Needs Homebrew (arm64): qt@5, libpng, libzip, sdl2, pkgconf. Lua is off
# (mGBA 0.10 can't find Homebrew's Lua 5.5, and the tracer doesn't need it).
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../../.." && pwd)"
SRC="$ROOT/GBA/ref/mgba"
OUT="$ROOT/tools/gba_recipe/out"
CMAKE="${CMAKE:-$HOME/.pico-sdk/cmake/v3.31.5/CMake.app/Contents/bin/cmake}"
NINJA="${NINJA:-$HOME/.pico-sdk/ninja/v1.12.1/ninja}"
export PATH="/opt/homebrew/bin:/usr/bin:/bin:/usr/sbin:/sbin"

if [ ! -d "$SRC" ]; then
  git clone --depth 1 --branch 0.10.5 https://github.com/mgba-emu/mgba.git "$SRC"
fi
cp "$HERE/pp_trace.h" "$SRC/src/arm/pp_trace.h"
if ! grep -q pp_trace.h "$SRC/src/arm/arm.c"; then
  git -C "$SRC" apply "$HERE/mgba-0.10.5-pptrace.patch"
fi

"$CMAKE" -S "$SRC" -B "$SRC/build" -G Ninja -DCMAKE_MAKE_PROGRAM="$NINJA" \
  -DCMAKE_BUILD_TYPE=Release \
  "-DCMAKE_PREFIX_PATH=/opt/homebrew/opt/qt@5;/opt/homebrew" \
  "-DCMAKE_IGNORE_PREFIX_PATH=/usr/local;/usr/local/anaconda3" \
  -DUSE_FFMPEG=OFF -DUSE_DISCORD_RPC=OFF -DUSE_LUA=OFF -DENABLE_SCRIPTING=OFF \
  -DBUILD_QT=ON -DBUILD_SDL=OFF -DUSE_EPOXY=OFF
"$NINJA" -C "$SRC/build"

mkdir -p "$OUT"
cc -O2 -Wall -o "$OUT/pp_trace_run" "$HERE/pp_trace_run.c" \
  -I"$SRC/include" -I"$SRC/build/include" -include "$SRC/build/include/mgba/flags.h" \
  -L"$SRC/build" -lmgba -Wl,-rpath,"$SRC/build"
echo "built: $SRC/build/qt/mGBA.app and $OUT/pp_trace_run"

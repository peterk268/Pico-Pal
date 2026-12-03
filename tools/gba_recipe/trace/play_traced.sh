#!/bin/bash
# Play Emerald in the PP_TRACE-patched mGBA. Every instruction the game runs is
# recorded; quitting mGBA normally (Cmd-Q / File > Quit) writes one trace file
# to tools/gba_recipe/out/traces/. Force-quitting loses that session's trace.
#
# usage: play_traced.sh [ROM]   (default: the Emerald .gba in the repo root)
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../../.." && pwd)"
ROM="${1:-$ROOT/Pokemon - Emerald Version.gba}"
APP="$ROOT/GBA/ref/mgba/build/qt/mGBA.app/Contents/MacOS/mGBA"
mkdir -p "$ROOT/tools/gba_recipe/out/traces"
if [ ! -x "$APP" ]; then
  echo "patched mGBA not built: run tools/gba_recipe/trace/build_tracer.sh" >&2
  exit 1
fi
PP_TRACE_OUT="$ROOT/tools/gba_recipe/out/traces" exec "$APP" "$ROM"

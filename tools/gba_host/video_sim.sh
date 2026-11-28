#!/bin/bash
# The GBA picture's two-core logic (gba_video.h) on the host: run after ANY
# change to gba_video.h (or how gba_core.h / cores/gba feed it), before the
# device. Needs the ROM in the repo root; the bars' check also the .sav.
#  1. video_sim's timing scenarios (light / heavy overworld, mid-frame writes,
#     Pokedex <-> overworld, a stall, the intro): no hang, no red or stale lines
#  2. the bars on host shots of the intro and the Pokedex: how often each bar
#     changes its look (printed; a bar that flaps shows up as a long count)
set -uo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../.." && pwd)"
ROM="$ROOT/Pokemon - Emerald Version.gba"
SAV="$ROOT/Pokemon - Emerald Version.sav"
cc -O2 -std=gnu11 -DGBA_HOST -Wno-unknown-attributes -Wno-unused-function -o "$HERE/video_sim" "$HERE/video_sim.c" -lm || { echo "BUILD FAILED"; exit 1; }
"$HERE/video_sim"; rc=$?
[ $rc -eq 0 ] && echo "PASS video_sim: timing scenarios" || echo "FAIL video_sim: timing scenarios (exit $rc)"
if [ -f "$ROM" ] && [ -f "$SAV" ] && [ -x "$HERE/gba_host" ]; then
	TMP="$(mktemp -d)"
	mkdir -p "$TMP/intro" "$TMP/dex"
	cp "$SAV" "$TMP/em.sav"
	printf '%s\n' 'hold - 2700' > "$TMP/intro.script"
	grep -v '^shot' "$HERE/continue.script" > "$TMP/dex.script"
	printf '%s\n' 'hold - 60' 'tap START 1 40' 'tap A 1 240' 'hold - 600' 'tap DOWN 8 20' 'hold - 200' >> "$TMP/dex.script"
	(cd "$ROOT" && GBA_HOST_SHOT_EVERY=2:"$TMP/intro/f" "$HERE/gba_host" "$ROM" "$TMP/intro.script" --tall > /dev/null 2>&1)
	(cd "$ROOT" && GBA_HOST_SHOT_EVERY=1:"$TMP/dex/f" "$HERE/gba_host" "$ROM" "$TMP/dex.script" --sav "$TMP/em.sav" --tall > /dev/null 2>&1)
	"$HERE/video_sim" --ambient "$TMP/intro/f" "$TMP/dex/f"
	rm -rf "$TMP"
else
	echo "(the bars' check skipped: needs the ROM, the .sav and tools/gba_host/gba_host)"
fi
exit $rc

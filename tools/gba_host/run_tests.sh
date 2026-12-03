#!/bin/bash
# Test gate for cores/gba (runtime + recompiler). Run after ANY change to
# cores/gba or tools/gba_host. Needs the ROM in the repo root and Homebrew's
# unicorn (the recipe is committed: cores/gba/emerald_usa.recipe).
#
#  1. bit-exactness: the recompiled Thumb-2 (Unicorn Cortex-M33; --rec with
#     hooked helpers, --pp: the device's .pp image with its assembly helpers +
#     the C runtime) and
#     the interpreter in checkpoint mode must print identical state hashes on
#     the boot script (every frame), the 17.6k-frame new-game script (every 60)
#     and the battle script (every 30)
#     ...and every frame's picture must match tools/gba_host/ppu_frames.sha1
#     (the PPU's recorded output; the state hashes don't cover frame_buf)
#  2. reference: the plain interpreter must stay pixel-identical to mGBA at the
#     frames that matched when E2 started (needs tools/gba_recipe/out/ng_*.ppm
#     from tools/gba_recipe/run_gate.sh; skipped if missing)
#  3. the picture's scale (tools/gba_host/scale/run.sh)
#  (and, with a real save in the repo root: an in-game SAVE through the flash
#  program loop stub, compared with the real loop: gba.h fprog_pc)
set -uo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../.." && pwd)"
ROM="$ROOT/Pokemon - Emerald Version.gba"
RECIPE="$ROOT/cores/gba/emerald_usa.recipe"   # (committed; tools/gba_recipe/run_gate.sh regenerates it)
BIN="$HERE/gba_host"
TMP="$(mktemp -d)"
fail=0

sh "$HERE/build.sh" > /dev/null || { echo "BUILD FAILED"; exit 1; }
cd "$ROOT"   # scripts write screenshots relative to the repo root
mkdir -p "$HERE/out"

# the device image (.pp): built twice it must be byte-identical, then the "pp"
# runs below execute that saved image with no recipe and no translator
PP="$HERE/out/emerald.pp"
"$BIN" "$ROM" "$HERE/boot.script" --rt "$RECIPE" --pp-out "$PP" > /dev/null 2>&1
"$BIN" "$ROM" "$HERE/boot.script" --rt "$RECIPE" --pp-out "$TMP/again.pp" > /dev/null 2>&1
if [ -s "$PP" ] && cmp -s "$PP" "$TMP/again.pp"; then
	echo "PASS image: $(($(wc -c < "$PP") / 1024)) KB .pp, deterministic"
else
	echo "FAIL image: .pp missing or not deterministic"; fail=1
fi
# the on-device translator's way (gba_pp_translate: the ROM's code prefix
# only, the code streamed through its window, the ROM layout fed in pieces,
# the header last): the same bytes as the image above
if "$BIN" "$ROM" - --pp-stream "$RECIPE" "$TMP/stream.pp" > /dev/null 2>&1 && cmp -s "$PP" "$TMP/stream.pp"; then
	echo "PASS stream: the on-device translator's image is byte-identical"
else
	echo "FAIL stream: the on-device translator's image differs (gba_host --pp-stream)"; fail=1
fi

check() { # name script hash_every [extra args]
	local extra=("${@:4}")   # bash 3.2 + set -u: expand an empty array with ${a[@]+...}
	"$BIN" "$ROM" "$2" --ckpt "$RECIPE" --hash "$3" --fbhash "$TMP/$1.fb" ${extra[@]+"${extra[@]}"} 2> /dev/null | grep '^frame .* hash' > "$TMP/$1.ref"
	# the picture: the state hashes above never see frame_buf, so every
	# frame's hash is checked against the PPU's recorded output (a PPU change
	# that is MEANT to change pixels updates ppu_frames.sha1 deliberately)
	local want got
	want=$(awk -v n="$1" '$1 == n { print $2 }' "$HERE/ppu_frames.sha1")
	got=$(shasum < "$TMP/$1.fb" | cut -c1-40)
	if [ -n "$want" ] && [ "$want" = "$got" ]; then
		echo "PASS $1 (ppu): $(wc -l < "$TMP/$1.fb" | tr -d ' ') frames pixel-identical to the recorded PPU output"
	else
		echo "FAIL $1 (ppu): frame hashes $got, expected ${want:-<none>} (ppu_frames.sha1)"; fail=1
	fi
	local n mode
	n=$(wc -l < "$TMP/$1.ref" | tr -d ' ')
	# rec / pp: the recompiled code (hooked helpers / the device image). The
	# -defer modes draw through the deferred PPU (core1 on the device) with the
	# laziest worker: lines drawn only when core0 must wait, or at frame end.
	# skip-defer: every second frame not drawn (frame skip), the worker still on
	# the frame before it.
	for mode in rec pp ckpt-defer pp-defer skip-defer; do
		local args=()
		case $mode in
		rec) args=(--rec "$RECIPE") ;;
		pp) args=(--pp "$PP") ;;
		ckpt-defer) args=(--ckpt "$RECIPE" --ppu-defer --fbhash "$TMP/$1.dfb") ;;
		pp-defer) args=(--pp "$PP" --ppu-defer) ;;
		skip-defer) args=(--ckpt "$RECIPE" --ppu-defer --ppu-skip --fbhash "$TMP/$1.sfb") ;;
		esac
		"$BIN" "$ROM" "$2" "${args[@]}" --hash "$3" ${extra[@]+"${extra[@]}"} 2> /dev/null | grep '^frame .* hash' > "$TMP/$1.$mode"
		if [ "$n" -gt 0 ] && cmp -s "$TMP/$1.ref" "$TMP/$1.$mode"; then
			echo "PASS $1 ($mode): $n state hashes identical to the interpreter"
		else
			echo "FAIL $1 ($mode): first difference:"
			diff "$TMP/$1.ref" "$TMP/$1.$mode" | head -4
			fail=1
		fi
	done
	if [ -s "$TMP/$1.dfb" ] && cmp -s "$TMP/$1.fb" "$TMP/$1.dfb"; then
		echo "PASS $1 (ppu-defer): $(wc -l < "$TMP/$1.dfb" | tr -d ' ') frames pixel-identical with the lines drawn later"
	else
		echo "FAIL $1 (ppu-defer): the deferred PPU's pictures differ"; fail=1
	fi
	# frame skip: every frame it drew is the same picture as drawing them all
	local drawn odd
	drawn=$(wc -l < "$TMP/$1.sfb" | tr -d ' ')
	odd=$(sort "$TMP/$1.sfb" | comm -23 - <(sort "$TMP/$1.fb") | wc -l | tr -d ' ')
	if [ "$drawn" -gt 0 ] && [ "$odd" -eq 0 ] && [ $((drawn * 2)) -ge "$(wc -l < "$TMP/$1.fb" | tr -d ' ')" ]; then
		echo "PASS $1 (ppu-skip): $drawn drawn frames of $(wc -l < "$TMP/$1.fb" | tr -d ' ') pixel-identical to drawing every frame"
	else
		echo "FAIL $1 (ppu-skip): $odd of $drawn drawn frames differ"; fail=1
	fi
}
# irqcheck name script [extra args]: the device image with the IRQ path and
# the idle lap in C against the checkpoint interpreter with neither (the
# reference), every frame's state hash and picture
irqcheck() {
	local runs
	GBA_HOST_NO_IRQ=1 GBA_HOST_NO_IDLELAP=1 "$BIN" "$ROM" "$2" --ckpt "$RECIPE" --hash 1 --fbhash "$TMP/irq_$1.rfb" "${@:3}" \
		2> /dev/null > "$TMP/irq_$1.ref"
	"$BIN" "$ROM" "$2" --pp "$PP" --ppu-defer --hash 1 --fbhash "$TMP/irq_$1.ofb" "${@:3}" 2> /dev/null > "$TMP/irq_$1.on"
	runs=$(sed -n 's/^IRQs through the C path: \([0-9]*\), idle laps in C: \([0-9]*\)/\1 IRQs, \2 idle laps/p' "$TMP/irq_$1.on")
	if [ "$(grep -c ' hash ' "$TMP/irq_$1.ref")" -gt 0 ] && cmp -s <(grep ' hash ' "$TMP/irq_$1.ref") <(grep ' hash ' "$TMP/irq_$1.on") &&
	   cmp -s "$TMP/irq_$1.rfb" "$TMP/irq_$1.ofb" && [ "${runs%% *}" -gt 1000 ]; then
		echo "PASS irq ($1): $(grep -c ' hash ' "$TMP/irq_$1.on") frames, state hashes and pictures identical to the real code ($runs in C)"
	else
		echo "FAIL irq ($1): ${runs:-no counts}; first difference:"
		diff <(grep ' hash ' "$TMP/irq_$1.ref") <(grep ' hash ' "$TMP/irq_$1.on") | head -4
		fail=1
	fi
}
check boot "$HERE/boot.script" 1
check newgame "$HERE/newgame.script" 60
SAV="$ROOT/Pokemon - Emerald Version.sav"
if [ -f "$SAV" ] && [ "$(od -An -tx1 -N1 -j 4084 "$SAV" | tr -d ' ')" != "ff" ]; then
	check battle "$HERE/battle.script" 30 --sav "$SAV"   # continue a save, grass, wild battle
	# CONTINUE, hashed every 10 frames: AgbRFU's Timer 3 busy loop (boot and
	# CONTINUE) runs on the native code's fast timer read (gba_timer_peek); a
	# version that slipped 5 cycles at frame 10 healed by 20, so 30 can't see it
	check continue "$HERE/continue.script" 10 --sav "$SAV"
	# an in-game SAVE (14 flash sectors), through the flash program loop stub
	check save "$HERE/save.script" 30 --sav "$SAV"
	# The stub (gba.h fprog_pc) isn't exact like twait: against the real loop
	# (GBA_HOST_NO_FPROG=1) it must leave the same save chip and every frame's
	# picture the same, and must have done nearly all the bytes (what differs:
	# dead stack bytes below SP, and events landing up to an iteration late)
	for v in stub real; do
		sed "s#tools/gba_host/out/save_chip.bin#$TMP/chip_$v.bin#" "$HERE/save.script" > "$TMP/save_$v.script"
		if [ $v = real ]; then
			GBA_HOST_NO_FPROG=1 "$BIN" "$ROM" "$TMP/save_$v.script" --pp "$PP" --sav "$SAV" --fbhash "$TMP/fpfb_$v" 2> /dev/null > "$TMP/fp_$v.txt"
		else
			"$BIN" "$ROM" "$TMP/save_$v.script" --pp "$PP" --sav "$SAV" --fbhash "$TMP/fpfb_$v" 2> /dev/null > "$TMP/fp_$v.txt"
		fi
	done
	bytes=$(sed -n 's/^flash bytes programmed by the stub (fprog): //p' "$TMP/fp_stub.txt")
	head -c 131072 "$SAV" > "$TMP/chip_before.bin"
	if [ -s "$TMP/chip_stub.bin" ] && cmp -s "$TMP/chip_stub.bin" "$TMP/chip_real.bin" &&
	   ! cmp -s "$TMP/chip_real.bin" "$TMP/chip_before.bin" && [ -s "$TMP/fpfb_stub" ] &&
	   cmp -s "$TMP/fpfb_stub" "$TMP/fpfb_real" && [ "${bytes:-0}" -gt 50000 ]; then
		echo "PASS fprog: an in-game save, $bytes bytes by the stub: the same save chip and $(wc -l < "$TMP/fpfb_stub" | tr -d ' ') frames pixel-identical to the real loop"
	else
		echo "FAIL fprog: stub bytes ${bytes:-?}; save chip same as the real loop's: $(cmp -s "$TMP/chip_stub.bin" "$TMP/chip_real.bin" && echo yes || echo NO); pictures same: $(cmp -s "$TMP/fpfb_stub" "$TMP/fpfb_real" && echo yes || echo NO)"
		fail=1
	fi
	# the flash read loop (gba_cpu.c fread): exact, so the device image's run of
	# CONTINUE (boot + CONTINUE both read the whole chip) hashes the same with and
	# without it -- and it must actually have run
	for v in stub real; do
		if [ $v = real ]; then
			GBA_HOST_NO_FREAD=1 "$BIN" "$ROM" "$HERE/continue.script" --pp "$PP" --sav "$SAV" --hash 10 --fbhash "$TMP/frfb_$v" 2> /dev/null > "$TMP/fr_$v.txt"
		else
			"$BIN" "$ROM" "$HERE/continue.script" --pp "$PP" --sav "$SAV" --hash 10 --fbhash "$TMP/frfb_$v" 2> /dev/null > "$TMP/fr_$v.txt"
		fi
	done
	bytes=$(sed -n 's/^flash bytes read by the stub (fread): //p' "$TMP/fr_stub.txt")
	if [ "${bytes:-0}" -gt 200000 ] && cmp -s <(grep ' hash ' "$TMP/fr_stub.txt") <(grep ' hash ' "$TMP/fr_real.txt") &&
	   cmp -s "$TMP/frfb_stub" "$TMP/frfb_real"; then
		echo "PASS fread: boot + CONTINUE, $bytes save-chip bytes read by the stub: $(grep -c ' hash ' "$TMP/fr_stub.txt") state hashes and $(wc -l < "$TMP/frfb_stub" | tr -d ' ') frames identical to the real loop"
	else
		echo "FAIL fread: stub bytes ${bytes:-?}; hashes same: $(cmp -s <(grep ' hash ' "$TMP/fr_stub.txt") <(grep ' hash ' "$TMP/fr_real.txt") && echo yes || echo NO)"
		fail=1
	fi
	# the IRQ path in C (gba.h irq_pc) and the idle loop's lap after a wake
	# (gba_cpu.c): exact, so the device image hashes every frame and draws the
	# same with them as with the real code -- and they must have run. battle
	# has the wild Slice transition (an HBlank IRQ on every line).
	for s in battle continue; do
		irqcheck "$s" "$HERE/$s.script" --sav "$SAV"
	done
else
	echo "SKIP battle, continue, save (need a real save in the repo root: 'Pokemon - Emerald Version.sav')"
fi
# ...and the user's trainer battle (state1.sta from the device, in the repo
# root): the Swirl transition the IRQ path was written for
if [ -f "$ROOT/state1.sta" ] && sh "$HERE/state_conv/run.sh" "$ROOT/state1.sta" "$TMP/trainer.state" > /dev/null 2>&1; then
	sed "s#tools/gba_host/out/trainer.state#$TMP/trainer.state#" "$HERE/trainer.script" > "$TMP/trainer.script"
	irqcheck trainer "$TMP/trainer.script" --mp2k
else
	echo "SKIP irq (trainer): needs state1.sta (a device save state at the swimmer) in the repo root"
fi

# save states: save, play, load, replay must be bit-identical (picture, RAM, sound)
for mode in "" "--rec $RECIPE" "--pp $PP" "--pp $PP --ppu-defer"; do
	out=$("$BIN" "$ROM" "$HERE/state.script" $mode 2> /dev/null | grep '^statetest')
	label=${mode%% *}; label=${label#--}; label=${label:-interpreter}
	case "$mode" in *--ppu-defer*) label="$label+ppu-defer" ;; esac
	if [ -n "$out" ] && ! echo "$out" | grep -q FAIL; then
		echo "PASS states ($label): $(echo "$out" | grep -c PASS) round trips bit-identical"
	else
		echo "FAIL states ($label):"; echo "$out"; fail=1
	fi
done

# sound: no clicks at frame boundaries (wav_clicks.py: ~1.0 clean, the run-10
# crackle read ~10), no clipping, and the same shape as mGBA's audio over the intro
"$BIN" "$ROM" "$HERE/title.script" --wav "$TMP/ours.wav" 2> /dev/null | grep '^audio' > "$TMP/audio.txt"
clicks=$(python3 -I "$HERE/wav_clicks.py" "$TMP/ours.wav")
if awk "BEGIN{exit !(${clicks:-99} <= 1.5)}"; then
	echo "PASS clicks: steps across frame boundaries ${clicks}x the rest"
else
	echo "FAIL clicks: steps across frame boundaries ${clicks:-?}x the rest (a 60 Hz crackle: are the APU's frames off the real ones?)"; fail=1
fi
if [ -x "$ROOT/tools/gba_recipe/out/pp_trace_run" ]; then
	PP_WAV="$TMP/ref.wav" "$ROOT/tools/gba_recipe/out/pp_trace_run" "$ROM" "$HERE/title.script" > /dev/null 2>&1
	c=$(python3 -I "$HERE/compare_wav.py" "$TMP/ours.wav" "$TMP/ref.wav" | head -1 | awk '{print $3}')
	clip=$(sed -n 's/.* \([0-9]*\) clipped.*/\1/p' "$TMP/audio.txt")
	if [ "${clip:-1}" = "0" ] && awk "BEGIN{exit !($c >= 0.95)}"; then
		echo "PASS sound: 0 clipped, envelope correlation with mGBA $c"
	else
		echo "FAIL sound: clipped=$clip correlation=$c"; fail=1
	fi
else
	echo "SKIP sound comparison (build tools/gba_recipe/trace first)"
fi

# the MP2K HLE mixer (cores/gba/gba_mp2k.h, the device's music): its plan of
# each frame, run through the game's own integer mixer arithmetic, must
# reproduce the bytes the game mixed (the intro + Birch, and a battle)
for s in title battle; do
	out=$(GBA_HOST_MP2K_CHECK=1 "$BIN" "$ROM" "$HERE/$s.script" 2> /dev/null | grep '^mp2k check')
	pct=$(echo "$out" | sed -n 's/.* \([0-9.]*\)% of bytes exact.*/\1/p')
	if awk "BEGIN{exit !(${pct:-0} >= 99.5)}"; then
		echo "PASS mp2k ($s): ${pct}% of the game's mixed bytes reproduced"
	else
		echo "FAIL mp2k ($s): ${out:-no check output}"; fail=1
	fi
done

# the music mixer stub (cores/gba/gba_mix.c, gba.h mix_pc): at every entry the
# model runs on a copy, the real SoundMainRAM runs, and the channels it leaves
# and the cycles it costs must be the model's, exactly. Fuzzed: the channels
# scrambled before each run, so the reversed, compressed and looped paths the
# scripts never reach run too.
for s in title battle fuzz; do
	if [ $s = fuzz ]; then
		out=$(GBA_HOST_MIX_CHECK=1 GBA_HOST_MIX_FUZZ=1 "$BIN" "$ROM" "$HERE/newgame.script" 2> /dev/null | grep '^mix check')
	else
		out=$(GBA_HOST_MIX_CHECK=1 "$BIN" "$ROM" "$HERE/$s.script" 2> /dev/null | grep '^mix check')
	fi
	runs=$(echo "$out" | sed -n 's/^mix check: \([0-9]*\) runs.*/\1/p')
	chx=$(echo "$out" | sed -n 's/.*channels exact in \([0-9]*\),.*/\1/p')
	cyx=$(echo "$out" | sed -n 's/.*cycles exact in \([0-9]*\) .*/\1/p')
	if [ "${runs:-0}" -gt 1000 ] && [ "$runs" = "$chx" ] && [ "$runs" = "$cyx" ]; then
		echo "PASS mix ($s): $runs mixer runs, channels and cycles exactly the real mixer's ($(echo "$out" | sed -n 's/.*), \(.*\)/\1/p'))"
	else
		echo "FAIL mix ($s): ${out:-no check output}"; fail=1
	fi
done
# ...and with the stub on (as on the device: the game's mixer never runs), the
# device image plays the same game: every frame's picture as recorded
mixon() { # name script [extra args]
	local want got
	GBA_HOST_MIX=1 "$BIN" "$ROM" "$2" --pp "$PP" --fbhash "$TMP/mixon_$1.fb" "${@:3}" > "$TMP/mixon_$1.txt" 2> /dev/null
	want=$(awk -v n="$1" '$1 == n { print $2 }' "$HERE/ppu_frames.sha1")
	got=$(shasum < "$TMP/mixon_$1.fb" | cut -c1-40)
	runs=$(sed -n 's/^mixer stub: \([0-9]*\) runs.*/\1/p' "$TMP/mixon_$1.txt")
	if [ -n "$want" ] && [ "$want" = "$got" ] && [ "${runs:-0}" -gt 0 ]; then
		echo "PASS mix-on $1: $(wc -l < "$TMP/mixon_$1.fb" | tr -d ' ') frames pixel-identical with the game's mixer stubbed ($runs runs)"
	else
		echo "FAIL mix-on $1: pictures $got, expected ${want:-<none>}; stub runs ${runs:-0}"; fail=1
	fi
}
mixon boot "$HERE/boot.script"
SAV="$ROOT/Pokemon - Emerald Version.sav"
if [ -f "$SAV" ] && [ "$(od -An -tx1 -N1 -j 4084 "$SAV" | tr -d ' ')" != "ff" ]; then
	mixon battle "$HERE/battle.script" --sav "$SAV"
	mixon continue "$HERE/continue.script" --sav "$SAV"
	sed "s#tools/gba_host/out/save_chip.bin#$TMP/chip_mixon.bin#" "$HERE/save.script" > "$TMP/save_mixon.script"
	mixon save "$TMP/save_mixon.script" --sav "$SAV"
	if [ -s "$TMP/chip_mixon.bin" ] && [ -s "$TMP/chip_real.bin" ] && cmp -s "$TMP/chip_mixon.bin" "$TMP/chip_real.bin"; then
		echo "PASS mix-on save chip: an in-game SAVE writes the same bytes with the game's mixer stubbed"
	else
		echo "FAIL mix-on save chip: differs from the real run's"; fail=1
	fi
fi

REF="$ROOT/tools/gba_recipe/out"
if [ -f "$REF/ng_12.ppm" ]; then
	"$BIN" "$ROM" "$HERE/newgame.script" > /dev/null 2>&1
	out=$(python3 -I "$HERE/compare_ppm.py" \
		"$HERE/out/ng_06_saved.ppm" "$REF/ng_06_saved.ppm" \
		"$HERE/out/ng_11.ppm" "$REF/ng_11.ppm" \
		"$HERE/out/ng_12.ppm" "$REF/ng_12.ppm")
	if echo "$out" | grep -q '^worst: 0.00%'; then
		echo "PASS mGBA: save screen + two overworld frames pixel-identical"
	else
		echo "FAIL mGBA:"; echo "$out"; fail=1
	fi
else
	echo "SKIP mGBA comparison (run tools/gba_recipe/run_gate.sh first)"
fi

# the picture's 4:3 scale (cores/gba/gba_scale.h; the device's scanout):
# references, shimmer, and the M33 build's picture against the host's
if "$HERE/scale/run.sh" > "$TMP/scale.txt" 2>&1; then
	echo "PASS scale: $(grep -c '^PASS' "$TMP/scale.txt") checks (tools/gba_host/scale/run.sh)"
else
	echo "FAIL scale:"; grep -v '^PASS\|^info' "$TMP/scale.txt"; fail=1
fi
rm -rf "$TMP"
[ $fail -eq 0 ] && echo "ALL PASS" || echo "FAILURES"
exit $fail

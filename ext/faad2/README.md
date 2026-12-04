# ext/faad2 — FAAD2 AAC-LC decoder

**What:** the AAC-LC part of **FAAD2** (Freeware Advanced Audio Decoder 2),
version 2.11.4, from <https://github.com/knik0/faad2>, commit `a335040`
(2026-10-23). It decodes the AAC tracks of `.m4a` files for Music, through
`inc/aac_shim.h` (driven by `inc/m4a.h`).

It replaced the Helix AAC decoder on 2026-12-04, after passing on hardware.
Helix's RealNetworks licence (RPSL) is GPL-incompatible, and it conflicted
with SMS Plus (`ext/smsplus`, GPL). The Helix figures below are from the
benchmark run before it was removed.

**Licence:** GPL version 2 *or any later version* (`COPYING`), which fits
this GPLv3 firmware with no exception. FAAD2's licence asks that the
"appropriate copyright message" read:

> Code from FAAD2 is copyright (c) Nero AG, www.nero.com

That is reproduced in NOTICE.md.

**Patents:** AAC-LC only. AAC-LC's patents expired in 2017. SBR and PS
(HE-AAC v1/v2) are still patented: they are switched off in `config.h`
(`DISABLE_SBR`), and their sources are not in this tree at all. An HE-AAC
file plays as its AAC-LC core, at half its sample rate (as it did with Helix).

## Taken

- `include/neaacdec.h`: the public API.
- From `libfaad/`, the 18 sources that hold code in an AAC-LC build:
  `bits`, `cfft`, `common`, `decoder`, `drc`, `error`, `filtbank`, `huffman`,
  `is`, `mdct`, `mp4`, `ms`, `output`, `pns`, `pulse`, `specrec`, `syntax`,
  `tns`.
- The headers those include, among them `codebook/` (the Huffman tables).
  `ic_predict.h` and `lt_predict.h` are needed only for declarations.
- `COPYING`, `AUTHORS`.

## Not taken

| Files | What | Why |
|---|---|---|
| `sbr_*.c/h`, `ps_*.c/h` | SBR and Parametric Stereo (HE-AAC v1/v2) | still patented |
| `ssr*.c/h`, `ic_predict.c`, `lt_predict.c` | SSR, MAIN and LTP profiles | not AAC-LC; `LC_ONLY_DECODER` compiles them out |
| `hcr.c`, `rvlc.c` | error-resilient tools | same |
| `drm_dec.c/h` | Digital Radio Mondiale | same |
| `frontend/`, `fuzz/`, build files | the command-line player, fuzzers, CMake/Bazel | not needed |

## Configuration (`config.h`)

`libfaad/common.h` includes `../config.h` when `HAVE_CONFIG_H` is defined.
CMakeLists.txt defines it for the FAAD2 sources only, and gives them
`include/` and `libfaad/` as include directories.

- `LC_ONLY_DECODER` and `DISABLE_SBR`: AAC-LC only.
- `FIXED_POINT` is **not** defined, so this is the floating-point build. The
  Cortex-M33 has a single-precision FPU, and the float build was both faster
  and more accurate than FAAD2's fixed-point one (Benchmark, below).

## Local changes

Each changed file starts with a line saying it was modified for Pico Pal.
Changed lines carry a `Pico Pal` comment.

1. **Stack → heap.** Stock FAAD2 needs ~46 KB of stack to decode a stereo
   frame: the element decoders hold an `element` struct and the spectral data
   (24.6 KB), `reconstruct_channel_pair` its coefficients (8 KB),
   `ifilter_bank` its IMDCT output (8 KB), and `faad_imdct` its FFT buffer
   (4 KB). Both core stacks are 8 KB. Those buffers now live in decoder-owned
   memory: `scratch_el`, `scratch_spec` and `scratch_coef` (three separate
   allocations made in `NeAACDecOpen` and freed in `NeAACDecClose`, so no single
   block is bigger than the 20 KB `element`), plus `fb_info.transf_buf` and
   `mdct_info.Z1` (sized N/4).
   (`structs.h`, `decoder.c`, `syntax.c`, `specrec.c`, `filtbank.c`, `mdct.c`.)
   Output is bit-exact with the unpatched decoder. Stack is now 808 bytes.
   One function still has a big frame: `NeAACDecInit` (7.6 KB), the ADTS/ADIF
   entry point. The shim never calls it (it uses `NeAACDecInit2`), so
   `--gc-sections` leaves it out of the firmware. Don't start calling it.
2. **Allocation failures fail cleanly.** Upstream writes through the pointer
   without checking for most allocations, which on the RP2350 would hard-fault.
   Every allocation an AAC-LC build makes is now checked:
   - decoder setup (`NeAACDecOpen`, `drc_init`, `filter_bank_init`,
     `faad_mdct_init`, `cffti`): open fails and `aac_create()` returns NULL;
   - the per-channel buffers allocated on the first frame (`specrec.c`): that
     frame fails with new error 35, "Out of memory", and the next one retries.

   Adds `faad_zalloc()` (`common.c/h`) and error 35 (`error.c/h`).
   (`cfft.c`, `mdct.c`, `filtbank.c`, `decoder.c`, `drc.c`, `specrec.c`.)

GCC 13 warns `writing 1 byte into a region of size 0` at `syntax.c`
(`ics->num_sec[g] = i`). That's a false positive: `g` is below
`num_window_groups`, which is at most 8, the size of `num_sec`.

The shim, `aac_shim_faad.c`, is ours. FAAD2 withholds the first frame after
it opens, and the shim returns that frame as silence. That keeps PCM frame N
at packet N / 1024, so track lengths, seeks and saved resume positions match
`inc/m4a.h`'s math, and match Helix's timeline exactly: positions saved
before the switch still resume in the same place.

**Updating FAAD2:** this directory, apart from `config.h`, `README.md` and
`aac_shim_faad.c`, is exactly what `tools/aac_host/vendor/vendor_faad2.py`
makes from an upstream clone. It copies the files above, then applies
`patch_faad_stack.py` and `patch_faad_alloc.py`:

    python3 -I tools/aac_host/vendor/vendor_faad2.py <faad2 clone> <new dir>

Each patch asserts on the exact text it replaces, so a release that moved that
code fails loudly instead of half-patching. Then run the test gate.

**Test gate:** `tools/aac_host/run_tests.sh`. Run it after any change here, in
`inc/aac_shim.h` or `inc/m4a.h`.

## Memory and speed (measured 2026-12-03, before Helix was removed)

These are instruction counts on QEMU's Cortex-M33 (mps2-an505), built with
the firmware's compiler and flags. They are not hardware cycles: QEMU does not
model the flash cache.

| | Helix | FAAD2 float (this) |
|---|---|---|
| M instructions per second of audio, 128 / 256 / 320 kbps | 12.6 / 14.9 / 16.0 | 15.2 / 16.9 / 17.6 |
| Flash (code + tables) | ~49 KB | ~102 KB |
| Firmware text, same build otherwise (2026-12-04) | 4,403,448 B | 4,449,600 B (+46 KB) |
| Heap while a track plays | 33 KB (with its 12.7 KB trig-table copy) | 73 KB |
| Largest single allocation | (not measured) | 20 KB (`element`) |
| Stack | < 0.6 KB | 808 B |
| SNR against Apple's own decode | 82.6 dB | 104 dB |

Speed: 17.6 M instructions a second is ~5% of one core at 340 MHz.

On hardware (2026-12-04, v5 board): resumed and played a 44.1 kHz stereo
`.m4a` cleanly. Longest decode was 25 ms against the 70 ms budget, and no AAC
allocation spilled to PSRAM.

Host test (`tools/aac_host/run_tests.sh`, 2026-12-04: AddressSanitizer +
UBSan, the real `inc/m4a.h` over a stdio FatFs stub). Files: stereo
44.1 kHz at 128 and 256 kbps, mono 48 kHz, stereo 22.05 kHz, and HE-AAC.
Results:

- Every seek exact against the whole-file decode.
- 103-104 dB SNR against Apple's own decode, at most 1 LSB off, after
  Apple's 2112-frame priming trim.
- Before Helix was removed: the same frame count as Helix on every file, and
  within 1 LSB of it.
- No sanitizer reports.
- Failing each of the decoder's 22 allocations in turn: no crash, no leak.

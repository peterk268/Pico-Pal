#!/usr/bin/env python3
"""core1 must never run from flash or read it during a GBA session.

    python3 tools/gba_host/core1_flash_check.py [build/RP2350_GBC.elf]

Run after a firmware build that touches gba_video.h, cores/gba, gpu.h's
scanout or scanvideo. It disassembles the ELF and walks everything core1 can
reach while it draws the GBA picture -- gba_video_core1 (its loop and the
PPU), gba_scanout_service (the PPU's yield) and the three scanvideo feed IRQs
-- through direct calls, tail calls and veneers, and fails if any of it is in
flash, or loads an address in flash .rodata (a const table).

Why (docs/gba-emerald.md, run 55): at a map load core0 streams flash and
PSRAM back-to-back through the QMI, so a flash fetch or read by core1 waits
microseconds; core1's once-a-frame helpers in flash (runs 50-54) went past the
8 scanline buffers with no line fed, which scanvideo shows as red lines.

ALLOWED: the BG mosaic and bitmap renderers (rare: a BG with a mosaic size
over 1, or a bitmap mode; never the overworld or a room exit) and the
doorbell ISR (rung only for SD work, when core1 has left the picture).
Exit 0 clean, 1 with a list of what's in flash.
"""
import bisect, collections, glob, os, re, subprocess, sys

ALLOWED = {'render_text_bg', 'render_affine_bg', 'render_bitmap_bg', 'core1_doorbell_isr'}
ROOTS = ['gba_video_core1', 'gba_scanout_service', 'isr_irq10', 'isr_irq15', 'isr_irq16']
SECS = ['.text', '.data', '.game_code', '.game_core_gba']

here = os.path.dirname(os.path.abspath(__file__))
elf = sys.argv[1] if len(sys.argv) > 1 else os.path.join(here, '..', '..', 'build', 'RP2350_GBC.elf')
tools = sorted(glob.glob(os.path.expanduser('~/.pico-sdk/toolchain/*/bin/arm-none-eabi-objdump')))
objdump = os.environ.get('OBJDUMP', tools[-1] if tools else 'arm-none-eabi-objdump')

def run(*a):
    return subprocess.run([objdump, *a, elf], capture_output=True, text=True, check=True).stdout

# section bounds (the GBA slice overlays the other cores' at the same address)
bounds = {}
for ln in run('-h').splitlines():
    p = ln.split()
    if len(p) >= 4 and p[1].startswith('.'):
        try:
            bounds[p[1]] = (int(p[3], 16), int(p[2], 16))
        except ValueError:
            pass
slo, ssz = bounds['.game_core_gba']
ro = [bounds[s] for s in ('.rodata', '.text', '.flash_assets') if s in bounds]

syms, by_sec = {}, collections.defaultdict(list)
for ln in run('-t').splitlines():
    p = ln.split()
    if len(p) < 6 or 'F' not in p[2:-3]:
        continue
    if p[-2] == '.hidden':
        p = p[:-2] + [p[-1]]
    try:
        addr, size, sec, name = int(p[0], 16) & ~1, int(p[-2], 16), p[-3], p[-1]
    except ValueError:
        continue
    if sec in SECS:
        syms.setdefault(name, (addr, size, sec))
        by_sec[sec].append((addr, size, name))
for s in by_sec:
    by_sec[s].sort()

def resolve(addr):
    if slo <= addr < slo + ssz:
        cands = ['.game_core_gba']
    elif 0x20000000 <= addr < 0x20082000:
        cands = ['.data', '.game_code']
    else:
        cands = ['.text']
    for s in cands:
        L = by_sec[s]
        i = bisect.bisect_right(L, (addr, 1 << 40, '')) - 1
        if i >= 0 and L[i][0] <= addr < L[i][0] + max(L[i][1], 2):
            return L[i][2]
    return None

ins = collections.defaultdict(list)
for s in SECS:
    for ln in run('-d', '-j', s).splitlines():
        m = re.match(r'^\s*([0-9a-f]+):\s+(.*)$', ln)
        if not m:
            continue
        a = int(m.group(1), 16)
        f = resolve(a)
        if f and (s == '.game_core_gba' or syms.get(f, (0, 0, ''))[2] == s):
            ins[f].append(m.group(2))

BR = re.compile(r'\t(?:bl|blx|b|b\.w|b\.n|b[a-z]{2}(?:\.[nw])?|cbn?z)\t(?:r\d+, )?([0-9a-f]+) <')
WORD = re.compile(r'\.word\t0x([0-9a-f]{8})')

def base(n):
    return re.sub(r'\.(isra|constprop|part|cold)\.\d+.*$', '', n)

seen, bad, data_bad = {}, [], []
q = collections.deque((r, None) for r in ROOTS)
while q:
    f, parent = q.popleft()
    if not f or f in seen:
        continue
    seen[f] = parent
    if f not in syms:
        bad.append(f'{f} (unresolved, from {parent})')
        continue
    a0, sz, sec = syms[f]
    if f.endswith('_veneer'):   # ldr pc, [pc] ; .word target
        for t in ins.get(f, []):
            m = WORD.search(t)
            if m:
                q.append((resolve(int(m.group(1), 16) & ~1), f))
        continue
    if sec == '.text' and base(f) not in ALLOWED:
        bad.append(f'{f} ({sz} B, from {parent})')
    for t in ins.get(f, []):
        m = BR.search(t)
        if m:
            tgt = int(m.group(1), 16)
            if not (a0 <= tgt < a0 + sz):
                q.append((resolve(tgt), f))
            continue
        m = WORD.search(t)
        if m and sec != '.text':
            w = int(m.group(1), 16)
            if any(lo <= w < lo + n for lo, n in ro) and not resolve(w & ~1):
                data_bad.append(f'{f} loads 0x{w:08x} (flash data)')

n_flash = sum(1 for f in seen if f in syms and syms[f][2] == '.text' and not f.endswith('_veneer'))
print(f'core1 in a GBA session: {len(seen)} functions reachable, {n_flash} in flash '
      f'({", ".join(sorted(base(f) for f in seen if f in syms and syms[f][2] == ".text" and not f.endswith("_veneer")))})')
if bad or data_bad:
    for b in bad + data_bad:
        print('FLASH ON CORE1:', b)
    sys.exit(1)
print('PASS: nothing core1 runs in a GBA session fetches or reads flash (allowed: ' + ', '.join(sorted(ALLOWED)) + ')')

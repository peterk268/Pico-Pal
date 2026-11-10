#!/usr/bin/env python3
"""Who reaches into the game-only RAM region from outside it?
(docs/adding-a-core.md, linker_custom.ld)

    tools/core_dev/region_scan.py build/RP2350_GBC.elf

Code in the region (shared .game_code and each core's .game_core_<c>) is only
present on the games path, and a core's slice only while that core runs. So
every flash function that calls into the region -- through a linker veneer --
must be reachable ONLY from there. This lists those entry veneers and the
flash functions holding literal pointers into the region (state they read),
so a new entry point stands out. Compare the output before and after a change.
"""
import re
import subprocess
import sys


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    elf = sys.argv[1]
    nm = subprocess.run(['arm-none-eabi-nm', elf], capture_output=True, text=True, check=True).stdout
    sym = {f[2]: int(f[0], 16) for f in (l.split() for l in nm.splitlines()) if len(f) == 3}
    lo, hi = sym['__game_ram_start__'], sym['__game_ram_end__']
    dis = subprocess.run(['arm-none-eabi-objdump', '-d', '--no-show-raw-insn', elf],
                         capture_output=True, text=True, check=True).stdout

    veneers, pointers, cur = {}, set(), None
    for line in dis.splitlines():
        m = re.match(r'^([0-9a-f]+) <([^>]+)>:$', line)
        if m:
            cur = (int(m.group(1), 16), m.group(2))
            continue
        if not cur or cur[0] >= 0x20000000:     # only flash-resident code
            continue
        w = re.search(r'\.word\s+0x([0-9a-f]+)', line)
        if not w:
            continue
        t = int(w.group(1), 16)
        if cur[1].endswith('_veneer'):
            if lo <= (t & ~1) < hi:
                veneers[cur[1]] = t & ~1
        elif lo <= t < hi:
            pointers.add(cur[1])

    print(f"game-only RAM region: {lo:#010x}..{hi:#010x} ({hi - lo} B)")
    print("flash veneers INTO the region (entry points):")
    for name in sorted(veneers):
        print(f"  {name}")
    print(f"flash functions with literal pointers into the region: {len(pointers)}")
    for name in sorted(pointers):
        print(f"  {name}")
    return 0


if __name__ == '__main__':
    sys.exit(main())

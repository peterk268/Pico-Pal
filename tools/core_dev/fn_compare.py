#!/usr/bin/env python3
"""Compare two firmware builds function by function (docs/adding-a-core.md).

For a refactor that must not change behaviour: build before and after, keep
both ELFs, then

    tools/core_dev/fn_compare.py before.elf after.elf [--diff]

Addresses, branch targets and literal-pool words are normalised away, so the
only differences reported are real instruction changes. Expect a few from
GCC re-deciding what to inline; read those (--diff) and confirm each is an
inlining or layout choice, not a behaviour change.
"""
import difflib
import re
import subprocess
import sys


def functions(elf):
    out = subprocess.run(['arm-none-eabi-objdump', '-d', '--no-show-raw-insn', elf],
                         capture_output=True, text=True, check=True).stdout
    funcs, cur = {}, None
    for line in out.splitlines():
        m = re.match(r'^[0-9a-f]+ <([^>]+)>:$', line)
        if m:
            cur = m.group(1)
            funcs[cur] = []
            continue
        if cur and '\t' in line:
            ins = line.split('\t', 1)[1]
            ins = re.sub(r'<[^>]*>', '', ins)                    # symbol names in operands
            ins = re.sub(r'\b(0x)?[0-9a-f]{5,8}\b', 'A', ins)    # addresses
            ins = re.sub(r'@.*', '', ins)                         # objdump comments
            funcs[cur].append(ins.strip())
    return funcs


def code_only(lines):
    """Drop data words that live in .text (pointer tables, literal pools)."""
    return [l for l in lines
            if re.match(r'^[a-z][a-z0-9.]*\s', l) and not l.startswith(('.word', '.short', '.byte'))]


def main():
    if len(sys.argv) < 3:
        print(__doc__)
        return 2
    a, b = functions(sys.argv[1]), functions(sys.argv[2])
    show = '--diff' in sys.argv
    only_a, only_b = sorted(set(a) - set(b)), sorted(set(b) - set(a))
    print(f"functions: {len(set(a) & set(b))} common, only in first: {only_a[:12]}, only in second: {only_b[:12]}")
    changed = 0
    for name in sorted(set(a) & set(b)):
        ca, cb = code_only(a[name]), code_only(b[name])
        if ca != cb and len(ca) > 2:
            changed += 1
            print(f"== {name}: {len(ca)} -> {len(cb)} instructions")
            if show:
                print('\n'.join(list(difflib.unified_diff(ca, cb, lineterm='', n=1))[2:60]))
    print(f"functions with instruction-level changes: {changed}")
    return 0


if __name__ == '__main__':
    sys.exit(main())

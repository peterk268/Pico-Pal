#!/usr/bin/env python3
"""E1: build the Pokemon Emerald (US) recompile recipe from the pret decomp ELF.

The recipe holds addresses and flags only, no ROM bytes (docs/gba-emerald.md
section 2). The device uses it to recompile the user's own ROM:

  CODE  every ARM / Thumb code range (from the ELF's $a/$t/$d mapping symbols),
        so the device can translate linearly and never decodes data as code
  FUNC  function entry points (FUNC symbols): profiling and block structure
  FPTR  indirect-call targets: every code address stored in ROM data (function
        pointer tables, callbacks, event-script callnative, literal pools)
  JTAB  jump-table targets (even code addresses in data, reached by mov pc)
  XMOD  code addresses computed by the code itself: adr/add rN, pc targets
        (adr rN, label; bx rN mode switches, adr lr, ret_addr) and the return
        site after every ARM "mov lr, pc; bx/ldr pc" call
  HWEN  hardware entries (reset vector)
  COPY  code the game copies to a FIXED RAM address: (src, dst, len)
  PICS  position-independent ROM routines the game copies to wherever it likes
        (stack buffers, caller-supplied structs): (entry|thumb, len). On an
        indirect jump into RAM outside every COPY, the runtime matches the RAM
        bytes against these and runs the matching ROM translation.
  ZERO  zero-filled gaps in the used ROM extent (the loader maps them, no storage)

All address lists store entry|1 for Thumb. Return sites after a Thumb or ARM
BL are derived on the device from the code itself and are not listed.

Inputs: the ROM (SHA1-checked) and pokeemerald.elf from GBA/ref/pokeemerald,
relinked with --emit-relocs (see docs/gba-emerald.md section 6).

Usage: gen_recipe.py --rom ROM.gba --elf pokeemerald.elf --out DIR [--recipe PATH]
Writes the recipe (binary, shippable: addresses and flags only) to PATH,
default DIR/emerald_usa.recipe -- the shipped one is cores/gba/emerald_usa.recipe
(run_gate.sh writes it there; the firmware embeds it) -- and DIR/emerald_usa.txt
(human report with symbol names; dev only, never shipped or committed).
"""
import argparse
import hashlib
import os
import struct
import sys
from bisect import bisect_right
from collections import Counter

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import armv4t  # noqa: E402
from elf32 import Elf32, R_ARM_ABS32  # noqa: E402

US_EMERALD_SHA1 = "f3ae088181bf583e55daf962a92bb46f4f1d07b7"
ROM_BASE = 0x08000000
RECIPE_VERSION = 1
AUDIT_RUN = 12  # no 12-byte run of the recipe may appear anywhere in the ROM

# Code the game copies to a fixed RAM buffer before running it there:
# (source symbol, buffer symbol). From the decomp: main.c InitIntrHandlers,
# m4a.c m4aSoundInit.
RAM_COPIES = [("IntrMain", "IntrMain_Buffer"), ("SoundMainRAM", "SoundMainRAM_Buffer")]

# Position-independent routines copied to a RAM address chosen at runtime:
# (symbol, end symbol or byte length), exactly as the decomp copies them.
# agb_flash.c: ReadFlash1 .. SetReadFlash1, ReadFlash_Core .. ReadFlash,
# VerifyFlashSector_Core .. VerifyFlashSector (each into a stack buffer);
# librfu_stwi.c: DmaCopy16(IntrSIO32 -> interruptStruct->block1, 0x960 bytes).
PIC_COPIES = [("ReadFlash1", "SetReadFlash1"), ("ReadFlash_Core", "ReadFlash"),
              ("VerifyFlashSector_Core", "VerifyFlashSector"), ("IntrSIO32", 0x960)]


# --------------------------------------------------------------------------- helpers

def uleb(v):
    out = bytearray()
    while True:
        b = v & 0x7F
        v >>= 7
        if v:
            out.append(b | 0x80)
        else:
            out.append(b)
            return bytes(out)


def delta_list(values):
    out = bytearray()
    prev = 0
    for v in sorted(values):
        out += uleb(v - prev)
        prev = v
    return bytes(out)


class Ranges:
    """Sorted, non-overlapping [start, end) ranges tagged 'a' (ARM), 't' (Thumb) or 'd'."""

    def __init__(self, items):
        self.items = sorted(items)
        self.starts = [s for s, _, _ in self.items]

    def find(self, addr):
        i = bisect_right(self.starts, addr) - 1
        if i >= 0:
            s, e, k = self.items[i]
            if s <= addr < e:
                return k
        return None


# --------------------------------------------------------------------------- build

def build(rom, elf):
    report = []
    say = report.append

    syms = elf.symbols()
    by_name = {}
    for s in syms:
        if s.name and s.name not in by_name:
            by_name[s.name] = s

    # Code-bearing ROM sections must match the ROM byte for byte, or the ELF is
    # not this ROM's build.
    rom_secs = [s for s in elf.sections if s.addr >= ROM_BASE and s.size and s.type == 1]
    for s in rom_secs:
        a = s.addr - ROM_BASE
        if elf.data[s.offset:s.offset + s.size] != rom[a:a + s.size]:
            raise SystemExit(f"ELF section {s.name} differs from the ROM: wrong ELF for this ROM")
    used_end = max(s.addr + s.size for s in rom_secs)

    # ---- code ranges from mapping symbols
    marks = {}
    for s in syms:
        if s.name in ("$a", "$t", "$d") and s.value >= ROM_BASE:
            marks.setdefault(s.shndx, []).append((s.value, s.name[1]))
    raw = []
    for shndx, ms in marks.items():
        sec = elf.sections[shndx]
        ms = sorted(set(ms))
        if ms[0][0] != sec.addr and any(k != "d" for _, k in ms):
            say(f"WARN section {sec.name}: first mapping symbol at {ms[0][0]:#x}, section starts {sec.addr:#x}")
        for i, (a, k) in enumerate(ms):
            end = ms[i + 1][0] if i + 1 < len(ms) else sec.addr + sec.size
            if end > a:
                raw.append((a, end, k))
    raw.sort()
    merged = []
    for a, e, k in raw:
        if merged and merged[-1][2] == k and merged[-1][1] == a:
            merged[-1] = (merged[-1][0], e, k)
        else:
            merged.append((a, e, k))
    ranges = Ranges(merged)
    code = [(a, e, k) for a, e, k in merged if k in "at"]
    code_bytes = Counter()
    for a, e, k in code:
        code_bytes[k] += e - a
    say(f"code ranges: {len(code)}  thumb {code_bytes['t']} B  arm {code_bytes['a']} B")

    def mode_at(addr):
        return ranges.find(addr)

    # ---- function symbols
    funcs = set()
    bad_funcs = []
    for s in syms:
        if s.type != "FUNC" or s.value < ROM_BASE:
            continue
        thumb = s.value & 1
        a = s.value & ~1
        if mode_at(a) != ("t" if thumb else "a"):
            bad_funcs.append(s)
            continue
        funcs.add(a | thumb)
    say(f"FUNC entries: {len(funcs)}  (rejected, not in matching code: {len(bad_funcs)})")
    for s in bad_funcs[:20]:
        say(f"  rejected FUNC {s.name} {s.value:#010x} -> {mode_at(s.value & ~1)}")

    # ---- RAM copies
    copies = []
    for src_name, dst_name in RAM_COPIES:
        src = by_name[src_name].value & ~1
        dst = by_name[dst_name]
        copies.append((src, dst.value, dst.size))
        say(f"COPY {src_name} {src:#010x} -> {dst_name} {dst.value:#010x} len {dst.size:#x}")

    def resolve_ram(addr):
        for src, dst, n in copies:
            if dst <= addr < dst + n:
                return src + (addr - dst)
        return None

    # ---- code pointers stored in data (ABS32 relocations)
    fptr, jtab = set(), set()
    odd = Counter()
    n_abs = 0
    for sec, r in elf.relocs():
        if r.type != R_ARM_ABS32 or r.offset < ROM_BASE or sec.addr < ROM_BASE:
            continue
        n_abs += 1
        (v,) = struct.unpack_from("<I", rom, r.offset - ROM_BASE)
        thumb = v & 1
        a = v & ~1
        in_ram = resolve_ram(a)
        k = mode_at(in_ram if in_ram is not None else a)
        if k is None or k == "d":
            continue  # data pointer
        if k == "t":
            if thumb:
                fptr.add(a | 1)
            else:
                jtab.add(a | 1)  # mov pc keeps Thumb state; the entry is Thumb code
        elif k == "a":
            if thumb or a & 3:
                odd["thumb-flagged pointer into ARM code"] += 1
                continue
            fptr.add(a)
    say(f"ABS32 relocations in ROM: {n_abs}  -> FPTR {len(fptr)}  JTAB {len(jtab)}")

    # ---- position-independent copies
    pics = []
    for name, end in PIC_COPIES:
        s = by_name[name]
        a = s.value & ~1
        length = end if isinstance(end, int) else (by_name[end].value & ~1) - a
        pics.append(((a | (s.value & 1)), length))
        say(f"PICS {name} {a:#010x} {'T' if s.value & 1 else 'A'} len {length:#x}")
    for why, n in odd.items():
        say(f"  ignored {n}: {why}")

    hwen = {by_name["Start"].value}  # reset vector, ARM
    say(f"HWEN: {', '.join(f'{x:#010x}' for x in sorted(hwen))}")

    # ---- linear sweep: every code range must decode, branch targets must land in code
    kinds = Counter()
    undef, stray = [], []
    swis = Counter()
    return_sites = 0
    unchecked_ind = []
    xmod = set()
    xmod_bad = []

    def add_xmod(pc, tgt, from_thumb):
        """A code address the code computes for itself (adr / add rN, pc).

        Thumb adr yields a word-aligned address: into Thumb code it is used by
        'mov pc, rN' (stays Thumb, e.g. the GameCube-link state machine), into
        ARM code by 'bx rN'. ARM adr marks a Thumb target with +1."""
        k2 = mode_at(tgt & ~1)
        if k2 == "t" and (tgt & 1 or from_thumb):
            xmod.add(tgt | 1)
        elif k2 == "a" and not tgt & 1:
            xmod.add(tgt)
        elif k2 in ("a", "t"):
            xmod_bad.append((pc, tgt))

    for a, e, k in code:
        pc = a
        prev_hw = None
        while pc < e:
            if k == "t":
                hw = struct.unpack_from("<H", rom, pc - ROM_BASE)[0]
                hw2 = struct.unpack_from("<H", rom, pc + 2 - ROM_BASE)[0] if pc + 2 < e else None
                kind, tgt = armv4t.thumb(pc, hw, hw2)
                # agbcc returns with "pop {rN}; bx rN" (v4T pop {pc} can't interwork)
                if kind == "ind" and armv4t.is_pop_bx_return(prev_hw, hw):
                    kind = "ret"
                if hw >> 11 == 0b10100:  # add rd, pc, #imm8*4 (adr)
                    add_xmod(pc, ((pc + 4) & ~3) + (hw & 0xFF) * 4, True)
                prev_hw = hw
                size = 4 if kind == "bl" else 2
                want = "t"
            else:
                w = struct.unpack_from("<I", rom, pc - ROM_BASE)[0]
                kind, tgt = armv4t.arm(pc, w)
                size = 4
                want = "a"
                adr = armv4t.arm_adr(pc, w)
                if adr is not None:
                    add_xmod(pc, adr, False)
                if (w & 0x0FFFFFFF) == 0x01A0E00F:  # mov lr, pc: returns to pc + 8
                    add_xmod(pc, pc + 8, False)
            kinds[kind] += 1
            if kind in ("undef", "bl_lo"):
                undef.append((pc, k))
            elif kind == "swi":
                swis[tgt] += 1
            elif kind in ("b", "bcond", "bl") and mode_at(tgt) != want:
                stray.append((pc, kind, tgt))
            if kind == "bl":
                return_sites += 1
            if kind == "ind":
                unchecked_ind.append((pc, k))
            pc += size
    say("linear sweep kinds: " + ", ".join(f"{k} {n}" for k, n in sorted(kinds.items())))
    say(f"return sites (derived on device): {return_sites}")
    say(f"SWIs used: " + ", ".join(f"{n:#04x}x{c}" for n, c in sorted(swis.items())))
    say(f"undecodable instructions inside code ranges: {len(undef)}")
    for pc, k in undef[:30]:
        say(f"  undef {k} {pc:#010x} {sym_at(syms, pc)}")
    say(f"direct branches leaving code of their mode: {len(stray)}")
    for pc, kind, tgt in stray[:30]:
        say(f"  {kind} {pc:#010x} {sym_at(syms, pc)} -> {tgt:#010x}")
    say(f"non-return indirect jumps (targets checked by the trace gate): {len(unchecked_ind)}")
    say(f"XMOD (adr / mov lr, pc code addresses): {len(xmod)}")
    for pc, tgt in xmod_bad[:20]:
        say(f"  adr at {pc:#010x} -> {tgt:#010x}: code of the other mode, not listed")

    # ---- zero gaps in the used extent
    zero = []
    i = 0
    n = used_end - ROM_BASE
    while i < n:
        j = rom.find(b"\0" * 4096, i, n)
        if j < 0:
            break
        k = j
        while k < n and rom[k] == 0:
            k += 1
        if k - j >= 64 * 1024:
            zero.append((ROM_BASE + j, k - j))
        i = k + 1
    for a, ln in zero:
        say(f"ZERO {a:#010x} len {ln}")

    return {
        "used_end": used_end, "code": code, "func": funcs, "fptr": fptr, "jtab": jtab,
        "xmod": xmod, "hwen": hwen, "copies": copies, "pics": pics, "zero": zero, "report": report,
    }


def sym_at(syms, addr):
    best = None
    for s in syms:
        if s.type == "FUNC" and (s.value & ~1) <= addr < (s.value & ~1) + max(s.size, 1):
            best = s.name
            break
    return best or "?"


# --------------------------------------------------------------------------- encode

def encode(r):
    secs = []

    def sec(tag, count, payload):
        secs.append(tag.encode() + struct.pack("<II", count, len(payload)) + payload)

    # CODE: deltas of (start|thumb) and lengths, interleaved
    payload = bytearray()
    prev = 0
    for a, e, k in r["code"]:
        v = a | (1 if k == "t" else 0)
        payload += uleb(v - prev) + uleb(e - a)
        prev = v
    sec("CODE", len(r["code"]), bytes(payload))
    for tag in ("FUNC", "FPTR", "JTAB", "XMOD", "HWEN"):
        vals = r[tag.lower()]
        sec(tag, len(vals), delta_list(vals))
    sec("COPY", len(r["copies"]), b"".join(struct.pack("<III", *c) for c in r["copies"]))
    sec("PICS", len(r["pics"]), b"".join(struct.pack("<II", *p) for p in r["pics"]))
    sec("ZERO", len(r["zero"]), b"".join(struct.pack("<II", *z) for z in r["zero"]))
    head = b"PPRC" + struct.pack("<HH", RECIPE_VERSION, len(secs)) + bytes.fromhex(US_EMERALD_SHA1)
    head += struct.pack("<I", r["used_end"])
    return head + b"".join(secs)


def audit(recipe, rom):
    """emerald-3ds style: prove no AUDIT_RUN-byte run of the recipe occurs in the ROM."""
    windows = {}
    for i in range(len(recipe) - AUDIT_RUN + 1):
        w = recipe[i:i + AUDIT_RUN]
        # Skip low-entropy windows: evenly spaced entries give periodic deltas
        # (e.g. 06 0c 06 0c ...) that match ROM tables by coincidence.
        if len(set(w)) > 4:
            windows.setdefault(w, i)
    hits = []
    mv = memoryview(rom)
    for i in range(len(rom) - AUDIT_RUN + 1):
        w = mv[i:i + AUDIT_RUN].tobytes()
        if w in windows:
            hits.append((windows[w], i))
            if len(hits) >= 10:
                break
    return hits


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--rom", required=True)
    ap.add_argument("--elf", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--recipe", help="where the recipe goes (default OUT/emerald_usa.recipe)")
    ap.add_argument("--no-audit", action="store_true")
    args = ap.parse_args()

    rom = open(args.rom, "rb").read()
    sha1 = hashlib.sha1(rom).hexdigest()
    if sha1 != US_EMERALD_SHA1:
        raise SystemExit(f"ROM SHA1 {sha1} is not clean US Emerald ({US_EMERALD_SHA1})")
    elf = Elf32(args.elf)
    r = build(rom, elf)
    blob = encode(r)
    os.makedirs(args.out, exist_ok=True)
    rpath = args.recipe or os.path.join(args.out, "emerald_usa.recipe")
    with open(rpath, "wb") as f:
        f.write(blob)
    r["report"].append(f"recipe: {len(blob)} bytes -> {rpath}")
    if not args.no_audit:
        hits = audit(blob, rom)
        if hits:
            r["report"].append(f"AUDIT FAIL: {len(hits)} recipe runs of {AUDIT_RUN} B found in the ROM")
            for ri, oi in hits:
                r["report"].append(f"  recipe+{ri:#x} == rom+{oi:#x}")
        else:
            r["report"].append(f"audit: no {AUDIT_RUN}-byte run of the recipe occurs in the ROM: PASS")
    tpath = os.path.join(args.out, "emerald_usa.txt")
    with open(tpath, "w") as f:
        f.write("\n".join(r["report"]) + "\n")
    print("\n".join(r["report"]))
    if not args.no_audit and hits:
        sys.exit(1)


if __name__ == "__main__":
    main()

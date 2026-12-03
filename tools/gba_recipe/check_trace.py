#!/usr/bin/env python3
"""E1 gate: check mGBA coverage traces against the Emerald recipe.

Traces come from the PP_TRACE-patched mGBA (tools/gba_recipe/trace), either the
Qt app while someone plays or the headless pp_trace_run. Any number of trace
files are merged.

PASS needs all of:
  1. every executed ROM instruction lies in a recipe CODE range of its mode;
  2. every instruction executed in RAM maps through a recipe COPY to such code;
  3. every taken indirect jump (bx rN, mov pc, ldr pc, pop {pc}, ...) lands on a
     recipe entry (FUNC/FPTR/JTAB/HWEN) or on a return site (after a BL).
A direct branch must also land where its encoding says (decoder sanity).

usage: check_trace.py --rom ROM --recipe emerald_usa.recipe [--elf pokeemerald.elf] TRACE...
"""
import argparse
import os
import struct
import sys
from bisect import bisect_right
from collections import Counter, defaultdict

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import armv4t  # noqa: E402

ROM_BASE = 0x08000000
MAP_BYTES = 1 << 20


# --------------------------------------------------------------------------- recipe

def read_uleb(buf, i):
    v = shift = 0
    while True:
        b = buf[i]
        i += 1
        v |= (b & 0x7F) << shift
        shift += 7
        if not b & 0x80:
            return v, i


def load_recipe(path):
    d = open(path, "rb").read()
    if d[:4] != b"PPRC":
        raise SystemExit(f"{path}: not a recipe")
    version, nsec = struct.unpack_from("<HH", d, 4)
    sha1 = d[8:28].hex()
    (used_end,) = struct.unpack_from("<I", d, 28)
    r = {"version": version, "sha1": sha1, "used_end": used_end}
    i = 32
    for _ in range(nsec):
        tag = d[i:i + 4].decode()
        count, ln = struct.unpack_from("<II", d, i + 4)
        p = d[i + 12:i + 12 + ln]
        i += 12 + ln
        if tag == "CODE":
            code, j, prev = [], 0, 0
            for _ in range(count):
                dv, j = read_uleb(p, j)
                n, j = read_uleb(p, j)
                prev += dv
                code.append((prev & ~1, (prev & ~1) + n, "t" if prev & 1 else "a"))
            r["code"] = code
        elif tag in ("FUNC", "FPTR", "JTAB", "XMOD", "HWEN"):
            vals, j, prev = set(), 0, 0
            for _ in range(count):
                dv, j = read_uleb(p, j)
                prev += dv
                vals.add(prev)
            r[tag] = vals
        elif tag == "COPY":
            r["copies"] = [struct.unpack_from("<III", p, k * 12) for k in range(count)]
        elif tag == "PICS":
            r["pics"] = [struct.unpack_from("<II", p, k * 8) for k in range(count)]
        elif tag == "ZERO":
            r["zero"] = [struct.unpack_from("<II", p, k * 8) for k in range(count)]
    return r


# --------------------------------------------------------------------------- traces

def load_traces(paths):
    maps = {}  # (region, thumb) -> bytearray
    edges = set()
    ram_edges = set()  # (src, dst, 16 bytes at dst)
    for path in paths:
        d = open(path, "rb").read()
        if d[:4] != b"PPTR":
            raise SystemExit(f"{path}: not a trace")
        (version,) = struct.unpack_from("<I", d, 4)
        i = 8
        while True:
            region, thumb = d[i], d[i + 1]
            i += 4
            if region == 0xFF:
                break
            bm = d[i:i + MAP_BYTES]
            i += MAP_BYTES
            cur = maps.get((region, thumb))
            if cur is None:
                maps[(region, thumb)] = bytearray(bm)
            else:
                maps[(region, thumb)] = bytearray(a | b for a, b in zip(cur, bm))
        (n,) = struct.unpack_from("<I", d, i)
        i += 4
        for k in range(n):
            edges.add(struct.unpack_from("<II", d, i + k * 8))
        i += n * 8
        if version >= 2:
            (n,) = struct.unpack_from("<I", d, i)
            i += 4
            for k in range(n):
                src, dst = struct.unpack_from("<II", d, i + k * 24)
                ram_edges.add((src, dst, d[i + k * 24 + 8:i + k * 24 + 24]))
    return maps, edges, ram_edges


def executed(maps):
    """Yield (addr, thumb) for every set bit."""
    for (region, thumb), bm in maps.items():
        base = region << 24
        for byte_i, b in enumerate(bm):
            if not b:
                continue
            for bit in range(8):
                if b >> bit & 1:
                    yield base + ((byte_i * 8 + bit) << 1), thumb


# --------------------------------------------------------------------------- check

class Checker:
    def __init__(self, rom, recipe, names):
        self.rom = rom
        self.r = recipe
        self.code = recipe["code"]
        self.starts = [a for a, _, _ in self.code]
        self.names = names  # sorted [(addr, name)] or []
        self.name_addrs = [a for a, _ in names]
        self.entries = set()
        for tag in ("FUNC", "FPTR", "JTAB", "XMOD", "HWEN"):
            self.entries |= recipe.get(tag, set())
        self.instances = []  # (ram_base, rom_src, len): PIC copies seen in the trace
        self.pic_misses = []

    def match_pics(self, ram_edges):
        """Do what the device runtime does on a jump into RAM outside every fixed
        COPY: find the PIC whose ROM bytes equal the RAM bytes at the target."""
        # Calls into a copy first; IRQ returns from the BIOS (which can land mid-copy)
        # last, and only if no copy found so far already covers the address.
        for src, dst, sig in sorted(ram_edges, key=lambda e: (e[0] >> 24 == 0, e[0], e[1])):
            d, d_t = dst & ~1, dst & 1
            if any(c_dst <= d < c_dst + n for _, c_dst, n in self.r["copies"]):
                continue
            if src >> 24 == 0 and any(base <= d < base + n for base, _, n in self.instances):
                continue
            found = False
            for entry, n in self.r.get("pics", []):
                p = entry & ~1
                for k in range(0, n - 1, 2):
                    m = min(16, n - k)  # bytes past the copy are whatever was in RAM
                    if self.rom[p - ROM_BASE + k:p - ROM_BASE + k + m] == sig[:m] \
                            and self.mode(p + k) == ("t" if d_t else "a"):
                        inst = (d - k, p, n)
                        if inst not in self.instances:
                            self.instances.append(inst)
                        found = True
                        break
                if found:
                    break
            if not found:
                self.pic_misses.append((src, dst, sig))

    def mode(self, addr):
        i = bisect_right(self.starts, addr) - 1
        if i >= 0:
            a, e, k = self.code[i]
            if a <= addr < e:
                return k
        return None

    def candidates(self, addr):
        """Every ROM address a game address can stand for. RAM can hold several
        PIC copies over time at overlapping stack addresses, so there may be more
        than one; the trace has no timing, so any consistent one is accepted."""
        if addr >> 24 == 8:
            return [addr]
        out = [src + (addr - dst) for src, dst, n in self.r["copies"] if dst <= addr < dst + n]
        out += [src + (addr - base) for base, src, n in self.instances if base <= addr < base + n]
        return out

    def to_rom(self, addr, thumb=None):
        """First candidate (of the given mode, if any): for naming and decoding."""
        cands = self.candidates(addr)
        if thumb is not None:
            want = "t" if thumb else "a"
            cands = [c for c in cands if self.mode(c) == want] or cands
        return cands[0] if cands else None

    def name(self, addr):
        i = bisect_right(self.name_addrs, addr) - 1
        if i < 0:
            return "?"
        a, n = self.names[i]
        return f"{n}+{addr - a:#x}"

    def hw(self, addr):
        return struct.unpack_from("<H", self.rom, addr - ROM_BASE)[0]

    def word(self, addr):
        return struct.unpack_from("<I", self.rom, addr - ROM_BASE)[0]

    def is_entry(self, rom_addr, thumb):
        if (rom_addr | thumb) in self.entries:
            return True
        # return site: the instruction after a BL
        if thumb:
            return (self.mode(rom_addr - 4) == "t" and self.hw(rom_addr - 4) >> 11 == 0b11110
                    and self.hw(rom_addr - 2) >> 11 == 0b11111)
        return self.mode(rom_addr - 4) == "a" and (self.word(rom_addr - 4) >> 24) & 0xF == 0xB

    def is_ram_copy_entry(self, ram_addr, thumb):
        """A RAM destination is an entry if its ROM image is, or if the ROM entry
        list holds the RAM address itself (e.g. IntrMain_Buffer, SoundMainRAM_Buffer+1)."""
        return (ram_addr | thumb) in self.entries

    def decode(self, rom_addr, thumb):
        if thumb:
            hw = self.hw(rom_addr)
            if hw >> 11 == 0b11111:  # BL second half: decode the pair from the prefix
                return armv4t.thumb(rom_addr - 2, self.hw(rom_addr - 2), hw)
            nxt = self.hw(rom_addr + 2)
            kind, tgt = armv4t.thumb(rom_addr, hw, nxt)
            if kind == "ind" and armv4t.is_pop_bx_return(self.hw(rom_addr - 2), hw):
                kind = "ret"
            return kind, tgt
        return armv4t.arm(rom_addr, self.word(rom_addr))

    def run(self, maps, edges, ram_edges):
        fails = defaultdict(list)
        stats = Counter()
        exec_rom = defaultdict(int)  # code-range index -> executed bytes
        self.match_pics(ram_edges)
        stats["PIC copies matched by content"] = len(self.instances)
        for src, dst, _ in self.pic_misses:
            fails["jump into RAM code matching no COPY or PIC"].append((src & ~1, src & 1, dst & ~1, dst & 1))

        for addr, thumb in executed(maps):
            region = addr >> 24
            if region == 0:
                stats["bios instructions"] += 1
                continue
            want = "t" if thumb else "a"
            cands = self.candidates(addr)
            if not cands:
                fails["executed in RAM outside every COPY / PIC"].append((addr, thumb))
                continue
            good = [c for c in cands if self.mode(c) == want]
            if not good:
                fails["executed outside CODE of its mode"].append((addr, thumb))
                continue
            stats["game instructions" if region == 8 else "RAM-copy instructions"] += 1
            exec_rom[bisect_right(self.starts, good[0]) - 1] += 2 if thumb else 4

        for src, dst in edges:
            s_t, d_t = src & 1, dst & 1
            s, d = src & ~1, dst & ~1
            if src == 0xFFFFFFF0 or s >> 24 == 0 or d >> 24 == 0:
                stats["edges to/from BIOS (SWI, IRQ)"] += 1
                continue
            s_cands = [c for c in self.candidates(s) if self.mode(c) == ("t" if s_t else "a")]
            if not s_cands:
                continue  # already reported above
            d_cands = self.candidates(d)
            decoded = [self.decode(c, s_t) for c in s_cands]
            kinds = {k for k, _ in decoded}
            if kinds & {"b", "bcond", "bl"}:
                stats["direct branch edges"] += 1
                # a branch inside a RAM copy targets the RAM copy; compare in ROM terms
                ok = any(t is not None and (t == d or t in d_cands or set(self.candidates(t)) & set(d_cands))
                         for k, t in decoded if k in ("b", "bcond", "bl"))
                if not ok:
                    fails["direct branch went somewhere its encoding does not say"].append((s, s_t, d, d_t))
                continue
            ind = kinds & {"ret", "ind", "exc_ret"}
            if ind:
                kind = sorted(ind)[0]
                stats[f"{kind} edges"] += 1
                d_good = [c for c in d_cands if self.mode(c) == ("t" if d_t else "a")]
                if not d_cands:
                    fails["indirect jump into RAM outside every COPY / PIC"].append((s, s_t, d, d_t))
                elif not d_good:
                    fails["indirect jump into non-code / wrong mode"].append((s, s_t, d, d_t))
                elif not (any(self.is_entry(c, d_t) for c in d_good) or self.is_ram_copy_entry(d, d_t)):
                    fails[f"{kind} target missing from recipe"].append((s, s_t, d, d_t))
                else:
                    stats[f"{kind} edges verified"] += 1
                continue
            if kinds == {"swi"}:
                continue
            fails[f"non-branch '{sorted(kinds)[0]}' instruction jumped"].append((s, s_t, d, d_t))

        code_total = sum(e - a for a, e, _ in self.code)
        code_exec = sum(exec_rom.values())
        funcs_hit = sum(1 for f in self.r["FUNC"] if self.mode(f & ~1) and self._hit(maps, f))
        return fails, stats, code_exec, code_total, funcs_hit

    @staticmethod
    def _hit(maps, entry):
        addr, thumb = entry & ~1, entry & 1
        bm = maps.get((addr >> 24, thumb))
        if bm is None:
            return False
        i = (addr & 0xFFFFFF) >> 1
        return bool(bm[i >> 3] >> (i & 7) & 1)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--rom", required=True)
    ap.add_argument("--recipe", required=True)
    ap.add_argument("--elf", help="pokeemerald.elf, only to name failures")
    ap.add_argument("traces", nargs="+")
    args = ap.parse_args()

    rom = open(args.rom, "rb").read()
    recipe = load_recipe(args.recipe)
    names = []
    if args.elf:
        from elf32 import Elf32
        names = sorted((s.value & ~1, s.name) for s in Elf32(args.elf).symbols()
                       if s.type == "FUNC" or (s.name and not s.name.startswith("$") and s.value >> 24 == 8
                                               and s.type == "NOTYPE"))
    maps, edges, ram_edges = load_traces(args.traces)
    ck = Checker(rom, recipe, names)
    fails, stats, code_exec, code_total, funcs_hit = ck.run(maps, edges, ram_edges)

    print(f"traces: {len(args.traces)}  edges: {len(edges)}")
    for k, v in sorted(stats.items()):
        print(f"  {k}: {v}")
    print(f"recipe code executed: {code_exec} / {code_total} B ({100.0 * code_exec / code_total:.1f}%)")
    print(f"functions entered: {funcs_hit} / {len(recipe['FUNC'])}")
    if not fails:
        print("GATE: PASS")
        return
    for why, items in fails.items():
        print(f"FAIL {why}: {len(items)}")
        for it in sorted(items)[:25]:
            if len(it) == 2:
                a, t = it
                print(f"    {a:#010x}{'T' if t else 'A'}  {ck.name(ck.to_rom(a) or a)}")
            else:
                s, st, d, dt = it
                print(f"    {s:#010x}{'T' if st else 'A'} {ck.name(ck.to_rom(s) or s)}"
                      f"  ->  {d:#010x}{'T' if dt else 'A'} {ck.name(ck.to_rom(d) or d)}")
    print("GATE: FAIL")
    sys.exit(1)


if __name__ == "__main__":
    main()

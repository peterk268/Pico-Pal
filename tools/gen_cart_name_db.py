#!/usr/bin/env python3
"""
Generate inc/cart_name_db.h -- CRC32 -> release name, for the cartridge dumper.

WHY CRC32 AND NOT THE HEADER
----------------------------
The obvious design is to name a dump from its header, which is readable before
the dump even starts.  It does not work: measured against a 4350-entry header
dump of the No-Intro set, 36% of releases are NOT uniquely identifiable from
their header.  Revisions are the killer -- Rev 0 and Rev 1 of a game usually
carry byte-identical headers -- and 'POKEMON RED' alone maps to two different
releases.  CRC32 over the whole ROM is the only thing that separates them.

The cost is that the name is not known until the dump has been read, so the
dumper writes under the header-derived name and the console renames afterwards.
The compensation is real: an exact CRC32 match also proves the dump is
byte-identical to the canonical release, which is a far stronger statement than
the header's own checksum, and it tells you WHICH revision you own.

SOURCE
------
No-Intro DATs, as mirrored by libretro (CC0 metadata, names only -- no ROM data
is involved here):
  https://raw.githubusercontent.com/libretro/libretro-database/master/metadat/no-intro/Nintendo%20-%20Game%20Boy.dat
  https://raw.githubusercontent.com/libretro/libretro-database/master/metadat/no-intro/Nintendo%20-%20Game%20Boy%20Color.dat

Usage:  python3 tools/gen_cart_name_db.py gb.dat gbc.dat \\
            --serial serial_gb.dat serial_gbc.dat > inc/cart_name_db.h

NAMING A CARTRIDGE BEFORE THE DUMP (the two extra tables)
---------------------------------------------------------
The CRC32 table only answers after a whole dump.  Two weaker lookups give the
screen a name from the HEADER alone; they are display hints, never used to name
a file (the CRC32 still does that):

  cart_code_index   product code -> release.  CGB-era headers carry a 4-char
                    code at 0x013F ("BXTJ" = Pocket Monsters Crystal, Japan)
                    and No-Intro records it as the serial ("CGB-BXTJ-JPN").
                    Keyed on (code, ROM size code); a code shared by several
                    revisions keeps the name they share with (Rev N) removed,
                    or the bare title if even that differs.  Coverage is the
                    serial DATs' -- about 42% of GBC releases, and none of the
                    Gold/Silver/Crystal USA carts, which is why:
  cart_title_list   every distinct release TITLE (the name before its first
                    " ("), with a bitmask of the ROM size codes it ships in, for
                    the console to match a header title against squashed
                    ("MARIOLAND2" inside "Super Mario Land 2 - 6 Golden Coins").
                    Betas, protos, demos, pirates and unlicensed carts are left
                    out: they only ever add ambiguity.

Serial DATs, same libretro mirror:
  https://raw.githubusercontent.com/libretro/libretro-database/master/metadat/serial/Nintendo%20-%20Game%20Boy.dat
  https://raw.githubusercontent.com/libretro/libretro-database/master/metadat/serial/Nintendo%20-%20Game%20Boy%20Color.dat
Without --serial the output is the CRC32 table alone, byte-for-byte as before.

PACKING
-------
The firmware does NOT compile this header directly: at configure time CMake
runs tools/pack_cart_name_db.py on it, which byte-pair encodes the names and
shrinks the offsets (~104 KB less flash) and checks every name decodes back.
Keep this script's output format as it is -- the packer parses it.
"""
import re, sys, collections

# Purely technical parentheticals: they say nothing about WHICH cartridge this
# is, so they are noise in a filename.  Region and (Rev N) are deliberately
# KEPT -- dropping them collapsed 1382 entries into ambiguity, and telling Rev 2
# from Rev 0 is the entire reason for having a canonical database.
TECH = re.compile(r'\s*\((?:SGB Enhanced|GB Compatible|GB Enhanced|NP|Rumble Version)\)', re.I)

# No-Intro is deliberately ASCII-only, for filesystem portability it does not
# need here: both FatFs ends are configured for UTF-8 filenames.  These are the
# accents worth restoring, applied on WORD boundaries so 'Pokemon' inside a
# longer word is not mangled.  Keep this list short and obvious -- it is the one
# place this table departs from its source.
ACCENTS = [(re.compile(r'\bPokemon\b'), 'Pokémon'),
           (re.compile(r'\bAsterix\b'), 'Astérix'),
           (re.compile(r'\bObelix\b'),  'Obélix')]

GAME = re.compile(r'game \(\s*\n\tname "([^"]+)"(.*?)\n\)', re.S)
CRC  = re.compile(r'\bcrc ([0-9A-Fa-f]{8})')
# FAT forbids these outright; a name carrying one could not be written at all.
ILLEGAL = set('\\/:*?"<>|')

def clean(name):
    n = TECH.sub('', name).strip()
    for pat, rep in ACCENTS:
        n = pat.sub(rep, n)
    return n

SIZE   = re.compile(r'\bsize (\d+)')
SERIAL = re.compile(r'serial "([^"]+)"')
BLOCK  = re.compile(r'game \((.*?)\n\)', re.S)
# Revision / alternate-dump tags: what separates releases that share a code.
REV    = re.compile(r'\s*\((?:Rev [^)]*|Alt[^)]*)\)')
# Not a retail cartridge: kept out of the title list (they are still in the
# CRC32 table, where an exact match cannot be ambiguous).
JUNK   = re.compile(r'\((?:Beta|Proto|Demo|Sample|Pirate|Unl|Hack|Kiosk|Debug)[^)]*\)', re.I)

def size_code(nbytes):
    """Header 0x0148 for a ROM of `nbytes`: 32 KB << code. None if irregular."""
    for code in range(9):
        if nbytes == (32 * 1024) << code:
            return code
    return None

def title_of(name):
    """The release's title: everything before its first parenthetical."""
    i = name.find(' (')
    return name[:i] if i >= 0 else name

def region_bits(name):
    """Bit 0: sold in Japan. Bit 1: sold anywhere else. From the release's first
    parenthetical -- "(Japan)", "(USA, Europe)", "(World)" (both). A name with
    none is taken as both rather than as neither."""
    m = re.search(r'\(([^)]*)\)', name[len(title_of(name)):])
    if not m:
        return 3
    regions = {r.strip() for r in m.group(1).split(',')}
    bits = 0
    if 'Japan' in regions or 'World' in regions:
        bits |= 1
    if regions - {'Japan'}:
        bits |= 2
    return bits

# Sold ONLY in these: nearly always an unlicensed release, and the header's
# destination byte cannot tell them from a USA/Europe cart (both say "not
# Japan"). Left in, they tie with the retail release they copy --
# "Pokemon Gold Version 2 (Taiwan)" beside "Pokemon - Gold Version" -- and a
# tie names nothing. Still in the CRC32 table, which cannot be fooled.
UNLICENSED_REGIONS = {'Taiwan', 'Hong Kong', 'China'}

def unlicensed_region(name):
    m = re.search(r'\(([^)]*)\)', name[len(title_of(name)):])
    return bool(m) and {r.strip() for r in m.group(1).split(',')} <= UNLICENSED_REGIONS

def load_serials(paths):
    """crc -> 4-char product code, from the serial DATs' "XXX-CODE-RGN"."""
    out = {}
    for p in paths:
        text = open(p, encoding='utf-8', errors='replace').read()
        for m in BLOCK.finditer(text):
            s, c = SERIAL.search(m.group(1)), CRC.search(m.group(1))
            if not (s and c):
                continue
            codes = [seg for seg in s.group(1).split('-')
                     if len(seg) == 4 and re.fullmatch(r'[A-Z0-9]{4}', seg)]
            if len(codes) == 1:
                out.setdefault(int(c.group(1), 16), codes[0])
    return out

def main(argv):
    paths, serial_paths = [], []
    it = iter(argv)
    for a in it:
        if a == '--serial':
            serial_paths.extend(it)
            break
        paths.append(a)

    entries = {}                      # crc -> name  (first wins; DATs overlap)
    sizes = {}                        # crc -> ROM size in bytes
    for p in paths:
        text = open(p, encoding='utf-8', errors='replace').read()
        for m in GAME.finditer(text):
            c = CRC.search(m.group(2))
            if not c:
                continue
            name = clean(m.group(1))
            if any(ch in ILLEGAL for ch in name):
                continue              # unwritable as a filename; skip entirely
            crc = int(c.group(1), 16)
            entries.setdefault(crc, name)
            z = SIZE.search(m.group(2))
            if z:
                sizes.setdefault(crc, int(z.group(1)))

    # ---- the header-side tables (only with --serial) ----
    codes, titles = [], []
    if serial_paths:
        serials = load_serials(serial_paths)
        groups = collections.defaultdict(set)     # (code, size code) -> names
        for crc, code in serials.items():
            if crc in entries and size_code(sizes.get(crc, 0)) is not None:
                groups[(code, size_code(sizes[crc]))].add(entries[crc])
        for (code, sc), names in sorted(groups.items()):
            norev = {REV.sub('', n) for n in names}
            if len(norev) == 1:
                codes.append((code, sc, norev.pop()))
            elif len({title_of(n) for n in names}) == 1:
                codes.append((code, sc, title_of(next(iter(names)))))
            # else: one code, different games -- no answer beats a wrong one

        # A title is a PREFIX of a name already in the blob, so it is stored as
        # (offset of one such name, byte length) rather than as a string of its
        # own -- that would be ~78 KB of duplicates.
        masks = collections.defaultdict(int)      # title -> size-code bitmask
        regions = collections.defaultdict(int)    # title -> region_bits, OR'd
        holder = {}                               # title -> a full name it prefixes
        for crc, name in entries.items():
            sc = size_code(sizes.get(crc, 0))
            if sc is None or JUNK.search(name) or unlicensed_region(name):
                continue
            t = title_of(name)
            masks[t] |= 1 << sc
            regions[t] |= region_bits(name)
            holder[t] = min(holder.get(t, name), name)
        titles = sorted((t, m, regions[t], holder[t]) for t, m in masks.items())

    # Dedupe the strings: 100-odd names are shared by several CRCs (a release
    # that differs only in a technical flag we just stripped).
    blob, offset_of = bytearray(), {}
    for name in sorted(set(entries.values()) | {n for _, _, n in codes}):
        offset_of[name] = len(blob)
        blob += name.encode('utf-8') + b'\0'

    rows = sorted(entries.items())    # sorted by CRC: the table IS the index
    if len(blob) > 0xFFFF:
        width, ctype = 32, 'uint32_t'
    else:
        width, ctype = 16, 'uint16_t'

    o = sys.stdout.write
    o("/* GENERATED by tools/gen_cart_name_db.py -- do not edit by hand.\n"
      " *\n"
      " * CRC32 of a dumped ROM -> its canonical release name.  See the script's\n"
      " * header for why this is keyed on CRC32 and not on the cartridge header\n"
      " * (short version: 36%% of releases share a header with another release).\n"
      " *\n"
      " * Names are UTF-8 and may contain non-ASCII; both FatFs ends are configured\n"
      " * for UTF-8 filenames.  The SAVE FOLDER is still the sanitised ASCII form,\n"
      " * because that is what the console derives from a ROM's filename.\n"
      " */\n\n"
      "#ifndef CART_NAME_DB_H\n#define CART_NAME_DB_H\n\n#include <stdint.h>\n\n")
    o(f"#define CART_NAME_DB_COUNT {len(rows)}u\n\n")
    o("typedef struct {\n    uint32_t crc;\n"
      f"    {ctype} off;      /* byte offset into cart_name_blob */\n"
      "} cart_name_entry_t;\n\n")

    o("/* Sorted by crc, ascending -- binary searched, so the ORDER IS LOAD-BEARING. */\n")
    o("static const cart_name_entry_t cart_name_index[CART_NAME_DB_COUNT] = {\n")
    for crc, name in rows:
        o(f"    {{0x{crc:08X}u,{offset_of[name]}}},\n")
    o("};\n\n")

    o("static const char cart_name_blob[] =\n")
    CH = 100
    for i in range(0, len(blob), CH):
        chunk = blob[i:i+CH]
        # ALWAYS three octal digits, NUL included.  "\0" followed by a digit
        # character is parsed by C as ONE octal escape, which silently swallows
        # the digit and shifts every offset after it -- which is exactly what
        # happened the first time this ran.
        s = ''.join(chr(b) if (0x20 <= b < 0x7F and chr(b) not in '"\\')
                    else f'\\{b:03o}' for b in chunk)
        o(f'    "{s}"\n')
    o("    ;\n\n")

    if serial_paths:
        o("/* Product code (header 0x013F-0x0142) + ROM size code -> release name.\n"
          " * Sorted by code then size -- binary searched. */\n")
        o(f"#define CART_CODE_DB_COUNT {len(codes)}u\n\n")
        o("typedef struct {\n    char     code[4];\n    uint8_t  rom_size_code;\n"
          "    uint8_t  reserved[3];\n    uint32_t off;      /* into cart_name_blob */\n"
          "} cart_code_entry_t;\n\n")
        o("static const cart_code_entry_t cart_code_index[CART_CODE_DB_COUNT] = {\n")
        for code, sc, name in codes:
            o(f"    {{{{'{code[0]}','{code[1]}','{code[2]}','{code[3]}'}},{sc},{{0}},"
              f"{offset_of[name]}}},\n")
        o("};\n\n")
        o("/* Every retail release TITLE (name before its first \" (\") with a bitmask\n"
          " * of the ROM size codes it ships in (bit n = 32 KB << n). The title is the\n"
          " * first `len` bytes of the name at `off` -- NOT NUL-terminated there.\n"
          " * Scanned whole by the console's header-title match. */\n")
        o(f"#define CART_TITLE_DB_COUNT {len(titles)}u\n\n")
        o("typedef struct {\n    uint32_t off;      /* into cart_name_blob */\n"
          "    uint8_t  len;      /* bytes of that name that are the title */\n"
          "    uint8_t  region;   /* bit 0 sold in Japan, bit 1 elsewhere */\n"
          "    uint16_t size_mask;\n} cart_title_entry_t;\n\n")
        o("static const cart_title_entry_t cart_title_list[CART_TITLE_DB_COUNT] = {\n")
        for t, mask, reg, name in titles:
            n = len(t.encode('utf-8'))
            assert n < 256 and name.startswith(t)
            o(f"    {{{offset_of[name]},{n},{reg},0x{mask:03X}}},\n")
        o("};\n\n")
    o("#endif /* CART_NAME_DB_H */\n")

    sys.stderr.write(f"{len(rows)} entries, {len(set(entries.values()))} unique names, "
                     f"blob {len(blob)}B, index {len(rows)*(4+width//8)}B, "
                     f"total {(len(blob)+len(rows)*(4+width//8))/1024:.1f} KB\n")
    if serial_paths:
        sys.stderr.write(f"{len(codes)} product codes ({len(codes)*12}B), "
                         f"{len(titles)} titles ({len(titles)*8}B)\n")

if __name__ == '__main__':
    main(sys.argv[1:] or ['gb.dat', 'gbc.dat'])

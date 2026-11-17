"""Minimal little-endian ELF32 reader: sections, symbols, REL relocations.

Just enough to read the pret pokeemerald ELF (linked with --emit-relocs) for the
Emerald recipe generator. Standard library only.
"""
import struct
from collections import namedtuple

Section = namedtuple("Section", "index name type flags addr offset size link info entsize")
Symbol = namedtuple("Symbol", "name value size type bind shndx")
Reloc = namedtuple("Reloc", "offset type sym")

SHT_SYMTAB = 2
SHT_REL = 9
STT_NAMES = {0: "NOTYPE", 1: "OBJECT", 2: "FUNC", 3: "SECTION", 4: "FILE"}

R_ARM_ABS32 = 2
R_ARM_THM_CALL = 10
R_ARM_CALL = 28
R_ARM_JUMP24 = 29
R_ARM_PC24 = 1


class Elf32:
    def __init__(self, path):
        with open(path, "rb") as f:
            self.data = f.read()
        d = self.data
        if d[:4] != b"\x7fELF" or d[4] != 1 or d[5] != 1:
            raise ValueError(f"{path}: not a little-endian ELF32 file")
        (self.e_shoff,) = struct.unpack_from("<I", d, 0x20)
        self.e_shentsize, self.e_shnum, self.e_shstrndx = struct.unpack_from("<HHH", d, 0x2E)
        raw = []
        for i in range(self.e_shnum):
            raw.append(struct.unpack_from("<10I", d, self.e_shoff + i * self.e_shentsize))
        shstr = raw[self.e_shstrndx]
        self.sections = []
        for i, s in enumerate(raw):
            name = self._cstr(shstr[4] + s[0])
            self.sections.append(Section(i, name, s[1], s[2], s[3], s[4], s[5], s[6], s[7], s[9]))
        self._symbols = None

    def _cstr(self, off):
        end = self.data.index(b"\0", off)
        return self.data[off:end].decode("latin-1")

    def section(self, name):
        for s in self.sections:
            if s.name == name:
                return s
        raise KeyError(name)

    def symbols(self):
        if self._symbols is None:
            symtab = next(s for s in self.sections if s.type == SHT_SYMTAB)
            strtab = self.sections[symtab.link]
            out = []
            for off in range(symtab.offset, symtab.offset + symtab.size, 16):
                st_name, value, size, info, _other, shndx = struct.unpack_from("<IIIBBH", self.data, off)
                name = self._cstr(strtab.offset + st_name) if st_name else ""
                out.append(Symbol(name, value, size, STT_NAMES.get(info & 0xF, str(info & 0xF)), info >> 4, shndx))
            self._symbols = out
        return self._symbols

    def relocs(self):
        """Yield (target_section, Reloc) for every REL entry, offsets as absolute addresses."""
        for s in self.sections:
            if s.type != SHT_REL:
                continue
            target = self.sections[s.info]
            for off in range(s.offset, s.offset + s.size, 8):
                r_offset, r_info = struct.unpack_from("<II", self.data, off)
                yield target, Reloc(r_offset, r_info & 0xFF, r_info >> 8)

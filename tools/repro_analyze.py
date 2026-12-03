#!/usr/bin/env python3
"""Analyse a dumped Game Boy cartridge for reproduction-cart save patches.

Answers one question: does this dump save in an emulator, and if not, why not.

The Pokemon Red repro on the bench was diagnosed by hand (see
docs/cart-flashing.md and the project memory): its MBC SRAM-enable opcode
    3E 0A        ld a, $0A
    EA 00 00     ld [$0000], a
was replaced by
    00           nop
    CD 00 7D     call $7D00
    00           nop
which routes every save through an injected handler that drives the bootleg's
own flash chip. A Game Boy runs it; an emulator swallows the flash commands in
its MBC register decode and returns ROM bytes to the completion poll, so the
guest spins forever and the game looks frozen at a happy 60 fps.

This script looks for that pattern (and its relatives) in any dump, with or
without a clean reference ROM, and separately checks whether a dumped .sav
actually contains a save at all -- a batteryless repro keeps the real save in
flash, so its SRAM reads as noise no matter how well the dumper works.

With --depatch it can also WRITE a portable copy of the dump: one with the
injected save hooks neutered, so the game saves to an ordinary .sav and the ROM
runs in any emulator. That matters because nothing else will run these dumps --
no Game Boy emulator models bootleg flash hardware, and the one attempt at it
(mGBA PR #2582) was GBA-only and was closed unmerged. See
docs/cart-batteryless-saves.md.

Usage:
    repro_analyze.py DUMP.gbc [--ref CLEAN.gb] [--sav save.sav]
    repro_analyze.py DUMP.gbc --depatch PORTABLE.gbc
"""

import argparse
import sys
import zlib

BANK = 0x4000

# ld a,$0A / ld [$0000],a -- the stock MBC SRAM unlock, 5 bytes.
SRAM_ENABLE = bytes((0x3E, 0x0A, 0xEA, 0x00, 0x00))

# NOR flash command-cycle addresses, little-endian as they appear in an
# `ld hl,nn` / `ld [nn],a` immediate. A save handler that talks to flash has to
# name these; stock game code has no reason to.
FLASH_ADDRS = {
    0x0AAA: "unlock cycle 1 (byte mode)",
    0x0555: "unlock cycle 2 (byte mode)",
    0x5555: "unlock cycle 1 (word mode)",
    0x2AAA: "unlock cycle 2 (word mode)",
}
FLASH_CMDS = {0xAA: "unlock", 0x55: "unlock", 0xA0: "program", 0x30: "sector erase",
              0x80: "erase setup", 0x90: "autoselect", 0xF0: "reset", 0x10: "chip erase"}

GB_CHARS = {}
for i in range(26):
    GB_CHARS[0x80 + i] = chr(ord("A") + i)
    GB_CHARS[0xA0 + i] = chr(ord("a") + i)
for i in range(10):
    GB_CHARS[0xF6 + i] = chr(ord("0") + i)
GB_CHARS[0x7F] = " "
GB_CHARS[0x50] = ""
del i   # the table builders above leak `i` into module scope; don't shadow it


def bank_of(off):
    return off // BANK


def addr_of(off):
    """Cartridge address a ROM file offset is seen at, once its bank is paged in."""
    return off if off < BANK else BANK + (off % BANK)


def loc(off):
    return "0x%06X (bank %d, $%04X)" % (off, bank_of(off), addr_of(off))


def hexdump(data, off, n=32):
    return " ".join("%02X" % b for b in data[off:off + n])


# ---------------------------------------------------------------- header ----

CART_TYPES = {
    0x00: "ROM ONLY", 0x01: "MBC1", 0x02: "MBC1+RAM", 0x03: "MBC1+RAM+BATTERY",
    0x0F: "MBC3+TIMER+BATTERY", 0x10: "MBC3+TIMER+RAM+BATTERY", 0x11: "MBC3",
    0x12: "MBC3+RAM", 0x13: "MBC3+RAM+BATTERY", 0x19: "MBC5", 0x1A: "MBC5+RAM",
    0x1B: "MBC5+RAM+BATTERY", 0x1C: "MBC5+RUMBLE", 0x1D: "MBC5+RUMBLE+RAM",
    0x1E: "MBC5+RUMBLE+RAM+BATTERY", 0x22: "MBC7",
}
RAM_SIZES = {0x00: 0, 0x01: 2048, 0x02: 8192, 0x03: 32768, 0x04: 131072, 0x05: 65536}


def report_header(rom):
    print("== header ==")
    title = rom[0x134:0x143].split(b"\x00")[0]
    cgb = rom[0x143]
    if cgb in (0x80, 0xC0):
        title = rom[0x134:0x13F].split(b"\x00")[0]
    ctype = rom[0x147]
    rom_code, ram_code = rom[0x148], rom[0x149]
    print("  title       %s" % title.decode("ascii", "replace"))
    print("  cart type   0x%02X (%s)" % (ctype, CART_TYPES.get(ctype, "?")))
    print("  rom size    code 0x%02X = %d KB   (file is %d KB)"
          % (rom_code, (32 << rom_code) if rom_code <= 8 else 0, len(rom) // 1024))
    print("  ram size    code 0x%02X = %d bytes" % (ram_code, RAM_SIZES.get(ram_code, -1)))

    hdr = (-sum(rom[0x134:0x14D]) - 25) & 0xFF
    print("  hdr cksum   0x%02X stored, 0x%02X computed -- %s"
          % (rom[0x14D], hdr, "MATCH" if hdr == rom[0x14D] else "MISMATCH"))

    glob = (sum(rom) - rom[0x14E] - rom[0x14F]) & 0xFFFF
    stored = (rom[0x14E] << 8) | rom[0x14F]
    print("  global      0x%04X stored, 0x%04X computed -- %s"
          % (stored, glob, "MATCH" if glob == stored else "MISMATCH (normal on a repro)"))

    entry = rom[0x100:0x104]
    print("  entry       %s" % " ".join("%02X" % b for b in entry), end="")
    if entry == bytes((0x00, 0xC3, 0x50, 0x01)):
        print("  = nop; jp $0150  (stock)")
    elif entry[1] == 0xC3:
        tgt = entry[2] | (entry[3] << 8)
        print("  = nop; jp $%04X  <-- REDIRECTED, stock is $0150" % tgt)
        print("      target bytes: %s" % hexdump(rom, tgt))
    else:
        print("  <-- not the stock jp idiom")
    print()


# ------------------------------------------------------- patch detection ----

def find_all(hay, needle):
    out, i = [], hay.find(needle)
    while i >= 0:
        out.append(i)
        i = hay.find(needle, i + 1)
    return out


def scan_sram_enable(rom):
    """Census the stock unlock idiom and the nop/call shape that replaces it."""
    print("== SRAM-enable sites ==")
    stock = find_all(rom, SRAM_ENABLE)
    print("  stock `ld a,$0A / ld [$0000],a` : %d site(s)" % len(stock))
    for off in stock:
        print("      %s" % loc(off))

    # The replacement is byte-for-byte the same length: nop / call nn / nop.
    hits = []
    for off in range(len(rom) - 5):
        if rom[off] == 0x00 and rom[off + 1] == 0xCD and rom[off + 4] == 0x00:
            tgt = rom[off + 2] | (rom[off + 3] << 8)
            # An injected handler is called into the cart address space; ignore
            # calls into RAM/HRAM, which are ordinary (if rare) game code.
            if not 0x0000 <= tgt < 0x8000:
                continue
            # A call FROM bank 0 INTO the banked window is unresolvable -- which
            # bank is paged in is a runtime fact, and resolve() would guess this
            # bank, i.e. bank 0, landing somewhere in $0000-$3FFF that has
            # nothing to do with the callee. Never patch on a guess.
            #
            # This is not hypothetical. De-patching writes `00 00 00` over the
            # mirror's calls, and on the Pokemon Red repro those NOPs sit next
            # to `CD 19 00 / CD 00 6n`, MANUFACTURING six `00 CD 00 6n 00`
            # shapes in bank 0. One of them, $6500, mis-resolved to 0x002500 --
            # which really does hold an SRAM unlock -- and a second de-patch pass
            # "restored" 4 bytes over live game code. Caught by re-running the
            # tool on its own output; keep doing that.
            if bank_of(off) == 0 and tgt >= BANK:
                continue
            hits.append((off, tgt))
    print("  `nop / call nn / nop` shape     : %d site(s)" % len(hits))
    return stock, hits


def resolve(rom, off, tgt):
    """File offset a call target resolves to, assuming the bank it was called from."""
    if tgt < BANK:
        return tgt
    return bank_of(off) * BANK + (tgt - BANK)


def scan_flash_code(rom):
    """Find code that names NOR flash command addresses -- the save handler."""
    print("== flash command-sequence signatures ==")
    found = {}
    for a, what in FLASH_ADDRS.items():
        lo, hi = a & 0xFF, a >> 8
        for off in range(len(rom) - 2):
            # ld hl,nn (0x21) / ld [nn],a (0xEA) / ld de,nn (0x11) / ld bc,nn (0x01)
            if rom[off] in (0x21, 0xEA, 0x11, 0x01) and rom[off + 1] == lo and rom[off + 2] == hi:
                found.setdefault(bank_of(off), []).append((off, a, what, rom[off]))
    if not found:
        print("  none -- no code in this ROM writes to a flash command address.")
        print("  (so if saving hangs, the cause is NOT a flash save handler)")
        print()
        return found
    for bank in sorted(found):
        print("  bank %d:" % bank)
        for off, a, what, op in found[bank][:12]:
            print("      %s  $%04X  %s" % (loc(off), a, what))
        if len(found[bank]) > 12:
            print("      ... %d more in this bank" % (len(found[bank]) - 12))
    print()
    return found


def scan_restore_stub(rom):
    """Find a batteryless repro's SRAM<->flash copier and where it keeps the save.

    A cart with no battery has to reload SRAM from flash at boot. The copier is
    always the same shape -- point hl at a ROM window, de at $A000, bc at the
    bank size, then a copy loop -- and the ROM bank written just before it is
    the flash address the save actually lives at. That bank is inside the ROM
    dump, so finding it recovers the save from a dump of the cartridge.
    """
    print("== batteryless save copier ==")
    # ld hl,<src> / ld de,$A000 / ld bc,<len>   (SRAM is the destination)
    hits = []
    for off in range(len(rom) - 9):
        if (rom[off] == 0x21 and rom[off + 3] == 0x11 and rom[off + 4] == 0x00
                and rom[off + 5] == 0xA0 and rom[off + 6] == 0x01):
            src = rom[off + 1] | (rom[off + 2] << 8)
            ln = rom[off + 7] | (rom[off + 8] << 8)
            if src >= 0x4000 and ln in (0x2000, 0x1000, 0x4000):
                hits.append((off, src, ln))
    if not hits:
        print("  none -- nothing in this ROM copies a ROM window into cart SRAM.")
        print()
        return []

    banks = []
    for off, src, ln in hits:
        # The ROM bank register write (ld a,n / ld [$2000|$2100],a) sits just
        # above the copy setup; walk back a short way to find the bank number.
        # ld a,<bank> ... ld [$2000|$2100],a -- the two are usually separated by
        # an `ldh [$FFB8],a` shadow-copy, so allow a few bytes between them.
        bank = None
        for back in range(off - 2, max(0, off - 32), -1):
            if rom[back] != 0x3E:
                continue
            tail = rom[back + 2:back + 12]
            if (bytes((0xEA, 0x00, 0x20)) in tail) or (bytes((0xEA, 0x00, 0x21)) in tail):
                bank = rom[back + 1]
                break
        src_off = (bank * BANK + (src - BANK)) if bank is not None else None
        banks.append((off, src, ln, bank, src_off))
        print("  copier at %s: ROM $%04X -> SRAM $A000, %d bytes" % (loc(off), src, ln))
        if src_off is None:
            print("      could not resolve the ROM bank for this one")
        else:
            print("      source = ROM bank 0x%02X, file offset 0x%06X" % (bank, src_off))
    print()
    return banks


def extract_save(rom, banks, out_path):
    """Rebuild the .sav the cart keeps in flash, in SRAM-bank order."""
    # The copier is usually duplicated (one copy per injected bank), so take
    # each source region once, in the order the first copy walks them -- that
    # order IS the SRAM bank order.
    parts, seen = [], set()
    for b in banks:
        if b[4] is None or b[4] in seen:
            continue
        seen.add(b[4])
        parts.append(b)
    if not parts:
        print("  no resolvable source banks -- cannot extract")
        return None
    sav = bytearray()
    for _, _, ln, _bank, src_off in parts:
        sav += rom[src_off:src_off + ln]
    with open(out_path, "wb") as fh:
        fh.write(bytes(sav))
    print("== extracted save ==")
    print("  wrote %d bytes to %s" % (len(sav), out_path))
    analyse_sav(bytes(sav))
    return bytes(sav)


def describe_handler(rom, off, tgt):
    """Print the injected handler a patched site calls, and score how flash-y it is."""
    dst = resolve(rom, off, tgt)
    if dst + 64 > len(rom):
        return 0
    body = rom[dst:dst + 256]
    score = 0
    notes = []
    if body[0] == 0xF3:
        score += 1
        notes.append("starts with `di` (interrupts off -- a hardware sequence)")
    for a, what in FLASH_ADDRS.items():
        lo, hi = a & 0xFF, a >> 8
        for i in range(len(body) - 2):
            if body[i] in (0x21, 0xEA, 0x11, 0x01) and body[i + 1] == lo and body[i + 2] == hi:
                score += 3
                notes.append("writes flash address $%04X (%s)" % (a, what))
                break
    cmds = [c for c in (0xAA, 0x55, 0xA0, 0x30) if bytes((0x3E, c)) in body or bytes((0x36, c)) in body]
    if len(cmds) >= 2:
        score += 2
        notes.append("loads flash command bytes %s" % ", ".join("$%02X" % c for c in cmds))

    # The giveaway, and on the Pokemon Red repro the ONLY one that fires: the
    # handler performs the very SRAM unlock it displaced. That is structurally
    # necessary -- the patch overwrote `ld a,$0A / ld [$0000],a`, so the game
    # still needs it done, and the handler is now the only place left to do it.
    # Nothing else about the handler has to look flash-like: Red's drives the
    # chip indirectly, through a mirror routine in bank 0, so its first 256
    # bytes contain no flash address and no command byte at all. Measured: 1 hit
    # on the Red repro, 0 on clean Red, 0 on both Yellows.
    if SRAM_ENABLE in body:
        score += 4
        notes.append("performs the SRAM unlock it replaced -- this is the displaced opcode")
    print("      handler at %s" % loc(dst))
    print("        %s" % hexdump(rom, dst, 32))
    for n in notes:
        print("        - %s" % n)
    if not notes:
        print("        - nothing flash-like in the first 256 bytes")
    return score


# -------------------------------------------------------------- de-patch ----
#
# Turning a dump into something other emulators will run.
#
# Nothing emulates this cartridge. OpenEmu runs GB/GBC on Gambatte, which has no
# unlicensed or flash mapper support at all; SameBoy has none either; hhugboy
# covers unlicensed MAPPERS (Sintax, BBD, Li Cheng) but not batteryless flash;
# and the GBX footer cannot even describe the hardware -- its flags are
# battery/rumble/timer and none of its mapper codes is "flash". So the choice is
# not "patch the file or model the chip", it is "patch the file or nothing".
#
# Three things can be wrong, and a given cart has one family or the other:
#
#   A. the SRAM unlock was OVERWRITTEN by a call to a flash handler (Pokemon Red
#      repro). Restoring the five stock bytes is an exact repair -- the original
#      opcodes are known, so no reference ROM is needed.
#   B. a boot stub copies the save out of flash INTO SRAM at power-on. Under
#      emulation it reads erased 0xFF and wipes the .sav that was just loaded,
#      every single launch.
#   C. the save MIRROR writes SRAM back to flash after each save, then polls a
#      status that never changes -- the freeze.
#
# B and C are neutered rather than repaired: there is nothing to restore to,
# because the patcher injected them into space the original ROM left empty.

def block_has_save_copier(blk):
    """Does this block hold a ROM-window -> cart-SRAM copy trio?

    The same shape scan_restore_stub() looks for, over a BOUNDED window rather
    than the whole image, so it can be used to prove that a specific call target
    is the boot copier. Mirrors repro_has_save_copier() in sd.h.
    """
    for off in range(max(0, len(blk) - 9)):
        if (blk[off] == 0x21 and blk[off + 3] == 0x11 and blk[off + 4] == 0x00
                and blk[off + 5] == 0xA0 and blk[off + 6] == 0x01):
            src = blk[off + 1] | (blk[off + 2] << 8)
            ln = blk[off + 7] | (blk[off + 8] << 8)
            if src >= BANK and ln in (0x2000, 0x1000, 0x4000):
                return True
    return False


def find_boot_restore(rom):
    """Locate the boot stub's call to the save copier -- failure mode B.

    TWO SHAPES, and only the first existed until the Pokemon Red repro was
    re-examined on 2026-09-22.

      1. The copier is installed in WRAM and called there ($C000-$DFFF). This is
         the Yellow repro, and it is the shape that was validated on hardware.
      2. THE COPIER IS NOT IN WRAM AT ALL. Red's runs straight out of ROM bank
         0x30: the stub does `ld a,$30 / ld [$2000],a / call $7C00`. A rule that
         only looked into WRAM walked past it, so a de-patched Red dump kept its
         boot restore and copied the cart's blank flash save region over cart
         SRAM on every launch, wiping the .sav the emulator had just loaded.
         Saving looked like it worked and a relaunch showed no save -- the
         failure mode flashcartdb describes, arrived at from the other end.

    A ROM-bank select must come FIRST: the two together make a trampoline, and
    either alone is too common to patch a ROM on. For shape 2 the bank select is
    also what makes the target RESOLVABLE, and this is the only place in the
    whole tool where a call from bank 0 into $4000-$7FFF may be resolved -- the
    stub pages the bank in three bytes earlier, so which bank is mapped is a
    static fact here and a runtime fact everywhere else (see depatch()'s guard).
    Even then the target has to PROVE itself by holding a ROM->SRAM copy trio;
    a bank select followed by a call is not, on its own, evidence of anything.

    The scan STOPS at the stub's terminating jp/ret -- without that bound a
    fixed-size window runs off the end of the stub into whatever the patcher put
    next, which on the Pokemon Yellow repro is the save mirror. That bound is
    also what makes this idempotent.
    """
    if len(rom) < 0x8000 or rom[0x100] != 0x00 or rom[0x101] != 0xC3:
        return None
    stub = rom[0x102] | (rom[0x103] << 8)
    if stub >= BANK:
        return None
    end = min(stub + 0x40, len(rom))
    banked = False
    bank = None        # the bank `ld [$2000],a` last committed, if we saw it set
    pending = None     # the operand of the last `ld a,n`
    i = stub
    while i + 2 < end:
        if rom[i] in (0xC3, 0xC9):
            break
        if rom[i] == 0x3E:
            pending = rom[i + 1]
            i += 2                      # skip the operand: an immediate that
            continue                    # reads as 0xCD is not a call
        if rom[i] == 0xEA and rom[i + 1] == 0x00 and rom[i + 2] in (0x20, 0x21):
            banked = True
            if pending is not None:
                bank = pending
        elif banked and rom[i] == 0xCD:
            tgt = rom[i + 1] | (rom[i + 2] << 8)
            if 0xC000 <= tgt < 0xE000:
                return (i, tgt)         # shape 1: the WRAM-resident copier
            if bank is not None and BANK <= tgt < 0x8000:
                dst = bank * BANK + (tgt - BANK)
                # BOUND THE WINDOW AT THE ROUTINE'S OWN ret/jp. A flat 256 bytes
                # runs off the end of the called routine into whatever the
                # patcher put next in that bank -- and on the Yellow repro what
                # comes next IS the real copier, so an unbounded window matched
                # `call $7C00` (the harmless WRAM installer, 26 bytes ending in
                # C9) instead of the `call $C000` three bytes later that is the
                # actual boot restore. Patching that would have neutered the
                # install and left the restore live. Exactly the overrun that
                # bit the stub scan once already; same fix.
                end2 = dst
                while end2 < min(dst + 256, len(rom)) and rom[end2] not in (0xC9, 0xC3):
                    end2 += 1
                if dst < len(rom) and block_has_save_copier(rom[dst:end2]):
                    return (i, tgt)     # shape 2: the copier in the paged bank
        i += 1
    return None


def block_is_flashy(blk):
    """Does this block of bytes drive a NOR flash chip?"""
    addrs = 0
    for i in range(len(blk) - 2):
        if blk[i] in (0x21, 0xEA, 0x11, 0x01):
            a = blk[i + 1] | (blk[i + 2] << 8)
            if a in FLASH_ADDRS:
                addrs += 1
    cmds = len({c for c in (0xAA, 0x55, 0xA0, 0x30, 0x80, 0xF0)
                if bytes((0x3E, c)) in blk})
    return addrs, cmds, (addrs >= 1 or cmds >= 2)


def proven_wram_drivers(rom):
    """WRAM addresses that injected code demonstrably installs a FLASH driver at.

    This is the discriminator the mirror patch rests on, and it is this
    elaborate because every cheaper rule was measured and found wanting on the
    Pokemon Yellow repro:

      - sweep bank 0 for `call` into $C000-$DFFF: 17 hits on the repro, but 10
        on the CLEAN ROM too -- operand bytes that happen to read as 0xCD, plus
        a couple of real game calls into WRAM.
      - anchor on the mirror's prologue `ldh a,[$FFB8] / push af`: that is the
        stock bank-save idiom, 51 occurrences in clean Pokemon Yellow.
      - trust the bank: banks that carry NOR command addresses include banks 6
        and 14 of the CLEAN ROM. Flash-looking immediates are not rare.
      - the copy trio below, on its own: 42 in the repro, 36 in the clean ROM.
        The game copies routines into WRAM constantly.

    So do not pattern-match the call site, and do not trust any single trait.
    Prove the TARGET, by what gets installed there. A flash driver has to be
    copied into WRAM before it can run -- a NOR part cannot be read while it is
    being programmed, which is the whole reason these carts run their driver
    from RAM. That copy looks like
        ld hl,$DF20 / ld de,$6800 / ld bc,$005C   then ld a,[de] / ld [hl],a
    i.e. a WRAM destination, a source in the banked ROM window, and a length.
    Follow the source, and ask whether the bytes being installed drive flash.

    Measured: 6 proven targets in the repro (all $DF20), ZERO in clean Pokemon
    Yellow. Ordinary game code does not copy NOR unlock sequences into RAM.
    """
    out = {}
    for off in range(len(rom) - 9):
        if rom[off] != 0x21 or rom[off + 3] != 0x11 or rom[off + 6] != 0x01:
            continue
        hl = rom[off + 1] | (rom[off + 2] << 8)
        de = rom[off + 4] | (rom[off + 5] << 8)
        ln = rom[off + 7] | (rom[off + 8] << 8)
        if not 1 <= ln <= 0x2000:
            continue
        # Either register can hold the destination; the copy loop decides, and
        # both orders appear in the wild.
        for dst, src in ((hl, de), (de, hl)):
            if not (0xC000 <= dst < 0xE000 and BANK <= src < 0x8000):
                continue
            src_off = bank_of(off) * BANK + (src - BANK)
            if src_off + ln > len(rom):
                continue
            if block_is_flashy(rom[src_off:src_off + ln])[2]:
                out.setdefault(dst, []).append((off, src_off, ln))
    return out


def find_driver_calls(rom, drivers):
    """Every call to a proven flash driver, in ANY bank -- failure modes B and C.

    The whole ROM, not just bank 0, and that is not belt-and-braces -- a bank 0
    sweep alone leaves the cart still hanging. On the Pokemon Yellow repro the
    bank 0 mirror calls five per-step routines in bank 0x40, and four of them
    ($6200-$6500) are pure installers: push, copy 92 bytes into $DF20, pop, ret.
    But $6100 is not. It reads

        $6100  push af/hl/de/bc
               call $6120        ; install the first step's driver
               call $DF20        ; <-- AND RUN IT, from inside bank 0x40
               ld hl,$DF20 ...   ; install the next step for the caller

    so neutering only the bank 0 call sites leaves that one reachable, and the
    first flash step still runs and still polls a status that never comes. Every
    call to a proven driver is a flash operation by definition, and under
    emulation every one of them either hangs or does nothing, so all of them go.
    """
    hits = []
    for off in range(len(rom) - 2):
        if rom[off] != 0xCD:
            continue
        tgt = rom[off + 1] | (rom[off + 2] << 8)
        if tgt in drivers:
            hits.append((off, tgt))
    return hits


def depatch(rom, suspects, banks, out_path):
    """Write a copy of the dump that saves like an ordinary battery-backed cart."""
    print("== de-patch ==")

    # The gate. A dump is only patchable once it has been IDENTIFIED as a
    # patched repro -- every rule below is safe in that context and reckless
    # outside it. `suspects` is family A (a flash handler wired into the SRAM
    # unlock); a boot stub or a proven flash driver, paired with a save copier,
    # is family B/C.
    #
    # Note the third arm: an ALREADY de-patched image has no boot call left, so
    # `boot` is None -- but its copier and its driver installers are untouched,
    # so it still identifies, falls through to "nothing to do", and gets an
    # accurate message instead of being called a clean ROM.
    boot = find_boot_restore(rom)
    drivers = proven_wram_drivers(rom)
    if not suspects and not (banks and (boot or drivers)):
        print("  REFUSED -- this ROM does not look like a patched repro.")
        print("  Nothing here matches an overwritten SRAM unlock, or a boot stub")
        print("  or proven flash driver paired with a flash-to-SRAM copier, and")
        print("  patching a ROM on a weaker signature than that is how a good")
        print("  dump gets corrupted.")
        print()
        return None

    img = bytearray(rom)
    edits = []      # (offset, original bytes, new bytes, why)

    # -- family A: restore the SRAM unlock the patcher overwrote --------------
    # An exact repair. `ld a,$0A / ld [$0000],a` is five bytes and the patch is
    # five bytes, so the original is known without a reference ROM.
    for off, tgt, _score in suspects:
        edits.append((off, bytes(img[off:off + 5]), SRAM_ENABLE,
                      "SRAM unlock restored (was a call to the flash handler $%04X)" % tgt))

    # -- families B and C: neuter the calls into the WRAM flash driver --------
    if drivers:
        print("  proven WRAM flash drivers (a flash routine is copied to each):")
        for tgt in sorted(drivers):
            print("      $%04X  installed %d time(s), e.g. %s copies %d bytes from %s"
                  % (tgt, len(drivers[tgt]), loc(drivers[tgt][0][0]),
                     drivers[tgt][0][2], loc(drivers[tgt][0][1])))
    calls = find_driver_calls(img, drivers)
    for off, tgt in calls:
        if boot and off == boot[0]:
            why = "boot restore -- this is what wipes the .sav at launch"
        elif off < BANK:
            why = "save mirror -- this is what freezes on save"
        else:
            why = "flash step invoked from inside the injected firmware"
        edits.append((off, bytes(img[off:off + 3]), b"\x00\x00\x00",
                      "%s (was call $%04X)" % (why, tgt)))

    # The hardware-validated bounded stub scan is the authority on the boot
    # call. If the driver rule somehow missed it, take it anyway.
    if boot and not any(e[0] == boot[0] for e in edits):
        edits.append((boot[0], bytes(img[boot[0]:boot[0] + 3]), b"\x00\x00\x00",
                      "boot restore -- this is what wipes the .sav at launch "
                      "(was call $%04X)" % boot[1]))

    edits.sort()
    if not edits:
        print("  nothing to do -- no injected hook is left in this image.")
        print("  (a second run over an already de-patched file lands here)")
        print()
        return None

    changed = 0
    for off, old, new, why in edits:
        img[off:off + len(new)] = new
        changed += sum(1 for a, b in zip(old, new) if a != b)
        print("  %s  %s -> %s" % (loc(off), hexdump(old, 0, len(old)), hexdump(new, 0, len(new))))
        print("      %s" % why)

    # The header checksum covers $0134-$014C only, so no edit above can reach
    # it -- but the DMG boot ROM locks up on a bad one, so verify rather than
    # assume. (The global checksum at $014E is not checked by any hardware.)
    hdr = (-sum(img[0x134:0x14D]) - 25) & 0xFF
    if hdr != img[0x14D]:
        print("  *** header checksum broke (0x%02X stored, 0x%02X computed) -- NOT WRITING"
              % (img[0x14D], hdr))
        print()
        return None

    with open(out_path, "wb") as fh:
        fh.write(bytes(img))

    print()
    print("  wrote %s" % out_path)
    print("  %d edit(s), %d byte(s) changed out of %d" % (len(edits), changed, len(img)))
    print("  source crc32 0x%08X -> patched crc32 0x%08X"
          % (zlib.crc32(rom) & 0xFFFFFFFF, zlib.crc32(bytes(img)) & 0xFFFFFFFF))
    print()
    print("  The input file was not modified. Keep it: on a repro its CRC32 is")
    print("  the cartridge's only identity, and this patched copy must never be")
    print("  flashed back to a cart -- with the mirror dead, a batteryless cart")
    print("  would keep no save at all.")
    print()
    return bytes(img)


# --------------------------------------------------------------- diffing ----

def diff_against(rom, ref):
    print("== diff against reference ROM ==")
    print("  dump %d KB, reference %d KB" % (len(rom) // 1024, len(ref) // 1024))
    n = min(len(rom), len(ref))
    runs, start = [], None
    for i in range(n):
        if rom[i] != ref[i]:
            if start is None:
                start = i
        elif start is not None:
            runs.append((start, i))
            start = None
    if start is not None:
        runs.append((start, n))

    # Padding banks that are 0x00 in a real ROM and 0xFF erased flash in a repro
    # are not patches; separate them so the real edits are visible.
    real, padding = [], 0
    for s, e in runs:
        if all(b == 0xFF for b in rom[s:e]) and all(b == 0x00 for b in ref[s:e]) and e - s > 256:
            padding += e - s
            continue
        real.append((s, e))

    print("  %d differing run(s); %d KB of that is erased-flash padding" % (len(runs), padding // 1024))
    if len(rom) > len(ref):
        print("  dump is %d KB larger than the reference (repro over-sized header/die)"
              % ((len(rom) - len(ref)) // 1024))
    print()
    for s, e in real:
        print("  %s  %d byte(s)" % (loc(s), e - s))
        print("      ref : %s" % hexdump(ref, s, min(e - s, 24)))
        print("      dump: %s" % hexdump(rom, s, min(e - s, 24)))
        if ref[s:s + len(SRAM_ENABLE)] == SRAM_ENABLE or SRAM_ENABLE in ref[max(0, s - 4):e + 4]:
            print("      *** THIS IS THE SRAM UNLOCK, OVERWRITTEN -- the save freeze ***")
        print()
    return real


# ------------------------------------------------------------------ save ----

def gb_text(raw):
    out = []
    for b in raw:
        if b == 0x50:
            break
        out.append(GB_CHARS.get(b, "?"))
    return "".join(out)


def analyse_sav(sav):
    print("== save file ==")
    print("  %d bytes (%d KB)" % (len(sav), len(sav) // 1024))

    hist = {}
    for b in sav:
        hist[b] = hist.get(b, 0) + 1
    top = sorted(hist.items(), key=lambda kv: -kv[1])[:3]
    print("  most common bytes: %s"
          % ", ".join("0x%02X x%d (%.1f%%)" % (b, c, 100.0 * c / len(sav)) for b, c in top))
    if top[0][1] > 0.98 * len(sav):
        print("  *** the file is essentially uniform -- there is NO save in this SRAM ***")
        print("      A batteryless repro keeps the real save in its flash chip, so its")
        print("      SRAM comes up blank/noise at power-on. The dumper is not at fault.")
        print()
        return False

    if len(sav) < 0x3524:
        print("  too small for a Gen 1 main-save block; skipping the Pokemon checks")
        print()
        return None

    # pokered/pokeyellow: sMainData $A598..$B522 in SRAM bank 1, checksum at $B523.
    lo, hi = 0x2598, 0x3523
    total = sum(sav[lo:hi]) & 0xFF
    want = (~total) & 0xFF
    got = sav[hi]
    print("  Gen 1 main checksum: stored 0x%02X, computed 0x%02X -- %s"
          % (got, want, "VALID SAVE" if got == want else "INVALID"))
    print("  player name bytes  : %s  -> %r"
          % (hexdump(sav, lo, 11), gb_text(sav[lo:lo + 11])))
    ok = got == want
    if not ok:
        print("      An invalid checksum here means the game would show 'the file data is")
        print("      destroyed' -- i.e. this SRAM never held a completed save.")
    print()
    return ok


# ------------------------------------------------------------------ main ----

def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("dump", help="the dumped ROM (.gb/.gbc)")
    ap.add_argument("--ref", help="a known-good ROM of the same game, for an exact diff")
    ap.add_argument("--sav", help="the dumped save file, checked for real content")
    ap.add_argument("--extract-save", metavar="OUT",
                    help="recover the save the cart keeps in flash and write it here")
    ap.add_argument("--depatch", metavar="OUT",
                    help="write a portable copy with the injected save hooks neutered, "
                         "so the ROM saves to an ordinary .sav in any emulator")
    args = ap.parse_args()

    rom = open(args.dump, "rb").read()
    print("### %s\n" % args.dump)
    report_header(rom)

    stock, shapes = scan_sram_enable(rom)
    suspects = []
    for off, tgt in shapes:
        score = describe_handler(rom, off, tgt)
        if score >= 3:
            suspects.append((off, tgt, score))
        print()
    if suspects:
        print("  PATCHED SAVE HANDLER(S) FOUND:")
        for off, tgt, score in suspects:
            print("      call site %s -> $%04X (confidence %d)" % (loc(off), tgt, score))
    elif shapes:
        print("  No call site resolves to flash-driving code. The nop/call shapes above")
        print("  are probably ordinary game code; a reference diff would settle it.")
    print()

    flash = scan_flash_code(rom)
    banks = scan_restore_stub(rom)
    redirected = rom[0x100:0x104] != bytes((0x00, 0xC3, 0x50, 0x01))

    if args.ref:
        diff_against(rom, open(args.ref, "rb").read())

    sav_ok = analyse_sav(open(args.sav, "rb").read()) if args.sav else None

    if args.extract_save:
        extract_save(rom, banks, args.extract_save)

    if args.depatch:
        depatch(rom, suspects, banks, args.depatch)

    print("== verdict ==")
    if suspects:
        print("  SAVE-OPCODE PATCH. The cartridge's SRAM unlock was replaced by a call")
        print("  to a handler that drives the cart's flash. Saving cannot work under")
        print("  emulation until the ROM is de-patched or the flash chip is modelled.")
    elif banks and (flash or redirected):
        print("  BATTERYLESS REPRO. The game still saves to SRAM normally (the stock")
        print("  unlock is intact), but the cart has no battery: injected code mirrors")
        print("  SRAM to flash on save and copies it back at boot.")
        print("  Consequences, in order of how much they matter:")
        print("    1. The save dumped off this cart's SRAM is meaningless -- it is")
        print("       whatever the unpowered cells came up as. The REAL save is in the")
        print("       ROM dump, in the banks listed above (--extract-save recovers it).")
        print("    2. Writing a save back to the cart's SRAM will not stick: the boot")
        print("       copier overwrites it from flash on the next power-up.")
        print("    3. In an emulator the game saves correctly to SRAM; the freeze, if")
        print("       any, is the flash mirror afterwards, not the save itself.")
    elif not stock:
        print("  No stock SRAM unlock anywhere in this ROM, and no flash handler found.")
        print("  Something else is going on -- run again with --ref.")
    else:
        print("  The stock SRAM unlock is present and no flash save handler was found.")
        print("  If saving still fails, look past the ROM: the save file, the cart RAM")
        print("  size in the header, or the emulator's own SRAM path.")
    if sav_ok is False:
        print("  NOTE: the .sav passed in does not contain a valid save.")
    return 0


if __name__ == "__main__":
    sys.exit(main())

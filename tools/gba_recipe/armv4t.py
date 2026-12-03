"""ARMv4T (ARM7TDMI) control-flow classifier for ARM and Thumb instructions.

It answers one question per instruction: how does it change the PC? It is not a
disassembler. The kinds:

  seq      falls through only
  b        direct branch, no fall-through          (target)
  bcond    direct conditional branch, falls through (target)
  bl       direct call, returns to the next instruction (target)
  bl_hi    Thumb BL prefix half (the instruction is 4 bytes; decode the pair)
  swi      BIOS call (HLE on our side), falls through
  ret      indirect jump through LR or a popped PC (bx lr, pop {pc}, ldm ..., {pc})
  ind      any other indirect PC write (bx rN, mov pc rN, ldr pc, add pc ...)
  exc_ret  exception return (subs pc, lr, #4 / movs pc, lr / ldm ..^)
  undef    not a valid ARMv4T encoding (data decoded as code?)
"""


def _sx(v, bits):
    return v - (1 << bits) if v & (1 << (bits - 1)) else v


def thumb(addr, hw, hw2=None):
    """Classify the Thumb instruction `hw` at `addr` (hw2 = the next halfword, for BL)."""
    top5 = hw >> 11
    if hw >> 13 == 0b000 or hw >> 13 == 0b001 or hw >> 10 == 0b010000:
        return "seq", None
    if hw >> 10 == 0b010001:  # hi-register ops / BX
        op = (hw >> 8) & 3
        rd = (hw & 7) | ((hw >> 4) & 8)
        rs = (hw >> 3) & 0xF
        if op == 3:
            if hw & 0x80:  # BLX (v5): undefined on v4T
                return "undef", None
            return ("ret" if rs == 14 else "ind"), None
        if op in (0, 2) and rd == 15:
            return "ind", None
        return "seq", None
    if top5 == 0b01001 or hw >> 12 in (0b0101, 0b0110, 0b0111, 0b1000, 0b1001, 0b1010, 0b1100):
        return "seq", None
    if hw >> 12 == 0b1011:
        if (hw >> 8) == 0b10110000:  # add/sub sp, #imm
            return "seq", None
        if (hw >> 9) & 0b11 == 0b10:  # push/pop
            if hw & (1 << 11) and hw & (1 << 8):
                return "ret", None
            return "seq", None
        return "undef", None
    if hw >> 12 == 0b1101:
        cond = (hw >> 8) & 0xF
        if cond == 0xF:
            return "swi", hw & 0xFF
        if cond == 0xE:
            return "undef", None
        return "bcond", addr + 4 + _sx(hw & 0xFF, 8) * 2
    if top5 == 0b11100:
        return "b", addr + 4 + _sx(hw & 0x7FF, 11) * 2
    if top5 == 0b11110:
        if hw2 is None or hw2 >> 11 != 0b11111:
            return "undef", None
        off = (_sx(hw & 0x7FF, 11) << 12) | ((hw2 & 0x7FF) << 1)
        return "bl", (addr + 4 + off) & 0xFFFFFFFF
    if top5 == 0b11111:
        return "bl_lo", None  # second half of a BL; only valid after the prefix
    return "undef", None  # 11101 = BLX suffix (v5)


def is_pop_bx_return(prev_hw, hw):
    """True for agbcc's Thumb return idiom: pop {rN} (rN alone) then bx rN."""
    if prev_hw is None or (hw & 0xFF87) != 0x4700:
        return False
    rn = (hw >> 3) & 0xF
    return rn < 8 and prev_hw == (0xBC00 | (1 << rn))


def arm_adr(addr, w):
    """Target of ARM 'add/sub rd, pc, #imm' (adr), or None."""
    if (w >> 28) == 0xF or (w & 0x0E000000) != 0x02000000 or (w >> 16) & 0xF != 15:
        return None
    opcode = (w >> 21) & 0xF
    if opcode not in (0b0100, 0b0010) or w & (1 << 20):
        return None
    rot = ((w >> 8) & 0xF) * 2
    imm = w & 0xFF
    imm = ((imm >> rot) | (imm << (32 - rot))) & 0xFFFFFFFF if rot else imm
    base = addr + 8
    return (base + imm if opcode == 0b0100 else base - imm) & 0xFFFFFFFF


def arm(addr, w):
    """Classify the ARM instruction word `w` at `addr`."""
    cond = w >> 28
    if cond == 0xF:
        return "undef", None
    if (w & 0x0FFFFFF0) == 0x012FFF10:  # BX
        rm = w & 0xF
        return ("ret" if rm == 14 else "ind"), None
    if (w >> 25) & 7 == 0b101:
        target = (addr + 8 + _sx(w & 0xFFFFFF, 24) * 4) & 0xFFFFFFFF
        if w & (1 << 24):
            return "bl", target
        return ("b" if cond == 0xE else "bcond"), target
    if (w >> 24) & 0xF == 0xF:
        return "swi", (w >> 16) & 0xFF
    if (w >> 25) & 7 == 0b100:  # LDM/STM
        if w & (1 << 20) and w & (1 << 15):
            if w & (1 << 22):
                return "exc_ret", None
            return "ret", None
        return "seq", None
    if (w >> 26) & 3 == 0b01:  # LDR/STR
        if (w >> 25) & 1 and (w >> 4) & 1:
            return "undef", None
        if w & (1 << 20) and (w >> 12) & 0xF == 15:
            return "ind", None
        return "seq", None
    if (w >> 26) & 3 == 0b00:
        # multiply, swap, halfword transfers and MRS/MSR live in this space too
        if (w & 0x0FC000F0) == 0x00000090 or (w & 0x0F8000F0) == 0x00800090:
            return "seq", None  # MUL/MLA, MULL/MLAL
        if (w & 0x0FB00FF0) == 0x01000090:
            return "seq", None  # SWP
        if (w & 0x0E000090) == 0x00000090 and (w & 0x60):
            if w & (1 << 20) and (w >> 12) & 0xF == 15:
                return "ind", None
            return "seq", None  # LDRH/STRH/LDRSB/LDRSH
        opcode = (w >> 21) & 0xF
        if 8 <= opcode <= 11 and not w & (1 << 20):
            return "seq", None  # MRS/MSR
        if (w >> 12) & 0xF == 15 and not 8 <= opcode <= 11:
            if w & (1 << 20):
                return "exc_ret", None  # movs/subs pc, ... restores CPSR
            rm = w & 0xF
            if opcode == 0b1101 and not w & (1 << 25) and rm == 14 and not (w >> 4) & 0xFF:
                return "ret", None  # mov pc, lr
            return "ind", None
        return "seq", None
    if (w >> 24) & 0xF == 0xE:
        return "seq", None  # coprocessor (none on GBA, but valid encodings)
    return "seq", None

#!/usr/bin/env python3
"""SCE relocations (program headers of type 0x60000000, "SCE_RELA", old-style formats 0/1).

usage: sce_reloc.py <elf> [--check]        stats; --check: apply at the link base, compare with the stored bytes

Entry formats (little-endian bitfields of the first word):
  format 0, long, 12 bytes:  fmt:4 symseg:4 code:8 datseg:4 code2:8 dist2:4 | addend:32 | offset:32
  format 1, short, 8 bytes:  fmt:4 symseg:4 code:8 datseg:4 offset_lo:12   | offset_hi:10 addend:22
P = base[datseg] + offset, S = base[symseg] (symseg 15 = absolute 0), A = addend.
A long entry with code2 != 0 also applies code2 at P + 2*dist2 with the same S and A (MOVW/MOVT pairs).
"""
import struct, sys

ARM_NONE, ARM_ABS32, ARM_REL32, ARM_THM_CALL, ARM_CALL, ARM_JUMP24, ARM_TARGET1 = 0, 2, 3, 10, 28, 29, 38
ARM_V4BX, ARM_TARGET2, ARM_PREL31 = 40, 41, 42
ARM_MOVW_ABS_NC, ARM_MOVT_ABS, ARM_THM_MOVW_ABS_NC, ARM_THM_MOVT_ABS = 43, 44, 47, 48


def segments(d):
    phoff, phnum = struct.unpack_from('<I', d, 28)[0], struct.unpack_from('<H', d, 44)[0]
    return [struct.unpack_from('<8I', d, phoff + 32 * i) for i in range(phnum)]


def parse(d):
    """Yield (code, symseg, datseg, offset, addend) for every relocation in every SCE_RELA segment."""
    for p in segments(d):
        if p[0] != 0x60000000:
            continue
        o, end = p[1], p[1] + p[4]
        while o < end:
            w = struct.unpack_from('<I', d, o)[0]
            fmt, symseg, code, datseg = w & 0xF, (w >> 4) & 0xF, (w >> 8) & 0xFF, (w >> 16) & 0xF
            if fmt == 0:
                code2, dist2 = (w >> 20) & 0xFF, (w >> 28) & 0xF
                addend, offset = struct.unpack_from('<iI', d, o + 4)
                o += 12
                yield code, symseg, datseg, offset, addend
                if code2:
                    yield code2, symseg, datseg, offset + 2 * dist2, addend
            elif fmt == 1:
                w2 = struct.unpack_from('<I', d, o + 4)[0]
                offset = (w >> 20) | (w2 & 0x3FF) << 12
                addend = w2 >> 10
                o += 8
                yield code, symseg, datseg, offset, addend
            else:
                raise ValueError(f'relocation format {fmt} at file offset {o:#x}')


def thm_movw(old, v):
    """Re-encode a Thumb-2 MOVW/MOVT (32-bit, halfwords hw1:hw2 in memory order) with a new imm16."""
    hw1, hw2 = old & 0xFFFF, old >> 16
    hw1 = (hw1 & 0xFBF0) | ((v >> 12) & 0xF) | ((v >> 11) & 1) << 10
    hw2 = (hw2 & 0x8F00) | ((v >> 8) & 7) << 12 | (v & 0xFF)
    return hw1 | hw2 << 16


def arm_movw(old, v):
    return (old & 0xFFF0F000) | ((v >> 12) & 0xF) << 16 | (v & 0xFFF)


def thm_call(old, P, target):
    """Re-encode a Thumb BL/BLX with a new target (BLX when the target is ARM)."""
    hw1, hw2 = old & 0xFFFF, old >> 16
    blx = not (target & 1)
    if blx:
        off = (target & ~3) - ((P + 4) & ~3)
        hw2 &= ~0x1000
    else:
        off = (target & ~1) - (P + 4)
        hw2 |= 0x1000
    s = (off >> 24) & 1
    i1, i2 = (off >> 23) & 1, (off >> 22) & 1
    j1, j2 = (i1 ^ 1) ^ s, (i2 ^ 1) ^ s
    hw1 = (hw1 & 0xF800) | s << 10 | (off >> 12) & 0x3FF
    hw2 = (hw2 & 0xD000) | j1 << 13 | j2 << 11 | (off >> 1) & 0x7FF
    return hw1 | hw2 << 16


def value(code, S, A, P, old):
    """New 32-bit word at P for one relocation, or None if the type is not handled."""
    if code == ARM_NONE or code == ARM_V4BX:
        return old
    if code in (ARM_ABS32, ARM_TARGET1):
        return (S + A) & 0xFFFFFFFF
    if code in (ARM_REL32, ARM_TARGET2):
        return (S + A - P) & 0xFFFFFFFF
    if code == ARM_PREL31:
        return (old & 0x80000000) | ((S + A - P) & 0x7FFFFFFF)
    if code == ARM_THM_MOVW_ABS_NC:
        return thm_movw(old, (S + A) & 0xFFFF)
    if code == ARM_THM_MOVT_ABS:
        return thm_movw(old, ((S + A) >> 16) & 0xFFFF)
    if code == ARM_MOVW_ABS_NC:
        return arm_movw(old, (S + A) & 0xFFFF)
    if code == ARM_MOVT_ABS:
        return arm_movw(old, ((S + A) >> 16) & 0xFFFF)
    if code == ARM_THM_CALL:
        return thm_call(old, P, (S + A) & 0xFFFFFFFF)
    if code in (ARM_CALL, ARM_JUMP24):
        off = ((S + A - P - 8) >> 2) & 0xFFFFFF
        return (old & 0xFF000000) | off
    return None


def relocate(d, bases):
    """Apply every relocation for the given segment load addresses (list indexed by segment number).
    Returns (patched ELF bytes with updated LOAD vaddrs, Counter of codes, list of unhandled)."""
    from collections import Counter
    out = bytearray(d)
    segs = segments(d)
    loads = [p for p in segs if p[0] == 1]
    phoff = struct.unpack_from('<I', d, 28)[0]
    k = 0
    for i, p in enumerate(segs):
        if p[0] == 1:
            struct.pack_into('<I', out, phoff + 32 * i + 8, bases[k])
            k += 1
    codes, bad = Counter(), []
    for code, symseg, datseg, offset, addend in parse(d):
        S = 0 if symseg == 15 else bases[symseg]
        P = bases[datseg] + offset
        fo = loads[datseg][1] + offset
        old = struct.unpack_from('<I', out, fo)[0]
        new = value(code, S, addend, P, old)
        codes[code] += 1
        if new is None:
            bad.append((code, hex(P)))
            continue
        struct.pack_into('<I', out, fo, new)
    return bytes(out), codes, bad


if __name__ == '__main__':
    from collections import Counter
    d = open(sys.argv[1], 'rb').read()
    loads = [p for p in segments(d) if p[0] == 1]
    rel = list(parse(d))
    print(f'{len(rel)} relocations; by type:', dict(Counter(r[0] for r in rel).most_common()))
    print('by (symseg, datseg):', dict(Counter((r[1], r[2]) for r in rel)))
    if '--check' in sys.argv:
        out, codes, bad = relocate(d, [p[2] for p in loads])
        diff = Counter()
        ex = {}
        for code, symseg, datseg, offset, addend in rel:
            fo = loads[datseg][1] + offset
            if out[fo:fo + 4] != d[fo:fo + 4]:
                diff[code] += 1
                ex.setdefault(code, (hex(loads[datseg][2] + offset), d[fo:fo + 4].hex(), out[fo:fo + 4].hex()))
        print('unhandled:', len(bad), bad[:5])
        print('words that differ from the stored image after relocating at the link base:', dict(diff), ex)

#!/usr/bin/env python3
"""Parse and extract app0:disc1/f00001.bin (AHSL shader disk cache, "VSHA") and f00002.bin (GXP pack).

usage: disc1.py <disc1 dir> [--out DIR]     summary; --out writes every GXP as DIR/{f00001,f00002}/<n>.gxp

f00001.bin, the prebuilt "_BOOT" segment of the AHSL disk cache (RESEARCH.md §9):
  0x0000  header, 0x20 bytes: char[4] "VSHA" (u32 0x41485356 LE), u32 0, u16 0x7F, u16 1, u32 record count, 16 x 0
  0x0020  preset LZ dictionary, 0x2000 bytes (common GXP/parameter bytes)
  0x2020  records, back to back, until a zero packed size:
          +0 u16 ?, +2 u16 packed size (whole record), +4 u16 unpacked size, +6 u16 raw header size,
          +8 u16 CRC-16/X-25 of the dictionary, +0xa u8 flags (bits 0-1: 3 = LZ with dictionary), ...
          The first <raw header size> bytes are stored as is; the rest is LZ (see lz16 below).
          An unpacked record = AHSL program header (parameter names, ...) followed by one GXP program.
f00002.bin: built-in GXP programs. Big-endian header: u32 ?, u32 count, 8 zero bytes, then count u32
  offsets (bit 31 set for most entries; meaning not established); each entry is u32 size (LE) + GXP.
"""
import os, struct, sys

DICT_OFF, DICT_SIZE, REC_OFF = 0x20, 0x2000, 0x2020


def crc16_x25(b):
    c = 0xFFFF
    for x in b:
        c ^= x
        for _ in range(8):
            c = (c >> 1) ^ 0x8408 if c & 1 else c >> 1
    return c ^ 0xFFFF


def lz16(src, n_out, dic):
    """Decoder of sub_81aea4ba: LZSS over 16-bit units. A big-endian u16 flag word gives 16 items, LSB first:
    1 = literal halfword; 0 = big-endian u16 token, offset = low 12 bits (halfwords back, 0 = end),
    length = top 4 bits + 2 halfwords. Offsets before the output start read the end of the preset dictionary."""
    out, i, flags, cnt = bytearray(), 0, 0, 0
    while len(out) < n_out:
        if cnt == 0:
            flags, i, cnt = src[i] << 8 | src[i + 1], i + 2, 16
        bit, flags, cnt = flags & 1, flags >> 1, cnt - 1
        if bit:
            out += src[i:i + 2]
            i += 2
            continue
        tok = src[i] << 8 | src[i + 1]
        i += 2
        off, ln = tok & 0xFFF, (tok >> 12) + 2
        if off == 0:
            break
        for _ in range(ln):
            p = len(out) - 2 * off
            out += dic[len(dic) + p:len(dic) + p + 2] if p < 0 else out[p:p + 2]
    return bytes(out)


def vsha(d):
    """Yield (file offset, unpacked record, GXP) for each record of an f00001.bin image."""
    assert d[:4] == b'VSHA', 'not a VSHA file'
    count = struct.unpack_from('<I', d, 12)[0]
    dic = d[DICT_OFF:DICT_OFF + DICT_SIZE]
    crc = crc16_x25(dic)
    o, n = REC_OFF, 0
    while o + 12 <= len(d):
        _, psz, usz, hsz, rcrc = struct.unpack_from('<5H', d, o)
        if psz == 0:
            break
        mode = d[o + 0xA] & 3
        if mode == 3:
            assert rcrc == crc, f'record {o:#x}: dictionary CRC {rcrc:#x} != {crc:#x}'
            rec = d[o:o + hsz] + lz16(d[o + hsz:o + psz], usz - hsz, dic)
        elif mode == 0:
            rec = d[o:o + psz]
        else:
            raise NotImplementedError(f'record {o:#x}: mode {mode} (sub_81aea404/sub_81aea460)')
        assert len(rec) == usz, f'record {o:#x}: unpacked {len(rec)} != {usz}'
        g = rec.find(b'GXP\0')
        yield o, rec, rec[g:g + struct.unpack_from('<I', rec, g + 8)[0]] if g >= 0 else b''
        o += psz
        n += 1
    assert n == count, f'{n} records, header says {count}'


def gxp_pack(d):
    """Yield (flag bit, GXP) for each entry of an f00002.bin image."""
    _, count = struct.unpack_from('>2I', d, 0)
    for off in struct.unpack_from(f'>{count}I', d, 16):
        o = off & 0x7FFFFFFF
        g = d[o + 4:]
        yield off >> 31, g[:struct.unpack_from('<I', g, 8)[0]]


def main():
    a = sys.argv[1:]
    out = a[a.index('--out') + 1] if '--out' in a else None
    root = a[0]
    d1 = open(os.path.join(root, 'f00001.bin'), 'rb').read()
    d2 = open(os.path.join(root, 'f00002.bin'), 'rb').read()
    recs = list(vsha(d1))
    kinds = [g[0x10] & 1 for _, _, g in recs]
    print(f'f00001.bin: VSHA, {len(recs)} records, dictionary CRC {crc16_x25(d1[DICT_OFF:REC_OFF]):#06x}, '
          f'{kinds.count(0)} vertex + {kinds.count(1)} fragment GXPs, '
          f'{sum(len(r) for _, r, _ in recs)} bytes unpacked from {len(d1) - REC_OFF}')
    pack = list(gxp_pack(d2))
    print(f'f00002.bin: {len(pack)} GXPs, {sum(f for f, _ in pack)} with bit 31 set, '
          f'{sum(g[0x10] & 1 == 0 for _, g in pack)} vertex + {sum(g[0x10] & 1 for _, g in pack)} fragment')
    if out:
        for sub, gs in (('f00001', [g for _, _, g in recs]), ('f00002', [g for _, g in pack])):
            os.makedirs(os.path.join(out, sub), exist_ok=True)
            for i, g in enumerate(gs):
                open(os.path.join(out, sub, f'{i:04d}.gxp'), 'wb').write(g)
        print('written to', out)


if __name__ == '__main__':
    main()

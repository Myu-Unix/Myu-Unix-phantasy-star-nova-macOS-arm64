#!/usr/bin/env python3
"""Build a whole-image index: per function, direct callees and movw/movt constants.

usage: index.py <elf> <elf.json> <out.json>
Output: {"fns": {"0xstart": {"end":..., "calls":[...], "consts":[...]}}}
Use xref.py to query it (callers of X, functions referencing constant X).
"""
import json, re, sys, os
sys.path.insert(0, os.path.dirname(__file__))
from capstone import Cs, CS_ARCH_ARM, CS_MODE_THUMB, CS_MODE_ARM
from disasm import Image

img = Image(sys.argv[1], sys.argv[2])
mt, ma = Cs(CS_ARCH_ARM, CS_MODE_THUMB), Cs(CS_ARCH_ARM, CS_MODE_ARM)
mt.skipdata = ma.skipdata = True  # step over literal pools
rx_imm = re.compile(r'^(\w+), #(-?0x[0-9a-f]+|-?\d+)$')
out = {}
fns = img.fns
for s, e in zip(fns[:-1], fns[1:]):
    thumb, start, end = s & 1, s & ~1, e & ~1
    o = img.off(start)
    md = mt if thumb else ma
    calls, consts, lo = [], [], {}
    for _, size, m, ops in md.disasm_lite(img.d[o:o + end - start], start):
        if m in ('bl', 'blx') and ops.startswith('#'):
            t = int(ops[1:], 16) & 0xFFFFFFFF
            if m == 'bl' and thumb: t |= 1
            calls.append(t)
        elif m.startswith('movw') or m.startswith('movt'):
            mm = rx_imm.match(ops)
            if not mm: continue
            v = int(mm.group(2), 0) & 0xFFFF
            if m.startswith('movw'):
                lo[mm.group(1)] = v
            elif mm.group(1) in lo:
                consts.append((v << 16) | lo.pop(mm.group(1)))
    out[hex(s)] = {'end': hex(end), 'calls': sorted(set(calls)), 'consts': sorted(set(consts))}
json.dump({'fns': out}, open(sys.argv[3], 'w'))
print('indexed', len(out), 'functions')

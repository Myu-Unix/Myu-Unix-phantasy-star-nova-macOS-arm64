#!/usr/bin/env python3
"""Find address-taken functions and candidate vtables.

Scans every aligned 32-bit word of both LOAD segments for values that equal an exidx
function start (including the Thumb bit for Thumb functions). Runs of >= 2 consecutive
such words are reported as candidate vtables (Itanium layout: the table usually starts
8 bytes after a [offset_to_top=0, typeinfo=0] header, since this build has no RTTI).

usage: vtables.py <elf> <elf.json> <out.json> [<fn addr> ...]
  writes {"address_taken": [...], "tables": {"0xstart": [fn, ...]}}
  and, for each fn addr given, prints the tables/slots that reference it.
"""
import json, os, struct, sys
sys.path.insert(0, os.path.dirname(__file__))
from disasm import Image
img = Image(sys.argv[1], sys.argv[2])
fnset = set(img.fns[:-1])
taken, tables = set(), {}
for p in img.segs:
    base, off, size = p[2], p[1], p[4]
    words = struct.unpack_from(f'<{size // 4}I', img.d, off)
    run = []
    for i, w in enumerate(words + (0,)):
        if w in fnset:
            taken.add(w); run.append(w)
            continue
        if len(run) >= 2:
            tables[hex(base + 4 * (i - len(run)))] = [hex(x) for x in run]
        run = []
json.dump({'address_taken': sorted(hex(x) for x in taken), 'tables': tables}, open(sys.argv[3], 'w'))
print(f'address-taken functions: {len(taken)}   candidate tables (runs >= 2): {len(tables)}')
for a in sys.argv[4:]:
    a = int(a, 16)
    for t, fs in tables.items():
        for k, f in enumerate(fs):
            if int(f, 16) & ~1 == a & ~1:
                print(f'{a:#x}: table {t} slot {k} (+{4 * k:#x}), table len {len(fs)}')

#!/usr/bin/env python3
"""Characterise functions by the strings/imports reachable within N call levels.
usage: deep.py <elf> <elf.json> <index.json> <depth> <addr> [<addr> ...]"""
import sys, os, json
sys.path.insert(0, os.path.dirname(__file__))
from disasm import Image
elf, js, ix, depth = sys.argv[1:5]
img = Image(elf, js); idx = json.load(open(ix))['fns']
def lab(c): return img.labels.get(c) or img.labels.get(c | 1) or img.labels.get(c & ~1)
for a in sys.argv[5:]:
    seen, strs, imps, stack = set(), [], [], [(int(a, 16), 0)]
    while stack:
        f, d = stack.pop()
        k = hex(img.func_bounds(f)[0])
        if k in seen: continue
        seen.add(k)
        for c in idx[k]['consts']:
            s = img.cstr(c)
            if s and len(s) > 3 and s not in strs: strs.append(s)
        for c in idx[k]['calls']:
            n = lab(c)
            if n:
                if n not in imps: imps.append(n)
            elif d < int(depth): stack.append((c, d + 1))
    print(f'== {a}: {len(seen)} fns | imports: {", ".join(x.split("::")[-1] for x in imps[:10])}')
    for s in strs[:6]: print('     ', repr(s[:90]))

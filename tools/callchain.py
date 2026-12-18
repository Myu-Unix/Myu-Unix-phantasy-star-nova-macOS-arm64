#!/usr/bin/env python3
"""Print reverse call trees (who calls X, who calls those, ...) from index.json.
Direct bl/blx only: chains stop at functions reached through vtables/function pointers
(shown as roots with no callers). Labels from names.json are shown when known.

usage: callchain.py <index.json> <names.json> <depth> <addr> [<addr> ...]
"""
import json, sys
idx = json.load(open(sys.argv[1]))['fns']
names = {int(k, 16) & ~1: v for k, v in json.load(open(sys.argv[2])).items()}
depth = int(sys.argv[3])
callers = {}
for f, v in idx.items():
    for c in v['calls']:
        callers.setdefault(c & ~1, set()).add(int(f, 16) & ~1)
def lab(a): return names.get(a, f'sub_{a:x}')
def walk(a, d, seen):
    cs = sorted(callers.get(a, ()))
    if not cs:
        print('  ' * d + '  (no direct callers: indirect/vtable target)')
    for c in cs:
        print('  ' * d + f'<- {lab(c)} {c:#x}' + ('  [cycle]' if c in seen else ''))
        if d + 1 < depth and c not in seen:
            walk(c, d + 1, seen | {c})
for a in sys.argv[4:]:
    a = int(a, 16) & ~1
    print(f'{lab(a)} {a:#x}')
    walk(a, 0, {a})

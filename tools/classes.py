#!/usr/bin/env python3
"""Class/vtable map (no RTTI in this build, so names come from evidence in the code).

usage: classes.py <elf> <elf.json> <index.json> <out.json> [--names names.json] [--show N]

Vtables: SNC materialises the address of the Itanium header H with movw/movt (index.py constants) and adds 8
to store the vptr. H is accepted when offset-to-top at H is 0 (primary vtable) or a small negative value
(secondary), typeinfo at H+4 is 0 (no RTTI), and H+8 is an exidx function start. The vtable X = H+8 runs while
words are function starts.
Constructors/destructors: the functions that materialise X (they store the vptr).
Parent: the vtable most often stored by a function that a referencing function (ctor/dtor) calls directly
(the base constructor/destructor), kept only when the parent's table is no longer than the child's and at
least one slot is inherited unchanged at the same index (member constructors fail this test). Classes that
override every slot of their base get no parent.
Name hints, best first: a source path referenced by a slot function or ctor (`.cpp` first; inlined template
headers such as STL_*.h are skipped); then strings that the referencing functions use (task, widget, Lua names).
Output: {"0xvtbl": {"slots": [...], "secondary": bool, "refs": [...], "parent": "0x..."|null,
         "depth": n, "paths": [...], "strings": [...]}}
"""
import collections, json, os, sys

sys.path.insert(0, os.path.dirname(__file__))
from disasm import Image  # noqa: E402


GENERIC = ('STL_', 'TSingleton', 'Function.h', 'TChain.h', 'SharedPtr', 'Array.h', 'TList', 'THash')


def main():
    a = sys.argv[1:]
    names = a[a.index('--names') + 1] if '--names' in a else None
    show = int(a[a.index('--show') + 1]) if '--show' in a else 25
    img = Image(a[0], a[1], names)
    idx = json.load(open(a[2]))['fns']
    fnset = set(img.fns[:-1])
    lo, hi = img.base, img.ro_end
    refs = collections.defaultdict(set)
    for f, v in idx.items():
        for c in v['consts']:
            if lo <= c < hi and c % 4 == 0:
                refs[c].add(int(f, 16))
    vt = {}
    for h, fs in refs.items():
        x = h + 8
        if img.u32(x) not in fnset or img.u32(h + 4) != 0:
            continue
        top = img.u32(h)
        top = top - (1 << 32) if top >= 1 << 31 else top
        if not -0x10000 < top <= 0:
            continue
        slots, p = [], x
        while img.u32(p) in fnset:
            slots.append(img.u32(p))
            p += 4
        vt[x] = {'slots': slots, 'secondary': top != 0, 'refs': sorted(fs | refs.get(x, set()))}
    # parent: a referencing function (ctor/dtor) calls another class's ctor/dtor
    owner = collections.defaultdict(set)                                   # function -> vtables it stores
    for x, v in vt.items():
        for f in v['refs']:
            owner[f & ~1].add(x)
    use = collections.Counter(f for v in vt.values() for f in set(v['slots']))
    for x, v in vt.items():
        votes = collections.Counter()
        for f in v['refs']:
            for c in idx[hex(f)]['calls']:
                for y in owner.get(c & ~1, ()):
                    ys = vt[y]['slots']
                    if y == x or vt[y]['secondary'] or len(ys) > len(v['slots']):
                        continue
                    # an inherited (not overridden) slot at the same index; skip helpers shared by many classes
                    if any(a == b and use[a] < 50 for a, b in zip(ys, v['slots'])):
                        votes[y] += 1
        v['parent'] = votes.most_common(1)[0][0] if votes else None
    for x, v in vt.items():                                                # depth, cycle-safe
        d, p, seen = 0, v['parent'], {x}
        while p and p not in seen:
            seen.add(p); d += 1; p = vt[p]['parent']
        v['depth'] = d
    # name hints
    for x, v in vt.items():
        paths, strs = [], []
        for f in list(v['refs']) + v['slots']:
            e = idx.get(hex(f))
            if not e:
                continue
            for c in e['consts']:
                s = img.cstr(c)
                if not s or len(s) < 4:
                    continue
                if s.endswith(('.cpp', '.h', '.hpp')):
                    base = s.replace('\\', '/').rsplit('/', 1)[-1]
                    if base.startswith(GENERIC) or s in paths:
                        continue                            # inlined template headers say nothing about the class
                    paths.append(s)
                elif f in v['refs'] and s not in strs:
                    strs.append(s)
        paths.sort(key=lambda s: not s.endswith('.cpp'))
        v['paths'], v['strings'] = paths, strs[:8]
    json.dump({hex(x): {**v, 'slots': [hex(s) for s in v['slots']], 'refs': [hex(r) for r in v['refs']],
                        'parent': hex(v['parent']) if v['parent'] else None} for x, v in sorted(vt.items())},
              open(a[3], 'w'), indent=0)
    prim = [x for x, v in vt.items() if not v['secondary']]
    roots = [x for x in prim if not vt[x]['parent']]
    kids = collections.Counter(v['parent'] for v in vt.values() if v['parent'])
    print(f'vtables: {len(vt)} ({len(prim)} primary, {len(vt) - len(prim)} secondary), with a parent: '
          f'{sum(1 for v in vt.values() if v["parent"])}, max depth {max(v["depth"] for v in vt.values())}')
    print(f'name hints: source path {sum(1 for v in vt.values() if v["paths"])}, strings in ctor/dtor '
          f'{sum(1 for v in vt.values() if v["strings"])}, none {sum(1 for v in vt.values() if not v["paths"] and not v["strings"])}')
    lab = lambda y: img.labels.get(y) or img.labels.get(y | 1) or ''
    print(f'largest families (vtable, slots, direct subclasses, hint):')
    for y, n in kids.most_common(show):
        v = vt[y]
        print(f'  {y:#x} {lab(y):24s} {len(v["slots"]):3d} slots {n:4d} subclasses  '
              f'{(v["paths"] or v["strings"] or [""])[0]!r}')


if __name__ == '__main__':
    main()

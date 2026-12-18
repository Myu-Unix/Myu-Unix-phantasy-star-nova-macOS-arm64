#!/usr/bin/env python3
"""Function-level diff of two builds of the eboot (v1.00 against v1.05).

usage: vdiff.py <old.elf> <old.json> <new.elf> <new.json> <out.json> [--names names.json]

Each exidx function is hashed twice:
  raw  - its bytes;
  norm - its disassembly with everything that moves when code is relinked masked out: branch/call targets
         outside the function, movw/movt immediates and literal-pool words.
Functions are then aligned in address order (difflib over the norm hashes, both images keep the link order of
their objects). Within a matched run, a pair is "same" (raw equal), "relinked" (norm equal) or, for the pairs
of a 'replace' block with as many old as new functions, "constants" (same instructions, other immediates:
struct offsets, sizes, IDs) or "changed". Everything else is "new" or "removed".
Output: {"map": {old: new}, "status": {new: same|relinked|constants|changed}, "new": [...], "removed": [...]}.
"""
import difflib, hashlib, json, os, re, sys
from capstone import Cs, CS_ARCH_ARM, CS_MODE_ARM, CS_MODE_THUMB

sys.path.insert(0, os.path.dirname(__file__))
from disasm import Image  # noqa: E402

BR = re.compile(r'^(b|bl|blx|cbz|cbnz|b\.w|beq|bne|bcs|bhs|bcc|blo|bmi|bpl|bvs|bvc|bhi|bls|bge|blt|bgt|ble|bal)(\.w|\.n)?$')
IMM = re.compile(r'#(-?0x[0-9a-f]+|-?\d+)')


def hashes(img):
    mt, ma = Cs(CS_ARCH_ARM, CS_MODE_THUMB), Cs(CS_ARCH_ARM, CS_MODE_ARM)
    mt.skipdata = ma.skipdata = True
    out = []
    for s, e in zip(img.fns[:-1], img.fns[1:]):
        start, end = s & ~1, e & ~1
        o = img.off(start)
        code = img.d[o:o + end - start]
        toks = []
        for addr, size, m, ops in (mt if s & 1 else ma).disasm_lite(code, start):
            if m.startswith('.'):                                  # literal pool / data
                toks.append('.data')
            elif BR.match(m) and '#' in ops:
                t = int(IMM.search(ops).group(1), 0)
                if not start <= t < end and m in ('bl', 'blx'):
                    m = 'call'                                     # bl <-> blx when the callee changed mode
                toks.append(m + (f' L{t - start:x}' if start <= t < end else ' X') + IMM.sub('', ops).replace(', ', ' '))
            elif m.startswith(('movw', 'movt')):
                toks.append(m + ' ' + IMM.sub('#', ops))
            else:
                toks.append(m + ' ' + ops)
        while toks and toks[-1].strip() in ('nop', '.data'):     # alignment padding
            toks.pop()
        shape = [IMM.sub('#', t) for t in toks]
        out.append((s, hashlib.sha1(code).hexdigest(), hashlib.sha1('\n'.join(toks).encode()).hexdigest(),
                    hashlib.sha1('\n'.join(shape).encode()).hexdigest()))
    return out


def main():
    a = sys.argv[1:]
    names = a[a.index('--names') + 1] if '--names' in a else None
    old, new = Image(a[0], a[1]), Image(a[2], a[3], names)
    ho, hn = hashes(old), hashes(new)
    sm = difflib.SequenceMatcher(None, [h[2] for h in ho], [h[2] for h in hn], autojunk=False)
    mp, status, added, removed = {}, {}, [], []
    for op, i1, i2, j1, j2 in sm.get_opcodes():
        if op == 'equal':
            for i, j in zip(range(i1, i2), range(j1, j2)):
                mp[ho[i][0]] = hn[j][0]
                status[hn[j][0]] = 'same' if ho[i][1] == hn[j][1] else 'relinked'
        elif op == 'replace' and i2 - i1 == j2 - j1:
            for i, j in zip(range(i1, i2), range(j1, j2)):
                mp[ho[i][0]] = hn[j][0]
                status[hn[j][0]] = 'constants' if ho[i][3] == hn[j][3] else 'changed'
        else:
            removed += [h[0] for h in ho[i1:i2]]
            added += [h[0] for h in hn[j1:j2]]
    # second chance: unmatched functions whose norm hash is unique on both sides (moved code)
    un_o = {h[2]: h for h in ho if h[0] in set(removed)}
    cnt_o, cnt_n = {}, {}
    for h in ho: cnt_o[h[2]] = cnt_o.get(h[2], 0) + 1
    for h in hn: cnt_n[h[2]] = cnt_n.get(h[2], 0) + 1
    moved = 0
    for h in hn:
        if h[0] in set(added) and cnt_n[h[2]] == 1 and cnt_o.get(h[2]) == 1 and h[2] in un_o:
            mp[un_o[h[2]][0]] = h[0]
            status[h[0]] = 'relinked'
            removed.remove(un_o[h[2]][0]); added.remove(h[0]); moved += 1
    c = {k: list(status.values()).count(k) for k in ('same', 'relinked', 'constants', 'changed')}
    print(f'old {len(ho)} functions, new {len(hn)}: same {c["same"]}, relinked {c["relinked"]} '
          f'(of which {moved} moved), constants only {c["constants"]}, changed {c["changed"]}, '
          f'new {len(added)}, removed {len(removed)}')
    size = lambda img, lst: sum(img.func_bounds(x)[1] - (x & ~1) for x in lst)
    print(f'bytes: new functions {size(new, added):#x}, removed {size(old, removed):#x}, '
          f'changed {size(new, [k for k, v in status.items() if v == "changed"]):#x}')
    if names:
        lab = {k & ~1: v for k, v in new.labels.items()}
        for k, v in sorted(status.items()):
            if v == 'changed' and (k & ~1) in lab:
                print(f'  changed named function: {lab[k & ~1]} {k & ~1:#x}')
    json.dump({'map': {hex(k): hex(v) for k, v in mp.items()}, 'status': {hex(k): v for k, v in status.items()},
               'new': [hex(x) for x in added], 'removed': [hex(x) for x in removed]}, open(a[4], 'w'), indent=0)


if __name__ == '__main__':
    main()

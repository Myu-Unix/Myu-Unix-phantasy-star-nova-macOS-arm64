#!/usr/bin/env python3
"""Catalogue every VFP/NEON instruction shape in reachable code (recursive descent, like lift.py).

usage: vscan.py <elf> <elf.json> <out.json> [--jobs N] [--all]
Default: VFP/NEON (v*) instructions only. --all: every other instruction instead (core integer set),
with the shape prefixed by the mode (T: or A:) and register shifts marked (r<<, r>>, r~>, ...).
Shape = printed mnemonic + operand kinds (s/d/q/r = registers, [i] = lane index, #=imm, f=fp imm, m=mem, !=writeback).
Output: {shape: [count, [example addrs...]]}, sorted by count.
"""
import json, os, sys
from collections import Counter, defaultdict
from multiprocessing import Pool
sys.path.insert(0, os.path.join(os.path.dirname(__file__), '..', 'recomp'))
import lift
from capstone.arm import *

G = {}

def shape(ins):
    ks = []
    for op in ins.operands:
        if op.type == ARM_OP_REG:
            n = ins.reg_name(op.reg)
            k = n[0] if n[0] in 'sdq' and n[1:].isdigit() else 'r'
            if op.vector_index != -1:
                k += '[i]'
            if G.get('all') and op.shift.type:
                k += {1: '<<', 2: '>>', 3: '>>s', 4: '~>', 5: 'rrx', 6: '<<r', 7: '>>r', 8: '>>sr', 9: '~>r'}.get(op.shift.type, '?')
            ks.append(k)
        elif op.type == ARM_OP_IMM: ks.append('#')
        elif op.type == ARM_OP_FP: ks.append('f')
        elif op.type == ARM_OP_MEM: ks.append('m')
        else: ks.append('?')
    mn = ins.mnemonic
    return mn + ' ' + ','.join(ks) + ('!' if ins.writeback else '') + (' post' if ins.post_index else '')

def init(elf, js, all_):
    G['img'], G['stubs'] = lift.load(elf, js)
    G['all'] = all_

def work(chunk):
    img = G['img']
    c, ex = Counter(), defaultdict(list)
    for f in chunk:
        s, e, t = lift.fn_info(img, f)
        fl = lift.FnLifter(img, s, e, t, set(), G['stubs'])
        try:
            fl.decode()
        except Exception:
            continue
        for a in fl.reachable:
            ins = fl.insns[a]
            if ins.mnemonic.startswith('v') == bool(G['all']):
                continue
            k = ('T:' if t else 'A:') + shape(ins) if G['all'] else shape(ins)
            c[k] += 1
            if len(ex[k]) < 4:
                ex[k].append(f'{a:#x} {ins.mnemonic} {ins.op_str}')
    return c, dict(ex)

if __name__ == '__main__':
    elf, js, out = sys.argv[1:4]
    jobs = int(sys.argv[sys.argv.index('--jobs') + 1]) if '--jobs' in sys.argv else os.cpu_count()
    img, _ = lift.load(elf, js)
    fns = img.fns[:-1]
    chunks = [fns[i::jobs * 4] for i in range(jobs * 4)]
    tot, exs = Counter(), defaultdict(list)
    with Pool(jobs, init, (elf, js, '--all' in sys.argv)) as p:
        for c, ex in p.imap_unordered(work, chunks):
            tot.update(c)
            for k, v in ex.items():
                exs[k] = (exs[k] + v)[:4]
    json.dump({k: [n, exs[k]] for k, n in tot.most_common()}, open(out, 'w'), indent=1)
    print(f'{len(tot)} shapes, {sum(tot.values())} instructions')

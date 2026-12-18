"""Read-only control-flow audit over every function lift.py decodes (RESEARCH.md §25): pc reads, direct targets that start
no function, and a static sp-balance check of every return/tail path. usage: python3 -I tools/cfaudit.py out/patch.elf out/patch.elf.json
Run from the repository root (~3 min on the eboot). Tracks registers that hold sp + k (`mov ip, sp ... ldm sp, {.., ip, lr};
mov sp, ip` varargs frames, `mov fp, sp`), and an alloca (`mov sp, rN` from an untracked register) makes sp dynamic until it is
restored from such a register (`mov sp, fp`). Exits reached with a dynamic sp are counted as unchecked. Also runs on libc/libfios2
(out/modules/<m>.elf <m>.elf.json; they are audited at their own link base)."""
import sys, collections
sys.path[:0] = ['recomp', 'tools']
import lift
from capstone.arm import *
img, stubs = lift.load(sys.argv[1], sys.argv[2])
fns = img.fns[:-1]
import re
ONLY = None
if len(sys.argv) > 3:
    ONLY = {int(x, 16) for x in re.findall(r'^  (0x[0-9a-f]+) (?:thumb|arm):', open(sys.argv[3]).read(), re.M)}
NORET_NAMES = ('__stack_chk_fail', 'abort', 'exit', 'longjmp', '_Exit', 'sceKernelExitProcess', 'sceKernelExitThread', 'sceKernelExitDeleteThread', '__cxa_throw', '__cxa_rethrow', 'std::terminate')
noret = {a & ~1 for a, st in stubs.items() if any(st[-1].endswith('::' + n) for n in NORET_NAMES)}
import functools
@functools.lru_cache(None)
def veneer_target(a):
    o = img.off(a)
    if o is None: return None
    w = img.d[o:o + 10]
    from capstone import Cs, CS_ARCH_ARM, CS_MODE_THUMB
    md = Cs(CS_ARCH_ARM, CS_MODE_THUMB); md.detail = True
    ins = list(md.disasm(w, a))
    if len(ins) == 3 and ins[0].mnemonic == 'movw' and ins[1].mnemonic == 'movt' and ins[2].mnemonic == 'bx':
        return ((ins[1].operands[1].imm & 0xffff) << 16 | (ins[0].operands[1].imm & 0xffff)) & ~1
    return None
print('no-return stubs:', len(noret))
known = {f & ~1 for f in fns}
pcread = collections.Counter(); pcread_ex = collections.defaultdict(list)
unknown = collections.Counter(); unknown_ex = {}
spbad = []; spunk = 0; nfn = 0
UNK = collections.Counter(); UNKEX = {}
SPMOD = None
DYN = 'dyn'; NDYN = [0]   # sp offset unknown (alloca); returns reached so

def regs_of(ins, ops): return [ins.reg_name(o.reg) for o in ops if o.type == ARM_OP_REG]

def sp_effect(fl, ins):
    """(delta or None for unknown write, writes_sp)"""
    n = lift.iname(ins); ops = ins.operands
    if n in ('push', 'pop'):
        k = len(ops); return (-4 * k if n == 'push' else 4 * k), True
    if n in ('vpush', 'vpop'):
        sz = sum(8 if ins.reg_name(o.reg)[0] == 'd' else 4 for o in ops)
        return (-sz if n == 'vpush' else sz), True
    if n in ('stmdb', 'ldm', 'ldmia', 'stm', 'stmia', 'vstmdb', 'vldmia', 'vldm', 'vstm') and ops and ops[0].type == ARM_OP_REG \
            and ins.reg_name(ops[0].reg) == 'sp' and ins.writeback:
        if n.startswith('v'):
            sz = sum(8 if ins.reg_name(o.reg)[0] == 'd' else 4 for o in ops[1:])
        else:
            sz = 4 * (len(ops) - 1)
        return (-sz if 'db' in n else sz), True
    if n.startswith(('ldm', 'stm', 'vldm', 'vstm')) and not ins.writeback:
        return 0, False
    # memory ops with sp base + writeback
    for o in ops:
        if o.type == ARM_OP_MEM and ins.reg_name(o.mem.base) == 'sp' and (ins.writeback or ins.post_index):
            if ins.post_index:
                post = ops[-1]
                if post.type == ARM_OP_IMM: return (-post.imm if post.subtracted else post.imm), True
                return None, True
            return o.mem.disp, True
    if ops and ops[0].type == ARM_OP_REG and ins.reg_name(ops[0].reg) == 'sp' and n not in ('cmp', 'cmn', 'tst', 'teq', 'str', 'strd'):
        if n in ('add', 'sub', 'addw', 'subw'):
            src = ops[1] if len(ops) == 3 else ops[0]
            imm = ops[-1]
            if src.type == ARM_OP_REG and ins.reg_name(src.reg) == 'sp' and imm.type == ARM_OP_IMM:
                return (imm.imm if n.startswith('add') else -imm.imm), True
        return None, True
    return 0, False

for f in fns:
    if ONLY is not None and (f & ~1) not in ONLY: continue
    s, e, t = lift.fn_info(img, f)
    fl = lift.FnLifter(img, s, e, t, known, stubs)
    try:
        fl.decode()
    except Exception:
        continue
    nfn += 1
    # 1. pc reads other than literals/adr/tables/branches
    for a in fl.reachable:
        ins = fl.insns[a]; n = lift.iname(ins)
        if n in ('adr', 'tbb', 'tbh', 'b', 'bl', 'blx', 'bx', 'cbz', 'cbnz', 'it'): continue
        for k, o in enumerate(ins.operands):
            if k == 0 and n not in ('str', 'strb', 'strh', 'push', 'stm', 'stmdb', 'cmp', 'tst'):
                if o.type == ARM_OP_REG: continue
            rd = (o.type == ARM_OP_REG and ins.reg_name(o.reg) == 'pc') or \
                 (o.type == ARM_OP_MEM and ins.reg_name(o.mem.base) == 'pc' and (o.mem.index or n not in ('ldr', 'ldrb', 'ldrh', 'ldrsh', 'ldrsb', 'ldrd', 'vldr')))
            if rd:
                key = f"{'thumb' if t else 'arm'} {n}"
                pcread[key] += 1
                if len(pcread_ex[key]) < 3: pcread_ex[key].append(f'{a:#x} {ins.mnemonic} {ins.op_str}')
    # 2. direct calls / tail branches to non-function-starts
    for a in fl.reachable:
        ins = fl.insns[a]; n = lift.iname(ins)
        if n in ('bl', 'blx', 'b', 'cbz', 'cbnz') and ins.operands[-1].type == ARM_OP_IMM:
            tg = ins.operands[-1].imm & 0xFFFFFFFF
            if n != 'bl' and n != 'blx' and s <= tg < e: continue
            if (tg & ~1) not in known and (tg & ~1) not in stubs and (tg | 1) not in stubs and tg not in stubs:
                unknown[n] += 1; unknown_ex.setdefault(tg, (s, a, n))
    # 3. static sp balance; state = (sp offset, {reg: offset of sp it holds})
    st = {s: (0, ())}; work = [s]; bad = None; unk = False; seen = set()
    while work and not bad:
        a = work.pop()
        if a in seen: continue
        seen.add(a)
        if a not in fl.insns: continue
        ins = fl.insns[a]; n = lift.iname(ins); cur, rmap = st[a]; rm = dict(rmap)
        ops = ins.operands
        cond = ins.cc not in (ARM_CC_AL, ARM_CC_INVALID)
        d, w = sp_effect(fl, ins)
        new = None
        if d is None:
            # sp from a register holding sp + k: mov sp, rX / add|sub sp, rX, #imm
            src = ops[1] if len(ops) >= 2 else None
            if src is not None and src.type == ARM_OP_REG and ins.reg_name(src.reg) in rm and not cond:
                k = rm[ins.reg_name(src.reg)]
                if n == 'mov' and len(ops) == 2: new = k
                elif n in ('add', 'addw', 'sub', 'subw') and len(ops) == 3 and ops[2].type == ARM_OP_IMM:
                    new = k + (ops[2].imm if n.startswith('add') else -ops[2].imm)
            if new is None:
                # sp from an untracked register (alloca/VLA: sp = sp - n): dynamic until it is restored from a register
                # that holds a known sp offset (mov sp, fp); a return reached while dynamic is counted as unchecked
                if cond:
                    if not unk: UNK[f'(cond) {ins.mnemonic} {ins.op_str}'] += 1; UNKEX.setdefault(f'(cond) {ins.mnemonic} {ins.op_str}', hex(a))
                    unk = True; continue
                new = DYN
        else:
            new = DYN if cur is DYN else cur + d
        # track rX = sp + k (mov rX, sp / add rX, sp, #k); forget any other write to rX
        if ops and ops[0].type == ARM_OP_REG and n not in ('str', 'strb', 'strh', 'strd', 'cmp', 'cmn', 'tst', 'teq', 'push', 'stm', 'stmdb', 'vpush', 'vstmdb', 'b', 'bx', 'blx', 'bl', 'cbz', 'cbnz'):
            rd = ins.reg_name(ops[0].reg)
            if rd != 'sp':
                rm.pop(rd, None)
                if not cond and cur is not DYN and len(ops) >= 2 and ops[1].type == ARM_OP_REG and ins.reg_name(ops[1].reg) == 'sp':
                    if n == 'mov' and len(ops) == 2: rm[rd] = cur
                    elif n in ('add', 'addw') and len(ops) == 3 and ops[2].type == ARM_OP_IMM: rm[rd] = cur + ops[2].imm
        regl = [ins.reg_name(o.reg) for o in ops if o.type == ARM_OP_REG]
        if n in ('push',) or (n in ('stmdb', 'stm') and regl and regl[0] == 'sp'):
            lst = regl if n == 'push' else regl[1:]
            base = new if (n == 'push' or ins.writeback) else cur      # lowest address of the block
            if n == 'stm' and not ins.writeback: base = cur
            for i2, r in (enumerate(lst) if base is not DYN else ()):
                if r in rm: rm[('slot', base + 4 * i2)] = rm[r]
                else: rm.pop(('slot', base + 4 * i2), None)
        if n in ('pop', 'ldm', 'ldmia', 'ldr', 'ldrd'):
            loaded = regl if n == 'pop' else regl[1:]
            base = cur if (n == 'pop' or (regl and regl[0] == 'sp')) and cur is not DYN else None
            for i2, r in enumerate(loaded):
                if base is not None and ('slot', base + 4 * i2) in rm and n != 'ldr' and n != 'ldrd':
                    rm[r] = rm[('slot', base + 4 * i2)]
                else:
                    rm.pop(r, None)
        if n in ('bl', 'blx'):
            for r in ('r0', 'r1', 'r2', 'r3', 'r12', 'lr'): rm.pop(r, None)
        succ = []
        term = False
        if fl.is_return(ins) and DYN in (cur, new):
            unk = True; term = not cond; NDYN[0] += 1
            if cond: new = cur
        elif fl.is_return(ins):
            if new != 0: bad = (a, new, f'{ins.mnemonic} {ins.op_str}')
            term = not cond
            if cond: new = cur
        elif n == 'bx' or (n == 'ldr' and ins.reg_name(ops[0].reg) == 'pc' and a not in fl.tables):
            if cur is DYN: unk = True; NDYN[0] += 1
            elif cur != 0: bad = (a, cur, f'{ins.mnemonic} {ins.op_str} (computed tail jump)')
            term = not cond
        elif n in ('b', 'cbz', 'cbnz'):
            tg = ops[-1].imm & 0xFFFFFFFF
            if s <= tg < e: succ.append(tg)
            elif cur is DYN: unk = True; NDYN[0] += 1
            elif cur != 0: bad = (a, cur, f'{ins.mnemonic} {ins.op_str} (tail branch)')
            term = n == 'b' and not cond
        elif a in fl.tables:
            succ += fl.tables[a]; term = not cond
        elif n in ('bl', 'blx') and ops[0].type == ARM_OP_IMM and not cond:
            tg = ops[0].imm & 0xFFFFFFFE
            if tg in noret or veneer_target(tg) in noret: term = True
        elif w and cond:
            if not unk: UNK['(cond) ' + ins.mnemonic] += 1; UNKEX.setdefault('(cond) ' + ins.mnemonic, hex(a))
            unk = True; continue
        if not term:
            succ.append(a + ins.size)
        nst = (new, tuple(rm.items()))
        for x in succ:
            if x in st and st[x][0] != new and DYN in (st[x][0], new):   # a path with alloca joins one without
                old = dict(st[x][1]); both = tuple((k, v) for k, v in rm.items() if old.get(k, DYN) == v)
                if st[x][0] is not DYN or len(both) < len(old): st[x] = (DYN, both); seen.discard(x); work.append(x)
                continue
            if x in st and st[x][0] != new and not bad:
                bad = (x, (st[x][0], new), 'merge with different sp')
            st.setdefault(x, nst); work.append(x)
    if bad: spbad.append((s, t, bad))
    if unk: spunk += 1

print(f'functions decoded: {nfn}')
print('\n== 1. pc read as an operand (not literal/adr/table/branch):')
for k, v in pcread.most_common(): print(f'  {v:6d} {k}  {pcread_ex[k]}')
print('\n== 2. direct branches/calls to addresses that start no function:', dict(unknown))
for tg, (s, a, n) in list(unknown_ex.items())[:25]: print(f'  {n} at {a:#x} (in {s:#x}) -> {tg:#x}')
print(f'\n== 3. static sp balance: {len(spbad)} functions with an unbalanced path; {spunk} with a path not checked (sp from a register)')
print(f'   exits reached with a dynamic sp (alloca not undone from a frame register): {NDYN[0]}')
for s, t, b in spbad[:100000]: print(f"  {s:#x} {'thumb' if t else 'arm'}: at {b[0]:#x} sp offset {b[1]}  {b[2]}")

for k, v in UNK.most_common(15): print(f'  unchecked at: {v:5d} {k}   e.g. {UNKEX[k]}')

#!/usr/bin/env python3
"""Static recompiler PoC: lift ARMv7 (Thumb-2/ARM + VFP) guest functions to C.

usage:
  lift.py <elf> <elf.json> --out <dir> <fn addr> [...]   lift the listed functions
  lift.py <elf> <elf.json> --out <dir> --tests <spec.json> also emit test_main.c for a spec
  lift.py <elf> <elf.json> --stats [--limit N]           coverage: lift every function in memory,
                                                         count unhandled instructions (no C written)

One C function per guest function: `void f_<addr>(Cpu *c)`. Control flow inside a function
becomes labels + goto; calls become C calls (direct when the target is lifted, rt_call
otherwise, rt_hle for import stubs). PC-relative literals are folded from the read-only image.
See docs/RECOMPILER.md for the design and known limitations.
"""
import json, os, struct, sys
from collections import Counter
sys.path.insert(0, os.path.join(os.path.dirname(__file__), '..', 'tools'))
from capstone import Cs, CS_ARCH_ARM, CS_MODE_THUMB, CS_MODE_ARM
from capstone.arm import *
from disasm import Image

REG = {f'r{i}': i for i in range(13)}
REG.update(sb=9, sl=10, fp=11, ip=12, sp=13, lr=14, pc=15)
COND = {ARM_CC_EQ: 'c->z', ARM_CC_NE: '!c->z', ARM_CC_HS: 'c->c', ARM_CC_LO: '!c->c',
        ARM_CC_MI: 'c->n', ARM_CC_PL: '!c->n', ARM_CC_VS: 'c->v', ARM_CC_VC: '!c->v',
        ARM_CC_HI: '(c->c && !c->z)', ARM_CC_LS: '(!c->c || c->z)', ARM_CC_GE: 'c->n == c->v',
        ARM_CC_LT: 'c->n != c->v', ARM_CC_GT: '(!c->z && c->n == c->v)', ARM_CC_LE: '(c->z || c->n != c->v)'}
SEG0_END = None  # set from image: end of the read-only segment (literal folding is safe below it)
COMMENTS = True  # emit the disassembly of each instruction as a comment
LDR_PC = Counter() # lifted `ldr pc` sites by kind (reported by --stats)
SETJMP, LONGJMP = 'SceLibc::setjmp', 'SceLibc::longjmp'   # host-side non-local jumps (runtime/sjlj.c)
LINK = False     # link mode: HLE imports become direct calls to hle_<nid>(), see emit_link()


class Unhandled(Exception):
    pass


CC_SUFFIX = ('eq', 'ne', 'hs', 'lo', 'mi', 'pl', 'vs', 'vc', 'hi', 'ls', 'ge', 'lt', 'gt', 'le', 'cs', 'cc')


def iname(ins):
    """Canonical instruction name. Capstone's insn_name() uses internal aliases for some VFP
    forms (e.g. 'fconsts' for vmov.f32 #imm), so VFP/NEON use the printed mnemonic instead."""
    if ins.mnemonic.startswith('v'):
        base = ins.mnemonic.split('.')[0]
        if ins.cc not in (ARM_CC_AL, ARM_CC_INVALID) and base[-2:] in CC_SUFFIX and len(base) > 3:
            base = base[:-2]
        return base
    n = ins.insn_name()
    return {'hint': 'nop', 'movs': 'mov', 'bxns': 'bx'}.get(n, n)   # bxns: 0x470x with SBZ bits set = bx on ARMv7


NEON_ONLY = {'vld1', 'vst1', 'vld2', 'vst2', 'vld3', 'vst3', 'vld4', 'vst4', 'vorr', 'vand', 'veor', 'vbic', 'vorn',
             'vbif', 'vbit', 'vbsl', 'vmvn', 'vdup', 'vext', 'vrev16', 'vrev32', 'vrev64', 'vtrn', 'vuzp', 'vzip',
             'vswp', 'vpadd', 'vpmax', 'vpmin', 'vrecpe', 'vrsqrte', 'vrecps', 'vrsqrts', 'vmax', 'vmin', 'vceq',
             'vcge', 'vcgt', 'vcle', 'vclt', 'vacge', 'vacgt', 'vacle', 'vaclt', 'vtst', 'vsli', 'vsri', 'vshl',
             'vshr', 'vmovn', 'vqmovn', 'vqmovun', 'vmull', 'vmlal', 'vmlsl', 'vtbl', 'vtbx', 'vcnt', 'vclz'}
VFP_XFER = {'vldr', 'vstr', 'vpush', 'vpop', 'vldmia', 'vstmia', 'vldmdb', 'vstmdb', 'vmrs', 'vmsr'}


def is_neon(ins, n, dt):
    """True for Advanced SIMD instructions. Q registers, scalars (d[x]) and NEON-only mnemonics are
    NEON; so is a D-register data-processing op whose data type is not f64 (vadd.f32 d0, d1, d2 is a
    2-lane vector op, not a double add)."""
    if n in VFP_XFER:
        return False
    if n in NEON_ONLY:
        return True
    kinds = set()
    for op in ins.operands:
        if op.type == ARM_OP_REG:
            nm = ins.reg_name(op.reg)
            if nm[0] == 'q' or op.vector_index != -1:
                return True
            kinds.add(nm[0] if nm[0] in 'sd' and nm[1:].isdigit() else 'r')
    return 'd' in kinds and 'r' not in kinds and 'f64' not in dt


def hx(v): return f'0x{v & 0xFFFFFFFF:08x}u'


class FnLifter:
    def __init__(self, img, start, end, thumb, known, stubs):
        self.img, self.start, self.end, self.thumb = img, start, end, thumb
        self.known, self.stubs = known, stubs          # known: set of lifted fn starts; stubs: addr -> (nid, name)
        self.md = Cs(CS_ARCH_ARM, CS_MODE_THUMB if thumb else CS_MODE_ARM)
        self.md.detail = True
        self.insns = {}
        self.unhandled = Counter()
        self.unknown_targets = set()                 # direct call/tail-call targets that start no known function

    # ------------------------------------------------------------ decoding
    def decode_from(self, a):
        """Linear decode from a (keeps IT state), stop at end/invalid. Returns decoded insns."""
        o = self.img.off(a)
        for ins in self.md.disasm(self.img.d[o:o + self.end - a], a):
            if ins.address in self.insns:
                break
            self.insns[ins.address] = ins
        return

    def decode(self):
        """Recursive descent over linear-decoded runs; only reachable code is lifted."""
        self.decode_from(self.start)
        work, seen, order = [self.start], set(), []
        self.tables, self.traps = {}, set()
        while work:
            a = work.pop()
            while a not in seen and self.start <= a < self.end:
                if a not in self.insns:
                    self.decode_from(a)
                    if a not in self.insns:
                        # typically fall-through after a no-return call into a literal pool
                        self.traps.add(a)
                        break
                seen.add(a)
                ins = self.insns[a]
                name = iname(ins)
                nxt = a + ins.size
                cond = ins.cc not in (ARM_CC_AL, ARM_CC_INVALID)
                if name in ('b', 'cbz', 'cbnz'):
                    t = ins.operands[-1].imm & 0xFFFFFFFF
                    if self.start <= t < self.end:
                        work.append(t)
                    if name == 'b' and not cond:
                        break
                elif name in ('tbb', 'tbh'):
                    targets = self.jump_table(ins)
                    self.tables[a] = targets
                    work.extend(targets)
                    break
                elif name == 'ldr' and ins.reg_name(ins.operands[0].reg) == 'pc' and not self.is_return(ins):
                    tab = self.ldr_table(ins)            # ldr pc, [pc, rN, lsl #2]: ARM jump table
                    if tab:
                        self.tables[a] = tab
                        work.extend(tab)
                    if not cond:
                        break                            # otherwise a computed tail jump
                elif self.is_return(ins) and not cond:
                    break
                elif name == 'bx' and not cond:
                    break
                a = nxt
        self.reachable = sorted(seen)

    def ldr_table(self, ins):
        """Targets of an `ldr pc, [pc, rN, lsl #2]` jump table (absolute words right after the insn), or None.
        The size comes from a guarding `cmp rN, #max` a few insns before; otherwise words are read until
        the first case label or a word that is not a target in this function."""
        op = ins.operands[1]
        m = op.mem
        if ins.reg_name(m.base) != 'pc' or not m.index or m.disp or op.subtracted or ins.writeback \
                or ins.post_index or op.shift.type != ARM_SFT_LSL or op.shift.value != 2:
            return None
        idx = ins.reg_name(m.index)
        bound = None
        for back in range(1, 5):
            p = self.insns.get(ins.address - back * ins.size)
            if p and iname(p) == 'cmp' and p.operands[1].type == ARM_OP_IMM and p.reg_name(p.operands[0].reg) == idx:
                bound = p.operands[1].imm + 1
                break
        tab = self.pcval(ins) & ~3
        targets, limit = [], None
        for i in range(bound if bound is not None else 1024):
            ea = tab + 4 * i
            if limit is not None and ea >= limit:
                break
            v = struct.unpack_from('<I', self.img.d, self.img.off(ea))[0]
            t = v & ~1
            inside = tab <= t < tab + 4 * bound if bound is not None else t < ea + 4
            if not (self.start <= t < self.end) or (v & 1) != (1 if self.thumb else 0) or inside:
                if bound is not None:
                    return None                          # not a table after all
                break
            targets.append(t)
            limit = t if limit is None else min(limit, t)
        return targets or None

    def jump_table(self, ins):
        mem = ins.operands[0].mem
        if ins.reg_name(mem.base) != 'pc':
            raise Unhandled('tbb/tbh with non-pc base')
        tab = ins.address + 4
        width = 1 if iname(ins) == 'tbb' else 2
        targets, i, limit = [], 0, None
        while True:
            ea = tab + i * width
            if limit is not None and ea >= limit:
                break
            v = self.img.d[self.img.off(ea)] if width == 1 else struct.unpack_from('<H', self.img.d, self.img.off(ea))[0]
            t = tab + 2 * v
            if not (self.start <= t < self.end) or t < ea + width or i > 1024:
                break
            targets.append(t)
            limit = t if limit is None else min(limit, t)
            i += 1
        return targets

    def is_return(self, ins):
        name = iname(ins)
        if name == 'bx' and ins.operands and ins.operands[0].type == ARM_OP_REG and ins.reg_name(ins.operands[0].reg) == 'lr':
            return True
        if name in ('pop', 'ldm') and any(op.type == ARM_OP_REG and ins.reg_name(op.reg) == 'pc' for op in ins.operands):
            return True
        if name == 'ldr' and ins.reg_name(ins.operands[0].reg) == 'pc' and ins.reg_name(ins.operands[1].mem.base) == 'sp':
            return True                                  # ldr pc, [sp], #4 (= pop {pc}); other ldr pc: tables, tail jumps
        if name == 'mov' and ins.reg_name(ins.operands[0].reg) == 'pc' and ins.reg_name(ins.operands[1].reg) == 'lr':
            return True
        return False

    # ------------------------------------------------------------ operands
    def pcval(self, ins):
        return ins.address + (4 if self.thumb else 8)

    def reg(self, ins, r):
        n = ins.reg_name(r)
        if n == 'pc':
            return hx(self.pcval(ins))
        if n not in REG:
            raise Unhandled(f'reg {n}')
        return f'c->r[{REG[n]}]'

    def dst(self, ins, op):
        n = ins.reg_name(op.reg)
        if n == 'pc':
            raise Unhandled('write to pc')
        if n not in REG:
            raise Unhandled(f'reg {n}')
        return f'c->r[{REG[n]}]'

    def shifted(self, ins, x, sh):
        """Return (value_expr, carry_expr) of x shifted by capstone shift sh."""
        t, v = sh.type, sh.value
        if t == ARM_SFT_INVALID or (t == ARM_SFT_LSL and v == 0):
            return x, 'c->c'
        if t in (ARM_SFT_ASR_REG, ARM_SFT_LSL_REG, ARM_SFT_LSR_REG, ARM_SFT_ROR_REG):
            amt = f'({self.reg(ins, v)} & 0xff)'
            k = {ARM_SFT_ASR_REG: 'ASR', ARM_SFT_LSL_REG: 'LSL', ARM_SFT_LSR_REG: 'LSR', ARM_SFT_ROR_REG: 'ROR'}[t]
        elif t == ARM_SFT_RRX:
            return f'((c->c << 31) | ({x} >> 1))', f'({x} & 1)'
        else:
            amt = str(v)
            k = {ARM_SFT_ASR: 'ASR', ARM_SFT_LSL: 'LSL', ARM_SFT_LSR: 'LSR', ARM_SFT_ROR: 'ROR'}[t]
        return f'{k}({x}, {amt})', f'{k}_C({x}, {amt}, c->c)'

    def imm_carry(self, v):
        """Carry-out of an expanded modified immediate (approximation documented in RECOMPILER.md)."""
        v &= 0xFFFFFFFF
        if v <= 0xFF:
            return 'c->c'
        if self.thumb:
            b = v & 0xFF
            if v in (b | b << 16, b << 8 | b << 24, b * 0x01010101):
                return 'c->c'
        return str(v >> 31)

    def op2(self, ins, op):
        if op.type == ARM_OP_IMM:
            return hx(op.imm), self.imm_carry(op.imm)
        if op.type == ARM_OP_REG:
            return self.shifted(ins, self.reg(ins, op.reg), op.shift)
        raise Unhandled('op2 type')

    def addr(self, ins, mem_op):
        """Effective address expression of a memory operand (pre-index / offset form)."""
        m = mem_op.mem
        base = self.reg(ins, m.base)
        parts = [base]
        if m.index:
            idx, _ = self.shifted(ins, self.reg(ins, m.index), mem_op.shift)
            parts.append(('- ' if mem_op.subtracted else '+ ') + idx)
        if m.disp:
            parts.append(f'- {hx(-m.disp)}' if m.disp < 0 else f'+ {hx(m.disp)}')
        return '(uint32_t)(' + ' '.join(parts) + ')'

    def literal(self, ins, mem_op):
        """Address of a PC-relative literal, or None if the base is not pc."""
        m = mem_op.mem
        if ins.reg_name(m.base) != 'pc' or m.index:
            return None
        return ((self.pcval(ins) & ~3) + m.disp) & 0xFFFFFFFF

    # ------------------------------------------------------------ emission
    def lift(self):
        self.decode()
        out = []
        # Traps are emitted in address order with the code (never ahead of the entry
        # label, which would make every call abort): a fall-through into one traps.
        for a in sorted(set(self.reachable) | self.traps):
            if a in self.traps:
                out.append(f'L_{a:x}: rt_unimpl(c, {hx(a)}, "undecodable (fell into data)"); return;')
                continue
            ins = self.insns[a]
            try:
                body = self.lift_insn(ins)
            except Unhandled as e:
                self.unhandled[f'{iname(ins)} ({e})' if str(e) not in ('mnemonic', 'vfp') else iname(ins) + ('.' + '.'.join(ins.mnemonic.split('.')[1:]) if '.' in ins.mnemonic else '')] += 1
                body = [f'rt_unimpl(c, {hx(a)}, "{ins.mnemonic} {ins.op_str}");']
            if LINK and a in _INSN_HOOKS:                # runtime override right after this instruction
                body = body + [_INSN_HOOKS[a]]
            cond = ins.cc not in (ARM_CC_AL, ARM_CC_INVALID) and iname(ins) not in ('b', 'it')
            out.append(f'L_{a:x}: /* {ins.mnemonic} {ins.op_str} */' if COMMENTS else f'L_{a:x}:;')
            if cond and body:
                out.append(f'    if ({COND[ins.cc]}) {{ ' + ' '.join(body) + ' }')
            else:
                out.extend('    ' + s for s in body)
        out.append('    return; /* fell off the end */')
        return out

    def call(self, target, ret):
        t = target & ~1
        s = [f'c->r[14] = {hx(ret)};']
        if t in self.stubs:
            st = self.stubs[t]
            if LINK and ret and st[2] == SETJMP:        # guest setjmp: host _setjmp in this frame (see sjlj.c)
                s.append(f'if (_setjmp(*rt_sj_enter(c)) == 0) f_{t:08x}(c); /* {st[2]} */')
            elif LINK:                                  # via the stub thunk (import tracing lives there)
                s.append(f'f_{t:08x}(c); /* {st[2]} */')
            elif st[0] == 'lle':                        # import bound to a lifted module export
                s.append(f'f_{st[1] & ~1:08x}(c);')
            else:
                nid, name = st[-2:]
                s.append(f'rt_hle(c, {hx(nid)}, "{name}");')
        elif t in self.known:
            s.append(f'f_{t:08x}(c);')
        else:
            self.unknown_targets.add(target)
            s.append(f'rt_call(c, {hx(target)});')
        return s

    def branch(self, ins, t):
        t &= 0xFFFFFFFF
        if self.start <= t < self.end:
            return [f'goto L_{t:x};']
        # tail call into another function
        return [s for s in self.call(t | (1 if self.thumb else 0), 0)[1:]] + ['return;']

    def lift_insn(self, ins):
        n, ops = iname(ins), ins.operands
        uf = ins.update_flags or ins.insn_name() == 'movs'
        base_mn, nm = ins.mnemonic.split('.')[0], ins.insn_name()
        if uf and nm != 'movs' and base_mn.startswith(nm) and not base_mn[len(nm):].startswith('s'):
            uf = False                                   # e.g. adc.w r7, r7, r3: capstone says S, encoding says no
        R = lambda i: self.reg(ins, ops[i].reg)
        ret_addr = (ins.address + ins.size) | (1 if self.thumb else 0)

        if n in ('it', 'nop', 'isb', 'pld', 'pli'):
            return []
        if n in ('dmb', 'dsb'):
            return ['DMB();']
        if n == 'clrex':
            return ['c->excl_addr = EXCL_NONE;']
        # ---------------- branches / calls
        if n == 'b':
            t = ops[0].imm
            body = self.branch(ins, t)
            if ins.cc not in (ARM_CC_AL, ARM_CC_INVALID):
                return [f'if ({COND[ins.cc]}) {{ ' + ' '.join(body) + ' }']
            return body
        if n in ('cbz', 'cbnz'):                       # target may be past the exidx end: tail branch
            return [f'if ({R(0)} {"==" if n == "cbz" else "!="} 0) {{ ' + ' '.join(self.branch(ins, ops[1].imm)) + ' }']
        if n in ('bl', 'blx') and ops[0].type == ARM_OP_IMM:
            t = ops[0].imm & 0xFFFFFFFF
            if n == 'bl' and self.thumb:
                t |= 1
            return self.call(t, ret_addr)
        if n == 'blx':
            return [f'{{ uint32_t _t = {R(0)}; c->r[14] = {hx(ret_addr)}; rt_call(c, _t); }}']
        if n == 'bx':
            if ins.reg_name(ops[0].reg) == 'lr':
                return ['return;']
            return [f'rt_call(c, {R(0)}); return;']
        if n in ('tbb', 'tbh'):
            m = ops[0].mem
            idx = self.reg(ins, m.index)
            cases = ' '.join(f'case {i}: goto L_{t:x};' for i, t in enumerate(self.tables[ins.address]))
            return [f'switch ({idx}) {{ {cases} default: rt_unimpl(c, {hx(ins.address)}, "jump table index out of range"); }}']

        # ---------------- moves
        if n in ('mov', 'mvn'):
            if ins.reg_name(ops[0].reg) == 'pc':
                if self.is_return(ins):
                    return ['return;']
                raise Unhandled('write to pc')
            v, cy = self.op2(ins, ops[1])
            v = f'~({v})' if n == 'mvn' else v
            s = [f'{self.dst(ins, ops[0])} = {v};' if not uf else f'{{ uint32_t _r = {v}; c->c = {cy}; {self.dst(ins, ops[0])} = _r; NZ(c, _r); }}']
            return s
        if n == 'movw':
            return [f'{self.dst(ins, ops[0])} = {hx(ops[1].imm & 0xFFFF)};']
        if n == 'movt':
            d = self.dst(ins, ops[0])
            return [f'{d} = ({d} & 0xffffu) | {hx((ops[1].imm & 0xFFFF) << 16)};']
        if n == 'adr':
            return [f'{self.dst(ins, ops[0])} = {hx(((self.pcval(ins) & ~3) + ops[1].imm))};']

        # ---------------- data processing
        if n in ('add', 'adc', 'sub', 'sbc', 'rsb', 'rsc', 'cmp', 'cmn', 'and', 'orr', 'eor', 'bic', 'orn', 'tst', 'teq'):
            if n in ('cmp', 'cmn', 'tst', 'teq'):
                a, (b, cy), d, uf = R(0), self.op2(ins, ops[1]), None, True
            elif len(ops) == 2:
                a, (b, cy), d = R(0), self.op2(ins, ops[1]), self.dst(ins, ops[0])
            else:
                a, (b, cy), d = R(1), self.op2(ins, ops[2]), self.dst(ins, ops[0])
                # Thumb addw/subw rd, pc, #imm12 is ADR (T2/T3): it reads Align(PC, 4). The register form `add rd, pc` reads PC
                # as is, and add.w/sub.w (T3, modified immediate) with Rn = pc are UNPREDICTABLE (none in the game).
                if self.thumb and ins.mnemonic.split('.')[0] in ('addw', 'subw') and ins.reg_name(ops[1].reg) == 'pc':
                    a = hx(self.pcval(ins) & ~3)
            arith = {'add': (a, b, '0'), 'adc': (a, b, 'c->c'), 'sub': (a, f'~({b})', '1'), 'cmp': (a, f'~({b})', '1'),
                     'cmn': (a, b, '0'), 'sbc': (a, f'~({b})', 'c->c'), 'rsb': (b, f'~({a})', '1'), 'rsc': (b, f'~({a})', 'c->c')}
            if n in arith:
                x, y, cin = arith[n]
                if uf:
                    e = f'ADDS(c, {x}, {y}, {cin})'
                else:
                    e = f'{x} + {y} + {cin}' if cin != '0' else f'{x} + {y}'
                return [f'{d} = {e};' if d else f'(void){e};']
            logic = {'and': f'{a} & {b}', 'orr': f'{a} | {b}', 'eor': f'{a} ^ {b}', 'bic': f'{a} & ~({b})',
                     'orn': f'{a} | ~({b})', 'tst': f'{a} & {b}', 'teq': f'{a} ^ {b}'}[n]
            if not uf:
                return [f'{d} = {logic};']
            st = f'{{ uint32_t _r = {logic}; c->c = {cy}; NZ(c, _r);' + (f' {d} = _r;' if d else '') + ' }'
            return [st]
        if n in ('lsl', 'lsr', 'asr', 'ror', 'rrx') and len(ops) == 2 and ops[1].type == ARM_OP_REG and ops[1].shift.type:
            v, cy = self.op2(ins, ops[1])                # ARM mode: mov rd, rm, <shift>
            d = self.dst(ins, ops[0])
            return [f'{d} = {v};' if not uf else f'{{ uint32_t _r = {v}; c->c = {cy}; {d} = _r; NZ(c, _r); }}']
        if n in ('lsl', 'lsr', 'asr', 'ror'):
            if len(ops) == 2:
                src, amt_op, d = R(0), ops[1], self.dst(ins, ops[0])
            else:
                src, amt_op, d = R(1), ops[2], self.dst(ins, ops[0])
            amt = str(amt_op.imm) if amt_op.type == ARM_OP_IMM else f'({self.reg(ins, amt_op.reg)} & 0xff)'
            k = n.upper()
            if not uf:
                return [f'{d} = {k}({src}, {amt});']
            return [f'{{ uint32_t _s = {src}, _n = {amt}; c->c = {k}_C(_s, _n, c->c); {d} = {k}(_s, _n); NZ(c, {d}); }}']
        if n == 'rrx':
            return [f'{{ uint32_t _s = {R(1)}; {self.dst(ins, ops[0])} = (c->c << 31) | (_s >> 1);' + (' c->c = _s & 1; NZ(c, ' + self.dst(ins, ops[0]) + ');' if uf else '') + ' }']

        # ---------------- multiply
        if n == 'mul':
            a, b = (R(1), R(2)) if len(ops) == 3 else (R(0), R(1))
            d = self.dst(ins, ops[0])
            return [f'{d} = {a} * {b};' + (f' NZ(c, {d});' if uf else '')]
        if n in ('mla', 'mls'):
            op = '+' if n == 'mla' else '-'
            return [f'{self.dst(ins, ops[0])} = {R(3)} {op} {R(1)} * {R(2)};']
        if n in ('umull', 'smull', 'umlal', 'smlal'):
            lo, hi = self.dst(ins, ops[0]), self.dst(ins, ops[1])
            if n[0] == 'u':
                p = f'(uint64_t){R(2)} * (uint64_t){R(3)}'
            else:
                p = f'(uint64_t)((int64_t)(int32_t){R(2)} * (int64_t)(int32_t){R(3)})'
            acc = f' + (((uint64_t){hi} << 32) | {lo})' if n.endswith('lal') else ''
            return [f'{{ uint64_t _p = {p}{acc}; {lo} = (uint32_t)_p; {hi} = (uint32_t)(_p >> 32); }}']

        # ---------------- bitfield / extend
        if n in ('ubfx', 'sbfx'):
            lsb, w = ops[2].imm, ops[3].imm
            if n == 'ubfx':
                return [f'{self.dst(ins, ops[0])} = ({R(1)} >> {lsb}) & {hx((1 << w) - 1)};']
            return [f'{self.dst(ins, ops[0])} = (uint32_t)((int32_t)({R(1)} << {32 - lsb - w}) >> {32 - w});']
        if n == 'bfi':
            lsb, w = ops[2].imm, ops[3].imm
            m = ((1 << w) - 1) << lsb
            d = self.dst(ins, ops[0])
            return [f'{d} = ({d} & {hx(~m)}) | (({R(1)} << {lsb}) & {hx(m)});']
        if n == 'bfc':
            lsb, w = ops[1].imm, ops[2].imm
            d = self.dst(ins, ops[0])
            return [f'{d} &= {hx(~(((1 << w) - 1) << lsb))};']
        if n in ('uxtb', 'uxth', 'sxtb', 'sxth', 'uxtab', 'uxtah', 'sxtab', 'sxtah'):
            acc = n in ('uxtab', 'uxtah', 'sxtab', 'sxtah')
            srcop = ops[2] if acc else ops[1]
            src, _ = self.shifted(ins, self.reg(ins, srcop.reg), srcop.shift)
            cast = {'b': ('uint8_t', 'int8_t'), 'h': ('uint16_t', 'int16_t')}[n[-1]][n[0] == 's']
            v = f'(uint32_t)({cast})({src})' if n[0] == 'u' else f'(uint32_t)(int32_t)({cast})({src})'
            return [f'{self.dst(ins, ops[0])} = ' + (f'{R(1)} + ' if acc else '') + f'{v};']
        if n == 'clz':
            return [f'{{ uint32_t _s = {R(1)}; {self.dst(ins, ops[0])} = _s ? __builtin_clz(_s) : 32; }}']
        if n == 'rev':
            return [f'{self.dst(ins, ops[0])} = __builtin_bswap32({R(1)});']
        if n == 'rev16':
            return [f'{{ uint32_t _s = {R(1)}; {self.dst(ins, ops[0])} = ((_s & 0x00ff00ffu) << 8) | ((_s >> 8) & 0x00ff00ffu); }}']
        if n == 'rbit':
            return [f'{self.dst(ins, ops[0])} = __builtin_bitreverse32({R(1)});']

        # ---------------- loads / stores
        if n in ('ldr', 'ldrb', 'ldrh', 'ldrsb', 'ldrsh', 'str', 'strb', 'strh', 'ldrex', 'strex',
                 'ldrexb', 'ldrexh', 'strexb', 'strexh'):
            return self.ldst(ins, n)
        if n in ('ldrd', 'strd', 'ldrexd', 'strexd'):
            return self.ldst_d(ins, n)
        if n in ('push', 'pop', 'ldm', 'ldmdb', 'stm', 'stmdb', 'stmib', 'ldmib', 'stmda', 'ldmda'):
            return self.ldst_m(ins, n)

        if n == 'mrc' and ins.op_str.replace(' ', '').lower().startswith('p15,#0,') and \
                ins.op_str.replace(' ', '').lower().endswith(',c13,c0,#3'):
            return [f'{self.dst(ins, ops[2] if len(ops) > 2 else ops[0])} = c->tpidruro;']
        if n == 'mrs':
            return [f'{self.dst(ins, ops[0])} = (c->n << 31) | (c->z << 30) | (c->c << 29) | (c->v << 28);']
        if n == 'msr' and ins.op_str.lower().startswith('apsr_nzcv'):
            return [f'{{ uint32_t _s = {R(1)}; c->n = _s >> 31; c->z = (_s >> 30) & 1; c->c = (_s >> 29) & 1; c->v = (_s >> 28) & 1; }}']

        # ---------------- VFP
        if n.startswith('v'):
            return self.vfp(ins, n)
        raise Unhandled('mnemonic')

    def mem_access(self, ins, memop, post_op):
        """Returns (pre_statements, addr_expr, post_statements) for single/dual transfers."""
        m = memop.mem
        base = self.reg(ins, m.base)
        lit = self.literal(ins, memop)
        if lit is not None:
            return [], hx(lit), [], lit
        if ins.post_index or post_op is not None:
            if post_op is None:
                off = '0'
            elif post_op.type == ARM_OP_IMM:
                off = hx(post_op.imm) if post_op.imm >= 0 and not post_op.subtracted else f'(0u - {hx(abs(post_op.imm))})'
            else:
                v, _ = self.shifted(ins, self.reg(ins, post_op.reg), post_op.shift)
                off = f'(0u - {v})' if post_op.subtracted else v
            return ['uint32_t _a = ' + base + ';'], '_a', [f'{base} = _a + {off};'], None
        a = self.addr(ins, memop)
        if ins.writeback:
            return [f'uint32_t _a = {a};', f'{base} = _a;'], '_a', [], None
        return [f'uint32_t _a = {a};'], '_a', [], None

    def ldst(self, ins, n):
        ops = ins.operands
        ex = n.startswith(('ldrex', 'strex'))
        if ex:
            size = {'b': 1, 'h': 2}.get(n[-1], 4)
            if n.startswith('ldrex'):
                pre, a, _, _ = self.mem_access(ins, ops[1], None)
                return ['{ ' + ' '.join(pre + [f'{self.dst(ins, ops[0])} = (uint32_t)LDREX(c, {a}, {size});']) + ' }']
            pre, a, _, _ = self.mem_access(ins, ops[2], None)
            return ['{ ' + ' '.join([f'uint32_t _v = {self.reg(ins, ops[1].reg)};'] + pre +
                                    [f'{self.dst(ins, ops[0])} = STREX(c, {a}, _v, {size});']) + ' }']
        if n.startswith('strex'):
            status, rt, memop, post = ops[0], ops[1], ops[2], None
        else:
            rt, memop = ops[0], ops[1]
            post = ops[2] if len(ops) > 2 else None
        pre, a, postst, lit = self.mem_access(ins, memop, post)
        kind = n.replace('ex', '') if ex else n
        is_load = kind.startswith('ldr')
        rtn = ins.reg_name(rt.reg)
        if is_load:
            if rtn == 'pc':
                LDR_PC[('table' if ins.address in self.tables else 'return' if self.is_return(ins) else 'tail jump')
                       + (' (arm)' if not self.thumb else ' (thumb)')] += 1
                if ins.address in self.tables:           # ldr pc, [pc, rN, lsl #2] (ldr_table)
                    cases = ' '.join(f'case {i}: goto L_{t:x};' for i, t in enumerate(self.tables[ins.address]))
                    return [f'switch ({self.reg(ins, memop.mem.index)}) {{ {cases} default: '
                            '{ ' + ' '.join(pre + ['uint32_t _t = ld32(' + a + ');', 'rt_call(c, _t); return;']) + ' } }']
                if self.is_return(ins):                  # ldr pc, [sp], #N: a pop {pc}, sp moves too
                    return ['{ ' + ' '.join(pre + postst + ['return;']) + ' }']
                # computed tail jump (e.g. through a vtable): the target returns to our caller
                return ['{ ' + ' '.join(pre + [f'uint32_t _t = ld32({a});'] + postst + ['rt_call(c, _t); return;']) + ' }']
            d = f'c->r[{REG[rtn]}]'
            if lit is not None and self.img.off(lit) is not None and lit < getattr(self.img, 'ro_end', SEG0_END) \
                    and lit >= getattr(self.img, 'base', 0):
                size = {'ldr': 4, 'ldrb': 1, 'ldrh': 2, 'ldrsb': 1, 'ldrsh': 2}[kind]
                raw = int.from_bytes(self.img.d[self.img.off(lit):self.img.off(lit) + size], 'little')
                if kind == 'ldrsb' and raw & 0x80: raw -= 0x100
                if kind == 'ldrsh' and raw & 0x8000: raw -= 0x10000
                return [f'{d} = {hx(raw)}; /* literal @{lit:#x} */']
            e = {'ldr': f'ld32({a})', 'ldrb': f'ld8({a})', 'ldrh': f'ld16({a})',
                 'ldrsb': f'(uint32_t)(int32_t)(int8_t)ld8({a})', 'ldrsh': f'(uint32_t)(int32_t)(int16_t)ld16({a})'}[kind]
            # load into a temp first: rt may equal the base register being written back
            return ['{ ' + ' '.join(pre + [f'uint32_t _v = {e};'] + postst + [f'{d} = _v;']) + ' }']
        v = self.reg(ins, rt.reg)
        e = {'str': f'st32({a}, _v);', 'strb': f'st8({a}, (uint8_t)_v);', 'strh': f'st16({a}, (uint16_t)_v);'}[kind]
        st = ['{ ' + ' '.join([f'uint32_t _v = {v};'] + pre + [e] + postst) + ' }']
        if ex:
            st.append(f'{self.dst(ins, status)} = 0; /* strex: single-threaded PoC, always succeeds */')
        return st

    def ldst_d(self, ins, n):
        ops = ins.operands
        if n == 'ldrexd':
            pre, a, _, _ = self.mem_access(ins, ops[2], None)
            return ['{ ' + ' '.join(pre + [f'uint64_t _x = LDREX(c, {a}, 8);',
                                           f'{self.dst(ins, ops[0])} = (uint32_t)_x; {self.dst(ins, ops[1])} = (uint32_t)(_x >> 32);']) + ' }']
        if n == 'strexd':
            pre, a, _, _ = self.mem_access(ins, ops[3], None)
            return ['{ ' + ' '.join([f'uint64_t _x = ((uint64_t){self.reg(ins, ops[2].reg)} << 32) | {self.reg(ins, ops[1].reg)};'] + pre +
                                    [f'{self.dst(ins, ops[0])} = STREX(c, {a}, _x, 8);']) + ' }']
        if n == 'strexd':
            status, r1, r2, memop, post = ops[0], ops[1], ops[2], ops[3], None
        else:
            r1, r2, memop = ops[0], ops[1], ops[2]
            post = ops[3] if len(ops) > 3 else None
        pre, a, postst, lit = self.mem_access(ins, memop, post)
        if n.startswith('ldr'):
            d1, d2 = self.dst(ins, r1), self.dst(ins, r2)
            return ['{ ' + ' '.join(pre + [f'uint32_t _v1 = ld32({a}), _v2 = ld32({a} + 4);'] + postst + [f'{d1} = _v1; {d2} = _v2;']) + ' }']
        st = ['{ ' + ' '.join([f'uint32_t _v1 = {self.reg(ins, r1.reg)}, _v2 = {self.reg(ins, r2.reg)};'] + pre +
                              [f'st32({a}, _v1); st32({a} + 4, _v2);'] + postst) + ' }']
        if n == 'strexd':
            st.append(f'{self.dst(ins, status)} = 0;')
        return st

    def ldst_m(self, ins, n):
        ops = ins.operands
        if n in ('push', 'pop'):
            base, regs, wb = 'c->r[13]', ops, True
            n = 'stmdb' if n == 'push' else 'ldm'
        else:
            base, regs, wb = self.reg(ins, ops[0].reg), ops[1:], ins.writeback
        names = [ins.reg_name(r.reg) for r in regs]
        k = len(names)
        start = {'ldm': '0', 'stm': '0', 'ldmib': '4', 'stmib': '4', 'ldmdb': f'(0u - {4 * k})', 'stmdb': f'(0u - {4 * k})',
                 'ldmda': f'(0u - {4 * k - 4})', 'stmda': f'(0u - {4 * k - 4})'}[n]
        final = f'+ {4 * k}' if n in ('ldm', 'stm', 'ldmib', 'stmib') else f'- {4 * k}'
        s = [f'uint32_t _a = {base} + {start};']
        ret = False
        if n.startswith('ld'):
            loads = []
            for i, rn in enumerate(names):
                if rn == 'pc':
                    ret = True
                    continue
                loads.append(f'c->r[{REG[rn]}] = ld32(_a + {4 * i});')
            if wb:
                s.append(f'{base} = {base} {final};')
            s += loads
        else:
            for i, rn in enumerate(names):
                s.append(f'st32(_a + {4 * i}, c->r[{REG[rn]}]);')
            if wb:
                s.append(f'{base} = {base} {final};')
        out = ['{ ' + ' '.join(s) + ' }']
        if ret:
            out.append('return;')
        return out

    # ------------------------------------------------------------ VFP
    def vreg(self, ins, r):
        nm = ins.reg_name(r)
        if nm is None:
            raise Unhandled('vfp/neon immediate form')
        if nm in REG:
            return 'r', REG[nm]
        if nm[0] == 's':
            return 's', int(nm[1:])
        if nm[0] == 'd':
            return 'd', int(nm[1:])
        if nm[0] == 'q':
            raise Unhandled('neon q')
        raise Unhandled(f'reg {nm}')

    def vfp(self, ins, n):
        ops, mn = ins.operands, ins.mnemonic.split('.')
        dt = mn[1:]                                           # data types, e.g. ['f32'] or ['s32','f32']
        if is_neon(ins, n, dt):
            return self.neon(ins, n, dt)

        def V(i):
            k, x = self.vreg(ins, ops[i].reg)
            return {'s': f'c->f.s[{x}]', 'd': f'c->f.d[{x}]', 'r': f'c->r[{x}]'}[k], k

        if n in ('vldr', 'vstr'):
            (v, k) = V(0)
            memop = ops[1]
            lit = self.literal(ins, memop)
            raw = 'su' if k == 's' else 'du'
            idx = v.split('[')[1]
            if lit is not None:
                size = 4 if k == 's' else 8
                val = int.from_bytes(self.img.d[self.img.off(lit):self.img.off(lit) + size], 'little')
                return [f'c->f.{raw}[{idx} = {val:#x}ull; /* literal @{lit:#x} */']
            a = self.addr(ins, memop)
            if n == 'vldr':
                return [f'c->f.{raw}[{idx} = {"ld32" if k == "s" else "ld64"}({a});']
            return [f'{"st32" if k == "s" else "st64"}({a}, c->f.{raw}[{idx});']
        if n in ('vpush', 'vpop', 'vldmia', 'vstmia', 'vstmdb', 'vldmdb'):
            if n in ('vpush', 'vpop'):
                base, regs, wb = 'c->r[13]', ops, True
                n = 'vstmdb' if n == 'vpush' else 'vldmia'
            else:
                base, regs, wb = self.reg(ins, ops[0].reg), ops[1:], ins.writeback
            kinds = [self.vreg(ins, r.reg) for r in regs]
            size = 4 if kinds[0][0] == 's' else 8
            tot = size * len(kinds)
            s = [f'uint32_t _a = {base}' + (f' - {tot};' if n.endswith('db') else ';')]
            for i, (k, x) in enumerate(kinds):
                raw = 'su' if k == 's' else 'du'
                if n.startswith('vld'):
                    s.append(f'c->f.{raw}[{x}] = {"ld32" if size == 4 else "ld64"}(_a + {size * i});')
                else:
                    s.append(f'{"st32" if size == 4 else "st64"}(_a + {size * i}, c->f.{raw}[{x}]);')
            if wb:
                s.append(f'{base} = {base} {"-" if n.endswith("db") else "+"} {tot};')
            return ['{ ' + ' '.join(s) + ' }']
        if n == 'vmov':
            if len(ops) == 2 and ops[1].type == ARM_OP_FP:
                d, k = V(0)
                return [f'{d} = {ops[1].fp!r}{"f" if k == "s" else ""};']
            if len(ops) == 2:
                (d, kd), (s, ks) = V(0), V(1)
                if kd == ks:
                    raw = {'s': 'su', 'd': 'du', 'r': None}[kd]
                    if raw:
                        return [f'c->f.{raw}[{d.split("[")[1]} = c->f.{raw}[{s.split("[")[1]};']
                    return [f'{d} = {s};']
                if kd == 'r' and ks == 's':
                    return [f'{d} = c->f.su[{s.split("[")[1]};']
                if kd == 's' and ks == 'r':
                    return [f'c->f.su[{d.split("[")[1]} = {s};']
            if len(ops) == 3:
                (a, ka), (b, kb), (x, kx) = V(0), V(1), V(2)
                if ka == 'd':     # vmov dN, rA, rB
                    return [f'c->f.du[{a.split("[")[1]} = ((uint64_t){x} << 32) | {b};']
                if kx == 'd':     # vmov rA, rB, dN
                    i = x.split('[')[1]
                    return [f'{a} = (uint32_t)c->f.du[{i}; {b} = (uint32_t)(c->f.du[{i} >> 32);']
            raise Unhandled('vmov form')
        if n in ('vadd', 'vsub', 'vmul', 'vdiv', 'vnmul', 'vmla', 'vmls', 'vnmla', 'vnmls'):
            (d, k), (a, _), (b, _) = V(0), V(1), V(2)
            if k not in 's d':
                raise Unhandled('vfp type')
            # ARM pseudocode order (FPNeg is a sign flip, also on NaNs); helpers apply ARM NaN rules
            T = 'S' if k == 's' else 'D'
            ADD, SUB, MUL = f'FADD{T}', f'FSUB{T}', f'FMUL{T}'
            p = f'{MUL}({a}, {b})'
            e = {'vadd': f'{ADD}({a}, {b})', 'vsub': f'{SUB}({a}, {b})', 'vmul': p, 'vdiv': f'FDIV{T}({a}, {b})',
                 'vnmul': f'-{p}', 'vmla': f'{ADD}({d}, {p})', 'vmls': f'{ADD}({d}, -{p})',
                 'vnmla': f'{ADD}(-{d}, -{p})', 'vnmls': f'{ADD}(-{d}, {p})'}[n]
            return [f'{d} = {e};']
        if n in ('vneg', 'vabs', 'vsqrt'):
            (d, k), (a, _) = V(0), V(1)
            f = 'f' if k == 's' else ''
            e = {'vneg': f'-{a}', 'vabs': f'fabs{f}({a})', 'vsqrt': f'FSQRT{"S" if k == "s" else "D"}({a})'}[n]
            return [f'{d} = {e};']
        if n in ('vcmp', 'vcmpe'):
            (a, _) = V(0)
            b = '0.0' if ops[1].type in (ARM_OP_FP, ARM_OP_IMM) else V(1)[0]
            return [f'VCMP(c, {a}, {b});']
        if n == 'vmrs':
            if ins.op_str.lower().startswith('apsr_nzcv'):
                return ['c->n = c->fpscr >> 31; c->z = (c->fpscr >> 30) & 1; c->c = (c->fpscr >> 29) & 1; c->v = (c->fpscr >> 28) & 1;']
            return [f'{self.dst(ins, ops[0])} = c->fpscr;']
        if n == 'vmsr':
            return [f'c->fpscr = {self.reg(ins, ops[-1].reg)};']
        if n in ('vcvtb', 'vcvtt') and len(ops) == 2:            # scalar half <-> single (FPSCR.AHP = 0)
            (d, kd), (a, ka) = V(0), V(1)
            di, ai = d.split('[')[1], a.split('[')[1]
            sh = 0 if n == 'vcvtb' else 16
            if dt == ['f32', 'f16']:
                return [f'{{ uint16_t _h = (uint16_t)(c->f.su[{ai} >> {sh}); __fp16 _f; memcpy(&_f, &_h, 2); c->f.s[{di} = (float)_f; }}']
            if dt == ['f16', 'f32']:
                return [f'{{ __fp16 _f = (__fp16)c->f.s[{ai}; uint16_t _h; memcpy(&_h, &_f, 2); '
                        f'c->f.su[{di} = (c->f.su[{di} & ~(0xffffu << {sh})) | ((uint32_t)_h << {sh}); }}']
        if n == 'vcvt' and len(ops) == 2 and len(dt) == 2:
            (d, kd), (a, ka) = V(0), V(1)
            to, frm = dt
            di = d.split('[')[1]
            ai = a.split('[')[1]
            if to in ('s32', 'u32') and frm in ('f32', 'f64'):
                fn = 'F2S32' if to == 's32' else 'F2U32'
                return [f'c->f.su[{di} = (uint32_t){fn}({a});']
            if to in ('f32', 'f64') and frm in ('s32', 'u32'):
                src = f'(int32_t)c->f.su[{ai}' if frm == 's32' else f'c->f.su[{ai}'
                return [f'{d} = ({"float" if to == "f32" else "double"}){src};']
            if {to, frm} == {'f32', 'f64'}:
                return [f'{d} = ({"float" if to == "f32" else "double"}){a};']
        raise Unhandled('vfp')

    # ------------------------------------------------------------ NEON (Advanced SIMD)
    def adv_imm(self, ins):
        """AdvSIMDExpandImm from the raw encoding: (64-bit value, op bit, cmode)."""
        b = ins.bytes
        if self.thumb:
            w = (b[0] | b[1] << 8) << 16 | (b[2] | b[3] << 8)
            i = (w >> 28) & 1
        else:
            w = int.from_bytes(b[:4], 'little')
            i = (w >> 24) & 1
        imm8 = i << 7 | ((w >> 16) & 7) << 4 | (w & 0xF)
        cmode, op = (w >> 8) & 0xF, (w >> 5) & 1
        k = cmode >> 1
        if k <= 3:
            v = imm8 << (8 * k); v |= v << 32
        elif k <= 5:
            v = imm8 << (8 * (k - 4)); v |= v << 16; v |= v << 32
        elif k == 6:
            v = (imm8 << 8 | 0xFF) if cmode & 1 == 0 else (imm8 << 16 | 0xFFFF); v |= v << 32
        elif cmode == 0xE and op == 0:
            v = imm8 * 0x0101010101010101
        elif cmode == 0xE:
            v = sum(0xFF << (8 * j) for j in range(8) if imm8 >> j & 1)
        elif op == 0:
            a7, a6 = imm8 >> 7, (imm8 >> 6) & 1
            f = a7 << 31 | (a6 ^ 1) << 30 | (0x1F if a6 else 0) << 25 | (imm8 & 0x3F) << 19
            v = f | f << 32
        else:
            raise Unhandled('neon imm (undefined cmode)')
        return v, op, cmode

    def neon(self, ins, n, dt):
        ops = ins.operands

        def di(op):                                       # d-register index of a d/q register operand
            nm = ins.reg_name(op.reg)
            if nm[0] == 'q':
                return 2 * int(nm[1:])
            if nm[0] == 'd':
                return int(nm[1:])
            raise Unhandled(f'neon reg {nm}')

        def isq(op):
            return ins.reg_name(op.reg)[0] == 'q'

        regs = [op for op in ops if op.type == ARM_OP_REG]
        q = int(any(isq(op) for op in regs if ins.reg_name(op.reg)[0] in 'dq'))
        t = dt[-1] if dt else ''                              # element type of the sources
        if t[:1].isdigit():
            t = 'i' + t                                       # size-only data type (vsli.64, vext.32)
        sz = int(''.join(ch for ch in t if ch.isdigit()) or 0)

        def src(i, qq=None):
            op = ops[i]
            if op.type == ARM_OP_IMM:
                if op.imm != 0:
                    raise Unhandled('neon non-zero compare immediate')
                return 'VIMM(0)'
            if op.vector_index != -1:
                if sz == 32 or t == 'f32':
                    return f'VS32(c, {di(op)}, {op.vector_index})'
                if sz == 16:
                    return f'VS16(c, {di(op)}, {op.vector_index})'
                raise Unhandled('neon scalar size')
            return f'VR(c, {di(op)}, {q if qq is None else qq})'

        def W(expr, i=0, qq=None):
            return [f'VW(c, {di(ops[i])}, {q if qq is None else qq}, {expr});']

        # ---- loads / stores of elements and structures
        if n[:4] in ('vld1', 'vst1', 'vld2', 'vst2'):
            return self.neon_ldst(ins, n, dt)

        # ---- moves between core registers and scalars, immediates
        if n == 'vmov':
            if len(ops) == 2 and ops[0].type == ARM_OP_REG and ops[1].type == ARM_OP_REG:
                a, b = ops
                an, bn = ins.reg_name(a.reg), ins.reg_name(b.reg)
                if an in REG and b.vector_index != -1:          # vmov.<dt> rT, Dn[x]
                    t0 = dt[-1] if dt else ''
                    e = {'32': ('uint32_t', 'uint32_t'), 'u16': ('uint16_t', 'uint32_t'), 's16': ('int16_t', 'int32_t'),
                         'u8': ('uint8_t', 'uint32_t'), 's8': ('int8_t', 'int32_t')}.get(t0)
                    if not e:
                        raise Unhandled('vmov scalar type')
                    eb = int(t0.lstrip('us')) // 8
                    return [f'{{ {e[0]} _e; memcpy(&_e, (uint8_t *)&c->f.du[{di(b)}] + {eb * b.vector_index}, {eb}); c->r[{REG[an]}] = (uint32_t)({e[1]})_e; }}']
                if bn in REG and a.vector_index != -1:          # vmov.<sz> Dd[x], rT
                    eb = sz // 8
                    return [f'{{ uint32_t _v = c->r[{REG[bn]}]; memcpy((uint8_t *)&c->f.du[{di(a)}] + {eb * a.vector_index}, &_v, {eb}); }}']
                if an[0] in 'dq' and bn[0] in 'dq':
                    return W(src(1))
            if len(ops) == 2 and ops[1].type in (ARM_OP_IMM, ARM_OP_FP):
                v, _, _ = self.adv_imm(ins)
                return W(f'VIMM({v:#x}ull)')
            raise Unhandled('neon vmov form')
        if n == 'vmvn':
            if ops[1].type in (ARM_OP_IMM, ARM_OP_FP):
                v, _, _ = self.adv_imm(ins)
                return W(f'VIMM({~v & 0xFFFFFFFFFFFFFFFF:#x}ull)')
            return W(f'vmvnq_u8({src(1)})')
        if n in ('vorr', 'vbic') and len(ops) == 2 and ops[1].type == ARM_OP_IMM:
            v, _, _ = self.adv_imm(ins)
            f = 'vorrq_u8' if n == 'vorr' else 'vbicq_u8'
            return W(f'{f}({src(0)}, VIMM({v:#x}ull))')
        if n == 'vdup':
            if ops[1].vector_index != -1:
                if sz == 32:
                    return W(src(1))
                if sz == 16:
                    return W(f'VS16(c, {di(ops[1])}, {ops[1].vector_index})')
                raise Unhandled('vdup size')
            r = self.reg(ins, ops[1].reg)
            k = {32: 'vdupq_n_u32', 16: 'vdupq_n_u16', 8: 'vdupq_n_u8'}[sz]
            return W(f'FROM_u{sz}({k}((uint{sz}_t){r}))')

        # ---- bitwise
        if n in ('vand', 'vorr', 'veor', 'vbic', 'vorn'):
            f = {'vand': 'vandq_u8', 'vorr': 'vorrq_u8', 'veor': 'veorq_u8', 'vbic': 'vbicq_u8', 'vorn': 'vornq_u8'}[n]
            return W(f'{f}({src(1)}, {src(2)})')
        if n in ('vbsl', 'vbit', 'vbif'):
            d, a, b = src(0), src(1), src(2)
            e = {'vbsl': f'vbslq_u8({d}, {a}, {b})', 'vbit': f'vbslq_u8({b}, {a}, {d})', 'vbif': f'vbslq_u8({b}, {d}, {a})'}[n]
            return W(e)

        # ---- permutes
        if n == 'vext':
            k = ops[3].imm * sz // 8
            if q:
                return W(f'vextq_u8({src(1)}, {src(2)}, {k})')
            return W(f'vcombine_u8(vext_u8(vget_low_u8({src(1)}), vget_low_u8({src(2)}), {k}), vdup_n_u8(0))')
        if n.startswith('vrev'):
            region = int(n[4:])
            if sz >= region:
                raise Unhandled('vrev size')
            return W(f'FROM_u{sz}(vrev{region}q_u{sz}(AS_u{sz}({src(1)})))')
        if n in ('vtrn', 'vzip', 'vuzp', 'vswp'):
            if n != 'vswp' and sz != 32:
                raise Unhandled(f'{n} size')
            f = {'vtrn': 'N_TRN32', 'vzip': 'N_ZIP32', 'vuzp': 'N_UZP32', 'vswp': 'N_SWP'}[n]
            return [f'{f}(c, {di(ops[0])}, {di(ops[1])}, {q});']

        # ---- float
        if t == 'f32' and len(dt) == 1:
            two = {'vadd': 'NF_ADD', 'vsub': 'NF_SUB', 'vmul': 'NF_MUL', 'vmax': 'NF_MAX', 'vmin': 'NF_MIN',
                   'vceq': 'NF_CEQ', 'vcge': 'NF_CGE', 'vcgt': 'NF_CGT', 'vacge': 'NF_ACGE', 'vacgt': 'NF_ACGT',
                   'vrecps': 'NF_RECPS', 'vrsqrts': 'NF_RSQRTS'}
            if n in two:
                return W(f'{two[n]}({src(1)}, {src(2)})')
            if n in ('vclt', 'vcle', 'vaclt', 'vacle'):        # reversed comparisons
                f = {'vclt': 'NF_CGT', 'vcle': 'NF_CGE', 'vaclt': 'NF_ACGT', 'vacle': 'NF_ACGE'}[n]
                return W(f'{f}({src(2)}, {src(1)})')
            if n in ('vmla', 'vmls'):
                return W(f'NF_{n[1:].upper()}({src(0)}, {src(1)}, {src(2)})')
            one = {'vneg': 'NF_NEG', 'vabs': 'NF_ABS', 'vrecpe': 'NF_RECPE', 'vrsqrte': 'NF_RSQRTE'}
            if n in one:
                return W(f'{one[n]}({src(1)})')
            if n == 'vpadd' and not q:
                return W(f'NF_PADD({src(1)}, {src(2)})')
            if n == 'vmov':
                return W(src(1))
            raise Unhandled('neon f32')
        if n == 'vcvt' and len(dt) == 2:
            to, frm = dt
            if (to, frm) == ('f16', 'f32'):
                return W(f'NF_CVT_F16F32({src(1, 1)})', qq=0)
            if (to, frm) == ('f32', 'f16'):
                return W(f'NF_CVT_F32F16({src(1, 0)})', qq=1)
            f = {('s32', 'f32'): 'NF_CVT_S32', ('u32', 'f32'): 'NF_CVT_U32',
                 ('f32', 's32'): 'NF_CVT_F32S', ('f32', 'u32'): 'NF_CVT_F32U'}.get((to, frm))
            if not f:
                raise Unhandled('neon vcvt type')
            if len(ops) == 3:                                  # fixed point, #fbits
                return W(f'{f}N({src(1)}, {ops[2].imm})')
            return W(f'{f}({src(1)})')
        if n in ('vrecpe', 'vrsqrte') and t == 'u32':
            return W(f'NU_{n[1:].upper()}({src(1)})')

        # ---- integer
        if t and t[0] in 'isu' and sz in (8, 16, 32, 64):
            u, s = f'u{sz}', f's{sz}'
            sg = s if t[0] == 's' else u
            if n in ('vadd', 'vsub') or (n == 'vmul' and sz < 64):
                return W(f'FROM_{u}({n}q_{u}(AS_{u}({src(1)}), AS_{u}({src(2)})))')
            if n in ('vmla', 'vmls') and sz < 64:
                return W(f'FROM_{u}({n}q_{u}(AS_{u}({src(0)}), AS_{u}({src(1)}), AS_{u}({src(2)})))')
            if n == 'vceq':
                return W(f'FROM_{u}(vceqq_{u}(AS_{u}({src(1)}), AS_{u}({src(2)})))')
            if n in ('vcgt', 'vcge'):
                return W(f'FROM_{u}({n}q_{sg}(AS_{sg}({src(1)}), AS_{sg}({src(2)})))')
            if n in ('vclt', 'vcle'):
                f = 'vcgt' if n == 'vclt' else 'vcge'
                return W(f'FROM_{u}({f}q_{sg}(AS_{sg}({src(2)}), AS_{sg}({src(1)})))')
            if n == 'vtst':
                return W(f'FROM_{u}(vtstq_{u}(AS_{u}({src(1)}), AS_{u}({src(2)})))')
            if n in ('vabs', 'vneg') and t[0] == 's':
                return W(f'FROM_{s}({n}q_{s}(AS_{s}({src(1)})))')
            if n in ('vshl', 'vshr') and ops[-1].type == ARM_OP_IMM:
                sh = ops[-1].imm
                if n == 'vshl':
                    return W(f'FROM_{u}(vshlq_n_{u}(AS_{u}({src(1)}), {sh}))')
                return W(f'FROM_{sg}(vshrq_n_{sg}(AS_{sg}({src(1)}), {sh}))')
            if n in ('vsli', 'vsri'):
                return W(f'FROM_{u}({n}q_n_{u}(AS_{u}({src(0)}), AS_{u}({src(1)}), {ops[2].imm}))')
            if n in ('vmovn', 'vqmovn', 'vqmovun'):             # Dd = narrow(Qm), sz = source element size
                h = sz // 2
                if n == 'vmovn':
                    srct, outt = u, f'u{h}'
                elif n == 'vqmovun':
                    srct, outt = s, f'u{h}'
                else:
                    srct, outt = (s, f's{h}') if t[0] == 's' else (u, f'u{h}')
                e = f'{n}_{srct}(AS_{srct}({src(1, 1)}))'
                return W(f'vcombine_u8(vreinterpret_u8_{outt}({e}), vdup_n_u8(0))', qq=0)
            if n == 'vpadd' and not q:
                return W(f'vcombine_u8(vreinterpret_u8_{u}(vpadd_{u}(vget_low_{u}(AS_{u}({src(1)})), vget_low_{u}(AS_{u}({src(2)})))), vdup_n_u8(0))')
        raise Unhandled('neon')

    def neon_ldst(self, ins, n, dt):
        import re
        ops = ins.operands
        k = next(i for i, op in enumerate(ops) if op.type == ARM_OP_MEM)
        lst = re.search(r'\{([^}]*)\}', ins.op_str).group(1).split(',')
        lst = [x.strip() for x in lst]
        idx = [int(re.match(r'd(\d+)', x).group(1)) for x in lst]
        lane = re.search(r'\[(\d*)\]', lst[0])
        eb = int(dt[-1].lstrip('iusf')) // 8 if dt else 8
        base = self.reg(ins, ops[k].mem.base)
        store = n.startswith('vst')
        if n.startswith(('vld1', 'vst1')):
            if any(b - a != 1 for a, b in zip(idx, idx[1:])):
                raise Unhandled('vld1/vst1 non-consecutive list')
            if lane is None:
                call, size = f'N_{"ST" if store else "LD"}1(c, {idx[0]}, {len(idx)}, _a);', 8 * len(idx)
            elif lane.group(1) == '':
                if store:
                    raise Unhandled('vst1 all lanes')
                call, size = f'N_LD1DUP(c, {idx[0]}, {len(idx)}, {eb}, _a);', eb
            else:
                if len(idx) != 1:
                    raise Unhandled('vld1 lane list')
                call, size = f'N_{"ST" if store else "LD"}1LANE(c, {idx[0]}, {lane.group(1)}, {eb}, _a);', eb
        else:
            if lane is not None:
                raise Unhandled('vld2/vst2 lane forms')
            if len(idx) == 2:
                nregs, inc = 1, idx[1] - idx[0]
            elif len(idx) == 4 and idx == list(range(idx[0], idx[0] + 4)):
                nregs, inc = 2, 2
            else:
                raise Unhandled('vld2/vst2 list')
            call, size = f'N_{"ST" if store else "LD"}2(c, {idx[0]}, {nregs}, {inc}, {eb}, _a);', 8 * len(idx)
        post = ''
        if len(ops) > k + 1 and ops[k + 1].type == ARM_OP_REG:
            post = f' {base} = _a + {self.reg(ins, ops[k + 1].reg)};'
        elif ins.writeback:
            post = f' {base} = _a + {size};'
        return [f'{{ uint32_t _a = {base}; {call}{post} }}']


def load(elf, js):
    global SEG0_END
    img = Image(elf, js)
    seg0 = img.segs[0]
    SEG0_END = seg0[2] + seg0[4]
    j = json.load(open(js))
    stubs = {}
    for lib in j['imports']:
        for nid, stub in lib['funcs']:
            stubs[int(stub, 16)] = ('hle', int(nid, 16), f"{lib['lib']}::{j.get('names', {}).get(nid, 'nid_' + nid[2:])}")
    return img, stubs


def fn_info(img, a):
    s, e = img.func_bounds(a)
    return s & ~1, e, s & 1


def emit(img, stubs, addrs, outdir):
    starts = [fn_info(img, a) for a in addrs]
    known = {s for s, _, _ in starts}
    hdr = ['#include "cpu.h"', ''] + [f'void f_{s:08x}(Cpu *c);' for s, _, _ in starts]
    body, stats = [], Counter()
    for s, e, t in starts:
        fl = FnLifter(img, s, e, t, known, stubs)
        lines = fl.lift()
        stats.update(fl.unhandled)
        body += [f'/* {s:#x}..{e:#x} {"thumb" if t else "arm"} */', f'void f_{s:08x}(Cpu *c) {{'] + lines + ['}', '']
    table = ['const FnEntry g_fn_table[] = {'] + [f'    {{ {hx(s)}, f_{s:08x} }},' for s in sorted(known)] + ['};',
             f'const uint32_t g_fn_count = {len(known)};']
    os.makedirs(outdir, exist_ok=True)
    with open(os.path.join(outdir, 'lifted.c'), 'w') as f:
        f.write('/* GENERATED by recomp/lift.py — do not edit */\n' + '\n'.join(hdr + [''] + body + table) + '\n')
    return stats


def stats_all(img, stubs, limit):
    tot, bad_fns, c, nins, errs = 0, 0, Counter(), 0, Counter()
    fns = img.fns[:-1][:limit] if limit else img.fns[:-1]
    known = {f & ~1 for f in fns}
    for f in fns:
        s, e, t = fn_info(img, f)
        fl = FnLifter(img, s, e, t, known, stubs)
        try:
            fl.lift()
        except Unhandled as ex:
            errs[str(ex).split('@')[0]] += 1
            bad_fns += 1
            continue
        except Exception as ex:  # decoder edge cases
            errs[type(ex).__name__] += 1
            bad_fns += 1
            continue
        tot += 1
        nins += len(fl.reachable)
        c.update(fl.unhandled)
        if fl.unhandled:
            bad_fns += 1
    print(f'functions attempted {len(fns)}, decoded {tot}, reachable instructions {nins}')
    print(f'functions with >=1 unhandled instruction or decode error: {bad_fns} ({bad_fns / len(fns):.1%})')
    print(f'unhandled instruction occurrences: {sum(c.values())} ({sum(c.values()) / max(nins, 1):.2%} of instructions)')
    print('decode errors:', dict(errs))
    print('ldr pc sites:', dict(LDR_PC))
    print('top unhandled mnemonics:')
    for k, v in c.most_common(40):
        print(f'  {v:7d}  {k}')


_LINK_CACHE = {}


def write_if_changed(path, text):
    """Keep the mtime of unchanged generated files, so make only recompiles what changed."""
    if os.path.exists(path) and open(path).read() == text:
        return
    with open(path, 'w') as f:
        f.write(text)


_PROBES = {int(x, 16) & ~1 for x in os.environ.get('NOVA_PROBE', '').split(',') if x.strip()}

# The game's own heap (Phantasy Star Nova, Aska Framework allocator; RESEARCH.md §23): these lifted functions get a
# wrapper that reports to rt_heap_hook (runtime/heaplog.c), which records nothing unless NOVA_HEAPLOG=1.
#   alloc(heap, size[, align]) -> r0 = user pointer: 0x81a19b9e (Memory_Alloc's), 0x81a197d4 (lock-free heaps),
#   0x81a188da (aligned); free(heap, block): 0x81a18da2, block = user pointer - 0x20, block+0 = its size + 0x20.
# Instruction hooks (whole-program link only): C appended after the lifted instruction at that address.
#   0x8178c5f4: game init stores the frame-rate target (30) into the timing object (+0xCC, RESEARCH.md §30);
#   rt_target_fps (hle_display.c) rewrites it from NOVA_FPS. The limiter sub_81a24692 waits 60/target vblanks.
_INSN_HOOKS = {0x8178c5f4: '{ uint32_t rt_target_fps(uint32_t); st32(c->r[0] + 0xccu, rt_target_fps(c->r[1])); }'}

_HEAP_HOOKS = {0x81a19b9e: 'alloc', 0x81a197d4: 'alloc', 0x81a188da: 'alloc', 0x81a18da2: 'free'}


def _link_worker(args):
    """Lift one chunk of functions to <outdir>/chunk_<k>.c (runs in a worker process)."""
    global COMMENTS, LINK
    k, items, linkjson, outdir, comments = args
    COMMENTS, LINK = comments, True
    if _LINK_CACHE.get('key') != (linkjson, outdir, os.path.getmtime(_extra_path(outdir)) if os.path.exists(_extra_path(outdir)) else 0):
        _LINK_CACHE['ctx'] = _link_context(linkjson, outdir)
        _LINK_CACHE['key'] = (linkjson, outdir, os.path.getmtime(_extra_path(outdir)) if os.path.exists(_extra_path(outdir)) else 0)
    imgs, stubs, known = _LINK_CACHE['ctx']
    body, stats, bad, unknown = [], Counter(), [], set()
    for mi, s, e, t in items:
        fl = FnLifter(imgs[mi], s, e, t, known, stubs)
        try:
            lines = fl.lift()
        except Exception as ex:                       # decoder edge case: keep the function, trap at run time
            bad.append((hex(s), f'{type(ex).__name__}: {ex}'))
            lines = [f'    rt_unimpl(c, {hx(s)}, "lift failed");']
        stats.update(fl.unhandled)
        unknown |= fl.unknown_targets
        if s in _PROBES:                              # NOVA_PROBE=addr,... at lift time: log entries (debug.c)
            lines = [f'    {{ void rt_probe(Cpu *, uint32_t); rt_probe(c, {hx(s)}); }}'] + lines
        if s in _HEAP_HOOKS:                          # heap history (heaplog.c): a wrapper around the lifted body
            kind = 1 if _HEAP_HOOKS[s] == 'free' else 0
            body += [f'static void f_{s:08x}_body(Cpu *c) {{'] + lines + ['}',
                     f'void f_{s:08x}(Cpu *c) {{',
                     '    void rt_heap_hook(Cpu *, int, uint32_t, uint32_t); extern int g_heaplog;',
                     '    uint32_t a1 = c->r[1];',
                     f'    if (g_heaplog && {kind}) rt_heap_hook(c, 1, a1 + 0x20, 0);',
                     f'    f_{s:08x}_body(c);',
                     f'    if (g_heaplog && !{kind}) rt_heap_hook(c, 0, c->r[0], a1);',
                     '}']
        else:
            body += [f'void f_{s:08x}(Cpu *c) {{'] + lines + ['}']
    write_if_changed(os.path.join(outdir, f'chunk_{k:03d}.c'),
                     '/* GENERATED by recomp/lift.py --link */\n#include "decls.h"\n' + '\n'.join(body) + '\n')
    return stats, bad, unknown


def _extra_path(outdir):
    return os.path.join(outdir, 'extra_entries.json')


def _link_context(linkjson, outdir):
    L = json.load(open(linkjson))
    imgs = [Image(m['elf'], None) for m in L['modules']]
    stubs = {}
    for a, st in L['stubs'].items():
        stubs[int(a, 16)] = ('lle', int(st['lle'], 16), f"{st['lib']}::{st['name']}") if 'lle' in st else \
            ('hle', int(st['hle'], 16), f"{st['lib']}::{st['name']}")
    known = set(stubs)
    for img in imgs:
        known.update(f & ~1 for f in img.fns[:-1])
    ep = _extra_path(outdir)
    extra = json.load(open(ep)) if os.path.exists(ep) else []
    known.update(int(a, 16) & ~1 for a in extra)
    return imgs, stubs, known


def emit_link(linkjson, outdir, jobs, chunk, comments):
    """Whole-program emission for a linked module set (see recomp/link.py).

    Function starts come from .ARM.exidx. Code without unwind entries (linker veneers `movw ip; movt ip;
    bx ip`, and the odd mid-function entry) is found from the lifted code itself: every direct call or
    tail call whose target starts no known function is recorded, becomes an *extra entry* lifted over
    [target, end of the enclosing function) (the enclosing function stays whole), and the lift repeats
    until no new target appears. Extra entries persist in <outdir>/extra_entries.json and go in trailing
    chunks, so the normal chunks keep their contents and need no recompiling."""
    from multiprocessing import Pool
    import bisect
    os.makedirs(outdir, exist_ok=True)
    for rnd in range(4):
        imgs, stubs, known = _link_context(linkjson, outdir)
        items = []
        for mi, img in enumerate(imgs):
            fns = img.fns
            for i in range(len(fns) - 1):
                s = fns[i] & ~1
                if s in stubs:
                    continue
                items.append((mi, s, fns[i + 1] & ~1, fns[i] & 1))
        ep = _extra_path(outdir)
        extra = sorted({int(a, 16) for a in (json.load(open(ep)) if os.path.exists(ep) else [])})
        xitems = []
        for a in extra:
            for mi, img in enumerate(imgs):
                k = [x & ~1 for x in img.fns]
                i = bisect.bisect_right(k, a & ~1) - 1
                if 0 <= i < len(k) - 1:
                    xitems.append((mi, a & ~1, k[i + 1], a & 1))
                    break
        hle = sorted({st[1] for st in stubs.values() if st[0] == 'hle'})
        hname = {st[1]: st[2] for st in stubs.values() if st[0] == 'hle'}
        write_if_changed(os.path.join(outdir, 'decls.h'),
                         '/* GENERATED by recomp/lift.py --link */\n#pragma once\n#include "cpu.h"\n#include <setjmp.h>\n'
                         'jmp_buf *rt_sj_enter(Cpu *c);\nvoid rt_sj_land(Cpu *c, uint32_t buf);\n' +
                         ''.join(f'void f_{a:08x}(Cpu *c);\n' for a in sorted(known)) +
                         ''.join(f'void hle_{n:08x}(Cpu *c);\n' for n in hle))
        chunks = [items[i:i + chunk] for i in range(0, len(items), chunk)]
        nmain = len(chunks)
        chunks += [xitems[i:i + chunk] for i in range(0, len(xitems), chunk)]
        stats, bad, unknown = Counter(), [], set()
        with Pool(jobs) as p:
            for st, b, u in p.imap_unordered(_link_worker, [(k if k < nmain else 900 + k - nmain, c, linkjson, outdir, comments)
                                                            for k, c in enumerate(chunks)]):
                stats.update(st)
                bad += b
                unknown |= u
        # targets inside some module's code that are not function starts yet
        new = set()
        for t in unknown:
            for img in imgs:
                k = [x & ~1 for x in img.fns]
                if k[0] <= (t & ~1) < k[-1] and (t & ~1) not in known:
                    new.add(t)
        print(f'round {rnd}: {len(items)} functions + {len(xitems)} extra entries; {len(new)} new entries')
        if not new:
            break
        json.dump(sorted(hex(a) for a in set(extra) | new), open(ep, 'w'), indent=0)
    # stub thunks (an import's address can be taken and called indirectly), weak HLE fallbacks, dispatch table
    L = ['/* GENERATED by recomp/lift.py --link */', '#include "decls.h"',
         'void rt_hle_missing(Cpu *c, uint32_t nid, const char *name);',
         'extern int g_trace;',
         'void rt_trace_import(Cpu *c, const char *name);',
         '#define IMP(n) do { if (__builtin_expect(g_trace > 1, 0)) rt_trace_import(c, n); } while (0)']
    for a in sorted(stubs):
        st = stubs[a]
        call = f'f_{st[1] & ~1:08x}(c);' if st[0] == 'lle' else f'hle_{st[1]:08x}(c);'
        if st[2] == LONGJMP:                    # restore the guest registers, then jump to the host setjmp frame
            call = f'uint32_t _b = c->r[0]; {call} rt_sj_land(c, _b);'
        L.append(f'void f_{a:08x}(Cpu *c) {{ IMP("{st[2]}"); {call} }}')
    for n in hle:
        L.append(f'__attribute__((weak)) void hle_{n:08x}(Cpu *c) {{ rt_hle_missing(c, {hx(n)}, "{hname[n]}"); }}')
    L.append('const FnEntry g_fn_table[] = {')
    L += [f'    {{ {hx(a)}, f_{a:08x} }},' for a in sorted(known)]
    L += ['};', f'const uint32_t g_fn_count = {len(known)};']
    L.append('const char *const g_hle_names[][2] = {')
    L += [f'    {{ "{n:08x}", "{hname[n]}" }},' for n in hle]
    L += ['    { 0, 0 } };']
    write_if_changed(os.path.join(outdir, 'thunks.c'), '\n'.join(L) + '\n')
    emit_boot(json.load(open(linkjson)), outdir)
    print(f'{len(items)} functions + {len(xitems)} extra entries in {len(chunks)} chunks, {len(stubs)} stubs, '
          f'{len(hle)} HLE NIDs -> {outdir}')
    print('unhandled:', dict(stats.most_common(10)), 'lift failures:', len(bad), bad[:5])


def emit_boot(L, outdir):
    """boot.c: module images and segments to load, module_start entries (dependencies first, the main
    module last), HLE variable slots, process param. Read by recomp/runtime/boot.c."""
    B = ['/* GENERATED by recomp/lift.py --link */', '#include "boot.h"', 'const BootModule g_boot_modules[] = {']
    order = L['modules'][1:] + L['modules'][:1]          # link.py lists the main module first
    pparam = 0
    for m in order:
        start = 0
        for e in m['exports']:
            for nid, a in e['funcs']:
                if e['lib'] == '(module)' and int(nid, 16) == 0x935CD196:
                    start = int(a, 16)
            for nid, a in e['vars']:
                if e['lib'] == '(module)' and int(nid, 16) == 0x70FBA1E7:
                    pparam = int(a, 16)
        segs = ', '.join(f'{{ {s[0]}u, {s[1]}u, {s[2]}u }}' for s in m['segments'])
        tls = m.get('tls') or {}
        tsz, tmem = int(tls.get('tls_filesz', '0'), 16), int(tls.get('tls_memsz', '0'), 16)
        tinit = int(m['segments'][0][0], 16) + int(tls.get('tls_start', '0'), 16) if tmem else 0
        uid = 0x5F000001 + 2 * len(B)   # outside the kernel-object UID range
        B.append(f'    {{ "{m["name"]}", "{m["elf"]}", {start:#x}u, {len(m["segments"])}, {{ {segs} }}, '
                 f'"{m.get("modname", m["name"])}", {tinit:#x}u, {tsz:#x}u, {tmem:#x}u, {uid:#x}u }},')
    B += ['};', f'const uint32_t g_boot_nmod = {len(order)};', f'const uint32_t g_process_param = {pparam:#x}u;',
          'const BootVar g_boot_vars[] = {']
    B += [f'    {{ {a}u, {v["nid"]}u, "{v["lib"]}::{v["name"]}" }},' for a, v in L['hle_vars'].items()]
    B += ['    { 0, 0, 0 } };']
    write_if_changed(os.path.join(outdir, 'boot.c'), '\n'.join(B) + '\n')


def emit_tests(spec_path, outdir):
    """Generate test_main.c from a step spec (see recomp/tests/poc.json)."""
    spec = json.load(open(spec_path))
    L = ['#include "cpu.h"', '#include <stdio.h>', 'int rt_init(const char *);', 'uint64_t rt_fnv(uint32_t, uint32_t);', '']
    fns = sorted({int(s['fn'], 16) & ~1 for s in spec['steps']})
    L += [f'void f_{a:08x}(Cpu *c);' for a in fns]
    L += ['', 'static void dump(Cpu *c, const char *name, uint64_t seq) {',
          '    printf("%s", name);',
          '    for (int i = 0; i < 14; i++) printf(" %08x", c->r[i]);',
          '    printf(" nzcv=%u%u%u%u", c->n, c->z, c->c, c->v);',
          '    for (int i = 0; i < 32; i++) printf(" %08x", c->f.su[i]);',
          '    for (int i = 16; i < 32; i++) printf(" %016llx", (unsigned long long)c->f.du[i]);',
          f'    printf(" data=%016llx stack=%016llx seq=%016llx\\n", (unsigned long long)rt_fnv({spec["hash_data"][0]}u, {spec["hash_data"][1]}u),',
          f'           (unsigned long long)rt_fnv({spec["hash_stack"][0]}u, {spec["hash_stack"][1]}u), (unsigned long long)seq);',
          '}', '',
          'int main(int argc, char **argv) {',
          '    if (argc < 2 || rt_init(argv[1])) { fprintf(stderr, "usage: test <elf>\\n"); return 1; }',
          '    static Cpu c;',
          f'    c.r[13] = {spec["sp"]}u; c.r[14] = {spec["lr"]}u;']
    for s in spec['steps']:
        L.append(f'    /* {s["name"]} */')
        for addr, words in s.get('mem32', {}).items():
            for i, w in enumerate(words):
                L.append(f'    st32({addr}u + {4 * i}, {int(w) & 0xFFFFFFFF}u);')
        for addr, fl in s.get('memf32', {}).items():
            for i, x in enumerate(fl):
                L.append(f'    {{ float _f = {float(x)!r}f; uint32_t _u; memcpy(&_u, &_f, 4); st32({addr}u + {4 * i}, _u); }}')
        rep = s.get('repeat', 1)
        L.append(f'    {{ uint64_t seq = 0xcbf29ce484222325ull; for (int k = 0; k < {rep}; k++) {{')
        for r, v in s.get('regs', {}).items():
            L.append(f'        c.r[{REG[r]}] = {int(str(v), 0) & 0xFFFFFFFF}u;')
        for r, v in s.get('sregs', {}).items():
            L.append(f'        c.f.s[{int(r[1:])}] = {float(v)!r}f;')
        L.append(f'        f_{int(s["fn"], 16) & ~1:08x}(&c);')
        L.append('        seq = (seq ^ c.r[0]) * 0x100000001b3ull; }')
        L.append(f'      dump(&c, "{s["name"]}", seq); }}')
    L += ['    return 0;', '}']
    with open(os.path.join(outdir, 'test_main.c'), 'w') as f:
        f.write('/* GENERATED by recomp/lift.py --tests */\n' + '\n'.join(L) + '\n')
    return [int(s['fn'], 16) for s in spec['steps']]


if __name__ == '__main__':
    a = sys.argv[1:]
    if a[0] == '--link':                  # lift.py --link <link.json> --out <dir> [--jobs N] [--chunk K] [--comments]
        emit_link(a[1], a[a.index('--out') + 1], int(a[a.index('--jobs') + 1]) if '--jobs' in a else os.cpu_count(),
                  int(a[a.index('--chunk') + 1]) if '--chunk' in a else 400, '--comments' in a)
        sys.exit(0)
    elf, js = a[0], a[1]
    img, stubs = load(elf, js)
    if '--stats' in a:
        lim = int(a[a.index('--limit') + 1]) if '--limit' in a else None
        stats_all(img, stubs, lim)
        sys.exit(0)
    out = a[a.index('--out') + 1]
    addrs = [int(x, 16) for x in a[2:] if x.startswith('0x')]
    if '--tests' in a:
        addrs += emit_tests(a[a.index('--tests') + 1], out)
    st = emit(img, stubs, sorted(set(addrs)), out)
    print(f'lifted {len(set(addrs))} functions -> {out}/lifted.c; unhandled: {dict(st) or "none"}')

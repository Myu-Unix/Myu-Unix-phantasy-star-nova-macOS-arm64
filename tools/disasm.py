#!/usr/bin/env python3
"""Annotated disassembler for the extracted NovaMRom ELF.

usage: disasm.py <elf> <elf.json> <addr> [<addr> ...] [--names names.json] [--raw N]

* Function bounds and ARM/Thumb mode come from .ARM.exidx (see exidx.py).
* Branch targets are annotated with import names (from self_info.py JSON, NIDs resolved
  with an optional nid map in the JSON 'names' field) or user labels (names.json: {"0xaddr": "name"}).
* movw/movt pairs and PC-relative literal loads are folded into constants and annotated
  with C strings / labels when they point into the image.
"""
import json, struct, sys
from capstone import Cs, CS_ARCH_ARM, CS_MODE_THUMB, CS_MODE_ARM
from capstone.arm import ARM_OP_IMM, ARM_OP_REG, ARM_OP_MEM



class Image:
    def __init__(self, elf, js, names=None):
        self.d = open(elf, 'rb').read()
        e_phoff, e_phnum = struct.unpack_from('<I', self.d, 28)[0], struct.unpack_from('<H', self.d, 44)[0]
        self.segs = [struct.unpack_from('<8I', self.d, e_phoff + 32 * i) for i in range(e_phnum)]
        self.segs = [p for p in self.segs if p[0] == 1]
        self.seg0_off, self.base = self.segs[0][1], self.segs[0][2]   # file offset / load address of segment 0
        self.ro_end = self.base + self.segs[0][4]                       # end of the read-only (R-X) segment
        j = json.load(open(js)) if js else {'imports': []}
        mi_off = struct.unpack_from('<I', self.d, 24)[0] & 0x3FFFFFFF
        mi = self.d[self.seg0_off + mi_off:self.seg0_off + mi_off + 0x5C]
        f = struct.unpack_from('<15I', mi, 32)
        self.exidx = (f[11], f[12])
        self.labels = {}
        for lib in j['imports']:
            for nid, stub in lib['funcs']:
                nm = j.get('names', {}).get(nid)
                self.labels[int(stub, 16)] = f"{lib['lib']}::{nm or 'nid_' + nid[2:]}"
        if names:
            self.labels.update({int(k, 16): v for k, v in json.load(open(names)).items()})
        self.fns = self._fns()

    def _fns(self):
        out = []
        for o in range(self.exidx[0], self.exidx[1], 8):
            a = struct.unpack_from('<I', self.d, self.seg0_off + o)[0] & 0x7FFFFFFF
            if a & 0x40000000: a -= 0x80000000
            out.append(self.base + o + a)
        return out  # last entry is the end sentinel

    def off(self, va):
        for p in self.segs:
            if p[2] <= va < p[2] + p[4]:
                return p[1] + va - p[2]
        return None

    def u32(self, va):
        o = self.off(va)
        return None if o is None else struct.unpack_from('<I', self.d, o)[0]

    def cstr(self, va, maxlen=96):
        o = self.off(va)
        if o is None: return None
        s = self.d[o:o + maxlen]
        if 0 not in s: return None
        s = s[:s.index(0)]
        if len(s) < 2 or any(c < 0x20 and c not in (9, 10, 13) or c > 0x7E for c in s): return None
        return s.decode()

    def func_bounds(self, va):
        """Return (start_with_thumb_bit, end) of the exidx function containing va."""
        import bisect
        k = [x & ~1 for x in self.fns]
        i = bisect.bisect_right(k, va & ~1) - 1
        return self.fns[i], self.fns[i + 1] & ~1

    def describe(self, v):
        if v in self.labels: return self.labels[v]
        if (v | 1) in self.labels: return self.labels[v | 1]
        if (v & ~1) in self.labels: return self.labels[v & ~1]
        s = self.cstr(v)
        if s is not None: return repr(s)
        if self.off(v) is not None: return f'&{v:#x}'
        return None

    def disasm(self, va):
        start, end = self.func_bounds(va)
        thumb = start & 1
        start &= ~1
        md = Cs(CS_ARCH_ARM, CS_MODE_THUMB if thumb else CS_MODE_ARM)
        md.detail = True
        o = self.off(start)
        lines = [f"; ---- {self.labels.get(start | thumb, f'sub_{start:x}')} @ {start:#x}..{end:#x} ({'thumb' if thumb else 'arm'}) ----"]
        regs = {}
        calls = []
        pc = start
        while pc < end:
            ins = next(md.disasm(self.d[o + pc - start:o + end - start], pc, 1), None)
            if ins is None:  # literal pool / data
                lines.append(f'  {pc:#x}: .word {self.u32(pc):#010x}')
                pc += 4
                continue
            note = ''
            m, ops = ins.mnemonic, ins.operands
            if m in ('bl', 'blx', 'b', 'b.w') and ops and ops[0].type == ARM_OP_IMM:
                t = ops[0].imm & 0xFFFFFFFF
                if m == 'bl' and thumb: t |= 1
                note = self.labels.get(t) or self.labels.get(t & ~1) or self.labels.get(t | 1) or ''
                if m.startswith('bl'): calls.append(t)
            elif m.startswith('movw') and ops[1].type == ARM_OP_IMM:
                regs[ops[0].reg] = ops[1].imm & 0xFFFF
            elif m.startswith('movt') and ops[1].type == ARM_OP_IMM and ops[0].reg in regs:
                v = ((ops[1].imm & 0xFFFF) << 16) | regs.pop(ops[0].reg)
                note = f'= {v:#x}' + (f'  {self.describe(v)}' if self.describe(v) else '')
            elif m.startswith('ldr') and len(ops) == 2 and ops[1].type == ARM_OP_MEM and ins.reg_name(ops[1].mem.base) == 'pc':
                lit = ((pc + (4 if thumb else 8)) & ~3) + ops[1].mem.disp
                v = self.u32(lit)
                if v is not None:
                    note = f'= [{lit:#x}] {v:#x}' + (f'  {self.describe(v)}' if self.describe(v) else '')
            lines.append(f'  {pc:#x}: {m:8s} {ins.op_str}' + (f'   ; {note}' if note else ''))
            pc += ins.size
        return '\n'.join(lines), calls


if __name__ == '__main__':
    a = sys.argv[1:]
    names = None
    if '--names' in a:
        i = a.index('--names'); names = a[i + 1]; del a[i:i + 2]
    img = Image(a[0], a[1], names)
    for x in a[2:]:
        print(img.disasm(int(x, 16))[0])

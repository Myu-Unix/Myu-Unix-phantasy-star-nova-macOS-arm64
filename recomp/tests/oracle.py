#!/usr/bin/env python3
"""Reference results for a test spec by running the ORIGINAL guest code in Unicorn (ARM emulator).
Prints lines in the same format as the generated test_main.c, so the two can be diffed.

usage: oracle.py <elf> <spec.json>
"""
import json, struct, sys
from unicorn import Uc, UC_ARCH_ARM, UC_MODE_THUMB, UC_PROT_ALL
from unicorn.arm_const import *

elf, spec = sys.argv[1], json.load(open(sys.argv[2]))
d = open(elf, 'rb').read()
phoff, phnum = struct.unpack_from('<I', d, 28)[0], struct.unpack_from('<H', d, 44)[0]
uc = Uc(UC_ARCH_ARM, UC_MODE_THUMB)
pg = lambda x: (x + 0xFFF) & ~0xFFF
for i in range(phnum):
    t, off, va, _, fs, ms, _, _ = struct.unpack_from('<8I', d, phoff + 32 * i)
    if t != 1: continue
    uc.mem_map(va & ~0xFFF, pg(va + ms) - (va & ~0xFFF), UC_PROT_ALL)
    uc.mem_write(va, d[off:off + fs])
uc.mem_map(0x6FF00000, 0x100000, UC_PROT_ALL)               # stack + test data
lr = int(spec['lr'], 0)
uc.mem_map(lr & ~0xFFF, 0x1000, UC_PROT_ALL)                # return trampoline page
# enable VFP/NEON: CPACR full access to cp10/cp11, FPEXC.EN
uc.reg_write(UC_ARM_REG_C1_C0_2, uc.reg_read(UC_ARM_REG_C1_C0_2) | (0xF << 20))
uc.reg_write(UC_ARM_REG_FPEXC, 0x40000000)
uc.reg_write(UC_ARM_REG_SP, int(spec['sp'], 0))

R = [UC_ARM_REG_R0 + i for i in range(13)] + [UC_ARM_REG_SP]
S = [UC_ARM_REG_S0 + i for i in range(32)]
D = [UC_ARM_REG_D16 + i for i in range(16)]
def fnv(a, n):
    h = 0xcbf29ce484222325
    for b in uc.mem_read(a, n):
        h = ((h ^ b) * 0x100000001b3) & 0xFFFFFFFFFFFFFFFF
    return h
for st in spec['steps']:
    for a, ws in st.get('mem32', {}).items():
        uc.mem_write(int(a, 0), struct.pack(f'<{len(ws)}I', *[w & 0xFFFFFFFF for w in ws]))
    for a, fs in st.get('memf32', {}).items():
        uc.mem_write(int(a, 0), struct.pack(f'<{len(fs)}f', *fs))
    seq = 0xcbf29ce484222325
    fn = int(st['fn'], 0)
    for _ in range(st.get('repeat', 1)):
        for r, v in st.get('regs', {}).items():
            uc.reg_write(UC_ARM_REG_R0 + int(r[1:]), int(str(v), 0) & 0xFFFFFFFF)
        for r, v in st.get('sregs', {}).items():
            uc.reg_write(UC_ARM_REG_S0 + int(r[1:]), struct.unpack('<I', struct.pack('<f', v))[0])
        uc.reg_write(UC_ARM_REG_LR, lr)
        uc.emu_start(fn if st.get('mode') == 'arm' else fn | 1, lr)
        seq = ((seq ^ uc.reg_read(UC_ARM_REG_R0)) * 0x100000001b3) & 0xFFFFFFFFFFFFFFFF
    cpsr = uc.reg_read(UC_ARM_REG_CPSR)
    nzcv = ''.join(str((cpsr >> b) & 1) for b in (31, 30, 29, 28))
    regs = ' '.join(f'{uc.reg_read(r) & 0xFFFFFFFF:08x}' for r in R)
    sregs = ' '.join(f'{uc.reg_read(r) & 0xFFFFFFFF:08x}' for r in S)
    sregs += ' ' + ' '.join(f'{uc.reg_read(r) & 0xFFFFFFFFFFFFFFFF:016x}' for r in D)
    hd, hs = [int(x, 0) for x in spec['hash_data']], [int(x, 0) for x in spec['hash_stack']]
    print(f"{st['name']} {regs} nzcv={nzcv} {sregs} data={fnv(*hd):016x} stack={fnv(*hs):016x} seq={seq:016x}")

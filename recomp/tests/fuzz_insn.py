#!/usr/bin/env python3
"""Instruction-level differential fuzzer: lifted C vs Unicorn, one guest instruction at a time.

usage: fuzz_insn.py <elf> <elf.json> <shapes.json> <builddir> [--trials N] [--filter SUBSTR] [--per-shape K]

<shapes.json> comes from tools/vscan.py: {shape: [count, ["0xADDR mnemonic ops", ...]]}. For every example
instruction, its real encoding (ARM or Thumb, as in the game) is copied into a snippet `insn; bx lr` at a
scratch address. Each snippet is run on N random states (registers, flags, FPSCR NZCV, d0-d31, an 8 KiB data
area) in Unicorn and in the lifted C, and everything is compared: r0-r14, NZCV, FPSCR, d0-d31 and a CRC of
the data area. Memory operands get base registers inside the data area. The first trials use small sets of
adversarial float values (denormals, NaN payloads, infinities, the FLT_MIN rounding edge).

PC-relative instructions and branches are skipped (they are covered by the function-level PoC).
"""
import json, os, random, re, struct, subprocess, sys, zlib
sys.path.insert(0, os.path.join(os.path.dirname(__file__), '..'))
sys.path.insert(0, os.path.join(os.path.dirname(__file__), '..', '..', 'tools'))
import lift
from capstone import Cs, CS_ARCH_ARM, CS_MODE_THUMB, CS_MODE_ARM
from capstone.arm import *
from unicorn import Uc, UC_ARCH_ARM, UC_MODE_THUMB, UC_MODE_ARM
from unicorn.arm_const import *

CODE, DATA, DSIZE, RET = 0x60000000, 0x61000000, 0x2000, 0x7fff0000
SNIP = 0x40
FPSCR_CUMULATIVE = 0x0800009F
# control flow (covered by the function-level PoC) and exclusives (a lone strex fails in Unicorn: no monitor)
SKIP = {'b', 'bl', 'blx', 'bx', 'cbz', 'cbnz', 'tbb', 'tbh', 'it', 'svc', 'bkpt', 'udf',
        'ldrex', 'strex', 'ldrexb', 'strexb', 'ldrexh', 'strexh', 'ldrexd', 'strexd', 'clrex'}
STATE = struct.Struct('<16I2I32Q')            # r0-r15, nzcv, fpscr, d0-d31
OUT = struct.Struct('<16I2I32QI')             # + data crc

SPECIAL = [0x00000000, 0x80000000, 0x7f800000, 0xff800000, 0x7fc00000, 0xffc00000, 0x7fd12345, 0x7f800001,
           0xff812345, 0x00000001, 0x007fffff, 0x80400000, 0x00800000, 0x80800000, 0x00800001, 0x7f7fffff,
           0xff7fffff, 0x3f800000, 0xbf800000, 0x3f000000, 0x40000000, 0x3f7fffff, 0x4f000000, 0xcf000000,
           0x4f800000, 0x5f000000, 0x3effffff, 0x7e800000, 0x1f800000, 0x00ffffff, 0x47000000]
EDGE = [0x3f7fffff, 0x00800000, 0x80800000, 0xbf7fffff, 0x7f800000, 0x00000000, 0x3f800001, 0x00800001]


def f32bits(x): return struct.unpack('<I', struct.pack('<f', x))[0]


def rand_f32(rng, pool=None):
    if pool:
        return rng.choice(pool)
    p = rng.random()
    if p < 0.35:
        return rng.choice(SPECIAL)
    if p < 0.8:
        return f32bits(rng.uniform(-1, 1) * 2.0 ** rng.randint(-20, 20))
    return rng.getrandbits(32)


def rand_d(rng, pool=None):
    if not pool and rng.random() < 0.15:
        x = rng.choice([0.0, -0.0, 1.0, -2.5, 1e300, -1e-300, 5e-324, float('inf'), float('nan'), 3.141592653589793,
                        rng.uniform(-1e6, 1e6), 2.0 ** 31, -2.0 ** 31 - 1, 4294967295.5])
        return struct.unpack('<Q', struct.pack('<d', x))[0]
    return rand_f32(rng, pool) | rand_f32(rng, pool) << 32


def rand_r(rng):
    p = rng.random()
    if p < 0.3:
        return rng.randint(0, 40)
    if p < 0.5:
        return rand_f32(rng)
    return rng.getrandbits(32)


class SnipImage:
    def __init__(self, blob): self.d = blob
    def off(self, va): return va - CODE if CODE <= va < CODE + len(self.d) else None


def collect(img, shapes, filt, per_shape):
    """Return [(shape, addr, thumb, bytes, ins)] for usable example instructions."""
    mds = {1: Cs(CS_ARCH_ARM, CS_MODE_THUMB), 0: Cs(CS_ARCH_ARM, CS_MODE_ARM)}
    for m in mds.values():
        m.detail = True
    out = []
    for shape, (cnt, exs) in shapes.items():
        if filt and filt not in shape:
            continue
        for ex in exs[:per_shape]:
            a = int(ex.split()[0], 16)
            s, _ = img.func_bounds(a)
            th = s & 1
            o = img.off(a)
            ins = next(mds[th].disasm(img.d[o:o + 4], a), None)
            if ins is None:
                continue
            if lift.iname(ins) in SKIP:
                continue
            if any(op.type == ARM_OP_MEM and ins.reg_name(op.mem.base) == 'pc' for op in ins.operands):
                continue
            if any(op.type == ARM_OP_REG and ins.reg_name(op.reg) == 'pc' for op in ins.operands):
                continue
            out.append((shape, a, th, bytes(ins.bytes), ins))
    return out


def mem_regs(ins):
    base, idx = set(), set()
    for i, op in enumerate(ins.operands):
        if op.type == ARM_OP_MEM:
            base.add(ins.reg_name(op.mem.base))
            if op.mem.index:
                idx.add(ins.reg_name(op.mem.index))
            if i + 1 < len(ins.operands) and ins.operands[i + 1].type == ARM_OP_REG:
                idx.add(ins.reg_name(ins.operands[i + 1].reg))
    n = lift.iname(ins)
    if n in ('vpush', 'vpop', 'push', 'pop'):
        base.add('sp')
    if n in ('vldmia', 'vstmia', 'vldmdb', 'vstmdb', 'ldm', 'stm', 'ldmdb', 'stmdb'):
        base.add(ins.reg_name(ins.operands[0].reg))
    return base, idx


def make_states(rng, snips, trials):
    states = []
    for _, _, th, _, ins in snips:
        base, idx = mem_regs(ins)
        per = []
        for t in range(trials):
            pool = EDGE if t < 4 else (SPECIAL if t < 8 else None)
            r = [rand_r(rng) for _ in range(16)]
            r[13], r[14] = DATA + 0x1000, RET
            for b in base:
                r[lift.REG[b]] = DATA + 0x1000 + 16 * rng.randint(-32, 32)
            for x in idx:
                r[lift.REG[x]] = 4 * rng.randint(0, 16)
            r[15] = 0
            nzcv = rng.getrandbits(4)
            fpscr = rng.getrandbits(4) << 28
            d = [rand_d(rng, pool) for _ in range(32)]
            per.append((r, nzcv, fpscr, d))
        states.append(per)
    return states


def run_unicorn(snips, states, data_imgs):
    res = []
    for k, (shape, a, th, b, ins) in enumerate(snips):
        uc = Uc(UC_ARCH_ARM, UC_MODE_THUMB if th else UC_MODE_ARM)
        uc.mem_map(CODE, 0x1000)
        uc.mem_map(DATA, 0x10000)
        uc.mem_map(RET, 0x1000)
        uc.reg_write(UC_ARM_REG_C1_C0_2, uc.reg_read(UC_ARM_REG_C1_C0_2) | (0xF << 20))
        uc.reg_write(UC_ARM_REG_FPEXC, 0x40000000)
        code = b + (b'\x70\x47' if th else b'\x1e\xff\x2f\xe1')
        uc.mem_write(CODE, code)
        per = []
        for t, (r, nzcv, fpscr, d) in enumerate(states[k]):
            uc.mem_write(DATA, data_imgs[t])
            for i in range(15):
                uc.reg_write(UC_ARM_REG_R0 + i if i < 13 else (UC_ARM_REG_SP if i == 13 else UC_ARM_REG_LR), r[i])
            cpsr = uc.reg_read(UC_ARM_REG_CPSR)
            uc.reg_write(UC_ARM_REG_CPSR, (cpsr & 0x0FFFFFFF) | nzcv << 28)
            uc.reg_write(UC_ARM_REG_FPSCR, fpscr)
            for i in range(32):
                uc.reg_write(UC_ARM_REG_D0 + i, d[i])
            try:
                uc.emu_start(CODE | th, CODE + len(b), count=1)
            except Exception as e:
                print(f'unicorn error {e} on {a:#x} {ins.mnemonic} {ins.op_str} r={[hex(x) for x in r[:15]]}', file=sys.stderr)
                per.append(None)
                continue
            ro = [uc.reg_read(UC_ARM_REG_R0 + i) & 0xFFFFFFFF for i in range(13)]
            ro += [uc.reg_read(UC_ARM_REG_SP) & 0xFFFFFFFF, uc.reg_read(UC_ARM_REG_LR) & 0xFFFFFFFF, 0]
            cp = uc.reg_read(UC_ARM_REG_CPSR)
            do = [uc.reg_read(UC_ARM_REG_D0 + i) & 0xFFFFFFFFFFFFFFFF for i in range(32)]
            crc = zlib.crc32(bytes(uc.mem_read(DATA, DSIZE)))
            per.append(OUT.pack(*ro, (cp >> 28) & 0xF, uc.reg_read(UC_ARM_REG_FPSCR) & 0xFFFFFFFF, *do, crc))
        res.append(per)
    return res


def lift_snips(snips, outdir):
    blob = bytearray(SNIP * len(snips))
    for k, (_, _, th, b, _) in enumerate(snips):
        code = b + (b'\x70\x47' if th else b'\x1e\xff\x2f\xe1')
        blob[SNIP * k:SNIP * k + len(code)] = code
    lift.SEG0_END = 0                                  # no literal folding in snippets
    body, ok = [], []
    for k, (shape, a, th, b, ins) in enumerate(snips):
        s = CODE                                       # same PC as in Unicorn (adr, pc operands)
        img = SnipImage(bytes(blob[SNIP * k:SNIP * (k + 1)]))
        fl = lift.FnLifter(img, s, s + len(b) + (2 if th else 4), th, set(), {})
        try:
            lines = fl.lift()
        except lift.Unhandled as e:
            fl.unhandled[str(e)] += 1
            lines = []
        ok.append(not fl.unhandled)
        body += [f'/* {shape}: {a:#x} {ins.mnemonic} {ins.op_str} */', f'static void s_{k}(Cpu *c) {{'] + \
                (lines if ok[-1] else ['    (void)c;']) + ['}']
    L = ['#include "cpu.h"', '#include <stdio.h>', '#include <stdlib.h>', '#include <sys/mman.h>', '#include <zlib.h>',
         'uint8_t *g_mem;', 'void rt_call(Cpu *c, uint32_t t) { (void)c; fprintf(stderr, "rt_call %x\\n", t); abort(); }',
         'void rt_hle(Cpu *c, uint32_t n, const char *s) { (void)c; (void)n; (void)s; abort(); }',
         'void rt_unimpl(Cpu *c, uint32_t a, const char *s) { (void)c; fprintf(stderr, "unimpl %x %s\\n", a, s); abort(); }',
         'const FnEntry g_fn_table[] = {{0, 0}}; const uint32_t g_fn_count = 0;', ''] + body
    L += ['static void (*const SNIPS[])(Cpu *) = {' + ', '.join(f's_{k}' for k in range(len(snips))) + '};',
          f'static const int OK[] = {{{", ".join(str(int(x)) for x in ok)}}};',
          'typedef struct { uint32_t r[16], nzcv, fpscr; uint64_t d[32]; } __attribute__((packed)) St;',
          'typedef struct { St s; uint32_t crc; } __attribute__((packed)) Out;',
          'int main(int argc, char **argv) {',
          '    g_mem = mmap(NULL, 1ull << 32, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);',
          '    FILE *in = fopen(argv[1], "rb"), *out = fopen(argv[2], "wb");',
          '    uint32_t ns, nt, ds; fread(&ns, 4, 1, in); fread(&nt, 4, 1, in); fread(&ds, 4, 1, in);',
          '    uint8_t *imgs = malloc((size_t)nt * ds); fread(imgs, ds, nt, in);',
          '    for (uint32_t k = 0; k < ns; k++) for (uint32_t t = 0; t < nt; t++) {',
          '        St s; fread(&s, sizeof s, 1, in);',
          f'        memcpy(g_mem + {DATA:#x}u, imgs + (size_t)t * ds, ds);',
          '        Cpu c; memset(&c, 0, sizeof c); memcpy(c.r, s.r, 64); c.n = s.nzcv >> 3 & 1; c.z = s.nzcv >> 2 & 1;',
          '        c.c = s.nzcv >> 1 & 1; c.v = s.nzcv & 1; c.fpscr = s.fpscr; memcpy(c.f.du, s.d, 256);',
          '        if (OK[k]) SNIPS[k](&c);',
          '        Out o; memcpy(o.s.r, c.r, 64); o.s.r[15] = 0; o.s.nzcv = c.n << 3 | c.z << 2 | c.c << 1 | c.v;',
          '        o.s.fpscr = c.fpscr; memcpy(o.s.d, c.f.du, 256);',
          f'        o.crc = (uint32_t)crc32(0, g_mem + {DATA:#x}u, ds);',
          '        fwrite(&o, sizeof o, 1, out);',
          '    }',
          '    fclose(out); return 0;', '}']
    with open(os.path.join(outdir, 'fuzz.c'), 'w') as f:
        f.write('/* GENERATED by recomp/tests/fuzz_insn.py */\n' + '\n'.join(L) + '\n')
    return ok


def main():
    a = sys.argv[1:]
    elf, js, shp, outdir = a[:4]
    trials = int(a[a.index('--trials') + 1]) if '--trials' in a else 40
    filt = a[a.index('--filter') + 1] if '--filter' in a else None
    per_shape = int(a[a.index('--per-shape') + 1]) if '--per-shape' in a else 4
    os.makedirs(outdir, exist_ok=True)
    img, _ = lift.load(elf, js)
    snips = collect(img, json.load(open(shp)), filt, per_shape)
    rng = random.Random(1234)
    data_imgs = [b''.join(struct.pack('<I', rand_f32(rng) if rng.random() < 0.7 else rng.getrandbits(32))
                          for _ in range(DSIZE // 4)) for _ in range(trials)]
    states = make_states(rng, snips, trials)
    ok = lift_snips(snips, outdir)
    rt = os.path.join(os.path.dirname(__file__), '..', 'runtime')
    subprocess.run(['clang', '-O2', '-std=c11', '-ffp-contract=off', '-w', f'-I{rt}'] + os.environ.get('FUZZ_CFLAGS', '').split() + [ '-o', os.path.join(outdir, 'fuzz'),
                    os.path.join(outdir, 'fuzz.c'), '-lz'], check=True)
    with open(os.path.join(outdir, 'states.bin'), 'wb') as f:
        f.write(struct.pack('<3I', len(snips), trials, DSIZE))
        f.write(b''.join(data_imgs))
        for per in states:
            for r, nzcv, fpscr, d in per:
                f.write(STATE.pack(*r, nzcv, fpscr, *d))
    subprocess.run([os.path.join(outdir, 'fuzz'), os.path.join(outdir, 'states.bin'), os.path.join(outdir, 'lifted.bin')], check=True)
    lifted = open(os.path.join(outdir, 'lifted.bin'), 'rb').read()
    ref = run_unicorn(snips, states, data_imgs)
    bad, unh, good = {}, [], 0
    names = [f'r{i}' for i in range(16)] + ['nzcv', 'fpscr'] + [f'd{i}' for i in range(32)] + ['mem']
    for k, (shape, a_, th, b, ins) in enumerate(snips):
        if not ok[k]:
            unh.append(f'{shape}  ({a_:#x} {ins.mnemonic} {ins.op_str})')
            continue
        for t in range(trials):
            o = (k * trials + t) * OUT.size
            if ref[k][t] is None:
                continue
            lv, uv = OUT.unpack_from(lifted, o), OUT.unpack(ref[k][t])
            # FPSCR cumulative exception flags (IOC DZC OFC UFC IXC IDC) and QC are not modelled
            diff = [i for i in range(len(lv)) if (lv[i] != uv[i] if i != 17 else (lv[i] ^ uv[i]) & ~FPSCR_CUMULATIVE)]
            if diff:
                if shape not in bad:
                    r, nzcv, fpscr, d = states[k][t]
                    ins_d = {**{f'r{i}': r[i] for i in range(16)}, 'nzcv': nzcv, 'fpscr': fpscr,
                             **{f'd{i}': d[i] for i in range(32)}}
                    det = ', '.join(f'{names[i]}: in={ins_d.get(names[i], 0):#x} lifted={lv[i]:#x} unicorn={uv[i]:#x}' for i in diff[:4])
                    sv = {f's{2 * i}': d[i] & 0xFFFFFFFF for i in range(32)}
                    sv.update({f's{2 * i + 1}': d[i] >> 32 for i in range(32)})
                    opin = ' '.join(f'{x}={sv[x]:#010x}' if x in sv else f'{x}={ins_d[x]:#x}' for x in
                                    re.findall(r'\b([sd]\d+|r\d+)\b', ins.op_str) if x in sv or x in ins_d)
                    bad[shape] = [0, f'{a_:#x} {ins.mnemonic} {ins.op_str} trial {t}: {det}\n      inputs: {opin}']
                bad[shape][0] += 1
            else:
                good += 1
    tot = sum(trials for k in range(len(snips)) if ok[k])
    print(f'{len(snips)} snippets ({sum(ok)} lifted), {tot} runs: {good} identical, {tot - good} differ')
    if unh:
        print(f'unhandled ({len(unh)}):')
        for u in unh:
            print('   ', u)
    for shape, (n, det) in sorted(bad.items()):
        print(f'MISMATCH {shape}: {n} runs; first: {det}')
    return 1 if bad or unh else 0


if __name__ == '__main__':
    sys.exit(main())

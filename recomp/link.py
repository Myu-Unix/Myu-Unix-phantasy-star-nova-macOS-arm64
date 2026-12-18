#!/usr/bin/env python3
"""Static "loader": place modules in the 4 GiB guest space, relocate, bind imports, write link.json.

usage: link.py <outdir> <name>=<elf>@<base> [...]        e.g.
       link.py out/link NovaMRom=out/patch.elf@0x81000000 SceLibc=out/modules/libc.elf@0xE0000000

For every module (in the order given):
  1. relocate it so that segment 0 loads at <base> (all segments keep their relative layout);
  2. read its module info, exports and imports from the relocated image;
Then, over all modules:
  3. function imports: every import stub is bound either to an export of a loaded module ("lle") or to
     an HLE implementation by NID ("hle"); the lifter turns stubs into thunks accordingly;
  4. variable imports: every MOVW/MOVT (or ABS32) reference listed in the import's reference table is
     patched with the variable's address: an export of a loaded module, or a slot in the HLE variable
     area (HLE_VARS, filled by the runtime);
  5. write <outdir>/<name>.elf (patched image, LOAD vaddrs updated) and <outdir>/link.json.
The lifter folds MOVW/MOVT and literal constants from these patched images, which is why binding has to
happen before lifting.
"""
import json, os, struct, sys
sys.path.insert(0, os.path.join(os.path.dirname(__file__), '..', 'tools'))
import sce_reloc

HLE_VARS = 0xF0000000           # guest area for variables exported by HLE libraries (one 0x100 slot each)


def u32(d, o): return struct.unpack_from('<I', d, o)[0]


class Mod:
    def __init__(self, name, d):
        self.name, self.d = name, d
        self.loads = [p for p in sce_reloc.segments(d) if p[0] == 1]

    def off(self, va):
        for p in self.loads:
            if p[2] <= va < p[2] + p[4]:
                return p[1] + va - p[2]
        return None

    def r32(self, va): return u32(self.d, self.off(va))

    def cstr(self, va):
        o = self.off(va)
        return self.d[o:self.d.index(0, o)].decode('latin1')

    def parse(self):
        d, seg0 = self.d, self.loads[0]
        e_entry = u32(d, 24)
        mi = self.loads[e_entry >> 30][1] + (e_entry & 0x3FFFFFFF)
        self.modname = d[mi + 4:mi + 31].split(b'\0')[0].decode()
        f = struct.unpack_from('<15I', d, mi + 32)
        k = dict(zip(['gp', 'exp_top', 'exp_end', 'imp_top', 'imp_end', 'nid', 'tls_start', 'tls_filesz', 'tls_memsz',
                      'module_start', 'module_stop', 'exidx_top', 'exidx_end', 'extab_top', 'extab_end'], f))
        base = seg0[2]
        self.info = {x: k[x] for x in ('tls_start', 'tls_filesz', 'tls_memsz')}
        # module_start/stop are offsets from segment 0 (0xFFFFFFFF/0 = none); keep the Thumb bit
        self.start = base + k['module_start'] if k['module_start'] not in (0, 0xFFFFFFFF) else None
        self.stop = base + k['module_stop'] if k['module_stop'] not in (0, 0xFFFFFFFF) else None
        self.exports, self.imports = [], []
        o = base + k['exp_top']
        while o < base + k['exp_end']:
            sz, ver, flags, nf = struct.unpack_from('<4H', d, self.off(o))
            nv, ntls, lnid, lname, nidt, entt = struct.unpack_from('<6I', d, self.off(o) + 8)
            nids = [self.r32(nidt + 4 * i) for i in range(nf + nv)]
            ents = [self.r32(entt + 4 * i) for i in range(nf + nv)]
            self.exports.append({'lib': self.cstr(lname) if lname else '(module)', 'funcs': list(zip(nids[:nf], ents[:nf])),
                                 'vars': list(zip(nids[nf:], ents[nf:]))})
            o += sz
        o = base + k['imp_top']
        while o < base + k['imp_end']:
            e = self.off(o)
            sz = struct.unpack_from('<H', d, e)[0]
            if sz == 0x24:
                _, ver, flags, nf, nv, ntls, _, lnid, lname, _, fnt, fet, vnt, vet = struct.unpack_from('<6H8I', d, e)
            else:
                _, ver, flags, nf, nv, ntls, lnid, lname, _, fnt, fet, vnt, vet, _ = struct.unpack_from('<4H10I', d, e)
            self.imports.append({'lib': self.cstr(lname),
                                 'funcs': [(self.r32(fnt + 4 * i), self.r32(fet + 4 * i)) for i in range(nf)],
                                 'vars': [(self.r32(vnt + 4 * i), self.r32(vet + 4 * i)) for i in range(nv)]})
            o += sz

    def var_refs(self, entry):
        """(code, address) pairs of one variable import's reference table."""
        hdr = self.r32(entry)
        n = (hdr >> 7) & 0x1FFFF
        base = self.loads[0][2]
        out = []
        for i in range(n):
            code, off = self.r32(entry + 4 + 8 * i), self.r32(entry + 8 + 8 * i)
            if code & 0xFF != 1:
                raise ValueError(f'{self.name}: var ref code {code:#x} at {entry:#x}')
            out.append((code >> 8, base + off))
        return out

    def patch(self, va, code, S):
        o = self.off(va)
        old = u32(self.d, o)
        new = sce_reloc.value(code, S, 0, va, old)
        if new is None:
            raise ValueError(f'{self.name}: var ref type {code} at {va:#x}')
        self.d[o:o + 4] = struct.pack('<I', new)


def main():
    outdir, specs = sys.argv[1], sys.argv[2:]
    nids = {}
    p = os.path.join(os.path.dirname(__file__), '..', 'out', 'nids.json')
    if os.path.exists(p):
        nids = {int(k, 16): v for k, v in json.load(open(p)).items()}
    mods = []
    for sp in specs:
        name, rest = sp.split('=', 1)
        elf, base = rest.split('@')
        base = int(base, 0)
        d = open(elf, 'rb').read()
        loads = [q for q in sce_reloc.segments(d) if q[0] == 1]
        delta = base - loads[0][2]
        if delta:
            d, codes, bad = sce_reloc.relocate(d, [q[2] + delta for q in loads])
            if bad:
                raise SystemExit(f'{name}: unhandled relocations {bad[:5]}')
        m = Mod(name, bytearray(d))
        m.parse()
        mods.append(m)
    # export table: (lib, nid) -> address, plus nid -> address fallback
    exp, expn = {}, {}
    for m in mods:
        for e in m.exports:
            for nid, a in e['funcs'] + e['vars']:
                exp[(e['lib'], nid)] = (m.name, a)
                expn.setdefault(nid, (m.name, a))
    # SceLibcParam is not exported by anyone: the loader takes it from the main module's process param
    # (module variable 0x70FBA1E7; word 11 = pointer to the SceLibcParam struct)
    libc_param = None
    for m in mods:
        for e in m.exports:
            for nid, a in e['vars']:
                if e['lib'] == '(module)' and nid == 0x70FBA1E7:
                    libc_param = (m.name, m.r32(a + 0x2C))
    stubs, hle_vars, var_slot, stats = {}, {}, {}, {}
    for m in mods:
        st = stats.setdefault(m.name, {'lle_funcs': 0, 'hle_funcs': 0, 'lle_vars': 0, 'hle_vars': 0, 'var_refs': 0})
        for imp in m.imports:
            for nid, stub in imp['funcs']:
                name = nids.get(nid, f'nid_{nid:08x}')
                hit = exp.get((imp['lib'], nid))
                if hit:
                    stubs[f'{stub:#x}'] = {'lle': f'{hit[1]:#x}', 'module': hit[0], 'lib': imp['lib'], 'nid': f'{nid:#010x}', 'name': name}
                    st['lle_funcs'] += 1
                else:
                    stubs[f'{stub:#x}'] = {'hle': f'{nid:#010x}', 'lib': imp['lib'], 'name': name}
                    st['hle_funcs'] += 1
            for nid, entry in imp['vars']:
                name = nids.get(nid, f'nid_{nid:08x}')
                hit = exp.get((imp['lib'], nid))
                if imp['lib'] == 'SceLibcParam' and libc_param:
                    hit = libc_param              # supplied by the loader from the process param
                if hit:
                    addr = hit[1]
                    st['lle_vars'] += 1
                else:
                    if nid not in var_slot:
                        var_slot[nid] = HLE_VARS + 0x100 * len(var_slot)
                        hle_vars[f'{var_slot[nid]:#x}'] = {'nid': f'{nid:#010x}', 'lib': imp['lib'], 'name': name}
                    addr = var_slot[nid]
                    st['hle_vars'] += 1
                for code, va in m.var_refs(entry):
                    m.patch(va, code, addr)
                    st['var_refs'] += 1
    os.makedirs(outdir, exist_ok=True)
    out = {'modules': [], 'stubs': stubs, 'hle_vars': hle_vars, 'hle_var_area': f'{HLE_VARS:#x}'}
    for m in mods:
        path = os.path.join(outdir, m.name + '.elf')
        open(path, 'wb').write(m.d)
        out['modules'].append({'name': m.name, 'modname': m.modname, 'elf': path,
                               'segments': [[f'{q[2]:#x}', f'{q[4]:#x}', f'{q[5]:#x}'] for q in m.loads],
                               'module_start': m.start and f'{m.start:#x}', 'module_stop': m.stop and f'{m.stop:#x}',
                               'tls': {k: f'{v:#x}' for k, v in m.info.items()},
                               'exports': [{'lib': e['lib'], 'funcs': [[f'{a:#010x}', f'{b:#x}'] for a, b in e['funcs']],
                                            'vars': [[f'{a:#010x}', f'{b:#x}'] for a, b in e['vars']]} for e in m.exports]})
    json.dump(out, open(os.path.join(outdir, 'link.json'), 'w'), indent=1)
    for k, v in stats.items():
        print(f'{k:10s} {v}')
    hl = {}
    for s in stubs.values():
        if 'hle' in s:
            hl.setdefault(s['lib'], set()).add(s['name'])
    print('HLE functions needed by library:', {k: len(v) for k, v in sorted(hl.items())}, 'total', sum(len(v) for v in hl.values()))
    print('HLE variables:', [(v['lib'], v['name']) for v in hle_vars.values()])


if __name__ == '__main__':
    main()

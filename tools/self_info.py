#!/usr/bin/env python3
"""Parse a PS Vita (fake-signed) SELF: dump headers, extract ELF, list module info/imports/exports."""
import struct, sys, json

path, out_elf = sys.argv[1], sys.argv[2]
d = open(path, 'rb').read()
u16 = lambda b, o: struct.unpack_from('<H', b, o)[0]
u32 = lambda b, o: struct.unpack_from('<I', b, o)[0]
u64 = lambda b, o: struct.unpack_from('<Q', b, o)[0]

assert d[:4] == b'SCE\0'
print('SCE version', u32(d, 4), 'sdk_type', hex(u16(d, 8)), 'header_type', u16(d, 10))
print('metadata_offset', hex(u32(d, 12)), 'header_len', hex(u64(d, 16)), 'elf_filesize', hex(u64(d, 24)))
ext = dict(zip(['self_filesize', 'unk', 'self_offset', 'appinfo', 'elf', 'phdr', 'shdr', 'seginfo', 'sceversion', 'ctrlinfo', 'ctrlinfo_size'],
               struct.unpack_from('<11Q', d, 0x20)))
print({k: hex(v) for k, v in ext.items()})
ai = ext['appinfo']
print('authid', hex(u64(d, ai)), 'vendor', hex(u32(d, ai + 8)), 'self_type', u32(d, ai + 12), 'sys_version', hex(u64(d, ai + 16)))
meta = d[u32(d, 12) + 0x20 - 0x20: u32(d, 12) + 0x100]
print('metadata all zero (fake-signed, no encryption):', not any(d[0x600:0x1000]))

hl = ext['header_len'] if 'header_len' in ext else u64(d, 16)
elf = d[u64(d, 16):]
assert elf[:4] == b'\x7fELF'
e_type, e_machine = u16(elf, 16), u16(elf, 18)
e_entry, e_phoff, e_shoff = u32(elf, 24), u32(elf, 28), u32(elf, 32)
e_phnum = u16(elf, 44)
print(f'ELF type {e_type:#x} machine {e_machine} entry {e_entry:#x} phnum {e_phnum} shoff {e_shoff:#x}')
nseg = e_phnum
segs = []
for i in range(e_phnum):
    p = struct.unpack_from('<8I', elf, e_phoff + 32 * i)
    segs.append(p)
    si = struct.unpack_from('<4Q', d, ext['seginfo'] + 32 * i)
    print(f'  phdr{i}: type {p[0]:#x} off {p[1]:#x} vaddr {p[2]:#x} paddr {p[3]:#x} filesz {p[4]:#x} memsz {p[5]:#x} flags {p[6]} align {p[7]:#x}'
          f' | seginfo off {si[0]:#x} len {si[1]:#x} compr {si[2]} encr {si[3]}')
    assert si[2] == 1 and si[3] == 2, 'segment compressed or encrypted'
# Rebuild ELF from segment info (robust even if layout differs)
size = max(p[1] + p[4] for p in segs)
out = bytearray(elf[:max(size, e_phoff + 32 * e_phnum)])
for i, p in enumerate(segs):
    si = struct.unpack_from('<4Q', d, ext['seginfo'] + 32 * i)
    out[p[1]:p[1] + p[4]] = d[si[0]:si[0] + si[1]]
open(out_elf, 'wb').write(out)
print('wrote', out_elf, len(out))

seg0 = segs[0]
base = seg0[2]
def rd(addr, n):
    for p in segs:
        if p[0] == 1 and p[2] <= addr < p[2] + p[4]:
            o = p[1] + addr - p[2]
            return out[o:o + n]
    raise KeyError(hex(addr))
def cstr(addr):
    s = rd(addr, 256)
    return s[:s.index(0)].decode('latin1')

mi_seg = e_entry >> 30
mi_off = e_entry & 0x3fffffff
mi = out[segs[mi_seg][1] + mi_off:][:0x5c]
attr, ver = u16(mi, 0), u16(mi, 2)
name = mi[4:31].split(b'\0')[0].decode()
f = struct.unpack_from('<15I', mi, 32)
keys = ['gp', 'exp_top', 'exp_end', 'imp_top', 'imp_end', 'module_nid', 'tls_start', 'tls_filesz', 'tls_memsz',
        'module_start', 'module_stop', 'exidx_top', 'exidx_end', 'extab_top', 'extab_end']
mid = dict(zip(keys, f))
print('module_info:', name, 'attr', hex(attr), 'ver', hex(ver), 'type', mi[31], {k: hex(v) for k, v in mid.items()})

result = {'module': name, 'imports': [], 'exports': []}
o = mid['exp_top']
while o < mid['exp_end']:
    e = rd(base + o, 0x20)
    sz, ver, flags, nf = struct.unpack_from('<4H', e)
    nv, ntls, lnid, lname, nidt, entt = struct.unpack_from('<6I', e, 8)
    ln = cstr(lname) if lname else '(module)'
    nids = [u32(rd(nidt + 4 * k, 4), 0) for k in range(nf + nv)]
    ents = [u32(rd(entt + 4 * k, 4), 0) for k in range(nf + nv)]
    result['exports'].append({'lib': ln, 'nid': hex(lnid), 'flags': hex(flags), 'funcs': nf, 'vars': nv,
                              'syms': [[hex(a), hex(b)] for a, b in zip(nids, ents)]})
    o += sz
o = mid['imp_top']
while o < mid['imp_end']:
    e = rd(base + o, 0x34)
    sz = u16(e, 0)
    if sz == 0x24:
        _, ver, flags, nf, nv, ntls, _, lnid, lname, _, fnt, fet, vnt, vet = struct.unpack_from('<6H8I', e)
    else:
        _, ver, flags, nf, nv, ntls, lnid, lname, _, fnt, fet, vnt, vet, _ = struct.unpack_from('<4H10I', e)
    fn = [u32(rd(fnt + 4 * k, 4), 0) for k in range(nf)]
    fe = [u32(rd(fet + 4 * k, 4), 0) for k in range(nf)]
    vn = [u32(rd(vnt + 4 * k, 4), 0) for k in range(nv)]
    result['imports'].append({'lib': cstr(lname), 'nid': hex(lnid), 'size': sz, 'flags': hex(flags),
                              'funcs': [[hex(a), hex(b)] for a, b in zip(fn, fe)], 'vars': [hex(x) for x in vn]})
    o += sz
json.dump(result, open(out_elf + '.json', 'w'), indent=1)
print('exports:', [(x['lib'], x['funcs'], x['vars']) for x in result['exports']])
print('imports:', len(result['imports']), 'libs,', sum(len(x['funcs']) for x in result['imports']), 'funcs,',
      sum(len(x['vars']) for x in result['imports']), 'vars')
for x in result['imports']:
    print(f"  {x['lib']:32s} {x['nid']:>11s} funcs {len(x['funcs']):4d} vars {len(x['vars'])}")

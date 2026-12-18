#!/usr/bin/env python3
"""Resolve import NIDs from self_info.py's JSON using a vitasdk/vita-headers checkout.
usage: resolve_nids.py <vita-headers dir> <eboot.elf.json> <out.md>   (needs pyyaml)"""
import yaml, glob, json, sys
hdr, js, outp = sys.argv[1:4]
nid = {}
def walk(o):
    if isinstance(o, dict):
        for k in ('functions', 'variables'):
            if isinstance(o.get(k), dict):
                nid.update({v: n for n, v in o[k].items() if isinstance(v, int)})
        for v in o.values(): walk(v)
for f in glob.glob(hdr + '/db/**/*.yml', recursive=True):
    try: walk(yaml.safe_load(open(f)))
    except Exception: pass
r = json.load(open(js)); out = []; tot = res = 0
for lib in r['imports']:
    names = []
    for n in [x[0] for x in lib['funcs']] + lib['vars']:
        tot += 1; v = int(n, 16)
        res += v in nid
        names.append(nid.get(v, '?' + n))
    out.append(f"### {lib['lib']} (NID {lib['nid']}, {len(names)})\n" + ', '.join(sorted(names)))
open(outp, 'w').write('\n\n'.join(out)); print('resolved', res, '/', tot)

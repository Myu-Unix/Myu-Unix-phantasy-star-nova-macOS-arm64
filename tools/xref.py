#!/usr/bin/env python3
"""Query the index built by index.py.

usage: xref.py <index.json> callers <addr>    functions that bl/blx <addr> (thumb bit ignored)
       xref.py <index.json> refs <value>      functions that materialise <value> via movw/movt
       xref.py <index.json> refs-range <lo> <hi>
"""
import json, sys
idx = json.load(open(sys.argv[1]))['fns']
cmd, args = sys.argv[2], [int(x, 16) for x in sys.argv[3:]]
for f, v in idx.items():
    if cmd == 'callers' and any((c & ~1) == (args[0] & ~1) for c in v['calls']):
        print(f)
    elif cmd == 'refs' and args[0] in v['consts']:
        print(f)
    elif cmd == 'refs-range':
        hits = [hex(c) for c in v['consts'] if args[0] <= c < args[1]]
        if hits: print(f, ' '.join(hits))

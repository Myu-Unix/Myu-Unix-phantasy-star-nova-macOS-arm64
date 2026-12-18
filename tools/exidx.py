import struct,sys,collections
# usage: exidx.py <elf> <exidx_top> <exidx_end> <module_start>  (offsets from module_info, hex)
from capstone import *
d=open(sys.argv[1],'rb').read()
SEG0_OFF,BASE=0xe0,0x81000000
top,end,ms=[int(x,16) for x in sys.argv[2:5]]
starts=[]
for o in range(top,end,8):
    a=struct.unpack_from('<I',d,SEG0_OFF+o)[0]
    off=a&0x7fffffff
    if off&0x40000000: off-=0x80000000
    starts.append(o+off)
s=sorted(set(starts))
print('exidx entries',len(starts),'unique fn starts',len(s),'min',hex(s[0]),'max',hex(s[-1]))
md=Cs(CS_ARCH_ARM,CS_MODE_THUMB)
code=d[SEG0_OFF+ms:SEG0_OFF+ms+0x40]
print('module_start @',hex(BASE+ms))
for i in md.disasm(code,BASE+ms): print(f'  {i.address:#x}: {i.mnemonic} {i.op_str}')
# disassemble whole text sample: count decodable thumb instrs in first fn ranges
bad=0;tot=0
for a,b in zip(s[:2000],s[1:2001]):
    n=0
    for i in md.disasm(d[SEG0_OFF+a:SEG0_OFF+b],BASE+a): n+=i.size
    tot+=b-a; bad+=(b-a)-n
print('sample 2000 fns: bytes',tot,'undecoded (data/literal pools/ARM-mode)',bad)

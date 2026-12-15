import sys;sys.path.insert(0,'.')
from lib import *
import capstone
md=capstone.Cs(capstone.CS_ARCH_ARM64,capstone.CS_MODE_ARM)
A=0x5340870
for line in open('prms.txt'):
    n,p=line.split(); p=int(p,16)
    slots=[ptr(A+48*p+8*k) for k in range(6)]
    s=slots[1]
    ins=["%s %s"%(i.mnemonic,i.op_str) for i in md.disasm(d[s:s+12],s)]
    print("%-75s 0x%04x set=%x op=%08x | %s"%(n,p,s,u32(s),' ; '.join(ins)))

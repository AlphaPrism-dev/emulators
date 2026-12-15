import sys; sys.argv=['x']
import os; sys.path.insert(0,os.path.dirname(os.path.abspath(__file__)))
from a64emu import *
FP=0x60000000; OUT=0x50000000
class Done(Exception): pass
def mk(payload, start, stop):
    c=CPU(stubs=dict(STUBS))
    def d(c): raise Done()
    c.stubs[stop]=d
    c.reads=[]
    orig=c.rd8
    def rd8(a):
        if FP+0xe4<=a<FP+0xe4+0x6ec: c.reads.append(a-FP-0xe4)
        return orig(a)
    c.rd8=rd8
    for i,b in enumerate(payload):
        if b: c.mem[FP+0xe4+i]=b
    c.r[29]=FP; c.sp=FP; c.r[19]=OUT; c.r[21]=FP+0xd0; c.r[22]=FP+0xb8; c.r[23]=FP+0x98
    c.r[20]=0; c.r[24]=0x98b7000
    return c
def run(payload,start,stop):
    c=mk(payload,start,stop)
    try: c.run(start)
    except Done: return 'ok',c
    except Fatal as e: return ('FATAL',e.args[0]),c
    return 'returned',c

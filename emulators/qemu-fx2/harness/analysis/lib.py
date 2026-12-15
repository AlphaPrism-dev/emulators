import struct
import os; REPO = os.environ.get("FX2_REPO") or os.path.abspath(__file__ + "/../../../../..")  # repo root
F=REPO + "/firmware/extracted_FX2_BODYDATA/firmware.tar_unpacked/0700_part_image/dev/nflasha15_unpacked/lib/appFw.so"
d=open(F,'rb').read()
def u32(o): return struct.unpack_from('<I',d,o)[0]
def i32(o): return struct.unpack_from('<i',d,o)[0]
def u64(o): return struct.unpack_from('<Q',d,o)[0]
# relocations
rel={}
import struct as S
# parse section headers to find .rela.dyn
e_shoff=u64(0x28); shentsize=S.unpack_from('<H',d,0x3a)[0]; shnum=S.unpack_from('<H',d,0x3c)[0]
for k in range(shnum):
    o=e_shoff+k*shentsize
    typ=u32(o+4); off=u64(o+0x18); sz=u64(o+0x20)
    if typ==4:
        for j in range(off,off+sz,24):
            r_off,r_info,r_add=S.unpack_from('<QQq',d,j)
            if (r_info&0xffffffff)==1027: rel[r_off]=r_add
def ptr(v):  # read pointer at vaddr v in rw segment
    if v in rel: return rel[v]
    return u64(v-0x10000) if v>=0x4f6b200 else u64(v)
def cstr(v):
    e=d.index(b'\0',v); return d[v:e].decode('latin1')
SYM=0x421b250; NAME=0x55bf798; RNG=0x4252a68
def sym(i): return i32(SYM+8*i), i32(SYM+8*i+4)
def name(i):
    p=ptr(NAME+8*i); return cstr(p) if p else None
def rng(i): return S.unpack_from('<HHiB',d,RNG+12*i) if False else (i32(RNG+12*i),i32(RNG+12*i+4),d[RNG+12*i+8])
def fo(v): return v-0x10000 if v>=0x4f6b200 else v
def U(v): return u32(fo(v))
def I(v): return i32(fo(v))

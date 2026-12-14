import struct,sys,pickle,os
import os; REPO = os.environ.get("FX2_REPO") or os.path.abspath(__file__ + "/../../../../..")  # repo root
F=REPO + "/firmware/extracted_FX2_BODYDATA/firmware.tar_unpacked/0700_part_image/dev/nflasha15_unpacked/lib/appFw.so"
d=open(F,'rb').read()
if not os.path.exists('w2b/rel.pkl'):
  e_shoff,=struct.unpack_from('<Q',d,0x28); shentsize,shnum,shstrndx=struct.unpack_from('<HHH',d,0x3a)
  rel={}
  for i in range(shnum):
    nm,typ,fl,addr,off,size=struct.unpack_from('<IIQQQQ',d,e_shoff+i*shentsize)
    if typ==4:
      for j in range(off,off+size,24):
        o,inf,a=struct.unpack_from('<QQq',d,j)
        if inf&0xffffffff==1027: rel[o]=a
  pickle.dump(rel,open('w2b/rel.pkl','wb'))
rel=pickle.load(open('w2b/rel.pkl','rb'))
def ptr(va): return rel.get(va)
def fo(va): return va-0x10000 if va>=0x4f6b200 else va
def cstr(va):
  o=fo(va); return d[o:d.index(b'\0',o)].decode('latin1')

import struct,sys
import os; REPO = os.environ.get("FX2_REPO") or os.path.abspath(__file__ + "/../../../../..")  # repo root
F=REPO + "/firmware/extracted_FX2_BODYDATA/firmware.tar_unpacked/0700_part_image/dev/nflasha15_unpacked/lib/appFw.so"
d=open(F,'rb').read()
def off(v): return v if v<0x4f6b200 else v-0x10000
# relocs
rel={}
o=0x100e0
while True:
    r_off,r_info,r_add=struct.unpack_from('<QQq',d,o)
    if (r_info&0xffffffff)!=0x403: 
        if r_info==0: break
        o+=24; 
        if o>0x100e0+0x3000000: break
        continue
    rel[r_off]=r_add; o+=24
def ptr(v):
    return rel.get(v, struct.unpack_from('<Q',d,off(v))[0])
def u32(v): return struct.unpack_from('<I',d,off(v))[0]
def i32(v): return struct.unpack_from('<i',d,off(v))[0]
def cstr(v):
    o=off(v); e=d.index(b'\0',o); return d[o:e].decode('latin1')
def sym(i): return i32(0x421b250+8*i), i32(0x421b250+8*i+4)
def name(i):
    p=ptr(0x55bf798+8*i); return cstr(p) if p else None

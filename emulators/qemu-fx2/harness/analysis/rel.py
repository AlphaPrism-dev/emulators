import struct,sys,pickle
import os; REPO = os.environ.get("FX2_REPO") or os.path.abspath(__file__ + "/../../../../..")  # repo root
B=REPO + "/firmware/extracted_FX2_BODYDATA/firmware.tar_unpacked/0700_part_image/dev/nflasha15_unpacked/lib/appFw.so"
d=open(B,'rb').read()
# section headers
shoff=struct.unpack_from('<Q',d,0x28)[0]; shentsize,shnum,shstrndx=struct.unpack_from('<HHH',d,0x3a)
secs=[struct.unpack_from('<IIQQQQIIQQ',d,shoff+i*shentsize) for i in range(shnum)]
strtab=secs[shstrndx][4]
name=lambda o:d[strtab+o:d.index(b'\0',strtab+o)].decode()
rel={}
for s in secs:
  n=name(s[0])
  print(n,hex(s[3]),hex(s[4]),hex(s[5]))
  if s[1]==4:
    for i in range(0,s[5],24):
      o,info,a=struct.unpack_from('<QQq',d,s[4]+i)
      if info&0xffffffff==1027: rel[o]=a
pickle.dump(rel,open('rel.pkl','wb'));print(len(rel))

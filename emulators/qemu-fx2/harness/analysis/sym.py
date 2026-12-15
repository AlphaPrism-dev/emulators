import struct,sys
import os; REPO = os.environ.get("FX2_REPO") or os.path.abspath(__file__ + "/../../../../..")  # repo root
F=REPO + "/firmware/extracted_FX2_BODYDATA/firmware.tar_unpacked/0700_part_image/dev/nflasha15_unpacked/lib/appFw.so"
d=open(F,'rb').read()
base=0x421b250; n=(0x4252a70-base)//8
T=[struct.unpack_from('<ii',d,base+8*i) for i in range(n)]
from collections import Counter
print(Counter(k for k,_ in T).most_common(20))
for i,(k,e) in enumerate(T):
    if e==0xfe6: print('idx',hex(i),i,'kind',k)
# kind runs
runs=[];prev=None
for i,(k,e) in enumerate(T):
    if k!=prev: runs.append((i,k)); prev=k
print(len(runs), runs[:40])
print(T[-3:])
# values with ext 2 near? ids 0x3d5a etc
for v in (0x3d5a,0x1816,0x3da1,0x5dc,0x5ce,361):
    print(hex(v),T[v])

import struct,sys,re
import os; REPO = os.environ.get("FX2_REPO") or os.path.abspath(__file__ + "/../../../../../..")  # repo root
A=REPO + "/firmware/extracted_FX2_BODYDATA/firmware.tar_unpacked/0700_part_image/dev/nflasha15_unpacked/lib/appFw.so"
d=open(A,'rb').read()
# string offsets of BKID_APP_ names
strs={m.start():m.group().decode() for m in re.finditer(rb'BKID_APP_[A-Z0-9_]+(?=\x00)',d)}
print(len(strs),file=sys.stderr)
# scan for 16-byte entries {u32 idx, u32 len, u64 ptr} where ptr in strs (vaddr==fileoff assumed for rodata) and len==strlen+1
out={}
for off in range(0,len(d)-16,8):
    idx,ln,p=struct.unpack_from('<IIQ',d,off)
    if p in strs and ln==len(strs[p])+1:
        out[idx]=strs[p]
print(len(out),file=sys.stderr)
for k in sorted(out): print('%x %s'%(k,out[k]))

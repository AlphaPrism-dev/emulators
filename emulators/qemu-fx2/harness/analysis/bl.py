import struct,sys
import os; REPO = os.environ.get("FX2_REPO") or os.path.abspath(__file__ + "/../../../../..")  # repo root
B=REPO + "/firmware/extracted_FX2_BODYDATA/firmware.tar_unpacked/0700_part_image/dev/nflasha15_unpacked/lib/appFw.so"
d=open(B,'rb').read()
lo,hi=0x1993260,0x1993260+0x20c0368
ws=struct.unpack_from('<%dI'%((hi-lo)//4),d,lo)
tg=[int(x,16) for x in sys.argv[1:]]
for i,w in enumerate(ws):
  if (w&0x7c000000)==0x14000000:
    imm=w&0x3ffffff
    if imm&(1<<25): imm-=1<<26
    t=lo+4*i+imm*4
    if t in tg: print(hex(t),'<-',hex(lo+4*i),'bl' if w>>31 else 'b')

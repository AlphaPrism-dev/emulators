import struct,sys
import os; REPO = os.environ.get("FX2_REPO") or os.path.abspath(__file__ + "/../../../../..")  # repo root
B=REPO + "/firmware/extracted_FX2_BODYDATA/firmware.tar_unpacked/0700_part_image/dev/nflasha15_unpacked/lib/appFw.so"
d=open(B,'rb').read()
lo,hi=0x1993260,0x1993260+0x20c0368
ws=struct.unpack_from('<%dI'%((hi-lo)//4),d,lo)
tgt=int(sys.argv[1],16); page=tgt&~0xfff; off=tgt&0xfff
for i,w in enumerate(ws):
  if (w&0x9f000000)==0x90000000:
    pc=lo+4*i; imm=((w>>29)&3)|(((w>>5)&0x7ffff)<<2)
    if imm&(1<<20): imm-=1<<21
    if (pc&~0xfff)+(imm<<12)==page:
      rd=w&31
      for j in range(1,6):
        w2=ws[i+j]
        if (w2&0xffc00000)==0x91000000 and ((w2>>5)&31)==rd and ((w2>>10)&0xfff)==off: print(hex(pc),hex(lo+4*(i+j)))

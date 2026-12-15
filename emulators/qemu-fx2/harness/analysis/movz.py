import struct,sys
import os; REPO = os.environ.get("FX2_REPO") or os.path.abspath(__file__ + "/../../../../..")  # repo root
B=REPO + "/firmware/extracted_FX2_BODYDATA/firmware.tar_unpacked/0700_part_image/dev/nflasha15_unpacked/lib/appFw.so"
d=open(B,'rb').read()
lo,hi=0x1993260,0x1993260+0x20c0368
ws=struct.unpack_from('<%dI'%((hi-lo)//4),d,lo)
for imm in [int(x,16) for x in sys.argv[1:]]:
  hits=[lo+4*i for i,w in enumerate(ws) if (w&0x7fffffe0)==(0x52800000|imm<<5)]
  print(hex(imm),len(hits),[hex(h) for h in hits[:60]])

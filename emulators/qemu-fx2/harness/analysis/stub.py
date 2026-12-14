import pickle,struct
rel=pickle.load(open('rel.pkl','rb'))
import os; REPO = os.environ.get("FX2_REPO") or os.path.abspath(__file__ + "/../../../../..")  # repo root
B=REPO + "/firmware/extracted_FX2_BODYDATA/firmware.tar_unpacked/0700_part_image/dev/nflasha15_unpacked/lib/appFw.so"
d=open(B,'rb').read()
for i in [0x2b,0x31d,0x4ca,0x4d8,0x41]:
  s=rel.get(0x53341e0+8*i); g=struct.unpack_from('<i',d,0x4a05e40+4*i)[0]
  print(hex(i),hex(s) if s else None,'group',g)

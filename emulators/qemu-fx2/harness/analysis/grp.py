import pickle,struct
rel=pickle.load(open('rel.pkl','rb'))
import os; REPO = os.environ.get("FX2_REPO") or os.path.abspath(__file__ + "/../../../../..")  # repo root
B=REPO + "/firmware/extracted_FX2_BODYDATA/firmware.tar_unpacked/0700_part_image/dev/nflasha15_unpacked/lib/appFw.so"
d=open(B,'rb').read()
from collections import defaultdict
g=defaultdict(list)
for i in range(0x600):
  if not rel.get(0x53341e0+8*i): continue
  g[struct.unpack_from('<i',d,0x4a05e40+4*i)[0]].append(i)
for k in (0,2,6,10): print(k,len(g[k]),[hex(x) for x in g[k]][:40])

import pickle,struct,sys
rel=pickle.load(open('rel.pkl','rb'))
import os; REPO = os.environ.get("FX2_REPO") or os.path.abspath(__file__ + "/../../../../..")  # repo root
B=REPO + "/firmware/extracted_FX2_BODYDATA/firmware.tar_unpacked/0700_part_image/dev/nflasha15_unpacked/lib/appFw.so"
d=open(B,'rb').read()
def cstr(va):
  o=va if va<0x4f6b200 else va-0x10000
  return d[o:d.index(b'\0',o)].decode(errors='replace')
for g in sys.argv[1:]:
  g=int(g,16); vt=rel.get(g,g)
  ti=rel.get(vt+8); nm=rel.get(ti+8) if ti else None
  run=rel.get(vt+0x10+0x10)
  print(hex(g),'vt',hex(vt),'ti',hex(ti or 0),cstr(nm) if nm else '?','run',hex(run or 0), 'slots',[hex(rel.get(vt+0x10+8*k,0)) for k in range(6)])

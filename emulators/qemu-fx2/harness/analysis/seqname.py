# seqname.py <id>...: sequence id -> class name (enqueue stub table v 0x53341e0 -> stub -> wrapper -> ctor -> vtable -> typeinfo name)
import pickle,re,sys,subprocess,os
SP=os.path.dirname(os.path.abspath(__file__))
rel=pickle.load(open(SP+'/rel.pkl','rb'))
import os; REPO = os.environ.get("FX2_REPO") or os.path.abspath(__file__ + "/../../../../..")  # repo root
B=REPO + "/firmware/extracted_FX2_BODYDATA/firmware.tar_unpacked/0700_part_image/dev/nflasha15_unpacked/lib/appFw.so"
d=open(B,'rb').read()
def dis(a,n=60):
    o=subprocess.run(['grep','-m1','-A%d'%n,'^ *%x:'%a,SP+'/full_appfw.dis'],capture_output=True,text=True).stdout
    return [l.split(':',1)[1].strip().replace('\t',' ') for l in o.splitlines() if ':' in l]
def tgt(ins,op):
    for i in ins:
        m=re.match(op+r'\s+0x([0-9a-f]+)',i)
        if m: return int(m.group(1),16)
def name(i):
    stub=rel.get(0x53341e0+8*i)
    if not stub: return '?'
    w=tgt(dis(stub,12),'b')
    ins=dis(w,20); k=next(j for j,x in enumerate(ins) if '_Znwm' in x)
    ctor=tgt(ins[k+1:],'bl')
    c=dis(ctor,400)+dis(w,300); r=[]
    for j in range(len(c)-3):
        m1=re.match(r'adrp\s+(x\d+), 0x([0-9a-f]+)',c[j]); m2=re.match(r'ldr\s+(x\d+), \[(x\d+), #0x([0-9a-f]+)\]',c[j+1])
        if m1 and m2 and c[j+3].startswith('str') and re.search(r'\[x\d+\]$',c[j+3]):
            vt=rel[int(m1.group(2),16)+int(m2.group(3),16)]
            ti=rel[vt+8]; nm=rel[ti+8]
            r.append(d[nm:d.index(b'\0',nm)].decode())
    r=[x for x in r if 'i_sequence' not in x]
    return r[0] if r else '?ctor %x'%ctor
for a in sys.argv[1:]:
    i=int(a,16)
    try: print(hex(i),name(i))
    except Exception as e: print(hex(i),'err',e)

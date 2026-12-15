import re,os,pickle
import os; REPO = os.environ.get("FX2_REPO") or os.path.abspath(__file__ + "/../../../../..")  # repo root
FD=REPO + "/artifacts/analysis/decompiled/appFw/functions/"
fs,calls=pickle.load(open('cg.pkl','rb'))
pat=re.compile(r'"((?:[a-zA-Z_][\w:<>, ]*\s)?[\w:~<>]+::[\w~]+\((?:[^"]{0,200})\))"')
def own(f):
  p=FD+'0x%x.c'%(f+0x100000)
  if not os.path.exists(p): return None
  s=open(p,errors='ignore').read()
  m=pat.findall(s)
  # strip return type
  return [re.sub(r'^.*?\s(?=[\w:~<>]+::)', '', x).split('(')[0] for x in m]
def name(f,depth=2):
  r=own(f)
  if r: return r[0]
  if depth==0: return None
  for a,t,k in sorted(calls.get(f,[])):
    n=name(t,depth-1)
    if n: return '~'+n
  return None
qpat=re.compile(r'\b(0x9[0-9a-f]{7}|0x8[0-9a-f]{7}|0x00[0-9a-f]{6}|-0x6[0-9a-f]{7})\b')
def queues(f,depth=2,acc=None):
  if acc is None: acc=set()
  p=FD+'0x%x.c'%(f+0x100000)
  if os.path.exists(p):
    s=open(p,errors='ignore').read()
    for m in re.finditer(r'(?:osal_snd_sync_msg|osal_snd_msg|osal_valloc_msg_wait|FUN_0397bdbc|FUN_0397c91c|osal_snd_sync_direct)\(\s*(-?0x[0-9a-f]+)',s):
      v=int(m.group(1),16)&0xffffffff; acc.add('%08x'%v)
  if depth:
    for a,t,k in calls.get(f,[]):
      if t not in (0x3a2207c,0x3a38600,0x3a21760,0x3a24f74,0x3a25034): queues(t,depth-1,acc)
  return acc

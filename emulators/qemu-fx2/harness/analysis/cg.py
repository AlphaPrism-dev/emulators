import os,re,sys,pickle,collections
import os; REPO = os.environ.get("FX2_REPO") or os.path.abspath(__file__ + "/../../../../..")  # repo root
D=REPO + "/artifacts/analysis/decompiled/appFw/functions"
if os.path.exists('w2b/cg.pkl'):
  name2a,calls=pickle.load(open('w2b/cg.pkl','rb'))
else:
  name2a={};bodies={}
  for f in os.listdir(D):
    a=int(f[:-2],16); t=open(os.path.join(D,f),errors='replace').read()
    m=re.search(r'^// name: (.*)$',t,re.M); nm=m.group(1).strip() if m else 'FUN_%08x'%a
    name2a[nm]=a; i=t.find('pseudocode: provider'); bodies[a]=t[i:]
  calls={}
  tok=re.compile(r'([A-Za-z_][A-Za-z0-9_:~<>]*)\s*\(')
  for a,b in bodies.items():
    s=[]
    for m in tok.finditer(b):
      n=m.group(1)
      if n.startswith('thunk_'): n=n[6:]
      s.append(n)
    calls[a]=s
  pickle.dump((name2a,calls),open('w2b/cg.pkl','wb'))
def addr(n):
  if n in name2a: return name2a[n]
  m=re.fullmatch(r'FUN_([0-9a-f]+)',n)
  return int(m.group(1),16) if m else None

import pickle,sys
from namer import name,queues
fs,calls=pickle.load(open('cg.pkl','rb'))
plt,sinks,best=pickle.load(open('reach.pkl','rb'))
F=int(sys.argv[1],16); lo=int(sys.argv[2],16); hi=int(sys.argv[3],16)
maxd=int(sys.argv[4])
def nm(t): return plt.get(t,'%x'%t)
for a,t,k in sorted(calls.get(F,[])):
  if not(lo<=a<hi): continue
  if t not in best or best[t][0]>maxd: continue
  if t in (0x3a2207c,0x3a38600): continue
  ch=[];x=best[t][1]
  while x is not None: ch.append(nm(x)); x=best[x][1]
  q=queues(t,int(sys.argv[5]) if len(sys.argv)>5 else 3)
  print('%x %s->%x [%s] d=%d q=%s via %s'%(a,k,t,name(t),best[t][0],','.join(sorted(q)),'>'.join(ch[-2:])))

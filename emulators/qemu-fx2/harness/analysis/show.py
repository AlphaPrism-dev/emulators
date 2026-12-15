import pickle,sys
fs,calls=pickle.load(open('cg.pkl','rb'))
plt,sinks,best=pickle.load(open('reach.pkl','rb'))
F=int(sys.argv[1],16); lo=int(sys.argv[2],16) if len(sys.argv)>2 else 0; hi=int(sys.argv[3],16) if len(sys.argv)>3 else 1<<40
maxd=int(sys.argv[4]) if len(sys.argv)>4 else 4
def nm(t): return plt.get(t,'g%x'%(t+0x100000))
seen=set()
for a,t,k in sorted(calls.get(F,[])):
  if not(lo<=a<hi): continue
  if t not in best or best[t][0]>maxd: continue
  ch=[];x=t
  while x is not None: ch.append(nm(x)); x=best[x][1]
  print('%x %s %x d=%d  %s'%(a,k,t,best[t][0],' > '.join(ch)))

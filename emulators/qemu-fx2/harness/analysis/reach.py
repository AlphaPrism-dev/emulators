import pickle,re,sys,collections
fs,calls=pickle.load(open('cg.pkl','rb'))
plt={}
for l in open('plt.txt'):
  m=re.match(r'([0-9a-f]+) <(.*)@plt>',l)
  if m: plt[int(m.group(1),16)]=m.group(2)
sinkpat=re.compile(r'osal_rcv_msg_tmo|osal_snd_sync_msg|osal_snd_sync_direct|condition_variable4wait|_M_futex_wait|pthread_cond_timedwait|osal_wai_sem_tmo|6thread4join|osal_wait_thread_exit|^_ZN3mpr|interchip_transfer|Backup_sync')
sinks={a:n for a,n in plt.items() if sinkpat.search(n)}
# reverse graph
rev=collections.defaultdict(set)
EXCL={0x3a21760,0x31a6c80}
for c,l in calls.items():
  for a,t,k in l:
    if t not in EXCL: rev[t].add(c)
D=int(sys.argv[1]) if len(sys.argv)>1 else 6
best={}  # func -> (depth, next, sinkname)
q=collections.deque()
for s,n in sinks.items():
  best[s]=(0,None,n); q.append(s)
while q:
  f=q.popleft(); dd,_,n=best[f]
  if dd>=D: continue
  for c in rev[f]:
    if c not in best:
      best[c]=(dd+1,f,n); q.append(c)
pickle.dump((plt,sinks,best),open('reach.pkl','wb'))
print(len(sinks),len(best))

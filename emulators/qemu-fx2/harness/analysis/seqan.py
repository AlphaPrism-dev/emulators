# seqan.py <cp.log> [ids]: scheduler timeline: enqueue/start/end of selected ids, other probes, keys; and runs that never end
import sys,re,collections
want=set(int(x,16) for x in sys.argv[2:])
st=collections.Counter(); en=collections.Counter(); last={}
for n,l in enumerate(open(sys.argv[1],errors='replace'),1):
    if l.startswith('key'): print(n,l.strip()); continue
    m=re.match(r'ltrace \+(\w+) \S+ cpu\d+ x0=(\w+) x1=(\w+) x2=(\w+) x3=(\w+) lr=(\w+)',l)
    if not m: continue
    o,x0,x1=m.group(1),int(m.group(2),16),int(m.group(3),16)
    tag={'35bcca8':'ENQ','35a4084':'START','35a40a8':'END','35a4078':'POP'}.get(o)
    if tag=='START': st[x0]+=1; last[x0]=n
    if tag=='END': en[x0]+=1
    if tag in('ENQ','START','END','POP'):
        if x0 in want: print(n,tag,hex(x0))
    elif o!='2c446a8' and o!='27db618' and o!='27db668': print(n,o,'x0=%x x1=%x x2=%s x3=%s lr=%s'%(x0,x1,m.group(4),m.group(5),m.group(6)))
print('unfinished runs:',' '.join('%x(start line %d, %d/%d)'%(i,last[i],st[i],en[i]) for i in st if st[i]>en[i]))

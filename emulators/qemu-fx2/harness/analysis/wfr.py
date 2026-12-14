# wfr.py <cp.log> <base hex> <from line>: wait-primitive hits whose frame chain contains the worker run return (+0x35a40a4); addrs as appFw offsets
import sys,re
B=int(sys.argv[2],16); W='%x'%(B+0x35a40a4); fl=int(sys.argv[3])
def o(a):
    a=int(a,16); return '+%x'%(a-B) if 0<=a-B<0x6000000 else a and '%x'%a
for n,l in enumerate(open(sys.argv[1],errors='replace'),1):
    if n<fl or not l.startswith('ltrace'): continue
    if W not in l and not re.search(r'\+35a40(84|a8)',l): continue
    m=re.match(r'ltrace \+(\w+) \S+ (cpu\d) x0=(\w+) x1=(\w+) x2=(\w+) x3=(\w+) lr=(\w+).*?frames (.*)',l.strip())
    if not m: print(n,l[:120].strip()); continue
    fr=' '.join(o(x) for x in m.group(8).split()[:8])
    print(n,m.group(1),m.group(2),'x0=%s x1=%s x2=%s lr=%s |'%(m.group(3),m.group(4),m.group(5),o(m.group(7))),fr)

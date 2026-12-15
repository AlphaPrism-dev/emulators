# jfr.py <cp.log> <base> <from> <lo-hi>...: ltrace hits whose lr/frames fall in the given appFw offset ranges
import sys,re
B=int(sys.argv[2],16); fl=int(sys.argv[3]); R=[tuple(int(x,16) for x in a.split('-')) for a in sys.argv[4:]]
def o(a):
    a=int(a,16); return '+%x'%(a-B) if 0<=a-B<0x6000000 else '%x'%a
for n,l in enumerate(open(sys.argv[1],errors='replace'),1):
    if n<fl or not l.startswith('ltrace'): continue
    addrs=[int(x,16)-B for x in re.findall(r'lr=(\w+)',l)+(l.split('frames')[1].split() if 'frames' in l else [])]
    if any(lo<=a<hi for a in addrs for lo,hi in R):
        m=re.match(r'ltrace \+(\w+) \S+ (cpu\d) x0=(\w+) x1=(\w+) x2=(\w+)',l)
        print(n,m.group(1),m.group(2),m.group(3),m.group(4),m.group(5),'|',' '.join(o(x) for x in re.findall(r'lr=(\w+)',l)),'|',' '.join(o(x) for x in l.split('frames')[1].split()[:9]) if 'frames' in l else '')

import re,sys
d,l,lo,hi=sys.argv[1],sys.argv[2],int(sys.argv[3],16),int(sys.argv[4],16)
data=open(l,'rb').read()
pend={}
for x in open(d):
    m=re.match(r'\s+([0-9a-f]+):',x)
    if not m: continue
    a=int(m.group(1),16)
    if a<lo: continue
    if a>hi: break
    m=re.search(r'adrp\s+(x\d+), 0x([0-9a-f]+)',x)
    if m: pend[m.group(1)]=int(m.group(2),16); continue
    m=re.search(r'add\s+(x\d+), (x\d+), #0x([0-9a-f]+)',x)
    if m and m.group(2) in pend:
        p=pend[m.group(2)]+int(m.group(3),16)
        s=data[p:p+100].split(b'\0')[0]
        if len(s)>3 and all(32<=c<127 for c in s): print(hex(a),repr(s.decode()))

import sys,re
f=sys.argv[1]; a=int(sys.argv[2],16); b=int(sys.argv[3],16)
for l in open(f,errors='replace'):
    m=re.match(r'\s*([0-9a-f]+):',l)
    if m:
        v=int(m.group(1),16)
        if a<=v<=b: sys.stdout.write(l)
        elif v>b: break

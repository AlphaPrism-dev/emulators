import re,sys
lines=open('avbbc.s').read().split('\n')
idx={}
for i,l in enumerate(lines):
    m=re.match(r'\s*([0-9a-f]+):',l)
    if m: idx[int(m.group(1),16)]=i
def rng(a,b):
    i=idx[a]
    while True:
        l=lines[i]; m=re.match(r'\s*([0-9a-f]+):',l)
        if m and int(m.group(1),16)>=b: break
        yield l; i+=1
for spec in sys.argv[1:]:
    a,b,n=spec.split(',')
    print('==',n)
    for l in rng(int(a,16),int(b,16)):
        m=re.search(r'bl\s+0x[0-9a-f]+ <_ZN\d+(\w+?)C1E',l)
        if m: print('  ',l.split(':')[0].strip(), m.group(1))

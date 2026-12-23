import sys;sys.path.insert(0,sys.argv[1])
from lib import *
L=0x4fd1bd0; n=0
print('SYM4028',sym(4028),name(4028), [i for i in range(0x6f03) if sym(i)==(8,0x38d8)] if False else '')
for src in range(0xce2):
    lst=ptr(L+16*src); cnt=U(L+16*src+8)
    for j in range(cnt if lst else 0):
        r=ptr(lst+8*j); tgt=I(r+8); cond=I(r+0xc)
        if tgt!=4028: continue
        n+=1; tbl=ptr(r); f,l,up=rng(cond)
        hits=[]
        for k,v in enumerate(range(f,l+1)):
            vec=ptr(tbl+8*k)
            if not vec: continue
            ap=ptr(vec); an=U(vec+8)
            for m in range(an):
                t=d[fo(ap+12*m)]; fl=d[fo(ap+12*m+1)]; a=I(ap+12*m+4); b=I(ap+12*m+8)
                hits.append((v,sym(v)[1],t,fl,a,b,hex(vec)))
        k,e=sym(src)
        print(n,'src',src,'cond',cond,'kind',k,'PRM %#x'%e,'rng',(f,l,up),'island',hex(r),name(src))
        for h in hits: print('    vid',h[0],'raw',h[1],'t/fl/a/b',h[2:6],'vec',h[6],(name(h[0]) or '')[-60:])

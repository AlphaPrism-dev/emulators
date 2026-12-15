import sys;sys.path.insert(0,'.')
from lib import *
L=0x4fd1bd0
def vname(v):
    try: return name(v)
    except Exception: return '?'
out=[]
for src in range(0xce2):
    lst=ptr(L+16*src); cnt=U(L+16*src+8)
    if not lst: continue
    for j in range(cnt):
        r=ptr(lst+8*j); tgt=U(r+8); cond=I(r+0xc)
        if tgt!=4028: continue
        tbl=ptr(r)
        first,last,usep=rng(cond) if cond<=0xce1 else (0,0,0)
        acts=[]
        vals=range(first,last+1) if cond<=0xce1 else [None]
        for k,v in enumerate(vals):
            vec=ptr(tbl+8*k)
            if not vec: continue
            ap=ptr(vec); an=U(vec+8)
            for m in range(an):
                t=d[fo(ap+12*m)]; fl=d[fo(ap+12*m+1)]; a=I(ap+12*m+4); b=I(ap+12*m+8)
                acts.append((v,t,fl,a,b))
        print("src=%d(0x%x) %s sym=%s j=%d/%d rule=%#x cond=%d range=%s"%(src,src,name(src),sym(src),j,cnt,r,cond,(first,last,usep)))
        for (v,t,fl,a,b) in acts:
            print("   val=%s(%s) type=%d flag=%d a=%d(%s) b=%d"%(v,vname(v) if v is not None and v>=0 and v<28419 else '',t,fl,a,vname(a) if 0<=a<28419 else '',b))

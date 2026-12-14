import sys;sys.path.insert(0,'.')
from lib import *
T=0x4fe2bc0
def vn(v):
    try: return name(v)
    except Exception: return '?'
def rules(tgt):
    lst=ptr(T+16*tgt); cnt=U(T+16*tgt+8); out=[]
    for j in range(cnt):
        r=ptr(lst+8*j); cond=I(r+0xc); tb=ptr(r)
        first,last,usep=rng(cond) if cond<=0xce1 else (0,0,0)
        vals=range(first,last+1) if cond<=0xce1 else [None]
        acts=[]
        for k,v in enumerate(vals):
            vec=ptr(tb+8*k)
            if not vec: continue
            ap=ptr(vec); an=U(vec+8)
            for m in range(an):
                acts.append((v,d[fo(ap+12*m)],d[fo(ap+12*m+1)],I(ap+12*m+4),I(ap+12*m+8)))
        out.append((j,U(r+8),cond,(first,last,usep),acts))
    return out
if __name__=='__main__':
    for t in map(int,sys.argv[1:]):
        print("TARGET",t,name(t),sym(t),rng(t))
        for j,tg,cond,rg,acts in rules(t):
            print("  r%d tgt=%d cond=%d %s sym=%s range=%s"%(j,tg,cond,vn(cond),sym(cond) if cond<28419 else '',rg))
            for v,ty,fl,a,b in acts:
                print("     v=%s %s: type=%d fl=%d a=%d(%s) b=%d(%s)"%(v,vn(v) if v is not None else '',ty,fl,a,vn(a) if 0<=a<28419 else '',b,vn(b) if 0<=b<28419 else ''))

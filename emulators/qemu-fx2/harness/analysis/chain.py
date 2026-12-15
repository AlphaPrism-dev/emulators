import sys;sys.path.insert(0,'.')
from lib import *
from force import rules
def short(v):
    n=name(v) or '?'; return n
def vraw(v): return sym(v)[1]
def paths(t,V,lo=0):
    """list of alternatives; each alternative = list of (cond, condval) requirements"""
    if sym(t)[0]!=2: return [[(t,V)]]
    res=[]
    if V==rng(t)[0]: res=[[]]
    for j,tg,cond,rg,acts in rules(t):
        if j<lo: continue
        for v,ty,fl,a,b in acts:
            if b!=V: continue
            if ty==1: pre=[[]]
            elif ty in (0,2,3): pre=paths(t,a,j+1)
            else: pre=[[('?type%d'%ty,a)]]
            sub = paths(cond,v) if cond<=0xce1 and sym(cond)[0]==2 else [[(cond,v)]]
            for p in pre:
                for s in sub: res.append(p+s)
    return res
def paths_val(t,a,depth):
    return paths(t,a,depth)
def fmt(alt):
    out=[]
    for c,v in alt:
        if isinstance(c,str): out.append("%s %s"%(c,v)); continue
        k,e=sym(c)
        vn=short(v); pn=short(c)
        suf=vn.split(pn.replace('PRM_','',1)+'_',1)[-1] if vn else '?'
        out.append("%s[PRM 0x%x/id %d]=%s(raw %d)"%(pn,e,c,suf,vraw(v)))
    return " AND ".join(out)
if __name__=='__main__':
    for arg in sys.argv[1:]:
        t,V=map(int,arg.split(':'))
        print("== src %d %s val %d"%(t,name(t),V))
        for alt in paths(t,V): print("   ", fmt(alt))

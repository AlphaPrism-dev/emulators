exec(open('ex.py').read())
import sys as _s
def rng(i): return i32(0x4252a68+12*i),i32(0x4252a68+12*i+4),d[off(0x4252a68+12*i+8)]
def desc(i):
    k,e=sym(i); return f"{i}({name(i)} k{k} e{e:#x})"
def rules(t):
    base=0x4fe2bc0+16*t
    lst=ptr(base); cnt=struct.unpack_from('<Q',d,off(base+8))[0]
    out=[]
    for j in range(cnt):
        r=ptr(lst+8*j)
        tab=ptr(r); tgt=i32(r+8); cond=i32(r+0xc)
        out.append((j,r,tab,tgt,cond))
    return out
def acts(vec):
    # vector begin,end
    b=ptr(vec); e=ptr(vec+8)
    res=[]
    for a in range(b,e,12):
        o=off(a); res.append((d[o],d[o+1],struct.unpack_from('<i',d,o+4)[0],struct.unpack_from('<i',d,o+8)[0]))
    return res
def dump(t):
    print("TARGET",desc(t),"range",rng(t))
    for j,r,tab,tgt,cond in rules(t):
        f,l,u=rng(cond)
        print(f" rule[{j}] @{r:#x} cond {desc(cond)} range {f}..{l} pred{u}")
        for cv in range(f,l+1):
            vec=tab+24*(cv-f)
            a=acts(vec)
            if a: print(f"   condval {cv} {name(cv)}: "+"; ".join(f"t{x[0]} f{x[1]} a={x[2]}({name(x[2]) if 0<=x[2]<40000 and x[0] in (0,2,3) else ''}) b={x[3]}({name(x[3]) if 0<=x[3]<40000 and x[0] in (0,1,2,3) else ''})" for x in a))
if __name__=='__main__':
    for t in map(int,sys.argv[1:]): dump(t)

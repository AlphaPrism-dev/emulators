exec(open('elf.py').read())
import sys
def short(v,p):
    n=nm(v); pn=nm(p)[4:]
    return n[4+len(pn)+1:] if n.startswith('VAL_'+pn) else n
def pdesc(c):
    k,e=T(c); return f"{c}:{nm(c)[4:]}" + (f"(PRM 0x{e:x})" if k==0 else f"(k{k})")
def dump(tgt, only=None):
    lo,hi,_=rng(tgt)
    print(f"== target {pdesc(tgt)} values:", ', '.join(f"{hex(v)}={short(v,tgt)}" for v in range(lo,hi+1)))
    base=0x50e2bc0-G+16*tgt
    lst=q(base); cnt=i32(base+8)
    for k in range(cnt):
        r=q(lst+8*k); c=i32(r+0xc); tab=q(r)
        if c>0xce1:
            print(f"  r{k} cond {c} (trigger id) "); continue
        clo,chi,cf=rng(c)
        acts=[]
        for v in range(clo,chi+1):
            vec=q(tab+8*(v-clo))
            if not vec: continue
            ap=q(vec); n=i32(vec+8)
            for j in range(n):
                t=u8(ap+12*j); f=u8(ap+12*j+1); a=i32(ap+12*j+4); b=i32(ap+12*j+8)
                if only is not None and b not in only: continue
                src='' if a==-0x80000000 else short(a,tgt)+'=>'
                acts.append(f"{short(v,c)}[{v:#x}] -> t{t}:{hex(a) if a!=-0x80000000 else ''}=>{b:#x}")
        if acts: print(f"  r{k} if {pdesc(c)}{' [predicate]' if cf else ''}: "+' | '.join(acts))
for a in sys.argv[1:]:
    dump(int(a,0))

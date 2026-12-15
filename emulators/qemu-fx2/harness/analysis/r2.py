exec(open('elf.py').read())
import sys
tgt=int(sys.argv[1]) if len(sys.argv)>1 else 2637
TV={0x5624:'REC',0x5625:'STBY',0x5626:'INV'}
def vn(v): return TV.get(v,hex(v)) if tgt==2637 else hex(v)
base=0x50e2bc0-G+16*tgt
lst=q(base); cnt=i32(base+8)
for k in range(cnt):
    r=q(lst+8*k); c=i32(r+0xc); lo,hi,fl=rng(c)
    tab=q(r)
    out=[]
    if c>0xce1:
        vecs=[('any',q(tab))]
    else:
        vecs=[(hex(v),q(tab+8*(v-lo))) for v in range(lo,hi+1)]
    for cv,vec in vecs:
        if not vec: continue
        ap=q(vec); n=i32(vec+8)
        acts=[]
        for j in range(n):
            t=u8(ap+12*j); f=u8(ap+12*j+1); a=i32(ap+12*j+4); b=i32(ap+12*j+8)
            acts.append(f"t{t}f{f}:{vn(a)}->{vn(b)}")
        if acts: out.append(f"{cv}({T(int(cv,16))[1] if cv!='any' else ''}): "+' '.join(acts))
    print(f"rule{k} cond={c} kind/ext={T(c)} fl={fl}")
    for o in out: print('   ',o)

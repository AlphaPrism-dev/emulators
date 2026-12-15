exec(open('elf.py').read())
print(nm(2637), nm(0x5624),nm(0x5625),nm(0x5626), nm(0))
tgt=2637
base=0x50e2bc0-G+16*tgt
lst=q(base); cnt=i32(base+8)
for k in range(cnt):
    r=q(lst+8*k); c=i32(r+0xc); lo,hi,fl=rng(c); tab=q(r)
    vals=[]
    for v in range(lo,hi+1):
        vec=q(tab+8*(v-lo))
        if not vec: continue
        ap=q(vec); n=i32(vec+8)
        for j in range(n):
            if i32(ap+12*j+8)==0x5626 or i32(ap+12*j+8)==0x5624:
                vals.append(f"{nm(v).split('_',1)[1] if '_' in nm(v) else nm(v)}[{hex(v)} k{T(v)[0]} ext{T(v)[1]}]->{'INV' if i32(ap+12*j+8)==0x5626 else 'REC'}")
    print(f"rule{k:2d} cond id {c} ({'PRM 0x%x'%T(c)[1] if T(c)[0]==0 else 'kind%d internal'%T(c)[0]}) {nm(c)}: "+'; '.join(vals))

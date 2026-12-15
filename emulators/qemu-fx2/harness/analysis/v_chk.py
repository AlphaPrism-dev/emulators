exec(open('elf.py').read())
import sys,struct
def dec(t):
    base=0x50e2bc0-G+16*t; lst=q(base); cnt=i32(base+8)
    print('target',t,nm(t),'SYM',T(t),'rng',rng(t),'list',hex(lst),cnt)
    for k in range(cnt):
        r=q(lst+8*k); tab=q(r); tg=i32(r+8); c=i32(r+0xc)
        fv,lv,pr=rng(c) if c<4351 else (0,0,0)
        fires=[]
        if c<=0xce1 and not pr:
            for v in range(fv,lv+1):
                vec=q(tab+8*(v-fv))
                if vec:
                    ap=q(vec); n=struct.unpack_from('<I',d,fo(vec+8))[0]
                    acts=[(d[fo(ap+12*j)],i32(ap+12*j+4),i32(ap+12*j+8)) for j in range(n)]
                    fires.append((v,nm(v),T(v)[1],acts))
        else: fires=['pred/trigger',pr]
        print(f" r{k} rule@{r:#x} tgt{tg} cond {c} {nm(c)} SYM{T(c)}")
        for f in fires: print('    ',f)
for a in sys.argv[1:]: dec(int(a))

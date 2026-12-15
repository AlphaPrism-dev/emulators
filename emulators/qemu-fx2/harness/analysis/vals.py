exec(open('dump.py').read().split('for a in sys.argv')[0])
for p in map(int,sys.argv[1:]):
    lo,hi,_=rng(p)
    print(pdesc(p), ' | '.join(f"{v:#x} ext{T(v)[1]} k{T(v)[0]} {short(v,p)}" for v in range(lo,hi+1)))

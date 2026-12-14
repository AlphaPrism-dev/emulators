exec(open('elf.py').read())
print(len(R))
tgt=2637
base=0x50e2bc0-G+16*tgt
lst=q(base); cnt=i32(base+8); print('rules list',hex(lst),cnt)
for k in range(cnt):
    r=q(lst+8*k)
    print(' rule',k,hex(r), 'raw', [hex(q(r)), i32(r+8), i32(r+0xc)], 'cond', i32(r+0xc), T(i32(r+0xc)), rng(i32(r+0xc)))

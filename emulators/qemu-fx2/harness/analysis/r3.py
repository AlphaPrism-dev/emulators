exec(open('elf.py').read())
inv={}
for o,a in R.items(): inv.setdefault(a,[]).append(o)
for s in (80514456,80514514,80514570,78535711,78535779):
    print(hex(s), d[s:s+70].split(b'\0')[0], [hex(x) for x in inv.get(s,[])])
    for o in inv.get(s,[]):
        print('   ctx', [hex(q(o+k)) for k in (-16,-8,0,8,16)], [i32(o+k) for k in (-8,-4,8,12)])

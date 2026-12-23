exec(open('ex.py').read())
def dec_get(f):
    o=off(f); i1,i2=struct.unpack_from('<II',d,o)
    if (i1&0x9f000000)!=0x90000000: return None
    immlo=(i1>>29)&3; immhi=(i1>>5)&0x7ffff
    imm=((immhi<<2)|immlo)<<12
    if imm&(1<<32): imm-=1<<33
    base=(f&~0xfff)+imm
    # ldr w/x unsigned imm
    if (i2&0x3fc00000)==0x39400000|0x00000000 or (i2>>22)&0xff in (0xe5,0xe1,0xe5) or True:
        size=(i2>>30)&3; opc=(i2>>22)&0xff
        if (i2&0x3b400000)==0x39400000:
            return base+((i2>>10)&0xfff)*(1<<size)
    return None
S={}
for p in range(0,0x6000):
    try: g=ptr(0x5340870+48*p+24)
    except Exception: continue
    if not g or g>len(d): continue
    a=dec_get(g)
    if a: S.setdefault(a,[]).append(p)

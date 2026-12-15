exec(open('dump.py').read().split('for a in sys.argv')[0])
def dec(fa):
    # decode adrp+ldr/str pattern
    w1,w2=struct.unpack_from('<II',d,fa)
    if (w1&0x9f000000)!=0x90000000: return None
    immlo=(w1>>29)&3; immhi=(w1>>5)&0x7ffff; imm=((immhi<<2)|immlo)
    if imm&(1<<20): imm-=1<<21
    page=(fa&~0xfff)+(imm<<12)
    op=(w2>>22)&0x3ff
    size=w2>>30; off=((w2>>10)&0xfff)<<size
    kind={0x2e5:'ldr32',0x2e4:'str32',0x3e5:'ldr64',0x3e4:'str64',0xe5:'ldrb',0xe4:'strb',0x1e5:'ldrh',0x1e4:'strh'}.get(op,hex(op))
    return kind,page+off
for p in [0xfe6]+[int(x,0) for x in sys.argv[1:]]:
    b=0x5340870+48*p
    ps=[q(b+8*k) for k in range(6)]
    print(hex(p), [ (hex(x), dec(x) if x else None) for x in ps])

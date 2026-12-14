import sys,struct
B=sys.argv[1]; d=open(B,'rb').read()
# parse section headers for .rela.dyn
e_shoff=struct.unpack_from('<Q',d,0x28)[0]; shentsize,shnum,shstrndx=struct.unpack_from('<HHH',d,0x3a)
secs=[struct.unpack_from('<IIQQQQIIQQ',d,e_shoff+i*shentsize) for i in range(shnum)]
strt=secs[shstrndx][4]
rel={}
for s in secs:
    name=d[strt+s[0]:d.index(b'\0',strt+s[0])]
    if s[1]==4:
        for o in range(s[4],s[4]+s[5],24):
            off,info,add=struct.unpack_from('<QQq',d,o)
            if info&0xffffffff==1027: rel[off]=add

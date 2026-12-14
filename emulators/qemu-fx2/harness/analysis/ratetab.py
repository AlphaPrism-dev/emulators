import struct,sys
L=sys.argv[1]; d=open(L,'rb').read()
# section headers
shoff=struct.unpack_from('<Q',d,0x28)[0]; shentsize,shnum,shstrndx=struct.unpack_from('<HHH',d,0x3a)
secs=[struct.unpack_from('<IIQQQQIIQQ',d,shoff+i*shentsize) for i in range(shnum)]
rel={}
for s in secs:
    if s[1]==4: # RELA
        for o in range(s[4],s[4]+s[5],24):
            off,info,add=struct.unpack_from('<QQq',d,o)
            if info&0xffffffff==1027: rel[off]=add
def v2o(a):
    for s_ in secs:
        if s_[3]<=a<s_[3]+s_[5] and s_[1]!=8: return a-s_[3]+s_[4]
    raise Exception(hex(a))
def got(a): return rel.get(a, struct.unpack_from('<Q',d,v2o(a))[0])
fps=struct.unpack_from('<10B',d,v2o(0x2d0088))
print('0x180 map (x-2 for x=2..11, else 3):',fps)
for name,g,n in [('AVC_Long_4K',0x2fd8f8,18),('AVC_Long_FHD',0x2fd618,16),('HEVC_8K',0x2fce78,16),('HEVC_4K',0x2fda80,20),('AVC_Intra_4K',0x2fd290,10),('AVC_Intra_FHD',0x2fd190,10)]:
    t=got(g); print(name,hex(t))
    for i in range(n):
        a,b,c,ty=struct.unpack_from('<IIBB',d,v2o(t+12*i)); print('   0x17c=%d class=%d 0x1a6=%d type=%d'%(a,b,c,ty))

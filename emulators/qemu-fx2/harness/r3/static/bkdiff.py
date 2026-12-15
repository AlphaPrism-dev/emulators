import struct,sys
def load(fn):
    d=open(fn,'rb').read(); ng=struct.unpack_from('<I',d,0x10)[0]; G=0x100; I=G+ng*6; recs={}
    for g in range(ng):
        cnt,start=struct.unpack_from('<HI',d,G+g*6)
        for i in range(cnt):
            e=I+(i+start)*6
            if e+6>len(d): break
            sz0,off=struct.unpack_from('<HI',d,e)
            if off==0xffffffff: continue
            hi=off>>24
            try:
                if hi==0: size=struct.unpack_from('<H',d,off)[0]; p=(off&0xffffff)+4
                elif hi==0xff: size=struct.unpack_from('<H',d,off&0xffffff)[0]; p=(off&0xffffff)+2
                else: size=hi; p=off&0xffffff
            except struct.error: continue
            recs[(g<<16)|i]=(p,d[p:p+size])
    return recs
names={}
for l in open(sys.argv[3]): k,v=l.split(); names[int(k,16)]=v
a=load(sys.argv[1]); b=load(sys.argv[2])
for k in sorted(set(a)|set(b)):
    va=a.get(k,(0,b''))[1]; vb=b.get(k,(0,b''))[1]
    if va!=vb:
        n=names.get(k&0xffff,'') if k>>16==0x2cf else ''
        p=(a.get(k) or b.get(k))[0]
        print('%08x off %06x %-60s %s -> %s'%(k,p,n,va[:12].hex(),vb[:12].hex()))

import struct,sys
d=open(sys.argv[1],'rb').read()
print('magic',d[0xc:0x14])
ngroups=struct.unpack_from('<I',d,0x10)[0]
G=0x100; I=G+ngroups*6
def rec(id):
    g=id>>16; i=id&0xffff
    if g>=ngroups: return None
    cnt,start=struct.unpack_from('<HI',d,G+g*6)
    if i>=cnt: return None
    e=I+(i+start)*6
    sz0,off=struct.unpack_from('<HI',d,e)
    if off==0xffffffff: return None
    hi=off>>24
    if hi==0: size=struct.unpack_from('<H',d,off)[0]; p=(off&0xffffff)+4
    elif hi==0xff: size=struct.unpack_from('<H',d,off&0xffffff)[0]; p=(off&0xffffff)+2
    else: size=hi; p=off&0xffffff
    return p,size,d[p:p+size]
for id in map(lambda s:int(s,16),sys.argv[2:]):
    r=rec(id)
    if r is None: print(hex(id),None); continue
    p,s,b=r
    w=[hex(x) for x in struct.unpack_from('<%dI'%(min(s,64)//4),b)] if s>=4 else b.hex()
    print(hex(id),'off',hex(p),'size',s,w)

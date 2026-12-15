import struct,sys
f=open(sys.argv[1],'rb').read()
off=0x100e0; size=0x197a3d8
targets=set(int(x,16) for x in sys.argv[2:])
for i in range(0,size,24):
    o,info,add=struct.unpack_from('<QQq',f,off+i)
    if add in targets: print(hex(o),hex(info),hex(add))

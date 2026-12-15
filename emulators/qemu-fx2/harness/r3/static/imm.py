import struct,sys
B=sys.argv[1]; d=open(B,'rb').read()
lo,hi=int(sys.argv[2],16),int(sys.argv[3],16)
tgt=int(sys.argv[4],16); l16=tgt&0xffff; h16=tgt>>16
ws=struct.unpack_from('<%dI'%((hi-lo)//4),d,lo)
for i,w in enumerate(ws):
  if (w&0xffe00000)==0x52800000 and ((w>>5)&0xffff)==l16:
    rd=w&31
    for j in range(1,5):
      if i+j<len(ws):
        w2=ws[i+j]
        if (w2&0xffe00000)==0x72a00000 and ((w2>>5)&0xffff)==h16 and (w2&31)==rd: print(hex(lo+4*i))

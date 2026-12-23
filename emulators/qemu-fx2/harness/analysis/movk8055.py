import sys,os,struct
for root,_,fs in os.walk(sys.argv[1]):
  for f in fs:
    p=os.path.join(root,f)
    try:
      if os.path.islink(p) or os.path.getsize(p)<64: continue
      d=open(p,'rb').read()
    except: continue
    if d[:4]!=b'\x7fELF': continue
    n=0; sites=[]
    for i in range(0,len(d)-4,4):
      w=struct.unpack_from('<I',d,i)[0]
      if (w&0xFFFFFFE0)==(0x72A00000|(0x8055<<5)):
        # look back for movz #0x1f same reg within 6 insns
        rd=w&31
        for j in range(1,8):
          if i-4*j<0: break
          v=struct.unpack_from('<I',d,i-4*j)[0]
          if (v&0xFFFFFFE0)==(0x52800000|(0x1f<<5)) and (v&31)==rd:
            sites.append(hex(i)); break
    if sites: print(p,len(sites),sites[:8])

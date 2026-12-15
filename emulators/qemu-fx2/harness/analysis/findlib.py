import sys,os,struct
# frames (runtime): 7f51085a40 7f51085b50 7f51073f0c | 7f51085424 7f51085508 7f51074068
fr=[0x7f51085a40,0x7f51085b50,0x7f51073f0c,0x7f51085424,0x7f51085508,0x7f51074068]
def isbl(d,off):
    if off<4 or off>len(d): return False
    w=struct.unpack_from('<I',d,off-4)[0]
    return (w>>26)==0x25 or (w & 0xfffffc1f)==0xd63f0000  # bl or blr
for root,_,fs in os.walk(sys.argv[1]):
  for f in fs:
    p=os.path.join(root,f)
    try: d=open(p,'rb').read()
    except: continue
    if d[:4]!=b'\x7fELF': continue
    # try base so that fr[0]-base is file offset (file offset ~ vaddr for these libs, approx)
    for off in range(0xa40,len(d),0x1000):
        base=fr[0]-off
        if all(0< x-base <len(d) and isbl(d,x-base) for x in fr):
            print(p,hex(base),[hex(x-base) for x in fr])

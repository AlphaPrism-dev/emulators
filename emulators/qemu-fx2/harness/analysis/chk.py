import sys,struct
f=open(sys.argv[1],'rb').read()
for p in sys.argv[2:]:
    o,w=p.split('/'); o=int(o,16)
    a=struct.unpack_from('<I',f,o)[0]
    print(f"{o:x} want {w} got {a:08x} {'OK' if int(w,16)==a else 'MISMATCH'}")

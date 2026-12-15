# ulogp.py <ulog.bin>: print appFw ulog records {u32 len, u16 0x83, u16 2, u32 time, u32 0, text} found anywhere in the dump
import struct,sys,re
d=open(sys.argv[1],'rb').read()
for m in re.finditer(rb'\x83\x00\x02\x00',d):
    o=m.start()-4
    if o<0: continue
    n,=struct.unpack_from('<I',d,o); t,z=struct.unpack_from('<II',d,o+8)
    if not (16<n<2048) or z!=0: continue
    s=d[o+16:o+16+n].split(b'\0')[0].decode('latin1').strip()
    if s: print(f"{o:07x} t={t:>10} {s}")

exec(open('elf.py').read())
import sys
for t in map(int,sys.argv[1:]):
    base=0x50e2bc0-G+16*t; lst=q(base); cnt=i32(base+8)
    print(t, nm(t)[4:60], 'list@',hex(lst), ' '.join(f"r{k}:{q(lst+8*k):#x}/c{i32(q(lst+8*k)+0xc)}" for k in range(cnt)))

import sys
exec(open(__import__('os').path.join(__import__('os').path.dirname(__import__('os').path.abspath(__file__)), 'slice_drv.py')).read())
START=int(sys.argv[1],16); STOP=0x38e11a4
base=bytearray(0x6ec)
for it in range(200):
    r,c=run(base,START,STOP)
    if r=='ok': break
    last=c.reads[-1]
    fixed=False
    for v in range(1,256):
        b2=bytearray(base); b2[last]=v
        r2,c2=run(b2,START,STOP)
        if r2=='ok' or (r2!=r) or (len(c2.reads)>len(c.reads)):
            base=b2; fixed=True; print('fix payload 0x%x = %d (was fatal %s)'%(last,v,r[1][-1])); break
    if not fixed: print('cannot fix',hex(last),r); break
print('final',r)
open('base_%x.bin'%START,'wb').write(base)

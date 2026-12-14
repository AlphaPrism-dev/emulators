exec(open(__import__('os').path.join(__import__('os').path.dirname(__import__('os').path.abspath(__file__)), 'slice_drv.py')).read())
z=bytearray(0x6ec)
for st in (0x38e0900, 0x38e07a8):
    r,c=run(z,st,0x38e11a4)
    print(hex(st), r, 'reads',len(c.reads), 'unknown', sorted(hex(x) for x in c.unknown))

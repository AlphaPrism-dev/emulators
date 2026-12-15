exec(open('sym.py').read().split('# kind runs')[0])
b=0x4252a70
R=lambda i: struct.unpack_from('<BBBBii',d,b+12*i)
for i in (359,360,361,362,1485,1486,1487,2636,2637,2638):
    f=R(i); print(i,T[i],f,[ (hex(v),T[v]) for v in range(f[4],f[5]+1)][:8])

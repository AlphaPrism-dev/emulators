import struct,sys
d=open(sys.argv[1],'rb').read()
def boxes(off,end,path=''):
    while off<end:
        sz,t=struct.unpack('>I4s',d[off:off+8]);h=8
        if sz==1: sz=struct.unpack('>Q',d[off+8:off+16])[0];h=16
        if sz==0: sz=end-off
        t=t.decode('latin1'); p=path+'/'+t
        yield off,sz,h,p
        if t in('moov','trak','mdia','minf','stbl'): yield from boxes(off+h,off+sz,p)
        off+=sz
B=list(boxes(0,len(d)))
traks=[]
for o,s,h,p in B:
    if p.endswith('/hdlr'): traks.append({'h':d[o+h+8:o+h+12]})
    if p.endswith('stsz'):
        ss,n=struct.unpack('>II',d[o+h+4:o+h+12]); traks[-1]['sz']=list(struct.unpack('>%dI'%n,d[o+h+12:o+h+12+4*n])) if ss==0 else [ss]*n
    if p.endswith('stco') or p.endswith('co64'):
        n=struct.unpack('>I',d[o+h+4:o+h+8])[0]; f='Q' if p.endswith('co64') else 'I'
        traks[-1]['co']=list(struct.unpack('>%d%s'%(n,f),d[o+h+8:o+h+8+(8 if f=='Q' else 4)*n]))
    if p.endswith('stsc'):
        n=struct.unpack('>I',d[o+h+4:o+h+8])[0]; traks[-1]['sc']=[struct.unpack('>III',d[o+h+8+12*i:o+h+20+12*i]) for i in range(n)]
for t in traks:
    print(t['h'], 'n',len(t.get('sz',[])), 'sizes',sorted(set(t.get('sz',[])))[:5], 'chunks',len(t.get('co',[])),[hex(x) for x in t.get('co',[])[:4]], 'stsc',t.get('sc',[])[:3])
v=[t for t in traks if t['h']==b'vide'][0]
# scan actual NAL chain from first chunk
c=v['co'][0]; end=v['co'][1] if len(v['co'])>1 else c+sum(v['sz'][:20])
p=c; out=[]
while p<end and len(out)<12:
    l=struct.unpack('>I',d[p:p+4])[0]; out.append((hex(p-c),l,d[p+4]&0x1f)); p+=4+l
print('nal chain from chunk0:',out)
print('expected sample offsets:',[hex(sum(v['sz'][:i])) for i in range(6)])

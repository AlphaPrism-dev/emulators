import sys,re,os,struct
exec(open(sys.argv[1]).read().replace('sys.argv[1]','sys.argv[2]'))
D=sys.argv[3]
def src(g):
  p=os.path.join(D,'0x%x.c'%g)
  return open(p).read() if os.path.exists(p) else ''
def grp(i): return struct.unpack_from('<i',f,0x4a05e40+4*i)[0]
def vtname(g):
  ti=q(g-0x100000-8)
  try: return cstr(q(ti+8)), hex(q(g-0x100000+0x10)+0x100000)
  except Exception: return None,None
def cls(fn,depth=0):
  s=src(fn)
  body=s.split('{',1)[-1]
  m=re.search(r'= &PTR_[A-Za-z_]*([0-9a-f]{8})',body)
  if m: return vtname(int(m.group(1),16))
  if depth>3: return None,None
  for c in re.findall(r'FUN_([0-9a-f]{8})\(',body):
    c=int(c,16)
    if c in (0x36bcbc0,0x34e343c,0x34e1f64): continue
    r=cls(c,depth+1)
    if r[0]: return r
  return None,None
base=0x53341e0
for a in sys.argv[4:]:
  i=int(a,16); e=q(base+8*i)
  if not e: print(a,'no entry'); continue
  print(hex(i),'grp',grp(i),'tbl_fn',hex(e+0x100000),*cls(e+0x100000))

import sys
exec(open(sys.argv[0].replace('xref.py','vtlib.py')).read())
for a in sys.argv[2:]:
  tgt=int(a,16)-0x100000
  for o,ad in rel.items():
    if ad==tgt:
      # walk back for typeinfo
      for k in range(1,40):
        ti=rel.get(o-8*k)
        if ti and rel.get(ti+8):
          try:
            n=cstr(rel[ti+8])
            if n[:1] in 'N0123456789' and o-8*k-8 not in rel or True:
              print(a,'slot@',hex(o),'vt+',hex(8*(k-1)),n); break
          except Exception: pass

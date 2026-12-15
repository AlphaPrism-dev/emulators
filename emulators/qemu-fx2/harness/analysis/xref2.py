import sys
exec(open(sys.argv[1]).read().replace('sys.argv[1]','sys.argv[2]'))
for a in sys.argv[3:]:
  tgt=int(a,16)-0x100000
  hits=[o for o,ad in rel.items() if ad==tgt]
  print(a,[hex(h) for h in hits])
  for o in hits:
    for k in range(1,60):
      ti=rel.get(o-8*k)
      if ti is None: continue
      nm=rel.get(ti+8)
      if nm:
        try: n=cstr(nm)
        except Exception: continue
        if n[:1] in 'N0123456789': print('  vt slot',hex(8*(k-2)),n); break

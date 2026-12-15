import sys,re,bisect,os
import os; REPO = os.environ.get("FX2_REPO") or os.path.abspath(__file__ + "/../../../../..")  # repo root
D=REPO + "/artifacts/analysis/decompiled/appFw/functions/"
funcs=[int(l,16) for l in open('funcs.txt')]
lines=open('all.s').read().splitlines()
start=int(sys.argv[1],16)
g=start+0x100000; i=funcs.index(g); end=funcs[i+1]-0x100000
for l in lines:
    m=re.match(r'\s*([0-9a-f]+):\s+([0-9a-f]{8})\s+(bl|blr|b)\s+(\S+)',l)
    if not m: continue
    a=int(m.group(1),16)
    if not (start<=a<end): continue
    if m.group(3)=='blr': print(hex(a),m.group(2),'blr',m.group(4)); continue
    if m.group(3)=='b': continue
    t=int(m.group(4),16)
    p=D+hex(t+0x100000)+'.c'
    tag=''
    if os.path.exists(p):
        s=open(p).read()
        mm=re.search(r'FUN_03b24f74\((0x[0-9a-f]+|\d+),(0x[0-9a-f]+|\d+)\)',s)
        if mm: 
            calls=re.findall(r'(FUN_0[0-9a-f]+)\(',s.split('pseudocode: provider')[1])
            tag='INFRA(%s,%s) '%mm.groups()+' '.join(c for c in calls if c not in('FUN_03b24f74','FUN_03b25034'))[:60]
    if t in (0x3a38600,0x3a2207c,0x1990c50,0x19914e0,0x39496fc,0x1ac931c,0x1ac9378): continue
    print(hex(a),m.group(2),hex(t),tag)

#!/usr/bin/env python3
"""Symbolise an AP user-space exception dump in uart0.log: map stack words and lr/pc to
library+offset using the dump's own maps.  usage: tools/apcrash.py <uart0.log>"""
import re, sys
t = open(sys.argv[1], errors="replace").read()
i = t.rfind("[register dump]")
blk = t[i:]
maps = []
for m in re.finditer(r"^([0-9a-f]{16})-([0-9a-f]{16}) r-x 0x([0-9a-f]+) (\S+)", blk, re.M):
    maps.append((int(m[1], 16), int(m[2], 16), int(m[3], 16), m[4]))
def sym(v):
    for a, b, off, n in maps:
        if a <= v < b:
            return f"{n}+{v - a + off:#x}"
for r in ("pc", "lr"):
    m = re.search(rf"\b{r}: 0x([0-9a-f]+)", blk)
    if m:
        print(r, m[1], sym(int(m[1], 16)))
st = blk[blk.find("[stack dump]"):]
st = st[:st.find("[current task]")] if "[current task]" in st else st[:20000]
seen = 0
for w in re.findall(r"0x([0-9a-f]{16})", st):
    s = sym(int(w, 16))
    if s:
        print("stack", w, s); seen += 1
        if seen > 200:
            break

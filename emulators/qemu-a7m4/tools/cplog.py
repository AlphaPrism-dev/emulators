#!/usr/bin/env python3
"""Resolve cp_log_trace output (probe at vsnprintf 0x58f358): format string + first args.
usage: tools/cplog.py <cplog.txt> [--all]"""
import re, sys, struct
from pathlib import Path
img = (Path(__file__).resolve().parent.parent / "inputs/cp/cpapp-b.bin").read_bytes()
def s(a):
    o = a - 0x108000
    return img[o:img.find(b"\0", o)][:100].decode(errors="replace") if 0 <= o < len(img) else None
L = open(sys.argv[1]).read().split("\n")
for i, l in enumerate(L):
    m = re.search(r"r2=0x([0-9a-f]+)", l)
    if not m:
        continue
    f = s(int(m.group(1), 16)) or "?"
    args = []
    if i + 1 < len(L) and "r3mem" in L[i + 1]:
        for x in L[i + 1].split()[1:5]:
            v = int(x, 16); t = s(v) if 0x108000 <= v < 0x1300000 else None
            args.append(t if t and t.isprintable() and len(t) > 2 else x)
    print(f.strip(), "|", " ".join(args))

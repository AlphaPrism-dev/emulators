#!/usr/bin/env python3
"""Summarise co-sim ring traffic: tools/slots.py <run>/slots.log
One line per published message: time, sender, page, dst qid, src qid, len, payload (hex)."""
import sys
L = [l.split() for l in open(sys.argv[1])]
resp = {}                      # (responder, id) -> data
for f in L:
    if len(f) >= 4 and f[2] == "RRESP":
        resp[(f[1], f[3])] = f[4] if len(f) > 4 else ""
pending = {}                   # (sender side, addr) -> list of output rows waiting for payload
rows = []
for f in L:
    if len(f) == 4 and len(f[3]) == 128:
        b = bytes.fromhex(f[3])
        addr = int.from_bytes(b[0:8], "little"); ln = int.from_bytes(b[8:12], "little")
        dst = int.from_bytes(b[16:20], "little"); src = int.from_bytes(b[24:28], "little")
        page = int(f[2], 16) >> 16
        # the receiver's return copy of a slot repeats the sender's bytes: skip it
        if (f[1] == "ap" and page in (0x4cc, 0x4cd)) or (f[1] == "cp" and page in (0x404c4, 0x404c5)):
            continue
        row = [f[0], f[1], hex(page), f"dst={dst:08x} src={src:08x} len={ln:#x}", ""]
        rows.append(row)
        pending.setdefault((f[1], addr & 0xFFFFFFFF), []).append(row)
    elif len(f) >= 6 and f[2] == "RREQ":
        sender = "ap" if f[1] == "cp" else "cp"
        q = pending.get((sender, int(f[4], 16) & 0xFFFFFFFF))
        if q:
            q.pop(0)[4] = resp.get((sender, f[3]), "")
for r in rows:
    print(*r[:4], r[4][:96])

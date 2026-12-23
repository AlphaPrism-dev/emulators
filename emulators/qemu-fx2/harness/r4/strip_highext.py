#!/usr/bin/env python3
# r4/strip_highext.py <in.mp4> <out.mp4>: remove the High-profile extension bytes (chroma_format, bit depths,
# numOfSPSExt) from the avc1/avcC record, shrink every enclosing box size, and shift stco/co64 offsets when
# moov comes before mdat. Synthetic input for avcc_check.py's "High extension missing" branch.
import struct, sys
d = bytearray(open(sys.argv[1], "rb").read())
def boxes(s, e):
    while s + 8 <= e:
        n = struct.unpack(">I", d[s:s + 4])[0]; t = d[s + 4:s + 8].decode("latin1")
        if n == 1: n = struct.unpack(">Q", d[s + 8:s + 16])[0]   # largesize (mdat)
        if n == 0: n = e - s
        yield t, s, s + n; s += n
top = {t: (s, e) for t, s, e in boxes(0, len(d))}
path = []
def walk(s, e, want):
    for t, bs, be in boxes(s, e):
        if t == want[0]:
            path.append((t, bs, be))
            if len(want) == 1: return True
            hdr = {"stsd": 16, "avc1": 8 + 78}.get(t, 8)
            if walk(bs + hdr, be, want[1:]): return True
            path.pop()
    return False
# find the video trak: the one whose stsd holds avc1
for t, s, e in boxes(top["moov"][0] + 8, top["moov"][1]):
    path.clear(); path.append(("moov",) + top["moov"])
    if t == "trak":
        path.append((t, s, e))
        if walk(s + 8, e, ["mdia", "minf", "stbl", "stsd", "avc1", "avcC"]): break
t, s, e = path[-1]; assert t == "avcC"
c = d[s + 8:e]; i = 6; sps = []; 
for _ in range(c[5] & 31): l = struct.unpack(">H", c[i:i + 2])[0]; i += 2 + l
np_ = c[i]; i += 1
for _ in range(np_): l = struct.unpack(">H", c[i:i + 2])[0]; i += 2 + l
ext = len(c) - i
print("avcC profile %d, %d bytes, High extension %d bytes: %s" % (c[1], len(c), ext, c[i:].hex()))
assert ext > 0
for _, bs, _ in path:                      # every enclosing box including avcC shrinks by ext
    struct.pack_into(">I", d, bs, struct.unpack(">I", d[bs:bs + 4])[0] - ext)
del d[s + 8 + i:e]
if top["moov"][0] < top["mdat"][0]:        # media data moved back by ext bytes
    for tt, ts, te in boxes(top["moov"][0] + 8, top["moov"][1] - ext):
        if tt != "trak": continue
        stack = [(ts + 8, te)]
        while stack:
            a, b = stack.pop()
            for x, xs, xe in boxes(a, b):
                if x in ("mdia", "minf", "stbl"): stack.append((xs + 8, xe))
                if x in ("stco", "co64"):
                    n = struct.unpack(">I", d[xs + 12:xs + 16])[0]; w = 4 if x == "stco" else 8
                    for k in range(n):
                        p = xs + 16 + k * w; f = ">I" if w == 4 else ">Q"
                        struct.pack_into(f, d, p, struct.unpack(f, d[p:p + w])[0] - ext)
    print("moov before mdat: chunk offsets shifted by -%d" % ext)
else:
    print("mdat before moov: chunk offsets unchanged")
open(sys.argv[2], "wb").write(d)

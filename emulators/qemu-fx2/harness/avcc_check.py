#!/usr/bin/env python3
# avcc_check.py <C0001.MP4> [mcsim es]: print the avcC record of the avc1 sample entry (header fields, SPS/PPS
# bytes, the High-profile extension), parse the SPS stored in it and the first SPS/PPS found in-band in the first
# video sample (if any), and compare field by field: avcC profile/compat/level vs SPS profile_idc/constraint
# byte/level_idc, avcC chroma_format/bit depths (4:2:0 8-bit when the record has no High extension) vs SPS
# chroma_format_idc/bit_depth_* (for profiles 100/110/122/144 a missing High extension is a failure, ISO 14496-15).
# With an ES file, the avcC
# SPS/PPS must also be byte-equal to the ES's first two NALs. Exit status 0 only if everything matches.
# Analogous to hvcc_check.py.
import struct, sys
d = open(sys.argv[1], "rb").read()


def boxes(a, b):
    while a + 8 <= b:
        sz, typ = struct.unpack(">I4s", d[a:a + 8]); h = 8
        if sz == 1: sz = struct.unpack(">Q", d[a + 8:a + 16])[0]; h = 16
        if sz == 0: sz = b - a
        yield typ.decode("latin1"), a + h, a + sz; a += sz


def find(path, a, b):
    for t, s, e in boxes(a, b):
        if t == path[0]:
            if len(path) == 1: return s, e
            if t == "stsd": s += 8
            if t == "avc1": s += 78
            r = find(path[1:], s, e)
            if r: return r


def rbsp(nal):
    out, z = bytearray(), 0
    for x in nal[1:]:                         # skip the NAL header, drop emulation prevention bytes
        if z >= 2 and x == 3: z = 0; continue
        out.append(x); z = z + 1 if x == 0 else 0
    return out


class BR:
    def __init__(self, b): self.b, self.p = b, 0
    def u(self, n):
        v = 0
        for _ in range(n):
            v = v << 1 | (self.b[self.p >> 3] >> (7 - (self.p & 7))) & 1; self.p += 1
        return v
    def ue(self):
        z = 0
        while not self.u(1): z += 1
        return (1 << z) - 1 + self.u(z)


def parse_sps(nal):
    r = BR(rbsp(nal)); f = {"profile": r.u(8), "compat": r.u(8), "level": r.u(8)}; r.ue()
    f.update(chroma=1, luma_bits=8, chroma_bits=8)
    if f["profile"] in (100, 110, 122, 244, 44, 83, 86, 118, 128, 138, 139, 134, 135):
        f["chroma"] = r.ue()
        if f["chroma"] == 3: r.u(1)
        f["luma_bits"] = r.ue() + 8; f["chroma_bits"] = r.ue() + 8
    return f


trak = None
for t, s, e in boxes(0, len(d)):
    if t != "moov": continue
    for tt, ts, te in boxes(s, e):
        r = find(["mdia", "minf", "stbl", "stsd"], ts, te) if tt == "trak" else None
        if r and d[r[0] + 12:r[0] + 16] == b"avc1": trak = (ts, te, r)
if not trak: sys.exit("no avc1 sample entry")
ts, te, r = trak
h = find(["avc1", "avcC"], r[0] + 8, r[1]); c = d[h[0]:h[1]]
print("avcC %d bytes: %s" % (len(c), c.hex()))
k = 6; sps, pps = [], []
for _ in range(c[5] & 31):
    l = struct.unpack(">H", c[k:k + 2])[0]; sps.append(c[k + 2:k + 2 + l]); k += 2 + l
n = c[k]; k += 1
for _ in range(n):
    l = struct.unpack(">H", c[k:k + 2])[0]; pps.append(c[k + 2:k + 2 + l]); k += 2 + l
hdr = {"profile": c[1], "compat": c[2], "level": c[3], "chroma": 1, "luma_bits": 8, "chroma_bits": 8}
ext = k + 4 <= len(c) and c[1] not in (66, 77, 88)     # without the High extension: 4:2:0 8-bit implied
if ext:
    hdr.update(chroma=c[k] & 3, luma_bits=(c[k + 1] & 7) + 8, chroma_bits=(c[k + 2] & 7) + 8)
print("avcC header: version %d lengthSize %d numSPS %d numPPS %d %s%s" % (c[0], (c[4] & 3) + 1, len(sps), len(pps),
      " ".join("%s=%d" % kv for kv in hdr.items()), "" if ext else " (no High extension: 4:2:0 8-bit implied)"))
for x in sps: print("  avcC SPS %d bytes %s" % (len(x), x.hex()))
for x in pps: print("  avcC PPS %d bytes %s" % (len(x), x.hex()))
ok = len(sps) == 1 and len(pps) == 1
if c[1] in (100, 110, 122, 144) and not ext:        # ISO 14496-15 requires the extension for these profiles
    ok = False; print("High extension missing: profile %d requires it (ISO 14496-15), FAIL" % c[1])
fs = parse_sps(sps[0]) if sps else {}
print("avcC SPS fields:", " ".join("%s=%d" % kv for kv in fs.items()))
for key in hdr:
    same = hdr[key] == fs.get(key); ok &= same
    print("  %-11s avcC %3d  SPS %3d  %s" % (key, hdr[key], fs.get(key, -1), "equal" if same else "DIFFERENT"))
# first video sample: stco/co64 first chunk offset, stsz first size; look for in-band SPS (7) / PPS (8)
st = find(["mdia", "minf", "stbl"], ts, te)
off = size = None
for t, s, e in boxes(*st):
    if t == "stco": off = struct.unpack(">I", d[s + 8:s + 12])[0]
    if t == "co64": off = struct.unpack(">Q", d[s + 8:s + 16])[0]
    if t == "stsz":
        size = struct.unpack(">I", d[s + 4:s + 8])[0] or struct.unpack(">I", d[s + 12:s + 16])[0]
inband = []
if off is not None and size:
    p = off
    while p + 4 <= off + size:
        l = struct.unpack(">I", d[p:p + 4])[0]; nal = d[p + 4:p + 4 + l]
        inband.append((nal[0] & 31, nal)); p += 4 + l
print("first video sample: %s bytes, NAL types %s" % (size, [t for t, _ in inband]))
for t, nal in inband:
    if t == 7:
        same = nal == sps[0]; ok &= same
        print("  in-band SPS %s the avcC SPS" % ("equal to" if same else "DIFFERENT from"))
    if t == 8:
        same = nal == pps[0]; ok &= same
        print("  in-band PPS %s the avcC PPS" % ("equal to" if same else "DIFFERENT from"))
if len(sys.argv) > 2:
    es = open(sys.argv[2], "rb").read(); nals = []; i = 0
    while i + 4 <= len(es):
        n = int.from_bytes(es[i:i + 4], "big"); nals.append(es[i + 4:i + 4 + n]); i += 4 + n
    if len(nals) < 2: sys.exit("ES %s: %d NAL(s), need SPS and PPS first, FAIL" % (sys.argv[2], len(nals)))
    for name, a, b in (("SPS", sps[:1], nals[0]), ("PPS", pps[:1], nals[1])):
        same = a == [b]; ok &= same
        print("  avcC %s %s the ES" % (name, "equal to" if same else "DIFFERENT from"))
print("avcC matches SPS:", ok)
sys.exit(0 if ok else 1)

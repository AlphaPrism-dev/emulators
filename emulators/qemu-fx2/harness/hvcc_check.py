#!/usr/bin/env python3
# hvcc_check.py <C0001.MP4> <mcsim es>: print the ftyp brands and the hvcC record of the video sample entry,
# and compare its VPS/SPS/PPS arrays byte for byte with the first three NALs of the ES file.
# Exit status 0 only if an hvcC was found and its arrays and profile_tier_level bytes match the ES (added 2026-12-02),
# and its chroma_format_idc / bit depths equal those of the SPS stored in the hvcC (2026-12-02 r2).
import struct, sys
d = open(sys.argv[1], "rb").read()
es = open(sys.argv[2], "rb").read(); nals = []; i = 0
while i + 4 <= len(es):
    n = int.from_bytes(es[i:i + 4], "big"); nals.append(es[i + 4:i + 4 + n]); i += 4 + n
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
def rbsp(nal):
    out, z = bytearray(), 0
    for x in nal[2:]:                      # skip the 2-byte NAL header, drop emulation prevention bytes
        if z >= 2 and x == 3: z = 0; continue
        out.append(x); z = z + 1 if x == 0 else 0
    return out
def sps_format(nal):
    """H.265 7.3.2.2: chroma_format_idc, bit depths (luma, chroma)"""
    r = BR(rbsp(nal)); r.u(4); msl = r.u(3); r.u(1)
    r.u(96)                                # general profile_tier_level (12 bytes)
    sub = [(r.u(1), r.u(1)) for _ in range(msl)]
    if msl: r.u(2 * (8 - msl))
    for pp, lp in sub: r.u(88 * pp + 8 * lp)
    r.ue(); chroma = r.ue()
    if chroma == 3: r.u(1)
    r.ue(); r.ue()
    if r.u(1): r.ue(); r.ue(); r.ue(); r.ue()   # conformance window
    return chroma, r.ue() + 8, r.ue() + 8
def boxes(a, b):
    while a + 8 <= b:
        sz, typ = struct.unpack(">I4s", d[a:a + 8]); h = 8
        if sz == 1: sz = struct.unpack(">Q", d[a + 8:a + 16])[0]; h = 16
        if sz == 0: sz = b - a
        yield typ.decode("latin1"), a + h, a + sz; a += sz
def find(path, a=0, b=len(d)):
    for t, s, e in boxes(a, b):
        if t == path[0]:
            if len(path) == 1: return s, e
            if t == "stsd": s += 8
            if t in ("hvc1", "avc1"): s += 78
            r = find(path[1:], s, e)
            if r: return r
for t, s, e in boxes(0, len(d)):
    if t == "ftyp":
        print("ftyp major", d[s:s + 4], "minor %08x" % struct.unpack(">I", d[s + 4:s + 8]),
              "compat", [d[k:k + 4].decode() for k in range(s + 8, e, 4)])
result = False
for t, s, e in boxes(0, len(d)):
    if t != "moov": continue
    for tt, ts, te in boxes(s, e):
        if tt != "trak": continue
        r = find(["mdia", "minf", "stbl", "stsd"], ts, te)
        if not r: continue
        entry = d[r[0] + 12:r[0] + 16].decode("latin1")
        if entry != "hvc1": print("sample entry", entry); continue
        h = find(["hvc1", "hvcC"], r[0] + 8, r[1])
        c = d[h[0]:h[1]]
        print("sample entry hvc1, hvcC %d bytes: version %d profile_space %d tier %d profile %d compat %08x "
              "constraint %s level %d chroma %d luma_bits %d chroma_bits %d lengthSize %d numArrays %d" % (
              len(c), c[0], c[1] >> 6, (c[1] >> 5) & 1, c[1] & 31, struct.unpack(">I", c[2:6])[0], c[6:12].hex(),
              c[12], c[16] & 3, (c[17] & 7) + 8, (c[18] & 7) + 8, (c[21] & 3) + 1, c[22]))
        k, ok, hsps = 23, True, None
        for a in range(c[22]):
            comp, typ, num = c[k] >> 7, c[k] & 0x3f, struct.unpack(">H", c[k + 1:k + 3])[0]; k += 3
            for _ in range(num):
                l = struct.unpack(">H", c[k:k + 2])[0]; nal = c[k + 2:k + 2 + l]; k += 2 + l
                if typ == 33 and hsps is None: hsps = nal
                idx = {32: 0, 33: 1, 34: 2}.get(typ)
                same = idx is not None and nal == nals[idx]
                ok &= same
                print("  array NAL %d (completeness %d): %d bytes, %s the ES" % (typ, comp, l,
                      "equal to" if same else "DIFFERENT from"))
        sps = nals[1][2:]; rb = bytearray(); z = 0
        for x in sps:                      # drop emulation prevention bytes
            if z >= 2 and x == 3: z = 0; continue
            rb.append(x); z = z + 1 if x == 0 else 0
        hdr = c[1:13] == bytes(rb[1:13])
        print("hvcC profile/tier/compat/constraint/level bytes equal to the ES SPS profile_tier_level:", hdr)
        hf = (c[16] & 3, (c[17] & 7) + 8, (c[18] & 7) + 8)
        sf = sps_format(hsps) if hsps else None
        fmt = hf == sf
        print("hvcC chroma/luma_bits/chroma_bits %s, hvcC SPS %s: %s" % (hf, sf, "equal" if fmt else "DIFFERENT"))
        print("hvcC arrays match ES:", ok and c[22] == 3 and hdr)
        result = ok and c[22] == 3 and hdr and fmt
print("header check (exit status):", result)
sys.exit(0 if result else 1)

#!/usr/bin/env python3
"""Emit cp_log_trace sig= arguments for (library, offset) pairs: tools/sigs.py lib.so:0x1234 ..."""
import struct, sys
out = []
for a in sys.argv[1:]:
    f, o = a.rsplit(":", 1); o = int(o, 16)
    d = open(f, "rb").read()
    w0, w1 = struct.unpack_from("<II", d, o)
    out.append(f"sig={o & 0xfff:x}:{w0:x}:{w1:x}")
print("," + ",".join(out))

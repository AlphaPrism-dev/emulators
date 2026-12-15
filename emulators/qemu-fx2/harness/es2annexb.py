#!/usr/bin/env python3
# es2annexb.py <mcsim es> <out>: 4-byte-length NAL list -> Annex B (start codes), for decoding with ffmpeg
import sys
d = open(sys.argv[1], "rb").read(); o = bytearray(); i = 0
while i + 4 <= len(d):
    n = int.from_bytes(d[i:i + 4], "big"); o += b"\0\0\0\1" + d[i + 4:i + 4 + n]; i += 4 + n
open(sys.argv[2], "wb").write(o)

#!/usr/bin/env python3
"""Convert a raw GPE UI surface (FX2_GPE_DUMP) to PNG. Standard library only.

The surface is 640x480 RGBA4444, little-endian 16-bit words, alpha in the low nibble
(see STATUS.md, "GPE sprite colours"). Writes the PNG with the alpha channel kept and,
with --over RRGGBB, a second file <name>-over.png composited over that flat colour (the
camera shows the OSD over live video, which the emulator does not have).

With --cp plane.raw (same format, e.g. the plugin's cpwidget= file) that plane is laid over the
surface first, wherever its alpha is not 0: the emulator's stand-in for the companion's own OSD
plane (TC/UB/counter widget), which the real camera mixes in its display output.

usage: gpe_surface_png.py surf.raw out.png [--over 404040] [--width 640] [--cp plane.raw]
"""
import argparse
import struct
import zlib


def png(path, width, rows, channels):
    def chunk(tag, body):
        return struct.pack(">I", len(body)) + tag + body + struct.pack(">I", zlib.crc32(tag + body))

    ihdr = struct.pack(">IIBBBBB", width, len(rows), 8, 6 if channels == 4 else 2, 0, 0, 0)
    idat = zlib.compress(b"".join(b"\0" + r for r in rows), 9)
    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", idat) + chunk(b"IEND", b""))


ap = argparse.ArgumentParser()
ap.add_argument("raw")
ap.add_argument("png")
ap.add_argument("--over")
ap.add_argument("--width", type=int, default=640)
ap.add_argument("--cp")
a = ap.parse_args()

data = open(a.raw, "rb").read()
n = len(data) // 2
assert n % a.width == 0, "size is not a multiple of the width"
words = struct.unpack("<%dH" % n, data)
if a.cp:
    cp = open(a.cp, "rb").read()
    assert len(cp) == len(data), "the --cp plane differs in size from the surface"
    words = [c if c & 0xF else w for w, c in zip(words, struct.unpack("<%dH" % n, cp))]
rgba = [[((v >> s) & 0xF) * 17 for s in (12, 8, 4, 0)] for v in words]
lines = [rgba[i:i + a.width] for i in range(0, n, a.width)]
png(a.png, a.width, [bytes(c for p in line for c in p) for line in lines], 4)
if a.over:
    bg = bytes.fromhex(a.over)
    png(a.png[:-4] + "-over.png", a.width,
        [bytes((p[k] * p[3] + bg[k] * (255 - p[3]) + 127) // 255 for p in line for k in range(3))
         for line in lines], 3)

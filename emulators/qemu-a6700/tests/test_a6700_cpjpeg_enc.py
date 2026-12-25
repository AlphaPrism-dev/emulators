"""Focused test of the CP JPEG encoder header `a6700-cpjpeg-enc.h`, no QEMU.

The C header is compiled with the host C compiler.  Its scan (and EOI) is put behind the headers Pillow writes for
the same size, 4:2:2 sampling and tables, and Pillow's decode of that file is compared with the input.  Skips
without a C compiler or Pillow.
"""

import io
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

HEADER_DIR = Path(__file__).resolve().parents[1] / "hw/misc"

try:
    from PIL import Image
except ImportError:  # pragma: no cover - depends on the host
    Image = None

HARNESS = r"""
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "a6700-cpjpeg-enc.h"
int main(int argc, char **argv)
{
    static uint8_t in[1 << 22], out[1 << 22], tab[2 * 64 + 2 * (16 + 12) + 2 * (16 + 162)];
    static CpjEncTables t;
    unsigned w = atoi(argv[1]), h = atoi(argv[2]);
    FILE *f = fopen(argv[3], "rb");
    const uint8_t *p = tab;
    size_t n;

    if (fread(tab, 1, sizeof(tab), f) != sizeof(tab) || fread(in, 1, 2 * w * h, f) != 2 * w * h) {
        return 1;
    }
    memcpy(t.q, p, 128);
    p += 128;
    for (int i = 0; i < 2; i++, p += 28) {
        if (cpj_enc_huff(&t.dc[i], p, p + 16, 12)) {
            return 2;
        }
    }
    for (int i = 0; i < 2; i++, p += 178) {
        if (cpj_enc_huff(&t.ac[i], p, p + 16, 162)) {
            return 3;
        }
    }
    n = cpj_encode_422(in, 2 * w, w, h, &t, out, sizeof(out));
    fwrite(out, 1, n, stdout);
    return !n;
}
"""


def segments(data):
    i = 2
    while i < len(data):
        marker, size = data[i + 1], int.from_bytes(data[i + 2:i + 4], "big")
        yield marker, data[i + 4:i + 2 + size], i + 2 + size
        if marker == 0xDA:
            return
        i += 2 + size


@unittest.skipUnless(shutil.which("cc") and Image, "needs a C compiler and Pillow")
class CpJpegEncodeTest(unittest.TestCase):
    def test_scan_decodes_to_the_picture(self):
        w, h = 48, 26           # whole MCUs across, a partial one down
        im = Image.new("YCbCr", (w, h))
        im.putdata([(16 + 4 * x, 80 if x < 24 else 180, 60 + 5 * y) for y in range(h) for x in range(w)])
        buf = io.BytesIO()
        im.save(buf, "JPEG", quality=95, subsampling=1)
        ref = buf.getvalue()
        quant, huff = {}, {}
        for marker, body, end in segments(ref):
            while marker == 0xDB and body:
                quant[body[0]], body = body[1:65], body[65:]
            while marker == 0xC4 and body:
                n = 17 + sum(body[1:17])
                huff[body[0]], body = body[1:n], body[n:]
            start = end
        tables = quant[0] + quant[1]
        tables += b"".join(huff[k].ljust(28, b"\0") for k in (0x00, 0x01))
        tables += b"".join(huff[k].ljust(178, b"\0") for k in (0x10, 0x11))
        cy = bytearray()
        for y in range(h):
            for x in range(0, w, 2):
                (y0, cb, cr), (y1, _, _) = im.getpixel((x, y)), im.getpixel((x + 1, y))
                cy += bytes((cb, y0, cr, y1))
        with tempfile.TemporaryDirectory() as d:
            d = Path(d)
            (d / "h.c").write_text(HARNESS)
            (d / "in").write_bytes(tables + cy)
            subprocess.run(["cc", "-O2", "-I", str(HEADER_DIR), "-o", str(d / "h"), str(d / "h.c"), "-lm"],
                           check=True)
            scan = subprocess.run([str(d / "h"), str(w), str(h), str(d / "in")], check=True,
                                  capture_output=True).stdout
        out = Image.open(io.BytesIO(ref[:start] + scan))
        out.draft("YCbCr", (w, h))
        out = out.convert("YCbCr")
        diff = [abs(a - b) for p, q in zip(im.getdata(), out.getdata()) for a, b in zip(p, q)]
        self.assertLess(sum(diff) / len(diff), 3.0)
        self.assertLess(max(diff[0::3]), 12)


if __name__ == "__main__":
    unittest.main()
